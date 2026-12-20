// SPDX-License-Identifier: Apache-2.0
#include "material_fixtures.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace LotusHeadless {
namespace {

constexpr double kPi = 3.14159265358979323846;
// scripts/material_fixtures.py's sphere tessellation.
constexpr std::uint32_t kSegments = 32;
constexpr std::uint32_t kRings = 16;

// A coordinate as the USD file spells it: rounded to a multiple of 1e-6.
// Adding 0 turns a rounded -0 into the +0 the file's "0.000000" parses as.
float Fixed(double value) {
  return static_cast<float>(std::round(value * 1e6) / 1e6 + 0.0);
}

// The unit sphere: its points double as its authored vertex normals. The
// adapter triangulates each face as a fan from its first vertex.
Lotus::MeshGeometry Ball() {
  std::vector<std::array<float, 3>> points{{0.0F, 1.0F, 0.0F}};
  for (std::uint32_t i = 1; i < kRings; ++i) {
    const double theta = kPi * i / kRings;
    for (std::uint32_t j = 0; j < kSegments; ++j) {
      const double phi = 2 * kPi * j / kSegments;
      points.push_back({Fixed(std::sin(theta) * std::cos(phi)),
          Fixed(std::cos(theta)), Fixed(-std::sin(theta) * std::sin(phi))});
    }
  }
  points.push_back({0.0F, -1.0F, 0.0F});
  const auto bottom = static_cast<std::uint32_t>(points.size() - 1);
  const auto ring = [](std::uint32_t i, std::uint32_t j) {
    return 1 + (i - 1) * kSegments + j % kSegments;
  };
  std::vector<std::vector<std::uint32_t>> faces;
  for (std::uint32_t j = 0; j < kSegments; ++j)
    faces.push_back({0, ring(1, j), ring(1, j + 1)});
  for (std::uint32_t i = 1; i + 1 < kRings; ++i)
    for (std::uint32_t j = 0; j < kSegments; ++j)
      faces.push_back({ring(i, j), ring(i + 1, j), ring(i + 1, j + 1), ring(i, j + 1)});
  for (std::uint32_t j = 0; j < kSegments; ++j)
    faces.push_back({ring(kRings - 1, j), bottom, ring(kRings - 1, j + 1)});

  Lotus::MeshGeometry mesh;
  mesh.positions = points;
  for (std::uint32_t face = 0; face < faces.size(); ++face) {
    const auto& vertices = faces[face];
    for (std::size_t k = 1; k + 1 < vertices.size(); ++k) {
      const std::array<std::uint32_t, 3> triangle{vertices[0], vertices[k], vertices[k + 1]};
      mesh.triangles.push_back(triangle);
      mesh.source_faces.push_back(face);
      for (const auto vertex : triangle) mesh.normals.push_back(points[vertex]);
    }
  }
  return mesh;
}

Lotus::MeshGeometry Backdrop() {
  Lotus::MeshGeometry mesh;
  mesh.positions = {{-3.0F, -3.0F, -1.0F}, {3.0F, -3.0F, -1.0F},
      {3.0F, 3.0F, -1.0F}, {-3.0F, 3.0F, -1.0F}};
  mesh.triangles = {{0, 1, 2}, {0, 2, 3}};
  mesh.source_faces = {0, 0};
  return mesh;
}

using Matrix4d = std::array<double, 16>;

// Column-major products and right-handed rotations by `degrees`, in double
// precision as the adapter composes USD transforms, rounded to float once.
Matrix4d Multiply(const Matrix4d& a, const Matrix4d& b) {
  Matrix4d result{};
  for (int column = 0; column < 4; ++column)
    for (int row = 0; row < 4; ++row)
      for (int k = 0; k < 4; ++k)
        result[column * 4 + row] += a[k * 4 + row] * b[column * 4 + k];
  return result;
}

Matrix4d RotationX(double degrees) {
  const double c = std::cos(degrees * kPi / 180), s = std::sin(degrees * kPi / 180);
  return {1, 0, 0, 0, 0, c, s, 0, 0, -s, c, 0, 0, 0, 0, 1};
}

Matrix4d RotationY(double degrees) {
  const double c = std::cos(degrees * kPi / 180), s = std::sin(degrees * kPi / 180);
  return {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, 0, 1};
}

Lotus::Matrix4 ToFloat(const Matrix4d& matrix) {
  Lotus::Matrix4 result{};
  for (int i = 0; i < 16; ++i) result[i] = static_cast<float>(matrix[i]);
  return result;
}

Lotus::Material Dielectric(const std::array<float, 3>& base, float roughness = 0.5F) {
  Lotus::Material material;
  Lotus::Preview(material).base_color = base;
  Lotus::Preview(material).roughness = roughness;
  return material;
}

Lotus::Material Metal(const std::array<float, 3>& base, float roughness, float metallic) {
  Lotus::Material material = Dielectric(base, roughness);
  Lotus::Preview(material).metallic = metallic;
  return material;
}

// Clears the world, then sets material-basics-v1's camera, dome, key light
// and displayColor backdrop under `root`, which every fixture shares.
void SetStudio(Lotus::RenderWorld& world, const std::string& root) {
  const auto old = world.Commit();
  for (const auto& [key, mesh] : old.scene->meshes) world.RemoveMesh(key);
  for (const auto& [key, material] : old.scene->materials) world.RemoveMaterial(key);
  for (const auto& [key, light] : old.scene->lights) world.RemoveLight(key);
  for (const auto& [key, texture] : old.scene->textures) world.RemoveTexture(key);
  world.SetEnvironmentMap(std::nullopt);

  // The camera 6.5 units in front of the subjects, looking down -Z: focal
  // length 50 over a 32 aperture, so tan(half field of view) = 0.32; its
  // clipping range is 1 to 100.
  constexpr float kFocal = 3.125F;
  constexpr float kNear = 1.0F;
  constexpr float kFar = 100.0F;
  Lotus::Camera camera;
  camera.view[14] = -6.5F;
  camera.projection = {kFocal, 0.0F, 0.0F, 0.0F, 0.0F, kFocal, 0.0F, 0.0F,
      0.0F, 0.0F, (kFar + kNear) / (kNear - kFar), -1.0F,
      0.0F, 0.0F, 2.0F * kFar * kNear / (kNear - kFar), 0.0F};
  world.SetCamera(camera);

  world.SetEnvironment({0.5F, 0.5F, 0.5F});
  Lotus::Light key;
  key.shape = Lotus::LightShape::Rect;
  Matrix4d translation{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1.5, 2.5, 4, 1};
  key.world_from_light =
      ToFloat(Multiply(translation, Multiply(RotationY(20), RotationX(-30))));
  key.radiance = {4.0F, 4.0F, 4.0F};
  key.width = 3.0F;
  key.height = 3.0F;
  world.SetLight(root + "/Key", key);

  world.SetMesh(root + "/Backdrop", Backdrop(), {});
  const std::string backdrop = root + "/Backdrop.lotus:displayColor";
  world.SetMaterial(backdrop, Dielectric({0.5F, 0.5F, 0.5F}));
  world.BindMaterial(root + "/Backdrop", backdrop);
}

} // namespace

void SetMaterialBasics(Lotus::RenderWorld& world) {
  SetStudio(world, "/MaterialBasics");

  Lotus::Material specular = Dielectric({0.05F, 0.05F, 0.05F}, 0.2F);
  Lotus::Preview(specular).use_specular_workflow = true;
  Lotus::Preview(specular).specular_color = {0.9F, 0.6F, 0.3F};
  Lotus::Material ior = Dielectric({0.1F, 0.2F, 0.6F}, 0.1F);
  Lotus::Preview(ior).ior = 2.5F;
  constexpr std::array<float, 3> kGrey{0.5F, 0.5F, 0.5F};
  constexpr std::array<float, 3> kCopper{0.95F, 0.64F, 0.54F};
  constexpr std::array<float, 3> kGold{0.9F, 0.6F, 0.2F};
  const std::array<std::pair<const char*, Lotus::Material>, 16> balls{{
      {"White", Dielectric({0.8F, 0.8F, 0.8F})},
      {"Red", Dielectric({0.8F, 0.1F, 0.05F})},
      {"Dark", Dielectric({0.04F, 0.04F, 0.04F})},
      // Authored (1.25, 0.5, -0.25) and roughness 1.5.
      {"Clamped", Dielectric({1.0F, 0.5F, 0.0F}, 1.0F)},
      {"Gloss0", Dielectric(kGrey, 0.0F)},
      {"Gloss25", Dielectric(kGrey, 0.25F)},
      {"Gloss50", Dielectric(kGrey, 0.5F)},
      {"Gloss100", Dielectric(kGrey, 1.0F)},
      {"Metal0", Metal(kCopper, 0.0F, 1.0F)},
      {"Metal25", Metal(kCopper, 0.25F, 1.0F)},
      {"Metal50", Metal(kCopper, 0.5F, 1.0F)},
      {"Metal100", Metal(kCopper, 1.0F, 1.0F)},
      {"Metallic25", Metal(kGold, 0.3F, 0.25F)},
      {"Metallic75", Metal(kGold, 0.3F, 0.75F)},
      {"Ior25", ior},
      // Authored metallic 1 and ior 3, which the specular workflow ignores.
      {"Specular", specular},
  }};
  constexpr std::array<float, 4> kColumns{-1.35F, -0.45F, 0.45F, 1.35F};
  constexpr std::array<float, 4> kRows{1.35F, 0.45F, -0.45F, -1.35F};
  const Lotus::MeshGeometry ball = Ball();
  for (std::size_t i = 0; i < balls.size(); ++i) {
    const std::string name = balls[i].first;
    const std::string mesh = "/MaterialBasics/Balls/" + name;
    const std::string material = "/MaterialBasics/Looks/" + name;
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = placed.world_from_object[5] =
        placed.world_from_object[10] = 0.4F;
    placed.world_from_object[12] = kColumns[i % 4];
    placed.world_from_object[13] = kRows[i / 4];
    world.SetMesh(mesh, ball, placed);
    world.SetMaterial(material, balls[i].second);
    world.BindMaterial(mesh, material);
  }
}

namespace {

using Texel = std::array<std::uint8_t, 4>;

// scripts/material_fixtures.py's IMAGES, as the adapter decodes them: one
// channel becomes (r, r, r, 1), two (r, r, r, g) and three (r, g, b, 1).
Texel Palette(std::uint32_t x, std::uint32_t y) {
  return {std::uint8_t(40 + 60 * x), std::uint8_t(40 + 60 * y),
      std::uint8_t((x + y) % 2 == 0 ? 200 : 60), 255};
}

Texel Ramp(std::uint32_t x, std::uint32_t y) {
  const auto v = std::uint8_t(15 + 15 * (x + 4 * y));
  return {v, v, v, 255};
}

Texel GreyAlpha(std::uint32_t x, std::uint32_t y) {
  const auto v = std::uint8_t(50 + 60 * x);
  return {v, v, v, std::uint8_t(230 - 60 * y)};
}

Texel Rgba(std::uint32_t x, std::uint32_t y) {
  return {std::uint8_t(220 - 60 * x), std::uint8_t(40 + 60 * y),
      std::uint8_t(40 + 60 * ((x + y) % 4)), std::uint8_t(30 + 65 * x)};
}

Texel Checker(std::uint32_t x, std::uint32_t y) {
  const auto v = std::uint8_t((x + y) % 2 == 0 ? 255 : 0);
  return {v, v, v, 255};
}

// A square image's texels, rows from the top.
Lotus::Texture Image(std::uint32_t size, Lotus::TextureFormat format,
    Texel (*texel)(std::uint32_t, std::uint32_t)) {
  Lotus::Texture texture;
  texture.width = texture.height = size;
  texture.format = format;
  for (std::uint32_t y = 0; y < size; ++y)
    for (std::uint32_t x = 0; x < size; ++x) {
      const Texel value = texel(x, y);
      texture.texels.insert(texture.texels.end(), value.begin(), value.end());
    }
  return texture;
}

// A lookup of validation/materials/textures/<file> under a colour space,
// keyed relative to validation/materials/.
Lotus::TextureInput Lookup(const std::string& file, const std::string& space,
    Lotus::TextureWrap wrap_s = Lotus::TextureWrap::Clamp,
    Lotus::TextureWrap wrap_t = Lotus::TextureWrap::Clamp) {
  Lotus::TextureInput lookup;
  lookup.texture = "textures/" + file + "|" + space;
  lookup.wrap_s = wrap_s;
  lookup.wrap_t = wrap_t;
  return lookup;
}

Lotus::TextureInput Channel(Lotus::TextureInput lookup, std::uint32_t channel) {
  lookup.channel = channel;
  return lookup;
}

// A UsdTransform2d's matrix, in double precision as the adapter composes it:
// in * scale * rotate + translation, counter-clockwise.
using St = std::array<double, 6>;

St Transform2d(double scale_s, double scale_t, double degrees, double translate_s,
    double translate_t, const St& inner = {1, 0, 0, 0, 1, 0}) {
  const double c = std::cos(degrees * (kPi / 180.0)), s = std::sin(degrees * (kPi / 180.0));
  const St local{c * scale_s, -s * scale_t, translate_s, s * scale_s, c * scale_t, translate_t};
  return {local[0] * inner[0] + local[1] * inner[3], local[0] * inner[1] + local[1] * inner[4],
      local[0] * inner[2] + local[1] * inner[5] + local[2],
      local[3] * inner[0] + local[4] * inner[3], local[3] * inner[1] + local[4] * inner[4],
      local[3] * inner[2] + local[4] * inner[5] + local[5]};
}

std::array<float, 6> Float(const St& transform) {
  std::array<float, 6> result{};
  for (std::size_t i = 0; i < result.size(); ++i) result[i] = static_cast<float>(transform[i]);
  return result;
}

// A material whose base colour is `lookup`, at the set `texcoords`.
Lotus::Material Textured(Lotus::TextureInput lookup, std::string texcoords = "st") {
  Lotus::Material material;
  Lotus::Preview(material).base_color_texture = std::move(lookup);
  material.geometry.texcoords = std::move(texcoords);
  return material;
}

using Texcoords = std::vector<std::array<float, 2>>;
using Face = std::array<std::array<float, 2>, 4>;

// A card's texture coordinates per triangle corner, from its four face
// vertices counter-clockwise from the bottom left: the fan (0, 1, 2),
// (0, 2, 3).
Texcoords Corners(const Face& face) {
  return {face[0], face[1], face[2], face[0], face[2], face[3]};
}

constexpr Face kUnit{{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
constexpr Face kWide{{{-0.5F, -0.5F}, {1.5F, -0.5F}, {1.5F, 1.5F}, {-0.5F, 1.5F}}};
// uv1, where a card has it: st turned a quarter.
constexpr Face kTurned{{{1, 0}, {1, 1}, {0, 1}, {0, 0}}};

Lotus::MeshGeometry Card(std::map<std::string, Texcoords> texcoords) {
  Lotus::MeshGeometry mesh;
  mesh.positions = {{-0.5F, -0.5F, 0.0F}, {0.5F, -0.5F, 0.0F},
      {0.5F, 0.5F, 0.0F}, {-0.5F, 0.5F, 0.0F}};
  mesh.triangles = {{0, 1, 2}, {0, 2, 3}};
  mesh.source_faces = {0, 0};
  mesh.texcoords = std::move(texcoords);
  return mesh;
}

void DarkerMetal(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialBasics/Looks/Metal50";
  Lotus::Material metal = world.Commit().scene->materials.at(key);
  for (float& channel : Lotus::Preview(metal).base_color) channel *= 0.9F;
  world.SetMaterial(key, metal);
}

// scripts/material_fixtures.py's two quads, left and right.
Lotus::MeshGeometry TwoQuads() {
  Lotus::MeshGeometry mesh;
  mesh.positions = {{-0.5F, -0.5F, 0.0F}, {0.0F, -0.5F, 0.0F}, {0.5F, -0.5F, 0.0F},
      {0.5F, 0.5F, 0.0F}, {0.0F, 0.5F, 0.0F}, {-0.5F, 0.5F, 0.0F}};
  mesh.triangles = {{0, 1, 4}, {0, 4, 5}, {1, 2, 3}, {1, 3, 4}};
  mesh.source_faces = {0, 0, 1, 1};
  return mesh;
}

// The part of `whole` a material binds: the triangles of `faces`, in order,
// the points they use, in order, and their corners' values.
Lotus::MeshGeometry FacesOf(const Lotus::MeshGeometry& whole,
    const std::vector<std::uint32_t>& faces) {
  Lotus::MeshGeometry part;
  std::map<std::uint32_t, std::uint32_t> points;
  std::vector<std::size_t> kept;
  for (std::size_t t = 0; t < whole.triangles.size(); ++t) {
    if (std::find(faces.begin(), faces.end(), whole.source_faces[t]) == faces.end()) continue;
    kept.push_back(t);
    for (const std::uint32_t vertex : whole.triangles[t]) points[vertex] = 0;
  }
  for (auto& [vertex, index] : points) {
    index = static_cast<std::uint32_t>(part.positions.size());
    part.positions.push_back(whole.positions[vertex]);
  }
  for (const std::size_t t : kept) {
    const auto& triangle = whole.triangles[t];
    part.triangles.push_back(
        {points.at(triangle[0]), points.at(triangle[1]), points.at(triangle[2])});
    part.source_faces.push_back(whole.source_faces[t]);
    if (!whole.normals.empty())
      part.normals.insert(part.normals.end(), whole.normals.begin() + std::ptrdiff_t(3 * t),
          whole.normals.begin() + std::ptrdiff_t(3 * t + 3));
    for (const auto& [name, set] : whole.texcoords)
      part.texcoords[name].insert(part.texcoords[name].end(), set.begin() + std::ptrdiff_t(3 * t),
          set.begin() + std::ptrdiff_t(3 * t + 3));
    for (const auto& [name, set] : whole.colors)
      if (set.size() != 1)
        part.colors[name].insert(part.colors[name].end(), set.begin() + std::ptrdiff_t(3 * t),
            set.begin() + std::ptrdiff_t(3 * t + 3));
  }
  for (const auto& [name, set] : whole.colors)
    if (set.size() == 1) part.colors[name] = set;
  return part;
}

// As a texel-centre convention error would place the coordinates.
void ShiftedRepeat(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialTextures/Cards/Repeat";
  const Lotus::SceneMesh mesh = world.Commit().scene->meshes.at(key);
  Lotus::MeshGeometry geometry = *mesh.geometry;
  for (auto& st : geometry.texcoords.at("st")) st[0] += 0.125F;
  world.SetMesh(key, std::move(geometry), mesh.instance);
}

} // namespace

void SetMaterialTextures(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialTextures";
  SetStudio(world, root);

  // Every image a translated lookup names. Under auto, the 8-bit
  // three-channel palette is sRGB and the one- and two-channel images are
  // not.
  constexpr auto kSrgb = Lotus::TextureFormat::Rgba8Srgb;
  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, kSrgb, Palette));
  world.SetTexture("textures/palette.png|raw", Image(4, kUnorm, Palette));
  world.SetTexture("textures/palette.png|auto", Image(4, kSrgb, Palette));
  world.SetTexture("textures/ramp.png|auto", Image(4, kUnorm, Ramp));
  world.SetTexture("textures/grey-alpha.png|auto", Image(4, kUnorm, GreyAlpha));
  world.SetTexture("textures/rgba.png|sRGB", Image(4, kSrgb, Rgba));
  world.SetTexture("textures/rgba.png|raw", Image(4, kUnorm, Rgba));
  world.SetTexture("textures/checker.png|raw", Image(64, kUnorm, Checker));

