// SPDX-License-Identifier: Apache-2.0
#include <lotus/render_world.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Lotus {

namespace {

bool Finite(const Matrix4& matrix) {
  return std::all_of(matrix.begin(), matrix.end(),
      [](float value) { return std::isfinite(value); });
}

void ValidateInstance(const MeshInstance& instance) {
  if (!Finite(instance.world_from_object)) {
    throw std::invalid_argument("mesh transform must be finite");
  }
  if (instance.instancer_transforms &&
      !std::all_of(instance.instancer_transforms->begin(),
          instance.instancer_transforms->end(),
          [](const Matrix4& matrix) { return Finite(matrix); })) {
    throw std::invalid_argument("instancer transforms must be finite");
  }
}

bool Finite(const std::array<float, 3>& values) {
  return std::all_of(values.begin(), values.end(),
      [](float value) { return std::isfinite(value); });
}

bool UnitInterval(float value) {
  return value >= 0.0F && value <= 1.0F;
}

bool Finite(const std::array<float, 4>& values) {
  return std::all_of(values.begin(), values.end(),
      [](float value) { return std::isfinite(value); });
}

void ValidateTextureInput(const std::optional<TextureInput>& input,
    bool colour) {
  if (!input) {
    return;
  }
  if (input->texture.empty()) {
    throw std::invalid_argument("a texture input needs a texture key");
  }
  if (input->channel > (colour ? 0U : 3U)) {
    throw std::invalid_argument(colour
                                    ? "a colour texture input reads channel 0"
                                    : "a texture input channel must be 0 to 3");
  }
  const auto wrap = [](TextureWrap value) {
    return value == TextureWrap::Black || value == TextureWrap::Clamp ||
           value == TextureWrap::Repeat || value == TextureWrap::Mirror;
  };
  if (!wrap(input->wrap_s) || !wrap(input->wrap_t)) {
    throw std::invalid_argument("a texture input has an unknown wrap mode");
  }
  if (!Finite(input->scale) || !Finite(input->bias) ||
      !Finite(input->fallback) ||
      !std::all_of(input->st_transform.begin(), input->st_transform.end(),
          [](float value) { return std::isfinite(value); })) {
    throw std::invalid_argument(
        "texture input scale, bias, fallback and transform must be finite");
  }
}

// The fields every shading model shares.
void ValidateGeometry(const MaterialGeometry& geometry) {
  if (!Finite(geometry.normal) ||
      !std::all_of(geometry.normal.begin(), geometry.normal.end(),
          [](float value) { return value >= -1.0F && value <= 1.0F; })) {
    throw std::invalid_argument("tangent normal components must be in [-1, 1]");
  }
  ValidateTextureInput(geometry.normal_texture, true);
  if (!UnitInterval(geometry.opacity) ||
      !UnitInterval(geometry.opacity_threshold)) {
    throw std::invalid_argument("opacity and threshold must be in [0, 1]");
  }
  ValidateTextureInput(geometry.opacity_texture, false);
  if (!std::isfinite(geometry.texcoord_fallback[0]) ||
      !std::isfinite(geometry.texcoord_fallback[1])) {
    throw std::invalid_argument("texture coordinate fallback must be finite");
  }
}

void ValidateGltfPbr(const GltfPbr& material) {
  if (!Finite(material.base_color.value) ||
      !std::all_of(material.base_color.value.begin(),
          material.base_color.value.end(), UnitInterval)) {
    throw std::invalid_argument("base colour components must be in [0, 1]");
  }
  if (!UnitInterval(material.roughness.value) ||
      !UnitInterval(material.metallic.value)) {
    throw std::invalid_argument("roughness and metallic must be in [0, 1]");
  }
  if (!Finite(material.emissive.value) ||
      !std::all_of(material.emissive.value.begin(),
          material.emissive.value.end(),
          [](float value) { return value >= 0.0F; }) ||
      !std::isfinite(material.emissive_strength) ||
      material.emissive_strength < 0.0F) {
    throw std::invalid_argument(
        "emissive and its strength must be finite and non-negative");
  }
  ValidateTextureInput(material.base_color.texture, true);
  ValidateTextureInput(material.roughness.texture, false);
  ValidateTextureInput(material.metallic.texture, false);
  ValidateTextureInput(material.emissive.texture, true);
  if (!std::isfinite(material.ior) || material.ior < 1.0F) {
    throw std::invalid_argument("ior must be finite and at least 1");
  }
  if (!Finite(material.specular_color.value) ||
      !std::all_of(material.specular_color.value.begin(),
          material.specular_color.value.end(),
          [](float value) { return value >= 0.0F; })) {
    throw std::invalid_argument(
        "specular colour must be finite and non-negative");
  }
  if (!Finite(material.sheen_color.value) ||
      !std::all_of(material.sheen_color.value.begin(),
          material.sheen_color.value.end(), UnitInterval)) {
    throw std::invalid_argument("sheen colour components must be in [0, 1]");
  }
  if (!UnitInterval(material.specular.value) ||
      !UnitInterval(material.transmission.value) ||
      !UnitInterval(material.clearcoat.value) ||
      !UnitInterval(material.clearcoat_roughness.value) ||
      !UnitInterval(material.sheen_roughness.value)) {
    throw std::invalid_argument(
        "specular, transmission, clearcoat, its roughness and the sheen's "
        "must be in [0, 1]");
  }
  ValidateTextureInput(material.specular.texture, false);
  ValidateTextureInput(material.specular_color.texture, true);
  ValidateTextureInput(material.transmission.texture, false);
  ValidateTextureInput(material.clearcoat.texture, false);
  ValidateTextureInput(material.clearcoat_roughness.texture, false);
  ValidateTextureInput(material.clearcoat_normal_texture, true);
  ValidateTextureInput(material.sheen_color.texture, true);
  ValidateTextureInput(material.sheen_roughness.texture, false);
}

void ValidateMaterial(const Material& material_ir) {
  ValidateGeometry(material_ir.geometry);
  if (const auto* gltf = std::get_if<GltfPbr>(&material_ir.surface)) {
    ValidateGltfPbr(*gltf);
    return;
  }
  if (const auto* standard = std::get_if<StandardSurface>(&material_ir.surface)) {
    if (!ValidStandardConstants(*standard)) {
      throw std::invalid_argument("Standard Surface parameter outside its range");
    }
    ValidateTextureInput(standard->base.texture, false);
    ValidateTextureInput(standard->base_color.texture, true);
    ValidateTextureInput(standard->diffuse_roughness.texture, false);
    ValidateTextureInput(standard->metalness.texture, false);
    ValidateTextureInput(standard->specular.texture, false);
    ValidateTextureInput(standard->specular_color.texture, true);
    ValidateTextureInput(standard->specular_roughness.texture, false);
    ValidateTextureInput(standard->transmission.texture, false);
    ValidateTextureInput(standard->transmission_color.texture, true);
    ValidateTextureInput(standard->sheen.texture, false);
    ValidateTextureInput(standard->sheen_color.texture, true);
    ValidateTextureInput(standard->sheen_roughness.texture, false);
    ValidateTextureInput(standard->coat.texture, false);
    ValidateTextureInput(standard->coat_color.texture, true);
    ValidateTextureInput(standard->coat_roughness.texture, false);
    ValidateTextureInput(standard->coat_normal_texture, true);
    ValidateTextureInput(standard->emission.texture, false);
    ValidateTextureInput(standard->emission_color.texture, true);
    return;
  }
  if (const auto* open = std::get_if<OpenPbr>(&material_ir.surface)) {
    ValidateTextureInput(open->base_weight_texture, false);
    ValidateTextureInput(open->base_color_texture, true);
    ValidateTextureInput(open->base_diffuse_roughness_texture, false);
    ValidateTextureInput(open->base_metalness_texture, false);
    ValidateTextureInput(open->specular_weight_texture, false);
    ValidateTextureInput(open->specular_color_texture, true);
    ValidateTextureInput(open->specular_roughness_texture, false);
    ValidateTextureInput(open->transmission_weight_texture, false);
    ValidateTextureInput(open->transmission_color_texture, true);
    ValidateTextureInput(open->fuzz_weight_texture, false);
    ValidateTextureInput(open->fuzz_color_texture, true);
    ValidateTextureInput(open->fuzz_roughness_texture, false);
    ValidateTextureInput(open->coat_weight_texture, false);
    ValidateTextureInput(open->coat_color_texture, true);
    ValidateTextureInput(open->coat_roughness_texture, false);
    ValidateTextureInput(open->coat_normal_texture, true);
    ValidateTextureInput(open->coat_darkening_texture, false);
    if (!ValidOpenPbrConstants(*open)) {
      throw std::invalid_argument("OpenPBR parameter outside its range");
    }
    return;
  }
  const PreviewSurface& material = Preview(material_ir);
  if (!Finite(material.base_color) ||
      !std::all_of(material.base_color.begin(), material.base_color.end(),
          UnitInterval)) {
    throw std::invalid_argument("base colour components must be in [0, 1]");
  }
  if (!UnitInterval(material.roughness) || !UnitInterval(material.metallic)) {
    throw std::invalid_argument("roughness and metallic must be in [0, 1]");
  }
  if (!Finite(material.emission) ||
      !std::all_of(material.emission.begin(), material.emission.end(),
          [](float value) { return value >= 0.0F; })) {
    throw std::invalid_argument("emission must be finite and non-negative");
  }
  ValidateTextureInput(material.base_color_texture, true);
  ValidateTextureInput(material.roughness_texture, false);
  ValidateTextureInput(material.metallic_texture, false);
  ValidateTextureInput(material.emission_texture, true);
  if (!std::isfinite(material.ior) || material.ior < 1.0F) {
    throw std::invalid_argument("ior must be finite and >= 1");
  }
  if (!Finite(material.specular_color) ||
      !std::all_of(material.specular_color.begin(), material.specular_color.end(),
          UnitInterval)) {
    throw std::invalid_argument("specular colour components must be in [0, 1]");
  }
  ValidateTextureInput(material.specular_color_texture, true);
  if (!UnitInterval(material.transmission) ||
      !Finite(material.transmission_color) ||
      !std::all_of(material.transmission_color.begin(),
          material.transmission_color.end(), UnitInterval)) {
    throw std::invalid_argument(
        "transmission and its colour components must be in [0, 1]");
  }
  if (material.use_specular_workflow && material.transmission > 0.0F) {
    throw std::invalid_argument(
        "transmission needs the metallic workflow's ior");
  }
}

void ValidateTexture(const Texture& texture) {
  if (texture.width == 0 || texture.height == 0) {
    throw std::invalid_argument("a texture needs at least one texel");
  }
  if (texture.format != TextureFormat::Rgba8Unorm &&
      texture.format != TextureFormat::Rgba8Srgb &&
      texture.format != TextureFormat::Rgba32Float) {
    throw std::invalid_argument("a texture has an unknown format");
  }
  const std::uint64_t texels = std::uint64_t{texture.width} * texture.height;
  if (texels > std::numeric_limits<std::size_t>::max() /
                   TexelBytes(texture.format) ||
      texture.texels.size() != texels * TexelBytes(texture.format)) {
    throw std::invalid_argument(
        "texture texels must be width * height texels of its format");
  }
  if (texture.format == TextureFormat::Rgba32Float) {
    for (std::size_t offset = 0; offset < texture.texels.size();
        offset += sizeof(float)) {
      float value = 0.0F;
      std::memcpy(&value, texture.texels.data() + offset, sizeof(float));
      if (!std::isfinite(value)) {
        throw std::invalid_argument("float texels must be finite");
      }
    }
  }
}

void ValidateGeometry(const MeshGeometry& geometry) {
  if (geometry.triangles.size() != geometry.source_faces.size()) {
    throw std::invalid_argument("each triangle needs a source face");
  }
  for (const auto& position : geometry.positions) {
    for (float value : position) {
      if (!std::isfinite(value)) {
        throw std::invalid_argument("mesh positions must be finite");
      }
    }
  }
  for (const auto& triangle : geometry.triangles) {
    for (std::uint32_t index : triangle) {
      if (index >= geometry.positions.size()) {
        throw std::invalid_argument("mesh triangle index is out of range");
      }
    }
  }
  if (!geometry.normals.empty() &&
      geometry.normals.size() != 3 * geometry.triangles.size()) {
    throw std::invalid_argument("mesh normals need one per triangle corner");
  }
  if (!std::all_of(geometry.normals.begin(), geometry.normals.end(),
          [](const std::array<float, 3>& normal) { return Finite(normal); })) {
    throw std::invalid_argument("mesh normals must be finite");
  }
  for (const auto& [name, texcoords] : geometry.texcoords) {
    if (name.empty()) {
      throw std::invalid_argument(
          "mesh texture coordinates need a non-empty name");
    }
    if (texcoords.size() != 3 * geometry.triangles.size()) {
      throw std::invalid_argument(
          "mesh texture coordinates need one per triangle corner");
    }
    if (!std::all_of(texcoords.begin(), texcoords.end(),
            [](const std::array<float, 2>& st) {
              return std::isfinite(st[0]) && std::isfinite(st[1]);
            })) {
      throw std::invalid_argument("mesh texture coordinates must be finite");
    }
  }
  for (const auto& [name, colors] : geometry.colors) {
    if (name.empty()) {
      throw std::invalid_argument("mesh colours need a non-empty name");
    }
    if (colors.size() != 1 && colors.size() != 3 * geometry.triangles.size()) {
      throw std::invalid_argument(
          "mesh colours need one per triangle corner or one for the mesh");
    }
    if (!std::all_of(colors.begin(), colors.end(),
            [](const std::array<float, 3>& color) { return Finite(color); })) {
      throw std::invalid_argument("mesh colours must be finite");
    }
  }
}

} // namespace

