// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace Lotus {

// How a texture's texels are stored. Every format has four channels.
enum class TextureFormat : std::uint32_t {
  // 8-bit unsigned normalized channels, linear.
  Rgba8Unorm,
  // 8-bit channels whose red, green and blue are sRGB-encoded; alpha is
  // linear. Lookups decode them to linear values.
  Rgba8Srgb,
  // 32-bit floats in the host's byte order, linear.
  Rgba32Float,
};

[[nodiscard]] constexpr std::size_t TexelBytes(TextureFormat format) {
  return format == TextureFormat::Rgba32Float ? 16 : 4;
}

// A decoded image that material texture inputs read. Rows run from the top
// of the image: texture coordinates (s, t) = (0, 0) are its bottom-left
// corner and (1, 1) its top-right, as in USD.
struct Texture {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  TextureFormat format = TextureFormat::Rgba8Unorm;
  // width * height texels of TexelBytes(format) bytes each, row by row.
  std::vector<std::uint8_t> texels;

  bool operator==(const Texture&) const = default;
};

// What a lookup reads outside [0, 1] along one texture coordinate.
enum class TextureWrap : std::uint32_t {
  // Transparent black.
  Black,
  // The nearest edge texel.
  Clamp,
  Repeat,
  Mirror,
};

// A texture lookup that drives one material input, as UsdUVTexture does:
// the texture is filtered bilinearly at the material's texture coordinates
// and the result is texel * scale + bias. The input's value is then the
// lookup's red, green and blue for a colour, or its `channel` for a scalar,
// clamped into the input's range.
struct TextureInput {
  // The key of the texture in LotusScene::textures. A key with no texture
  // makes the lookup return `fallback`, unscaled.
  std::string texture;
  // 0 to 3 (red to alpha) for a scalar input; 0 for a colour input.
  std::uint32_t channel = 0;
  TextureWrap wrap_s = TextureWrap::Black;
  TextureWrap wrap_t = TextureWrap::Black;
  std::array<float, 4> scale{1.0F, 1.0F, 1.0F, 1.0F};
  std::array<float, 4> bias{0.0F, 0.0F, 0.0F, 0.0F};
  std::array<float, 4> fallback{0.0F, 0.0F, 0.0F, 1.0F};
  // Where this lookup reads, from the material's texture coordinates (s, t):
  // (m[0] s + m[1] t + m[2], m[3] s + m[4] t + m[5]). A normal map's tangent
  // frame follows the transformed coordinates.
  std::array<float, 6> st_transform{1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F};

  bool operator==(const TextureInput&) const = default;
};

// One input of a shading model (docs/design/MATERIAL_IR_V2.md section 4.2):
// a constant, or the model's default, and an optional lookup that replaces
// it.
template <class T>
struct MaterialInput {
  T value{};
  std::optional<TextureInput> texture;

  bool operator==(const MaterialInput&) const = default;
};

// The shading model a material's parameters belong to
// (docs/design/MATERIAL_IR_V2.md). Same-named parameters of different models
// stay distinct, and nothing converts one model's parameters into another's.
enum class ShadingModel : std::uint32_t {
  UsdPreviewSurface,
  // MaterialX's glTF PBR surface (docs/design/GLTF_PBR.md and
  // GLTF_PBR_EXTENSIONS.md).
  GltfPbr,
  StandardSurface,
  OpenPbr,
};

// What a material decides before or outside its BSDF, and means the same in
// every shading model: where its lookups read, what hides the surface and
// its base shading normal.
struct MaterialGeometry {
  // Where the texture inputs look up: the mesh's texture-coordinate set of
  // this name (MeshGeometry::texcoords), or `texcoord_fallback` on a mesh
  // without one. Empty names no set.
  std::string texcoords;
  std::array<float, 2> texcoord_fallback{0.0F, 0.0F};
  // Surface coverage in [0, 1]. With a positive threshold, coverage is
  // binary: opacity >= threshold accepts the surface. Otherwise a ray
  // accepts it with probability opacity (straight-through on rejection,
  // without a scattering event). This is presence, not refractive glass.
  float opacity = 1.0F;
  float opacity_threshold = 0.0F;
  std::optional<TextureInput> opacity_texture;
  // Tangent-space shading normal in [-1, 1], normalized after evaluation.
  // The identity leaves the mesh's shading normal unchanged. The tangent
  // follows increasing s and the bitangent increasing t of `texcoords`;
  // without usable coordinates a stable orthonormal frame is used.
  std::array<float, 3> normal{0.0F, 0.0F, 1.0F};
  // RGB already in tangent space: scale/bias belong to the texture input,
  // so an 8-bit normal map typically uses scale 2, bias -1 and raw texels.
  std::optional<TextureInput> normal_texture;
  // The model's colour input (UsdPreviewSurface's base colour) on a mesh
  // with the colour set of this name (MeshGeometry::colors), clamped into
  // [0, 1]; the input's own value applies on a mesh without one. Empty names
  // no set. A texture input on that input wins.
  std::string base_color_primvar;

