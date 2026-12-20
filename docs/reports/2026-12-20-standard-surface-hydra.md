# Standard Surface through Hydra

2026-12-20, LOTUS-MATERIALX-07. This follows the [renderer
checkpoint](2026-12-17-standard-surface-renderer.md) and covers the
[translation and fixtures](../design/STANDARD_SURFACE.md#73-translation-without-a-device)
on Windows x64, lookdev Hydra, Release.

## Translation

Hydra keeps the Standard Surface tag through scene extraction. The
[compatibility table](../reference/SCENE.md#materialx-standard-surface)
covers the 42 definition inputs. The graph test checks them individually,
with dependent inputs enabled, and together. The authored USD and referenced
MaterialX versions of graph-stage-v1 agree. The three existing USD fixtures
are unchanged. The new one uses two independent image inputs on BaseMaps
and exchanges coat and sheen colours as a negative control.

## Sampling inside rough glass

At 256 spp the BSDF-only transmission fixture failed in the 8 by 8 tile
starting at (112, 96) on Ignored. Red was 11.69 standard errors above
the 4096 spp reference. Hydra and the mirror matched bit for bit. At
(112, 99) the measured red was 2.915 against 0.307. Repeated internal
reflections can carry large weights when the selection probability uses
the mean reflected energy but individual facets reflect all the light.

For rough internal interfaces with transmission, the reflection proposal
now uses the largest component of its compensated specular colour.
The physical layer attenuation, evaluation and test thresholds are unchanged.
The stored surface provides the same inputs to the proposal. Smooth
interfaces and thin walls keep their lobe probabilities.

This reduced the original tile error to 1.73 standard errors. NEE/MIS
still exceeded the five-standard-error bound in the adjacent tile at
(120, 112). In a diagnostic build, replacing Graph alone with a default
material reduced green at (123, 119) from 1.723 to 0.293. Replacing each
other material separately left it above 1.68. Bisecting the 256 samples
identified sample 1048632. With the geometric-mean exterior proposal
tested during diagnosis, its green contribution reached 363.62 at depth
25. At depths 4 through 23, the path stayed in a half-transmitting
material and peak throughput rose from 1.10 to 22.00.

On a surviving path the usual 0.95 roulette cap alone compounds to a
factor of 2.79 over 20 high-throughput events. The final implementation
keeps the original exterior proposal and removes this cap inside
transmitting Standard Surface solids. Roulette still uses the maximum
throughput component below one. The depth limit and the number of random
draws per surviving bounce are unchanged.

The CPU BSDF test passed 4,457 configurations including 477 Standard
Surface cases in 29.98 seconds. Its largest measured solid refraction losses
at roughness 0.1 and 0.6 were 0.0006 and 0.0608 entering, 0.0232 and
0.3174 leaving, 0.0062 and 0.1980 with 0.3 extra roughness, and 0.0000
and 0.0668 with 0.5 specular. This run used the machine's available cores.

## Image verification

On the RTX A5000, `ost build --profile lookdev --intent hydra --jobs auto`
produced `ost-build-a78dba6977068edc`. The renderer reported 35 passes
and six install and host skips. The six separate CTests for discovery,
delegate creation, render buffer, render pass, usdview and install tree
passed, bringing the merged report to 41 passes with no skips. All 32
indexed shader modules passed
`spirv-val --target-env vulkan1.3`.

All 15 mirrors reproduced their 4096 spp references bit for bit. The
headless gate passed at 16 and 256 spp with reference BSDF sampling,
reference NEE/MIS and wavefront NEE/MIS. The 65 PFM files shared with
the December 17 baseline outside the three migrated fixtures were
byte-identical. That baseline predates the OpenPBR fixture.

The three Hydra material tests passed without rendering. The GPU test
passed in 103.67 seconds. Hydra matched the corresponding C++ mirror bit
for bit at 256 spp under both light samplers. The first two columns below
give the maximum absolute tile error in standard errors for these runs.
The last gives the headless negative control's error. The limit is 5.

| Fixture | BSDF | NEE/MIS | Negative control |
| --- | ---: | ---: | ---: |
| material-mtlx-v1 | 3.09 | 2.74 | 84.60 |
| material-transmission-v1 | 4.11 | 2.88 | 578.38 |
| material-graphs-v1 | 3.03 | 2.19 | 114.69 |
| material-standard-surface-v1 | 3.33 | 2.28 | 177.99 |

Replacing Weighted with Multiply in the graph mirror passed at 2.19.
This checks image equivalence without requiring identical IR records.

The full `lotus-renderer-restir-gpu` CTest passed in 143.09 seconds.
The 115 Python regression tests and the documentation checker passed.

## Local asset survey

A temporary driver called the graph test's `StageMaterials` on the three
[USD WG assets](2026-10-29-asset-gap-survey.md). Both runs used the same
UsdImaging sync and runtime. The first linked the translator from 9e6766d,
the second the new reader. Counts are per-input diagnostic lines, excluding
summary warnings.

| Stage | Before | After |
| --- | --- | --- |
| OpenChessSet/chess_set.usda | 8 subsurface | 8 subsurface |
| StandardShaderBall/standard_shader_ball_scene.usda | 1 each diffuse_roughness, specular, specular_color, subsurface | 1 subsurface |
| MaterialXTest/basicTextured.usda | 1 coat | 1 coat_color |

The brass coat is now read. Its tiled colour texture specifies real-world
sizes outside the supported graph subset. This survey measures translation
only and does not gate acceptance.

## Remaining acceptance work

The [renderer checkpoint](2026-12-17-standard-surface-renderer.md) records
the storage costs and the [per-pass measurements](2026-12-18-renderer-creation.md)
cover startup. Compare fixed benchmark timings and ReSTIR campaign images for the
final shaders against the pre-migration build and review the new sampling rules before closing
[LOTUS-MATERIALX-07](../design/STANDARD_SURFACE.md#9-acceptance-for-lotus-materialx-07).

## Reference changes by object

For each object, the table gives the new mean minus the old mean over a
20 by 20 pixel square centred on the projected grid position, in units of
the old mean's standard error. Centres are rounded to pixel boundaries.
The per-channel denominator is the square root of the sum of old pixel
variances divided by (4096 × 400²), with the reference metric's rounding
floor added in quadrature. Old files come from 9e6766d. These are
descriptive shifts between closures. The image gate compares independent
samples of the new closure against its own reference.

Clamped now clamps weight and colour separately. Lobes gains coat and
sheen. Multiply and Mix keep the same material, while Weighted keeps
its own base weight. The graph-driven glass now reads the ramp.
Smooth, Tinted and Mirrored retain the smooth interface. Rough loses
energy on refraction. A crop can also see neighbouring objects through
reflection, refraction and indirect light.

### material-mtlx-v1

| Object | Red | Green | Blue |
| --- | ---: | ---: | ---: |
| Defaults | 76.9 | 73.1 | 70.4 |
| Weighted | 76.6 | 65.7 | 42.9 |
| Metal | 31.8 | 54.7 | 74.7 |
| Ior | 52.1 | 91.1 | 184.9 |
| NoSpecular | 3.0 | 2.3 | 4.1 |
| Emissive | 1.3 | 1.8 | 1.7 |
| Opacity | 51.6 | 55.2 | 54.5 |
| Clamped | 90.5 | -235.7 | 117.9 |
| Lobes | 315.4 | 201.8 | 183.8 |
| Precedence | 15.6 | 27.7 | 55.5 |
| Srgb | 57.7 | 60.4 | 71.0 |
| Raw | 62.6 | 64.1 | 66.9 |
| WeightedImage | 51.5 | 52.2 | 60.2 |
| Channels | 102.7 | 81.4 | 74.9 |
| EmissionMap | 0.5 | 0.5 | 0.5 |
| Periodic | 65.0 | 63.1 | 74.4 |
| Clamp | 53.6 | 56.5 | 62.7 |
| Mirror | 52.7 | 54.6 | 63.4 |
| Constant | 37.9 | 39.0 | 45.0 |
| Named | 57.7 | 55.6 | 66.5 |
| NormalMap | 78.0 | 77.9 | 77.8 |
| NormalScale | 77.6 | 77.5 | 77.5 |
| Tiled | 61.9 | 64.6 | 74.2 |
| Fileless | 74.2 | 75.6 | 75.4 |
| Untranslated | 75.0 | 74.9 | 75.0 |

### material-graphs-v1

| Object | Red | Green | Blue |
| --- | ---: | ---: | ---: |
| SrgbConstant | 68.9 | 65.7 | 34.8 |
| LinearConstant | 64.6 | 61.0 | 33.9 |
| SrgbImage | 35.2 | 34.2 | 39.9 |
| RawImage | 44.3 | 43.3 | 45.1 |
| Separate | 94.9 | 75.3 | 69.5 |
| ColorImage | 55.8 | 56.1 | 55.9 |
| Multiply | 49.6 | 50.7 | 59.5 |
| Mix | 29.6 | 29.8 | 33.6 |
| Weighted | 20.9 | 20.1 | 22.7 |
| Add | 33.0 | 31.8 | 34.0 |
| Tiled | 56.8 | 61.4 | 71.0 |
| PlaceSrt | 56.4 | 63.2 | 64.7 |
| PlaceTrs | 57.2 | 58.7 | 63.6 |
| GltfRotated | 54.3 | 50.5 | 60.8 |
| CoordinateMath | 55.9 | 53.5 | 60.9 |
| GltfNormal | 72.4 | 72.4 | 72.4 |
| NormalMap | 66.1 | 66.1 | 66.1 |
| Invert | 68.6 | 67.5 | 70.3 |
| Combine | 54.0 | 57.3 | 65.8 |
| Clamp | 56.5 | 57.6 | 66.8 |
| MixDefault | 83.6 | 86.5 | 86.2 |
| Fileless | 78.7 | 80.9 | 80.7 |
| Folded | 63.8 | 74.3 | 77.4 |
| Alpha | 74.6 | 77.9 | 78.0 |
| Diagnosed | 75.1 | 75.1 | 75.1 |

### material-transmission-v1

| Object | Red | Green | Blue |
| --- | ---: | ---: | ---: |
| Smooth | -1.9 | -2.0 | -2.0 |
| Rough | -51.7 | -54.2 | -54.3 |
| Tinted | -0.3 | -0.4 | -0.0 |
| Matched | 1.7 | 0.9 | 0.6 |
| Partial | 42.5 | 31.9 | 26.5 |
| ThinSmooth | -0.5 | -0.5 | -0.5 |
| ThinRough | 17.7 | 19.3 | 19.2 |
| ThinTinted | 0.6 | -0.3 | -1.1 |
| ThinMatched | 6.1 | 2.9 | 2.4 |
| ThinDense | 4.9 | 2.7 | 2.1 |
| Mirrored | 0.6 | 0.5 | 0.5 |
| Depth | 2.3 | 1.9 | 1.8 |
| NoSpecular | -84.4 | -83.6 | -81.8 |
| Ignored | 0.2 | -0.4 | 0.5 |
| Graph | 140.4 | -152.0 | -172.8 |