Matrix4 Multiply(const Matrix4& left, const Matrix4& right) {
  Matrix4 result{};
  for (int column = 0; column < 4; ++column) {
    for (int row = 0; row < 4; ++row) {
      float sum = 0.0F;
      for (int index = 0; index < 4; ++index) {
        sum += left[index * 4 + row] * right[column * 4 + index];
      }
      result[column * 4 + row] = sum;
    }
  }
  return result;
}

std::vector<Matrix4> PlacementTransforms(const MeshInstance& instance) {
  if (!instance.instancer_transforms) {
    return {instance.world_from_object};
  }
  std::vector<Matrix4> placements;
  placements.reserve(instance.instancer_transforms->size());
  for (const Matrix4& transform : *instance.instancer_transforms) {
    placements.push_back(Multiply(transform, instance.world_from_object));
  }
  return placements;
}

std::optional<std::array<std::array<double, 3>, 3>>
EnvironmentFrame(const Matrix4& world_from_environment) {
  if (!Finite(world_from_environment)) {
    return std::nullopt;
  }
  const auto dot = [](const std::array<double, 3>& a,
                       const std::array<double, 3>& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
  };
  std::array<std::array<double, 3>, 3> axes{};
  for (std::size_t column = 0; column < 3; ++column) {
    std::array<double, 3> axis{};
    for (std::size_t row = 0; row < 3; ++row) {
      axis[row] = world_from_environment[column * 4 + row];
    }
    const double length = std::sqrt(dot(axis, axis));
    for (std::size_t previous = 0; previous < column; ++previous) {
      const double along = dot(axis, axes[previous]);
      for (std::size_t row = 0; row < 3; ++row) {
        axis[row] -= along * axes[previous][row];
      }
    }
    // A remainder this small is rounding, not an independent direction.
    const double remainder = std::sqrt(dot(axis, axis));
    if (!std::isfinite(length) || !(remainder > 1e-6 * length)) {
      return std::nullopt;
    }
    for (std::size_t row = 0; row < 3; ++row) {
      axes[column][row] = axis[row] / remainder;
    }
  }
  return axes;
}