  bool operator==(const MaterialGeometry&) const = default;
};

// UsdPreviewSurface's parameters, with its defaults. Colours are linear RGB.
// Each input is a constant or, when it has a texture input, a texture
// lookup that replaces the constant.
struct PreviewSurface {
  // Lambert albedo, and the GGX reflectance at normal incidence (F0) where
  // the surface is metallic. Each component in [0, 1].
  std::array<float, 3> base_color{0.18F, 0.18F, 0.18F};
  // GGX roughness in [0, 1]; the microfacet alpha is its square.
  float roughness = 0.5F;
  // The metal's share in [0, 1]; the rest is a dielectric over Lambert.
  float metallic = 0.0F;
  // Dielectric index relative to air, finite and >= 1. At 1 the dielectric
  // interface disappears, leaving uncoated Lambert. Constant-only today.
  float ior = 1.5F;
  // In this workflow metallic and ior are ignored: specular_color supplies
  // GGX F0 directly, with a white grazing limit, over the diffuse base.
  bool use_specular_workflow = false;
  std::array<float, 3> specular_color{0.0F, 0.0F, 0.0F};
  // Emitted radiance, non-negative, from both sides of the surface.
  std::array<float, 3> emission{0.0F, 0.0F, 0.0F};
  // The share in [0, 1] of the non-metal part that is a dielectric
  // interface transmitting light, with `roughness` and `ior`, instead of the
  // dielectric over Lambert (docs/design/TRANSMISSION.md). Positive values
  // require the metallic workflow. Constant-only.
  float transmission = 0.0F;
  // The tint of the light the interface transmits, applied at every
  // crossing; each component in [0, 1]. Constant-only.
  std::array<float, 3> transmission_color{1.0F, 1.0F, 1.0F};
  // The transmitting surface is a thin wall enclosing no medium. Otherwise
  // it bounds a closed solid whose triangles wind outwards.
  bool thin_walled = false;

  std::optional<TextureInput> base_color_texture;
  std::optional<TextureInput> roughness_texture;
  std::optional<TextureInput> metallic_texture;
  std::optional<TextureInput> emission_texture;
  std::optional<TextureInput> specular_color_texture;

  bool operator==(const PreviewSurface&) const = default;
};