  using Lotus::TextureWrap;
  const auto palette = [](TextureWrap s = TextureWrap::Clamp,
                           TextureWrap t = TextureWrap::Clamp) {
    return Lookup("palette.png", "sRGB", s, t);
  };
  Lotus::Material grey_alpha = Textured(Lookup("grey-alpha.png", "auto"));
  Lotus::Preview(grey_alpha).roughness_texture = Channel(Lookup("grey-alpha.png", "auto"), 3);
  Lotus::Material alpha = Textured(Lookup("rgba.png", "sRGB"));
  Lotus::Preview(alpha).roughness_texture = Channel(Lookup("rgba.png", "sRGB"), 3);
  Lotus::Material orm;
  Lotus::Preview(orm).base_color = {0.95F, 0.64F, 0.54F};
  Lotus::Preview(orm).metallic_texture = Channel(Lookup("rgba.png", "raw"), 2);
  Lotus::Preview(orm).roughness_texture = Channel(Lookup("rgba.png", "raw"), 1);
  orm.geometry.texcoords = "st";
  Lotus::TextureInput scale_bias = Lookup("palette.png", "raw");
  scale_bias.scale = {2.0F, 2.0F, 2.0F, 1.0F};
  scale_bias.bias = {-0.5F, -0.5F, -0.5F, 0.0F};
  // The unresolved file keeps its authored path. Neither lookup names an
  // image, so both return their fallbacks.
  Lotus::TextureInput missing = palette();
  missing.texture = "./textures/missing.png|sRGB";
  missing.scale = {0.5F, 0.5F, 0.5F, 1.0F};
  missing.fallback = {0.9F, 0.2F, 0.6F, 1.0F};
  Lotus::TextureInput no_file = palette();
  no_file.texture = "|auto";
  no_file.fallback = {0.2F, 0.6F, 0.9F, 1.0F};
  Lotus::Material constant = Textured(palette(), "");
  constant.geometry.texcoord_fallback = {0.6F, 0.3F};
  Lotus::Material absent = Textured(palette(), "absent");
  absent.geometry.texcoord_fallback = {0.1F, 0.9F};
  Lotus::TextureInput transformed = palette();
  transformed.st_transform = Float(Transform2d(2, 2, 30, 0.25, 0));
  // Untranslated connections leave their inputs' defaults: the ramp's
  // metallic at a second texture-coordinate source, a colour output on
  // roughness and a scalar output on the base colour.
  Lotus::Material colour_on_scalar;
  Lotus::Preview(colour_on_scalar).base_color = {0.3F, 0.5F, 0.7F};

  using Sets = std::map<std::string, Texcoords>;
  const Sets unit{{"st", Corners(kUnit)}};
  const Sets wide{{"st", Corners(kWide)}};
  const Sets two{{"st", Corners(kUnit)}, {"uv1", Corners(kTurned)}};
  struct Entry {
    const char* name;
    Lotus::Material material;
    Sets texcoords;
  };
  const std::array<Entry, 25> cards{{
      {"UseMetadata", Textured(palette(TextureWrap::Black, TextureWrap::Black)), wide},
      {"Clamp", Textured(palette()), wide},
      {"Repeat", Textured(palette(TextureWrap::Repeat, TextureWrap::Repeat)), wide},
      {"Mirror", Textured(palette(TextureWrap::Mirror, TextureWrap::Mirror)), wide},
      {"Mixed", Textured(palette(TextureWrap::Repeat, TextureWrap::Black)), wide},
      {"Srgb", Textured(palette()), unit},
      {"Raw", Textured(Lookup("palette.png", "raw")), unit},
      {"Auto", Textured(Lookup("palette.png", "auto")), unit},
      {"Grey", Textured(Lookup("ramp.png", "auto")), unit},
      {"GreyAlpha", grey_alpha, unit},
      {"Alpha", alpha, unit},
      {"Orm", orm, unit},
      {"ScaleBias", Textured(scale_bias), unit},
      {"Missing", Textured(missing), unit},
      {"NoFile", Textured(no_file), unit},
      // Per vertex, which reaches the corners as per face vertex would.
      {"Vertex", Textured(palette()), unit},
      // (0, 0), (1, 0), (0, 1), (1, 1) indexed by 1, 0, 2, 3: mirrored in s.
      {"Indexed", Textured(palette()), {{"st", Corners({{{1, 0}, {0, 0}, {0, 1}, {1, 1}}})}}},
      {"Named", Textured(palette(), "uv1"), two},
      {"Constant", constant, unit},
      {"Absent", absent, unit},
      {"Transform2d", Textured(transformed), unit},
      {"SecondSource", Textured(palette()), two},
      {"ColourOnScalar", colour_on_scalar, unit},
      {"ScalarOnColour", Lotus::Material{}, unit},
      {"Minified",
          Textured(Lookup("checker.png", "raw", TextureWrap::Repeat, TextureWrap::Repeat)),
          unit},
  }};
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 5> kRows{1.6F, 0.8F, 0.0F, -0.8F, -1.6F};
  for (std::size_t i = 0; i < cards.size(); ++i) {
    const std::string name = cards[i].name;
    const std::string mesh = root + "/Cards/" + name;
    const std::string material = root + "/Looks/" + name;
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = placed.world_from_object[5] =
        placed.world_from_object[10] = 0.7F;
    placed.world_from_object[12] = kColumns[i % 5];
    placed.world_from_object[13] = kRows[i / 5];
    world.SetMesh(mesh, Card(cards[i].texcoords), placed);
    world.SetMaterial(material, cards[i].material);
    world.BindMaterial(mesh, material);
  }
}

namespace {

// scripts/material_fixtures.py's coarse sphere.
constexpr std::uint32_t kCoarseSegments = 16;
constexpr std::uint32_t kCoarseRings = 8;

using Point = std::array<double, 3>;
using Normal = std::array<float, 3>;

std::array<float, 3> Fixed(const Point& point) {
  return {Fixed(point[0]), Fixed(point[1]), Fixed(point[2])};
}

// A mesh as the adapter triangulates it: fans from each face's first vertex,
// or, left-handed, (v0, v[k + 1], v[k]) and for a quad (v2, v1, v0),
// (v2, v0, v3), so that every triangle winds counter-clockwise seen from
// outside. Each corner remembers its vertex, face and face-vertex index, to
// expand primvars of any interpolation.
struct Polygons {
  std::vector<Point> points;
  std::vector<std::vector<std::uint32_t>> faces;
  bool left_handed = false;

  struct Corner {
    std::uint32_t vertex;
    std::uint32_t face;
    std::uint32_t face_vertex;
  };

  std::vector<Corner> Corners() const {
    std::vector<Corner> corners;
    std::uint32_t first = 0;
    for (std::uint32_t face = 0; face < faces.size(); ++face) {
      const auto& vertices = faces[face];
      std::vector<std::array<std::uint32_t, 3>> triangles;
      if (left_handed && vertices.size() == 4) {
        // HdMeshUtil starts a left-handed quad's triangles at its third vertex.
        triangles = {{2, 1, 0}, {2, 0, 3}};
      } else {
        for (std::uint32_t k = 1; k + 1 < vertices.size(); ++k)
          triangles.push_back(left_handed ? std::array{0U, k + 1, k} : std::array{0U, k, k + 1});
      }
      for (const auto& triangle : triangles)
        for (const std::uint32_t i : triangle) corners.push_back({vertices[i], face, first + i});
      first += static_cast<std::uint32_t>(vertices.size());
    }
    return corners;
  }

  Lotus::MeshGeometry Geometry() const {
    Lotus::MeshGeometry mesh;
    for (const Point& point : points) mesh.positions.push_back(Fixed(point));
    const auto corners = Corners();
    for (std::size_t i = 0; i < corners.size(); i += 3) {
      mesh.triangles.push_back(
          {corners[i].vertex, corners[i + 1].vertex, corners[i + 2].vertex});
      mesh.source_faces.push_back(corners[i].face);
    }
    return mesh;
  }

  // Storm's coarse smooth normals, as Hd_SmoothNormals computes them in
  // float: each vertex sums cross(next - vertex, previous - vertex) over its
  // faces' corners in face order, reversed for left-handed faces, then
  // divides by the float length as GfVec3f::Normalize does.
  std::vector<Normal> SmoothNormals() const {
    const auto positions = Geometry().positions;
    std::vector<Normal> sums(points.size(), Normal{0.0F, 0.0F, 0.0F});
    for (const auto& vertices : faces) {
      const std::size_t count = vertices.size();
      for (std::size_t i = 0; i < count; ++i) {
        const auto& curr = positions[vertices[i]];
        auto prev = positions[vertices[(i + count - 1) % count]];
        auto next = positions[vertices[(i + 1) % count]];
        if (left_handed) std::swap(prev, next);
        const Normal a{next[0] - curr[0], next[1] - curr[1], next[2] - curr[2]};
        const Normal b{prev[0] - curr[0], prev[1] - curr[1], prev[2] - curr[2]};
        Normal& sum = sums[vertices[i]];
        sum[0] += a[1] * b[2] - a[2] * b[1];
        sum[1] += a[2] * b[0] - a[0] * b[2];
        sum[2] += a[0] * b[1] - a[1] * b[0];
      }
    }
    for (Normal& sum : sums) {
      const float length = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
      const double scale = 1.0 / std::max(length, 1e-10F);
      for (float& c : sum) c = static_cast<float>(c * scale);
    }
    return sums;
  }
};

// The coarse unit sphere, faces counter-clockwise seen from outside; with
// `reversed`, each face's vertices in reverse under left-handed orientation.
Polygons CoarseSphere(bool reversed = false) {
  Polygons sphere;
  sphere.points.push_back({0.0, 1.0, 0.0});
  for (std::uint32_t i = 1; i < kCoarseRings; ++i) {
    const double theta = kPi * i / kCoarseRings;
    for (std::uint32_t j = 0; j < kCoarseSegments; ++j) {
      const double phi = 2 * kPi * j / kCoarseSegments;
      sphere.points.push_back({std::sin(theta) * std::cos(phi), std::cos(theta),
          -std::sin(theta) * std::sin(phi)});
    }
  }
  sphere.points.push_back({0.0, -1.0, 0.0});
  const auto bottom = static_cast<std::uint32_t>(sphere.points.size() - 1);
  const auto ring = [](std::uint32_t i, std::uint32_t j) {
    return 1 + (i - 1) * kCoarseSegments + j % kCoarseSegments;
  };
  for (std::uint32_t j = 0; j < kCoarseSegments; ++j)
    sphere.faces.push_back({0, ring(1, j), ring(1, j + 1)});
  for (std::uint32_t i = 1; i + 1 < kCoarseRings; ++i)
    for (std::uint32_t j = 0; j < kCoarseSegments; ++j)
      sphere.faces.push_back(
          {ring(i, j), ring(i + 1, j), ring(i + 1, j + 1), ring(i, j + 1)});
  for (std::uint32_t j = 0; j < kCoarseSegments; ++j)
    sphere.faces.push_back({ring(kCoarseRings - 1, j), bottom, ring(kCoarseRings - 1, j + 1)});
  if (reversed) {
    for (auto& face : sphere.faces) std::reverse(face.begin(), face.end());
    sphere.left_handed = true;
  }
  return sphere;
}

// The coarse sphere's (s, t) per face vertex, in face order, times `scale`:
// scripts/material_fixtures.py's latlong.
std::vector<std::array<float, 2>> LatLong(std::array<double, 2> scale) {
  const double segments = kCoarseSegments, rings = kCoarseRings;
  std::vector<std::array<float, 2>> values;
  const auto st = [&](double s, double t) {
    values.push_back({static_cast<float>(s * scale[0]), static_cast<float>(t * scale[1])});
  };
  for (std::uint32_t j = 0; j < kCoarseSegments; ++j) {
    st((j + 0.5) / segments, 1);
    st(j / segments, 1 - 1 / rings);
    st((j + 1) / segments, 1 - 1 / rings);
  }
  for (std::uint32_t i = 1; i + 1 < kCoarseRings; ++i)
    for (std::uint32_t j = 0; j < kCoarseSegments; ++j) {
      const double top = 1 - i / rings, bottom = 1 - (i + 1) / rings;
      st(j / segments, top);
      st(j / segments, bottom);
      st((j + 1) / segments, bottom);
      st((j + 1) / segments, top);
    }
  for (std::uint32_t j = 0; j < kCoarseSegments; ++j) {
    st(j / segments, 1 / rings);
    st((j + 0.5) / segments, 0);
    st((j + 1) / segments, 1 / rings);
  }
  return values;
}

Texel Tilts(std::uint32_t x, std::uint32_t y) {
  return {std::uint8_t(32 + 64 * x), std::uint8_t(224 - 64 * y), 200, 255};
}

Texel TiltsDirectX(std::uint32_t x, std::uint32_t y) {
  return {std::uint8_t(32 + 64 * x), std::uint8_t(31 + 64 * y), 200, 255};
}

// An unsigned normal map decoded to signed by scale 2 and bias -1.
Lotus::TextureInput NormalMap(const std::string& file, const std::string& space = "raw",
    Lotus::TextureWrap wrap = Lotus::TextureWrap::Clamp) {
  Lotus::TextureInput lookup = Lookup(file, space, wrap, wrap);
  lookup.scale = {2.0F, 2.0F, 2.0F, 1.0F};
  lookup.bias = {-1.0F, -1.0F, -1.0F, 0.0F};
  return lookup;
}

Lotus::Material Bumpy(std::optional<Lotus::TextureInput> normal) {
  Lotus::Material material = Dielectric({0.7F, 0.7F, 0.7F}, 0.4F);
  if (normal) material.geometry.texcoords = "st";
  material.geometry.normal_texture = std::move(normal);
  return material;
}

// As a DirectX/OpenGL green convention error would read the map.
void FlippedGreen(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialNormals/Looks/Mapped";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  material.geometry.normal_texture->scale[1] = -2.0F;
  material.geometry.normal_texture->bias[1] = 1.0F;
  world.SetMaterial(key, material);
}

} // namespace

