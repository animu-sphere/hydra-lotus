// SPDX-License-Identifier: Apache-2.0
// Translates hand-built Hydra material networks, then syncs a composed USD
// stage's UsdPreviewSurface materials and bindings through UsdImaging's scene
// indices into the Lotus render delegate and checks the material IR and the
// bindings through edits. With --gpu a render pass also renders a colour AOV
// in which two Lambert materials must show their exact radiance.
#include "adapter.hpp"
#include "material_translator.hpp"

#include <pxr/base/gf/vec3d.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/imaging/hd/engine.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/renderPass.h>
#include <pxr/imaging/hd/renderPassState.h>
#include <pxr/imaging/hd/rprimCollection.h>
#include <pxr/imaging/hd/task.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/types.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/relationship.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdGeom/imageable.h>
#include <pxr/usdImaging/usdImaging/sceneIndices.h>
#include <pxr/usdImaging/usdImaging/stageSceneIndex.h>

#include <lotus/vulkan_backend.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {

// Glow and the unbound quad fill the orthographic view's right and left
// halves; the other meshes lie beside it in the same plane, so no path
// leaving the plane can reach them.
constexpr const char* kStage = R"usda(#usda 1.0
def Scope "Looks"
{
    def Material "Red"
    {
        token outputs:surface.connect = </Looks/Red/Surface.outputs:surface>
        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.75, 0.125, 0.0625)
            color3f inputs:emissiveColor = (2, 1, 0.5)
            float inputs:metallic = 0.75
            float inputs:roughness = 0.25
            token outputs:surface
        }
    }

    def Material "Glow"
    {
        token outputs:surface.connect = </Looks/Glow/Surface.outputs:surface>
        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.5, 0.25, 0.125)
            color3f inputs:emissiveColor = (1, 2, 3)
            float inputs:ior = 1
            token outputs:surface
        }
    }

    def Material "Clamped"
    {
        token outputs:surface.connect = </Looks/Clamped/Surface.outputs:surface>
        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (1.5, -0.25, 0.5)
            color3f inputs:emissiveColor = (-1, 3, 0)
            float inputs:metallic = -1
            float inputs:roughness = 2
            token outputs:surface
        }
    }

    def Material "Specular"
    {
        token outputs:surface.connect = </Looks/Specular/Surface.outputs:surface>
        def Shader "Surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.5, 0.5, 0.5)
            color3f inputs:diffuseColor.connect = </Looks/Specular/Texture.outputs:rgb>
            int inputs:useSpecularWorkflow = 1
            float inputs:metallic = 1
            float inputs:roughness = 0.125
            token outputs:surface
        }
        def Shader "Texture"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @missing.png@
            float3 outputs:rgb
        }
    }

    def Material "Unknown"
    {
        token outputs:surface.connect = </Looks/Unknown/Surface.outputs:surface>
        def Shader "Surface"
        {
            uniform token info:id = "LotusTestUnknownSurface"
            color3f inputs:diffuseColor = (1, 0, 0)
            token outputs:surface
        }
    }
}

def Mesh "Unbound"
{
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0, 1, 2, 3]
    point3f[] points = [(-1, -1, 0), (0, -1, 0), (0, 1, 0), (-1, 1, 0)]
}

def Mesh "Glowing" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    rel material:binding = </Looks/Glow>
    color3f[] primvars:displayColor = [(0, 1, 0)] (
        interpolation = "constant"
    )
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0, 1, 2, 3]
    point3f[] points = [(0, -1, 0), (1, -1, 0), (1, 1, 0), (0, 1, 0)]
}

def Mesh "Red" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    rel material:binding = </Looks/Red>
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(4, 0, 0), (5, 0, 0), (4, 1, 0)]
}

def Mesh "Clamped" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    rel material:binding = </Looks/Clamped>
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(6, 0, 0), (7, 0, 0), (6, 1, 0)]
}
)usda";