// MaterialX's glTF PBR surface (ND_gltf_pbr_surfaceshader 2.0.1) with the
// definition's defaults: a rough white metal (docs/design/GLTF_PBR.md
// section 4, GLTF_PBR_EXTENSIONS.md section 4). The surface's normal and
// alpha are the material's geometry; iridescence, anisotropy, volume and
// dispersion are not represented. Colours are linear RGB.
struct GltfPbr {
  // The diffuse lobe's albedo, and the metal's reflectance at normal
  // incidence. Each component in [0, 1].
  MaterialInput<std::array<float, 3>> base_color{{1.0F, 1.0F, 1.0F}, {}};
  // The mix between the dielectric over the diffuse lobe and the metal, in
  // [0, 1].
  MaterialInput<float> metallic{1.0F, {}};
  // Both reflection lobes' GGX roughness in [0, 1]; alpha is its square.
  MaterialInput<float> roughness{1.0F, {}};
  // Emitted colour before the strength, non-negative, from both sides.
  MaterialInput<std::array<float, 3>> emissive{{0.0F, 0.0F, 0.0F}, {}};
  // A constant factor on `emissive`, finite and non-negative.
  float emissive_strength = 1.0F;
  // The dielectric's index, finite and at least 1: its reflectance at
  // normal incidence is ((1 - ior) / (1 + ior))^2. Constant-only.
  float ior = 1.5F;
  // The dielectric reflection's weight in [0, 1].
  MaterialInput<float> specular{1.0F, {}};
  // A factor on the dielectric's reflectance at normal incidence, finite and
  // non-negative; the product is clamped to 1.
  MaterialInput<std::array<float, 3>> specular_color{{1.0F, 1.0F, 1.0F}, {}};
  // The share in [0, 1] of the dielectric's base that transmits instead of
  // scattering diffusely: a thin surface that does not refract, tinted by
  // `base_color`, with `roughness`.
  MaterialInput<float> transmission{0.0F, {}};
  // The clearcoat's weight and roughness in [0, 1]: a dielectric of index
  // 1.5 over everything else.
  MaterialInput<float> clearcoat{0.0F, {}};
  MaterialInput<float> clearcoat_roughness{0.0F, {}};
  // A tangent-space lookup for the coat's normal, as `geometry.normal_texture`
  // is the base's. Without one the coat lies about the mesh's shading
  // normal, which `geometry.normal` does not move.
  std::optional<TextureInput> clearcoat_normal_texture;
  // The sheen's colour, each component in [0, 1], whose largest is its
  // weight, and its roughness in [0, 1]; the lobe's is its square.
  MaterialInput<std::array<float, 3>> sheen_color{{0.0F, 0.0F, 0.0F}, {}};
  MaterialInput<float> sheen_roughness{0.0F, {}};

  bool operator==(const GltfPbr&) const = default;
};

// MaterialX Standard Surface 1.0.1 (docs/design/STANDARD_SURFACE.md).
struct StandardSurface {
  MaterialInput<float> base{1.0F};
  MaterialInput<std::array<float, 3>> base_color{{0.8F, 0.8F, 0.8F}};
  MaterialInput<float> diffuse_roughness{0.0F};
  MaterialInput<float> metalness{0.0F};
  MaterialInput<float> specular{1.0F};
  MaterialInput<std::array<float, 3>> specular_color{{1.0F, 1.0F, 1.0F}};
  MaterialInput<float> specular_roughness{0.2F};
  float specular_ior = 1.5F;
  MaterialInput<float> transmission{0.0F};
  MaterialInput<std::array<float, 3>> transmission_color{{1.0F, 1.0F, 1.0F}};
  float transmission_extra_roughness = 0.0F;
  bool thin_walled = false;
  MaterialInput<float> sheen{0.0F};
  MaterialInput<std::array<float, 3>> sheen_color{{1.0F, 1.0F, 1.0F}};
  MaterialInput<float> sheen_roughness{0.3F};
  MaterialInput<float> coat{0.0F};
  MaterialInput<std::array<float, 3>> coat_color{{1.0F, 1.0F, 1.0F}};
  MaterialInput<float> coat_roughness{0.1F};
  float coat_ior = 1.5F;
  std::optional<TextureInput> coat_normal_texture;
  float coat_affect_color = 0.0F;
  float coat_affect_roughness = 0.0F;
  MaterialInput<float> emission{0.0F};
  MaterialInput<std::array<float, 3>> emission_color{{1.0F, 1.0F, 1.0F}};

  bool operator==(const StandardSurface&) const = default;
};

[[nodiscard]] inline bool ValidStandardConstants(const StandardSurface& m) {
  const auto unit = [](float x) { return x >= 0.0F && x <= 1.0F; };
  const auto nonnegative = [](float x) { return std::isfinite(x) && x >= 0.0F; };
  const auto color = [&](const auto& input) {
    return std::all_of(input.value.begin(), input.value.end(), unit);
  };
  return unit(m.base.value) &&
         color(m.base_color) &&
         unit(m.diffuse_roughness.value) &&
         unit(m.metalness.value) &&
         unit(m.specular.value) &&
         color(m.specular_color) &&
         unit(m.specular_roughness.value) &&
         unit(m.transmission.value) &&
         color(m.transmission_color) &&
         unit(m.sheen.value) &&
         color(m.sheen_color) &&
         unit(m.sheen_roughness.value) &&
         unit(m.coat.value) &&
         color(m.coat_color) &&
         unit(m.coat_roughness.value) &&
         unit(m.coat_affect_color) && unit(m.coat_affect_roughness) &&
         std::isfinite(m.specular_ior) && m.specular_ior >= 1.0F &&
         std::isfinite(m.coat_ior) && m.coat_ior >= 1.0F &&
         std::abs(m.transmission_extra_roughness) <= 1.0F &&
         nonnegative(m.emission.value) &&
         std::all_of(m.emission_color.value.begin(), m.emission_color.value.end(), nonnegative);
}

