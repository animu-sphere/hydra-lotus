---
status: proposed
owner: hydra-lotus
---

# OpenPBR fuzz and diffuse reflection

This first part of [LOTUS-MATERIALX-08](MATERIALX_SHADING_MODELS.md#phase-c--openpbr)
defines the outer layer and rough diffuse reflector for MaterialX's
OpenPBR Surface 1.1.1 node. The CPU probe places a reflecting dielectric
over Lambert or rough diffuse. The coat and glossy base still need a
composition contract.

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
the lobe. Mapping `base_color` to ρ under gloss remains part of the
glossy base design. Standard Surface keeps its qualitative Oren–Nayar.

For Fujii's single-scatter term let E and M denote its directional and
average albedo at unit reflectance. Define the multiple-scatter colour
C = ρ² M / (1 − ρ (1 − M)) per channel. Add the reciprocal BRDF
C (1 − Eᵢ) (1 − Eₒ) / (π (1 − M)) to the single-scatter BRDF.
Use ρ Eₒ + C (1 − Eₒ) for layer attenuation and sample selection.
Cancel the common roughness factor in (1 − Eₒ) / (1 − M) before
division. At r = 0 use Lambert directly. Both use cosine sampling.

The CPU probe checks reciprocity, sampling, the Lambert limit and a
tinted reference at opposite azimuths. White furnace cases cover the
bare lobe and fuzz over a reflecting dielectric over EON.