void SetMaterialNormals(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialNormals";
  SetStudio(world, root);

  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/tilts.png|raw", Image(4, kUnorm, Tilts));
  // Under auto the 8-bit three-channel map is sRGB.
  world.SetTexture("textures/tilts.png|auto", Image(4, Lotus::TextureFormat::Rgba8Srgb, Tilts));
  world.SetTexture("textures/tilts-dx.png|raw", Image(4, kUnorm, TiltsDirectX));

  Lotus::TextureInput unscaled = Lookup("tilts.png", "raw");
  Lotus::TextureInput directx = NormalMap("tilts-dx.png");
  directx.scale[1] = -2.0F;
  directx.bias[1] = 1.0F;
  // Without a lookup the constant names no texture-coordinate set, so it
  // takes the normal-only frame whether or not the mesh has st.
  Lotus::Material constant = Bumpy(std::nullopt);
  constant.geometry.normal = {0.4F, 0.3F, 0.866F};
  Lotus::Material absent = Bumpy(NormalMap("tilts.png"));
  absent.geometry.texcoords = "absent";
  absent.geometry.texcoord_fallback = {0.25F, 0.75F};
  Lotus::Material glossy = Metal({0.95F, 0.64F, 0.54F}, 0.25F, 1.0F);
  glossy.geometry.normal_texture = NormalMap("tilts.png", "raw", Lotus::TextureWrap::Repeat);
  glossy.geometry.texcoords = "st";
  const std::map<std::string, Lotus::Material> looks{
      {"Smooth", Dielectric({0.6F, 0.6F, 0.6F}, 0.3F)},
      {"Mapped", Bumpy(NormalMap("tilts.png"))},
      {"Auto", Bumpy(NormalMap("tilts.png", "auto"))},
      {"Unscaled", Bumpy(unscaled)},
      {"DirectX", Bumpy(directx)},
      {"Constant", constant},
      {"AbsentSet", absent},
      {"SphereMapped", Bumpy(NormalMap("tilts.png", "raw", Lotus::TextureWrap::Repeat))},
      {"SphereGlossy", glossy},
  };
  for (const auto& [name, material] : looks) world.SetMaterial(root + "/Looks/" + name, material);

  // Expands per-vertex, uniform or face-varying values to the corners.
  const Polygons sphere = CoarseSphere();
  const auto corners = sphere.Corners();
  const auto per_vertex = [&](const std::vector<Normal>& values) {
    std::vector<Normal> result;
    for (const auto& corner : corners) result.push_back(values[corner.vertex]);
    return result;
  };
  std::vector<Normal> points, inward, face_normals;
  for (const Point& point : sphere.points) {
    points.push_back(Fixed(point));
    inward.push_back(Fixed(Point{-point[0], -point[1], -point[2]}));
  }
  for (const auto& face : sphere.faces) {
    Point centre{0.0, 0.0, 0.0};
    for (const auto vertex : face)
      for (int k = 0; k < 3; ++k) centre[k] += sphere.points[vertex][k];
    const double length =
        std::sqrt(centre[0] * centre[0] + centre[1] * centre[1] + centre[2] * centre[2]);
    face_normals.push_back(Fixed(Point{centre[0] / length, centre[1] / length,
        centre[2] / length}));
  }
  std::vector<Normal> uniform;
  for (const auto& corner : corners) uniform.push_back(face_normals[corner.face]);
  const auto latlong = LatLong({4.0, 2.0});
  std::vector<std::array<float, 2>> mapped_st;
  for (const auto& corner : corners) mapped_st.push_back(latlong[corner.face_vertex]);

  const auto sphere_mesh = [&](std::vector<Normal> normals, bool mapped) {
    Lotus::MeshGeometry mesh = sphere.Geometry();
    mesh.normals = std::move(normals);
    if (mapped) mesh.texcoords["st"] = mapped_st;
    return mesh;
  };
  const std::vector<Normal> smooth = per_vertex(sphere.SmoothNormals());
  const Polygons reversed = CoarseSphere(true);
  Lotus::MeshGeometry left_handed = reversed.Geometry();
  const auto reversed_smooth = reversed.SmoothNormals();
  for (const auto& corner : reversed.Corners())
    left_handed.normals.push_back(reversed_smooth[corner.vertex]);
  const auto card = [](const Face& st) { return Card({{"st", Corners(st)}}); };

  struct Entry {
    const char* name;
    const char* material;
    Lotus::MeshGeometry geometry;
    std::array<float, 3> scale;
  };
  constexpr std::array<float, 3> kSphere{0.35F, 0.35F, 0.35F};
  constexpr std::array<float, 3> kCard{0.7F, 0.7F, 0.7F};
  const std::array<Entry, 25> objects{{
      {"Faceted", "Smooth", sphere_mesh({}, false), kSphere},
      {"Vertex", "Smooth", sphere_mesh(per_vertex(points), false), kSphere},
      // Indexed by the face-vertex indices: the vertex normals again.
      {"FaceVarying", "Smooth", sphere_mesh(per_vertex(points), false), kSphere},
      {"Uniform", "Smooth", sphere_mesh(uniform, false), kSphere},
      // primvars:normals wins over the normals attribute's (0, 0, 1).
      {"Primvar", "Smooth", sphere_mesh(per_vertex(points), false), kSphere},
      {"Computed", "Smooth", sphere_mesh(smooth, false), kSphere},
      {"LeftHanded", "Smooth", left_handed, kSphere},
      // Three normals for 114 points: ignored, so catmullClark computes them.
      {"Malformed", "Smooth", sphere_mesh(smooth, false), kSphere},
      {"Bilinear", "Smooth", sphere_mesh({}, false), kSphere},
      // The shader turns them to the geometric normal's side.
      {"Inward", "Smooth", sphere_mesh(per_vertex(inward), false), kSphere},
      {"Mapped", "Mapped", card(kUnit), kCard},
      {"Auto", "Auto", card(kUnit), kCard},
      {"Unscaled", "Unscaled", card(kUnit), kCard},
      {"DirectX", "DirectX", card(kUnit), kCard},
      {"Constant", "Constant", card(kUnit), kCard},
      {"MirroredS", "Mapped", card({{{1, 0}, {0, 0}, {0, 1}, {1, 1}}}), kCard},
      {"Rotated", "Mapped", card(kTurned), kCard},
      {"MirroredTransform", "Mapped", card(kUnit), {-0.7F, 0.7F, 0.7F}},
      {"Stretched", "Mapped", card(kUnit), {0.7F, 0.35F, 0.7F}},
      {"AbsentSet", "AbsentSet", card(kUnit), kCard},
      {"SphereVertex", "SphereMapped", sphere_mesh(per_vertex(points), true), kSphere},
      {"SphereFaceted", "SphereMapped", sphere_mesh({}, true), kSphere},
      {"SphereComputed", "SphereMapped", sphere_mesh(smooth, true), kSphere},
      {"SphereGlossy", "SphereGlossy", sphere_mesh(per_vertex(points), true), kSphere},
      {"SphereConstant", "Constant", sphere_mesh(per_vertex(points), true), kSphere},
  }};
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 5> kRows{1.6F, 0.8F, 0.0F, -0.8F, -1.6F};
  for (std::size_t i = 0; i < objects.size(); ++i) {
    const std::string mesh = root + "/Objects/" + objects[i].name;
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = objects[i].scale[0];
    placed.world_from_object[5] = objects[i].scale[1];
    placed.world_from_object[10] = objects[i].scale[2];
    placed.world_from_object[12] = kColumns[i % 5];
    placed.world_from_object[13] = kRows[i / 5];
    world.SetMesh(mesh, objects[i].geometry, placed);
    world.BindMaterial(mesh, root + "/Looks/" + objects[i].material);
  }
}

namespace {

// scripts/material_fixtures.py's GLOW, as stb decodes Radiance RGBE:
// mantissa * 2^(exponent - 136) in float, alpha 1. Under sRGB the adapter
// decodes each colour component in double, as for any float image Hio
// reports sRGB.
Lotus::Texture Glow(bool srgb) {
  Lotus::Texture texture;
  texture.width = texture.height = 4;
  texture.format = Lotus::TextureFormat::Rgba32Float;
  for (std::uint32_t y = 0; y < 4; ++y)
    for (std::uint32_t x = 0; x < 4; ++x) {
      const float unit = std::ldexp(1.0F, static_cast<int>(127 + y) - 136);
      std::array<double, 4> value{(240 - 50 * x) * unit, (80 + 50 * x) * unit, 160 * unit, 1.0};
      for (int c = 0; c < 4; ++c) {
        if (srgb && c < 3)
          value[c] = value[c] <= 0.04045 ? value[c] / 12.92
                                         : std::pow((value[c] + 0.055) / 1.055, 2.4);
        const auto texel = static_cast<float>(value[c]);
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&texel);
        texture.texels.insert(texture.texels.end(), bytes, bytes + sizeof(texel));
      }
    }
  return texture;
}

Lotus::Material Emissive(const std::array<float, 3>& emission) {
  Lotus::Material material;
  Lotus::Preview(material).emission = emission;
  return material;
}

// A material whose emission is `lookup`, at st.
Lotus::Material Glowing(Lotus::TextureInput lookup) {
  Lotus::Material material;
  Lotus::Preview(material).emission_texture = std::move(lookup);
  material.geometry.texcoords = "st";
  return material;
}

// As a colour-space error would decode the sRGB emission map.
void RawEmission(Lotus::RenderWorld& world) {
  const std::string key = "textures/palette.png|sRGB";
  Lotus::Texture texture = *world.Commit().scene->textures.at(key);
  texture.format = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture(key, std::move(texture));
}

} // namespace

void SetMaterialEmission(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialEmission";
  SetStudio(world, root);

  constexpr auto kSrgb = Lotus::TextureFormat::Rgba8Srgb;
  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, kSrgb, Palette));
  world.SetTexture("textures/palette.png|raw", Image(4, kUnorm, Palette));
  world.SetTexture("textures/palette.png|auto", Image(4, kSrgb, Palette));
  world.SetTexture("textures/ramp.png|auto", Image(4, kUnorm, Ramp));
  // Under raw and auto the float image stays linear.
  world.SetTexture("textures/glow.hdr|raw", Glow(false));
  world.SetTexture("textures/glow.hdr|auto", Glow(false));
  world.SetTexture("textures/glow.hdr|sRGB", Glow(true));

  using Lotus::TextureWrap;
  Lotus::Material metal = Metal({0.95F, 0.64F, 0.54F}, 0.25F, 1.0F);
  Lotus::Preview(metal).emission = {0.6F, 0.2F, 0.1F};
  Lotus::TextureInput scale_bias = Lookup("palette.png", "raw");
  scale_bias.scale = {3.0F, 3.0F, 3.0F, 1.0F};
  scale_bias.bias = {0.2F, 0.1F, 0.0F, 0.0F};
  // The unresolved file keeps its authored path and returns its fallback.
  Lotus::TextureInput missing = Lookup("palette.png", "sRGB");
  missing.texture = "./textures/missing.png|sRGB";
  missing.fallback = {2.0F, 1.0F, 0.5F, 1.0F};
  Lotus::TextureInput inverted = Lookup("palette.png", "raw");
  inverted.scale = {-1.0F, -1.0F, -1.0F, 1.0F};
  inverted.bias = {1.0F, 1.0F, 1.0F, 0.0F};
  Lotus::Material shared = Glowing(Lookup("palette.png", "sRGB"));
  Lotus::Preview(shared).base_color_texture = Lookup("palette.png", "sRGB");
  Lotus::Material unlit = Glowing(Lookup("palette.png", "sRGB"));
  Lotus::Preview(unlit).base_color = {0.0F, 0.0F, 0.0F};
  Lotus::Preview(unlit).ior = 1.0F;
  const std::map<std::string, Lotus::Material> looks{
      {"Warm", Emissive({1.0F, 0.6F, 0.2F})},
      {"Bright", Emissive({6.0F, 6.0F, 6.0F})},
      {"Dim", Emissive({0.05F, 0.1F, 0.2F})},
      // Authored (2, -1, 0.5).
      {"Clamped", Emissive({2.0F, 0.0F, 0.5F})},
      // Authored (inf, 1, 1): a non-finite component keeps the default.
      {"NonFinite", Lotus::Material{}},
      {"Metal", metal},
      {"Cool", Emissive({0.4F, 0.8F, 1.0F})},
      {"Srgb", Glowing(Lookup("palette.png", "sRGB"))},
      {"Raw", Glowing(Lookup("palette.png", "raw"))},
      {"Auto", Glowing(Lookup("palette.png", "auto"))},
      {"Grey", Glowing(Lookup("ramp.png", "auto"))},
      {"ScaleBias", Glowing(scale_bias)},
      {"Missing", Glowing(missing)},
      {"Inverted", Glowing(inverted)},
      {"Hdr", Glowing(Lookup("glow.hdr", "raw"))},
      {"HdrAuto", Glowing(Lookup("glow.hdr", "auto"))},
      {"HdrSrgb", Glowing(Lookup("glow.hdr", "sRGB"))},
      {"SphereTextured",
          Glowing(Lookup("palette.png", "sRGB", TextureWrap::Repeat, TextureWrap::Repeat))},
      {"Shared", shared},
      {"Unlit", unlit},
      {"Base", Dielectric({0.6F, 0.6F, 0.6F}, 0.3F)},
  };
  for (const auto& [name, material] : looks) world.SetMaterial(root + "/Looks/" + name, material);

  const Polygons sphere = CoarseSphere();
  const auto corners = sphere.Corners();
  Lotus::MeshGeometry faceted = sphere.Geometry();
  Lotus::MeshGeometry smooth = faceted;
  for (const auto& corner : corners) smooth.normals.push_back(Fixed(sphere.points[corner.vertex]));
  Lotus::MeshGeometry textured = faceted;
  const auto latlong = LatLong({4.0, 2.0});
  for (const auto& corner : corners) textured.texcoords["st"].push_back(latlong[corner.face_vertex]);
  const Lotus::MeshGeometry plain = Card({});
  const Lotus::MeshGeometry mapped = Card({{"st", Corners(kUnit)}});
  // Wound clockwise seen from the camera: (0, 3, 2), (0, 2, 1).
  Lotus::MeshGeometry back = plain;
  back.triangles = {{0, 3, 2}, {0, 2, 1}};
  // Two quads, of which a GeomSubset binds the right one.
  const Lotus::MeshGeometry split = TwoQuads();

  struct Entry {
    const char* name;
    const char* material;
    const Lotus::MeshGeometry& geometry;
    std::array<float, 3> scale;
    double rotate_x;
  };
  constexpr std::array<float, 3> kSphere{0.35F, 0.35F, 0.35F};
  constexpr std::array<float, 3> kCard{0.7F, 0.7F, 0.7F};
  const std::array<Entry, 25> objects{{
      {"Warm", "Warm", plain, kCard, 0},
      {"Bright", "Bright", plain, kCard, 0},
      {"Dim", "Dim", plain, kCard, 0},
      {"Clamped", "Clamped", plain, kCard, 0},
      {"NonFinite", "NonFinite", plain, kCard, 0},
      {"Metal", "Metal", smooth, kSphere, 0},
      {"Back", "Warm", back, kCard, 0},
      {"Mirrored", "Warm", plain, {-0.7F, 0.7F, 0.7F}, 0},
      {"Stretched", "Warm", plain, {0.7F, 0.35F, 0.7F}, 0},
      {"Sphere", "Cool", faceted, kSphere, 0},
      {"Srgb", "Srgb", mapped, kCard, 0},
      {"Raw", "Raw", mapped, kCard, 0},
      {"Auto", "Auto", mapped, kCard, 0},
      {"Grey", "Grey", mapped, kCard, 0},
      {"ScaleBias", "ScaleBias", mapped, kCard, 0},
      {"Missing", "Missing", mapped, kCard, 0},
      {"Inverted", "Inverted", mapped, kCard, 0},
      {"Hdr", "Hdr", mapped, kCard, 0},
      {"HdrAuto", "HdrAuto", mapped, kCard, 0},
      {"HdrSrgb", "HdrSrgb", mapped, kCard, 0},
      {"Tilted", "Warm", plain, kCard, 60},
      {"TexturedSphere", "SphereTextured", textured, kSphere, 0},
      {"Shared", "Shared", mapped, kCard, 0},
      {"Unlit", "Unlit", mapped, kCard, 0},
      {"Subset", "Base", split, kCard, 0},
  }};
  constexpr std::array<double, 5> kColumns{-1.6, -0.8, 0.0, 0.8, 1.6};
  constexpr std::array<double, 5> kRows{1.6, 0.8, 0.0, -0.8, -1.6};
  for (std::size_t i = 0; i < objects.size(); ++i) {
    const Entry& object = objects[i];
    const std::string mesh = root + "/Objects/" + object.name;
    const Matrix4d translation{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0,
        kColumns[i % 5], kRows[i / 5], 0, 1};
    const Matrix4d scale{object.scale[0], 0, 0, 0, 0, object.scale[1], 0, 0,
        0, 0, object.scale[2], 0, 0, 0, 0, 1};
    Lotus::MeshInstance placed;
    placed.world_from_object =
        ToFloat(Multiply(translation, Multiply(RotationX(object.rotate_x), scale)));
    if (&object.geometry == &split) {
      world.SetMesh(mesh, FacesOf(split, {0}), placed);
      world.SetMesh(mesh + ".lotus:subset:Panel", FacesOf(split, {1}), placed);
      world.BindMaterial(mesh + ".lotus:subset:Panel", root + "/Looks/Warm");
    } else {
      world.SetMesh(mesh, object.geometry, placed);
    }
    world.BindMaterial(mesh, root + "/Looks/" + object.material);
  }
}