void Check(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

std::string Describe(const Lotus::Material& material) {
  std::ostringstream text;
  text << "base (" << Lotus::Preview(material).base_color[0] << ", " << Lotus::Preview(material).base_color[1]
       << ", " << Lotus::Preview(material).base_color[2] << ") roughness "
       << Lotus::Preview(material).roughness << " metallic " << Lotus::Preview(material).metallic
       << " emission (" << Lotus::Preview(material).emission[0] << ", "
       << Lotus::Preview(material).emission[1] << ", " << Lotus::Preview(material).emission[2] << ") ior "
       << Lotus::Preview(material).ior << " transmission " << Lotus::Preview(material).transmission << " ("
       << Lotus::Preview(material).transmission_color[0] << ", " << Lotus::Preview(material).transmission_color[1]
       << ", " << Lotus::Preview(material).transmission_color[2] << ")"
       << (Lotus::Preview(material).thin_walled ? " thin-walled" : "");
  return text.str();
}

void Expect(const std::string& step, const Lotus::Material& actual,
    const Lotus::Material& expected) {
  Check(actual == expected, step + ": got " + Describe(actual) +
                                ", expected " + Describe(expected));
}

Lotus::Material MakeMaterial(std::array<float, 3> base, float roughness,
    float metallic, std::array<float, 3> emission, float ior = 1.5F) {
  Lotus::Material material;
  Lotus::Preview(material).base_color = base;
  Lotus::Preview(material).roughness = roughness;
  Lotus::Preview(material).metallic = metallic;
  Lotus::Preview(material).emission = emission;
  Lotus::Preview(material).ior = ior;
  return material;
}

// A surface network of one UsdPreviewSurface node with these parameters.
HdMaterialNetworkMap Surface(const TfToken& identifier,
    std::map<TfToken, VtValue> parameters) {
  HdMaterialNode node;
  node.path = SdfPath("/Material/Surface");
  node.identifier = identifier;
  node.parameters = std::move(parameters);
  HdMaterialNetworkMap map;
  map.map[HdMaterialTerminalTokens->surface].nodes.push_back(node);
  map.terminals.push_back(node.path);
  return map;
}

// One node of a hand-built MaterialX graph.
struct GraphNode {
  std::string name;
  std::string id;
  std::map<TfToken, VtValue> parameters;
};

// A connection from node `from`'s output to node `to`'s input; "Surface"
// names the standard surface.
struct GraphLink {
  std::string from;
  std::string output;
  std::string to;
  std::string input;
};

// A standard surface with these parameters, driven by these nodes.
HdMaterialNetworkMap StandardSurface(std::map<TfToken, VtValue> parameters,
    const std::vector<GraphNode>& nodes = {},
    const std::vector<GraphLink>& links = {}) {
  HdMaterialNetworkMap map =
      Surface(TfToken("ND_standard_surface_surfaceshader"), std::move(parameters));
  HdMaterialNetwork& network = map.map[HdMaterialTerminalTokens->surface];
  for (auto node = nodes.rbegin(); node != nodes.rend(); ++node) {
    HdMaterialNode added;
    added.path = SdfPath("/Material/" + node->name);
    added.identifier = TfToken(node->id);
    added.parameters = node->parameters;
    network.nodes.insert(network.nodes.begin(), added);
  }
  for (const GraphLink& link : links) {
    network.relationships.push_back({SdfPath("/Material/" + link.from),
        TfToken(link.output), SdfPath("/Material/" + link.to),
        TfToken(link.input)});
  }
  return map;
}

std::vector<TfToken> Tokens(std::initializer_list<const char*> names) {
  std::vector<TfToken> tokens;
  for (const char* name : names) tokens.emplace_back(name);
  return tokens;
}

// The surface inputs a translation diagnosed, in order: those of `kinds`,
// or all of them.
std::vector<TfToken> Diagnosed(const HdLotusMaterialTranslation& translation,
    std::initializer_list<HdLotusMaterialDiagnosticKind> kinds = {}) {
  std::vector<TfToken> inputs;
  for (const HdLotusMaterialDiagnostic& diagnostic : translation.diagnostics) {
    if (kinds.size() == 0 ||
        std::find(kinds.begin(), kinds.end(), diagnostic.kind) != kinds.end()) {
      inputs.push_back(diagnostic.input);
    }
  }
  return inputs;
}

void MaterialXCases() {
  // Standard Surface's defaults, then constants: base and emission weights
  // scale their colours, and specular 0 removes the dielectric interface.
  HdLotusMaterialTranslation translation =
      HdLotusTranslateMaterial(StandardSurface({}));
  Lotus::Material expected;
  Lotus::Preview(expected).base_color = {0.8F, 0.8F, 0.8F};
  Lotus::Preview(expected).roughness = 0.2F;
  Check(translation.diagnostics.empty(),
      "an empty standard surface reported a problem");
  Expect("standard surface defaults", translation.material, expected);

  translation = HdLotusTranslateMaterial(StandardSurface(
      {{TfToken("base"), VtValue(0.5F)},
          {TfToken("base_color"), VtValue(GfVec3f(0.8F, 0.4F, 0.2F))},
          {TfToken("metalness"), VtValue(0.75F)},
          {TfToken("specular_roughness"), VtValue(1.5F)},
          {TfToken("specular_IOR"), VtValue(2.0F)},
          {TfToken("emission"), VtValue(2.0F)},
          {TfToken("emission_color"), VtValue(GfVec3f(1.0F, 0.5F, 0.0F))},
          {TfToken("opacity"), VtValue(GfVec3f(0.25F))}}));
  expected = MakeMaterial({0.4F, 0.2F, 0.1F}, 1.0F, 0.75F, {2.0F, 1.0F, 0.0F}, 2.0F);
  expected.geometry.opacity = 0.25F;
  Expect("standard surface constants", translation.material, expected);
  Check(translation.diagnostics.empty(), "represented constants were reported");

  translation = HdLotusTranslateMaterial(StandardSurface(
      {{TfToken("specular"), VtValue(0.0F)},
          {TfToken("specular_color"), VtValue(GfVec3f(0.5F))},
          {TfToken("specular_IOR"), VtValue(2.0F)}}));
  Check(Lotus::Preview(translation.material).ior == 1.0F && translation.diagnostics.empty(),
      "specular 0 did not remove the dielectric interface");

  // Inputs the IR cannot represent are named, in a fixed order; a coloured
  // opacity is substituted by its mean.
  translation = HdLotusTranslateMaterial(StandardSurface(
      {{TfToken("specular"), VtValue(0.5F)},
          {TfToken("specular_color"), VtValue(GfVec3f(1.0F, 0.9F, 0.8F))},
          {TfToken("transmission"), VtValue(1.0F)},
          {TfToken("coat"), VtValue(0.5F)},
          {TfToken("sheen"), VtValue(0.0F)},
          {TfToken("opacity"), VtValue(GfVec3f(1.0F, 0.5F, 0.0F))},
          {TfToken("normal"), VtValue(GfVec3f(0.0F, 1.0F, 0.0F))}}));
  Check(Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnrepresentedInput}) ==
                Tokens({"specular", "specular_color", "normal", "coat"}) &&
            Diagnosed(translation, {HdLotusMaterialDiagnosticKind::Substituted}) == Tokens({"opacity"}) &&
            translation.diagnostics.size() == 5,
      "unrepresented inputs were not reported");
  Check(translation.material.geometry.opacity == 0.5F,
      "a coloured opacity did not use its mean");

  // Transmission (docs/design/TRANSMISSION.md section 9): constants are
  // represented, clamped; thin_walled is read as authored.
  translation = HdLotusTranslateMaterial(StandardSurface(
      {{TfToken("transmission"), VtValue(1.5F)},
          {TfToken("transmission_color"), VtValue(GfVec3f(0.9F, 0.5F, -1.0F))},
          {TfToken("thin_walled"), VtValue(true)},
          {TfToken("specular_IOR"), VtValue(1.33F)}}));
  expected = MakeMaterial({0.8F, 0.8F, 0.8F}, 0.2F, 0.0F, {0, 0, 0}, 1.33F);
  Lotus::Preview(expected).transmission = 1.0F;
  Lotus::Preview(expected).transmission_color = {0.9F, 0.5F, 0.0F};
  Lotus::Preview(expected).thin_walled = true;
  Expect("standard surface transmission", translation.material, expected);
  Check(translation.diagnostics.empty(),
      "represented transmission inputs were reported");

  // specular 0 keeps specular_IOR to refract with; a positive depth leaves
  // the transmitted light untinted; the medium's scattering and dispersion
  // are ignored. Each is reported.
  translation = HdLotusTranslateMaterial(StandardSurface(
      {{TfToken("transmission"), VtValue(0.5F)},
          {TfToken("transmission_color"), VtValue(GfVec3f(0.2F, 0.4F, 0.6F))},
          {TfToken("transmission_depth"), VtValue(2.0F)},
          {TfToken("transmission_scatter"), VtValue(GfVec3f(0.1F, 0.0F, 0.0F))},
          {TfToken("transmission_scatter_anisotropy"), VtValue(0.0F)},
          {TfToken("transmission_dispersion"), VtValue(10.0F)},
          {TfToken("transmission_extra_roughness"), VtValue(0.0F)},
          {TfToken("specular"), VtValue(0.0F)},
          {TfToken("specular_IOR"), VtValue(1.8F)}}));
  Check(Lotus::Preview(translation.material).transmission == 0.5F &&
            Lotus::Preview(translation.material).ior == 1.8F &&
            Lotus::Preview(translation.material).transmission_color == std::array<float, 3>{1, 1, 1},
      "transmission with specular 0 and a depth translated as " +
          Describe(translation.material));
  Check(Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnrepresentedInput}) ==
                Tokens({"transmission_depth", "transmission_scatter",
                    "transmission_dispersion", "specular"}) &&
            translation.diagnostics.size() == 4,
      "the medium's unrepresented inputs were not reported");

  // Graphs leave transmission inputs at their defaults.
  translation = HdLotusTranslateMaterial(StandardSurface({},
      {{"Weight", "ND_image_float",
          {{TfToken("file"), VtValue(SdfAssetPath("weight.png"))}}}},
      {{"Weight", "out", "Surface", "transmission"}}));
  Check(Lotus::Preview(translation.material).transmission == 0.0F &&
            Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnrepresentedInput}) ==
                Tokens({"transmission"}) &&
            translation.diagnostics.size() == 1 && translation.textures.empty(),
      "a transmission graph was not left at 0");
  translation = HdLotusTranslateMaterial(StandardSurface(
      {{TfToken("transmission"), VtValue(1.0F)}},
      {{"Tint", "ND_image_color3",
           {{TfToken("file"), VtValue(SdfAssetPath("tint.png"))}}},
          {"Thin", "ND_constant_boolean", {{TfToken("value"), VtValue(true)}}}},
      {{"Tint", "out", "Surface", "transmission_color"},
          {"Thin", "out", "Surface", "thin_walled"}}));
  Check(Lotus::Preview(translation.material).transmission == 1.0F &&
            Lotus::Preview(translation.material).transmission_color == std::array<float, 3>{1, 1, 1} &&
            !Lotus::Preview(translation.material).thin_walled &&
            Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnsupportedNode}) == Tokens({"thin_walled"}) &&
            Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnrepresentedInput}) ==
                Tokens({"transmission_color"}) &&
            translation.diagnostics.size() == 2,
      "transmission colour and thin-wall graphs were not left at their defaults");

  // Graphs: an sRGB colour image weighted by base, a raw scalar image, an
  // extracted channel, a converted colour and a scaled normal map, all at
  // st. A fileless image is its default.
  const std::map<TfToken, VtValue> srgb{
      {TfToken("file"), VtValue(SdfAssetPath("colour.png"))},
      {TfToken("colorSpace:file"), VtValue(TfToken("srgb_texture"))}};
  translation = HdLotusTranslateMaterial(StandardSurface(
      {{TfToken("base"), VtValue(0.5F)}, {TfToken("emission"), VtValue(2.0F)}},
      {{"Colour", "ND_image_color3", srgb},
          {"Rough", "ND_image_float",
              {{TfToken("file"), VtValue(SdfAssetPath("rough.png"))},
                  {TfToken("uaddressmode"), VtValue(std::string("clamp"))},
                  {TfToken("vaddressmode"), VtValue(std::string("mirror"))}}},
          {"Orm", "ND_image_vector3",
              {{TfToken("file"), VtValue(SdfAssetPath("orm.png"))},
                  {TfToken("texcoord"), VtValue()}}},
          {"Metal", "ND_extract_vector3", {{TfToken("index"), VtValue(2)}}},
          {"Glow", "ND_convert_vector3_color3", {}},
          {"Bumps", "ND_image_vector3",
              {{TfToken("file"), VtValue(SdfAssetPath("normal.png"))}}},
          {"Normal", "ND_normalmap_vector2",
              {{TfToken("scale"), VtValue(GfVec2f(0.5F, 0.25F))}}},
          {"Blank", "ND_image_float", {{TfToken("default"), VtValue(0.75F)}}},
          {"Coords", "ND_texcoord_vector2", {}}},
      {{"Colour", "out", "Surface", "base_color"},
          {"Coords", "out", "Colour", "texcoord"},
          {"Rough", "out", "Surface", "specular_roughness"},
          {"Orm", "out", "Metal", "in"},
          {"Metal", "out", "Surface", "metalness"},
          {"Orm", "out", "Glow", "in"},
          {"Glow", "out", "Surface", "emission_color"},
          {"Bumps", "out", "Normal", "in"},
          {"Normal", "out", "Surface", "normal"},
          {"Blank", "out", "Surface", "coat"}}));
  Lotus::TextureInput colour{HdLotusTextureKey("colour.png", TfToken("sRGB"))};
  colour.wrap_s = colour.wrap_t = Lotus::TextureWrap::Repeat;
  colour.scale = {0.5F, 0.5F, 0.5F, 1.0F};
  colour.fallback = {0.0F, 0.0F, 0.0F, 1.0F};
  Lotus::TextureInput rough{HdLotusTextureKey("rough.png", TfToken("raw"))};
  rough.wrap_s = Lotus::TextureWrap::Clamp;
  rough.wrap_t = Lotus::TextureWrap::Mirror;
  Lotus::TextureInput metal{HdLotusTextureKey("orm.png", TfToken("raw")), 2};
  metal.wrap_s = metal.wrap_t = Lotus::TextureWrap::Repeat;
  Lotus::TextureInput glow = metal;
  glow.channel = 0;
  glow.scale = {2.0F, 2.0F, 2.0F, 1.0F};
  Lotus::TextureInput normal{HdLotusTextureKey("normal.png", TfToken("raw"))};
  normal.wrap_s = normal.wrap_t = Lotus::TextureWrap::Repeat;
  normal.scale = {1.0F, 0.5F, 2.0F, 1.0F};
  normal.bias = {-0.5F, -0.25F, -1.0F, 0.0F};
  normal.fallback = {-0.5F, -0.25F, -1.0F, 1.0F};
  expected = Lotus::Material{};
  Lotus::Preview(expected).base_color = {0.8F, 0.8F, 0.8F};
  Lotus::Preview(expected).roughness = 0.2F;
  Lotus::Preview(expected).base_color_texture = colour;
  Lotus::Preview(expected).roughness_texture = rough;
  Lotus::Preview(expected).metallic_texture = metal;
  Lotus::Preview(expected).emission_texture = glow;
  expected.geometry.normal_texture = normal;
  expected.geometry.texcoords = "st";
  Expect("standard surface graph", translation.material, expected);
  Check(Lotus::Preview(translation.material).base_color_texture == colour &&
            Lotus::Preview(translation.material).roughness_texture == rough &&
            Lotus::Preview(translation.material).metallic_texture == metal &&
            Lotus::Preview(translation.material).emission_texture == glow &&
            translation.material.geometry.normal_texture == normal,
      "the graph's lookups differ");
  Check(Diagnosed(translation) == Tokens({"coat"}) &&
            translation.diagnostics.front().kind == HdLotusMaterialDiagnosticKind::UnrepresentedInput &&
            translation.textures.size() == 4,
      "the graph reported " + std::to_string(translation.diagnostics.size()) +
          " diagnostics and " + std::to_string(translation.textures.size()) +
          " textures");

  // Untranslated graphs keep their defaults: an unknown node, a second
  // coordinate set, a scalar lookup spread over a colour and a normal that
  // is no normal map. A tiled image is a lookup under its tiling
  // (material_graph_test.cpp checks the node table).
  translation = HdLotusTranslateMaterial(StandardSurface({},
      {{"Colour", "ND_image_color3", srgb},
          {"Multiply", "ND_ifgreater_float", {}},
          {"Tiled", "ND_tiledimage_float",
              {{TfToken("file"), VtValue(SdfAssetPath("rough.png"))},
                  {TfToken("uvtiling"), VtValue(GfVec2f(2.0F))}}},
          {"Second", "ND_image_float",
              {{TfToken("file"), VtValue(SdfAssetPath("metal.png"))}}},
          {"Coords", "ND_geompropvalue_vector2",
              {{TfToken("geomprop"), VtValue(std::string("uv1"))}}},
          {"Weight", "ND_image_float",
              {{TfToken("file"), VtValue(SdfAssetPath("glow.png"))}}},
          {"Bumps", "ND_image_vector3",
              {{TfToken("file"), VtValue(SdfAssetPath("normal.png"))}}}},
      {{"Colour", "out", "Surface", "base_color"},
          {"Multiply", "out", "Surface", "specular_IOR"},
          {"Tiled", "out", "Surface", "specular_roughness"},
          {"Coords", "out", "Second", "texcoord"},
          {"Second", "out", "Surface", "metalness"},
          {"Weight", "out", "Surface", "emission"},
          {"Bumps", "out", "Surface", "normal"}}));
  Check(Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnsupportedGraph}) ==
                Tokens({"emission", "metalness", "normal"}) &&
            Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnsupportedNode}) == Tokens({"specular_IOR"}) &&
            translation.diagnostics.size() == 4 &&
            translation.diagnostics[2].node == SdfPath("/Material/Multiply") &&
            translation.diagnostics[2].node_type == TfToken("ND_ifgreater_float"),
      "untranslated graphs were not reported");
  Check(Lotus::Preview(translation.material).metallic == 0 &&
            Lotus::Preview(translation.material).roughness_texture &&
            Lotus::Preview(translation.material).roughness_texture->st_transform ==
                std::array<float, 6>{2.0F, 0.0F, 0.0F, 0.0F, 2.0F, 0.0F} &&
            Lotus::Preview(translation.material).ior == 1.5F &&
            !Lotus::Preview(translation.material).metallic_texture &&
            !Lotus::Preview(translation.material).emission_texture &&
            Lotus::Preview(translation.material).base_color_texture,
      "untranslated graphs did not keep their defaults");

  // The MaterialX UsdPreviewSurface reads as the universal one.
  translation = HdLotusTranslateMaterial(
      Surface(TfToken("ND_UsdPreviewSurface_surfaceshader"),
          {{TfToken("diffuseColor"), VtValue(GfVec3f(0.5F))}}));
  Check(translation.diagnostics.empty() &&
            Lotus::Preview(translation.material).base_color == std::array<float, 3>{0.5F, 0.5F, 0.5F},
      "the MaterialX UsdPreviewSurface was not read");
  Check(HdLotusMaterialRenderContexts() == Tokens({"mtlx"}),
      "the delegate does not request MaterialX networks");
}