// MaterialX OpenPBR Surface 1.1.1, isotropic inputs.
struct OpenPbr {
  std::array<float, 3> base_color{0.8F, 0.8F, 0.8F};
  float base_weight = 1.0F;
  std::array<float, 3> specular_color{1.0F, 1.0F, 1.0F};
  float specular_weight = 1.0F;
  std::array<float, 3> transmission_color{1.0F, 1.0F, 1.0F};
  float transmission_weight = 0.0F;
  std::array<float, 3> fuzz_color{1.0F, 1.0F, 1.0F};
  float fuzz_weight = 0.0F;
  std::array<float, 3> coat_color{1.0F, 1.0F, 1.0F};
  float coat_weight = 0.0F;
  float base_diffuse_roughness = 0.0F;
  float base_metalness = 0.0F;
  float specular_roughness = 0.3F;
  float specular_ior = 1.5F;
  float fuzz_roughness = 0.5F;
  float coat_roughness = 0.0F;
  float coat_ior = 1.6F;
  float coat_darkening = 1.0F;
  float transmission_depth = 0.0F;

  std::optional<TextureInput> base_weight_texture;
  std::optional<TextureInput> base_color_texture;
  std::optional<TextureInput> base_diffuse_roughness_texture;
  std::optional<TextureInput> base_metalness_texture;
  std::optional<TextureInput> specular_weight_texture;
  std::optional<TextureInput> specular_color_texture;
  std::optional<TextureInput> specular_roughness_texture;
  std::optional<TextureInput> transmission_weight_texture;
  std::optional<TextureInput> transmission_color_texture;
  std::optional<TextureInput> fuzz_weight_texture;
  std::optional<TextureInput> fuzz_color_texture;
  std::optional<TextureInput> fuzz_roughness_texture;
  std::optional<TextureInput> coat_weight_texture;
  std::optional<TextureInput> coat_color_texture;
  std::optional<TextureInput> coat_roughness_texture;
  std::optional<TextureInput> coat_normal_texture;
  std::optional<TextureInput> coat_darkening_texture;

  bool operator==(const OpenPbr&) const = default;
};

[[nodiscard]] inline bool ValidOpenPbrConstants(const OpenPbr& m) {
  if (m.transmission_depth > 0 && m.transmission_color_texture) return false;
  const auto unit = [](float x) { return x >= 0.0F && x <= 1.0F; };
  const auto color = [&](const auto& rgb) {
    return std::all_of(rgb.begin(), rgb.end(), unit);
  };
  return color(m.base_color) &&
         unit(m.base_weight) &&
         color(m.specular_color) &&
         std::isfinite(m.specular_weight) && m.specular_weight >= 0.0F &&
         color(m.transmission_color) &&
         unit(m.transmission_weight) &&
         color(m.fuzz_color) &&
         unit(m.fuzz_weight) &&
         color(m.coat_color) &&
         unit(m.coat_weight) &&
         unit(m.base_diffuse_roughness) &&
         unit(m.base_metalness) &&
         unit(m.specular_roughness) &&
         std::isfinite(m.specular_ior) && m.specular_ior >= 1.0F &&
         unit(m.fuzz_roughness) &&
         unit(m.coat_roughness) &&
         std::isfinite(m.coat_ior) && m.coat_ior >= 1.0F &&
         unit(m.coat_darkening) &&
         std::isfinite(m.transmission_depth) && m.transmission_depth >= 0.0F;
}