namespace {

// scripts/material_fixtures.py's cutout.png: a green gradient whose alpha is
// an opaque disc, a ring of 96 and transparent corners.
Texel Cutout(std::uint32_t x, std::uint32_t y) {
  const int dx = 2 * static_cast<int>(x) - 7, dy = 2 * static_cast<int>(y) - 7;
  const int distance = dx * dx + dy * dy;
  return {std::uint8_t(60 + 20 * x), std::uint8_t(200 - 15 * y), 60,
      std::uint8_t(distance <= 26 ? 255 : distance <= 50 ? 96 : 0)};
}

Lotus::Material Covered(float opacity, float threshold = 0.0F) {
  Lotus::Material material;
  Lotus::Preview(material).base_color = {0.2F, 0.6F, 0.7F};
  material.geometry.opacity = opacity;
  material.geometry.opacity_threshold = threshold;
  return material;
}

// A material whose base colour and coverage are `lookup`'s RGB and alpha,
// at st.
Lotus::Material Masked(const Lotus::TextureInput& lookup, float threshold = 0.5F) {
  Lotus::Material material = Textured(lookup);
  material.geometry.opacity_texture = Channel(lookup, 3);
  material.geometry.opacity_threshold = threshold;
  return material;
}

// As a decoder that treats alpha as colour would read the sRGB images.
void SrgbAlpha(Lotus::RenderWorld& world) {
  for (const auto& [key, texture] : world.Commit().scene->textures) {
    if (texture->format != Lotus::TextureFormat::Rgba8Srgb) continue;
    Lotus::Texture decoded = *texture;
    for (std::size_t i = 3; i < decoded.texels.size(); i += 4) {
      const double value = decoded.texels[i] / 255.0;
      const double linear =
          value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
      decoded.texels[i] = static_cast<std::uint8_t>(std::lround(linear * 255.0));
    }
    world.SetTexture(key, std::move(decoded));
  }
}

} // namespace

void SetMaterialAlpha(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialAlpha";
  SetStudio(world, root);

  constexpr auto kSrgb = Lotus::TextureFormat::Rgba8Srgb;
  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  // Under auto the 8-bit two-channel image stays linear.
  world.SetTexture("textures/rgba.png|sRGB", Image(4, kSrgb, Rgba));
  world.SetTexture("textures/cutout.png|sRGB", Image(8, kSrgb, Cutout));
  world.SetTexture("textures/grey-alpha.png|auto", Image(4, kUnorm, GreyAlpha));
  world.SetTexture("textures/ramp.png|raw", Image(4, kUnorm, Ramp));
  world.SetTexture("textures/palette.png|sRGB", Image(4, kSrgb, Palette));
  world.SetTexture("textures/checker.png|raw", Image(64, kUnorm, Checker));

  using Lotus::TextureWrap;
  Lotus::Material ramp = Covered(1.0F, 0.5F);
  ramp.geometry.opacity_texture = Channel(Lookup("ramp.png", "raw"), 0);
  ramp.geometry.texcoords = "st";
  Lotus::TextureInput inverse = Channel(Lookup("cutout.png", "sRGB"), 3);
  inverse.scale = {1.0F, 1.0F, 1.0F, -1.0F};
  inverse.bias = {0.0F, 0.0F, 0.0F, 1.0F};
  Lotus::Material inverted = Covered(1.0F, 0.5F);
  inverted.geometry.opacity_texture = inverse;
  inverted.geometry.texcoords = "st";
  // The unresolved file keeps its authored path and returns its fallback.
  Lotus::TextureInput missing = Lookup("palette.png", "sRGB");
  missing.texture = "./textures/missing.png|sRGB";
  missing.fallback = {0.9F, 0.2F, 0.6F, 0.3F};
  Lotus::Material minified = Covered(1.0F, 0.5F);
  minified.geometry.opacity_texture =
      Channel(Lookup("checker.png", "raw", TextureWrap::Repeat, TextureWrap::Repeat), 0);
  minified.geometry.texcoords = "st";
  Lotus::Material glowing_mask = Masked(Lookup("cutout.png", "sRGB"));
  Lotus::Preview(glowing_mask).base_color_texture.reset();
  Lotus::Preview(glowing_mask).emission = {1.0F, 0.6F, 0.2F};
  Lotus::Material glowing_half = Emissive({1.0F, 0.6F, 0.2F});
  glowing_half.geometry.opacity = 0.5F;
  const std::map<std::string, Lotus::Material> looks{
      {"Half", Covered(0.5F)},
      {"Quarter", Covered(0.25F)},
      {"Zero", Covered(0.0F)},
      // opacityMode is not read: presence as for every material.
      {"Presence", Covered(0.5F)},
      // Authored opacity 1.5 and threshold 2: equal once clamped.
      {"Clamped", Covered(1.0F, 1.0F)},
      {"Below", Covered(0.4F, 0.5F)},
      {"Equal", Covered(0.5F, 0.5F)},
      {"Above", Covered(0.6F, 0.5F)},
      // Authored -inf and inf, which keep the defaults.
      {"NonFinite", Covered(1.0F)},
      // The threshold's texture connection is not translated.
      {"ThresholdMap", Covered(0.5F)},
      {"Alpha", Masked(Lookup("rgba.png", "sRGB"))},
      {"Cutout", Masked(Lookup("cutout.png", "sRGB"))},
      {"GreyAlpha", Masked(Lookup("grey-alpha.png", "auto"))},
      {"Ramp", ramp},
      {"NoAlpha", Masked(Lookup("palette.png", "sRGB"))},
      {"Fractional", Masked(Lookup("cutout.png", "sRGB"), 0.0F)},
      {"Inverted", inverted},
      {"BlackBorder",
          Masked(Lookup("palette.png", "sRGB", TextureWrap::Black, TextureWrap::Black))},
      {"Missing", Masked(missing, 0.0F)},
      {"Minified", minified},
      {"SphereCutout",
          Masked(Lookup("cutout.png", "sRGB", TextureWrap::Repeat, TextureWrap::Repeat))},
      {"GlowingMask", glowing_mask},
      {"GlowingHalf", glowing_half},
  };
  for (const auto& [name, material] : looks) world.SetMaterial(root + "/Looks/" + name, material);

  const Polygons sphere = CoarseSphere();
  const auto latlong = LatLong({4.0, 2.0});
  Lotus::MeshGeometry masked_sphere = sphere.Geometry();
  for (const auto& corner : sphere.Corners()) {
    masked_sphere.normals.push_back(Fixed(sphere.points[corner.vertex]));
    masked_sphere.texcoords["st"].push_back(latlong[corner.face_vertex]);
  }
  const Lotus::MeshGeometry plain = Card({});
  const Lotus::MeshGeometry mapped = Card({{"st", Corners(kUnit)}});
  const Lotus::MeshGeometry wide = Card({{"st", Corners(kWide)}});
  Lotus::MeshGeometry stacked;
  stacked.positions = {{-0.5F, -0.5F, 0.0F}, {0.5F, -0.5F, 0.0F}, {0.5F, 0.5F, 0.0F},
      {-0.5F, 0.5F, 0.0F}, {-0.15F, -0.15F, 0.4F}, {0.45F, -0.15F, 0.4F},
      {0.45F, 0.45F, 0.4F}, {-0.15F, 0.45F, 0.4F}};
  stacked.triangles = {{0, 1, 2}, {0, 2, 3}, {4, 5, 6}, {4, 6, 7}};
  stacked.source_faces = {0, 0, 1, 1};

  struct Entry {
    const char* name;
    // Unbound when null.
    const char* material;
    const Lotus::MeshGeometry& geometry;
    float scale;
  };
  constexpr float kSphere = 0.35F;
  constexpr float kCard = 0.7F;
  const std::array<Entry, 25> objects{{
      {"Half", "Half", plain, kCard},
      {"Quarter", "Quarter", plain, kCard},
      {"Zero", "Zero", plain, kCard},
      {"Presence", "Presence", plain, kCard},
      {"Clamped", "Clamped", plain, kCard},
      {"Below", "Below", plain, kCard},
      {"Equal", "Equal", plain, kCard},
      {"Above", "Above", plain, kCard},
      {"NonFinite", "NonFinite", plain, kCard},
      {"ThresholdMap", "ThresholdMap", mapped, kCard},
      {"Alpha", "Alpha", mapped, kCard},
      {"Cutout", "Cutout", mapped, kCard},
      {"GreyAlpha", "GreyAlpha", mapped, kCard},
      {"Ramp", "Ramp", mapped, kCard},
      {"NoAlpha", "NoAlpha", mapped, kCard},
      {"Fractional", "Fractional", mapped, kCard},
      {"Inverted", "Inverted", mapped, kCard},
      {"BlackBorder", "BlackBorder", wide, kCard},
      {"Missing", "Missing", mapped, kCard},
      {"Minified", "Minified", mapped, kCard},
      {"Stacked", "Half", stacked, kCard},
      {"SphereCutout", "SphereCutout", masked_sphere, kSphere},
      {"GlowingMask", "GlowingMask", mapped, kCard},
      {"GlowingHalf", "GlowingHalf", plain, kCard},
      // displayOpacity 0.3 is its coverage.
      {"DisplayOpacity", nullptr, plain, kCard},
  }};
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 5> kRows{1.6F, 0.8F, 0.0F, -0.8F, -1.6F};
  for (std::size_t i = 0; i < objects.size(); ++i) {
    const Entry& object = objects[i];
    const std::string mesh = root + "/Objects/" + object.name;
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = placed.world_from_object[5] =
        placed.world_from_object[10] = object.scale;
    placed.world_from_object[12] = kColumns[i % 5];
    placed.world_from_object[13] = kRows[i / 5];
    world.SetMesh(mesh, object.geometry, placed);
    if (object.material != nullptr) {
      world.BindMaterial(mesh, root + "/Looks/" + object.material);
    } else {
      const std::string display = mesh + ".lotus:displayColor";
      Lotus::Material covered = Dielectric({0.2F, 0.6F, 0.7F});
      covered.geometry.opacity = 0.3F;
      world.SetMaterial(display, covered);
      world.BindMaterial(mesh, display);
    }
  }
}

namespace {

Lotus::StandardSurface& StandardModel(Lotus::Material& material) {
  return std::get<Lotus::StandardSurface>(material.surface);
}

Lotus::Material Standard(const std::array<float, 3>& base = {0.8F, 0.8F, 0.8F},
    float roughness = 0.2F) {
  Lotus::Material material;
  auto& surface = material.surface.emplace<Lotus::StandardSurface>();
  surface.base_color.value = base;
  surface.specular_roughness.value = roughness;
  return material;
}

// A MaterialX image lookup: its address modes default to periodic.
Lotus::TextureInput Periodic(const std::string& file, const std::string& space) {
  return Lookup(file, space, Lotus::TextureWrap::Repeat, Lotus::TextureWrap::Repeat);
}

// A Standard Surface whose base_color is `lookup`, at `texcoords`.
Lotus::Material StandardTextured(Lotus::TextureInput lookup, std::string texcoords = "st") {
  Lotus::Material material = Standard();
  StandardModel(material).base_color.texture = std::move(lookup);
  material.geometry.texcoords = std::move(texcoords);
  return material;
}

// An ND_normalmap of tilts.png with scale `scale`.
Lotus::Material StandardBumpy(float scale) {
  Lotus::Material material = Standard({0.7F, 0.7F, 0.7F}, 0.4F);
  Lotus::TextureInput lookup = Periodic("tilts.png", "raw");
  lookup.scale = {2.0F * scale, 2.0F * scale, 2.0F, 1.0F};
  lookup.bias = {-scale, -scale, -1.0F, 0.0F};
  lookup.fallback = {-scale, -scale, -1.0F, 1.0F};
  material.geometry.normal_texture = lookup;
  material.geometry.texcoords = "st";
  return material;
}

// As a translator that ignored the base weight would read the image.
void UnweightedImage(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialMtlx/Looks/WeightedImage";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  StandardModel(material).base.value = 1.0F;
  world.SetMaterial(key, material);
}

} // namespace

void SetMaterialMtlx(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialMtlx";
  SetStudio(world, root);

  // MaterialX images are raw unless their colour space is an sRGB one.
  constexpr auto kSrgb = Lotus::TextureFormat::Rgba8Srgb;
  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, kSrgb, Palette));
  world.SetTexture("textures/palette.png|raw", Image(4, kUnorm, Palette));
  world.SetTexture("textures/rgba.png|raw", Image(4, kUnorm, Rgba));
  world.SetTexture("textures/ramp.png|raw", Image(4, kUnorm, Ramp));
  world.SetTexture("textures/tilts.png|raw", Image(4, kUnorm, Tilts));

  using Lotus::TextureWrap;
  constexpr std::array<float, 3> kTeal{0.2F, 0.6F, 0.7F};
  constexpr std::array<float, 3> kCopper{0.95F, 0.64F, 0.54F};
  constexpr std::array<float, 3> kBlack{0.0F, 0.0F, 0.0F};
  Lotus::Material metal = Standard(kCopper, 0.3F);
  StandardModel(metal).metalness.value = 1.0F;
  Lotus::Material ior = Standard({0.1F, 0.2F, 0.6F}, 0.1F);
  StandardModel(ior).specular_ior = 2.5F;
  Lotus::Material no_specular = Standard({0.6F, 0.6F, 0.6F}, 0.1F);
  StandardModel(no_specular).specular.value = 0.0F;
  // emission x emission_color, in float.
  Lotus::Material emissive = Standard(kBlack);
  StandardModel(emissive).emission.value = 2.0F;
  StandardModel(emissive).emission_color.value = {1.0F, 0.6F, 0.2F};
  Lotus::Material opacity = Standard(kTeal);
  opacity.geometry.opacity = 0.5F;
  // base 1.5 x (1, 0.5, -0.25), metalness -1 and roughness 1.5, clamped.
  Lotus::Material clamped = Standard({1.0F, 0.5F, 0.0F}, 1.0F);
  Lotus::TextureInput weighted = Periodic("palette.png", "sRGB");
  weighted.fallback = {0.0F, 0.0F, 0.0F, 1.0F};
  Lotus::Material channels = Standard(kCopper);
  StandardModel(channels).metalness.texture = Channel(Periodic("rgba.png", "raw"), 2);
  StandardModel(channels).specular_roughness.texture = Periodic("ramp.png", "raw");
  channels.geometry.texcoords = "st";
  Lotus::Material emission_map = Standard(kBlack);
  Lotus::Material weighted_image = StandardTextured(weighted);
  StandardModel(weighted_image).base.value = 0.5F;
  Lotus::Material weighted_base = Standard({0.9F, 0.3F, 0.1F});
  StandardModel(weighted_base).base.value = 0.5F;
  Lotus::Material lobes = Standard(kTeal);
  StandardModel(lobes).coat.value = 1.0F;
  StandardModel(lobes).sheen.value = 0.5F;
  StandardModel(emission_map).emission.value = 1.0F;
  StandardModel(emission_map).emission_color.texture = Periodic("palette.png", "raw");
  emission_map.geometry.texcoords = "st";
  const std::map<std::string, Lotus::Material> looks{
      {"Defaults", Standard()},
      {"Weighted", weighted_base},
      {"Metal", metal},
      {"Ior", ior},
      {"NoSpecular", no_specular},
      {"Emissive", emissive},
      {"Opacity", opacity},
      {"Clamped", clamped},
      {"Lobes", lobes},
      // The MaterialX surface wins over the red UsdPreviewSurface.
      {"Precedence", Standard({0.1F, 0.2F, 0.8F})},
      {"Srgb", StandardTextured(Periodic("palette.png", "sRGB"))},
      {"Raw", StandardTextured(Periodic("palette.png", "raw"))},
      {"WeightedImage", weighted_image},
      {"Channels", channels},
      {"EmissionMap", emission_map},
      {"Clamp", StandardTextured(Lookup("palette.png", "sRGB"))},
      {"Mirror", StandardTextured(Lookup("palette.png", "sRGB", TextureWrap::Mirror,
                     TextureWrap::Mirror))},
      {"Constant", StandardTextured(Lookup("palette.png", "sRGB", TextureWrap::Black,
                       TextureWrap::Black))},
      {"Named", StandardTextured(Periodic("palette.png", "sRGB"), "uv1")},
      {"NormalMap", StandardBumpy(1.0F)},
      {"NormalScale", StandardBumpy(0.5F)},
      {"Tiled", StandardTextured(Periodic("palette.png", "sRGB"))},
      // An image without a file is its default.
      {"Fileless", Standard({0.2F, 0.6F, 0.9F})},
      // A power of a lookup is not folded: base_color keeps its default.
      {"Untranslated", Standard()},
  };
  for (const auto& [name, material] : looks) world.SetMaterial(root + "/Looks/" + name, material);

  const Polygons sphere = CoarseSphere();
  const auto corners = sphere.Corners();
  Lotus::MeshGeometry smooth = sphere.Geometry();
  for (const auto& corner : corners) smooth.normals.push_back(Fixed(sphere.points[corner.vertex]));
  Lotus::MeshGeometry bumpy = smooth;
  const auto latlong = LatLong({4.0, 2.0});
  for (const auto& corner : corners) bumpy.texcoords["st"].push_back(latlong[corner.face_vertex]);
  const Lotus::MeshGeometry plain = Card({});
  const Lotus::MeshGeometry mapped = Card({{"st", Corners(kUnit)}});
  const Lotus::MeshGeometry wide = Card({{"st", Corners(kWide)}});
  const Lotus::MeshGeometry named =
      Card({{"st", Corners(kUnit)}, {"uv1", Corners(kTurned)}});

  struct Entry {
    const char* name;
    const char* material;
    const Lotus::MeshGeometry& geometry;
    float scale;
  };
  constexpr float kSphere = 0.35F;
  constexpr float kCard = 0.7F;
  const std::array<Entry, 25> objects{{
      {"Defaults", "Defaults", smooth, kSphere},
      {"Weighted", "Weighted", smooth, kSphere},
      {"Metal", "Metal", smooth, kSphere},
      {"Ior", "Ior", smooth, kSphere},
      {"NoSpecular", "NoSpecular", smooth, kSphere},
      {"Emissive", "Emissive", plain, kCard},
      {"Opacity", "Opacity", plain, kCard},
      {"Clamped", "Clamped", plain, kCard},
      {"Lobes", "Lobes", plain, kCard},
      {"Precedence", "Precedence", plain, kCard},
      {"Srgb", "Srgb", mapped, kCard},
      {"Raw", "Raw", mapped, kCard},
      {"WeightedImage", "WeightedImage", mapped, kCard},
      {"Channels", "Channels", mapped, kCard},
      {"EmissionMap", "EmissionMap", mapped, kCard},
      {"Periodic", "Srgb", wide, kCard},
      {"Clamp", "Clamp", wide, kCard},
      {"Mirror", "Mirror", wide, kCard},
      {"Constant", "Constant", wide, kCard},
      {"Named", "Named", named, kCard},
      {"NormalMap", "NormalMap", bumpy, kSphere},
      {"NormalScale", "NormalScale", mapped, kCard},
      {"Tiled", "Tiled", mapped, kCard},
      {"Fileless", "Fileless", plain, kCard},
      {"Untranslated", "Untranslated", mapped, kCard},
  }};
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 5> kRows{1.6F, 0.8F, 0.0F, -0.8F, -1.6F};
  for (std::size_t i = 0; i < objects.size(); ++i) {
    const Entry& object = objects[i];
    const std::string mesh = root + "/Objects/" + object.name;
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = placed.world_from_object[5] =
        placed.world_from_object[10] = object.scale;
    placed.world_from_object[12] = kColumns[i % 5];
    placed.world_from_object[13] = kRows[i / 5];
    world.SetMesh(mesh, object.geometry, placed);
    world.BindMaterial(mesh, root + "/Looks/" + object.material);
  }
}