void RenderWorld::MakeSceneWritable() {
  if (scene_.use_count() != 1) {
    // Scene records are copied, while immutable geometry buffers are shared.
    scene_ = std::make_shared<LotusScene>(*scene_);
  }
  dirty_ = true;
  scene_dirty_ = true;
}

void RenderWorld::SetMesh(const std::string& id, MeshGeometry geometry,
    const MeshInstance& instance) {
  if (id.empty()) {
    throw std::invalid_argument("mesh identifier must not be empty");
  }
  ValidateGeometry(geometry);
  ValidateInstance(instance);
  const auto found = scene_->meshes.find(id);
  if (found != scene_->meshes.end() && *found->second.geometry == geometry) {
    SetMeshInstance(id, instance);
    return;
  }
  auto owned = std::make_shared<const MeshGeometry>(std::move(geometry));
  MakeSceneWritable();
  SceneMesh& mesh = scene_->meshes[id];
  mesh.geometry = std::move(owned);
  mesh.instance = instance;
}

void RenderWorld::SetMeshInstance(const std::string& id,
    const MeshInstance& instance) {
  ValidateInstance(instance);
  const auto found = scene_->meshes.find(id);
  if (found == scene_->meshes.end()) {
    throw std::invalid_argument("mesh instance needs existing geometry");
  }
  if (found->second.instance != instance) {
    MakeSceneWritable();
    scene_->meshes.at(id).instance = instance;
  }
}