void TranslatorCases() {
  const TfToken preview("UsdPreviewSurface");
  HdLotusMaterialTranslation translation =
      HdLotusTranslateMaterial(HdMaterialNetworkMap{});
  Check(Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnsupportedSurface}).size() == 1 &&
            translation.material == Lotus::Material{},
      "an empty network was not reported as unsupported");

  const TfToken open("ND_open_pbr_surface_surfaceshader");
  translation = HdLotusTranslateMaterial(Surface(open, {}));
  Check(translation.diagnostics.empty() &&
            std::get<Lotus::OpenPbr>(translation.material.surface) == Lotus::OpenPbr{},
      "OpenPBR defaults changed");
  translation = HdLotusTranslateMaterial(Surface(open,
      {{TfToken("transmission_weight"), VtValue(1.0F)},
          {TfToken("transmission_color"), VtValue(GfVec3f(0.25F, 0.5F, 1.0F))},
          {TfToken("transmission_depth"), VtValue(2.0F)},
          {TfToken("coat_darkening"), VtValue(0.3F)},
          {TfToken("fuzz_weight"), VtValue(0.2F)},
          {TfToken("base_metalness"), VtValue(0.4F)},
          {TfToken("geometry_opacity"), VtValue(0.75F)},
          {TfToken("geometry_thin_walled"), VtValue(true)}}));
  const auto& slab = std::get<Lotus::OpenPbr>(translation.material.surface);
  Check(slab.transmission_weight == 1 && slab.transmission_depth == 2 &&
            slab.transmission_color[0] == 0.25F && slab.coat_darkening == 0.3F &&
            slab.fuzz_weight == 0.2F && slab.base_metalness == 0.4F &&
            translation.material.geometry.opacity == 0.75F &&
            Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnrepresentedInput}) ==
                Tokens({"geometry_thin_walled"}),
      "OpenPBR parameters or unsupported feature diagnostics changed");

  auto mapped = StandardSurface({},
      {{"Tint", "ND_image_color3", {{TfToken("file"), VtValue(SdfAssetPath("tint.png"))}}},
          {"Weight", "ND_image_float", {{TfToken("file"), VtValue(SdfAssetPath("weight.png"))}}},
          {"Bumps", "ND_image_vector3", {{TfToken("file"), VtValue(SdfAssetPath("coat.png"))}}},
          {"Normal", "ND_normalmap_vector2", {}}},
      {{"Tint", "out", "Surface", "base_color"},
          {"Tint", "out", "Surface", "transmission_color"},
          {"Weight", "out", "Surface", "fuzz_weight"},
          {"Bumps", "out", "Normal", "in"},
          {"Normal", "out", "Surface", "geometry_coat_normal"}});
  auto& terminal = mapped.map[HdMaterialTerminalTokens->surface].nodes.back();
  terminal.identifier = open;
  translation = HdLotusTranslateMaterial(mapped);
  const auto& mapped_pbr = std::get<Lotus::OpenPbr>(translation.material.surface);
  Check(translation.diagnostics.empty() && mapped_pbr.base_color_texture &&
            mapped_pbr.transmission_color_texture == mapped_pbr.base_color_texture &&
            mapped_pbr.fuzz_weight_texture && mapped_pbr.coat_normal_texture &&
            !translation.material.geometry.normal_texture,
      "OpenPBR texture or independent coat normal lost");
  terminal.parameters[TfToken("transmission_depth")] = VtValue(1.0F);
  translation = HdLotusTranslateMaterial(mapped);
  Check(!std::get<Lotus::OpenPbr>(translation.material.surface).transmission_color_texture &&
            Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnrepresentedInput}) ==
                Tokens({"transmission_color"}),
      "OpenPBR accepted a texture for homogeneous absorption");

  translation = HdLotusTranslateMaterial(
      Surface(TfToken("ND_unknown_surfaceshader"), {}));
  Check(translation.diagnostics.size() == 1 &&
            translation.diagnostics.front().kind == HdLotusMaterialDiagnosticKind::UnsupportedSurface &&
            translation.diagnostics.front().node_type ==
                TfToken("ND_unknown_surfaceshader") &&
            translation.diagnostics.front().detail.find(
                "ND_unknown_surfaceshader") != std::string::npos,
      "an unsupported surface shader was not named");

  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  constexpr float kInfinity = std::numeric_limits<float>::infinity();
  translation = HdLotusTranslateMaterial(Surface(preview,
      {{TfToken("ior"), VtValue(2.5F)}}));
  Check(Lotus::Preview(translation.material).ior == 2.5F, "ior was not translated");
  translation = HdLotusTranslateMaterial(Surface(preview,
      {{TfToken("ior"), VtValue(-1.0F)}}));
  Check(Lotus::Preview(translation.material).ior == 1, "ior was not clamped to index matching");
  translation = HdLotusTranslateMaterial(Surface(preview,
      {{TfToken("ior"), VtValue(kInfinity)}}));
  Check(Lotus::Preview(translation.material).ior == 1.5F, "non-finite ior did not keep its default");
  translation = HdLotusTranslateMaterial(Surface(preview,
      {{TfToken("useSpecularWorkflow"), VtValue(1)},
          {TfToken("specularColor"), VtValue(GfVec3f(1.5F, -1, 0.25F))},
          {TfToken("metallic"), VtValue(1.0F)}, {TfToken("ior"), VtValue(2.5F)}}));
  Check(Lotus::Preview(translation.material).use_specular_workflow && Lotus::Preview(translation.material).metallic == 0 &&
            Lotus::Preview(translation.material).ior == 1.5F &&
            Lotus::Preview(translation.material).specular_color == std::array<float, 3>{1, 0, 0.25F},
      "specular workflow did not translate F0 and ignore metallic/ior");
  translation = HdLotusTranslateMaterial(Surface(preview,
      {{TfToken("useSpecularWorkflow"), VtValue(1)},
          {TfToken("specularColor"), VtValue(GfVec3f(0, kNaN, 1))}}));
  Check(Lotus::Preview(translation.material).specular_color == Lotus::PreviewSurface{}.specular_color,
      "non-finite specular colour did not keep its default");
  translation = HdLotusTranslateMaterial(Surface(preview,
      {{TfToken("diffuseColor"), VtValue(GfVec3f(kNaN, 0.5F, 0.5F))},
          {TfToken("emissiveColor"), VtValue(GfVec3d(1e39, -2.0, 0.25))},
          {TfToken("roughness"), VtValue(kInfinity)},
          {TfToken("metallic"), VtValue(0.5)}}));
  Check(translation.diagnostics.empty(), "UsdPreviewSurface was unsupported");
  Expect("non-finite and double values", translation.material,
      MakeMaterial({0.18F, 0.18F, 0.18F}, 0.5F, 0.5F,
          {3.4e38F, 0.0F, 0.25F}));

  translation = HdLotusTranslateMaterial(Surface(preview,
      {{TfToken("diffuseColor"), VtValue(GfVec4f(1.0F))},
          {TfToken("roughness"), VtValue(std::string("rough"))}}));
  Expect("values of other types", translation.material, Lotus::Material{});

  // A connection wins over an authored value; the terminal node is last. A
  // texture lookup is translated (texture_test.cpp checks how); a texture
  // without a file is a lookup of no image, which returns its fallback. A
  // colour output cannot drive a scalar, which keeps its default.
  HdMaterialNetworkMap textured =
      Surface(preview, {{TfToken("diffuseColor"), VtValue(GfVec3f(0.5F))},
                           {TfToken("roughness"), VtValue(0.25F)}});
  HdMaterialNetwork& network = textured.map[HdMaterialTerminalTokens->surface];
  HdMaterialNode texture;
  texture.path = SdfPath("/Material/Texture");
  texture.identifier = TfToken("UsdUVTexture");
  network.nodes.insert(network.nodes.begin(), texture);
  network.relationships.push_back({texture.path, TfToken("rgb"),
      SdfPath("/Material/Surface"), TfToken("diffuseColor")});
  network.relationships.push_back({texture.path, TfToken("rgb"),
      SdfPath("/Material/Surface"), TfToken("roughness")});
  translation = HdLotusTranslateMaterial(textured);
  Lotus::Material lookup = Lotus::Material{};
  Lotus::Preview(lookup).base_color_texture =
      Lotus::TextureInput{HdLotusTextureKey("", TfToken("auto"))};
  Expect("connected inputs", translation.material, lookup);
  Check(Diagnosed(translation, {HdLotusMaterialDiagnosticKind::UnsupportedGraph}) == Tokens({"roughness"}) &&
            translation.diagnostics.front().node == SdfPath("/Material/Texture") &&
            translation.textures.empty(),
      "the untranslated connection was not reported");

  MaterialXCases();
}