namespace {

// MaterialX's srgb_texture decoding, in double precision as the adapter
// folds a constant.
double SrgbToLinear(double value) {
  return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

// ND_place2d's map of (s, t). ND_rotate2d turns (x, y) by `degrees` into
// (c x + s y, -s x + c y). Order 0 divides by the scale, rotates and
// subtracts the offset, about the pivot; order 1 subtracts the offset,
// rotates and divides by the scale.
St Place2d(const std::array<double, 2>& pivot, const std::array<double, 2>& scale,
    double degrees, const std::array<double, 2>& offset, int order) {
  const double c = std::cos(degrees * (kPi / 180.0)), s = std::sin(degrees * (kPi / 180.0));
  St m{};
  if (order == 0) {
    m[0] = c / scale[0], m[1] = s / scale[1];
    m[3] = -s / scale[0], m[4] = c / scale[1];
    m[2] = -(m[0] * pivot[0] + m[1] * pivot[1]) - offset[0] + pivot[0];
    m[5] = -(m[3] * pivot[0] + m[4] * pivot[1]) - offset[1] + pivot[1];
  } else {
    m[0] = c / scale[0], m[1] = s / scale[0];
    m[3] = -s / scale[1], m[4] = c / scale[1];
    const double x = -pivot[0] - offset[0], y = -pivot[1] - offset[1];
    m[2] = (c * x + s * y) / scale[0] + pivot[0];
    m[5] = (-s * x + c * y) / scale[1] + pivot[1];
  }
  return m;
}

// ND_gltf_image's placement: ND_place2d about (0, 1) in order 0, with the
// scale inverted, the rotation negated and the offset negated in s.
St GltfPlace(const std::array<double, 2>& scale, double degrees,
    const std::array<double, 2>& offset) {
  return Place2d({0.0, 1.0}, {1.0 / scale[0], 1.0 / scale[1]}, -degrees,
      {-offset[0], offset[1]}, 0);
}

// The placement the fixture's ND_place2d and ND_gltf_image cards share, as
// their USD file's floats hold it.
constexpr std::array<double, 2> kPlacedScale{2.0, 1.0};
constexpr std::array<double, 2> kPlacedOffset{0.1F, 0.2F};
constexpr double kPlacedDegrees = 30.0;

void FoldBaseWeight(Lotus::RenderWorld& world) {
  const auto scene = world.Commit().scene;
  world.SetMaterial("/MaterialGraphs/Looks/Weighted",
      scene->materials.at("/MaterialGraphs/Looks/Multiply"));
}

// As a translator that turned glTF's rotation the other way would place it.
void ReversedGltfRotation(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialGraphs/Looks/GltfRotated";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  StandardModel(material).base_color.texture->st_transform =
      Float(GltfPlace(kPlacedScale, -kPlacedDegrees, kPlacedOffset));
  world.SetMaterial(key, material);
}

} // namespace

void SetMaterialGraphs(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialGraphs";
  SetStudio(world, root);

  constexpr auto kSrgb = Lotus::TextureFormat::Rgba8Srgb;
  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, kSrgb, Palette));
  world.SetTexture("textures/palette.png|raw", Image(4, kUnorm, Palette));
  world.SetTexture("textures/rgba.png|raw", Image(4, kUnorm, Rgba));
  world.SetTexture("textures/tilts.png|raw", Image(4, kUnorm, Tilts));

  constexpr std::array<float, 3> kCopper{0.95F, 0.64F, 0.54F};
  const Lotus::TextureInput palette = Periodic("palette.png", "sRGB");
  // The sRGB constant, decoded; the linear one is authored as these values.
  constexpr std::array<float, 3> kOrange{0.8F, 0.4F, 0.2F};
  std::array<float, 3> decoded{};
  for (std::size_t c = 0; c < 3; ++c) {
    decoded[c] = static_cast<float>(SrgbToLinear(kOrange[c]));
  }
  // ND_separate3's second and third outputs.
  Lotus::Material separate = Standard(kCopper);
  StandardModel(separate).specular_roughness.texture = Channel(Periodic("rgba.png", "raw"), 1);
  StandardModel(separate).metalness.texture = Channel(Periodic("rgba.png", "raw"), 2);
  separate.geometry.texcoords = "st";
  // ND_gltf_colorimage reads a colour-4 image, whose default is transparent
  // black, times its colour.
  Lotus::TextureInput tinted = palette;
  tinted.scale = {1.0F, 0.5F, 0.25F, 1.0F};
  tinted.fallback = {0.0F, 0.0F, 0.0F, 0.0F};
  Lotus::TextureInput half = palette;
  half.scale = {0.5F, 0.5F, 0.5F, 1.0F};
  half.fallback = {0.0F, 0.0F, 0.0F, 1.0F};
  Lotus::TextureInput lifted = half;
  lifted.bias = {0.1F, 0.1F, 0.1F, 0.0F};
  lifted.fallback = {0.1F, 0.1F, 0.1F, 1.0F};
  // uv x uvtiling - uvoffset.
  Lotus::TextureInput tiled = palette;
  tiled.st_transform = {2.0F, 0.0F, -0.25F, 0.0F, 3.0F, -0.5F};
  Lotus::TextureInput srt = palette;
  srt.st_transform = Float(Place2d({0.5, 0.5}, kPlacedScale, kPlacedDegrees, kPlacedOffset, 0));
  Lotus::TextureInput trs = palette;
  trs.st_transform = Float(Place2d({0.5, 0.5}, kPlacedScale, kPlacedDegrees, kPlacedOffset, 1));
  Lotus::TextureInput gltf = palette;
  gltf.st_transform = Float(GltfPlace(kPlacedScale, kPlacedDegrees, kPlacedOffset));
  // st x (2, 2) + (0.25, 0).
  Lotus::TextureInput math = palette;
  math.st_transform = {2.0F, 0.0F, 0.25F, 0.0F, 2.0F, 0.0F};
  // amount - in, with the default amount of 1.
  Lotus::TextureInput inverted = palette;
  inverted.scale = {-1.0F, -1.0F, -1.0F, 1.0F};
  inverted.bias = {1.0F, 1.0F, 1.0F, 0.0F};
  inverted.fallback = {1.0F, 1.0F, 1.0F, 1.0F};
  // Red halved before the channels are combined again.
  Lotus::TextureInput combined = palette;
  combined.scale = {0.5F, 1.0F, 1.0F, 1.0F};
  // A mix weight of 0 leaves the background: the lookup, scaled by nothing.
  Lotus::TextureInput background = palette;
  background.scale = {0.0F, 0.0F, 0.0F, 1.0F};
  background.bias = {0.2F, 0.6F, 0.9F, 0.0F};
  background.fallback = {0.2F, 0.6F, 0.9F, 1.0F};
  // ((0.2, 0.3, 0.4) + 0.1) squared, folded in double precision.
  constexpr std::array<float, 3> kTerm{0.2F, 0.3F, 0.4F};
  std::array<float, 3> folded{};
  for (std::size_t c = 0; c < 3; ++c) {
    folded[c] = static_cast<float>(std::pow(double{kTerm[c]} + double{0.1F}, 2.0));
  }
  // A colour-4 image's three channels as the colour, its fourth as
  // roughness.
  Lotus::TextureInput rgba = Periodic("rgba.png", "raw");
  rgba.fallback = {0.0F, 0.0F, 0.0F, 0.0F};
  Lotus::Material weighted = StandardTextured(palette);
  StandardModel(weighted).base.value = 0.5F;
  Lotus::Material alpha = StandardTextured(rgba);
  StandardModel(alpha).specular_roughness.texture = Channel(rgba, 3);

  // ND_gltf_normalmap's default is the flat normal, where ND_image's is
  // black: the two differ only without their image.
  Lotus::Material gltf_normal = StandardBumpy(1.0F);
  gltf_normal.geometry.normal_texture->fallback = {0.0F, 0.0F, 1.0F, 1.0F};

  const std::array<std::pair<const char*, Lotus::Material>, 25> looks{{
      {"SrgbConstant", Standard(decoded)},
      {"LinearConstant", Standard(decoded)},
      {"SrgbImage", StandardTextured(palette)},
      {"RawImage", StandardTextured(Periodic("palette.png", "raw"))},
      {"Separate", separate},
      {"ColorImage", StandardTextured(tinted)},
      {"Multiply", StandardTextured(half)},
      {"Mix", StandardTextured(half)},
      {"Weighted", weighted},
      {"Add", StandardTextured(lifted)},
      {"Tiled", StandardTextured(tiled)},
      {"PlaceSrt", StandardTextured(srt)},
      {"PlaceTrs", StandardTextured(trs)},
      {"GltfRotated", StandardTextured(gltf)},
      {"CoordinateMath", StandardTextured(math)},
      {"GltfNormal", gltf_normal},
      {"NormalMap", StandardBumpy(1.0F)},
      {"Invert", StandardTextured(inverted)},
      {"Combine", StandardTextured(combined)},
      // A clamp to the input's own range: the image as it is.
      {"Clamp", StandardTextured(palette)},
      {"MixDefault", StandardTextured(background)},
      // The default (0.5, 0.5, 0.5) times glTF's factor (0.4, 1, 1.6).
      {"Fileless", Standard({0.5F * 0.4F, 0.5F, 0.5F * 1.6F})},
      {"Folded", Standard(folded)},
      {"Alpha", alpha},
      // Two lookups under one node are not folded: base_color keeps its
      // default.
      {"Diagnosed", Standard()},
  }};
  const Lotus::MeshGeometry mapped = Card({{"st", Corners(kUnit)}});
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 5> kRows{1.6F, 0.8F, 0.0F, -0.8F, -1.6F};
  for (std::size_t i = 0; i < looks.size(); ++i) {
    const std::string name = looks[i].first;
    world.SetMaterial(root + "/Looks/" + name, looks[i].second);
    const std::string mesh = root + "/Objects/" + name;
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = placed.world_from_object[5] =
        placed.world_from_object[10] = 0.7F;
    placed.world_from_object[12] = kColumns[i % 5];
    placed.world_from_object[13] = kRows[i / 5];
    world.SetMesh(mesh, mapped, placed);
    world.BindMaterial(mesh, root + "/Looks/" + name);
  }
}

namespace {

// A Standard Surface transmitting with `roughness`.
Lotus::Material Glass(float roughness, const std::array<float, 3>& tint = {1.0F, 1.0F, 1.0F},
    bool thin_walled = false) {
  Lotus::Material material = Standard({0.8F, 0.8F, 0.8F}, roughness);
  StandardModel(material).transmission.value = 1.0F;
  StandardModel(material).transmission_color.value = tint;
  StandardModel(material).thin_walled = thin_walled;
  return material;
}

// As a translator that ignored transmission_color would read it.
void UntintedGlass(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialTransmission/Looks/Tinted";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  StandardModel(material).transmission_color.value = {1.0F, 1.0F, 1.0F};
  world.SetMaterial(key, material);
}

} // namespace

void SetMaterialTransmission(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialTransmission";
  SetStudio(world, root);
  world.SetTexture("textures/ramp.png|raw", Image(4, Lotus::TextureFormat::Rgba8Unorm, Ramp));

  constexpr std::array<float, 3> kTeal{0.2F, 0.6F, 0.7F};
  constexpr std::array<float, 3> kAmber{0.9F, 0.45F, 0.15F};
  Lotus::Material graph = Standard(kTeal, 0.3F);
  StandardModel(graph).transmission.texture = Periodic("ramp.png", "raw");
  graph.geometry.texcoords = "st";
  Lotus::Material no_specular = Glass(0.2F);
  StandardModel(no_specular).specular.value = 0.0F;
  Lotus::Material matched = Glass(0.4F, {0.5F, 0.8F, 0.9F});
  StandardModel(matched).specular_ior = 1.0F;
  Lotus::Material partial = Standard(kTeal, 0.15F);
  StandardModel(partial).transmission.value = 0.5F;
  StandardModel(partial).metalness.value = 0.25F;
  Lotus::Material thin_matched = Glass(0.2F, {0.9F, 0.6F, 0.3F}, true);
  StandardModel(thin_matched).specular_ior = 1.0F;
  Lotus::Material thin_dense = Glass(0.0F, {1.0F, 1.0F, 1.0F}, true);
  StandardModel(thin_dense).specular_ior = 2.42F;
  const std::map<std::string, Lotus::Material> looks{
      {"Smooth", Glass(0.0F)},
      {"Rough", Glass(0.35F)},
      {"Tinted", Glass(0.0F, kAmber)},
      {"Matched", matched},
      {"Partial", partial},
      {"ThinSmooth", Glass(0.0F, {1.0F, 1.0F, 1.0F}, true)},
      {"ThinRough", Glass(0.4F, {1.0F, 1.0F, 1.0F}, true)},
      {"ThinTinted", Glass(0.1F, {0.3F, 0.7F, 0.9F}, true)},
      {"ThinMatched", thin_matched},
      {"ThinDense", thin_dense},
      // A positive depth leaves the transmitted light untinted.
      {"Depth", Glass(0.0F)},
      // specular 0 keeps specular_IOR to refract with.
      {"NoSpecular", no_specular},
      // The medium's scattering and dispersion are ignored.
      {"Ignored", Glass(0.1F)},
      {"Graph", graph},
  };
  for (const auto& [name, material] : looks) world.SetMaterial(root + "/Looks/" + name, material);

  const Polygons sphere = CoarseSphere();
  Lotus::MeshGeometry smooth = sphere.Geometry();
  for (const auto& corner : sphere.Corners())
    smooth.normals.push_back(Fixed(sphere.points[corner.vertex]));
  const Lotus::MeshGeometry plain = Card({});

  struct Entry {
    const char* name;
    const char* material;
    const Lotus::MeshGeometry& geometry;
    float scale;
    // A mirroring transform: x scaled by -scale.
    bool mirrored = false;
  };
  constexpr float kSphere = 0.35F;
  constexpr float kCard = 0.7F;
  const std::array<Entry, 15> objects{{
      {"Smooth", "Smooth", smooth, kSphere},
      {"Rough", "Rough", smooth, kSphere},
      {"Tinted", "Tinted", smooth, kSphere},
      {"Matched", "Matched", smooth, kSphere},
      {"Partial", "Partial", smooth, kSphere},
      {"ThinSmooth", "ThinSmooth", plain, kCard},
      {"ThinRough", "ThinRough", plain, kCard},
      {"ThinTinted", "ThinTinted", plain, kCard},
      {"ThinMatched", "ThinMatched", plain, kCard},
      {"ThinDense", "ThinDense", plain, kCard},
      {"Mirrored", "Smooth", smooth, kSphere, true},
      {"Depth", "Depth", smooth, kSphere},
      {"NoSpecular", "NoSpecular", smooth, kSphere},
      {"Ignored", "Ignored", smooth, kSphere},
      {"Graph", "Graph", smooth, kSphere},
  }};
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 3> kRows{0.8F, 0.0F, -0.8F};
  for (std::size_t i = 0; i < objects.size(); ++i) {
    const Entry& object = objects[i];
    const std::string mesh = root + "/Objects/" + object.name;
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = object.mirrored ? -object.scale : object.scale;
    placed.world_from_object[5] = placed.world_from_object[10] = object.scale;
    placed.world_from_object[12] = kColumns[i % 5];
    placed.world_from_object[13] = kRows[i / 5];
    world.SetMesh(mesh, object.geometry, placed);
    world.BindMaterial(mesh, root + "/Looks/" + object.material);
  }
}