void RenderWorld::BindMaterial(const std::string& mesh_id,
    const std::string& material_id) {
  const auto found = scene_->meshes.find(mesh_id);
  if (found == scene_->meshes.end()) {
    throw std::invalid_argument("material binding needs existing geometry");
  }
  if (found->second.material != material_id) {
    MakeSceneWritable();
    scene_->meshes.at(mesh_id).material = material_id;
  }
}

void RenderWorld::SetMaterial(const std::string& id,
    const Material& material) {
  if (id.empty()) {
    throw std::invalid_argument("material identifier must not be empty");
  }
  ValidateMaterial(material);
  const auto found = scene_->materials.find(id);
  if (found == scene_->materials.end() || found->second != material) {
    MakeSceneWritable();
    scene_->materials[id] = material;
  }
}

void RenderWorld::RemoveMaterial(const std::string& id) {
  if (scene_->materials.contains(id)) {
    MakeSceneWritable();
    scene_->materials.erase(id);
  }
}

void RenderWorld::SetTexture(const std::string& id, Texture texture) {
  if (id.empty()) {
    throw std::invalid_argument("texture identifier must not be empty");
  }
  ValidateTexture(texture);
  const auto found = scene_->textures.find(id);
  if (found != scene_->textures.end() && *found->second == texture) {
    return;
  }
  auto owned = std::make_shared<const Texture>(std::move(texture));
  MakeSceneWritable();
  scene_->textures[id] = std::move(owned);
}