// The Lotus material IR (design policy section 18,
// docs/design/MATERIAL_IR_V2.md): what a host's material translator produces
// and the GPU material table evaluates, independent of any authoring schema.
// The variant's alternatives are in ShadingModel order, so the tag and the
// parameters cannot disagree. A default material is a default
// UsdPreviewSurface.
struct Material {
  MaterialGeometry geometry;
  std::variant<PreviewSurface, GltfPbr, StandardSurface, OpenPbr> surface;

  [[nodiscard]] ShadingModel Model() const {
    return static_cast<ShadingModel>(surface.index());
  }

  bool operator==(const Material&) const = default;
};

// The UsdPreviewSurface parameters of a material that has that model.
[[nodiscard]] inline PreviewSurface& Preview(Material& material) {
  return std::get<PreviewSurface>(material.surface);
}
[[nodiscard]] inline const PreviewSurface& Preview(const Material& material) {
  return std::get<PreviewSurface>(material.surface);
}

// The glTF PBR parameters of a material that has that model.
[[nodiscard]] inline GltfPbr& Gltf(Material& material) {
  return std::get<GltfPbr>(material.surface);
}
[[nodiscard]] inline const GltfPbr& Gltf(const Material& material) {
  return std::get<GltfPbr>(material.surface);
}

// A material's texture-input slots, the numbering of the GPU material
// table's binding mask. Slots 0 and 1 are the geometry's in every model, so
// the any-hit coverage test never asks for the model; the model's own
// inputs follow. A slot the model does not have reads no lookup.
inline constexpr std::size_t kMaterialTextureInputs = 20;
inline constexpr std::size_t kOpacitySlot = 0;
inline constexpr std::size_t kNormalSlot = 1;
// UsdPreviewSurface's slots.
inline constexpr std::size_t kPreviewBaseColorSlot = 2;
inline constexpr std::size_t kPreviewRoughnessSlot = 3;
inline constexpr std::size_t kPreviewMetallicSlot = 4;
inline constexpr std::size_t kPreviewEmissionSlot = 5;
inline constexpr std::size_t kPreviewSpecularColorSlot = 6;
// glTF PBR's slots.
inline constexpr std::size_t kGltfBaseColorSlot = 2;
inline constexpr std::size_t kGltfMetallicSlot = 3;
inline constexpr std::size_t kGltfRoughnessSlot = 4;
inline constexpr std::size_t kGltfEmissiveSlot = 5;
inline constexpr std::size_t kGltfSpecularSlot = 6;
inline constexpr std::size_t kGltfSpecularColorSlot = 7;
inline constexpr std::size_t kGltfTransmissionSlot = 8;
inline constexpr std::size_t kGltfClearcoatSlot = 9;
inline constexpr std::size_t kGltfClearcoatRoughnessSlot = 10;
inline constexpr std::size_t kGltfClearcoatNormalSlot = 11;
inline constexpr std::size_t kGltfSheenColorSlot = 12;
inline constexpr std::size_t kGltfSheenRoughnessSlot = 13;
// Standard Surface.
inline constexpr std::size_t kStandardBaseSlot = 2;
inline constexpr std::size_t kStandardBaseColorSlot = 3;
inline constexpr std::size_t kStandardDiffuseRoughnessSlot = 4;
inline constexpr std::size_t kStandardMetalnessSlot = 5;
inline constexpr std::size_t kStandardSpecularSlot = 6;
inline constexpr std::size_t kStandardSpecularColorSlot = 7;
inline constexpr std::size_t kStandardSpecularRoughnessSlot = 8;
inline constexpr std::size_t kStandardTransmissionSlot = 9;
inline constexpr std::size_t kStandardTransmissionColorSlot = 10;
inline constexpr std::size_t kStandardSheenSlot = 11;
inline constexpr std::size_t kStandardSheenColorSlot = 12;
inline constexpr std::size_t kStandardSheenRoughnessSlot = 13;
inline constexpr std::size_t kStandardCoatSlot = 14;
inline constexpr std::size_t kStandardCoatColorSlot = 15;
inline constexpr std::size_t kStandardCoatRoughnessSlot = 16;
inline constexpr std::size_t kStandardCoatNormalSlot = 17;
inline constexpr std::size_t kStandardEmissionSlot = 18;
inline constexpr std::size_t kStandardEmissionColorSlot = 19;