namespace {

// As a sign error would turn the coordinates.
void ReversedRotation(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialTransforms/Looks/Rotate";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  Lotus::Preview(material).base_color_texture->st_transform = Float(Transform2d(1, 1, -30, 0, 0));
  world.SetMaterial(key, material);
}

// Every material whose lookups share one transform with it applied to the
// coordinates instead: the same lookups, tangent frames and fallbacks.
void BakedTransforms(Lotus::RenderWorld& world) {
  const auto scene = world.Commit().scene;
  constexpr std::array<float, 6> kIdentity{1, 0, 0, 0, 1, 0};
  std::map<std::string, std::array<float, 6>> baked;
  for (const auto& [key, source] : scene->materials) {
    Lotus::Material material = source;
    std::vector<std::optional<Lotus::TextureInput>*> lookups;
    for (auto* input : {&Lotus::Preview(material).base_color_texture, &Lotus::Preview(material).roughness_texture,
             &Lotus::Preview(material).metallic_texture, &Lotus::Preview(material).emission_texture,
             &material.geometry.normal_texture, &material.geometry.opacity_texture,
             &Lotus::Preview(material).specular_color_texture})
      if (input->has_value()) lookups.push_back(input);
    if (lookups.empty() || std::any_of(lookups.begin(), lookups.end(), [&](const auto* input) {
          return (*input)->st_transform != (*lookups.front())->st_transform;
        }))
      continue;
    const std::array<float, 6> m = (*lookups.front())->st_transform;
    baked[key] = m;
    for (auto* input : lookups) (*input)->st_transform = kIdentity;
    const auto [s, t] = material.geometry.texcoord_fallback;
    material.geometry.texcoord_fallback = {m[0] * s + m[1] * t + m[2], m[3] * s + m[4] * t + m[5]};
    world.SetMaterial(key, material);
  }
  for (const auto& [key, mesh] : scene->meshes) {
    const auto found = baked.find(mesh.material);
    if (found == baked.end()) continue;
    const std::array<float, 6>& m = found->second;
    Lotus::MeshGeometry geometry = *mesh.geometry;
    for (auto& [name, set] : geometry.texcoords)
      for (auto& st : set)
        st = {m[0] * st[0] + m[1] * st[1] + m[2], m[3] * st[0] + m[4] * st[1] + m[5]};
    world.SetMesh(key, std::move(geometry), mesh.instance);
  }
}

// As a host that reads only the mesh's own binding would shade the card.
void IgnoredSubset(Lotus::RenderWorld& world) {
  world.BindMaterial("/MaterialSubsets/Objects/Partial.lotus:subset:Right",
      "/MaterialSubsets/Looks/Grey");
}

// As a host that loads the primvar in the wrong order would read it.
void SwappedColors(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialPrimvars/Objects/Vertex";
  const Lotus::SceneMesh mesh = world.Commit().scene->meshes.at(key);
  Lotus::MeshGeometry geometry = *mesh.geometry;
  for (auto& color : geometry.colors.at("tint")) std::swap(color[0], color[2]);
  world.SetMesh(key, std::move(geometry), mesh.instance);
}

// Places `mesh` on the middle three rows' grid cell `i` at `scale`.
Lotus::MeshInstance GridCell(std::size_t i, float scale_x, float scale) {
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 3> kRows{0.8F, 0.0F, -0.8F};
  Lotus::MeshInstance placed;
  placed.world_from_object[0] = scale_x;
  placed.world_from_object[5] = placed.world_from_object[10] = scale;
  placed.world_from_object[12] = kColumns[i % 5];
  placed.world_from_object[13] = kRows[i / 5];
  return placed;
}

} // namespace

void SetMaterialTransforms(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialTransforms";
  SetStudio(world, root);

  constexpr auto kSrgb = Lotus::TextureFormat::Rgba8Srgb;
  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, kSrgb, Palette));
  world.SetTexture("textures/tilts.png|raw", Image(4, kUnorm, Tilts));
  world.SetTexture("textures/ramp.png|raw", Image(4, kUnorm, Ramp));
  world.SetTexture("textures/cutout.png|sRGB", Image(8, kSrgb, Cutout));

  using Lotus::TextureWrap;
  const auto placed = [](const std::string& file, const std::string& space, const St& transform,
                          TextureWrap wrap = TextureWrap::Repeat) {
    Lotus::TextureInput lookup = Lookup(file, space, wrap, wrap);
    lookup.st_transform = Float(transform);
    return lookup;
  };
  const auto palette = [&](const St& transform) {
    return Textured(placed("palette.png", "sRGB", transform));
  };
  const auto tilts = [&](const St& transform) {
    Lotus::TextureInput lookup = placed("tilts.png", "raw", transform);
    lookup.scale = {2.0F, 2.0F, 2.0F, 1.0F};
    lookup.bias = {-1.0F, -1.0F, -1.0F, 0.0F};
    Lotus::Material material = Dielectric({0.7F, 0.7F, 0.7F}, 0.4F);
    material.geometry.normal_texture = lookup;
    material.geometry.texcoords = "st";
    return material;
  };
  Lotus::Material per_input = Textured(Lookup("palette.png", "sRGB", TextureWrap::Repeat, TextureWrap::Repeat));
  Lotus::Preview(per_input).roughness_texture = Channel(placed("ramp.png", "raw", Transform2d(4, 4, 0, 0, 0)), 0);
  Lotus::Material emission;
  Lotus::Preview(emission).base_color = {0.0F, 0.0F, 0.0F};
  Lotus::Preview(emission).emission_texture = placed("palette.png", "sRGB", Transform2d(1, 1, 60, 0, 0));
  emission.geometry.texcoords = "st";
  // in (0.5, 0.25), no mesh set.
  Lotus::Material constant =
      Textured(placed("palette.png", "sRGB", Transform2d(1, 1, 0, 0.125, 0.5), TextureWrap::Clamp), "");
  constant.geometry.texcoord_fallback = {0.5F, 0.25F};
  Lotus::Material absent =
      Textured(placed("palette.png", "sRGB", Transform2d(2, 2, 0, 0, 0), TextureWrap::Clamp), "absent");
  absent.geometry.texcoord_fallback = {0.125F, 0.25F};
  Lotus::Material coverage = Dielectric({0.2F, 0.6F, 0.7F});
  coverage.geometry.opacity_texture = Channel(placed("cutout.png", "sRGB", Transform2d(1, 1, 45, 0, 0)), 3);
  coverage.geometry.opacity_threshold = 0.5F;
  coverage.geometry.texcoords = "st";

  const std::array<std::pair<const char*, Lotus::Material>, 15> cards{{
      {"Scale", palette(Transform2d(2, 2, 0, 0, 0))},
      {"Rotate", palette(Transform2d(1, 1, 30, 0, 0))},
      {"Translate", palette(Transform2d(1, 1, 0, 0.25, 0.5))},
      {"Combined", palette(Transform2d(2, 1, 30, 0.25, 0))},
      {"Flip", palette(Transform2d(-1, 1, 0, 0, 0))},
      {"NormalTurned", tilts(Transform2d(1, 1, 90, 0, 0))},
      {"NormalTiled", tilts(Transform2d(3, 3, 0, 0, 0))},
      {"PerInput", per_input},
      {"Chain", palette(Transform2d(1, 1, 45, 0, 0, Transform2d(2, 2, 0, 0, 0)))},
      {"Emission", emission},
      {"ConstantIn", constant},
      {"Absent", absent},
      {"Coverage", coverage},
      {"Identity", palette(Transform2d(1, 1, 0, 0, 0))},
      // A connected rotation leaves the lookup untranslated.
      {"Connected", Lotus::Material{}},
  }};
  for (std::size_t i = 0; i < cards.size(); ++i) {
    const std::string name = cards[i].first;
    const std::string mesh = root + "/Objects/" + name;
    const std::string material = root + "/Looks/" + name;
    world.SetMesh(mesh,
        name == "ConstantIn" ? Card({}) : Card({{"st", Corners(kUnit)}}),
        GridCell(i, 0.7F, 0.7F));
    world.SetMaterial(material, cards[i].second);
    world.BindMaterial(mesh, material);
  }
}

void SetMaterialSubsets(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialSubsets";
  SetStudio(world, root);

  world.SetTexture("textures/palette.png|sRGB", Image(4, Lotus::TextureFormat::Rgba8Srgb, Palette));
  const std::array<float, 3> red{0.8F, 0.1F, 0.05F}, blue{0.1F, 0.2F, 0.8F}, grey{0.6F, 0.6F, 0.6F};
  Lotus::Material half = Dielectric(red);
  half.geometry.opacity = 0.5F;
  Lotus::Material glow;
  Lotus::Preview(glow).emission = {2.0F, 1.0F, 0.5F};
  Lotus::Material tint = Dielectric({0.0F, 0.0F, 0.0F}, 0.4F);
  tint.geometry.base_color_primvar = "tint";
  const std::map<std::string, Lotus::Material> looks{
      {"Grey", Dielectric(grey, 0.3F)},
      {"Red", Dielectric(red, 0.3F)},
      {"Blue", Dielectric(blue, 0.3F)},
      {"Glow", glow},
      {"Half", half},
      {"Palette", Textured(Lookup("palette.png", "sRGB"))},
      {"Turned", Textured(Lookup("palette.png", "sRGB"), "uv1")},
      {"Tint", tint},
  };
  for (const auto& [name, material] : looks) world.SetMaterial(root + "/Looks/" + name, material);

  // scripts/material_fixtures.py's SPLIT_ST per triangle corner, and uv1 with
  // s and t exchanged.
  const Face left{{{0, 0}, {0.5F, 0}, {0.5F, 1}, {0, 1}}};
  const Face right{{{0.5F, 0}, {1, 0}, {1, 1}, {0.5F, 1}}};
  const auto two_faces = [](const Face& a, const Face& b) {
    Texcoords corners = Corners(a);
    const Texcoords more = Corners(b);
    corners.insert(corners.end(), more.begin(), more.end());
    return corners;
  };
  const auto exchanged = [](Face face) {
    for (auto& st : face) std::swap(st[0], st[1]);
    return face;
  };
  Lotus::MeshGeometry with_sets = TwoQuads();
  with_sets.texcoords["st"] = two_faces(left, right);
  with_sets.texcoords["uv1"] = two_faces(exchanged(left), exchanged(right));
  Lotus::MeshGeometry teal = TwoQuads();
  teal.colors["displayColor"] = {{0.2F, 0.6F, 0.7F}};
  Lotus::MeshGeometry tinted = TwoQuads();
  const std::array<std::array<float, 3>, 6> tints{{{1, 0, 0}, {1, 0.5F, 0}, {1, 1, 0}, {0, 1, 0},
      {0, 1, 1}, {0, 0, 1}}};
  for (const auto& triangle : tinted.triangles)
    for (const std::uint32_t vertex : triangle) tinted.colors["tint"].push_back(tints[vertex]);
  const Polygons polygons = CoarseSphere();
  Lotus::MeshGeometry ball = polygons.Geometry();
  for (const auto& corner : polygons.Corners())
    ball.normals.push_back(Fixed(polygons.points[corner.vertex]));
  std::vector<std::uint32_t> top(32);
  for (std::uint32_t face = 0; face < top.size(); ++face) top[face] = face;
  std::vector<std::uint32_t> bottom;
  for (std::uint32_t face = 32; face < polygons.faces.size(); ++face) bottom.push_back(face);

  struct Part {
    // Empty for the faces no subset binds, under the mesh's own key.
    const char* subset;
    Lotus::MeshGeometry geometry;
    // Empty for the mesh's unbound rest, lit by teal.
    const char* material;
  };
  const auto split = [](const char* subset) { return FacesOf(TwoQuads(), {subset[0] == 'L' ? 0U : 1U}); };
  const Lotus::MeshGeometry whole = TwoQuads();
  const auto partial = [&](const char* mesh_look, const char* subset_look) {
    return std::vector<Part>{{"", FacesOf(whole, {0}), mesh_look},
        {"Right", FacesOf(whole, {1}), subset_look}};
  };
  struct Object {
    const char* name;
    std::vector<Part> parts;
    float scale_x = 0.7F;
    float scale = 0.7F;
  };
  const std::array<Object, 15> objects{{
      {"Partial", partial("Grey", "Red")},
      {"Full", {{"Left", split("Left"), "Red"}, {"Right", split("Right"), "Blue"}}},
      {"Unbound", {{"", FacesOf(teal, {0}), ""}, {"Right", FacesOf(teal, {1}), "Red"}}},
      // Without a binding the subset's faces stay with the mesh.
      {"NoBinding", {{"", whole, "Blue"}}},
      // UsdImaging hands over the binding of any family, and Storm shows it.
      {"OtherFamily", partial("Blue", "Red")},
      {"Sets", {{"", FacesOf(with_sets, {0}), "Turned"}, {"Right", FacesOf(with_sets, {1}), "Palette"}}},
      {"Emitter", partial("Grey", "Glow")},
      {"Covered", partial("Grey", "Half")},
      {"Overlap", {{"First", whole, "Red"}}},
      {"OutOfRange", partial("Grey", "Red")},
      {"Sphere", {{"", FacesOf(ball, bottom), "Grey"}, {"Top", FacesOf(ball, top), "Red"}},
          0.35F, 0.35F},
      {"Hole", {{"Right", split("Right"), "Red"}}},
      {"Shared", {{"Left", split("Left"), "Red"}, {"Right", split("Right"), "Red"}}},
      {"Colored", {{"", FacesOf(tinted, {0}), "Grey"}, {"Right", FacesOf(tinted, {1}), "Tint"}}},
      {"Mirrored", partial("Grey", "Red"), -0.7F},
  }};
  for (std::size_t i = 0; i < objects.size(); ++i) {
    const std::string mesh = root + "/Objects/" + objects[i].name;
    const Lotus::MeshInstance placed = GridCell(i, objects[i].scale_x, objects[i].scale);
    for (const Part& part : objects[i].parts) {
      const std::string subset = part.subset;
      const std::string key = subset.empty() ? mesh : mesh + ".lotus:subset:" + subset;
      world.SetMesh(key, part.geometry, placed);
      if (std::string(part.material).empty()) {
        const std::string display = mesh + ".lotus:displayColor";
        world.SetMaterial(display, Dielectric({0.2F, 0.6F, 0.7F}));
        world.BindMaterial(key, display);
      } else {
        world.BindMaterial(key, root + "/Looks/" + part.material);
      }
    }
  }
}

void SetMaterialPrimvars(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialPrimvars";
  SetStudio(world, root);

  const auto reader = [](const char* name, std::array<float, 3> fallback = {0.0F, 0.0F, 0.0F}) {
    Lotus::Material material = Dielectric(fallback, 0.4F);
    material.geometry.base_color_primvar = name;
    return material;
  };
  // Its emission's connection is not translated.
  Lotus::Material glowing = Dielectric({0.5F, 0.5F, 0.5F});
  const std::map<std::string, Lotus::Material> looks{
      {"Tint", reader("tint")},
      {"Display", reader("displayColor")},
      // Authored fallback (1.5, 0.25, -0.5), clamped.
      {"Absent", reader("absent", {1.0F, 0.25F, 0.0F})},
      {"Unnamed", reader("tint", {0.25F, 0.5F, 0.75F})},
      {"Glowing", glowing},
  };
  for (const auto& [name, material] : looks) world.SetMaterial(root + "/Looks/" + name, material);

  using Color = std::array<float, 3>;
  constexpr std::array<Color, 4> kCorners{{{1, 0, 0}, {1, 1, 0}, {0, 1, 1}, {0, 0, 1}}};
  const auto colored = [&](const char* name, const std::array<std::uint32_t, 4>& at) {
    Lotus::MeshGeometry mesh = Card({});
    for (const std::uint32_t corner : {0, 1, 2, 0, 2, 3})
      mesh.colors[name].push_back(kCorners[at[corner]]);
    return mesh;
  };
  const auto constant = [](const char* name, const Color& color) {
    Lotus::MeshGeometry mesh = Card({});
    mesh.colors[name] = {color};
    return mesh;
  };
  const auto uniform = [](const char* name) {
    Lotus::MeshGeometry mesh = TwoQuads();
    for (const std::uint32_t face : mesh.source_faces)
      mesh.colors[name].insert(mesh.colors[name].end(), 3,
          face == 0 ? Color{1, 0.5F, 0} : Color{0, 0.5F, 1});
    return mesh;
  };
  const std::array<std::uint32_t, 4> straight{0, 1, 2, 3}, reversed{3, 2, 1, 0};
  const Lotus::MeshGeometry plain = Card({});
  const Lotus::Material teal = Dielectric({0.2F, 0.6F, 0.7F});
  Lotus::Material varying;
  varying.geometry.base_color_primvar = "displayColor";
  Lotus::Material opacity_color = teal;
  opacity_color.geometry.opacity = 0.25F;
  Lotus::Material opacity_only;
  opacity_only.geometry.opacity = 0.5F;

  struct Object {
    const char* name;
    Lotus::MeshGeometry geometry;
    // Bound to this look, or, when null, to `display`, its private material.
    const char* material;
    Lotus::Material display;
  };
  const std::array<Object, 15> objects{{
      {"Vertex", colored("tint", straight), "Tint", {}},
      {"Varying", colored("tint", straight), "Tint", {}},
      {"FaceVarying", colored("tint", reversed), "Tint", {}},
      {"Uniform", uniform("tint"), "Tint", {}},
      {"Constant", constant("tint", {0.25F, 0.75F, 0.5F}), "Tint", {}},
      {"ReadDisplay", constant("displayColor", {0.2F, 0.6F, 0.7F}), "Display", {}},
      {"Absent", plain, "Absent", {}},
      // Stored as authored; the shader clamps. rest is a point3f: no colour.
      {"Clamped", constant("tint", {1.5F, -0.5F, 0.5F}), "Unnamed", {}},
      {"Glowing", colored("tint", straight), "Glowing", {}},
      {"DisplayVertex", colored("displayColor", straight), nullptr, varying},
      {"DisplayUniform", uniform("displayColor"), nullptr, varying},
      {"DisplayIndexed", colored("displayColor", reversed), nullptr, varying},
      {"OpacityColor", plain, nullptr, opacity_color},
      {"OpacityOnly", plain, nullptr, opacity_only},
      // Only constant coverage is read.
      {"OpacityVertex", plain, nullptr, teal},
  }};
  for (std::size_t i = 0; i < objects.size(); ++i) {
    const Object& object = objects[i];
    const std::string mesh = root + "/Objects/" + object.name;
    world.SetMesh(mesh, object.geometry, GridCell(i, 0.7F, 0.7F));
    if (object.material != nullptr) {
      world.BindMaterial(mesh, root + "/Looks/" + object.material);
    } else {
      const std::string display = mesh + ".lotus:displayColor";
      world.SetMaterial(display, object.display);
      world.BindMaterial(mesh, display);
    }
  }
}

