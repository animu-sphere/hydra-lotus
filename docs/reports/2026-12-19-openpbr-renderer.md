# OpenPBR renderer checkpoint

2026-12-19. LOTUS-MATERIALX-08, Windows x64 Release, Vulkan on an
NVIDIA RTX A5000. The [constant subset](../reference/SCENE.md#materialx-openpbr)
uses the same scattering code in Reference and Wavefront.

## Analytic GPU checks

The core headless report uses 64×64 RGBA32F, 32 samples per pixel
and the renderer's PCG seed from pixel and sample indices. Each glass
mean covers 131,072 samples per integrator. The evidence is the mean
against a known radiance, with no reference image update.

| Check | Expected RGB | Reference | Wavefront |
| --- | --- | --- | --- |
| Nested solids | 0.25, 0.5, 1 | 0.2497, 0.4993, 0.9985 | 0.2497, 0.4993, 0.9985 |
| With interior rectangle | 0.75, 1.2071, 2 | 0.7497, 1.2064, 1.9985 | 0.7497, 1.2064, 1.9985 |

`renderer.path.openpbr_glass` looks through two index-matched boxes
under a white sky. The outer medium transmits (0.25, 1, 1) per unit,
the inner (1, 0.5, 1). The camera ray spends 0.5, 1 and 0.5 units in
outer, inner and outer respectively. A unit-radiance rectangle at the
centre contributes an additional (0.5, √0.5, 1) without blocking the
sky. The test allows five standard errors plus 0.000001 per channel.

`renderer.path.openpbr_furnace` measured a maximum absolute mean error
of 0.0006 over 24 cases. The two white surfaces use rough diffuse
reflection alone under dielectric specular, then a 40% metal mixture
with 60% coat coverage and 70% fuzz. Each uses view cosines 1, 0.5 and
0.125, both integrators and both BSDF-only and MIS sampling. The bound
is five standard errors plus 0.02.

## Cost and limits

Wavefront adds a 16-byte section per pixel for four instance slots,
increasing path state from 80 to 96 bytes. The GPU material record
stays at 192 bytes and the stored ReSTIR receiver at 208 bytes.

| SPIR-V files | [Previous checkpoint](2026-12-18-renderer-creation.md) | Constants | Textures |
| --- | ---: | ---: | ---: |
| 14 path fragment modules | 3,621,496 B | 7,324,432 B | 7,607,208 B |
| 14 path vertex modules | 14,680 B | 14,680 B | 14,680 B |
| 4 wavefront compute modules | 1,693,964 B | 2,563,196 B | 2,676,300 B |

The previous build used the lookdev profile. These file sizes do not
measure startup or frame time. OpenPBR-specific reservoir reuse tests
and the performance gate remain open.

## Textured inputs

Both integrators pass the four-sample normal map checks. A 30° coat
tilt reflects a wall of radiance (2, 1, 0.5) over a black substrate.
The expected RGB is the wall radiance times dielectric Fresnel at
cosine √3/2 and IOR 1.5. A second plane reads RGB and red from the
same clamped texel under a white sky and returns (0.25, 0, √3/4).

The [ten-object fixture](../design/OPENPBR.md#textured-surfaces)
extracts to the C++ scene with matching materials, texels and geometry.
At 160×160 and 256 spp the Hydra and direct images match bit for bit
with both BSDF sampling and NEE/MIS. The statistical reference uses
4096 spp with variance estimated from 64 batches of 64 samples.

The headless comparison uses independent samples. Maximum absolute
z scores over 8×8 tiles were as follows.

| Mode | 16 spp | 256 spp |
| --- | ---: | ---: |
| Reference BSDF | 3.02 | 3.39 |
| Reference MIS | 1.68 | 2.12 |
| Wavefront MIS | 1.68 | 2.12 |

Removing the coat normal map from one sphere failed the comparison
at 256 spp with a maximum absolute tile z score of 40.92. Replaying
the reference sample indices reproduced the mean image bit for bit.