void RenderWorld::RemoveTexture(const std::string& id) {
  if (scene_->textures.contains(id)) {
    MakeSceneWritable();
    scene_->textures.erase(id);
  }
}

void RenderWorld::SetEnvironment(const std::array<float, 3>& radiance) {
  if (!Finite(radiance) ||
      !std::all_of(radiance.begin(), radiance.end(),
          [](float value) { return value >= 0.0F; })) {
    throw std::invalid_argument(
        "environment radiance must be finite and non-negative");
  }
  if (scene_->environment != radiance) {
    MakeSceneWritable();
    scene_->environment = radiance;
  }
}

void RenderWorld::SetEnvironmentMap(const std::optional<EnvironmentMap>& map) {
  if (map) {
    if (map->texture.empty()) {
      throw std::invalid_argument(
          "an environment map's texture key must not be empty");
    }
    if (!Finite(map->scale) ||
        !std::all_of(map->scale.begin(), map->scale.end(),
            [](float value) { return value >= 0.0F; })) {
      throw std::invalid_argument(
          "an environment map's scale must be finite and non-negative");
    }
    if (!EnvironmentFrame(map->world_from_environment)) {
      throw std::invalid_argument(
          "an environment map's frame must be finite with independent axes");
    }
  }
  if (scene_->environment_map != map) {
    MakeSceneWritable();
    scene_->environment_map = map;
  }
}