namespace {

// A glTF PBR material of constants.
Lotus::Material Gltf(const std::array<float, 3>& base, float metallic, float roughness) {
  Lotus::Material material;
  Lotus::GltfPbr& gltf = material.surface.emplace<Lotus::GltfPbr>();
  gltf.base_color.value = base;
  gltf.metallic.value = metallic;
  gltf.roughness.value = roughness;
  return material;
}

// A rough glTF PBR dielectric whose base colour is `lookup`, at st.
Lotus::Material GltfTextured(Lotus::TextureInput lookup) {
  Lotus::Material material = Gltf({1.0F, 1.0F, 1.0F}, 0.0F, 0.6F);
  Lotus::Gltf(material).base_color.texture = std::move(lookup);
  material.geometry.texcoords = "st";
  return material;
}

// As a reader that took glTF's packed image for occlusion-metallic-roughness
// in another order would: metallic from green, roughness from blue.
void ExchangedChannels(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialGltf/Looks/Packed";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  Lotus::GltfPbr& gltf = Lotus::Gltf(material);
  gltf.metallic.texture->channel = 1;
  gltf.roughness.texture->channel = 2;
  world.SetMaterial(key, material);
}

// material-gltf-extensions-v1's materials, a row to a function: a material
// is a few kilobytes, and twenty-five of them with their temporaries in one
// frame overflow a thread's stack under some compilers.
#if defined(_MSC_VER)
#define LOTUS_FIXTURE_NOINLINE __declspec(noinline)
#else
#define LOTUS_FIXTURE_NOINLINE __attribute__((noinline))
#endif

using GltfLooks = std::vector<std::pair<std::string, Lotus::Material>>;

constexpr std::array<float, 3> kGltfCopper{0.95F, 0.64F, 0.54F};
constexpr std::array<float, 3> kGltfRed{0.8F, 0.2F, 0.1F};
constexpr std::array<float, 3> kGltfTeal{0.2F, 0.6F, 0.7F};
constexpr std::array<float, 3> kGltfDark{0.05F, 0.05F, 0.08F};
constexpr std::array<float, 3> kGltfWhite{1.0F, 1.0F, 1.0F};

struct GltfExtensionLookups {
  // The sRGB palette as a colour-4 image, whose default is transparent
  // black; rgba.png as a vector-4 image, whose channels the scalar inputs
  // read; and ND_gltf_normalmap of tilts.png.
  Lotus::TextureInput palette;
  Lotus::TextureInput scalars;
  Lotus::TextureInput bumps;
};

GltfExtensionLookups MakeGltfExtensionLookups() {
  GltfExtensionLookups lookups;
  lookups.palette = Periodic("palette.png", "sRGB");
  lookups.palette.fallback = {0.0F, 0.0F, 0.0F, 0.0F};
  lookups.scalars = Periodic("rgba.png", "raw");
  lookups.scalars.fallback = {0.0F, 0.0F, 0.0F, 0.0F};
  lookups.bumps = Periodic("tilts.png", "raw");
  lookups.bumps.scale = {2.0F, 2.0F, 2.0F, 1.0F};
  lookups.bumps.bias = {-1.0F, -1.0F, -1.0F, 0.0F};
  lookups.bumps.fallback = {0.0F, 0.0F, 1.0F, 1.0F};
  return lookups;
}

// Appends a material of constants and returns its glTF PBR parameters to
// edit; `textured` has its lookups read at st.
Lotus::GltfPbr& AddGltf(GltfLooks& looks, const char* name,
    const std::array<float, 3>& base, float metallic, float roughness,
    bool textured = false) {
  looks.emplace_back(name, Gltf(base, metallic, roughness));
  if (textured) looks.back().second.geometry.texcoords = "st";
  return Lotus::Gltf(looks.back().second);
}

// The dielectric's reflection.
LOTUS_FIXTURE_NOINLINE void GltfReflectionRow(GltfLooks& looks,
    const GltfExtensionLookups& lookups) {
  AddGltf(looks, "IorOne", kGltfRed, 0.0F, 0.2F).ior = 1.0F;
  AddGltf(looks, "IorHigh", kGltfRed, 0.0F, 0.2F).ior = 2.4F;
  AddGltf(looks, "SpecularHalf", kGltfRed, 0.0F, 0.2F).specular.value = 0.5F;
  {
    Lotus::GltfPbr& gltf = AddGltf(looks, "SpecularTint", {0.6F, 0.6F, 0.6F}, 0.0F, 0.2F);
    gltf.ior = 2.4F;
    gltf.specular_color.value = {1.0F, 0.3F, 0.1F};
  }
  {
    Lotus::GltfPbr& gltf = AddGltf(looks, "SpecularMap", kGltfRed, 0.0F, 0.2F, true);
    gltf.ior = 2.4F;
    gltf.specular.texture = Channel(lookups.scalars, 0);
  }
}

// Transmission: a white thin surface unless tinted.
LOTUS_FIXTURE_NOINLINE void GltfTransmissionRow(GltfLooks& looks,
    const GltfExtensionLookups& lookups) {
  AddGltf(looks, "Glass", kGltfWhite, 0.0F, 0.0F).transmission.value = 1.0F;
  AddGltf(looks, "GlassRough", kGltfWhite, 0.0F, 0.4F).transmission.value = 1.0F;
  AddGltf(looks, "GlassTinted", kGltfTeal, 0.0F, 0.0F).transmission.value = 1.0F;
  AddGltf(looks, "GlassHalf", {0.9F, 0.6F, 0.2F}, 0.0F, 0.3F).transmission.value = 0.5F;
  // A lookup replaces the constant, which keeps the definition's default.
  AddGltf(looks, "GlassMap", kGltfWhite, 0.0F, 0.1F, true).transmission.texture =
      Channel(lookups.scalars, 1);
}

// Clearcoat over a rough red dielectric, and over copper.
LOTUS_FIXTURE_NOINLINE void GltfClearcoatRow(GltfLooks& looks,
    const GltfExtensionLookups& lookups) {
  AddGltf(looks, "Coat", kGltfRed, 0.0F, 0.7F).clearcoat.value = 1.0F;
  AddGltf(looks, "CoatMetal", kGltfCopper, 1.0F, 0.4F).clearcoat.value = 0.5F;
  {
    Lotus::GltfPbr& gltf = AddGltf(looks, "CoatRough", kGltfRed, 0.0F, 0.7F);
    gltf.clearcoat.value = 1.0F;
    gltf.clearcoat_roughness.value = 0.5F;
  }
  // A normal-mapped base under a smooth coat, then a smooth base under a
  // coat with the map.
  AddGltf(looks, "CoatOverBumps", kGltfRed, 0.0F, 0.7F, true).clearcoat.value = 1.0F;
  looks.back().second.geometry.normal_texture = lookups.bumps;
  {
    Lotus::GltfPbr& gltf = AddGltf(looks, "CoatNormal", kGltfRed, 0.0F, 0.7F, true);
    gltf.clearcoat.value = 1.0F;
    gltf.clearcoat_normal_texture = lookups.bumps;
  }
}

// Sheen over a dark rough dielectric.
LOTUS_FIXTURE_NOINLINE void GltfSheenRow(GltfLooks& looks,
    const GltfExtensionLookups& lookups) {
  const auto sheen = [&](const char* name, const std::array<float, 3>& color,
                         float roughness) -> Lotus::GltfPbr& {
    Lotus::GltfPbr& gltf = AddGltf(looks, name, kGltfDark, 0.0F, 0.8F);
    gltf.sheen_color.value = color;
    gltf.sheen_roughness.value = roughness;
    return gltf;
  };
  sheen("Sheen", kGltfWhite, 0.7F);
  sheen("SheenColor", {0.9F, 0.4F, 0.1F}, 0.5F);
  sheen("SheenRough", {0.5F, 0.5F, 0.5F}, 1.0F);
  {
    Lotus::GltfPbr& gltf = AddGltf(looks, "SheenMap", kGltfDark, 0.0F, 0.8F, true);
    gltf.sheen_color.texture = lookups.palette;
    gltf.sheen_roughness.texture = Channel(lookups.scalars, 1);
  }
  sheen("SheenCoat", {0.9F, 0.4F, 0.1F}, 0.5F).clearcoat.value = 1.0F;
}

// Every extension together, textured weights, and inputs the model does
// not represent.
LOTUS_FIXTURE_NOINLINE void GltfTogetherRow(GltfLooks& looks,
    const GltfExtensionLookups& lookups) {
  {
    Lotus::GltfPbr& gltf = AddGltf(looks, "All", {0.9F, 0.6F, 0.2F}, 0.3F, 0.4F);
    gltf.ior = 1.8F;
    gltf.specular.value = 0.8F;
    gltf.specular_color.value = {1.0F, 0.8F, 0.6F};
    gltf.transmission.value = 0.4F;
    gltf.clearcoat.value = 0.7F;
    gltf.clearcoat_roughness.value = 0.2F;
    gltf.sheen_color.value = {0.3F, 0.5F, 0.8F};
    gltf.sheen_roughness.value = 0.6F;
  }
  {
    Lotus::GltfPbr& gltf = AddGltf(looks, "CoatMap", kGltfRed, 0.0F, 0.7F, true);
    gltf.clearcoat.texture = Channel(lookups.scalars, 0);
    gltf.clearcoat_roughness.texture = Channel(lookups.scalars, 2);
  }
  {
    Lotus::GltfPbr& gltf =
        AddGltf(looks, "SpecularColorMap", {0.6F, 0.6F, 0.6F}, 0.0F, 0.2F, true);
    gltf.ior = 2.4F;
    gltf.specular_color.texture = lookups.palette;
  }
  // A thickness is not represented: the surface stays thin.
  AddGltf(looks, "Thickness", kGltfTeal, 0.0F, 0.0F).transmission.value = 1.0F;
  // Nor are a thin film and anisotropy: the coat renders.
  AddGltf(looks, "Diagnosed", kGltfRed, 0.0F, 0.7F).clearcoat.value = 1.0F;
}

// As a reader that took the clearcoat's roughness for its weight would.
void ExchangedCoat(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialGltfExtensions/Looks/CoatRough";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  Lotus::GltfPbr& gltf = Lotus::Gltf(material);
  std::swap(gltf.clearcoat.value, gltf.clearcoat_roughness.value);
  world.SetMaterial(key, material);
}

} // namespace

void SetMaterialGltfExtensions(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialGltfExtensions";
  SetStudio(world, root);

  constexpr auto kSrgb = Lotus::TextureFormat::Rgba8Srgb;
  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, kSrgb, Palette));
  world.SetTexture("textures/rgba.png|raw", Image(4, kUnorm, Rgba));
  world.SetTexture("textures/tilts.png|raw", Image(4, kUnorm, Tilts));

  GltfLooks looks;
  looks.reserve(25);
  const GltfExtensionLookups lookups = MakeGltfExtensionLookups();
  GltfReflectionRow(looks, lookups);
  GltfTransmissionRow(looks, lookups);
  GltfClearcoatRow(looks, lookups);
  GltfSheenRow(looks, lookups);
  GltfTogetherRow(looks, lookups);

  const Polygons sphere = CoarseSphere();
  const auto corners = sphere.Corners();
  Lotus::MeshGeometry smooth = sphere.Geometry();
  for (const auto& corner : corners) smooth.normals.push_back(Fixed(sphere.points[corner.vertex]));
  Lotus::MeshGeometry wrapped = smooth;
  const auto latlong = LatLong({4.0, 2.0});
  for (const auto& corner : corners) wrapped.texcoords["st"].push_back(latlong[corner.face_vertex]);
  const Lotus::MeshGeometry mapped = Card({{"st", Corners(kUnit)}});
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 5> kRows{1.6F, 0.8F, 0.0F, -0.8F, -1.6F};
  for (std::size_t i = 0; i < looks.size(); ++i) {
    const std::string& name = looks[i].first;
    world.SetMaterial(root + "/Looks/" + name, looks[i].second);
    const std::string mesh = root + "/Objects/" + name;
    // The transmission row and the thickness are cards; the rest spheres,
    // wrapped in (s, t) where a lookup reads.
    const bool card = name.starts_with("Glass") || name == "Thickness";
    const bool wrap = !card && !looks[i].second.geometry.texcoords.empty();
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = placed.world_from_object[5] =
        placed.world_from_object[10] = card ? 0.7F : 0.35F;
    placed.world_from_object[12] = kColumns[i % 5];
    placed.world_from_object[13] = kRows[i / 5];
    world.SetMesh(mesh, card ? mapped : wrap ? wrapped : smooth, placed);
    world.BindMaterial(mesh, root + "/Looks/" + name);
  }
}

