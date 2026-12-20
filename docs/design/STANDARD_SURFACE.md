---
status: accepted
owner: hydra-lotus
---

# Standard Surface

> Status: **accepted**, 2026-11-17, as written. This is
> LOTUS-MATERIALX-07's contract, written before any code: MaterialX's
> Standard Surface as a shading model of its own, with
> [its principal lobes and its own composition](MATERIALX_SHADING_MODELS.md#phase-b--standard-surface),
> from the Hydra network to the image. It replaces the
> [subset flattened into `UsdPreviewSurface`](../reference/SCENE.md#materialx-standard-surface),
> as [IR v2 §7](MATERIAL_IR_V2.md#7-host-side-consumers) scheduled, and it
> settles the Standard Surface half of the
> [shading-model contract](MATERIALX_SHADING_MODELS.md#10-decisions-for-the-design-review)'s
> feature boundary (§10.5). It is the first composed closure that refracts
> into a solid, so it also decides how a reflecting and a transmitting lobe
> share one interface. The
> [scene reference](../reference/SCENE.md#materials-and-environment) owns
> the implemented behaviour. "Today" below describes `main` after
> LOTUS-MATERIALX-06.

## 1. Scope

`ND_standard_surface_surfaceshader` 1.0.1: its IR parameters, GPU record
and slots, its closure with the lobes it adds, emission under a coat, its
translation and diagnostics, its fixture, the three existing fixtures that
author it, and its tests.

Not in this document: anisotropy of the specular lobe and of the coat
(§10.1); subsurface, thin film, and the transmitting medium's depth,
scattering and dispersion, which stay diagnosed (§5.2); and mixed-model
performance, which LOTUS-MATERIALX-10 measures.

## 2. Today

- `ShadingModel::StandardSurface` and an empty `StandardSurface` structure
  are reserved in [`material.hpp`](../../include/lotus/material.hpp). The
  render world and the GPU scene reject a material that has the tag.
- The translator's `StandardSurfaceReader` writes a `PreviewSurface`:
  `base` × `base_color`, `emission` × `emission_color`, `metalness`,
  `specular_roughness`, a constant `specular_IOR`, a constant
  `transmission` with its colour and `thin_walled`, a constant grey
  `opacity` and a normal map. `specular` is read at 0 and 1 only;
  `specular_color`, `coat`, `sheen`, `diffuse_roughness`,
  `specular_anisotropy`, `subsurface` and `thin_film_thickness` raise
  `UnrepresentedInput`.
- Such a material is shaded by the preview closure: a Schlick dielectric
  over Lambert with the symmetric `(1 − F(wo))(1 − F(wi))`, an
  uncompensated metal, and the
  [transmission contract](TRANSMISSION.md)'s exact dielectric interface for
  the transmitted share.
- Three committed fixtures author Standard Surface:
  `material-mtlx-v1`, `material-graphs-v1` and `material-transmission-v1`.
  Their mirrors hold `PreviewSurface` materials.
- The composed closure has four lobes: `Lambert`, `GgxSchlick`,
  `GgxDielectric` and `Sheen`. The scene passes compile the dielectric's
  rough reflection only; its refraction, thin wall and delta paths and the
  attenuation stay behind `LOTUS_COMPOSED_FULL`, which the CPU probe turns
  on ([extensions §11.3](GLTF_PBR_EXTENSIONS.md#11-changes-found-in-implementation)).
- The GPU material record is 144 bytes with 14 texture slots, and the
  stored reservoir surface 160 bytes with 22 floats for a composed closure.
- Emission is a radiance, the same in every direction.

## 3. What the node definition defines

The pinned definition's graph, with anisotropy, subsurface and thin film
at 0:

```text
c       = coat_affect_roughness · coat · coat_roughness
alpha   = clamp(mix(specular_roughness, 1, c)², ε, 1)
alpha_t = clamp(mix(clamp(specular_roughness + transmission_extra_roughness), 1, c)², ε, 1)
gamma   = 1 + clamp(coat) · coat_affect_color

diffuse = oren_nayar_diffuse(weight = base, color = max(base_color, 0)^gamma,
                             roughness = diffuse_roughness)
sheen   = layer(top  = sheen_bsdf(weight = sheen, color = sheen_color,
                                  roughness = sheen_roughness),
                base = diffuse)
inner   = mix(bg = sheen,
              fg = dielectric_bsdf(T, tint = transmission_color,
                                   ior = specular_IOR, alpha_t),
              mix = transmission)
spec    = layer(top  = dielectric_bsdf(R, weight = specular,
                                       tint = specular_color,
                                       ior = specular_IOR, alpha),
                base = inner)
metal   = conductor_bsdf(artistic_ior(reflectivity = base · base_color,
                                      edge_color   = specular · specular_color),
                         alpha)
base    = mix(bg = spec, fg = metal, mix = metalness)
bsdf    = layer(top  = dielectric_bsdf(R, weight = coat, ior = coat_IOR,
                                       alpha = coat_roughness²,
                                       normal = coat_normal),
                base = base · mix(1, coat_color, coat))

E       = emission · emission_color
edf     = mix(bg = E,
              fg = E · coat_color · (1 − F0(coat_IOR)) · (1 − (1 − cos θ)⁵),
              mix = coat)
opacity = luminance(opacity)
```

Where it differs from glTF PBR's graph, which is why the two models share
lobes and not a closure:

- **The sheen lies under the specular reflection**, over the diffuse lobe
  alone, and has a weight apart from its colour. Its roughness is the
  lobe's, not its square.
- **The dielectric reflection is `dielectric_bsdf`**, with the exact
  Fresnel term at `specular_IOR`, a weight and a tint, not a Schlick lobe.
- **The metal is `conductor_bsdf`** with a complex index from
  `artistic_ior` (Gulbrandsen, "Artist Friendly Metallic Fresnel", 2014):
  `base · base_color` at normal incidence, and `specular · specular_color`
  toward the grazing edge.
- **Transmission refracts** into a medium of `specular_IOR`, with a
  roughness of its own, unless `thin_walled`.
- **The coat has an index and a colour**, roughens and saturates what lies
  below it on request, and **dims and tints emission** by a factor that
  depends on the view direction.
- **The diffuse lobe is rough**: Oren–Nayar's qualitative model, since the
  graph leaves `energy_compensation` at its default.
- **Opacity is a colour** read as its luminance, with the `luminance`
  node's default coefficients, ACEScg's (0.2722, 0.6741, 0.0537).

`coat_normal` defaults to the geometry's normal, not to `normal`, as glTF
PBR's does. `ε` is MaterialX's 10⁻⁸.

## 4. IR parameters

```cpp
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
};
```

The defaults are the definition's at version 1.0.1, so a default
`StandardSurface` is a 0.8 grey dielectric of roughness 0.2.

| Field | Range | Meaning |
| --- | --- | --- |
| `base`, `base_color` | [0, 1], each in [0, 1] | the diffuse lobe's weight and colour; their product is the metal's reflectance at normal incidence |
| `diffuse_roughness` | [0, 1] | Oren–Nayar's roughness; 0 is Lambert |
| `metalness` | [0, 1] | the `mix` weight between the dielectric stack and the metal |
| `specular`, `specular_color` | [0, 1], each in [0, 1] | the dielectric reflection's weight and tint; their product is the metal's edge colour |
| `specular_roughness` | [0, 1] | the reflection lobes' roughness, before the coat's effect on it |
| `specular_ior` | finite, ≥ 1 | the dielectric's index against air, for reflection and refraction. A constant |
| `transmission`, `transmission_color` | [0, 1], each in [0, 1] | the share of what the specular reflection leaves that refracts instead of scattering under the sheen, and its tint at each crossing |
| `transmission_extra_roughness` | [−1, 1] | added to `specular_roughness` for the refraction; the sum is clamped to [0, 1]. A constant |
| `thin_walled` | boolean | the surface is a thin wall enclosing no medium ([transmission §3](TRANSMISSION.md#3-sides-of-the-interface)) |
| `sheen`, `sheen_color`, `sheen_roughness` | [0, 1], each in [0, 1], [0, 1] | the sheen's weight, colour and roughness |
| `coat`, `coat_color`, `coat_roughness` | [0, 1], each in [0, 1], [0, 1] | the coat's weight, the tint it gives everything below it at full weight, and its roughness |
| `coat_ior` | finite, ≥ 1 | the coat's index. A constant |
| `coat_normal_texture` | — | a tangent-space lookup for the coat's normal, as glTF PBR's |
| `coat_affect_color`, `coat_affect_roughness` | [0, 1] | how far the coat saturates the diffuse colour and roughens the lobes below. Constants |
| `emission`, `emission_color` | finite, ≥ 0 | emitted radiance without a coat, from both sides |

`normal` and `opacity` are `MaterialGeometry`'s, as
[IR v2 §4.1](MATERIAL_IR_V2.md#41-tagged-models) decided. `base` and
`base_color`, and `emission` and `emission_color`, stay two inputs each, as
glTF PBR's `emissive_strength` stayed apart
([core §4](GLTF_PBR.md#4-ir-parameters)): the mirror and the readback hold
the definition's terms, and each may have a lookup, which the flattened
subset could not represent. `base_color_primvar` drives no Standard Surface
input.

**Texture slots.** `base` 2, `base_color` 3, `diffuse_roughness` 4,
`metalness` 5, `specular` 6, `specular_color` 7, `specular_roughness` 8,
`transmission` 9, `transmission_color` 10, `sheen` 11, `sheen_color` 12,
`sheen_roughness` 13, `coat` 14, `coat_color` 15, `coat_roughness` 16,
`coat_normal` 17, `emission` 18, `emission_color` 19.
`kMaterialTextureInputs` grows from 14 to 20.

**GPU record.** The model's constants are 34 floats, with `thin_walled` a
flag in the header as `UsdPreviewSurface`'s is. The record's stride grows
from 144 to 192 bytes
([IR v2 §5.1](MATERIAL_IR_V2.md#51-one-fixed-stride-record)), inside the
256 bytes budgeted for OpenPBR; a record of another model gains 48 zero
bytes. The two indices' reflectances at normal incidence are computed on
the host in double precision, as
[extensions §11.5](GLTF_PBR_EXTENSIONS.md#11-changes-found-in-implementation)
found necessary, and fill the last two words.

**Validation and the light table.** `ValidateMaterial` checks the ranges
above. `EmissionEstimate` is the product of the two inputs' estimates and
ignores the coat, an overestimate
[IR v2 §7](MATERIAL_IR_V2.md#7-host-side-consumers) allows.

## 5. Translation

The reader follows the [translation contract](MATERIALX_TRANSLATION.md)
and names all 42 inputs of the definition. It writes a `StandardSurface`;
nothing of a Standard Surface network reaches `PreviewSurface` any more.

### 5.1 Translated inputs

| IR field | Input | Rule |
| --- | --- | --- |
| `base`, `metalness`, `specular`, `specular_roughness`, `diffuse_roughness`, `transmission`, `sheen`, `sheen_roughness`, `coat`, `coat_roughness` | the same | clamped to [0, 1] |
| `base_color`, `specular_color`, `transmission_color`, `sheen_color`, `coat_color` | the same | each component clamped to [0, 1] |
| `emission`, `emission_color` | the same | clamped to be non-negative |
| `specular_ior`, `coat_ior` | `specular_IOR`, `coat_IOR` | a constant, clamped to at least 1; a connection is `UnrepresentedInput` and the index stays 1.5 |
| `transmission_extra_roughness` | the same | a constant clamped to [−1, 1]; a connection is `UnrepresentedInput` |
| `coat_affect_color`, `coat_affect_roughness` | the same | a constant clamped to [0, 1]; a connection is `UnrepresentedInput` |
| `thin_walled` | `thin_walled` | as authored; a connection is `UnsupportedGraph`, as today |
| `coat_normal_texture` | `coat_normal` | an `ND_normalmap` of an image; an authored constant, which is in world space, is `UnrepresentedInput` |
| `geometry.normal`, `normal_texture` | `normal` | as today |
| `geometry.opacity` | `opacity` | a constant colour's luminance by §3's coefficients, clamped to [0, 1]. A grey is itself; a coloured one no longer raises `Substituted`, since the luminance is the definition's own reading |

A lobe's other inputs are read only while its weight is not a constant 0:
the sheen's colour and roughness, the coat's colour, roughness, index,
normal and two effects, the transmission's colour and extra roughness, and
`emission_color`.

`base` and `base_color` are two inputs, so a lookup on each translates,
and so does a scalar lookup under a colour; the product rule and its
`UnsupportedGraph` case go.

### 5.2 Every other input

| Inputs | Outcome |
| --- | --- |
| `specular_anisotropy`, `coat_anisotropy` other than 0 or a lookup | `UnrepresentedInput`: the lobes are isotropic (§10.1) |
| `specular_rotation`, `coat_rotation`, `tangent` | Without effect while both anisotropies are 0 |
| `subsurface` other than 0 or a lookup | `UnrepresentedInput`: the share stays diffuse, under a solid as under a thin wall |
| `subsurface_color`, `subsurface_radius`, `subsurface_scale`, `subsurface_anisotropy` | Without effect while `subsurface` is 0; its diagnostic stands for them otherwise |
| `thin_film_thickness` other than 0 or a lookup | `UnrepresentedInput`; `thin_film_IOR` does nothing without it |
| Under a transmission: `transmission_depth` above 0, under which the colour is absorption at that depth and translates to white; `transmission_scatter`, `transmission_scatter_anisotropy`, `transmission_dispersion` | `UnrepresentedInput`, as today |
| A lookup on `opacity` | `UnrepresentedInput`; the surface is opaque |
| A parameter or connection the definition does not name | `UnknownInput` |

Two of today's diagnostics go because the model now represents what they
excused: a `specular` between 0 and 1 or a tinted `specular_color`, and
`specular` 0 beside a transmission, which now refracts by `specular_IOR`
and reflects nothing (§6.3).

## 6. The closure

### 6.1 Construction

A new module, `bsdf/standard_surface.slang`, builds §3's stack for the
hit's `wo`, with `N` the base shading normal, `Nc` the coat's and `eta`
the interface's relative index from `wo`'s side (§6.4):

```text
k0 = Add(GgxDielectric(R, coat_ior, coat_alpha, Nc, compensate)); Scale(coat)
k1 = Add(GgxDielectric(R, eta, alpha, N, compensate, tint specular_color,
                       thin_walled)); Scale(specular)
k2 = Add(Sheen(sheen_color, sheen_roughness, N)); Scale(sheen)
k3 = Add(OrenNayar(base · base_color^gamma, diffuse_roughness, N))
     Layer(top = [k2, k3), base = [k3, k4))
k4 = Add(Refraction(eta, alpha_t, N, tint transmission_color, thin_walled))
     Mix(bg = [k2, k4), fg = [k4, k5), transmission)
     Layer(top = [k1, k2), base = [k2, k5))
k5 = Add(GgxConductor(n, k, alpha, N, compensate))
     Mix(bg = [k1, k5), fg = [k5, k6), metalness)
     Scale([k1, k6), mix(1, coat_color, coat))
     Layer(top = [k0, k1), base = [k1, k6))
     Finalize
```

Six lobes at most, so `kMaxLobes` stays 6. A lobe whose weight is 0 at the
hit is not added.

- **The alpha floor** is `kMinAlpha` for every reflecting GGX lobe, the
  coat included, as in glTF PBR
  ([extensions §6.1](GLTF_PBR_EXTENSIONS.md#61-construction)): the
  specular reflection of a smooth glass is a near-mirror that next event
  estimation sees. The refraction is the one lobe that becomes a delta
  (§6.3).
- **Compensation is on** for the coat, the specular reflection and the
  metal ([layered BSDFs §4.2](LAYERED_BSDF.md#42-multiple-scattering)).
- **The specular tint is left out of the layer's factor**, as
  [layered BSDFs §11.3](LAYERED_BSDF.md#11-changes-found-in-implementation)
  and [extensions §6.3](GLTF_PBR_EXTENSIONS.md#63-a-coloured-top-dims-the-base-by-its-largest-channel)
  have it for a tinted dielectric: the base is dimmed by
  `specular · E_R(wo)`, a scalar, whatever `specular_color` is.
- **The sheen dims the diffuse lobe alone**, by `sheen · Esheen(wo)`, and
  is normalized where the fit's albedo exceeds 1
  ([extensions §11.1](GLTF_PBR_EXTENSIONS.md#11-changes-found-in-implementation)).
  Its roughness is `sheen_roughness`, floored at 0.005.
- **`coat_color` scales the weights** of everything under the coat, by
  `mix(1, coat_color, coat)`. It is MaterialX's `multiply`, not the
  path-length attenuation of
  [layered BSDFs §5.4](LAYERED_BSDF.md#54-attenuation), which stays
  OpenPBR's.
- **`coat_affect_color` and `coat_affect_roughness`** change the inputs
  before any lobe is built: `gamma`, `alpha` and `alpha_t` are §3's.

### 6.2 The lobes this model adds

**Oren–Nayar.** The `Lambert` lobe gains a roughness `σ`, the qualitative
model the definition's default selects:

```text
f · cos θi = color · cos θi / π · (A + B · max(s, 0) / max(cos θi, cos θo))
s = wi · wo − cos θi · cos θo
A = 1 − 0.5 σ² / (σ² + 0.33)        B = 0.45 σ² / (σ² + 0.09)
```

It is reciprocal, sampled by the cosine as Lambert is, and at `σ = 0` is
Lambert's code path exactly, so no glTF PBR image changes. It has no
albedo table: no layer of this model reads a diffuse lobe's albedo, and
its selection estimate is `color · A`.

**`GgxConductor`.** `GgxSchlick`'s lobe with the exact unpolarized
conductor Fresnel term in place of Schlick's, per channel, from

```text
r     = clamp(base · base_color, 0, 0.99)     g = specular · specular_color
n     = g · (1 − r) / (1 + r) + (1 − g) · (1 + √r) / (1 − √r)
k²    = max(((n + 1)² r − (n − 1)²) / (1 − r), 0)
```

Its reflectance at normal incidence is `r` by construction, so its
compensation is the layered contract's with `F0 = r`. It needs no table
either: nothing is layered over a metal but the coat, whose factor is the
coat's own albedo, and its selection estimate is `GgxSchlick`'s with
`f0 = r` and `f90 = g`.

The definition's clamp at 0.99 means a white Standard Surface metal
reflects at most 0.99 at normal incidence. The furnace tests state it
(§7.2).

**`Refraction`.** `GgxDielectric` in `T` mode without a Fresnel term of
its own (§6.3): Walter's rough refraction with `1 − F` replaced by 1, a
thin wall's mirrored lobe likewise, and, below the alpha floor or at
index 1, the delta of the
[transmission contract](TRANSMISSION.md#4-the-dielectric-lobe) with weight
`tint / η²`, or `tint` straight through a thin wall.

### 6.3 One interface, by the layer's rule

The graph layers the reflecting `dielectric_bsdf` over a `mix` that holds
the transmitting one. Both describe one interface, and MaterialX's
`dielectric_bsdf` in `T` mode carries its own `1 − F`. Read literally,
light would pay for the reflection twice: `1 − E_R(wo)` at the layer and
`1 − F` in the lobe, the loss
[extensions §6.2](GLTF_PBR_EXTENSIONS.md#62-transmission-is-thin) rejected
for glTF PBR.

**Decision.** The layer's factor is the interface's split. The
transmitting lobe has no Fresnel term, and its weight is
`transmission · (1 − specular · E_R(wo))`.

- **A smooth interface is exact.** Where `alpha` is at the floor,
  `E_R(wo)` is the Fresnel reflectance at `wo`, computed, not looked up
  ([layered BSDFs §4.1](LAYERED_BSDF.md#41-albedo-scaling-on-the-outgoing-direction)),
  on entering, on leaving and beyond the critical angle, and for a thin
  wall `2R / (1 + R)`. A smooth solid and a smooth thin wall reflect and
  transmit `R + T = 1` before tinting, as today.
- **The energy bound holds** at every `specular`, `specular_color`,
  roughness and extra roughness, because the refraction's albedo is at
  most 1 and its weight is what the reflection left.
- **`specular` below 1 transmits the rest.** At `specular` 0 nothing
  reflects and everything refracts by `specular_IOR`: today's remaining
  reflection and its warning go.
- **A rough refraction loses energy** where a microfacet would reflect
  totally: a ray leaving a rough solid finds no refracted direction there,
  and the share is absorbed. The refraction is not compensated
  ([layered BSDFs §4.2](LAYERED_BSDF.md#42-multiple-scattering)). The
  tests bound the loss per roughness and index (§7.2), and the report
  compares it with the preview closure's interface on the committed
  fixture. A table of the transmitted albedo is the remedy if a fixture
  shows the loss; it is not built on a guess.
- **Beyond the critical angle** a `specular` below 1 reflects that share
  of the light and the rest is absorbed. The combination has no physical
  reading.

Rejected: **the transmitting lobe with its own `1 − specular · F(wo·h)`
and no layer factor.** It is the preview closure's interface, exact per
microfacet when both lobes share a roughness. With
`transmission_extra_roughness` the two lobes have different roughnesses,
and their sum exceeds 1 toward grazing views; and a reflection lobe shared
between the transmitted and the diffuse share cannot be one lobe with the
refraction, so the stack would need seven.

The preview closure keeps its own interface for `UsdPreviewSurface`.

### 6.4 Sides and thin walls

The interface is the transmission contract's
([§3](TRANSMISSION.md#3-sides-of-the-interface)): the geometric winding
normal decides whether `wo` is outside, and `eta` is `specular_ior` on
entering and its inverse on leaving. A solid must be closed and wound
outwards. `thin_walled` uses `specular_ior` on both sides, the reflection
`2R / (1 + R)` and the refraction mirrored or straight through.

The direct-light and shadow rules are unchanged
([transmission §6](TRANSMISSION.md#6-direct-light-and-mis),
[§7](TRANSMISSION.md#7-shadow-rays-and-the-light-table)): next event
estimation asks for the reflection side, light a transmitted or delta
direction finds is added unweighted, and shadow rays treat the surface as
opaque.

Inside a rough transmitting solid, the reflection selection estimate
uses the peak compensated specular colour to cover microfacets in total
internal reflection. This affects the sampling density only. Inside a
transmitting solid of index above 1 the path continues with probability
`min(max throughput component, 1)` after the third bounce. The normal
depth limit still applies. See the [path measurements](../reports/2026-12-20-standard-surface-hydra.md#sampling-inside-rough-glass).

The relative index `eta` identifies the side. The shading frame is turned toward `wo`, and
the whole stack is built about it from inside a solid as from outside, as
the preview closure's lobes are: a `transmission` below 1 leaves a share
that scatters on whichever side the path arrives from.

The albedo table's leaving sheet, read for the reflection from inside, is
the one [layered BSDFs §11.2](LAYERED_BSDF.md#11-changes-found-in-implementation)
left to the model that reads it: its error reaches `1.2e-2` just inside
the critical angle at small alpha. Below the alpha floor the albedo is
computed (§6.3). Above it, the tests hold the closure to that bound, and
the report says where a rendered solid shows it.

An index above 3 reads the table at 3, and one between 1 and 1.01 at
1.01, as the table clamps today. Index 1 itself removes the interface: no
reflection, and the refraction a delta straight through.

### 6.5 Emission under the coat

Standard Surface's emission is the first that depends on the direction it
leaves in. With `μ` the cosine between the direction toward the viewer or
the lit point and the surface's normal on that side:

```text
L(μ) = emission · emission_color ·
       (1 − coat + coat · coat_color · (1 − F0(coat_IOR)) · (1 − (1 − μ)⁵))
```

- The scene pass applies the factor wherever it adds a hit's emission: at
  a hit a path arrives at, with the path's direction, and in next event
  estimation on an emissive triangle, with the direction to the shaded
  point. Both integrators share that code.
- The normal is the mesh's shading normal at the emitter, turned to the
  side the light leaves from; emission stays two-sided.
- The light table keeps the uncoated estimate (§4), which only proportions
  sampling.
- A model without the factor passes 1, by a branch on the model, so every
  other emitter's arithmetic is unchanged, the single
  `radiance + throughput · emission` included.

### 6.6 What the scene passes compile

This model needs what the scene passes have left out: the dielectric's
refraction, its thin wall and its delta paths. `LOTUS_COMPOSED_FULL` then
guards attenuation alone, which still nothing builds.

**Measurement.** The report records, before and after: the SPIR-V size of
`path_trace` and `wavefront`; renderer creation time with and without
validation, which [extensions §11.6](GLTF_PBR_EXTENSIONS.md#11-changes-found-in-implementation)
left unmeasured; and GPU time on the fixed benchmarks under both
integrators.

**Fallback rule.** [Extensions §6.6](GLTF_PBR_EXTENSIONS.md#66-what-the-scene-passes-compile)'s
stands, measured against `main` before this task: if renderer creation
grows by more than half, the scene passes build this model's closure from
fixed-position lobes, and `lotus-bsdf-test` compares the two forms. A
fixed benchmark without a Standard Surface material that slows beyond its
own spread is a defect of this task.

### 6.7 The stored reservoir surface

The reflection side of this closure needs 33 floats, kept as terms and
carried with the hit, as
[extensions §11.4](GLTF_PBR_EXTENSIONS.md#11-changes-found-in-implementation)
found for glTF PBR:

| Part | Floats |
| --- | --- |
| Diffuse: weighted colour, roughness | 4 |
| Sheen: weighted and normalized colour, roughness, the factor it takes | 5 |
| Specular: weighted, compensated tint, relative index, alpha, the factor it takes | 6 |
| `transmission` | 1 |
| Metal: `n`, `k`, `metalness`, `E1` | 8 |
| Coat: weight times compensation, the factor it takes, alpha, index, two components of its normal, the tint below it | 9 |

The record has 22 lanes for a composed closure, so it grows from 160 to
208 bytes: temporal reuse from 672 to 768 bytes a pixel with readback,
spatial from 832 to 928. `LoadClosure` reads no table, and the preview and
glTF PBR packings keep their lanes and arithmetic.

The report records the reservoir memory before and after. If
LOTUS-MATERIALX-10 measures it as unacceptable, the fallback is packing
the terms that lie in [0, 1] into 16 bits each, which holds this model in
160 bytes at the cost of the stored surface's exact round trip.

### 6.8 Surface summary

| Field | Value |
| --- | --- |
| `albedo` | `lerp(base · base_color^gamma, transmission_color, (1 − metalness) · transmission)`, the preview closure's rule |
| `specular_roughness` | the square root of §3's `alpha`: `specular_roughness` after the coat's effect |
| `specular_share` | `metalness + (1 − metalness) · specular · F0(specular_IOR)` |
| Debug AOVs | `base · base_color`, `specular_roughness`, `metalness` |

## 7. Tests

### 7.1 The lobes, on the CPU

`lotus-bsdf-test` gains each new lobe alone, with
[BSDF API §7.3](BSDF_API.md#73-assertions)'s assertions:

- **Oren–Nayar** at roughness 0, 0.3, 0.6 and 1: reciprocity, an albedo
  of at most 1, and at 0 the Lambert lobe's values bit for bit.
- **`GgxConductor`** over reflectivities and edge colours white, grey and
  saturated, and roughness 0 to 1: reciprocity uncompensated, an albedo of
  at most 1 compensated, a normal-incidence reflectance of `r`, and its
  value against the conductor Fresnel formula in double precision.
- **`Refraction`**, solid on both sides and thin: the radiance-mode
  relation of [layered BSDFs §7](LAYERED_BSDF.md#7-tests), an albedo of at
  most 1, and its measured albedo per roughness and index, which is §6.3's
  loss.

### 7.2 The closure, on the CPU

The Standard Surface closure, built by the shader's builder through the
probe, over: `base` 0.5 and 1; base colours white, grey and saturated;
`diffuse_roughness` 0 and 1; `metalness` 0, 0.5 and 1; `specular` 0, 0.5
and 1 with white and saturated tints; roughness 0, 0.1, 0.3, 0.6 and 1;
index 1, 1.33, 1.5 and 2.4; `transmission` 0, 0.5 and 1, solid from both
sides and thin, with extra roughness −0.2, 0 and 0.3; `sheen` 0.5 and 1 at
roughness 0.1, 0.3 and 1; `coat` 0.5 and 1 at coat roughness 0, 0.3 and 1,
index 1.3 and 1.8, white and tinted, tilted 0°, 15° and 45°, with both
effects at 0 and 1.

1. **BSDF API §7.3's assertions**, with the mixture ratio required, delta
   refraction included.
2. **White furnace.** Albedo 1 within the table tolerance for a white
   dielectric — `base` 1, white colours — at every `specular`, sheen,
   coat and roughness, and for a smooth transmitting one from both sides.
   A white metal is held to `1 − 0.01` and to at most 1.
3. **Energy bound.** No configuration's albedo exceeds 1 beyond the
   tolerance, extra roughness, tinted tops and tilted coats included. A
   rough transmitting configuration's loss stays under the bound §7.1
   measured.
4. **Definition oracle.** An independent double-precision evaluation of
   §3's graph, written from the node definition and the MaterialX
   specification's lobe formulas with §6.3's reading and its own
   quadratures for the albedos, equals the closure at random direction
   pairs on both hemispheres and from both sides.
5. **Stored surface.** `StoreClosure` then `LoadClosure` reproduces value
   and density on the reflection side, to rounding, with every layer
   present.
6. **Other models.** Every glTF PBR and preview configuration of today's
   test passes unchanged.

The run time on four cores is reported against today's 146 s.

### 7.3 Translation, without a device

In `lotus-renderer-hydra-material-graph` and
`lotus-renderer-hydra-material`: every row of §5 from a hand-built
network; an authored value on each of the 42 inputs yielding a
translation, a diagnostic or a stated absence of effect; `base` and
`base_color` each from a lookup; a coloured `opacity` as its luminance;
and `graph-stage-v1`'s round trip giving a `StandardSurface`.

### 7.4 The fixtures

**New: `material-standard-surface-v1`**, generated, mirrored and
referenced under both integrators as every material fixture.

| Row | Cards and spheres |
| --- | --- |
| Base | `diffuse_roughness` 0, 0.5 and 1; `base` from an image under a colour from another; metals with a white and a tinted edge |
| Specular | `specular` 0, 0.5 and 1; a saturated `specular_color`; index 1 and 2.4 |
| Coat | 0.5 and 1 over a rough dielectric and over a metal; a tinted coat; `coat_IOR` 1.8; a coat with its own normal map; `coat_affect_color` and `coat_affect_roughness` at 1 |
| Sheen | white and coloured over a dark diffuse at three roughnesses; sheen under a specular of 0 and of 1; sheen under a coat |
| Emission and transmission | an emitter under a clear and under a tinted coat, on a sphere, where the factor varies; `transmission` from an image; extra roughness 0.3 over a smooth reflection; `specular` 0 on a solid |
| Diagnosed | `subsurface` 1, `thin_film_thickness` 500, `specular_anisotropy` 0.8, `coat_anisotropy` 0.8 |

Its negative control exchanges `coat_color` and `sheen_color` on the card
that has both.

**Changed: the three fixtures that author Standard Surface.** Their USD
files stay as they are. Their mirrors hold `StandardSurface` materials,
and their references are rewritten, since the closure is another: an
exact, compensated dielectric by the layer's rule where the preview
closure has Schlick's with a symmetric factor.

| Fixture | What changes beside the closure |
| --- | --- |
| `material-mtlx-v1` | Lobes renders its `coat` 1 and `sheen` 0.5 and warns for `subsurface` alone; NoSpecular is `specular` 0, not index 1; Opacity and Clamped translate as §5 states |
| `material-graphs-v1` | Weighted is `base` 0.5 beside the palette lookup, no longer one scaled lookup, so Multiply, Mix and Weighted agree as images rather than as materials; the Hydra test compares Multiply with Mix as materials and Weighted with them by the reference metric |
| `material-transmission-v1` | NoSpecular reflects nothing and does not warn; the smooth cards keep their expectation and the rough ones differ by §6.3's loss |

Each fixture's negative control must still be rejected. The report shows
each rewritten reference against today's, card by card, in the old
reference's standard errors, so that a card expected to keep its
expectation — the smooth glass, the emitters, the masks — is seen to.

### 7.5 Rendered checks

- **Furnace.** `renderer.path.standard_surface_furnace`, as
  [`gltf_furnace`](../reference/SCENE.md#material-fixtures): white planes
  in a white environment under both integrators and both light samplings,
  for a dielectric at roughness 0.2 and 1, with a coat, with a sheen, a
  metal within its 0.99, and a thin-walled `transmission` 1.
- **Analytic transmission.** The smooth slabs, thin walls and solids of
  `renderer.material.transmission`, authored as Standard Surface, meet the
  same double-precision oracles and the same white furnace: the composed
  interface against the answers the preview closure's is held to.
- **Emission.** A coated emissive plane seen at three view cosines equals
  §6.5's factor times its radiance, and a diffuse plane it lights equals a
  double-precision quadrature of that emission, under both light
  samplings.

### 7.6 Regression

Every committed reference and fixture image that holds no Standard Surface
material is byte-identical, the ReSTIR evidence and the fixed benchmarks
included.

### 7.7 Assets, not a gate

The [asset gap survey](../reports/2026-10-29-asset-gap-survey.md)'s
Standard Surface assets, OpenChessSet and StandardShaderBall among them,
are translated again and the diagnostics counted by input, before and
after. It uses local assets, so it is reported and gates nothing.

## 8. Rejected alternatives in one place

| Alternative | Why not |
| --- | --- |
| Keeping the subset in `PreviewSurface` and adding lobes there | The uber material the shading-model contract avoids; [IR v2 §7](MATERIAL_IR_V2.md#7-host-side-consumers) scheduled the move here. |
| Reusing glTF PBR's closure with converted inputs | Its sheen lies over the specular lobe, its dielectric is Schlick's, its transmission is thin and its coat has neither index nor colour (§3); nothing converts one model's parameters into another's. |
| A Schlick metal with `f0 = base_color`, `f90 = specular_color` | Not the definition's Fresnel: the edge colour would act at 90° only, where `artistic_ior`'s acts across the grazing range (§6.2). |
| The refracting lobe's own `1 − F` under the layer | Pays for the reflection twice (§6.3). |
| The refracting lobe's own `1 − specular · F` without the layer | Exceeds 1 under extra roughness, and needs a seventh lobe (§6.3). |
| A delta specular reflection at roughness 0 | Next event estimation would not see the highlight (§6.1). |
| A floored, non-delta refraction | Float precision at alpha 10⁻³ through the refraction's Jacobian, and no form at index 1; the delta is exact and is what the preview closure does (§6.2). |
| Thin-walled `subsurface` as a diffuse transmission lobe | A seventh lobe for one input; it waits with subsurface (§5.2). |
| Folding `base` into `base_color` and `emission` into `emission_color` | One lookup per product again, and a mirror in terms the definition does not name (§4). |
| Emission without the coat's factor | A coated emitter would be brighter and of another colour than the definition's (§6.5). |
| The coat's factor in the light table | The table only proportions sampling; a direction-dependent weight has no place in it (§6.5). |
| Keeping the three fixtures' references by rendering Standard Surface through the preview closure where it suffices | Two closures for one model, chosen by input values (§7.4). |
| Half-precision stored terms now | Loses the exact round trip before any measurement asks for the memory (§6.7). |

## 9. Acceptance for LOTUS-MATERIALX-07

1. `StandardSurface` holds §4's parameters; the render world, the GPU
   scene and the readback accept and round-trip them in the 192-byte
   record with slots 2 to 19.
2. The translator writes a `StandardSurface` for every Standard Surface
   network as §5 states, and §7.3's tests pass.
3. Both integrators shade §6.1's closure through `BsdfEvaluate`, `BsdfPdf`
   and `BsdfSample`, with §6.5's emission; `lotus-bsdf-test` passes §7.1
   and §7.2 in the `fast` tier.
4. `material-standard-surface-v1` is committed with references under both
   integrators; the three changed fixtures have new mirrors and
   references and reject their negative controls; Hydra and headless agree
   on all four; and §7.5's checks pass.
5. §7.6 holds.
6. The report records §6.3's loss, §6.6's measurements and outcome, the
   material and reservoir records' growth and memory, the test's run time,
   §7.4's card-by-card comparison and §7.7's counts.
7. The scene reference documents the model, and its compatibility table
   lists every input as supported, partial or unsupported, with the alpha
   floor, the layer's reading of the interface, the uncompensated rough
   refraction, the table's index range and the tilted coat as stated
   differences from the definition's graph.
8. The shading-model contract's §10.5 points here as settled for Standard
   Surface.

## 10. Points settled in review

Accepted as written, 2026-11-17:

1. **Anisotropy is not in this task.** The shading-model contract's
   Phase B names it among the principal properties, so leaving it out
   needs the owner's agreement. It asks for more than a lobe: a tangent
   at the hit, which `tangent` defaults to the mesh's and no mesh supplies
   today, its rotation about two normals, an anisotropic distribution,
   masking term and sampler, and albedo tables read at an averaged alpha.
   glTF PBR's and OpenPBR's anisotropy need the same parts. Proposed: a
   contract of its own for all three models, after LOTUS-MATERIALX-08 and
   before the release gate's compatibility table; until then
   `specular_anisotropy` and `coat_anisotropy` are diagnosed.
2. **The feature boundary for Standard Surface** (contract §10.5):
   subsurface, thin film and the transmitting medium's depth, scattering
   and dispersion are unsupported and diagnosed (§5.2).
3. **The three existing Standard Surface fixtures get new references**
   (§7.4), and Standard Surface assets render differently from v0.9.0:
   brighter rough metals and dielectrics by compensation, and the layer's
   factor in place of the symmetric one.
4. **The interface is read by the layer's rule** (§6.3): exact when
   smooth, energy-bounded always, a measured loss for a rough solid's
   refraction, no compensation table until a fixture shows the need.
5. **`specular` 0 beside a transmission reflects nothing** (§6.3), where
   today it keeps the reflection and warns.
6. **The metal is the definition's conductor**, with its 0.99 clamp
   (§6.2).
7. **Emission depends on direction under a coat** (§6.5), in the scene
   pass and in next event estimation; the light table does not see it.
8. **The GPU material record grows to 192 bytes and the stored reservoir
   surface to 208** (§4, §6.7), 96 bytes a pixel more under reuse.
9. **The scene passes compile the dielectric's refraction, thin wall and
   delta paths** (§6.6), with the fixed-position closure as the fallback
   and renderer creation time measured this time.
10. **`opacity` is read as its luminance**, with ACEScg's coefficients as
    the graph has them, and without a diagnostic (§5.1).