template <class Surface, class Slots>
inline void BindStandardTextures(Surface& surface, Slots& inputs) {
  inputs[kStandardBaseSlot] = &surface.base.texture;
  inputs[kStandardBaseColorSlot] = &surface.base_color.texture;
  inputs[kStandardDiffuseRoughnessSlot] = &surface.diffuse_roughness.texture;
  inputs[kStandardMetalnessSlot] = &surface.metalness.texture;
  inputs[kStandardSpecularSlot] = &surface.specular.texture;
  inputs[kStandardSpecularColorSlot] = &surface.specular_color.texture;
  inputs[kStandardSpecularRoughnessSlot] = &surface.specular_roughness.texture;
  inputs[kStandardTransmissionSlot] = &surface.transmission.texture;
  inputs[kStandardTransmissionColorSlot] = &surface.transmission_color.texture;
  inputs[kStandardSheenSlot] = &surface.sheen.texture;
  inputs[kStandardSheenColorSlot] = &surface.sheen_color.texture;
  inputs[kStandardSheenRoughnessSlot] = &surface.sheen_roughness.texture;
  inputs[kStandardCoatSlot] = &surface.coat.texture;
  inputs[kStandardCoatColorSlot] = &surface.coat_color.texture;
  inputs[kStandardCoatRoughnessSlot] = &surface.coat_roughness.texture;
  inputs[kStandardCoatNormalSlot] = &surface.coat_normal_texture;
  inputs[kStandardEmissionSlot] = &surface.emission.texture;
  inputs[kStandardEmissionColorSlot] = &surface.emission_color.texture;
}

// OpenPBR shares Standard Surface slots, with fuzz in the sheen slots.
inline constexpr std::size_t kOpenPbrCoatDarkeningSlot = 18;

template <class Surface, class Slots>
inline void BindOpenPbrTextures(Surface& surface, Slots& inputs) {
  inputs[kStandardBaseSlot] = &surface.base_weight_texture;
  inputs[kStandardBaseColorSlot] = &surface.base_color_texture;
  inputs[kStandardDiffuseRoughnessSlot] = &surface.base_diffuse_roughness_texture;
  inputs[kStandardMetalnessSlot] = &surface.base_metalness_texture;
  inputs[kStandardSpecularSlot] = &surface.specular_weight_texture;
  inputs[kStandardSpecularColorSlot] = &surface.specular_color_texture;
  inputs[kStandardSpecularRoughnessSlot] = &surface.specular_roughness_texture;
  inputs[kStandardTransmissionSlot] = &surface.transmission_weight_texture;
  inputs[kStandardTransmissionColorSlot] = &surface.transmission_color_texture;
  inputs[kStandardSheenSlot] = &surface.fuzz_weight_texture;
  inputs[kStandardSheenColorSlot] = &surface.fuzz_color_texture;
  inputs[kStandardSheenRoughnessSlot] = &surface.fuzz_roughness_texture;
  inputs[kStandardCoatSlot] = &surface.coat_weight_texture;
  inputs[kStandardCoatColorSlot] = &surface.coat_color_texture;
  inputs[kStandardCoatRoughnessSlot] = &surface.coat_roughness_texture;
  inputs[kStandardCoatNormalSlot] = &surface.coat_normal_texture;
  inputs[kOpenPbrCoatDarkeningSlot] = &surface.coat_darkening_texture;
}

// A material's texture inputs in slot order. A slot the model does not have
// is an empty input.
[[nodiscard]] inline std::array<const std::optional<TextureInput>*,
    kMaterialTextureInputs>
