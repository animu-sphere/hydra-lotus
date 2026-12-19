---
status: proposed
owner: hydra-lotus
---

# OpenPBR fuzz, coat, reflection and transmission

This first part of [LOTUS-MATERIALX-08](MATERIALX_SHADING_MODELS.md#phase-c--openpbr)
defines the outer layer and dielectric and metal bases for MaterialX's
OpenPBR Surface 1.1.1 node. The CPU probe can place fuzz over a coated
or bare base.

## Directional response

Use the [OpenPBR Surface](https://academysoftwarefoundation.github.io/OpenPBR/)
recommendation of Zeltner et al., *Practical Multiple-Scattering Sheen
Using Linearly Transformed Cosines*. Take the Gaussian albedo and rational
matrix fits from [MaterialX 1.39.5](https://github.com/AcademySoftwareFoundation/MaterialX/blob/v1.39.5/libraries/pbrlib/genglsl/lib/mx_microfacet_sheen.glsl#L85-L104).
Use the outgoing cosine and perceptual roughness clamped to [0.01, 1]
as coordinates. Clamp the fitted albedo E to [0, 1].

For weight F, RGB colour C and normalized density D, the
[layer operation](LAYERED_BSDF.md) gives the cosine-weighted value

```text
F C E D + (1 − F E) substrate
```

The colour affects reflected light only. The attenuation applies to the
entire coated base. Scale the top lobe before layering it. The fitted
distribution depends on the outgoing direction and need not be reciprocal.

## Sampling

In the local frame let a be the inverse LTC scale and b the fitted
offset along the projected view direction. At normal incidence b is zero.
For a direction (v, z) above the surface set q = (a v + b z, z).
The density is (z / π) (a / dot(q, q))², including the solid-angle
Jacobian. Sample a cosine hemisphere direction (u, h) and normalize
(u − b h, a h). Directions below the surface have zero density and value.

## Checks

Use the CPU BSDF probe's pointwise, estimator, normalization and sampling
distribution checks on tinted fuzz. Check a white furnace and layer order
over a coated white base. At roughness 0, 0.6 and 1 compare the fitted
albedo and sampled weight against independent values and verify equal
attenuation in all channels under half-weight tinted fuzz.

## Rough diffuse base

Use energy-preserving Oren–Nayar (EON) from the
[OpenPBR Surface glossy-diffuse model](https://academysoftwarefoundation.github.io/OpenPBR/).
The inputs are the underlying RGB reflectance ρ in [0, 1] and
`base_diffuse_roughness` r in [0, 1]. Apply `base_weight` outside
the lobe. Standard Surface keeps its qualitative Oren–Nayar.

For Fujii's single-scatter term let E and M denote its directional and
average albedo at unit reflectance. Define the multiple-scatter colour
C = ρ² M / (1 − ρ (1 − M)) per channel. Add the reciprocal BRDF
C (1 − Eᵢ) (1 − Eₒ) / (π (1 − M)) to the single-scatter BRDF.
Use ρ Eₒ + C (1 − Eₒ) for layer attenuation and sample selection.
Cancel the common roughness factor in (1 − Eₒ) / (1 − M) before
division. At r = 0 use Lambert directly. Both use cosine sampling.

The CPU probe checks reciprocity, sampling, the Lambert limit and a
tinted reference at opposite azimuths. White furnace cases cover the
bare lobe, the glossy-diffuse slab and fuzz over that slab.

## Glossy-diffuse slab

Use the [OpenPBR non-reciprocal approximation](https://academysoftwarefoundation.github.io/OpenPBR/#model/basesubstrate/glossy-diffuse).
Set ρ directly to `base_color`. For compensated GGX dielectric reflection
G with untinted directional albedo A, the slab returns

```text
specular_color G + (1 − A(wo)) base_weight EON(ρ, r)
```

The tint affects only reflection at the interface. Square
`specular_roughness` to obtain GGX alpha, using the existing smooth
limit. Skip the diffuse lobe at zero base weight.

For positive relative IOR η (base divided by surrounding medium),
use the [dielectric base modulation](https://academysoftwarefoundation.github.io/OpenPBR/#model/basesubstrate/dielectricbase)
e = √specular_weight (η − 1) / (η + 1). Use (1 + e) / (1 − e)
as the new ratio for both reflection and albedo. Clamp e to ±0.5
to keep the ratio within [1/3, 3], the outer limits of the Lotus
dielectric table. Non-unit contrasts below 1.01 use the nearest table
edge for rough albedo. At exact index match, including zero specular
weight, omit the interface entirely.

The CPU probe compares values and PDFs against separately assembled
lobes for reduced, boosted and capped reflectance, both sides of the
interface and zero weights.

## Coat over glossy-diffuse

Use the [OpenPBR coat](https://academysoftwarefoundation.github.io/OpenPBR/#model/coat)
with positive absolute indices a (ambient), b (base) and c (coat).
For coverage w in [0, 1], interpolate the base ratio as
(1 − w) b/a + w q before applying specular weight. Both portions
share this approximation, so the builder needs only one base.

Use the [OpenPBR independent-lobe approximation](https://academysoftwarefoundation.github.io/OpenPBR/#model/coat/totalinternalreflection)
for refraction through a dense coat. For smooth parallel interfaces,
Snell's law gives sin θ in the coat at most a/c. When a ≤ b < c this
cannot exceed the critical sine b/c. Evaluating the base at the exterior
angle with b/c would instead produce a bright ring. Set q = c/b in this
case, preserving normal reflectance and removing the spurious critical
angle from both GGX evaluation and the directional albedo lookup.
Otherwise use q = b/c. In particular retain the leaving interface when
a = c > b. For a > b with a distinct coat this approximation does not
reconstruct the exact critical angle.

For base specular roughness r and coat roughness s, use the
[OpenPBR roughening approximation](https://academysoftwarefoundation.github.io/OpenPBR/#model/coat/roughening).
The two crossings of the coat each add one slope variance. Clamp the
fully covered result before interpolating in roughness space.

```text
covered = min(1, r^4 + 2 s^4)^(1/4)
base GGX alpha = ((1 − w) r + w covered)^2
```

Both portions share this alpha. Leave EON diffuse roughness unchanged.
At c = a skip roughening because the outer interface is absent.

Let G be untinted compensated GGX reflection with ratio c/a, its own
normal and alpha equal to squared coat roughness. For its directional
albedo A and normal-incidence round-trip transmittance C = `coat_color`,
use the weighted layer with [view-dependent absorption](https://academysoftwarefoundation.github.io/OpenPBR/#model/coat/view-dependentabsorption).
Let μ be the cosine about the coat normal for each direction. Use
the refracted path lengths from [layer attenuation](LAYERED_BSDF.md#54-attenuation).

```text
L(μ) = 1 / sqrt(max(1e-8, 1 − (a/c)² (1 − μ²)))
B = C^((L(μi) + L(μo)) / 2)
w G + ((1 − w) + w B (1 − A) D) glossy_diffuse
```

Compute A before scaling G. At c = a omit G and retain absorption.
Fuzz attenuates the entire result. For sampling probabilities estimate
B with both directions set to the outgoing direction. The CPU probe
enables full attenuation. Closures built without `LOTUS_COMPOSED_FULL`
retain B = C. D accounts for internal reflections as described below.
The ratio correction leaves the sampled and evaluated directions in
the exterior frame.

The probe compares values with an explicit mixture of covered and
uncovered slabs, including a tilted coat, non-air surroundings and
index matches, a smooth coat and saturation at partial coverage.
Smooth mirror cases straddle the uncorrected critical angle with a
dense coat and with a matched coat in a dense ambient medium.
The PDF reference combines the two base weights before
applying the per-lobe selection floor. Check the normal-incidence tint,
the energy bound and sampling with an absorbing coat, and a white
furnace with fuzz above a half-covered base with both GGX lobes active.

## Zero-depth transmission

For the [translucent base](https://academysoftwarefoundation.github.io/OpenPBR/#model/basesubstrate/translucentbase)
with transmission_depth = 0, mix the opaque dielectric and glass by
t = transmission_weight. Both share the same GGX reflection. Scale
the layered EON contribution by 1 − t. Add a solid GGX transmission
lobe weighted by t and tinted by transmission_color. It uses the same
modulated IOR and coat-roughened alpha as the reflection. Its Fresnel
complement is already included, so apply the dielectric layer operation
only to EON. At index match retain straight-through delta transmission.

Metal replaces a fraction m of the entire dielectric, so the resulting
transmission weight is (1 − m)t. Estimate the albedo for coat darkening
with only the remaining diffuse fraction. The probe uses the existing
two-direction coat attenuation approximation for the entire base.
This tests a single interface. The segment probe below handles absorption.

The tests compare transmitted values against a separate GGX lobe with
a known modulated IOR, including fractional and full metal coverage.
They exercise smooth and rough glass, index matching and the six-lobe
combination of fuzz, coat, reflection, EON, refraction and metal.

## Absorption in a solid

For positive transmission_depth D and zero scattering, interpret
transmission_color C as the transmittance over D scene units, following
the [OpenPBR translucent base](https://academysoftwarefoundation.github.io/OpenPBR/#model/basesubstrate/translucentbase).
Use white for the transmission lobe at both boundaries. Apply
Beer–Lambert attenuation to throughput once per interior ray segment
of length d, before accumulating light at its endpoint.

```text
T(d) = C^(d / D)
T(0) = 1
T(a + b) = T(a) T(b)
```

A black channel absorbs completely over any positive distance. A white
channel passes unchanged. For D = 0, segment transmittance is always
one and the interface carries the tint described above.

## Strictly nested solids

Start in vacuum (absolute IOR 1) with an empty stack. Use geometric
boundary orientation for entry and exit. Each entry stores a solid ID,
absolute IOR, reference colour and depth. Distinct solids may share a
material. Only the innermost solid attenuates each segment, using the
same distance units as its depth.

Before sampling an uncoated glass boundary, use the current IOR as
the incident index. On entry the target is the new solid's positive,
finite IOR. On exit use the index one level below the top, falling
back to vacuum. Use these absolute indices as ambient and base inputs
respectively. Store the physical IOR before specular weight modulation.
Keep the entry data even if surface inputs differ at the exit.

Push or pop only on successful transmission. Reflection, including
total internal reflection, preserves the stack. Reject duplicate entry
and exits that do not match the top solid. The CPU probe allows four
active solids. A fifth entry may reflect, but transmission fails
without overwriting the outer medium.

The probe supplies oriented boundaries, local view angles and distances
and samples smooth glass at each hit. Check the sampled cosine against
Snell's law in both directions, absorption at zero, half, full and twice
the reference depth, and restoration of enclosing media through all
four levels. Check matched-index delta weights separately.

For the [scene subset](../reference/SCENE.md#materialx-openpbr),
use one instance per solid. Encode the four instance slots plus one
in a uint4, with zero for unused entries. Recover immutable material
parameters from the instance table. Both integrators share this stack.
For an analytic light crossed before the next surface, attenuate only
to the light. Use the shadow segment length for direct lighting.

Intersecting solids with priorities, scattering and camera starts inside
a medium remain open. The [dielectric transmission contract](TRANSMISSION.md)
for other models stays unchanged.

## Metal

Use the [OpenPBR F82-tint model](https://academysoftwarefoundation.github.io/OpenPBR/#model/basesubstrate/metal).
Let μ be the view cosine about the half vector and S the Schlick curve
with F0 = base_weight base_color and white grazing reflectance.
For metalness m the opaque base is

```text
F82 = S(μ) − 7μ [7(1 − μ)/6]^6 (1 − specular_color) S(1/7)
base = (1 − m) glossy_diffuse + m specular_weight GGX(saturate(F82))
```

Clamp before scaling since dark tints can make the polynomial negative.
At μ = 1/7 the tint multiplies S exactly. White tint recovers Schlick.
Use the same coat-roughened alpha for both GGX base lobes. Apply coat
attenuation and fuzz to the mixture once.

The CPU probe enables `LOTUS_OPENPBR`. F82 shares the Schlick sampler,
PDF and F0 compensation. Untinted Schlick bounds the selection estimate.
The probe compares mirror-direction values against compensated Schlick
at four angles and three metal fractions. It checks tinted metal energy
and a white furnace with fuzz, partial coat coverage and both bases.

## Coat darkening

Use the [OpenPBR internal reflection approximation](https://academysoftwarefoundation.github.io/OpenPBR/#model/coat/darkening)
on the covered base only. Approximate the base interface by its smooth
normal reflectance f after IOR and specular weight modulation. Use the
original specular roughness r and the EON normal albedo E to estimate
the return probability K and the RGB base albedo R.

```text
R_d = f specular_color + (1 − f) (1 − t) base_weight E
R = lerp(R_d, specular_weight F0, m)
K = lerp(Fresnel(μo, c/a), internal_average, lerp(1, r, lerp(f, 1, m)))
Δ = (1 − K) / (1 − K R)
D = lerp(1, Δ, coat_darkening)
```

Compute the cosine-weighted Fresnel average from the less dense side
by eight-point Gauss–Legendre quadrature. For c > a, convert the
result H to the internal average 1 − (1 − H)(a/c)². Otherwise use H
directly. At index match or zero darkening use D = 1. Evaluate the
loss 1 − Δ so a white channel stays white even at K = 1.

The probe defaults to full darkening. It integrates Fresnel from the
inside independently for smooth coats over Lambert and for the mixture
and PDF checks above, including partial and disabled darkening.

## Textured surfaces

Sample the surface parameters at the hit. Use the resolved values
for the closure, diagnostic outputs, transmission boundary decision and
stored ReSTIR receiver. OpenPBR reuses Standard Surface texture slots
2–17 with fuzz in the sheen slots. Slot 18 holds coat darkening. The
two normal maps use separate tangent frames about the mesh normal.
Transform the coat normal into the base shading frame before layering.
The nested medium stack only needs instance IDs because absorption
colour, depth and the solid's index are constant throughout the volume.

The [OpenPBR fixture](../../validation/materials/material-openpbr-v1.usda)
compares a bare base, coat, fuzz over coat, a metallic substrate and a
mapped coat on five spheres. Five cards combine an sRGB palette with
a raw ramp driving base weight, specular roughness, coat weight, coat
darkening or fuzz weight. Regenerate with `python scripts/material_fixtures.py write`.
The Hydra fixture tests compare extraction and GPU images against
`SetMaterialOpenPbr` in `adapters/common/material_fixtures.cpp`.