// Syncs and executes one render pass.
class RenderTask final : public HdTask {
public:
  RenderTask(HdRenderPassSharedPtr pass, HdRenderPassStateSharedPtr state)
      : HdTask(SdfPath::EmptyPath()), pass_(std::move(pass)),
        state_(std::move(state)) {
  }
  void Sync(HdSceneDelegate*, HdTaskContext*, HdDirtyBits* dirty_bits) override {
    pass_->Sync();
    *dirty_bits = HdChangeTracker::Clean;
  }
  void Prepare(HdTaskContext*, HdRenderIndex*) override {
  }
  void Execute(HdTaskContext*) override {
    pass_->Execute(state_, GetRenderTags());
  }
  const TfTokenVector& GetRenderTags() const override {
    static const TfTokenVector tags{HdRenderTagTokens->geometry};
    return tags;
  }

private:
  HdRenderPassSharedPtr pass_;
  HdRenderPassStateSharedPtr state_;
};

constexpr int kSize = 8;

// The colour of column `x` of the middle row.
std::array<float, 3> Pixel(HdLotusRenderBuffer& buffer, int x) {
  const auto* data = static_cast<const float*>(buffer.Map());
  Check(data != nullptr, "could not map the colour buffer");
  std::array<float, 3> rgb{};
  std::memcpy(rgb.data(), data + ((kSize / 2) * kSize + x) * 4, sizeof(rgb));
  buffer.Unmap();
  return rgb;
}

