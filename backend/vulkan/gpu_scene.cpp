// SPDX-License-Identifier: Apache-2.0
#include "gpu_scene.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "vulkan_internal.hpp"

namespace Lotus::vulkan_internal {

namespace {

constexpr VkDeviceSize kVec3Bytes = 3 * sizeof(float);
static_assert(sizeof(std::array<float, 3>) == kVec3Bytes &&
              sizeof(std::array<std::uint32_t, 3>) == kVec3Bytes);
constexpr VkDeviceSize kVec2Bytes = 2 * sizeof(float);
static_assert(sizeof(std::array<float, 2>) == kVec2Bytes);
// Texel copies start at multiples of the largest texel.
constexpr VkDeviceSize kTexelAlignment = 16;
constexpr VkDeviceSize kInstanceBytes = sizeof(GpuInstanceRecord);
constexpr VkDeviceSize kMaterialBytes = sizeof(GpuMaterialRecord);
constexpr VkDeviceSize kTlasInstanceBytes =
    sizeof(VkAccelerationStructureInstanceKHR);
static_assert(kTlasInstanceBytes == 64);

constexpr std::uint32_t kNoSlot = std::numeric_limits<std::uint32_t>::max();
constexpr VkDeviceSize kLightBytes = sizeof(GpuLightRecord);
constexpr VkDeviceSize kAnalyticLightBytes = sizeof(GpuAnalyticLightRecord);
static_assert(kAnalyticLightBytes % kLightBytes == 0);
constexpr VkDeviceSize kBindingBytes = sizeof(GpuTextureInputRecord);

// One timestamp before Apply's copies and one after each of its phases.
constexpr std::uint32_t kTimestampCount = 4;

VkDeviceSize AlignUp(VkDeviceSize value, VkDeviceSize alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

// Where a geometry buffer's triangles, corner normals and texture-coordinate
// sets start, and its size. Each section is aligned so a pass could bind it
// as its own storage buffer range; `normal_offset` is zero without normals.
struct GeometryLayout {
  VkDeviceSize index_offset = 0;
  VkDeviceSize normal_offset = 0;
  std::vector<VkDeviceSize> texcoord_offsets;
  std::vector<VkDeviceSize> color_offsets;
  VkDeviceSize size = 0;

  bool operator==(const GeometryLayout&) const = default;
};

// A range of a geometry buffer and the CPU contents an upload writes to it.
struct GeometrySection {
  VkDeviceSize offset = 0;
  const void* data = nullptr;
  VkDeviceSize size = 0;
};

GeometryLayout LayOut(const MeshGeometry& geometry, VkDeviceSize alignment) {
  GeometryLayout layout;
  layout.index_offset =
      AlignUp(geometry.positions.size() * kVec3Bytes, alignment);
  layout.size = layout.index_offset + geometry.triangles.size() * kVec3Bytes;
  if (!geometry.normals.empty()) {
    layout.normal_offset = AlignUp(layout.size, alignment);
    layout.size = layout.normal_offset + geometry.normals.size() * kVec3Bytes;
  }
  for (const auto& [name, texcoords] : geometry.texcoords) {
    (void)name;
    layout.texcoord_offsets.push_back(AlignUp(layout.size, alignment));
    layout.size = layout.texcoord_offsets.back() + texcoords.size() * kVec2Bytes;
  }
  for (const auto& [name, colors] : geometry.colors) {
    (void)name;
    layout.color_offsets.push_back(AlignUp(layout.size, alignment));
    layout.size = layout.color_offsets.back() + colors.size() * kVec3Bytes;
  }
  return layout;
}

// The sections whose contents differ between two geometries that share
// `layout`. Their triangles are equal by the retention rule; padding is
// already zero on the device.
std::vector<GeometrySection> ChangedSections(const MeshGeometry& previous,
    const MeshGeometry& next, const GeometryLayout& layout, bool moved) {
  std::vector<GeometrySection> sections;
  if (moved) {
    sections.push_back({0, next.positions.data(),
        next.positions.size() * kVec3Bytes});
  }
  if (layout.normal_offset != 0 && previous.normals != next.normals) {
    sections.push_back({layout.normal_offset, next.normals.data(),
        next.normals.size() * kVec3Bytes});
  }
  auto was = previous.texcoords.begin();
  std::size_t set = 0;
  for (const auto& [name, texcoords] : next.texcoords) {
    (void)name;
    if (was->second != texcoords) {
      sections.push_back({layout.texcoord_offsets[set], texcoords.data(),
          texcoords.size() * kVec2Bytes});
    }
    ++was;
    ++set;
  }
  auto colors_were = previous.colors.begin();
  set = 0;
  for (const auto& [name, colors] : next.colors) {
    (void)name;
    if (colors_were->second != colors) {
      sections.push_back({layout.color_offsets[set], colors.data(),
          colors.size() * kVec3Bytes});
    }
    ++colors_were;
    ++set;
  }
  return sections;
}

// The directional albedo tables of the composed closures, in albedo.slang's
// layout: committed data that lotus-bsdf-tables generates from the lobes
// and lotus-bsdf-test holds to them. The literals are doubles; the shaders
// read floats.
constexpr double kAlbedoTables[] = {
#include "bsdf-albedo-tables.inc"
};
constexpr VkDeviceSize kAlbedoTableBytes =
    std::size(kAlbedoTables) * sizeof(float);

// The light table's estimate of a material's emitted radiance per unit
// area: the mean of its RGB emission. A texture lookup is estimated by its
// bound for texels in [0, 1], a missing texture by its fallback. The
// estimate only steers which triangles next event estimation samples;
// emission it misses is still found by BSDF sampling.
double EmissionEstimate(const SceneMaterial& entry) {
  // The model's emission input, its lookup's slot, and a constant factor.
  const std::array<float, 3>* constant = nullptr;
  const std::optional<TextureInput>* texture = nullptr;
  std::size_t slot = 0;
  double factor = 1.0;
  if (const auto* preview =
          std::get_if<PreviewSurface>(&entry.material.surface)) {
    constant = &preview->emission;
    texture = &preview->emission_texture;
    slot = kPreviewEmissionSlot;
  } else if (const auto* gltf =
                 std::get_if<GltfPbr>(&entry.material.surface)) {
    constant = &gltf->emissive.value;
    texture = &gltf->emissive.texture;
    slot = kGltfEmissiveSlot;
    factor = gltf->emissive_strength;
  } else if (const auto* m = std::get_if<StandardSurface>(&entry.material.surface)) {
    constant = &m->emission_color.value;
    texture = &m->emission_color.texture;
    slot = kStandardEmissionColorSlot;
    factor = m->emission.value;
    if (const auto& input = m->emission.texture) {
      const auto c = input->channel;
      factor = entry.textures[kStandardEmissionSlot] == nullptr
                   ? std::max(0.0F, input->fallback[c])
                   : std::max(0.0F, input->scale[c]) + std::max(0.0F, input->bias[c]);
    }
  } else {
    return 0.0;
  }
  std::array<double, 3> emission{};
  if (!*texture) {
    for (std::size_t c = 0; c < 3; ++c)
      emission[c] = (*constant)[c];
  } else if (entry.textures[slot] == nullptr) {
    for (std::size_t c = 0; c < 3; ++c)
      emission[c] = std::max(0.0F, (*texture)->fallback[c]);
  } else {
    for (std::size_t c = 0; c < 3; ++c)
      emission[c] = std::max(0.0F, (*texture)->scale[c]) +
                    std::max(0.0F, (*texture)->bias[c]);
  }
  const double mean =
      factor * (emission[0] + emission[1] + emission[2]) / 3.0;
  return std::isfinite(mean) && mean > 0.0 ? mean : 0.0;
}

double WorldTriangleArea(const MeshGeometry& geometry,
    const std::array<std::uint32_t, 3>& triangle, const Matrix4& transform) {
  std::array<std::array<double, 3>, 3> corners{};
  for (std::size_t corner = 0; corner < 3; ++corner) {
    const auto& p = geometry.positions[triangle[corner]];
    for (std::size_t row = 0; row < 3; ++row)
      corners[corner][row] = double{transform[row]} * p[0] +
                             double{transform[4 + row]} * p[1] +
                             double{transform[8 + row]} * p[2] +
                             transform[12 + row];
  }
  std::array<double, 3> a{};
  std::array<double, 3> b{};
  for (std::size_t row = 0; row < 3; ++row) {
    a[row] = corners[1][row] - corners[0][row];
    b[row] = corners[2][row] - corners[0][row];
  }
  const double x = a[1] * b[2] - a[2] * b[1];
  const double y = a[2] * b[0] - a[0] * b[2];
  const double z = a[0] * b[1] - a[1] * b[0];
  const double area = 0.5 * std::sqrt(x * x + y * y + z * z);
  return std::isfinite(area) ? area : 0.0;
}

using Vec3d = std::array<double, 3>;

Vec3d Column(const Matrix4& matrix, std::size_t column) {
  return {matrix[column * 4], matrix[column * 4 + 1], matrix[column * 4 + 2]};
}

Vec3d Scale(const Vec3d& value, double scale) {
  return {value[0] * scale, value[1] * scale, value[2] * scale};
}

double Dot(const Vec3d& a, const Vec3d& b) {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

Vec3d Cross(const Vec3d& a, const Vec3d& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
      a[0] * b[1] - a[1] * b[0]};
}

void Store(float* target, const Vec3d& value, double w) {
  for (std::size_t c = 0; c < 3; ++c)
    target[c] = static_cast<float>(value[c]);
  target[3] = static_cast<float>(w);
}

// The radius of a sphere about the centre of the instances' world-space
// bounding box that holds it, or 0 without instances: the extent of the
// scene a distant light reaches.
double SceneRadius(const std::vector<SceneInstance>& instances) {
  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  constexpr std::array<double, 6> kEmpty{
      kInfinity, kInfinity, kInfinity, -kInfinity, -kInfinity, -kInfinity};
  std::unordered_map<const MeshGeometry*, std::array<double, 6>> object_bounds;
  std::array<double, 6> world = kEmpty;
  for (const SceneInstance& instance : instances) {
    auto [found, inserted] = object_bounds.try_emplace(instance.geometry, kEmpty);
    std::array<double, 6>& bounds = found->second;
    if (inserted) {
      for (const auto& position : instance.geometry->positions) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
          bounds[axis] = std::min(bounds[axis], double{position[axis]});
          bounds[3 + axis] = std::max(bounds[3 + axis], double{position[axis]});
        }
      }
    }
    if (!(bounds[0] <= bounds[3]))
      continue;
    const Matrix4& m = instance.world_from_object;
    for (std::size_t corner = 0; corner < 8; ++corner) {
      const Vec3d p{bounds[(corner & 1) != 0 ? 3 : 0],
          bounds[(corner & 2) != 0 ? 4 : 1], bounds[(corner & 4) != 0 ? 5 : 2]};
      for (std::size_t row = 0; row < 3; ++row) {
        const double value = m[row] * p[0] + m[4 + row] * p[1] +
                             m[8 + row] * p[2] + m[12 + row];
        world[row] = std::min(world[row], value);
        world[3 + row] = std::max(world[3 + row], value);
      }
    }
  }
  if (!(world[0] <= world[3]))
    return 0.0;
  const Vec3d diagonal{world[3] - world[0], world[4] - world[1],
      world[5] - world[2]};
  const double radius = 0.5 * std::sqrt(Dot(diagonal, diagonal));
  return std::isfinite(radius) ? radius : 0.0;
}

// An analytic light as a GPU record, and its light-table weight: its
// estimated power over 2 pi, the scale of an emissive triangle's weight
// (which emits from both sides). A distant light's power is the flux of its
// irradiance at normal incidence through a disk of the scene's radius.
// Nothing for a light that emits nothing: black, of zero size, or whose
// normalized radiance is not a finite float.
std::optional<GpuAnalyticLightRecord> MakeAnalyticLight(const Light& light,
    double scene_radius, double& weight) {
  constexpr double kPi = 3.14159265358979323846;
  const Matrix4& m = light.world_from_light;
  const Vec3d x = Column(m, 0);
  const Vec3d y = Column(m, 1);
  const Vec3d z = Column(m, 2);
  const Vec3d origin = Column(m, 3);
  const double determinant = Dot(x, Cross(y, z));
  GpuAnalyticLightRecord record{};
  // The light's world-space area, or for a distant light the projected
  // solid angle it subtends at normal incidence (1 for parallel light), and
  // the factor its radiance is multiplied by.
  double extent = 0.0;
  double scale = 1.0;
  switch (light.shape) {
  case LightShape::Sphere: {
    const double radius = light.radius * std::cbrt(std::abs(determinant));
    extent = 4.0 * kPi * radius * radius;
    record.shape = kSphereLight;
    Store(record.position, origin, radius);
    Store(record.normal, {}, extent);
    break;
  }
  case LightShape::Rect:
  case LightShape::Disk: {
    const bool rect = light.shape == LightShape::Rect;
    const Vec3d u = Scale(x, rect ? 0.5 * light.width : light.radius);
    const Vec3d v = Scale(y, rect ? 0.5 * light.height : light.radius);
    const Vec3d normal = Cross(u, v);
    const double length = std::sqrt(Dot(normal, normal));
    extent = (rect ? 4.0 : kPi) * length;
    record.shape = rect ? kRectLight : kDiskLight;
    Store(record.position, origin, 0.0);
    Store(record.axis_u, u, 0.0);
    Store(record.axis_v, v, 0.0);
    // The light's -Z side, where the frame's inverse transpose takes the
    // normal.
    if (length > 0.0)
      Store(record.normal,
          Scale(normal, (determinant < 0.0 ? 1.0 : -1.0) / length), extent);
    break;
  }
  case LightShape::Distant: {
    const double length = std::sqrt(Dot(z, z));
    if (!(length > 0.0))
      return std::nullopt;
    const double theta =
        std::min(static_cast<double>(light.angle) * kPi / 360.0, kPi);
    // 1 - cos(theta) without cancellation at small angles.
    const double half = std::sin(0.5 * theta);
    const double one_minus_cos = 2.0 * half * half;
    const double sin2 = std::sin(theta) * std::sin(theta);
    Store(record.axis_u, Scale(z, 1.0 / length), one_minus_cos);
    record.shape = kParallelLight;
    extent = 1.0;
    if (theta > 0.0) {
      extent = theta <= 0.5 * kPi ? kPi * sin2 : kPi;
      if (light.normalize)
        scale = 1.0 / (theta <= 0.5 * kPi ? kPi * sin2 : (2.0 - sin2) * kPi);
      if (static_cast<float>(one_minus_cos) >=
          std::numeric_limits<float>::min()) {
        record.shape = kDistantLight;
      } else {
        // Too narrow a cone for float densities: its irradiance, from one
        // direction.
        scale *= extent;
        extent = 1.0;
      }
    }
    break;
  }
  }
  if (light.normalize && light.shape != LightShape::Distant)
    scale = 1.0 / extent;
  Vec3d radiance{};
  for (std::size_t c = 0; c < 3; ++c)
    radiance[c] = light.radiance[c] * scale;
  const double mean = (radiance[0] + radiance[1] + radiance[2]) / 3.0;
  if (!(extent > 0.0) || !std::isfinite(extent) || !(mean > 0.0) ||
      !std::all_of(radiance.begin(), radiance.end(), [](double value) {
        return value <= std::numeric_limits<float>::max();
      }))
    return std::nullopt;
  Store(record.radiance, radiance, 0.0);
  weight = mean * extent / 2.0;
  if (light.shape == LightShape::Distant)
    weight *= scene_radius * scene_radius;
  if (!std::isfinite(weight))
    weight = std::numeric_limits<double>::max();
  return record;
}

// The light table: per instance its first entry, one entry per triangle of
// every instance whose material emits and one per analytic light, chosen in
// proportion to its weight: a triangle's world-space area times its
// material's emission estimate, an analytic light's as MakeAnalyticLight
// estimates it. The analytic records follow, in the lights' order, then
// the crossing hierarchy over the bounded ones and the distant lights'
// indices. With an environment image of positive weight, its entry comes
// last, and `environment_pdf` is the entry's probability.
struct LightTable {
  std::vector<std::uint32_t> offsets;
  std::vector<GpuLightRecord> lights;
  std::vector<GpuAnalyticLightRecord> analytic;
  std::vector<GpuLightNode> nodes;
  std::vector<std::uint32_t> distant;
  std::uint32_t emissive_triangles = 0;
  float environment_pdf = 0.0F;
};

// A sphere, rect or disk light's world-space bounds, and the centre the
// hierarchy sorts it by.
struct LightBounds {
  std::array<float, 3> low;
  std::array<float, 3> high;
  Vec3d centre;
  std::uint32_t index = 0;
};

// The light's bounds, widened by 1e-4 of its extent plus 1e-5 of its
// coordinates' magnitude and rounded outwards, so that the crossing test's
// rounding of a ray that grazes the light cannot leave the light outside
// them.
LightBounds BoundLight(const GpuAnalyticLightRecord& light, std::uint32_t index) {
  LightBounds bounds;
  bounds.index = index;
  for (std::size_t axis = 0; axis < 3; ++axis) {
    const double centre = light.position[axis];
    const double u = light.axis_u[axis];
    const double v = light.axis_v[axis];
    const double extent = light.shape == kSphereLight ? light.position[3]
                          : light.shape == kRectLight
                              ? std::abs(u) + std::abs(v)
                              : std::sqrt(u * u + v * v);
    const double margin =
        1e-4 * extent + 1e-5 * (std::abs(centre) + extent);
    bounds.centre[axis] = centre;
    bounds.low[axis] = std::nextafter(
        static_cast<float>(centre - extent - margin),
        -std::numeric_limits<float>::infinity());
    bounds.high[axis] = std::nextafter(
        static_cast<float>(centre + extent + margin),
        std::numeric_limits<float>::infinity());
  }
  return bounds;
}

void StoreBounds(float* low, float* high, const LightBounds* first,
    const LightBounds* last, std::uint32_t child) {
  for (std::size_t axis = 0; axis < 3; ++axis) {
    low[axis] = std::numeric_limits<float>::max();
    high[axis] = -std::numeric_limits<float>::max();
    for (const LightBounds* item = first; item != last; ++item) {
      low[axis] = std::min(low[axis], item->low[axis]);
      high[axis] = std::max(high[axis], item->high[axis]);
    }
  }
  std::memcpy(&low[3], &child, sizeof(child));
}

// The child that holds [first, last): a leaf for one light, otherwise a
// node whose children split the lights at the median of their centres
// along the axis over which the centres spread most. Ties go by index, so
// the hierarchy depends only on the lights, and its depth is at most
// ceil(log2(count)).
std::uint32_t BuildLightNode(LightBounds* first, LightBounds* last,
    std::vector<GpuLightNode>& nodes) {
  if (last - first == 1)
    return kLightLeaf | first->index;
  const auto node = static_cast<std::uint32_t>(nodes.size());
  nodes.emplace_back();
  Vec3d low = first->centre;
  Vec3d high = first->centre;
  for (const LightBounds* item = first; item != last; ++item) {
    for (std::size_t axis = 0; axis < 3; ++axis) {
      low[axis] = std::min(low[axis], item->centre[axis]);
      high[axis] = std::max(high[axis], item->centre[axis]);
    }
  }
  std::size_t axis = 0;
  for (std::size_t candidate = 1; candidate < 3; ++candidate) {
    if (high[candidate] - low[candidate] > high[axis] - low[axis])
      axis = candidate;
  }
  LightBounds* middle = first + (last - first) / 2;
  std::nth_element(first, middle, last,
      [axis](const LightBounds& a, const LightBounds& b) {
        return a.centre[axis] != b.centre[axis] ? a.centre[axis] < b.centre[axis]
                                                : a.index < b.index;
      });
  const std::uint32_t left = BuildLightNode(first, middle, nodes);
  const std::uint32_t right = BuildLightNode(middle, last, nodes);
  GpuLightNode& stored = nodes[node];
  StoreBounds(stored.low0, stored.high0, first, middle, left);
  StoreBounds(stored.low1, stored.high1, middle, last, right);
  return node;
}

// The crossing hierarchy over the sphere, rect and disk lights, and the
// distant lights' indices, which only escaping rays test. Parallel lights,
// which no ray crosses, are in neither. One bounded light gets a root whose
// second child is empty.
void BuildLightHierarchy(LightTable& table) {
  std::vector<LightBounds> bounded;
  for (std::size_t index = 0; index < table.analytic.size(); ++index) {
    const std::uint32_t shape = table.analytic[index].shape;
    if (shape == kDistantLight)
      table.distant.push_back(static_cast<std::uint32_t>(index));
    else if (shape != kParallelLight)
      bounded.push_back(
          BoundLight(table.analytic[index], static_cast<std::uint32_t>(index)));
  }
  if (bounded.size() == 1) {
    GpuLightNode& root = table.nodes.emplace_back();
    StoreBounds(root.low0, root.high0, bounded.data(), bounded.data() + 1,
        kLightLeaf | bounded.front().index);
    StoreBounds(root.low1, root.high1, nullptr, nullptr, kNoLightChild);
  } else if (bounded.size() > 1) {
    BuildLightNode(bounded.data(), bounded.data() + bounded.size(), table.nodes);
  }
}

// An environment image's light-table weight, its estimated power over 2 pi
// as a distant light's is: the flux of its radiance from every direction
// through a disk of the scene's radius, pi R^2 times its integral over the
// sphere, 2 pi^2 times the mean of its distribution's cell values (mean
// radiance times sin(theta)), over 2 pi.
double EnvironmentWeight(double cell_mean, double scene_radius) {
  constexpr double kPi = 3.14159265358979323846;
  const double weight = kPi * kPi * scene_radius * scene_radius * cell_mean;
  return std::isfinite(weight) ? weight : std::numeric_limits<double>::max();
}

LightTable BuildLightTable(const std::vector<SceneInstance>& instances,
    const std::vector<SceneMaterial>& materials,
    const std::vector<Light>& lights, double environment_mean) {
  LightTable table;
  table.offsets.assign(instances.size(), kNoLights);
  std::vector<double> weights;
  for (std::size_t index = 0; index < instances.size(); ++index) {
    const SceneInstance& instance = instances[index];
    const double emission = EmissionEstimate(materials[instance.material]);
    if (emission <= 0.0 || instance.geometry->triangles.empty())
      continue;
    table.offsets[index] = static_cast<std::uint32_t>(table.lights.size());
    for (const auto& triangle : instance.geometry->triangles) {
      weights.push_back(emission *
                        WorldTriangleArea(*instance.geometry, triangle,
                            instance.world_from_object));
      table.lights.push_back({0.0F, 1.0F, 0, static_cast<std::uint32_t>(index)});
    }
  }
  table.emissive_triangles = static_cast<std::uint32_t>(table.lights.size());
  const bool distant = environment_mean > 0.0 ||
      std::any_of(lights.begin(), lights.end(), [](const Light& light) {
        return light.shape == LightShape::Distant;
      });
  const double scene_radius = distant ? SceneRadius(instances) : 0.0;
  std::vector<std::uint32_t> analytic_entries;
  for (const Light& light : lights) {
    double weight = 0.0;
    const auto record = MakeAnalyticLight(light, scene_radius, weight);
    if (!record)
      continue;
    if (weight > 0.0) {
      analytic_entries.push_back(static_cast<std::uint32_t>(table.lights.size()));
      weights.push_back(weight);
      table.lights.push_back({0.0F, 1.0F, 0,
          kAnalyticLight | static_cast<std::uint32_t>(table.analytic.size())});
    }
    table.analytic.push_back(*record);
  }
  BuildLightHierarchy(table);
  const double environment_weight =
      environment_mean > 0.0 ? EnvironmentWeight(environment_mean, scene_radius)
                             : 0.0;
  if (environment_weight > 0.0) {
    weights.push_back(environment_weight);
    table.lights.push_back({0.0F, 1.0F, 0, kEnvironmentLight});
  }
  double total = 0.0;
  for (const double weight : weights)
    total += weight;
  if (!(total > 0.0) || !std::isfinite(total)) {
    table.offsets.assign(instances.size(), kNoLights);
    table.lights.clear();
    table.emissive_triangles = 0;
    return table;
  }
  // Vose's alias method: columns of mean probability, each split between
  // its own entry and at most one alias.
  const std::size_t count = table.lights.size();
  std::vector<double> scaled(count);
  std::vector<std::uint32_t> small;
  std::vector<std::uint32_t> large;
  for (std::size_t index = 0; index < count; ++index) {
    table.lights[index].pdf = static_cast<float>(weights[index] / total);
    scaled[index] = weights[index] / total * static_cast<double>(count);
    (scaled[index] < 1.0 ? small : large)
        .push_back(static_cast<std::uint32_t>(index));
  }
  while (!small.empty() && !large.empty()) {
    const std::uint32_t less = small.back();
    small.pop_back();
    const std::uint32_t more = large.back();
    table.lights[less].threshold = static_cast<float>(scaled[less]);
    table.lights[less].alias = more;
    scaled[more] -= 1.0 - scaled[less];
    if (scaled[more] < 1.0) {
      large.pop_back();
      small.push_back(more);
    }
  }
  // What remains is full up to rounding.
  for (const std::uint32_t index : small) {
    table.lights[index].threshold = 1.0F;
    table.lights[index].alias = index;
  }
  for (const std::uint32_t index : large) {
    table.lights[index].threshold = 1.0F;
    table.lights[index].alias = index;
  }
  // Each analytic record keeps its entry's probability, which weighs the
  // emission BSDF sampling finds on it.
  for (const std::uint32_t entry : analytic_entries)
    table.analytic[table.lights[entry].instance & ~kAnalyticLight].radiance[3] =
        table.lights[entry].pdf;
  if (environment_weight > 0.0)
    table.environment_pdf = table.lights.back().pdf;
  return table;
}

// A texel's linear RGB: sRGB-encoded texels decoded, as the sampler does.
std::array<double, 3> TexelRgb(const Texture& texture, std::size_t index) {
  std::array<double, 3> rgb{};
  if (texture.format == TextureFormat::Rgba32Float) {
    float values[3];
    std::memcpy(values, texture.texels.data() + index * 16, sizeof(values));
    for (std::size_t c = 0; c < 3; ++c)
      rgb[c] = values[c];
    return rgb;
  }
  for (std::size_t c = 0; c < 3; ++c) {
    const double value = texture.texels[index * 4 + c] / 255.0;
    rgb[c] = texture.format == TextureFormat::Rgba8Srgb
                 ? (value <= 0.04045 ? value / 12.92
                                     : std::pow((value + 0.055) / 1.055, 2.4))
                 : value;
  }
  return rgb;
}

// An environment image's sampling distribution: piecewise constant over a
// grid of cells, each the mean of the texels whose centres it holds, at
// most kMaxEnvironmentColumns x kMaxEnvironmentRows. A cell's value is the
// mean of its scaled RGB radiance times sin(theta) at its row's centre, so
// that sampling by image area is in proportion to radiance by solid angle
// (Pharr et al., Physically Based Rendering, 3rd edition, section 14.2.4).
// The density, the rows' cumulative distribution and each row's are what
// GpuEnvironmentRecord's buffer holds; `mean` is the mean cell value, 0
// when the image is black.
struct EnvironmentDistribution {
  std::uint32_t columns = 0;
  std::uint32_t rows = 0;
  std::vector<float> density;
  std::vector<float> marginal;
  std::vector<float> conditional;
  double mean = 0.0;
};

EnvironmentDistribution BuildEnvironmentDistribution(const Texture& texture,
    const std::array<float, 3>& scale) {
  constexpr double kPi = 3.14159265358979323846;
  EnvironmentDistribution distribution;
  const std::uint32_t columns = std::min(texture.width, kMaxEnvironmentColumns);
  const std::uint32_t rows = std::min(texture.height, kMaxEnvironmentRows);
  distribution.columns = columns;
  distribution.rows = rows;
  const std::size_t cells = std::size_t{columns} * rows;
  std::vector<double> sums(cells);
  std::vector<std::uint32_t> counts(cells);
  for (std::uint32_t y = 0; y < texture.height; ++y) {
    const std::size_t row = std::uint64_t{y} * rows / texture.height;
    for (std::uint32_t x = 0; x < texture.width; ++x) {
      const std::size_t column = std::uint64_t{x} * columns / texture.width;
      const auto rgb = TexelRgb(texture, std::size_t{y} * texture.width + x);
      double radiance = 0.0;
      for (std::size_t c = 0; c < 3; ++c)
        radiance += std::max(rgb[c], 0.0) * scale[c];
      sums[row * columns + column] += radiance / 3.0;
      ++counts[row * columns + column];
    }
  }
  std::vector<double> values(cells);
  std::vector<double> row_sums(rows);
  double total = 0.0;
  for (std::uint32_t row = 0; row < rows; ++row) {
    const double sin_theta = std::sin(kPi * (row + 0.5) / rows);
    for (std::uint32_t column = 0; column < columns; ++column) {
      const std::size_t cell = std::size_t{row} * columns + column;
      values[cell] = sums[cell] / counts[cell] * sin_theta;
      row_sums[row] += values[cell];
    }
    total += row_sums[row];
  }
  const double mean = total / static_cast<double>(cells);
  distribution.density.assign(cells, 0.0F);
  distribution.marginal.assign(rows + 1, 0.0F);
  distribution.conditional.assign(std::size_t{rows} * (columns + 1), 0.0F);
  if (!(mean > 0.0) || !std::isfinite(mean))
    return distribution;
  distribution.mean = mean;
  for (std::size_t cell = 0; cell < cells; ++cell)
    distribution.density[cell] = static_cast<float>(values[cell] / mean);
  double cumulative = 0.0;
  for (std::uint32_t row = 0; row < rows; ++row) {
    cumulative += row_sums[row];
    distribution.marginal[row + 1] = static_cast<float>(cumulative / total);
    float* cdf =
        distribution.conditional.data() + std::size_t{row} * (columns + 1);
    double along = 0.0;
    for (std::uint32_t column = 0; column < columns; ++column) {
      along += values[std::size_t{row} * columns + column];
      // A black row is never chosen; uniform keeps its distribution valid.
      cdf[column + 1] = row_sums[row] > 0.0
                            ? static_cast<float>(along / row_sums[row])
                            : static_cast<float>(column + 1) / columns;
    }
    cdf[columns] = 1.0F;
  }
  distribution.marginal[rows] = 1.0F;
  return distribution;
}

VkDeviceSize EnvironmentBytes(const EnvironmentDistribution& distribution) {
  return sizeof(GpuEnvironmentRecord) +
         (distribution.density.size() + distribution.marginal.size() +
             distribution.conditional.size()) *
             sizeof(float);
}

VkFormat TextureVkFormat(TextureFormat format) {
  switch (format) {
  case TextureFormat::Rgba8Unorm:
    return VK_FORMAT_R8G8B8A8_UNORM;
  case TextureFormat::Rgba8Srgb:
    return VK_FORMAT_R8G8B8A8_SRGB;
  case TextureFormat::Rgba32Float:
    return VK_FORMAT_R32G32B32A32_SFLOAT;
  }
  return VK_FORMAT_UNDEFINED;
}

VkDeviceSize TextureBytes(const Texture& texture) {
  return VkDeviceSize{texture.width} * texture.height *
         TexelBytes(texture.format);
}

bool CreateBuffer(SceneMemory& memory, VkDevice device,
    VkDeviceSize size, VkBufferUsageFlags usage,
    VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred,
    DeviceBuffer& buffer, std::string& detail) {
  VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  create.size = size;
  create.usage = usage;
  create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (!VulkanOk(vkCreateBuffer(device, &create, nullptr, &buffer.buffer),
          "vkCreateBuffer(scene)", detail)) {
    return false;
  }
  VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
  VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
  requirements.pNext = &dedicated;
  VkBufferMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
  info.buffer = buffer.buffer;
  vkGetBufferMemoryRequirements2(device, &info, &requirements);
  const bool addressable = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0;
  if (!memory.Allocate(requirements.memoryRequirements, required, preferred,
          addressable, dedicated.requiresDedicatedAllocation ? buffer.buffer : VK_NULL_HANDLE,
          VK_NULL_HANDLE, false, buffer.allocation, detail) ||
      !VulkanOk(vkBindBufferMemory(device, buffer.buffer, buffer.allocation.memory,
                    buffer.allocation.offset),
          "vkBindBufferMemory(scene)", detail)) {
    return false;
  }
  buffer.coherent = buffer.allocation.coherent;
  buffer.mapped = buffer.allocation.mapped;
  buffer.size = size;
  if (addressable) {
    VkBufferDeviceAddressInfo address{
        VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    address.buffer = buffer.buffer;
    buffer.address = vkGetBufferDeviceAddress(device, &address);
  }
  return true;
}

void DestroyBuffer(SceneMemory& memory, VkDevice device, DeviceBuffer& buffer) {
  vkDestroyBuffer(device, buffer.buffer, nullptr);
  memory.Release(buffer.allocation);
  buffer = DeviceBuffer{};
}

bool InvalidateBuffer(VkDevice device, const DeviceBuffer& buffer,
    std::string& detail) {
  if (buffer.coherent) {
    return true;
  }
  VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  range.memory = buffer.allocation.memory;
  range.offset = buffer.allocation.offset;
  range.size = buffer.allocation.size;
  return VulkanOk(vkInvalidateMappedMemoryRanges(device, 1, &range),
      "vkInvalidateMappedMemoryRanges(scene)", detail);
}

// The column-major 4x4 transform's first three rows, row-major, which is
// how VkTransformMatrixKHR stores it.
bool ValidRadiance(const std::array<float, 3>& values) {
  return std::all_of(values.begin(), values.end(),
      [](float value) { return std::isfinite(value) && value >= 0.0F; });
}

bool ValidTextureInput(const std::optional<TextureInput>& input,
    bool colour) {
  if (!input) {
    return true;
  }
  const auto finite = [](const std::array<float, 4>& values) {
    return std::all_of(values.begin(), values.end(),
        [](float value) { return std::isfinite(value); });
  };
  return input->channel <= (colour ? 0U : 3U) &&
         static_cast<std::uint32_t>(input->wrap_s) < 4 &&
         static_cast<std::uint32_t>(input->wrap_t) < 4 &&
         finite(input->scale) && finite(input->bias) &&
         finite(input->fallback) &&
         std::all_of(input->st_transform.begin(), input->st_transform.end(),
             [](float value) { return std::isfinite(value); });
}

bool UnitInterval(float value) { return value >= 0.0F && value <= 1.0F; }

// The fields every shading model shares.
bool ValidGeometry(const MaterialGeometry& geometry) {
  return std::all_of(geometry.normal.begin(), geometry.normal.end(),
             [](float value) { return value >= -1.0F && value <= 1.0F; }) &&
         ValidTextureInput(geometry.normal_texture, true) &&
         UnitInterval(geometry.opacity) &&
         UnitInterval(geometry.opacity_threshold) &&
         ValidTextureInput(geometry.opacity_texture, false) &&
         std::isfinite(geometry.texcoord_fallback[0]) &&
         std::isfinite(geometry.texcoord_fallback[1]);
}

bool ValidPreview(const PreviewSurface& material) {
  const auto unit = UnitInterval;
  return std::all_of(material.base_color.begin(), material.base_color.end(),
             unit) &&
         unit(material.roughness) && unit(material.metallic) &&
         ValidRadiance(material.emission) &&
         ValidTextureInput(material.base_color_texture, true) &&
         ValidTextureInput(material.roughness_texture, false) &&
         ValidTextureInput(material.metallic_texture, false) &&
         ValidTextureInput(material.emission_texture, true) &&
         std::isfinite(material.ior) && material.ior >= 1.0F &&
         std::all_of(material.specular_color.begin(), material.specular_color.end(), unit) &&
         ValidTextureInput(material.specular_color_texture, true) &&
         unit(material.transmission) &&
         std::all_of(material.transmission_color.begin(),
             material.transmission_color.end(), unit) &&
         !(material.use_specular_workflow && material.transmission > 0.0F);
}

bool ValidGltfPbr(const GltfPbr& material) {
  const auto unit = UnitInterval;
  return std::all_of(material.base_color.value.begin(),
             material.base_color.value.end(), unit) &&
         unit(material.roughness.value) && unit(material.metallic.value) &&
         ValidRadiance(material.emissive.value) &&
         std::isfinite(material.emissive_strength) &&
         material.emissive_strength >= 0.0F &&
         ValidTextureInput(material.base_color.texture, true) &&
         ValidTextureInput(material.roughness.texture, false) &&
         ValidTextureInput(material.metallic.texture, false) &&
         ValidTextureInput(material.emissive.texture, true) &&
         std::isfinite(material.ior) && material.ior >= 1.0F &&
         unit(material.specular.value) &&
         ValidRadiance(material.specular_color.value) &&
         unit(material.transmission.value) && unit(material.clearcoat.value) &&
         unit(material.clearcoat_roughness.value) &&
         std::all_of(material.sheen_color.value.begin(),
             material.sheen_color.value.end(), unit) &&
         unit(material.sheen_roughness.value) &&
         ValidTextureInput(material.specular.texture, false) &&
         ValidTextureInput(material.specular_color.texture, true) &&
         ValidTextureInput(material.transmission.texture, false) &&
         ValidTextureInput(material.clearcoat.texture, false) &&
         ValidTextureInput(material.clearcoat_roughness.texture, false) &&
         ValidTextureInput(material.clearcoat_normal_texture, true) &&
         ValidTextureInput(material.sheen_color.texture, true) &&
         ValidTextureInput(material.sheen_roughness.texture, false);
}

bool ValidMaterial(const SceneMaterial& entry) {
  if (!ValidGeometry(entry.material.geometry)) {
    return false;
  }
  if (const auto* preview =
          std::get_if<PreviewSurface>(&entry.material.surface)) {
    return ValidPreview(*preview);
  }
  if (const auto* gltf = std::get_if<GltfPbr>(&entry.material.surface)) {
    return ValidGltfPbr(*gltf);
  }
  if (const auto* m = std::get_if<OpenPbr>(&entry.material.surface)) {
    return ValidOpenPbrConstants(*m) &&
           ValidTextureInput(m->base_weight_texture, false) &&
           ValidTextureInput(m->base_color_texture, true) &&
           ValidTextureInput(m->base_diffuse_roughness_texture, false) &&
           ValidTextureInput(m->base_metalness_texture, false) &&
           ValidTextureInput(m->specular_weight_texture, false) &&
           ValidTextureInput(m->specular_color_texture, true) &&
           ValidTextureInput(m->specular_roughness_texture, false) &&
           ValidTextureInput(m->transmission_weight_texture, false) &&
           ValidTextureInput(m->transmission_color_texture, true) &&
           ValidTextureInput(m->fuzz_weight_texture, false) &&
           ValidTextureInput(m->fuzz_color_texture, true) &&
           ValidTextureInput(m->fuzz_roughness_texture, false) &&
           ValidTextureInput(m->coat_weight_texture, false) &&
           ValidTextureInput(m->coat_color_texture, true) &&
           ValidTextureInput(m->coat_roughness_texture, false) &&
           ValidTextureInput(m->coat_normal_texture, true) &&
           ValidTextureInput(m->coat_darkening_texture, false);
  }
  if (const auto* m = std::get_if<StandardSurface>(&entry.material.surface)) {
    return ValidStandardConstants(*m) &&
           ValidTextureInput(m->base.texture, false) &&
           ValidTextureInput(m->base_color.texture, true) &&
           ValidTextureInput(m->diffuse_roughness.texture, false) &&
           ValidTextureInput(m->metalness.texture, false) &&
           ValidTextureInput(m->specular.texture, false) &&
           ValidTextureInput(m->specular_color.texture, true) &&
           ValidTextureInput(m->specular_roughness.texture, false) &&
           ValidTextureInput(m->transmission.texture, false) &&
           ValidTextureInput(m->transmission_color.texture, true) &&
           ValidTextureInput(m->sheen.texture, false) &&
           ValidTextureInput(m->sheen_color.texture, true) &&
           ValidTextureInput(m->sheen_roughness.texture, false) &&
           ValidTextureInput(m->coat.texture, false) &&
           ValidTextureInput(m->coat_color.texture, true) &&
           ValidTextureInput(m->coat_roughness.texture, false) &&
           ValidTextureInput(m->coat_normal_texture, true) &&
           ValidTextureInput(m->emission.texture, false) &&
           ValidTextureInput(m->emission_color.texture, true);
  }
  return false;
}

// The binding table's lookups for a material table.
std::size_t MaterialBindingCount(const std::vector<SceneMaterial>& table) {
  std::size_t count = 0;
  for (const SceneMaterial& entry : table) {
    for (const auto* input : TextureInputs(entry.material)) {
      count += input->has_value() ? 1 : 0;
    }
  }
  return count;
}

bool ValidLight(const Light& light) {
  const std::array<float, 4> sizes{
      light.radius, light.width, light.height, light.angle};
  return static_cast<std::uint32_t>(light.shape) <=
             static_cast<std::uint32_t>(LightShape::Distant) &&
         std::all_of(light.world_from_light.begin(),
             light.world_from_light.end(),
             [](float value) { return std::isfinite(value); }) &&
         ValidRadiance(light.radiance) &&
         std::all_of(sizes.begin(), sizes.end(), [](float value) {
           return std::isfinite(value) && value >= 0.0F;
         });
}

VkTransformMatrixKHR TlasTransform(const Matrix4& world_from_object) {
  VkTransformMatrixKHR transform{};
  for (int row = 0; row < 3; ++row) {
    for (int column = 0; column < 4; ++column) {
      transform.matrix[row][column] = world_from_object[column * 4 + row];
    }
  }
  return transform;
}

} // namespace

AccelerationSupport ProbeAccelerationStructures(VkPhysicalDevice device) {
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(device, &properties);
  if (properties.apiVersion < VK_API_VERSION_1_2) {
    return {false, "the device's Vulkan API is older than 1.2, so it has no "
                   "buffer device addresses for acceleration structures"};
  }
  for (const char* extension : kAccelerationExtensions) {
    if (!HasDeviceExtension(device, extension)) {
      return {false, std::string("the device does not expose ") + extension};
    }
  }
  VkPhysicalDeviceAccelerationStructureFeaturesKHR acceleration{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
  VkPhysicalDeviceVulkan12Features vulkan12{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  vulkan12.pNext = &acceleration;
  VkPhysicalDeviceFeatures2 features{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  features.pNext = &vulkan12;
  vkGetPhysicalDeviceFeatures2(device, &features);
  if (vulkan12.bufferDeviceAddress != VK_TRUE) {
    return {false, "the device does not support bufferDeviceAddress"};
  }
  if (acceleration.accelerationStructure != VK_TRUE) {
    return {false, "the device does not support the accelerationStructure "
                   "feature"};
  }
  return {true, "VK_KHR_acceleration_structure on " +
                    std::string(properties.deviceName)};
}

BackendCapability ProbeRayQueries(VkPhysicalDevice device,
    const AccelerationSupport& acceleration) {
  if (!acceleration.available)
    return {false, acceleration.detail};
  if (!HasDeviceExtension(device, VK_KHR_RAY_QUERY_EXTENSION_NAME))
    return {false, "the device does not expose VK_KHR_ray_query"};
  VkPhysicalDeviceRayQueryFeaturesKHR query{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  features.pNext = &query;
  vkGetPhysicalDeviceFeatures2(device, &features);
  return {query.rayQuery == VK_TRUE, query.rayQuery == VK_TRUE
                                         ? "VK_KHR_ray_query and rayQuery are supported"
                                         : "the device does not support the rayQuery feature"};
}

bool GpuScene::Initialize(VkPhysicalDevice physical_device, VkDevice device,
    VkQueue queue, std::uint32_t queue_family,
    const AccelerationSupport& acceleration, std::string& detail) {
  physical_device_ = physical_device;
  device_ = device;
  queue_ = queue;
  VkPhysicalDeviceAccelerationStructurePropertiesKHR acceleration_properties{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
  VkPhysicalDeviceProperties2 properties2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  if (acceleration.available) {
    properties2.pNext = &acceleration_properties;
  }
  vkGetPhysicalDeviceProperties2(physical_device, &properties2);
  const VkPhysicalDeviceProperties& properties = properties2.properties;
  // Aligning the triangles lets a pass bind them as their own storage
  // buffer range.
  index_alignment_ = std::max<VkDeviceSize>(4,
      properties.limits.minStorageBufferOffsetAlignment);
  memory_.Initialize(physical_device_, device_);
  max_texture_size_ = properties.limits.maxImageDimension2D;
  timestamp_period_ = properties.limits.timestampPeriod;
  std::uint32_t queue_count = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &queue_count,
      nullptr);
  std::vector<VkQueueFamilyProperties> queues(queue_count);
  vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &queue_count,
      queues.data());
  timestamp_bits_ = queues.at(queue_family).timestampValidBits;

  acceleration_ = acceleration.available;
  stats_.acceleration_available = acceleration.available;
  stats_.acceleration_detail = acceleration.detail;
  if (acceleration_) {
    create_acceleration_ = reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(
        vkGetDeviceProcAddr(device_, "vkCreateAccelerationStructureKHR"));
    destroy_acceleration_ =
        reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(
            vkGetDeviceProcAddr(device_, "vkDestroyAccelerationStructureKHR"));
    build_sizes_ = reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(
        vkGetDeviceProcAddr(device_,
            "vkGetAccelerationStructureBuildSizesKHR"));
    build_acceleration_ =
        reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(
            vkGetDeviceProcAddr(device_,
                "vkCmdBuildAccelerationStructuresKHR"));
    acceleration_address_ =
        reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(
            vkGetDeviceProcAddr(device_,
                "vkGetAccelerationStructureDeviceAddressKHR"));
    if (create_acceleration_ == nullptr || destroy_acceleration_ == nullptr ||
        build_sizes_ == nullptr || build_acceleration_ == nullptr ||
        acceleration_address_ == nullptr) {
      detail = "the device enabled VK_KHR_acceleration_structure but does "
               "not provide its commands";
      return false;
    }
    scratch_alignment_ = std::max<VkDeviceSize>(1,
        acceleration_properties.minAccelerationStructureScratchOffsetAlignment);
    max_instances_ = acceleration_properties.maxInstanceCount;
    max_primitives_ = acceleration_properties.maxPrimitiveCount;
  }

  VkCommandPoolCreateInfo pool_create{
      VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool_create.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_create.queueFamilyIndex = queue_family;
  if (!VulkanOk(vkCreateCommandPool(device_, &pool_create, nullptr,
                    &command_pool_),
          "vkCreateCommandPool(scene)", detail)) {
    return false;
  }
  VkCommandBufferAllocateInfo command_allocate{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  command_allocate.commandPool = command_pool_;
  command_allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  command_allocate.commandBufferCount = 1;
  if (!VulkanOk(vkAllocateCommandBuffers(device_, &command_allocate,
                    &command_),
          "vkAllocateCommandBuffers(scene)", detail)) {
    return false;
  }
  if (timestamp_bits_ != 0) {
    VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    query.queryType = VK_QUERY_TYPE_TIMESTAMP;
    query.queryCount = kTimestampCount;
    if (!VulkanOk(vkCreateQueryPool(device_, &query, nullptr, &timestamps_),
            "vkCreateQueryPool(scene)", detail)) {
      return false;
    }
  }
  stats_.timestamps_available = timestamps_ != VK_NULL_HANDLE;
  VkFenceCreateInfo fence_create{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (!VulkanOk(vkCreateFence(device_, &fence_create, nullptr, &fence_),
          "vkCreateFence(scene)", detail)) {
    return false;
  }
  // Only the scene passes read the tables, and they need acceleration
  // structures.
  return !acceleration_ || UploadAlbedoTables(detail);
}

bool GpuScene::UploadAlbedoTables(std::string& detail) {
  if (!CreateDeviceBuffer(kAlbedoTableBytes,
          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
              VK_BUFFER_USAGE_TRANSFER_DST_BIT |
              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
          albedo_tables_, detail) ||
      !EnsureStaging(kAlbedoTableBytes, detail)) {
    return false;
  }
  auto* values = static_cast<float*>(staging_.mapped);
  for (std::size_t index = 0; index < std::size(kAlbedoTables); ++index) {
    values[index] = static_cast<float>(kAlbedoTables[index]);
  }
  if (!Flush(staging_, detail) || !BeginCommands(detail)) {
    return false;
  }
  const VkBufferCopy copy{0, 0, kAlbedoTableBytes};
  vkCmdCopyBuffer(command_, staging_.buffer, albedo_tables_.buffer, 1, &copy);
  return SubmitAndWait(detail);
}

void GpuScene::Destroy() {
  if (device_ == VK_NULL_HANDLE) {
    return;
  }
  DestroyAccelerationStructure(tlas_);
  for (Geometry& geometry : slots_) {
    DestroyAccelerationStructure(geometry.blas);
    DestroyBuffer(memory_, device_, geometry.buffer);
  }
  slots_.clear();
  free_slots_.clear();
  slot_of_.clear();
  for (GpuTexture& texture : textures_) {
    DestroyTexture(texture);
  }
  textures_.clear();
  free_texture_slots_.clear();
  texture_slot_of_.clear();
  tlas_blas_ids_.clear();
  tlas_transforms_.clear();
  tlas_built_ = false;
  DestroyBuffer(memory_, device_, instances_);
  DestroyBuffer(memory_, device_, materials_);
  DestroyBuffer(memory_, device_, lights_);
  DestroyBuffer(memory_, device_, environment_buffer_);
  DestroyBuffer(memory_, device_, albedo_tables_);
  environment_map_.reset();
  environment_lit_ = false;
  environment_mean_ = 0.0;
  environment_selection_ = 0.0F;
  scene_instances_.clear();
  scene_lights_.clear();
  light_count_ = 0;
  analytic_count_ = 0;
  light_nodes_offset_ = 0;
  light_node_count_ = 0;
  distant_count_ = 0;
  emissive_triangles_ = 0;
  DestroyBuffer(memory_, device_, tlas_instances_);
  DestroyBuffer(memory_, device_, scratch_);
  DestroyBuffer(memory_, device_, staging_);
  DestroyBuffer(memory_, device_, readback_);
  memory_.Destroy();
  vkDestroyQueryPool(device_, timestamps_, nullptr);
  vkDestroyFence(device_, fence_, nullptr);
  vkDestroyCommandPool(device_, command_pool_, nullptr);
  timestamps_ = VK_NULL_HANDLE;
  fence_ = VK_NULL_HANDLE;
  command_pool_ = VK_NULL_HANDLE;
  command_ = VK_NULL_HANDLE;
  device_ = VK_NULL_HANDLE;
}

bool GpuScene::Validate(const SceneUpdate& update, std::string& detail) const {
  std::unordered_set<const MeshGeometry*> released;
  for (const MeshGeometry* geometry : update.geometry_releases) {
    if (!slot_of_.contains(geometry) || !released.insert(geometry).second) {
      detail = "the scene update releases geometry that is not resident";
      return false;
    }
  }
  const auto resident = [&](const MeshGeometry* geometry) {
    return slot_of_.contains(geometry) && !released.contains(geometry);
  };
  std::unordered_set<const MeshGeometry*> uploaded;
  for (const auto& geometry : update.geometry_uploads) {
    if (!geometry || geometry->triangles.empty()) {
      detail = "the scene update uploads geometry without triangles";
      return false;
    }
    if (resident(geometry.get()) || !uploaded.insert(geometry.get()).second) {
      detail = "the scene update uploads geometry that is already resident";
      return false;
    }
    if (geometry->positions.size() > std::numeric_limits<std::uint32_t>::max() ||
        geometry->triangles.size() > std::numeric_limits<std::uint32_t>::max()) {
      detail = "the scene update uploads geometry larger than uint32 counts";
      return false;
    }
    if (!std::all_of(geometry->positions.begin(), geometry->positions.end(),
            [](const auto& point) {
              return std::all_of(point.begin(), point.end(),
                  [](float value) { return std::isfinite(value); });
            })) {
      detail = "the scene update uploads non-finite positions";
      return false;
    }
    for (const auto& triangle : geometry->triangles) {
      for (const std::uint32_t index : triangle) {
        if (index >= geometry->positions.size()) {
          detail = "the scene update uploads a triangle index out of range";
          return false;
        }
      }
    }
    if (!geometry->normals.empty() &&
        geometry->normals.size() != 3 * geometry->triangles.size()) {
      detail = "the scene update uploads normals that are not one per "
               "triangle corner";
      return false;
    }
    if (!std::all_of(geometry->texcoords.begin(), geometry->texcoords.end(),
            [&](const auto& set) {
              return set.second.size() == 3 * geometry->triangles.size();
            })) {
      detail = "the scene update uploads texture coordinates that are not "
               "one per triangle corner";
      return false;
    }
    if (!std::all_of(geometry->colors.begin(), geometry->colors.end(),
            [&](const auto& set) {
              return set.second.size() == 1 ||
                     set.second.size() == 3 * geometry->triangles.size();
            })) {
      detail = "the scene update uploads colours that are neither one per "
               "triangle corner nor one for the mesh";
      return false;
    }
    if (acceleration_ && geometry->triangles.size() > max_primitives_) {
      std::ostringstream message;
      message << "the scene update uploads geometry with "
              << geometry->triangles.size()
              << " triangles but a BLAS on this device holds at most "
              << max_primitives_;
      detail = message.str();
      return false;
    }
  }
  std::unordered_set<const Texture*> released_textures;
  std::unordered_set<const MeshGeometry*> replaced_sources, replaced_targets;
  for (const auto& replacement : update.geometry_replacements) {
    if (!released.contains(replacement.previous) ||
        !uploaded.contains(replacement.replacement) ||
        !replaced_sources.insert(replacement.previous).second ||
        !replaced_targets.insert(replacement.replacement).second) {
      detail = "geometry replacements must pair distinct releases and uploads";
      return false;
    }
  }
  for (const Texture* texture : update.texture_releases) {
    if (!texture_slot_of_.contains(texture) ||
        !released_textures.insert(texture).second) {
      detail = "the scene update releases a texture that is not resident";
      return false;
    }
  }
  std::unordered_set<const Texture*> uploaded_textures;
  for (const auto& texture : update.texture_uploads) {
    if (!texture || (texture_slot_of_.contains(texture.get()) && !released_textures.contains(texture.get())) ||
        !uploaded_textures.insert(texture.get()).second) {
      detail = "the scene update uploads a texture that is already resident";
      return false;
    }
    if (TextureVkFormat(texture->format) == VK_FORMAT_UNDEFINED ||
        texture->width == 0 || texture->height == 0 ||
        texture->texels.size() != TextureBytes(*texture)) {
      detail = "the scene update uploads a texture whose texels do not "
               "match its size and format";
      return false;
    }
    if (texture->width > max_texture_size_ ||
        texture->height > max_texture_size_) {
      std::ostringstream message;
      message << "the scene update uploads a " << texture->width << 'x'
              << texture->height << " texture but this device's images are "
              << "at most " << max_texture_size_ << " texels on a side";
      detail = message.str();
      return false;
    }
  }
  const std::uint64_t textures =
      static_cast<std::uint64_t>(texture_slot_of_.size()) -
      released_textures.size() + uploaded_textures.size();
  if (textures > kMaxTextures) {
    std::ostringstream message;
    message << "the scene update makes " << textures
            << " textures resident but the GPU scene holds at most "
            << kMaxTextures;
    detail = message.str();
    return false;
  }
  const auto texture_resident = [&](const Texture* texture) {
    return (texture_slot_of_.contains(texture) &&
               !released_textures.contains(texture)) ||
           uploaded_textures.contains(texture);
  };
  if (!update.instances_changed && !update.instances.empty()) {
    detail = "the scene update lists instances without replacing them";
    return false;
  }
  if (update.instances.size() > std::numeric_limits<std::uint32_t>::max()) {
    detail = "the scene update has more instances than uint32 counts";
    return false;
  }
  if (update.materials_changed == update.materials.empty()) {
    detail = update.materials_changed
                 ? "the scene update's material table has no default material"
                 : "the scene update lists materials without replacing them";
    return false;
  }
  if (update.materials.size() > std::numeric_limits<std::uint32_t>::max()) {
    detail = "the scene update has more materials than uint32 counts";
    return false;
  }
  if (!std::all_of(update.materials.begin(), update.materials.end(),
          ValidMaterial)) {
    detail = "the scene update has a material value out of range";
    return false;
  }
  // The table after this plan must sample only resident textures, whether
  // the plan replaces it or not.
  const std::vector<SceneMaterial>& table =
      update.materials_changed ? update.materials : material_table_;
  for (const SceneMaterial& entry : table) {
    const auto inputs = TextureInputs(entry.material);
    for (std::size_t index = 0; index < inputs.size(); ++index) {
      const Texture* texture = entry.textures[index];
      if (texture != nullptr &&
          (!inputs[index]->has_value() || !texture_resident(texture))) {
        detail = "a material samples a texture that is not resident";
        return false;
      }
    }
  }
  const std::size_t material_count = table.size();
  for (const SceneInstance& instance : update.instances) {
    if (!resident(instance.geometry) && !uploaded.contains(instance.geometry)) {
      detail = "a scene instance references geometry that is not resident";
      return false;
    }
    if (instance.material >= material_count) {
      detail = "a scene instance references a material outside the table";
      return false;
    }
    if (instance.texcoords != kNoTexcoords &&
        instance.texcoords >= instance.geometry->texcoords.size()) {
      detail = "a scene instance reads a texture-coordinate set its geometry "
               "does not have";
      return false;
    }
    if (instance.colors != kNoColors &&
        instance.colors >= instance.geometry->colors.size()) {
      detail = "a scene instance reads a colour set its geometry does not have";
      return false;
    }
  }
  if (!update.instances_changed && material_count < materials_used_) {
    detail = "the scene update's material table drops materials that the "
             "instances use";
    return false;
  }
  if (update.environment_changed && !ValidRadiance(update.environment)) {
    detail = "the scene update's environment radiance is negative or not "
             "finite";
    return false;
  }
  if (update.environment_map) {
    const SceneEnvironmentMap& map = *update.environment_map;
    if (!update.environment_changed) {
      detail = "the scene update has an environment image without changing "
               "the environment";
      return false;
    }
    if (map.texture == nullptr || !texture_resident(map.texture)) {
      detail = "the environment image's texture is not resident";
      return false;
    }
    if (!ValidRadiance(map.scale) ||
        !EnvironmentFrame(map.world_from_environment)) {
      detail = "the environment image's scale or frame is out of range";
      return false;
    }
  }
  if (!update.lights_changed && !update.lights.empty()) {
    detail = "the scene update lists lights without replacing them";
    return false;
  }
  if (!std::all_of(update.lights.begin(), update.lights.end(), ValidLight)) {
    detail = "the scene update has a light value out of range";
    return false;
  }
  if (acceleration_ && update.instances.size() > max_instances_) {
    std::ostringstream message;
    message << "the scene update has " << update.instances.size()
            << " instances but a TLAS on this device holds at most "
            << max_instances_;
    detail = message.str();
    return false;
  }
  return true;
}

void GpuScene::Release(const MeshGeometry* geometry) {
  const auto found = slot_of_.find(geometry);
  const std::uint32_t slot = found->second;
  stats_.geometry_bytes -= slots_[slot].buffer.size;
  stats_.acceleration_bytes -= slots_[slot].blas.buffer.size;
  // Render waits for its frame before returning, so no submission still
  // reads this buffer. A TLAS instance that referenced the BLAS is gone from
  // the plan's instances, so this plan rebuilds the TLAS before any use.
  DestroyAccelerationStructure(slots_[slot].blas);
  DestroyBuffer(memory_, device_, slots_[slot].buffer);
  slots_[slot] = Geometry{};
  free_slots_.insert(slot);
  slot_of_.erase(found);
  ++stats_.geometry_releases;
}

void GpuScene::Release(const Texture* texture) {
  const auto found = texture_slot_of_.find(texture);
  const std::uint32_t slot = found->second;
  stats_.texture_bytes -= textures_[slot].bytes;
  // As for geometry, no submission still samples it. A material that did is
  // rewritten by this plan, and the scene passes leave its descriptor
  // unread.
  DestroyTexture(textures_[slot]);
  free_texture_slots_.insert(slot);
  texture_slot_of_.erase(found);
  ++texture_generation_;
  ++stats_.texture_releases;
}

bool GpuScene::CreateTexture(const Texture& source, GpuTexture& texture,
    std::string& detail) {
  const VkFormat format = TextureVkFormat(source.format);
  VkImageCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  create.imageType = VK_IMAGE_TYPE_2D;
  create.format = format;
  create.extent = {source.width, source.height, 1};
  create.mipLevels = 1;
  create.arrayLayers = 1;
  create.samples = VK_SAMPLE_COUNT_1_BIT;
  create.tiling = VK_IMAGE_TILING_OPTIMAL;
  // Transfer source serves ReadBack.
  create.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  create.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (!VulkanOk(vkCreateImage(device_, &create, nullptr, &texture.image),
          "vkCreateImage(texture)", detail)) {
    DestroyTexture(texture);
    return false;
  }
  VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
  VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
  requirements.pNext = &dedicated;
  VkImageMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
  info.image = texture.image;
  vkGetImageMemoryRequirements2(device_, &info, &requirements);
  if (!memory_.Allocate(requirements.memoryRequirements,
          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, VK_NULL_HANDLE,
          dedicated.requiresDedicatedAllocation ? texture.image : VK_NULL_HANDLE,
          true, texture.allocation, detail) ||
      !VulkanOk(vkBindImageMemory(device_, texture.image, texture.allocation.memory,
                    texture.allocation.offset),
          "vkBindImageMemory(texture)", detail)) {
    DestroyTexture(texture);
    return false;
  }
  VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view.image = texture.image;
  view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view.format = format;
  view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  view.subresourceRange.levelCount = 1;
  view.subresourceRange.layerCount = 1;
  if (!VulkanOk(vkCreateImageView(device_, &view, nullptr, &texture.view),
          "vkCreateImageView(texture)", detail)) {
    DestroyTexture(texture);
    return false;
  }
  texture.bytes = TextureBytes(source);
  return true;
}

void GpuScene::DestroyTexture(GpuTexture& texture) {
  vkDestroyImageView(device_, texture.view, nullptr);
  vkDestroyImage(device_, texture.image, nullptr);
  memory_.Release(texture.allocation);
  texture = GpuTexture{};
}

std::vector<VkImageView> GpuScene::TextureViews() const {
  std::vector<VkImageView> views;
  views.reserve(textures_.size());
  for (const GpuTexture& texture : textures_) {
    views.push_back(texture.view);
  }
  return views;
}

bool GpuScene::CreateDeviceBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
    DeviceBuffer& buffer, std::string& detail) {
  if (!CreateBuffer(memory_, device_, size, usage,
          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, buffer, detail)) {
    DestroyBuffer(memory_, device_, buffer);
    return false;
  }
  return true;
}

bool GpuScene::CreateAccelerationStructure(VkAccelerationStructureTypeKHR type,
    VkDeviceSize size, AccelerationStructure& structure, std::string& detail) {
  if (!CreateDeviceBuffer(size,
          VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
          structure.buffer, detail)) {
    return false;
  }
  VkAccelerationStructureCreateInfoKHR create{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
  create.buffer = structure.buffer.buffer;
  create.size = size;
  create.type = type;
  if (!VulkanOk(create_acceleration_(device_, &create, nullptr,
                    &structure.handle),
          "vkCreateAccelerationStructureKHR", detail)) {
    DestroyAccelerationStructure(structure);
    return false;
  }
  VkAccelerationStructureDeviceAddressInfoKHR address{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
  address.accelerationStructure = structure.handle;
  structure.address = acceleration_address_(device_, &address);
  return true;
}

void GpuScene::DestroyAccelerationStructure(AccelerationStructure& structure) {
  if (structure.handle != VK_NULL_HANDLE) {
    destroy_acceleration_(device_, structure.handle, nullptr);
  }
  DestroyBuffer(memory_, device_, structure.buffer);
  structure = AccelerationStructure{};
}

bool GpuScene::EnsureStaging(VkDeviceSize size, std::string& detail) {
  if (staging_.size >= size) {
    return true;
  }
  const VkDeviceSize capacity = std::max(size, staging_.size * 2);
  DestroyBuffer(memory_, device_, staging_);
  if (!CreateBuffer(memory_, device_, capacity,
          VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, staging_, detail)) {
    DestroyBuffer(memory_, device_, staging_);
    return false;
  }
  return true;
}

// Grow-only. The buffer carries one alignment of slack, so the aligned base
// address still has `size` bytes behind it.
bool GpuScene::EnsureScratch(VkDeviceSize size, std::string& detail) {
  const VkDeviceSize needed = size + scratch_alignment_;
  if (scratch_.size >= needed) {
    return true;
  }
  const VkDeviceSize capacity = std::max(needed, scratch_.size * 2);
  DestroyBuffer(memory_, device_, scratch_);
  return CreateDeviceBuffer(capacity,
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
          VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
      scratch_, detail);
}

bool GpuScene::Flush(const DeviceBuffer& buffer, std::string& detail) {
  if (buffer.coherent) {
    return true;
  }
  VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  range.memory = buffer.allocation.memory;
  range.offset = buffer.allocation.offset;
  range.size = buffer.allocation.size;
  return VulkanOk(vkFlushMappedMemoryRanges(device_, 1, &range),
      "vkFlushMappedMemoryRanges(scene)", detail);
}

bool GpuScene::BeginCommands(std::string& detail) {
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  return VulkanOk(vkBeginCommandBuffer(command_, &begin),
      "vkBeginCommandBuffer(scene)", detail);
}

bool GpuScene::SubmitAndWait(std::string& detail) {
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &command_;
  return VulkanOk(vkEndCommandBuffer(command_), "vkEndCommandBuffer(scene)",
             detail) &&
         VulkanOk(vkResetFences(device_, 1, &fence_), "vkResetFences(scene)",
             detail) &&
         VulkanOk(vkQueueSubmit(queue_, 1, &submit, fence_),
             "vkQueueSubmit(scene)", detail) &&
         VulkanOk(vkWaitForFences(device_, 1, &fence_, VK_TRUE,
                      10'000'000'000ULL),
             "vkWaitForFences(scene)", detail);
}

bool GpuScene::Apply(const SceneUpdate& update, std::string& detail) {
  timings_ = GpuSceneTimings{};
  if (!Validate(update, detail)) {
    return false;
  }
  stats_.source_revision = update.source_revision;
  // The image's buffer and the light table follow a change of the image,
  // not of the constant radiance.
  const bool map_changed =
      update.environment_changed && update.environment_map != environment_map_;
  if (update.environment_changed) {
    // Host state: the scene pass reads it with each frame's constants.
    environment_ = update.environment;
    environment_map_ = update.environment_map;
  }
  if (update.materials_changed) {
    material_table_ = update.materials;
    materials_current_ = false;
  }
  if (update.instances_changed) {
    scene_instances_ = update.instances;
  }
  if (update.lights_changed) {
    scene_lights_ = update.lights;
  }
  // Only instances read the table, so it waits for the first of them.
  const bool has_instances = update.instances_changed
                                 ? !update.instances.empty()
                                 : instance_count_ != 0;
  const bool write_materials = !materials_current_ && has_instances;
  if (update.geometry_releases.empty() && update.geometry_uploads.empty() &&
      update.texture_releases.empty() && update.texture_uploads.empty() &&
      !update.instances_changed && !write_materials &&
      !update.lights_changed && !map_changed) {
    return true;
  }
  // Retain compatible geometry in its slot before applying ordinary releases.
  // The immutable CPU sources change identity; their GPU storage and BLAS do
  // not. Exact indices and vertex count are required by Vulkan's update rules.
  // A retained geometry with an unchanged layout stages only its changed
  // sections; one whose layout changed is staged whole.
  std::unordered_map<const MeshGeometry*, std::uint32_t> retained;
  std::unordered_map<const MeshGeometry*, std::vector<GeometrySection>> changed;
  std::unordered_set<const MeshGeometry*> retained_sources;
  std::unordered_set<std::uint64_t> changed_blas;
  for (const auto& replacement : update.geometry_replacements) {
    const auto& previous = *replacement.previous;
    const auto& next = *replacement.replacement;
    if (previous.positions.size() != next.positions.size() ||
        previous.triangles != next.triangles) {
      continue;
    }
    const auto slot = slot_of_.at(replacement.previous);
    retained.emplace(replacement.replacement, slot);
    retained_sources.insert(replacement.previous);
    const bool moved = previous.positions != next.positions;
    if (moved) {
      changed_blas.insert(slots_[slot].blas_id);
    }
    const GeometryLayout layout = LayOut(next, index_alignment_);
    if (layout == LayOut(previous, index_alignment_)) {
      changed.emplace(replacement.replacement,
          ChangedSections(previous, next, layout, moved));
    }
    ++stats_.geometry_releases;
  }
  for (const auto* source : retained_sources) {
    slot_of_.erase(source);
  }
  for (const MeshGeometry* geometry : update.geometry_releases) {
    if (!retained_sources.contains(geometry)) {
      Release(geometry);
    }
  }
  for (const auto& [source, slot] : retained) {
    slot_of_[source] = slot;
  }
  for (const Texture* texture : update.texture_releases) {
    Release(texture);
  }

  // Staging holds the texture uploads, the geometry uploads, the instance
  // records, the material table, then the TLAS build input.
  VkDeviceSize staging_bytes = 0;
  for (const auto& texture : update.texture_uploads) {
    staging_bytes = AlignUp(staging_bytes, kTexelAlignment) +
                    TextureBytes(*texture);
  }
  staging_bytes = AlignUp(staging_bytes, kTexelAlignment);
  for (const auto& geometry : update.geometry_uploads) {
    const auto sections = changed.find(geometry.get());
    if (sections == changed.end()) {
      staging_bytes += LayOut(*geometry, index_alignment_).size;
      continue;
    }
    for (const GeometrySection& section : sections->second) {
      staging_bytes += section.size;
    }
  }
  const VkDeviceSize instance_bytes =
      update.instances.size() * kInstanceBytes;
  const std::size_t binding_count =
      write_materials ? MaterialBindingCount(material_table_) : 0;
  const VkDeviceSize record_bytes =
      write_materials ? material_table_.size() * kMaterialBytes : 0;
  const VkDeviceSize material_bytes =
      record_bytes + binding_count * kBindingBytes;
  // A rewrite that keeps every instance's BLAS and transform, such as a
  // material binding change, leaves the TLAS as it is.
  bool tlas_current =
      tlas_built_ && update.instances.size() == tlas_blas_ids_.size();
  for (std::size_t index = 0; tlas_current && index < update.instances.size();
      ++index) {
    const SceneInstance& instance = update.instances[index];
    const auto found = slot_of_.find(instance.geometry);
    tlas_current = found != slot_of_.end() &&
                   slots_[found->second].blas_id == tlas_blas_ids_[index] &&
                   !changed_blas.contains(slots_[found->second].blas_id) &&
                   instance.world_from_object == tlas_transforms_[index];
  }
  const bool build_tlas =
      acceleration_ && update.instances_changed && !tlas_current;
  const VkDeviceSize tlas_input_bytes =
      build_tlas ? update.instances.size() * kTlasInstanceBytes : 0;
  // The environment image's distribution, built on the host from its texels.
  EnvironmentDistribution environment;
  VkDeviceSize environment_bytes = 0;
  if (map_changed && environment_map_) {
    environment = BuildEnvironmentDistribution(
        *environment_map_->texture, environment_map_->scale);
    if (environment.mean > 0.0)
      environment_bytes = EnvironmentBytes(environment);
  }
  if (map_changed)
    environment_mean_ = environment.mean;
  // Emission depends on the instances' geometry, transforms and materials,
  // and on the lights and the environment image; distant lights' and the
  // image's weights on the scene's extent.
  const bool write_lights = update.instances_changed || write_materials ||
                            update.lights_changed || map_changed;
  LightTable light_table;
  VkDeviceSize light_entries_offset = 0;
  VkDeviceSize analytic_offset = 0;
  VkDeviceSize light_nodes_offset = 0;
  VkDeviceSize light_bytes = 0;
  if (write_lights) {
    light_table = BuildLightTable(
        scene_instances_, material_table_, scene_lights_, environment_mean_);
    light_entries_offset =
        AlignUp(light_table.offsets.size() * sizeof(std::uint32_t), kLightBytes);
    analytic_offset =
        light_entries_offset + light_table.lights.size() * kLightBytes;
    light_nodes_offset = analytic_offset +
                         light_table.analytic.size() * kAnalyticLightBytes;
    light_bytes = light_nodes_offset +
                  light_table.nodes.size() * sizeof(GpuLightNode) +
                  light_table.distant.size() * sizeof(std::uint32_t);
  }
  staging_bytes += instance_bytes + material_bytes + tlas_input_bytes +
                   light_bytes + environment_bytes;
  if (staging_bytes != 0 && !EnsureStaging(staging_bytes, detail)) {
    return false;
  }

  // Transfer source serves ReadBack.
  VkBufferUsageFlags geometry_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  if (acceleration_) {
    geometry_usage |=
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  }
  // Each new geometry gets a BLAS, built from its buffer. Every build has
  // its own scratch range, so one command records them all.
  struct BlasBuild {
    VkAccelerationStructureGeometryKHR geometry{};
    VkAccelerationStructureBuildGeometryInfoKHR info{};
    VkAccelerationStructureBuildRangeInfoKHR range{};
    VkDeviceSize scratch_offset = 0;
  };
  std::vector<BlasBuild> blas_builds;
  blas_builds.reserve(update.geometry_uploads.size());
  VkDeviceSize blas_scratch = 0;

  auto* staging = static_cast<std::uint8_t*>(staging_.mapped);
  VkDeviceSize offset = 0;
  std::vector<std::pair<VkImage, VkBufferImageCopy>> texture_copies;
  for (const auto& source : update.texture_uploads) {
    GpuTexture texture;
    if (!CreateTexture(*source, texture, detail)) {
      return false;
    }
    texture.source = source;
    offset = AlignUp(offset, kTexelAlignment);
    std::memcpy(staging + offset, source->texels.data(), texture.bytes);
    VkBufferImageCopy region{};
    region.bufferOffset = offset;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {source->width, source->height, 1};
    texture_copies.push_back({texture.image, region});
    offset += texture.bytes;
    stats_.texture_bytes += texture.bytes;
    std::uint32_t slot = 0;
    if (free_texture_slots_.empty()) {
      slot = static_cast<std::uint32_t>(textures_.size());
      textures_.push_back(std::move(texture));
    } else {
      slot = *free_texture_slots_.begin();
      free_texture_slots_.erase(free_texture_slots_.begin());
      textures_[slot] = std::move(texture);
    }
    texture_slot_of_[source.get()] = slot;
    ++texture_generation_;
    ++stats_.texture_uploads;
  }
  offset = AlignUp(offset, kTexelAlignment);
  std::vector<std::pair<VkBuffer, VkBufferCopy>> copies;
  for (const auto& source : update.geometry_uploads) {
    const auto retained_slot = retained.find(source.get());
    const bool reuse = retained_slot != retained.end();
    // Keep ownership in slots_ on every failure path.
    std::uint32_t slot = 0;
    if (reuse) {
      slot = retained_slot->second;
    } else if (free_slots_.empty()) {
      slot = static_cast<std::uint32_t>(slots_.size());
      slots_.emplace_back();
    } else {
      slot = *free_slots_.begin();
      free_slots_.erase(free_slots_.begin());
    }
    Geometry& geometry = slots_[slot];
    const bool refit = reuse && changed_blas.contains(geometry.blas_id);
    geometry.source = source;
    geometry.vertex_count = static_cast<std::uint32_t>(source->positions.size());
    geometry.triangle_count =
        static_cast<std::uint32_t>(source->triangles.size());
    const VkDeviceSize position_bytes = geometry.vertex_count * kVec3Bytes;
    const VkDeviceSize triangle_bytes = geometry.triangle_count * kVec3Bytes;
    const GeometryLayout layout = LayOut(*source, index_alignment_);
    geometry.index_offset = layout.index_offset;
    geometry.normal_offset = layout.normal_offset;
    geometry.texcoord_offsets = layout.texcoord_offsets;
    geometry.color_offsets = layout.color_offsets;
    geometry.color_counts.clear();
    for (const auto& [name, colors] : source->colors) {
      (void)name;
      geometry.color_counts.push_back(static_cast<std::uint32_t>(colors.size()));
    }
    const VkDeviceSize size = layout.size;
    stats_.geometry_bytes -= geometry.buffer.size;
    if (geometry.buffer.size < size) {
      DestroyBuffer(memory_, device_, geometry.buffer);
      if (!CreateDeviceBuffer(size, geometry_usage, geometry.buffer, detail)) {
        return false;
      }
    }
    if (const auto sections = changed.find(source.get());
        sections != changed.end()) {
      for (const GeometrySection& section : sections->second) {
        std::memcpy(staging + offset, section.data, section.size);
        copies.push_back({geometry.buffer.buffer,
            VkBufferCopy{offset, section.offset, section.size}});
        offset += section.size;
      }
    } else {
      // Zeroed padding keeps the device contents deterministic.
      std::memset(staging + offset, 0, size);
      std::memcpy(staging + offset, source->positions.data(), position_bytes);
      std::memcpy(staging + offset + geometry.index_offset,
          source->triangles.data(), triangle_bytes);
      if (geometry.normal_offset != 0) {
        std::memcpy(staging + offset + geometry.normal_offset,
            source->normals.data(), source->normals.size() * kVec3Bytes);
      }
      std::size_t set = 0;
      for (const auto& [name, texcoords] : source->texcoords) {
        (void)name;
        std::memcpy(staging + offset + geometry.texcoord_offsets[set++],
            texcoords.data(), texcoords.size() * kVec2Bytes);
      }
      set = 0;
      for (const auto& [name, colors] : source->colors) {
        (void)name;
        std::memcpy(staging + offset + geometry.color_offsets[set++],
            colors.data(), colors.size() * kVec3Bytes);
      }
      copies.push_back({geometry.buffer.buffer, VkBufferCopy{offset, 0, size}});
      offset += size;
    }

    if (acceleration_ && (!reuse || refit)) {
      BlasBuild& build = blas_builds.emplace_back();
      build.geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
      build.geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
      // A geometry can be shared by opaque and alpha materials, and material
      // edits must not rebuild its BLAS. Let the query test every candidate.
      // A fractional coverage test must run only once per intersection.
      build.geometry.flags = VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
      VkAccelerationStructureGeometryTrianglesDataKHR& triangles =
          build.geometry.geometry.triangles;
      triangles.sType =
          VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
      triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
      triangles.vertexData.deviceAddress = geometry.buffer.address;
      triangles.vertexStride = kVec3Bytes;
      triangles.maxVertex = geometry.vertex_count - 1;
      triangles.indexType = VK_INDEX_TYPE_UINT32;
      triangles.indexData.deviceAddress =
          geometry.buffer.address + geometry.index_offset;
      build.info.sType =
          VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
      build.info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      build.info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                         VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
      build.info.mode = refit ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
                              : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
      build.info.geometryCount = 1;
      // Stable: `blas_builds` never reallocates.
      build.info.pGeometries = &build.geometry;
      build.range.primitiveCount = geometry.triangle_count;
      VkAccelerationStructureBuildSizesInfoKHR sizes{
          VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
      build_sizes_(device_, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
          &build.info, &geometry.triangle_count, &sizes);
      if (!reuse && !CreateAccelerationStructure(
                        VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                        sizes.accelerationStructureSize, geometry.blas, detail)) {
        return false;
      }
      build.info.dstAccelerationStructure = geometry.blas.handle;
      build.info.srcAccelerationStructure = refit ? geometry.blas.handle : VK_NULL_HANDLE;
      build.scratch_offset = blas_scratch;
      blas_scratch += AlignUp(refit ? sizes.updateScratchSize : sizes.buildScratchSize,
          scratch_alignment_);
      if (refit) {
        ++stats_.blas_updates;
      } else {
        geometry.blas_id = next_blas_id_++;
        stats_.acceleration_bytes += geometry.blas.buffer.size;
        ++stats_.blas_builds;
      }
    }
    slot_of_[source.get()] = slot;
    stats_.geometry_bytes += geometry.buffer.size;
    ++stats_.geometry_uploads;
  }

  VkAccelerationStructureGeometryKHR tlas_geometry{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
  VkAccelerationStructureBuildGeometryInfoKHR tlas_info{
      VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
  VkAccelerationStructureBuildRangeInfoKHR tlas_range{};
  VkDeviceSize tlas_scratch = 0;
  if (update.instances_changed) {
    if (instance_bytes > instances_.size) {
      const VkDeviceSize capacity =
          std::max(instance_bytes, instances_.size * 2);
      DestroyBuffer(memory_, device_, instances_);
      // The scene pass reads the records through their device address.
      VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      if (acceleration_) {
        usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
      }
      if (!CreateDeviceBuffer(capacity, usage, instances_, detail)) {
        return false;
      }
    }
    for (std::size_t index = 0; index < update.instances.size(); ++index) {
      const SceneInstance& instance = update.instances[index];
      GpuInstanceRecord record{};
      std::copy(instance.world_from_object.begin(),
          instance.world_from_object.end(), record.world_from_object);
      record.geometry_slot = slot_of_.at(instance.geometry);
      const Geometry& geometry = slots_[record.geometry_slot];
      if (geometry.buffer.address != 0) {
        record.positions = geometry.buffer.address;
        record.triangles = geometry.buffer.address + geometry.index_offset;
        if (geometry.normal_offset != 0) {
          record.normals = geometry.buffer.address + geometry.normal_offset;
        }
        if (instance.texcoords != kNoTexcoords) {
          record.texcoords = geometry.buffer.address +
                             geometry.texcoord_offsets[instance.texcoords];
        }
        if (instance.colors != kNoColors) {
          record.colors = geometry.buffer.address +
                          geometry.color_offsets[instance.colors];
          record.colors_constant = geometry.color_counts[instance.colors] == 1;
        }
      }
      record.material_slot = instance.material;
      record.texcoord_set = instance.texcoords;
      record.color_set = instance.colors;
      std::memcpy(staging + offset + index * kInstanceBytes, &record,
          kInstanceBytes);
    }
    if (instance_bytes != 0) {
      copies.push_back(
          {instances_.buffer, VkBufferCopy{offset, 0, instance_bytes}});
    }
    offset += instance_bytes;
    instance_count_ = static_cast<std::uint32_t>(update.instances.size());
    materials_used_ = 0;
    for (const SceneInstance& instance : update.instances) {
      materials_used_ = std::max(materials_used_, instance.material + 1);
    }
    ++stats_.instance_writes;
  }

  if (write_materials) {
    if (material_bytes > materials_.size) {
      const VkDeviceSize capacity =
          std::max(material_bytes, materials_.size * 2);
      DestroyBuffer(memory_, device_, materials_);
      // The scene pass reads the table through its device address.
      VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      if (acceleration_) {
        usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
      }
      if (!CreateDeviceBuffer(capacity, usage, materials_, detail)) {
        return false;
      }
    }
    std::uint32_t binding = 0;
    for (std::size_t index = 0; index < material_table_.size(); ++index) {
      const SceneMaterial& entry = material_table_[index];
      const Material& material = entry.material;
      const MaterialGeometry& geometry = material.geometry;
      GpuMaterialRecord record{};
      record.model_flags = static_cast<std::uint32_t>(material.Model());
      record.lookup_base = binding;
      record.geometry_coverage[0] = geometry.texcoord_fallback[0];
      record.geometry_coverage[1] = geometry.texcoord_fallback[1];
      record.geometry_coverage[2] = geometry.opacity;
      record.geometry_coverage[3] = geometry.opacity_threshold;
      std::copy(geometry.normal.begin(), geometry.normal.end(),
          record.geometry_normal);
      if (const auto* gltf = std::get_if<GltfPbr>(&material.surface)) {
        std::copy(gltf->base_color.value.begin(),
            gltf->base_color.value.end(), record.parameters[0]);
        record.parameters[0][3] = gltf->roughness.value;
        std::copy(gltf->emissive.value.begin(), gltf->emissive.value.end(),
            record.parameters[1]);
        record.parameters[1][3] = gltf->metallic.value;
        record.parameters[2][0] = gltf->emissive_strength;
        // The dielectric's reflectance at normal incidence, in double so
        // that the default index gives the float nearest 0.04.
        const double root = (1.0 - double(gltf->ior)) / (1.0 + double(gltf->ior));
        record.parameters[2][1] = static_cast<float>(root * root);
        record.parameters[2][2] = gltf->specular.value;
        record.parameters[2][3] = gltf->transmission.value;
        std::copy(gltf->specular_color.value.begin(),
            gltf->specular_color.value.end(), record.parameters[3]);
        record.parameters[3][3] = gltf->clearcoat.value;
        std::copy(gltf->sheen_color.value.begin(),
            gltf->sheen_color.value.end(), record.parameters[4]);
        record.parameters[4][3] = gltf->sheen_roughness.value;
        record.parameters[5][0] = gltf->clearcoat_roughness.value;
        record.parameters[5][1] = gltf->ior;
      } else if (const auto* open = std::get_if<OpenPbr>(&material.surface)) {
        std::copy(open->base_color.begin(), open->base_color.end(), record.parameters[0]);
        record.parameters[0][3] = open->base_weight;
        std::copy(open->specular_color.begin(), open->specular_color.end(), record.parameters[1]);
        record.parameters[1][3] = open->specular_weight;
        std::copy(open->transmission_color.begin(), open->transmission_color.end(), record.parameters[2]);
        record.parameters[2][3] = open->transmission_weight;
        std::copy(open->fuzz_color.begin(), open->fuzz_color.end(), record.parameters[3]);
        record.parameters[3][3] = open->fuzz_weight;
        std::copy(open->coat_color.begin(), open->coat_color.end(), record.parameters[4]);
        record.parameters[4][3] = open->coat_weight;
        record.parameters[5][0] = open->base_diffuse_roughness;
        record.parameters[5][1] = open->base_metalness;
        record.parameters[5][2] = open->specular_roughness;
        record.parameters[5][3] = open->specular_ior;
        record.parameters[6][0] = open->fuzz_roughness;
        record.parameters[6][1] = open->coat_roughness;
        record.parameters[6][2] = open->coat_ior;
        record.parameters[6][3] = open->coat_darkening;
        record.parameters[7][0] = open->transmission_depth;
      } else if (const auto* m = std::get_if<StandardSurface>(&material.surface)) {
        if (m->thin_walled) record.model_flags |= kStandardThinWalled << kMaterialFlagShift;
        std::copy(m->base_color.value.begin(), m->base_color.value.end(), record.parameters[0]);
        record.parameters[0][3] = m->base.value;
        std::copy(m->specular_color.value.begin(), m->specular_color.value.end(), record.parameters[1]);
        record.parameters[1][3] = m->specular.value;
        std::copy(m->transmission_color.value.begin(), m->transmission_color.value.end(), record.parameters[2]);
        record.parameters[2][3] = m->transmission.value;
        std::copy(m->sheen_color.value.begin(), m->sheen_color.value.end(), record.parameters[3]);
        record.parameters[3][3] = m->sheen.value;
        std::copy(m->coat_color.value.begin(), m->coat_color.value.end(), record.parameters[4]);
        record.parameters[4][3] = m->coat.value;
        std::copy(m->emission_color.value.begin(), m->emission_color.value.end(), record.parameters[5]);
        record.parameters[5][3] = m->emission.value;
        record.parameters[6][0] = m->diffuse_roughness.value;
        record.parameters[6][1] = m->metalness.value;
        record.parameters[6][2] = m->specular_roughness.value;
        record.parameters[6][3] = m->specular_ior;
        record.parameters[7][0] = m->sheen_roughness.value;
        record.parameters[7][1] = m->coat_roughness.value;
        record.parameters[7][2] = m->coat_ior;
        record.parameters[7][3] = m->transmission_extra_roughness;
        record.parameters[8][0] = m->coat_affect_color;
        record.parameters[8][1] = m->coat_affect_roughness;
        const auto reflectance = [](double ior) {
          const double root = (ior - 1.0) / (ior + 1.0);
          return static_cast<float>(root * root);
        };
        record.parameters[8][2] = reflectance(m->specular_ior);
        record.parameters[8][3] = reflectance(m->coat_ior);
      } else {
        const PreviewSurface& preview = Preview(material);
        record.model_flags |=
            ((preview.use_specular_workflow ? kPreviewSpecularWorkflow : 0U) |
                (preview.thin_walled ? kPreviewThinWalled : 0U))
            << kMaterialFlagShift;
        std::copy(preview.base_color.begin(), preview.base_color.end(),
            record.parameters[0]);
        record.parameters[0][3] = preview.roughness;
        std::copy(preview.emission.begin(), preview.emission.end(),
            record.parameters[1]);
        record.parameters[1][3] = preview.metallic;
        std::copy(preview.specular_color.begin(),
            preview.specular_color.end(), record.parameters[2]);
        record.parameters[2][3] = preview.ior;
        std::copy(preview.transmission_color.begin(),
            preview.transmission_color.end(), record.parameters[3]);
        record.parameters[3][3] = preview.transmission;
      }
      const auto inputs = TextureInputs(material);
      for (std::size_t input = 0; input < inputs.size(); ++input) {
        if (!inputs[input]->has_value()) {
          continue;
        }
        record.textured[input / 32] |= 1U << (input % 32);
        GpuTextureInputRecord lookup{};
        const TextureInput& source = **inputs[input];
        lookup.channel = source.channel;
        lookup.sampler = static_cast<std::uint32_t>(source.wrap_s) * 4 +
                         static_cast<std::uint32_t>(source.wrap_t);
        std::copy(source.scale.begin(), source.scale.end(), lookup.scale);
        std::copy(source.bias.begin(), source.bias.end(), lookup.bias);
        std::copy(source.fallback.begin(), source.fallback.end(),
            lookup.fallback);
        std::copy(source.st_transform.begin(), source.st_transform.begin() + 3,
            lookup.st_s);
        std::copy(source.st_transform.begin() + 3, source.st_transform.end(),
            lookup.st_t);
        if (entry.textures[input] == nullptr) {
          lookup.mode = kFallbackLookup;
        } else {
          lookup.mode = kTextureLookup;
          lookup.texture = texture_slot_of_.at(entry.textures[input]);
        }
        std::memcpy(staging + offset + record_bytes + binding * kBindingBytes,
            &lookup, kBindingBytes);
        ++binding;
      }
      std::memcpy(staging + offset + index * kMaterialBytes, &record,
          kMaterialBytes);
    }
    copies.push_back(
        {materials_.buffer, VkBufferCopy{offset, 0, material_bytes}});
    offset += material_bytes;
    material_count_ = static_cast<std::uint32_t>(material_table_.size());
    material_binding_count_ = static_cast<std::uint32_t>(binding_count);
    materials_current_ = true;
    ++stats_.material_writes;
  }

  if (write_lights) {
    // At least one entry's room, so the table has an address with no
    // instances.
    const VkDeviceSize capacity_needed = std::max(light_bytes, kLightBytes);
    if (capacity_needed > lights_.size) {
      const VkDeviceSize capacity =
          std::max(capacity_needed, lights_.size * 2);
      DestroyBuffer(memory_, device_, lights_);
      VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      if (acceleration_) {
        usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
      }
      if (!CreateDeviceBuffer(capacity, usage, lights_, detail)) {
        return false;
      }
    }
    if (light_bytes != 0) {
      std::memset(staging + offset, 0, light_entries_offset);
      std::memcpy(staging + offset, light_table.offsets.data(),
          light_table.offsets.size() * sizeof(std::uint32_t));
      std::memcpy(staging + offset + light_entries_offset,
          light_table.lights.data(), light_table.lights.size() * kLightBytes);
      std::memcpy(staging + offset + analytic_offset,
          light_table.analytic.data(),
          light_table.analytic.size() * kAnalyticLightBytes);
      std::memcpy(staging + offset + light_nodes_offset,
          light_table.nodes.data(),
          light_table.nodes.size() * sizeof(GpuLightNode));
      std::memcpy(staging + offset + light_nodes_offset +
                      light_table.nodes.size() * sizeof(GpuLightNode),
          light_table.distant.data(),
          light_table.distant.size() * sizeof(std::uint32_t));
      copies.push_back({lights_.buffer, VkBufferCopy{offset, 0, light_bytes}});
    }
    offset += light_bytes;
    light_entries_offset_ = light_entries_offset;
    light_count_ = static_cast<std::uint32_t>(light_table.lights.size());
    analytic_offset_ = analytic_offset;
    analytic_count_ = static_cast<std::uint32_t>(light_table.analytic.size());
    light_node_count_ = static_cast<std::uint32_t>(light_table.nodes.size());
    distant_count_ = static_cast<std::uint32_t>(light_table.distant.size());
    light_nodes_offset_ =
        light_node_count_ + distant_count_ == 0 ? 0 : light_nodes_offset;
    stats_.light_hierarchy_bytes = light_bytes - light_nodes_offset;
    emissive_triangles_ = light_table.emissive_triangles;
    environment_selection_ = light_table.environment_pdf;
    stats_.light_bytes = light_bytes;
    ++stats_.light_writes;
  }

  if (map_changed) {
    environment_lit_ = environment_bytes != 0;
    if (environment_bytes > environment_buffer_.size) {
      const VkDeviceSize capacity =
          std::max(environment_bytes, environment_buffer_.size * 2);
      DestroyBuffer(memory_, device_, environment_buffer_);
      VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      if (acceleration_) {
        usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
      }
      if (!CreateDeviceBuffer(capacity, usage, environment_buffer_, detail)) {
        environment_lit_ = false;
        return false;
      }
    }
    if (environment_lit_) {
      GpuEnvironmentRecord record{};
      const auto axes =
          *EnvironmentFrame(environment_map_->world_from_environment);
      for (std::size_t axis = 0; axis < 3; ++axis) {
        for (std::size_t c = 0; c < 3; ++c)
          record.environment_from_world[axis][c] =
              static_cast<float>(axes[axis][c]);
      }
      std::copy(environment_map_->scale.begin(), environment_map_->scale.end(),
          record.scale);
      record.texture = texture_slot_of_.at(environment_map_->texture);
      // Repeat across longitudes, clamp at the poles: wrap_s * 4 + wrap_t.
      record.sampler = static_cast<std::uint32_t>(TextureWrap::Repeat) * 4 +
                       static_cast<std::uint32_t>(TextureWrap::Clamp);
      record.columns = environment.columns;
      record.rows = environment.rows;
      std::uint8_t* target = staging + offset;
      std::memcpy(target, &record, sizeof(record));
      target += sizeof(record);
      for (const auto* part : {&environment.density, &environment.marginal,
               &environment.conditional}) {
        std::memcpy(target, part->data(), part->size() * sizeof(float));
        target += part->size() * sizeof(float);
      }
      copies.push_back({environment_buffer_.buffer,
          VkBufferCopy{offset, 0, environment_bytes}});
    }
    offset += environment_bytes;
    stats_.environment_bytes = environment_bytes;
    ++stats_.environment_writes;
  }

  if (build_tlas) {
    // At least one record, so an empty TLAS still has a valid input address.
    const VkDeviceSize input_bytes =
        std::max(tlas_input_bytes, kTlasInstanceBytes);
    if (input_bytes > tlas_instances_.size) {
      const VkDeviceSize capacity =
          std::max(input_bytes, tlas_instances_.size * 2);
      DestroyBuffer(memory_, device_, tlas_instances_);
      if (!CreateDeviceBuffer(capacity,
              VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                  VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
              tlas_instances_, detail)) {
        return false;
      }
    }
    std::vector<std::uint64_t> blas_ids;
    blas_ids.reserve(update.instances.size());
    for (std::size_t index = 0; index < update.instances.size(); ++index) {
      const SceneInstance& instance = update.instances[index];
      const Geometry& geometry = slots_[slot_of_.at(instance.geometry)];
      // The instance index (InstanceId in a ray query) is the instance
      // record's index; the custom index is unused.
      VkAccelerationStructureInstanceKHR record{};
      record.transform = TlasTransform(instance.world_from_object);
      record.instanceCustomIndex = 0;
      record.mask = 0xFF;
      record.instanceShaderBindingTableRecordOffset = 0;
      record.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
      record.accelerationStructureReference = geometry.blas.address;
      std::memcpy(staging + offset + index * kTlasInstanceBytes, &record,
          kTlasInstanceBytes);
      blas_ids.push_back(geometry.blas_id);
    }
    if (tlas_input_bytes != 0) {
      copies.push_back(
          {tlas_instances_.buffer, VkBufferCopy{offset, 0, tlas_input_bytes}});
    }
    offset += tlas_input_bytes;

    tlas_geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlas_geometry.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    tlas_geometry.geometry.instances.arrayOfPointers = VK_FALSE;
    tlas_geometry.geometry.instances.data.deviceAddress =
        tlas_instances_.address;
    tlas_info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlas_info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                      VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    tlas_info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlas_info.geometryCount = 1;
    tlas_info.pGeometries = &tlas_geometry;
    const auto count = static_cast<std::uint32_t>(update.instances.size());
    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    build_sizes_(device_, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &tlas_info, &count, &sizes);
    if (tlas_.handle == VK_NULL_HANDLE ||
        tlas_.buffer.size < sizes.accelerationStructureSize) {
      stats_.acceleration_bytes -= tlas_.buffer.size;
      DestroyAccelerationStructure(tlas_);
      tlas_built_ = false;
      if (!CreateAccelerationStructure(
              VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
              sizes.accelerationStructureSize, tlas_, detail)) {
        return false;
      }
      stats_.acceleration_bytes += tlas_.buffer.size;
    }
    // Rewrites that keep every instance on the same BLAS refit the TLAS
    // for transform edits or changed BLAS bounds. Anything else rebuilds it.
    const bool refit = tlas_built_ && count != 0 && blas_ids == tlas_blas_ids_;
    if (refit) {
      tlas_info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
      tlas_info.srcAccelerationStructure = tlas_.handle;
      tlas_scratch = sizes.updateScratchSize;
      ++stats_.tlas_updates;
    } else {
      tlas_scratch = sizes.buildScratchSize;
      ++stats_.tlas_builds;
    }
    tlas_info.dstAccelerationStructure = tlas_.handle;
    tlas_range.primitiveCount = count;
    tlas_blas_ids_ = std::move(blas_ids);
    tlas_transforms_.clear();
    for (const SceneInstance& instance : update.instances) {
      tlas_transforms_.push_back(instance.world_from_object);
    }
    tlas_built_ = true;
  }

  // The TLAS build runs after the BLAS builds, so it reuses their scratch.
  const bool builds = !blas_builds.empty() || build_tlas;
  if (builds) {
    if (!EnsureScratch(std::max(blas_scratch, tlas_scratch), detail)) {
      return false;
    }
    const VkDeviceAddress scratch = AlignUp(scratch_.address, scratch_alignment_);
    for (BlasBuild& build : blas_builds) {
      build.info.scratchData.deviceAddress = scratch + build.scratch_offset;
    }
    tlas_info.scratchData.deviceAddress = scratch;
  }

  const bool copying = !copies.empty() || !texture_copies.empty();
  if (copying || builds) {
    if (!Flush(staging_, detail) || !BeginCommands(detail)) {
      return false;
    }
    // New images go to the transfer layout for their copies, then to the
    // layout the scene passes sample.
    const auto transition = [&](VkImageLayout from, VkImageLayout to,
                                VkAccessFlags source_access,
                                VkAccessFlags destination_access,
                                VkPipelineStageFlags source_stage,
                                VkPipelineStageFlags destination_stage) {
      if (texture_copies.empty()) {
        return;
      }
      std::vector<VkImageMemoryBarrier> barriers;
      for (const auto& [image, region] : texture_copies) {
        (void)region;
        VkImageMemoryBarrier& barrier = barriers.emplace_back();
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcAccessMask = source_access;
        barrier.dstAccessMask = destination_access;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.layerCount = 1;
      }
      vkCmdPipelineBarrier(command_, source_stage, destination_stage, 0, 0,
          nullptr, 0, nullptr, static_cast<std::uint32_t>(barriers.size()),
          barriers.data());
    };
    // Each phase's closing timestamp waits for the phase's commands; the
    // barriers between phases keep the next phase from starting earlier.
    const bool timed = timestamps_ != VK_NULL_HANDLE;
    const auto stamp = [&](VkPipelineStageFlagBits stage, std::uint32_t query) {
      if (timed) {
        vkCmdWriteTimestamp(command_, stage, timestamps_, query);
      }
    };
    if (timed) {
      vkCmdResetQueryPool(command_, timestamps_, 0, kTimestampCount);
    }
    stamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0);
    transition(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT);
    for (const auto& [image, region] : texture_copies) {
      vkCmdCopyBufferToImage(command_, staging_.buffer, image,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    for (const auto& [buffer, region] : copies) {
      vkCmdCopyBuffer(command_, staging_.buffer, buffer, 1, &region);
    }
    // Later submissions sample the textures or copy them back.
    transition(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    // Acceleration-structure builds and later submissions read the scene in
    // shaders, copy it back or overwrite it.
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                            VK_ACCESS_TRANSFER_READ_BIT |
                            VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0,
        nullptr);
    stamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 1);
    if (!blas_builds.empty()) {
      std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
      std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> ranges;
      for (const BlasBuild& build : blas_builds) {
        infos.push_back(build.info);
        ranges.push_back(&build.range);
      }
      build_acceleration_(command_, static_cast<std::uint32_t>(infos.size()),
          infos.data(), ranges.data());
      // The TLAS build reads the new BLASes and reuses their scratch.
      VkMemoryBarrier built{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      built.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      built.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                            VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      vkCmdPipelineBarrier(command_,
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &built,
          0, nullptr, 0, nullptr);
    }
    stamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 2);
    if (build_tlas) {
      const VkAccelerationStructureBuildRangeInfoKHR* range = &tlas_range;
      build_acceleration_(command_, 1, &tlas_info, &range);
    }
    stamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 3);
    if (builds) {
      // Later submissions trace the structures, update the TLAS and reuse
      // the scratch buffer.
      VkMemoryBarrier built{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      built.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      built.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                            VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
      vkCmdPipelineBarrier(command_,
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &built, 0, nullptr, 0,
          nullptr);
    }
    if (!SubmitAndWait(detail)) {
      return false;
    }
    ++stats_.upload_submissions;
    stats_.uploaded_bytes += offset;
    if (timed) {
      std::array<std::uint64_t, kTimestampCount> ticks{};
      if (!VulkanOk(vkGetQueryPoolResults(device_, timestamps_, 0,
                        kTimestampCount, sizeof(ticks), ticks.data(),
                        sizeof(std::uint64_t),
                        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
              "vkGetQueryPoolResults(scene)", detail)) {
        return false;
      }
      const std::uint64_t mask = timestamp_bits_ == 64
                                     ? ~std::uint64_t{0}
                                     : (std::uint64_t{1} << timestamp_bits_) - 1;
      const auto milliseconds = [&](std::size_t first) {
        return static_cast<double>((ticks[first + 1] - ticks[first]) & mask) *
               timestamp_period_ / 1'000'000.0;
      };
      timings_.available = true;
      // A phase with no commands measures only the gap between two
      // timestamps, so it reports 0.
      timings_.upload_gpu_ms = copying ? milliseconds(0) : 0.0;
      timings_.blas_build_gpu_ms = blas_builds.empty() ? 0.0 : milliseconds(1);
      timings_.tlas_build_gpu_ms = build_tlas ? milliseconds(2) : 0.0;
    }
  }
  stats_.resident_geometries = static_cast<std::uint32_t>(slot_of_.size());
  stats_.instance_count = instance_count_;
  stats_.instance_bytes = instance_count_ * kInstanceBytes;
  stats_.material_count = material_count_;
  stats_.material_bytes = material_count_ * kMaterialBytes +
                          material_binding_count_ * kBindingBytes;
  stats_.emissive_triangles = emissive_triangles_;
  stats_.analytic_lights = analytic_count_;
  stats_.environment_map = environment_lit_;
  stats_.environment_sampled = environment_selection_ > 0.0F;
  stats_.resident_textures =
      static_cast<std::uint32_t>(texture_slot_of_.size());
  if (acceleration_) {
    stats_.blas_count = stats_.resident_geometries;
    stats_.tlas_instance_count =
        static_cast<std::uint32_t>(tlas_blas_ids_.size());
  }
  return true;
}

bool GpuScene::ReadBack(GpuSceneContents& contents, std::string& detail) {
  contents = GpuSceneContents{};
  contents.environment = environment_;
  const VkDeviceSize instance_bytes = instance_count_ * kInstanceBytes;
  const VkDeviceSize record_bytes = material_count_ * kMaterialBytes;
  const VkDeviceSize material_bytes =
      record_bytes + material_binding_count_ * kBindingBytes;
  const VkDeviceSize tlas_input_bytes =
      tlas_built_ ? tlas_blas_ids_.size() * kTlasInstanceBytes : 0;
  VkDeviceSize total = stats_.geometry_bytes + instance_bytes +
                       material_bytes + tlas_input_bytes;
  // The textures follow, each at an aligned offset.
  std::vector<VkDeviceSize> texture_offsets(textures_.size());
  for (std::size_t slot = 0; slot < textures_.size(); ++slot) {
    if (textures_[slot].source) {
      texture_offsets[slot] = AlignUp(total, kTexelAlignment);
      total = texture_offsets[slot] + textures_[slot].bytes;
    }
  }
  if (total == 0) {
    contents.status = FrameStatus::Pass;
    return true;
  }
  DeviceBuffer& readback = readback_;
  if (readback.size < total) {
    const VkDeviceSize capacity = std::max(total, readback.size * 2);
    DestroyBuffer(memory_, device_, readback);
    if (!CreateBuffer(memory_, device_, capacity, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            readback, detail)) {
      DestroyBuffer(memory_, device_, readback);
      return false;
    }
  }
  if (!BeginCommands(detail))
    return false;
  VkDeviceSize offset = 0;
  for (const Geometry& geometry : slots_) {
    if (geometry.source) {
      const VkBufferCopy region{0, offset, geometry.buffer.size};
      vkCmdCopyBuffer(command_, geometry.buffer.buffer, readback.buffer, 1,
          &region);
      offset += geometry.buffer.size;
    }
  }
  if (instance_bytes != 0) {
    const VkBufferCopy region{0, offset, instance_bytes};
    vkCmdCopyBuffer(command_, instances_.buffer, readback.buffer, 1, &region);
    offset += instance_bytes;
  }
  if (material_bytes != 0) {
    const VkBufferCopy region{0, offset, material_bytes};
    vkCmdCopyBuffer(command_, materials_.buffer, readback.buffer, 1, &region);
    offset += material_bytes;
  }
  if (tlas_input_bytes != 0) {
    const VkBufferCopy region{0, offset, tlas_input_bytes};
    vkCmdCopyBuffer(command_, tlas_instances_.buffer, readback.buffer, 1,
        &region);
  }
  // Each texture leaves the sampled layout for its copy and returns to it.
  std::vector<VkImageMemoryBarrier> to_source;
  for (const GpuTexture& texture : textures_) {
    if (!texture.source) {
      continue;
    }
    VkImageMemoryBarrier& image = to_source.emplace_back();
    image.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    image.srcAccessMask = 0;
    image.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    image.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    image.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    image.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    image.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    image.image = texture.image;
    image.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    image.subresourceRange.levelCount = 1;
    image.subresourceRange.layerCount = 1;
  }
  if (!to_source.empty()) {
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
        static_cast<std::uint32_t>(to_source.size()), to_source.data());
    for (std::size_t slot = 0; slot < textures_.size(); ++slot) {
      const GpuTexture& texture = textures_[slot];
      if (!texture.source) {
        continue;
      }
      VkBufferImageCopy region{};
      region.bufferOffset = texture_offsets[slot];
      region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      region.imageSubresource.layerCount = 1;
      region.imageExtent = {texture.source->width, texture.source->height, 1};
      vkCmdCopyImageToBuffer(command_, texture.image,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &region);
    }
    std::vector<VkImageMemoryBarrier> to_sampled = to_source;
    for (VkImageMemoryBarrier& image : to_sampled) {
      image.srcAccessMask = 0;
      image.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      image.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      image.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
        static_cast<std::uint32_t>(to_sampled.size()), to_sampled.data());
  }
  VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
  if (!SubmitAndWait(detail) || !InvalidateBuffer(device_, readback, detail)) {
    return false;
  }

  const auto* bytes = static_cast<const std::uint8_t*>(readback.mapped);
  offset = 0;
  std::unordered_map<VkDeviceAddress, std::uint32_t> slot_of_blas;
  for (std::size_t slot = 0; slot < slots_.size(); ++slot) {
    const Geometry& geometry = slots_[slot];
    if (!geometry.source) {
      continue;
    }
    if (geometry.blas.address != 0) {
      slot_of_blas[geometry.blas.address] = static_cast<std::uint32_t>(slot);
    }
    GpuGeometryContents copy;
    copy.slot = static_cast<std::uint32_t>(slot);
    copy.positions.resize(geometry.vertex_count);
    copy.triangles.resize(geometry.triangle_count);
    std::memcpy(copy.positions.data(), bytes + offset,
        geometry.vertex_count * kVec3Bytes);
    std::memcpy(copy.triangles.data(), bytes + offset + geometry.index_offset,
        geometry.triangle_count * kVec3Bytes);
    if (geometry.normal_offset != 0) {
      copy.normals.resize(3 * std::size_t{geometry.triangle_count});
      std::memcpy(copy.normals.data(), bytes + offset + geometry.normal_offset,
          copy.normals.size() * kVec3Bytes);
    }
    for (const VkDeviceSize texcoord_offset : geometry.texcoord_offsets) {
      auto& set = copy.texcoords.emplace_back(
          3 * std::size_t{geometry.triangle_count});
      std::memcpy(set.data(), bytes + offset + texcoord_offset,
          set.size() * kVec2Bytes);
    }
    for (std::size_t set = 0; set < geometry.color_offsets.size(); ++set) {
      auto& colors = copy.colors.emplace_back(geometry.color_counts[set]);
      std::memcpy(colors.data(), bytes + offset + geometry.color_offsets[set],
          colors.size() * kVec3Bytes);
    }
    contents.geometries.push_back(std::move(copy));
    offset += geometry.buffer.size;
  }
  for (std::uint32_t index = 0; index < instance_count_; ++index) {
    GpuInstanceRecord record{};
    std::memcpy(&record, bytes + offset + index * kInstanceBytes,
        kInstanceBytes);
    GpuInstanceContents instance;
    std::copy(std::begin(record.world_from_object),
        std::end(record.world_from_object), instance.world_from_object.begin());
    instance.geometry_slot = record.geometry_slot;
    instance.material_slot = record.material_slot;
    instance.texcoords = record.texcoord_set;
    instance.colors = record.color_set;
    contents.instances.push_back(instance);
  }
  offset += instance_bytes;
  for (std::uint32_t index = 0; index < material_count_; ++index) {
    GpuMaterialRecord record{};
    std::memcpy(&record, bytes + offset + index * kMaterialBytes,
        kMaterialBytes);
    GpuMaterialContents& entry = contents.materials.emplace_back();
    Material& material = entry.material;
    MaterialGeometry& geometry = material.geometry;
    const bool is_gltf =
        (record.model_flags & ((1U << kMaterialFlagShift) - 1U)) ==
        static_cast<std::uint32_t>(ShadingModel::GltfPbr);
    geometry.texcoord_fallback = {record.geometry_coverage[0],
        record.geometry_coverage[1]};
    geometry.opacity = record.geometry_coverage[2];
    geometry.opacity_threshold = record.geometry_coverage[3];
    std::copy(record.geometry_normal, record.geometry_normal + 3,
        geometry.normal.begin());
    if (is_gltf) {
      GltfPbr& gltf = material.surface.emplace<GltfPbr>();
      std::copy(record.parameters[0], record.parameters[0] + 3,
          gltf.base_color.value.begin());
      gltf.roughness.value = record.parameters[0][3];
      std::copy(record.parameters[1], record.parameters[1] + 3,
          gltf.emissive.value.begin());
      gltf.metallic.value = record.parameters[1][3];
      gltf.emissive_strength = record.parameters[2][0];
      gltf.specular.value = record.parameters[2][2];
      gltf.transmission.value = record.parameters[2][3];
      std::copy(record.parameters[3], record.parameters[3] + 3,
          gltf.specular_color.value.begin());
      gltf.clearcoat.value = record.parameters[3][3];
      std::copy(record.parameters[4], record.parameters[4] + 3,
          gltf.sheen_color.value.begin());
      gltf.sheen_roughness.value = record.parameters[4][3];
      gltf.clearcoat_roughness.value = record.parameters[5][0];
      gltf.ior = record.parameters[5][1];
    } else if ((record.model_flags & ((1U << kMaterialFlagShift) - 1U)) ==
               static_cast<std::uint32_t>(ShadingModel::OpenPbr)) {
      auto& m = material.surface.emplace<OpenPbr>();
      std::copy_n(record.parameters[0], 3, m.base_color.begin());
      m.base_weight = record.parameters[0][3];
      std::copy_n(record.parameters[1], 3, m.specular_color.begin());
      m.specular_weight = record.parameters[1][3];
      std::copy_n(record.parameters[2], 3, m.transmission_color.begin());
      m.transmission_weight = record.parameters[2][3];
      std::copy_n(record.parameters[3], 3, m.fuzz_color.begin());
      m.fuzz_weight = record.parameters[3][3];
      std::copy_n(record.parameters[4], 3, m.coat_color.begin());
      m.coat_weight = record.parameters[4][3];
      m.base_diffuse_roughness = record.parameters[5][0];
      m.base_metalness = record.parameters[5][1];
      m.specular_roughness = record.parameters[5][2];
      m.specular_ior = record.parameters[5][3];
      m.fuzz_roughness = record.parameters[6][0];
      m.coat_roughness = record.parameters[6][1];
      m.coat_ior = record.parameters[6][2];
      m.coat_darkening = record.parameters[6][3];
      m.transmission_depth = record.parameters[7][0];
    } else if ((record.model_flags & ((1U << kMaterialFlagShift) - 1U)) ==
               static_cast<std::uint32_t>(ShadingModel::StandardSurface)) {
      auto& m = material.surface.emplace<StandardSurface>();
      m.thin_walled = ((record.model_flags >> kMaterialFlagShift) & kStandardThinWalled) != 0;
      std::copy_n(record.parameters[0], 3, m.base_color.value.begin());
      m.base.value = record.parameters[0][3];
      std::copy_n(record.parameters[1], 3, m.specular_color.value.begin());
      m.specular.value = record.parameters[1][3];
      std::copy_n(record.parameters[2], 3, m.transmission_color.value.begin());
      m.transmission.value = record.parameters[2][3];
      std::copy_n(record.parameters[3], 3, m.sheen_color.value.begin());
      m.sheen.value = record.parameters[3][3];
      std::copy_n(record.parameters[4], 3, m.coat_color.value.begin());
      m.coat.value = record.parameters[4][3];
      std::copy_n(record.parameters[5], 3, m.emission_color.value.begin());
      m.emission.value = record.parameters[5][3];
      m.diffuse_roughness.value = record.parameters[6][0];
      m.metalness.value = record.parameters[6][1];
      m.specular_roughness.value = record.parameters[6][2];
      m.specular_ior = record.parameters[6][3];
      m.sheen_roughness.value = record.parameters[7][0];
      m.coat_roughness.value = record.parameters[7][1];
      m.coat_ior = record.parameters[7][2];
      m.transmission_extra_roughness = record.parameters[7][3];
      m.coat_affect_color = record.parameters[8][0];
      m.coat_affect_roughness = record.parameters[8][1];
    } else {
      PreviewSurface& preview = Preview(material);
      const std::uint32_t flags = record.model_flags >> kMaterialFlagShift;
      preview.use_specular_workflow = (flags & kPreviewSpecularWorkflow) != 0;
      preview.thin_walled = (flags & kPreviewThinWalled) != 0;
      std::copy(record.parameters[0], record.parameters[0] + 3,
          preview.base_color.begin());
      preview.roughness = record.parameters[0][3];
      std::copy(record.parameters[1], record.parameters[1] + 3,
          preview.emission.begin());
      preview.metallic = record.parameters[1][3];
      std::copy(record.parameters[2], record.parameters[2] + 3,
          preview.specular_color.begin());
      preview.ior = record.parameters[2][3];
      std::copy(record.parameters[3], record.parameters[3] + 3,
          preview.transmission_color.begin());
      preview.transmission = record.parameters[3][3];
    }
    const auto inputs = MutableTextureInputs(material);
    std::uint32_t binding = record.lookup_base;
    for (std::size_t input = 0; input < inputs.size(); ++input) {
      if ((record.textured[input / 32] & (1U << (input % 32))) == 0 ||
          inputs[input] == nullptr) {
        continue;
      }
      GpuTextureInputRecord lookup{};
      std::memcpy(&lookup,
          bytes + offset + record_bytes + binding++ * kBindingBytes,
          kBindingBytes);
      TextureInput& decoded = inputs[input]->emplace();
      decoded.channel = lookup.channel;
      decoded.wrap_s = static_cast<TextureWrap>(lookup.sampler / 4);
      decoded.wrap_t = static_cast<TextureWrap>(lookup.sampler % 4);
      std::copy(lookup.scale, lookup.scale + 4, decoded.scale.begin());
      std::copy(lookup.bias, lookup.bias + 4, decoded.bias.begin());
      std::copy(lookup.fallback, lookup.fallback + 4, decoded.fallback.begin());
      std::copy(lookup.st_s, lookup.st_s + 3, decoded.st_transform.begin());
      std::copy(lookup.st_t, lookup.st_t + 3, decoded.st_transform.begin() + 3);
      if (lookup.mode == kTextureLookup) {
        entry.texture_slots[input] = lookup.texture;
      }
    }
  }
  offset += material_bytes;
  for (VkDeviceSize index = 0; index * kTlasInstanceBytes < tlas_input_bytes;
      ++index) {
    VkAccelerationStructureInstanceKHR record{};
    std::memcpy(&record, bytes + offset + index * kTlasInstanceBytes,
        kTlasInstanceBytes);
    GpuTlasInstanceContents instance;
    for (int row = 0; row < 3; ++row) {
      for (int column = 0; column < 4; ++column) {
        instance.object_to_world[row * 4 + column] =
            record.transform.matrix[row][column];
      }
    }
    const auto found = slot_of_blas.find(record.accelerationStructureReference);
    instance.geometry_slot =
        found == slot_of_blas.end() ? kNoSlot : found->second;
    instance.mask = record.mask;
    contents.tlas_instances.push_back(instance);
  }
  for (std::size_t slot = 0; slot < textures_.size(); ++slot) {
    const GpuTexture& texture = textures_[slot];
    if (!texture.source) {
      continue;
    }
    GpuTextureContents& copy = contents.textures.emplace_back();
    copy.slot = static_cast<std::uint32_t>(slot);
    copy.texture.width = texture.source->width;
    copy.texture.height = texture.source->height;
    copy.texture.format = texture.source->format;
    copy.texture.texels.assign(bytes + texture_offsets[slot],
        bytes + texture_offsets[slot] + texture.bytes);
  }
  contents.status = FrameStatus::Pass;
  return true;
}

} // namespace Lotus::vulkan_internal