TextureInputs(const Material& material) {
  static const std::optional<TextureInput> kNone;
  std::array<const std::optional<TextureInput>*, kMaterialTextureInputs>
      inputs;
  inputs.fill(&kNone);
  inputs[kOpacitySlot] = &material.geometry.opacity_texture;
  inputs[kNormalSlot] = &material.geometry.normal_texture;
  if (const auto* preview = std::get_if<PreviewSurface>(&material.surface)) {
    inputs[kPreviewBaseColorSlot] = &preview->base_color_texture;
    inputs[kPreviewRoughnessSlot] = &preview->roughness_texture;
    inputs[kPreviewMetallicSlot] = &preview->metallic_texture;
    inputs[kPreviewEmissionSlot] = &preview->emission_texture;
    inputs[kPreviewSpecularColorSlot] = &preview->specular_color_texture;
  } else if (const auto* gltf = std::get_if<GltfPbr>(&material.surface)) {
    inputs[kGltfBaseColorSlot] = &gltf->base_color.texture;
    inputs[kGltfMetallicSlot] = &gltf->metallic.texture;
    inputs[kGltfRoughnessSlot] = &gltf->roughness.texture;
    inputs[kGltfEmissiveSlot] = &gltf->emissive.texture;
    inputs[kGltfSpecularSlot] = &gltf->specular.texture;
    inputs[kGltfSpecularColorSlot] = &gltf->specular_color.texture;
    inputs[kGltfTransmissionSlot] = &gltf->transmission.texture;
    inputs[kGltfClearcoatSlot] = &gltf->clearcoat.texture;
    inputs[kGltfClearcoatRoughnessSlot] = &gltf->clearcoat_roughness.texture;
    inputs[kGltfClearcoatNormalSlot] = &gltf->clearcoat_normal_texture;
    inputs[kGltfSheenColorSlot] = &gltf->sheen_color.texture;
    inputs[kGltfSheenRoughnessSlot] = &gltf->sheen_roughness.texture;
  } else if (const auto* standard =
                 std::get_if<StandardSurface>(&material.surface)) {
    BindStandardTextures(*standard, inputs);
  } else if (const auto* open = std::get_if<OpenPbr>(&material.surface)) {
    BindOpenPbrTextures(*open, inputs);
  }
  return inputs;
}

// The same, writable; null for a slot the model does not have.
[[nodiscard]] inline std::array<std::optional<TextureInput>*,
    kMaterialTextureInputs>
MutableTextureInputs(Material& material) {
  std::array<std::optional<TextureInput>*, kMaterialTextureInputs> inputs{};
  inputs[kOpacitySlot] = &material.geometry.opacity_texture;
  inputs[kNormalSlot] = &material.geometry.normal_texture;
  if (auto* preview = std::get_if<PreviewSurface>(&material.surface)) {
    inputs[kPreviewBaseColorSlot] = &preview->base_color_texture;
    inputs[kPreviewRoughnessSlot] = &preview->roughness_texture;
    inputs[kPreviewMetallicSlot] = &preview->metallic_texture;
    inputs[kPreviewEmissionSlot] = &preview->emission_texture;
    inputs[kPreviewSpecularColorSlot] = &preview->specular_color_texture;
  } else if (auto* gltf = std::get_if<GltfPbr>(&material.surface)) {
    inputs[kGltfBaseColorSlot] = &gltf->base_color.texture;
    inputs[kGltfMetallicSlot] = &gltf->metallic.texture;
    inputs[kGltfRoughnessSlot] = &gltf->roughness.texture;
    inputs[kGltfEmissiveSlot] = &gltf->emissive.texture;
    inputs[kGltfSpecularSlot] = &gltf->specular.texture;
    inputs[kGltfSpecularColorSlot] = &gltf->specular_color.texture;
    inputs[kGltfTransmissionSlot] = &gltf->transmission.texture;
    inputs[kGltfClearcoatSlot] = &gltf->clearcoat.texture;
    inputs[kGltfClearcoatRoughnessSlot] = &gltf->clearcoat_roughness.texture;
    inputs[kGltfClearcoatNormalSlot] = &gltf->clearcoat_normal_texture;
    inputs[kGltfSheenColorSlot] = &gltf->sheen_color.texture;
    inputs[kGltfSheenRoughnessSlot] = &gltf->sheen_roughness.texture;
  } else if (auto* standard =
                 std::get_if<StandardSurface>(&material.surface)) {
    BindStandardTextures(*standard, inputs);
  } else if (auto* open = std::get_if<OpenPbr>(&material.surface)) {
    BindOpenPbrTextures(*open, inputs);
  }
  return inputs;
}

// Whether any of the material's inputs is a texture lookup.
[[nodiscard]] inline bool HasTextureInputs(const Material& material) {
  for (const auto* input : TextureInputs(material)) {
    if (input->has_value()) {
      return true;
    }
  }
  return false;
}

} // namespace Lotus