// A Lambert surface alone in the plane, under the adapter's white
// environment: every path scatters once and escapes, so each sample is
// albedo + emission up to rounding.
void ExpectRadiance(const std::string& step, HdLotusRenderBuffer& buffer,
    int x, const std::array<float, 3>& expected, bool dielectric = false,
    const Lotus::Material& coating = Lotus::Material{}) {
  if (dielectric) {
    // Independent normal-incidence hemisphere quadrature for default GGX,
    // plus the analytic diffuse coat integral. Average the uniform half
    // plane; its pixel means estimate the Monte Carlo standard error.
    constexpr int steps = 65536;
    const double alpha = std::max(double{Lotus::Preview(coating).roughness} * Lotus::Preview(coating).roughness, 0.001);
    const double alpha2 = alpha * alpha;
    const double ratio = (double{Lotus::Preview(coating).ior} - 1) / (double{Lotus::Preview(coating).ior} + 1);
    const double edge = Lotus::Preview(coating).use_specular_workflow || Lotus::Preview(coating).ior > 1 ? 1 : 0;
    std::array<double, 3> f0{}, specular{};
    for (int c = 0; c < 3; ++c)
      f0[c] = Lotus::Preview(coating).use_specular_workflow ? Lotus::Preview(coating).specular_color[c] : ratio * ratio;
    for (int i = 0; i < steps; ++i) {
      const double z = (i + 0.5) / steps;
      const double h2 = (1 + z) / 2;
      const double denominator = h2 * (alpha2 - 1) + 1;
      const double g = 2 / (1 + std::sqrt(1 + alpha2 * (1 - z * z) / (z * z)));
      for (int c = 0; c < 3; ++c) {
        const double fresnel = f0[c] + (edge - f0[c]) * std::pow(1 - std::sqrt(h2), 5);
        specular[c] += fresnel * alpha2 * g / (2 * denominator * denominator * steps);
      }
    }
    const auto* data = static_cast<const float*>(buffer.Map());
    Check(data != nullptr, "could not map colour");
    std::array<double, 3> sum{}, squares{};
    for (int y = 0; y < kSize; ++y)
      for (int col = (x < kSize / 2 ? 0 : kSize / 2);
          col < (x < kSize / 2 ? kSize / 2 : kSize); ++col) {
        for (int c = 0; c < 3; ++c) {
          const double value = data[(y * kSize + col) * 4 + c];
          Check(std::isfinite(value), "non-finite dielectric radiance");
          sum[c] += value;
          squares[c] += value * value;
        }
      }
    buffer.Unmap();
    constexpr double n = kSize * kSize / 2;
    for (int c = 0; c < 3; ++c) {
      const double want = expected[c] * (1 - f0[c]) * (1 - f0[c] - (edge - f0[c]) / 21) + specular[c] + Lotus::Preview(coating).emission[c];
      const double mean = sum[c] / n;
      const double tolerance = 5 * std::sqrt(std::max(0.0, (squares[c] - n * mean * mean) / (n - 1) / n)) + 1e-5;
      Check(std::abs(mean - want) <= tolerance, step + ": dielectric mean " +
                                                    std::to_string(mean) + " instead of " + std::to_string(want));
    }
    return;
  }
  const std::array<float, 3> actual = Pixel(buffer, x);
  for (int c = 0; c < 3; ++c) {
    Check(std::abs(actual[c] - expected[c]) <= 1e-5F * (1.0F + expected[c]),
        step + ": column " + std::to_string(x) + " is (" +
            std::to_string(actual[0]) + ", " + std::to_string(actual[1]) +
            ", " + std::to_string(actual[2]) + "), expected (" +
            std::to_string(expected[0]) + ", " + std::to_string(expected[1]) +
            ", " + std::to_string(expected[2]) + ")");
  }
}

} // namespace