void SetMaterialGltf(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialGltf";
  SetStudio(world, root);

  constexpr auto kSrgb = Lotus::TextureFormat::Rgba8Srgb;
  constexpr auto kUnorm = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, kSrgb, Palette));
  world.SetTexture("textures/rgba.png|raw", Image(4, kUnorm, Rgba));
  world.SetTexture("textures/tilts.png|raw", Image(4, kUnorm, Tilts));
  world.SetTexture("textures/cutout.png|sRGB", Image(8, kSrgb, Cutout));

  constexpr std::array<float, 3> kCopper{0.95F, 0.64F, 0.54F};
  constexpr std::array<float, 3> kRed{0.8F, 0.2F, 0.1F};
  constexpr std::array<float, 3> kTeal{0.2F, 0.6F, 0.7F};
  constexpr std::array<float, 3> kGrey{0.7F, 0.7F, 0.7F};
  // A colour-4 image's default is transparent black.
  Lotus::TextureInput palette = Periodic("palette.png", "sRGB");
  palette.fallback = {0.0F, 0.0F, 0.0F, 0.0F};
  // The image times glTF's base colour factor, by a product and by
  // ND_gltf_colorimage's colour.
  Lotus::TextureInput tinted = palette;
  tinted.scale = {1.0F, 0.5F, 0.25F, 1.0F};
  // Roughness from green and metallic from blue of one vector-4 image.
  Lotus::TextureInput orm = Periodic("rgba.png", "raw");
  orm.fallback = {0.0F, 0.0F, 0.0F, 0.0F};
  Lotus::Material packed = Gltf(kCopper, 1.0F, 1.0F);
  Lotus::Gltf(packed).metallic.texture = Channel(orm, 2);
  Lotus::Gltf(packed).roughness.texture = Channel(orm, 1);
  packed.geometry.texcoords = "st";
  Lotus::TextureInput rotated = palette;
  rotated.st_transform = Float(GltfPlace(kPlacedScale, kPlacedDegrees, kPlacedOffset));

  // ND_gltf_normalmap's default is the flat normal, where ND_image's is
  // black: the two differ only without their image.
  Lotus::TextureInput bumps = Periodic("tilts.png", "raw");
  bumps.scale = {2.0F, 2.0F, 2.0F, 1.0F};
  bumps.bias = {-1.0F, -1.0F, -1.0F, 0.0F};
  bumps.fallback = {-1.0F, -1.0F, -1.0F, 1.0F};
  Lotus::TextureInput gltf_bumps = bumps;
  gltf_bumps.fallback = {0.0F, 0.0F, 1.0F, 1.0F};
  const auto bumpy = [&](Lotus::Material material, const Lotus::TextureInput& normal) {
    material.geometry.normal_texture = normal;
    material.geometry.texcoords = "st";
    return material;
  };
  Lotus::Material emissive = Gltf(kGrey, 0.0F, 0.4F);
  Lotus::Gltf(emissive).emissive.value = {1.0F, 0.6F, 0.2F};
  Lotus::Material emissive_map = Gltf(kGrey, 0.0F, 0.4F);
  Lotus::Gltf(emissive_map).emissive.texture = Periodic("palette.png", "sRGB");
  Lotus::Gltf(emissive_map).emissive_strength = 2.0F;
  emissive_map.geometry.texcoords = "st";

  // The cut-out's colour and, under MASK and BLEND, its alpha as coverage.
  Lotus::TextureInput cutout = Periodic("cutout.png", "sRGB");
  cutout.fallback = {0.0F, 0.0F, 0.0F, 0.0F};
  Lotus::Material mask = GltfTextured(cutout);
  mask.geometry.opacity_texture = Channel(cutout, 3);
  mask.geometry.opacity_threshold = 0.5F;
  Lotus::Material blend = mask;
  blend.geometry.opacity_threshold = 0.0F;
  // No alpha passes a cutoff above 1.
  Lotus::Material hidden = Gltf(kTeal, 0.0F, 0.5F);
  hidden.geometry.opacity = 0.0F;

  // As the plugin authors KHR_materials_unlit: no reflection lobe.
  Lotus::Material unlit = Gltf({0.0F, 0.0F, 0.0F}, 0.0F, 1.0F);
  Lotus::Gltf(unlit).emissive.value = kTeal;
  Lotus::Gltf(unlit).specular.value = 0.0F;

  const std::array<std::pair<const char*, Lotus::Material>, 25> looks{{
      // The definition's defaults: a rough white metal.
      {"Defaults", Gltf({1.0F, 1.0F, 1.0F}, 1.0F, 1.0F)},
      {"Dielectric", Gltf(kRed, 0.0F, 0.5F)},
      {"Glossy", Gltf({0.5F, 0.5F, 0.5F}, 0.0F, 0.1F)},
      {"Metal", Gltf(kCopper, 1.0F, 0.3F)},
      {"Mixed", Gltf({0.9F, 0.6F, 0.2F}, 0.5F, 0.3F)},
      {"Image", GltfTextured(palette)},
      {"Factor", GltfTextured(tinted)},
      {"ColorImage", GltfTextured(tinted)},
      {"Packed", packed},
      {"Rotated", GltfTextured(rotated)},
      {"GltfNormal", bumpy(Gltf(kGrey, 0.0F, 0.4F), gltf_bumps)},
      {"NormalMap", bumpy(Gltf(kGrey, 0.0F, 0.4F), bumps)},
      {"NormalMetal", bumpy(Gltf(kCopper, 1.0F, 0.25F), gltf_bumps)},
      {"Emissive", emissive},
      {"EmissiveMap", emissive_map},
      // OPAQUE does not read its alpha of 0.3.
      {"Opaque", Gltf(kTeal, 0.0F, 0.5F)},
      {"Mask", mask},
      // Every alpha passes a cutoff of 0.
      {"MaskZero", Gltf(kTeal, 0.0F, 0.5F)},
      {"MaskAll", hidden},
      {"Blend", blend},
      // A thin film, a thickness and anisotropy are not represented: the
      // rest of the material renders.
      {"Iridescence", Gltf(kRed, 0.0F, 0.5F)},
      {"Thickness", Gltf(kRed, 0.0F, 0.5F)},
      {"Unlit", unlit},
      {"Anisotropy", Gltf(kRed, 0.0F, 0.5F)},
      // Vertex colour is not translated: base_color keeps its default.
      {"VertexColor", Gltf({1.0F, 1.0F, 1.0F}, 0.0F, 0.6F)},
  }};

  const Polygons sphere = CoarseSphere();
  const auto corners = sphere.Corners();
  Lotus::MeshGeometry smooth = sphere.Geometry();
  for (const auto& corner : corners) smooth.normals.push_back(Fixed(sphere.points[corner.vertex]));
  Lotus::MeshGeometry wrapped = smooth;
  const auto latlong = LatLong({4.0, 2.0});
  for (const auto& corner : corners) wrapped.texcoords["st"].push_back(latlong[corner.face_vertex]);
  const Lotus::MeshGeometry mapped = Card({{"st", Corners(kUnit)}});
  constexpr std::array<float, 5> kColumns{-1.6F, -0.8F, 0.0F, 0.8F, 1.6F};
  constexpr std::array<float, 5> kRows{1.6F, 0.8F, 0.0F, -0.8F, -1.6F};
  for (std::size_t i = 0; i < looks.size(); ++i) {
    const std::string name = looks[i].first;
    world.SetMaterial(root + "/Looks/" + name, looks[i].second);
    const std::string mesh = root + "/Objects/" + name;
    const bool ball = i < 5 || name == "NormalMetal";
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = placed.world_from_object[5] =
        placed.world_from_object[10] = ball ? 0.35F : 0.7F;
    placed.world_from_object[12] = kColumns[i % 5];
    placed.world_from_object[13] = kRows[i / 5];
    world.SetMesh(mesh, name == "NormalMetal" ? wrapped : ball ? smooth : mapped, placed);
    world.BindMaterial(mesh, root + "/Looks/" + name);
  }
}

void SetMaterialOpenPbr(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialOpenPbr";
  SetStudio(world, root);
  constexpr auto kRaw = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, Lotus::TextureFormat::Rgba8Srgb, Palette));
  world.SetTexture("textures/ramp.png|raw", Image(4, kRaw, Ramp));
  world.SetTexture("textures/tilts.png|raw", Image(4, kRaw, Tilts));

  const Polygons sphere = CoarseSphere();
  const auto corners = sphere.Corners();
  Lotus::MeshGeometry smooth = sphere.Geometry();
  for (const auto& corner : corners) smooth.normals.push_back(Fixed(sphere.points[corner.vertex]));
  Lotus::MeshGeometry wrapped = smooth;
  const auto latlong = LatLong({4.0, 2.0});
  for (const auto& corner : corners) wrapped.texcoords["st"].push_back(latlong[corner.face_vertex]);
  const Lotus::MeshGeometry mapped = Card({{"st", Corners(kUnit)}});

  const auto place = [&](const char* name, int column, const Lotus::OpenPbr& surface, bool card) {
    const std::string key = root + "/Looks/" + name;
    const std::string mesh = root + "/Objects/" + name;
    Lotus::Material material;
    material.surface = surface;
    if (card || surface.coat_normal_texture) material.geometry.texcoords = "st";
    world.SetMaterial(key, material);
    Lotus::MeshInstance placed;
    placed.world_from_object[0] = placed.world_from_object[5] =
        placed.world_from_object[10] = card ? 0.7F : 0.35F;
    placed.world_from_object[12] = static_cast<float>(column - 2) * 0.8F;
    placed.world_from_object[13] = card ? -0.45F : 0.45F;
    world.SetMesh(mesh, card ? mapped : surface.coat_normal_texture ? wrapped : smooth, placed);
    world.BindMaterial(mesh, key);
  };

  Lotus::OpenPbr coat;
  coat.base_color = {0.2F, 0.6F, 0.7F};
  place("Base", 0, coat, false);
  coat.coat_weight = 1;
  place("Coat", 1, coat, false);
  auto layers = coat;
  layers.fuzz_weight = 0.7F;
  layers.fuzz_color = {1, 0.6F, 0.2F};
  place("FuzzOverCoat", 2, layers, false);
  auto metal = layers;
  metal.base_metalness = 1;
  place("Metal", 3, metal, false);
  coat.coat_normal_texture = StandardBumpy(1.0F).geometry.normal_texture;
  place("CoatNormal", 4, coat, false);

  layers.base_color = Lotus::OpenPbr{}.base_color;
  layers.base_color_texture = Periodic("palette.png", "sRGB");
  const auto ramp = Periodic("ramp.png", "raw");
  auto base = layers, rough = layers, coverage = layers, dark = layers, fuzz = layers;
  base.base_weight_texture = ramp;
  rough.specular_roughness_texture = ramp;
  coverage.coat_weight = 0;
  coverage.coat_weight_texture = ramp;
  dark.coat_darkening_texture = ramp;
  fuzz.fuzz_weight = 0;
  fuzz.fuzz_weight_texture = ramp;
  place("BaseMap", 0, base, true);
  place("Roughness", 1, rough, true);
  place("CoatMap", 2, coverage, true);
  place("Darkening", 3, dark, true);
  place("FuzzMap", 4, fuzz, true);
}

void SetMaterialStandardSurface(Lotus::RenderWorld& world) {
  const std::string root = "/MaterialStandardSurface";
  SetStudio(world, root);
  constexpr auto kRaw = Lotus::TextureFormat::Rgba8Unorm;
  world.SetTexture("textures/palette.png|sRGB", Image(4, Lotus::TextureFormat::Rgba8Srgb, Palette));
  world.SetTexture("textures/ramp.png|raw", Image(4, kRaw, Ramp));
  world.SetTexture("textures/tilts.png|raw", Image(4, kRaw, Tilts));

  const Polygons sphere = CoarseSphere();
  const auto corners = sphere.Corners();
  Lotus::MeshGeometry smooth = sphere.Geometry();
  for (const auto& corner : corners) smooth.normals.push_back(Fixed(sphere.points[corner.vertex]));
  Lotus::MeshGeometry wrapped = smooth;
  const auto latlong = LatLong({4.0, 2.0});
  for (const auto& corner : corners) wrapped.texcoords["st"].push_back(latlong[corner.face_vertex]);
  const Lotus::MeshGeometry mapped = Card({{"st", Corners(kUnit)}});

  using Surface = Lotus::StandardSurface;
  using Color = std::array<float, 3>;
  constexpr Color teal{0.2F, 0.6F, 0.7F};
  constexpr Color warm{1.0F, 0.6F, 0.2F};
  const auto row = [&](float y, std::initializer_list<std::pair<const char*, Surface>> looks) {
    float x = -0.25F * static_cast<float>(looks.size() - 1);
    for (const auto& [name, surface] : looks) {
      const std::string key = root + "/Looks/" + name;
      const std::string mesh = root + "/Objects/" + name;
      const bool card = surface.base.texture || surface.transmission.texture ||
          std::string_view(name) == "CoatedSheen";
      Lotus::Material material;
      material.surface = surface;
      if (surface.base.texture || surface.transmission.texture || surface.coat_normal_texture)
        material.geometry.texcoords = "st";
      world.SetMaterial(key, material);
      Lotus::MeshInstance placed;
      placed.world_from_object[0] = placed.world_from_object[5] =
          placed.world_from_object[10] = card ? 0.44F : 0.22F;
      placed.world_from_object[12] = x;
      placed.world_from_object[13] = y;
      world.SetMesh(mesh, card ? mapped : surface.coat_normal_texture ? wrapped : smooth, placed);
      world.BindMaterial(mesh, key);
      x += 0.5F;
    }
  };

  Surface diffuse;
  diffuse.base_color.value = teal;
  Surface half = diffuse, rough = diffuse, maps, metal;
  half.diffuse_roughness.value = 0.5F;
  rough.diffuse_roughness.value = 1.0F;
  maps.base.texture = Periodic("ramp.png", "raw");
  maps.base_color.texture = Periodic("palette.png", "sRGB");
  metal.base_color.value = {0.95F, 0.64F, 0.54F};
  metal.metalness.value = 1.0F;
  Surface edge = metal;
  edge.specular_color.value = teal;
  row(1.6F, {{"Diffuse", diffuse}, {"DiffuseHalf", half}, {"DiffuseRough", rough},
      {"BaseMaps", maps}, {"Metal", metal}, {"TintedEdge", edge}});

  Surface off = diffuse, partial = diffuse, red = diffuse, matched = diffuse, dense = diffuse;
  off.specular.value = 0.0F;
  partial.specular.value = 0.5F;
  red.specular_color.value = {1.0F, 0.0F, 0.0F};
  matched.specular_ior = 1.0F;
  dense.specular_ior = 2.4F;
  row(0.96F, {{"SpecOff", off}, {"SpecHalf", partial}, {"SpecFull", diffuse},
      {"Saturated", red}, {"Matched", matched}, {"Dense", dense}});

  Surface coat = diffuse;
  coat.specular_roughness.value = 0.65F;
  coat.coat.value = metal.coat.value = 1.0F;
  Surface half_coat = coat, half_metal = metal, tint = coat, high = coat, bumps = coat, effects = coat;
  half_coat.coat.value = half_metal.coat.value = 0.5F;
  tint.coat_color.value = warm;
  high.coat_ior = 1.8F;
  bumps.coat_normal_texture = StandardBumpy(1.0F).geometry.normal_texture;
  effects.coat_affect_color = effects.coat_affect_roughness = 1.0F;
  row(0.32F, {{"HalfCoat", half_coat}, {"FullCoat", coat}, {"HalfMetalCoat", half_metal},
      {"FullMetalCoat", metal}, {"TintedCoat", tint}, {"DenseCoat", high},
      {"CoatNormal", bumps}, {"CoatEffects", effects}});

  const auto sheen = [](float r, Color color = {1.0F, 1.0F, 1.0F}) {
    Surface s;
    s.base_color.value = {0.04F, 0.04F, 0.04F};
    s.sheen.value = 1.0F;
    s.sheen_color.value = color;
    s.sheen_roughness.value = r;
    return s;
  };
  Surface matte = sheen(0.5F), layered = sheen(0.3F, warm);
  matte.specular.value = 0.0F;
  layered.coat.value = 1.0F;
  layered.coat_color.value = teal;
  row(-0.32F, {{"WhiteSmooth", sheen(0)}, {"WhiteHalf", sheen(0.5F)}, {"WhiteRough", sheen(1)},
      {"WarmSmooth", sheen(0, warm)}, {"WarmHalf", sheen(0.5F, warm)}, {"WarmRough", sheen(1, warm)},
      {"NoReflection", matte}, {"CoatedSheen", layered}});

  Surface emitter, glass;
  emitter.base.value = 0.0F;
  emitter.emission.value = 2.0F;
  emitter.emission_color.value = warm;
  emitter.coat.value = 1.0F;
  Surface tinted = emitter;
  tinted.coat_color.value = teal;
  glass.specular_roughness.value = 0.0F;
  Surface mapped_glass = glass;
  mapped_glass.transmission.texture = Periodic("ramp.png", "raw");
  mapped_glass.thin_walled = true;
  glass.transmission.value = 1.0F;
  Surface frosted = glass;
  frosted.transmission_extra_roughness = 0.3F;
  glass.specular.value = 0.0F;
  row(-0.96F, {{"ClearEmitter", emitter}, {"TintedEmitter", tinted},
      {"TransmissionMap", mapped_glass}, {"RoughGlass", frosted}, {"NoSpecular", glass}});

  // Unsupported inputs leave the definition's defaults, retaining the authored coat.
  Surface coated;
  coated.coat.value = 1.0F;
  row(-1.6F, {{"Subsurface", {}}, {"Film", {}}, {"Anisotropy", {}}, {"CoatAnisotropy", coated}});
}

void ExchangeStandardColors(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialStandardSurface/Looks/CoatedSheen";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  auto& surface = std::get<Lotus::StandardSurface>(material.surface);
  std::swap(surface.coat_color, surface.sheen_color);
  world.SetMaterial(key, material);
}


void IgnoreOpenPbrCoatNormal(Lotus::RenderWorld& world) {
  const std::string key = "/MaterialOpenPbr/Looks/CoatNormal";
  Lotus::Material material = world.Commit().scene->materials.at(key);
  std::get<Lotus::OpenPbr>(material.surface).coat_normal_texture.reset();
  world.SetMaterial(key, material);
}

std::span<const MaterialFixture> MaterialFixtures() {
  static constexpr MaterialFixture kFixtures[] = {
      {"material-basics-v1", "/MaterialBasics", 128, SetMaterialBasics,
          "the half-rough metal 10% darker", DarkerMetal},
      {"material-textures-v1", "/MaterialTextures", 160, SetMaterialTextures,
          "the repeating card half a texel off", ShiftedRepeat},
      {"material-normals-v1", "/MaterialNormals", 160, SetMaterialNormals,
          "the normal map's green read flipped", FlippedGreen},
      {"material-emission-v1", "/MaterialEmission", 160, SetMaterialEmission,
          "the sRGB emission map decoded as raw", RawEmission},
      {"material-alpha-v1", "/MaterialAlpha", 160, SetMaterialAlpha,
          "the sRGB images' alpha decoded as sRGB", SrgbAlpha},
      {"material-mtlx-v1", "/MaterialMtlx", 160, SetMaterialMtlx,
          "the weighted image's base weight ignored", UnweightedImage},
      {"material-transmission-v1", "/MaterialTransmission", 160, SetMaterialTransmission,
          "the tinted sphere's transmission colour ignored", UntintedGlass},
      {"material-transforms-v1", "/MaterialTransforms", 160, SetMaterialTransforms,
          "the rotated card's rotation reversed", ReversedRotation,
          "the transforms baked into the texture coordinates", BakedTransforms},
      {"material-subsets-v1", "/MaterialSubsets", 160, SetMaterialSubsets,
          "the partial card's subset binding ignored", IgnoredSubset},
      {"material-primvars-v1", "/MaterialPrimvars", 160, SetMaterialPrimvars,
          "the vertex colours' red and blue swapped", SwappedColors},
      {"material-graphs-v1", "/MaterialGraphs", 160, SetMaterialGraphs,
          "the glTF image's rotation reversed", ReversedGltfRotation,
          "Weighted replaced by Multiply", FoldBaseWeight},
      {"material-gltf-v1", "/MaterialGltf", 160, SetMaterialGltf,
          "the packed image's metallic and roughness channels exchanged",
          ExchangedChannels},
      {"material-gltf-extensions-v1", "/MaterialGltfExtensions", 160,
          SetMaterialGltfExtensions,
          "the rough clearcoat's weight and roughness exchanged", ExchangedCoat},
      {"material-standard-surface-v1", "/MaterialStandardSurface", 160, SetMaterialStandardSurface,
          "coat and sheen colours exchanged", ExchangeStandardColors},
      {"material-openpbr-v1", "/MaterialOpenPbr", 160, SetMaterialOpenPbr,
          "the independent coat normal ignored", IgnoreOpenPbrCoatNormal},
  };
  return kFixtures;
}

} // namespace LotusHeadless