void RenderWorld::SetLight(const std::string& id, const Light& light) {
  if (id.empty()) {
    throw std::invalid_argument("light identifier must not be empty");
  }
  if (light.shape != LightShape::Sphere && light.shape != LightShape::Rect &&
      light.shape != LightShape::Disk && light.shape != LightShape::Distant) {
    throw std::invalid_argument("a light has an unknown shape");
  }
  if (!Finite(light.world_from_light)) {
    throw std::invalid_argument("light transform must be finite");
  }
  if (!Finite(light.radiance) ||
      !std::all_of(light.radiance.begin(), light.radiance.end(),
          [](float value) { return value >= 0.0F; })) {
    throw std::invalid_argument(
        "light radiance must be finite and non-negative");
  }
  const std::array<float, 4> sizes{
      light.radius, light.width, light.height, light.angle};
  if (!Finite(sizes) || !std::all_of(sizes.begin(), sizes.end(),
                            [](float value) { return value >= 0.0F; })) {
    throw std::invalid_argument("light sizes must be finite and non-negative");
  }
  const auto found = scene_->lights.find(id);
  if (found == scene_->lights.end() || found->second != light) {
    MakeSceneWritable();
    scene_->lights[id] = light;
  }
}

void RenderWorld::RemoveLight(const std::string& id) {
  if (scene_->lights.contains(id)) {
    MakeSceneWritable();
    scene_->lights.erase(id);
  }
}

void RenderWorld::RemoveMesh(const std::string& id) {
  if (scene_->meshes.contains(id)) {
    MakeSceneWritable();
    scene_->meshes.erase(id);
  }
}

void RenderWorld::SetTriangleCount(std::uint32_t triangle_count) {
  if (triangle_count_ != triangle_count) {
    triangle_count_ = triangle_count;
    dirty_ = true;
  }
}

void RenderWorld::SetCamera(const Camera& camera) {
  if (camera_ != camera) {
    camera_ = camera;
    dirty_ = true;
  }
}

void RenderWorld::MarkChanged() {
  dirty_ = true;
}

void RenderWorld::SetBootstrapTriangle() {
  SetTriangleCount(1);
}

FrameSnapshot RenderWorld::Commit() {
  if (scene_dirty_) {
    std::uint64_t count = 0;
    for (const auto& [id, mesh] : scene_->meshes) {
      (void)id;
      if (mesh.instance.visible) {
        const std::uint64_t placements =
            mesh.instance.instancer_transforms
                ? mesh.instance.instancer_transforms->size()
                : 1;
        count += mesh.geometry->triangles.size() * placements;
      }
    }
    if (count > std::numeric_limits<std::uint32_t>::max()) {
      throw std::overflow_error("scene triangle count exceeds uint32");
    }
    scene_triangle_count_ = static_cast<std::uint32_t>(count);
    scene_dirty_ = false;
  }
  const std::uint64_t count =
      static_cast<std::uint64_t>(triangle_count_) + scene_triangle_count_;
  if (count > std::numeric_limits<std::uint32_t>::max()) {
    throw std::overflow_error("frame triangle count exceeds uint32");
  }
  if (dirty_) {
    ++revision_;
    dirty_ = false;
  }
  return FrameSnapshot{revision_, static_cast<std::uint32_t>(count), camera_, scene_};
}

} // namespace Lotus