int main(int argc, char** argv) try {
  const bool gpu = argc > 1 && std::string(argv[1]) == "--gpu";
  if (gpu) {
    // Missing GPU capability is a CTest SKIP, never a passing GPU check.
    const auto shaders =
        Lotus::ShadersIn(std::filesystem::absolute(argv[0]).parent_path() / "shaders");
    Lotus::FrameStatus status;
    std::string error;
    const auto renderer = Lotus::CreateOffscreenRenderer(
        shaders.vertex, shaders.fragment, status, error);
    if (!renderer) {
      std::cerr << error << '\n';
      return status == Lotus::FrameStatus::Skip ? 77 : 1;
    }
    if (!renderer->RayQueryCapability().available) {
      std::cerr << "SKIP: " << renderer->RayQueryCapability().detail << '\n';
      return 77;
    }
  } else {
    TranslatorCases();
  }

  const SdfLayerRefPtr layer = SdfLayer::CreateAnonymous(".usda");
  Check(layer->ImportFromString(kStage), "could not parse the test stage");
  const UsdStageRefPtr stage = UsdStage::Open(layer);
  Check(stage != nullptr, "could not open the test stage");

  HdRenderSettingsMap settings;
  settings[HdRenderSettingsTokens->convergedSamplesPerPixel] = VtValue(128);
  HdLotusRenderDelegate delegate(settings);
  std::unique_ptr<HdRenderIndex> index(HdRenderIndex::New(&delegate, {}));
  Check(index != nullptr, "could not create the render index");
  UsdImagingCreateSceneIndicesInfo info;
  info.stage = stage;
  const UsdImagingSceneIndices scene_indices = UsdImagingCreateSceneIndices(info);
  scene_indices.stageSceneIndex->SetTime(UsdTimeCode::Default());
  index->InsertSceneIndex(scene_indices.finalSceneIndex, SdfPath::AbsoluteRootPath());

  // Without AOV bindings the pass syncs the scene and renders nothing. The
  // identity camera sees x and y in [-1, 1].
  auto state = std::make_shared<HdRenderPassState>();
  HdLotusRenderBuffer color(SdfPath("/color"));
  if (gpu) {
    Check(color.Allocate(GfVec3i(kSize, kSize, 1), HdFormatFloat32Vec4, false),
        "could not allocate the colour buffer");
    HdRenderPassAovBinding binding;
    binding.aovName = HdAovTokens->color;
    binding.renderBuffer = &color;
    binding.clearValue = VtValue(GfVec4f(0.0F));
    state->SetAovBindings({binding});
  }
  HdTaskSharedPtrVector tasks{std::make_shared<RenderTask>(
      delegate.CreateRenderPass(index.get(),
          HdRprimCollection(HdTokens->geometry,
              HdReprSelector(HdReprTokens->smoothHull))),
      state)};
  HdEngine engine;
  const auto sync = [&] {
    scene_indices.stageSceneIndex->ApplyPendingUpdates();
    engine.Execute(index.get(), &tasks);
    if (gpu)
      for (int i = 1; i < 128; ++i)
        engine.Execute(index.get(), &tasks);
    return delegate.GetFrameSnapshot();
  };

  const Lotus::FrameSnapshot first = sync();
  const auto& materials = first.scene->materials;
  const auto binding = [](const Lotus::FrameSnapshot& snapshot,
                           const char* mesh) {
    return snapshot.scene->meshes.at(mesh).material;
  };
  Check(materials.size() == 5, "expected five materials, got " +
                                   std::to_string(materials.size()));
  Check(binding(first, "/Unbound").empty() &&
            binding(first, "/Glowing") == "/Looks/Glow" &&
            binding(first, "/Red") == "/Looks/Red" &&
            binding(first, "/Clamped") == "/Looks/Clamped",
      "the mesh bindings differ from the stage's");
  Expect("Red", materials.at("/Looks/Red"),
      MakeMaterial({0.75F, 0.125F, 0.0625F}, 0.25F, 0.75F, {2, 1, 0.5F}));
  Expect("Clamped", materials.at("/Looks/Clamped"),
      MakeMaterial({1, 0, 0.5F}, 1, 0, {0, 3, 0}));
  // The diffuse colour is a lookup of an image that cannot be read, which
  // returns its fallback; the specular workflow ignores metallic.
  Lotus::Material specular = materials.at("/Looks/Specular");
  Check(Lotus::Preview(specular).base_color_texture &&
            Lotus::Preview(specular).base_color_texture->texture.ends_with("missing.png|auto") &&
            !first.scene->textures.contains(Lotus::Preview(specular).base_color_texture->texture),
      "the Specular lookup does not name its missing image");
  Lotus::Preview(specular).base_color_texture.reset();
  auto expected_specular = MakeMaterial({0.18F, 0.18F, 0.18F}, 0.125F, 0, {0, 0, 0});
  Lotus::Preview(expected_specular).use_specular_workflow = true;
  Expect("Specular", specular, expected_specular);
  Expect("Unknown", materials.at("/Looks/Unknown"), Lotus::Material{});
  if (gpu) {
    Check(delegate.GetGpuSceneStats().material_count == 6,
        "the GPU material table does not hold the default and five materials");
    ExpectRadiance("first frame", color, 1, {0.18F, 0.18F, 0.18F}, true);
    ExpectRadiance("first frame", color, 6, {1.5F, 2.25F, 3.125F});
  }

  // A value edit changes the material, not the meshes.
  stage->GetPrimAtPath(SdfPath("/Looks/Glow/Surface"))
      .GetAttribute(TfToken("inputs:emissiveColor"))
      .Set(GfVec3f(0.5F, 0.25F, 0.0F));
  const Lotus::FrameSnapshot edited = sync();
  Expect("Glow after its edit", edited.scene->materials.at("/Looks/Glow"),
      MakeMaterial({0.5F, 0.25F, 0.125F}, 0.5F, 0, {0.5F, 0.25F, 0}, 1));
  for (const auto& [id, mesh] : edited.scene->meshes) {
    Check(mesh.geometry == first.scene->meshes.at(id).geometry &&
              mesh.material == first.scene->meshes.at(id).material,
        "a material edit changed the mesh " + id);
  }
  if (gpu) {
    ExpectRadiance("material edit", color, 6, {1.0F, 0.5F, 0.125F});
  }

  // A new binding.
  UsdPrim unbound = stage->GetPrimAtPath(SdfPath("/Unbound"));
  unbound.AddAppliedSchema(TfToken("MaterialBindingAPI"));
  unbound.CreateRelationship(TfToken("material:binding"))
      .SetTargets({SdfPath("/Looks/Glow")});
  const Lotus::FrameSnapshot rebound = sync();
  Check(binding(rebound, "/Unbound") == "/Looks/Glow" &&
            rebound.scene->meshes.at("/Unbound").geometry ==
                first.scene->meshes.at("/Unbound").geometry,
      "a new binding was not synced, or replaced the geometry");
  if (gpu) {
    ExpectRadiance("binding", color, 1, {1.0F, 0.5F, 0.125F});
  }

  // A removed material leaves its meshes to the default.
  stage->RemovePrim(SdfPath("/Looks/Clamped"));
  const Lotus::FrameSnapshot removed = sync();
  Check(!removed.scene->materials.contains("/Looks/Clamped") &&
            !removed.scene->materials.contains(binding(removed, "/Clamped")),
      "a removed material is still in the scene, or still bound");
  if (gpu) {
    Check(delegate.GetGpuSceneStats().material_count == 5,
        "the GPU material table kept the removed material");
  }

  // A bound surface wins over displayColor. Removing the binding reveals
  // the mesh's constant colour, including subsequent edits and indexing.
  const auto display_color = unbound.CreateAttribute(
      TfToken("primvars:displayColor"), SdfValueTypeNames->Color3fArray);
  display_color.SetMetadata(TfToken("interpolation"), VtValue(TfToken("constant")));
  display_color.Set(VtVec3fArray{GfVec3f(0.25F, 0.5F, 0.75F)});
  const Lotus::FrameSnapshot bound_color = sync();
  Check(binding(bound_color, "/Unbound") == "/Looks/Glow" &&
            bound_color.scene->materials.size() == removed.scene->materials.size(),
      "displayColor overrode a bound surface or left an unused material");
  unbound.GetRelationship(TfToken("material:binding")).ClearTargets(true);
  const auto expect_color = [&](const char* step,
                                const std::array<float, 3>& expected) {
    const Lotus::FrameSnapshot snapshot = sync();
    const auto found = snapshot.scene->materials.find(binding(snapshot, "/Unbound"));
    Check(found != snapshot.scene->materials.end(),
        std::string(step) + ": displayColor has no material");
    Expect(step, found->second, MakeMaterial(expected, 0.5F, 0, {0, 0, 0}));
    Check(*snapshot.scene->meshes.at("/Unbound").geometry ==
              *first.scene->meshes.at("/Unbound").geometry,
        std::string(step) + ": a constant colour reached the unbound geometry");
    if (gpu)
      ExpectRadiance(step, color, 1, expected, true);
    return snapshot;
  };
  const auto colored = expect_color("constant displayColor", {0.25F, 0.5F, 0.75F});
  const std::string color_material = binding(colored, "/Unbound");
  display_color.Set(VtVec3fArray{GfVec3f(0.75F, 0.25F, 0.125F)});
  expect_color("displayColor edit", {0.75F, 0.25F, 0.125F});
  display_color.Set(VtVec3fArray{GfVec3f(1.5F, -0.25F, 0.5F)});
  expect_color("clamped displayColor", {1, 0, 0.5F});

  unbound.GetRelationship(TfToken("material:binding"))
      .SetTargets({SdfPath("/Looks/Glow")});
  const auto color_rebound = sync();
  Check(binding(color_rebound, "/Unbound") == "/Looks/Glow" &&
            !color_rebound.scene->materials.contains(color_material),
      "binding a surface did not release the displayColor material");
  display_color.Set(VtVec3fArray{GfVec3f(0.125F, 0.75F, 0.25F)});
  sync();
  unbound.GetRelationship(TfToken("material:binding")).ClearTargets(true);
  expect_color("removed binding", {0.125F, 0.75F, 0.25F});

  const auto expect_default = [&](const char* step) {
    const auto snapshot = sync();
    Check(binding(snapshot, "/Unbound").empty() &&
              !snapshot.scene->materials.contains(color_material),
        std::string(step) + ": did not release the displayColor material");
    if (gpu)
      ExpectRadiance(step, color, 1, {0.18F, 0.18F, 0.18F}, true);
  };
  display_color.Set(VtVec3fArray{GfVec3f(std::numeric_limits<float>::quiet_NaN())});
  expect_default("non-finite displayColor");
  display_color.Set(VtVec3fArray{});
  expect_default("empty displayColor");
  display_color.Set(VtVec3fArray{GfVec3f(0.25F), GfVec3f(0.75F)});
  expect_default("invalid constant count");
  display_color.Set(VtVec3fArray{GfVec3f(0.25F)});
  display_color.SetMetadata(TfToken("interpolation"), VtValue(TfToken("vertex")));
  expect_default("unsupported displayColor interpolation");
  display_color.SetMetadata(TfToken("interpolation"), VtValue(TfToken("constant")));
  const auto color_indices = unbound.CreateAttribute(
      TfToken("primvars:displayColor:indices"), SdfValueTypeNames->IntArray);
  color_indices.Set(VtIntArray{3});
  expect_default("invalid displayColor index");
  display_color.Set(VtVec3fArray{GfVec3f(0.25F), GfVec3f(0.5F, 0.125F, 0.75F)});
  color_indices.Set(VtIntArray{1});
  expect_color("indexed constant displayColor", {0.5F, 0.125F, 0.75F});
  unbound.RemoveProperty(TfToken("primvars:displayColor:indices"));
  unbound.RemoveProperty(TfToken("primvars:displayColor"));
  expect_default("removed displayColor");
  const auto replacement_color = unbound.CreateAttribute(
      TfToken("primvars:displayColor"), SdfValueTypeNames->Color3fArray);
  replacement_color.Set(VtVec3fArray{GfVec3f(0.25F, 0.5F, 0.75F)});
  expect_color("reauthored displayColor", {0.25F, 0.5F, 0.75F});

  // Constant displayOpacity is the private material's coverage; 1 and above
  // ask for nothing, and an unusable value keeps the surface opaque.
  const auto expect_opacity = [&](const char* step, float expected) {
    const Lotus::FrameSnapshot snapshot = sync();
    const auto found = snapshot.scene->materials.find(binding(snapshot, "/Unbound"));
    Check(found != snapshot.scene->materials.end(),
        std::string(step) + ": displayOpacity has no material");
    auto covered = MakeMaterial({0.25F, 0.5F, 0.75F}, 0.5F, 0, {0, 0, 0});
    covered.geometry.opacity = expected;
    Expect(step, found->second, covered);
  };
  const auto display_opacity = unbound.CreateAttribute(
      TfToken("primvars:displayOpacity"), SdfValueTypeNames->FloatArray);
  display_opacity.SetMetadata(TfToken("interpolation"), VtValue(TfToken("constant")));
  display_opacity.Set(VtFloatArray{0.25F});
  expect_opacity("constant displayOpacity", 0.25F);
  display_opacity.Set(VtFloatArray{0.75F});
  expect_opacity("displayOpacity edit", 0.75F);
  display_opacity.Set(VtFloatArray{-0.5F});
  expect_opacity("clamped displayOpacity", 0.0F);
  display_opacity.Set(VtFloatArray{1.5F});
  expect_opacity("opaque displayOpacity", 1.0F);
  display_opacity.Set(VtFloatArray{std::numeric_limits<float>::quiet_NaN()});
  expect_opacity("non-finite displayOpacity", 1.0F);
  display_opacity.Set(VtFloatArray{0.25F, 0.5F});
  expect_opacity("invalid displayOpacity count", 1.0F);
  unbound.RemoveProperty(TfToken("primvars:displayOpacity"));
  expect_opacity("removed displayOpacity", 1.0F);

  stage->RemovePrim(SdfPath("/Unbound"));
  const auto removed_mesh = sync();
  Check(!removed_mesh.scene->meshes.contains("/Unbound") &&
            !removed_mesh.scene->materials.contains(color_material),
      "removing a mesh left its displayColor material");
  // Actual composed USD edits change the coat without replacing geometry.
  const auto surface = stage->GetPrimAtPath(SdfPath("/Looks/Glow/Surface"));
  auto coat = removed_mesh.scene->materials.at("/Looks/Glow");
  surface.GetAttribute(TfToken("inputs:ior")).Set(2.5F);
  Lotus::Preview(coat).ior = 2.5F;
  auto coated = sync();
  Expect("ior edit", coated.scene->materials.at("/Looks/Glow"), coat);
  if (gpu)
    ExpectRadiance("ior edit", color, 6, Lotus::Preview(coat).base_color, true, coat);
  surface.CreateAttribute(TfToken("inputs:useSpecularWorkflow"), SdfValueTypeNames->Int).Set(1);
  surface.CreateAttribute(TfToken("inputs:specularColor"), SdfValueTypeNames->Color3f).Set(GfVec3f(0.7F, 0.2F, 0.05F));
  surface.CreateAttribute(TfToken("inputs:metallic"), SdfValueTypeNames->Float).Set(1.0F);
  Lotus::Preview(coat).use_specular_workflow = true;
  Lotus::Preview(coat).ior = 1.5F;
  Lotus::Preview(coat).specular_color = {0.7F, 0.2F, 0.05F};
  coated = sync();
  Expect("specular workflow", coated.scene->materials.at("/Looks/Glow"), coat);
  Check(coated.scene->meshes.at("/Glowing").geometry == removed_mesh.scene->meshes.at("/Glowing").geometry,
      "a coat edit replaced mesh geometry");
  if (gpu)
    ExpectRadiance("specular workflow", color, 6, Lotus::Preview(coat).base_color, true, coat);
  surface.GetAttribute(TfToken("inputs:specularColor")).Set(GfVec3f(0.1F, 0.4F, 0.8F));
  Lotus::Preview(coat).specular_color = {0.1F, 0.4F, 0.8F};
  coated = sync();
  Expect("specular colour edit", coated.scene->materials.at("/Looks/Glow"), coat);
  if (gpu)
    ExpectRadiance("specular colour edit", color, 6, Lotus::Preview(coat).base_color, true, coat);

  // GeomSubset bindings: each bound subset is a scene mesh that follows edits.
  const std::string subset_key = "/Split.lotus:subset:Right";
  UsdPrim split = stage->DefinePrim(SdfPath("/Split"), TfToken("Mesh"));
  split.CreateAttribute(TfToken("faceVertexCounts"), SdfValueTypeNames->IntArray)
      .Set(VtIntArray{4, 4});
  split.CreateAttribute(TfToken("faceVertexIndices"), SdfValueTypeNames->IntArray)
      .Set(VtIntArray{0, 1, 4, 5, 1, 2, 3, 4});
  split.CreateAttribute(TfToken("points"), SdfValueTypeNames->Point3fArray)
      .Set(VtVec3fArray{GfVec3f(-1, -1, 0), GfVec3f(0, -1, 0), GfVec3f(1, -1, 0),
          GfVec3f(1, 1, 0), GfVec3f(0, 1, 0), GfVec3f(-1, 1, 0)});
  split.CreateAttribute(TfToken("subdivisionScheme"), SdfValueTypeNames->Token)
      .Set(TfToken("none"));
  UsdPrim right = stage->DefinePrim(SdfPath("/Split/Right"), TfToken("GeomSubset"));
  right.CreateAttribute(TfToken("elementType"), SdfValueTypeNames->Token).Set(TfToken("face"));
  right.CreateAttribute(TfToken("familyName"), SdfValueTypeNames->Token)
      .Set(TfToken("materialBind"));
  const auto right_faces = right.CreateAttribute(TfToken("indices"), SdfValueTypeNames->IntArray);
  right_faces.Set(VtIntArray{1});
  right.AddAppliedSchema(TfToken("MaterialBindingAPI"));
  const auto right_binding = right.CreateRelationship(TfToken("material:binding"));
  right_binding.SetTargets({SdfPath("/Looks/Glow")});
  const auto triangles = [](const Lotus::FrameSnapshot& snapshot, const std::string& key) {
    const auto found = snapshot.scene->meshes.find(key);
    return found == snapshot.scene->meshes.end() ? std::size_t{0}
                                                 : found->second.geometry->triangles.size();
  };
  const auto parts = [](const Lotus::FrameSnapshot& snapshot) {
    std::string text;
    for (const auto& [key, mesh] : snapshot.scene->meshes) {
      if (key.starts_with("/Split")) {
        text += " " + key + " (" + std::to_string(mesh.geometry->triangles.size()) +
                " triangles, " + mesh.material + ")";
      }
    }
    return text.empty() ? std::string(" none") : text;
  };
  auto parted = sync();
  Check(triangles(parted, "/Split") == 2 && triangles(parted, subset_key) == 2 &&
            parted.scene->meshes.at("/Split").geometry->positions.size() == 4 &&
            binding(parted, subset_key.c_str()) == "/Looks/Glow" &&
            binding(parted, "/Split").empty(),
      "a bound GeomSubset is not a scene mesh of its own:" + parts(parted));
  right_binding.SetTargets({SdfPath("/Looks/Specular")});
  parted = sync();
  Check(parted.scene->meshes.contains(subset_key) &&
            binding(parted, subset_key.c_str()) == "/Looks/Specular",
      "a subset's new binding was not synced:" + parts(parted));
  right_faces.Set(VtIntArray{0, 1});
  parted = sync();
  Check(triangles(parted, subset_key) == 4 && triangles(parted, "/Split") == 0,
      "a subset that took every face left the mesh's own part:" + parts(parted));
  right_faces.Set(VtIntArray{1});
  parted = sync();
  Check(triangles(parted, subset_key) == 2 && triangles(parted, "/Split") == 2,
      "a subset that gave a face back did not restore the mesh's own part:" + parts(parted));
  // Hydra hands an invisible mesh's topology over without its subsets, so the
  // parts merge while nothing shows them.
  UsdGeomImageable(split).MakeInvisible();
  parted = sync();
  for (const auto& [key, mesh] : parted.scene->meshes) {
    Check(!key.starts_with("/Split") || !mesh.instance.visible,
        "an invisible mesh left a visible part:" + parts(parted));
  }
  UsdGeomImageable(split).MakeVisible();
  parted = sync();
  Check(triangles(parted, "/Split") == 2 && triangles(parted, subset_key) == 2 &&
            parted.scene->meshes.at("/Split").instance.visible &&
            parted.scene->meshes.at(subset_key).instance.visible &&
            binding(parted, subset_key.c_str()) == "/Looks/Specular",
      "showing the mesh did not restore its parts:" + parts(parted));
  stage->RemovePrim(SdfPath("/Split/Right"));
  parted = sync();
  Check(triangles(parted, "/Split") == 4 && !parted.scene->meshes.contains(subset_key),
      "removing a subset left its part");
  stage->RemovePrim(SdfPath("/Split"));
  parted = sync();
  Check(!parted.scene->meshes.contains("/Split"), "removing the mesh left its part");
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
