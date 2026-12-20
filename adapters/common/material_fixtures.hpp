// SPDX-License-Identifier: Apache-2.0
// The UsdPreviewSurface material fixtures (LOTUS-MATERIAL-01) as Lotus
// scenes: what the Hydra adapter extracts from the committed USD files in
// validation/materials/, which scripts/material_fixtures.py writes. The
// headless check renders these against the committed reference images, and
// the Hydra fixture test requires the USD files to extract to them.
#pragma once

#include <lotus/render_world.hpp>

#include <cstdint>
#include <span>
#include <string_view>

namespace LotusHeadless {

// Replaces the world's camera and scene with material-basics-v1: a 4x4 grid
// of unit spheres scaled to 0.4 in front of a grey displayColor backdrop,
// under a constant dome and a rect key light. Rows from the top: base
// colours, dielectric roughness 0 to 1, metal roughness 0 to 1, then
// partial metallic, a metallic-workflow ior and the specular workflow.
// Each material holds what the translator makes of its authored inputs,
// clamped and ignored values included. Every camera ray hits the backdrop
// or a ball.
void SetMaterialBasics(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-textures-v1: a 5x5
// grid of textured cards under material-basics-v1's camera, lights and
// backdrop. Rows from the top: wrap modes; colour spaces and channel counts;
// scalar channels, scale and bias, and lookups without an image;
// texture-coordinate sources; then connections the translator does not
// read, which take their defaults, and a minified checker; its UsdTransform2d
// card is translated. Texture keys name
// files relative to validation/materials/, where the translator names their
// resolved paths; an unresolved file keeps its authored path.
void SetMaterialTextures(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-normals-v1: a 5x5 grid
// of coarse spheres and cards under material-basics-v1's camera, lights and
// backdrop. Rows from the top: authored mesh-normal interpolations; meshes
// without usable normals (computed for catmullClark, geometric for bilinear)
// and inward normals; normal-map encodings and a constant tangent normal;
// tangent frames under mirrored, rotated, mirrored-transform and stretched
// mappings and an absent texture-coordinate set; then normal maps on spheres
// with lat-long coordinates. Computed normals are Storm's, in float.
void SetMaterialNormals(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-emission-v1: a 5x5 grid
// of cards and coarse spheres under material-basics-v1's camera, lights and
// backdrop. Rows from the top: constant emission, clamped and non-finite
// values included; an emissive metal, a back-facing card, mirrored and
// stretched transforms and a sphere; 8-bit emission maps; a missing image's
// fallback, an inverted lookup and an HDR image under three colour spaces;
// then a tilted card, a textured sphere, a map shared with the base colour,
// an unlit material and a card whose GeomSubset binds its right face.
void SetMaterialEmission(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-alpha-v1: a 5x5 grid of
// cards and a coarse sphere under material-basics-v1's camera, lights and
// backdrop. Rows from the top: constant coverage, clamped values and an
// unread opacityMode included; constant thresholds, non-finite values and a
// texture-driven threshold the translator does not read; masks from alpha,
// grey-alpha, one-channel and alpha-less images; stochastic, inverted,
// black-bordered, missing and minified masks; then stacked layers, a masked
// sphere, masked and half-covered emitters and an unbound card whose
// displayOpacity is its coverage.
void SetMaterialAlpha(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-mtlx-v1: a 5x5 grid of
// coarse spheres and cards under material-basics-v1's camera, lights and
// backdrop, every material a MaterialX Standard Surface. Rows from the top:
// constants on spheres (defaults, base weight, metal, ior, specular 0);
// emission, grey opacity, clamped values, coat, sheen, unsupported subsurface and a material
// whose MaterialX surface wins over its UsdPreviewSurface; sRGB and raw
// images, a weighted image, extracted channels and a converted emission map;
// periodic, clamp, mirror and constant address modes and a named coordinate
// set; then normal maps, an identity tiled image, an image without a file
// and a graph the translator does not fold.
void SetMaterialMtlx(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-transmission-v1: three
// rows of coarse spheres and cards under material-basics-v1's camera, lights
// and backdrop, every material a MaterialX Standard Surface that transmits
// (docs/design/TRANSMISSION.md). Rows from the top: solid spheres, smooth,
// rough, tinted, index-matched and partly transmitting; thin-walled cards,
// smooth, rough, tinted, index-matched and of a high index; then a mirrored
// solid sphere, a transmission depth that leaves the light untinted,
// specular 0 refracting with its index, ignored scattering and dispersion,
// and a graph-driven transmission that reads a ramp.
void SetMaterialTransmission(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-transforms-v1: three
// rows of cards under material-basics-v1's camera, lights and backdrop, every
// lookup behind a UsdTransform2d. Rows from the top: scale, rotation,
// translation, all three and a negative scale; normal maps turned and tiled,
// two inputs under different transforms, a chain and an emission map; then
// constant coordinates, a reader's fallback, coverage, the identity and a
// connected parameter, which is not translated.
void SetMaterialTransforms(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-subsets-v1: three rows
// of two-quad cards and a coarse sphere under material-basics-v1's camera,
// lights and backdrop, whose GeomSubsets bind faces to materials. Each bound
// subset is a scene mesh of its own, keyed by the mesh's path and the
// subset's name. Rows from the top: part and all of a card, an unbound rest
// lit by its displayColor, a subset without a binding, which stays with the
// mesh, and one of another family, which UsdImaging binds; subsets with their own texture-coordinate set, emission and
// coverage, overlapping ones and an index out of range; then a split sphere
// keeping its normals, a hole, two subsets sharing a material, a colour set
// and a mirrored transform.
void SetMaterialSubsets(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-primvars-v1: three rows
// of cards under material-basics-v1's camera, lights and backdrop. Rows from
// the top: a UsdPrimvarReader_float3 on diffuseColor over each interpolation;
// a reader of constant displayColor, a reader's fallback, clamped values, a
// reader on emission, which is not translated, and an unbound card's vertex
// displayColor; then unbound cards with uniform and indexed displayColor,
// constant displayOpacity with and without a colour, and a vertex
// displayOpacity, which is not read.
void SetMaterialPrimvars(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-graphs-v1: a 5x5 grid
// of cards under material-basics-v1's camera, lights and backdrop, every
// material a MaterialX Standard Surface behind a node graph
// (docs/design/MATERIALX_TRANSLATION.md section 7). Rows from the top: an
// sRGB constant and the same colour authored linear, sRGB and raw images and
// separated channels; ND_gltf_colorimage with a colour, the same half-bright
// image by a product, a mix and the base weight, and a sum; a tiled image,
// ND_place2d in both operation orders, a rotated ND_gltf_image and
// arithmetic on coordinates; the same normal map through ND_gltf_normalmap
// and ND_normalmap, an inversion, recombined channels and a clamp that
// changes nothing; then an unconnected mix weight, an image without a file,
// folded constants, a colour-4 image's alpha and two lookups under one node,
// which keep the input's default.
void SetMaterialGraphs(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-gltf-v1: a 5x5 grid
// of coarse spheres and cards under material-basics-v1's camera, lights and
// backdrop, every material MaterialX's glTF PBR (docs/design/GLTF_PBR.md
// section 8.3). Rows from the top: the definition's defaults, dielectrics
// and metals on spheres; a base colour image as usd-gltf-plugins authors
// it, its factor by a product and by ND_gltf_colorimage, a packed
// metallic-roughness image and a rotated one; the same normal map through
// ND_gltf_normalmap and ND_normalmap, on a metal sphere, and constant and
// mapped emission with a strength; OPAQUE over an alpha it does not read,
// MASK from an image's alpha and at cutoffs of 0 and above 1, and BLEND;
// then an unlit material and a thin film, a thickness, anisotropy and a
// vertex colour, none of which the model represents.
void SetMaterialGltf(Lotus::RenderWorld& world);

// Replaces the world's camera and scene with material-gltf-extensions-v1:
// the same grid and studio, every material MaterialX's glTF PBR with its
// extensions (docs/design/GLTF_PBR_EXTENSIONS.md section 7.4). Rows from the
// top: the dielectric's reflection by its index, weight and colour; thin
// transmission on cards, smooth, rough, tinted, partial and from an image;
// clearcoat over a dielectric and a metal, rough, over a normal-mapped base
// and with a normal map of its own; sheen, white, coloured, rough, from
// images and under a coat; then every extension together, textured weights,
// and a thickness, a thin film and anisotropy, which the model does not
// represent.
void SetMaterialGltfExtensions(Lotus::RenderWorld& world);

// STANDARD_SURFACE section 7.4 and its coat/sheen negative control.
// Register together with the Hydra reader and the reference images.
void SetMaterialStandardSurface(Lotus::RenderWorld& world);

// OpenPBR layer comparisons and textured cards for Hydra mirror parity.
void SetMaterialOpenPbr(Lotus::RenderWorld& world);
void ExchangeStandardColors(Lotus::RenderWorld& world);

struct MaterialFixture {
  // Its USD file's and reference images' file name stem.
  std::string_view id;
  // Its default prim, whose child Camera sees it.
  std::string_view root;
  // The reference images' size, in pixels, square.
  std::uint32_t size;
  void (*set)(Lotus::RenderWorld&);
  // The comparison's negative control: a plausible defect, which the metric
  // must reject at 256 spp, and its edit of the mirror.
  std::string_view control;
  void (*apply_control)(Lotus::RenderWorld&);
  // Optionally, an independent way to author the same image, as the same edit
  // of the mirror: the metric must accept it.
  std::string_view equivalent = {};
  void (*apply_equivalent)(Lotus::RenderWorld&) = nullptr;
};

// Every committed fixture, in the audit order.
std::span<const MaterialFixture> MaterialFixtures();

} // namespace LotusHeadless
