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
measure startup or frame time. The performance gate remains open.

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

## ReSTIR receiver reconstruction

Run `lotus-restir-gpu-test <shaders> <images> --openpbr-only` in the
Release core build. The full ReSTIR GPU test also runs this case.
A single distant light with zero angular diameter gives every candidate
the same direction. At each pixel the temporal and spatial passes must
therefore reproduce the fresh candidate's RGB when they reconstruct
the receiver. The plane mixes metal and rough diffuse with tinted coat
and fuzz. A single texel supplies a tilted coat normal in RGB and coat
coverage in alpha.

Both integrators passed all 18 frames at 64×64. The spatial pass added
candidates at every pixel, as did the temporal pass after frame zero.
The maximum absolute channel error across both passes was 5.96e-7
for each integrator against a limit of 2e-5. Reservoir buffers and
readback mirrors occupied 3,801,088 bytes (928 bytes per pixel).

Each run measured median GPU pass times over the 17 frames with
history on the RTX A5000. The second run used the final standalone
launcher, which creates one renderer per integrator.

| Run | Integrator | Temporal (ms) | Spatial (ms) |
| --- | --- | ---: | ---: |
| 1 | Reference | 0.212 | 0.429 |
| 1 | Wavefront | 0.212 | 0.416 |
| 2 | Reference | 2.550 | 5.969 |
| 2 | Wavefront | 0.209 | 0.420 |

The 17-frame window included startup effects. The execution order
experiment below explains why its medians varied so much.

## Cold starts and execution order

Run `lotus-restir-gpu-test <shaders> <images> --openpbr-profile`
after idle, then `--openpbr-profile-reverse` immediately afterward
and again after the GPU returns to P8. Both modes run the same plane
for 256 frames per integrator. The `sample,` rows give host start and
end times in Unix milliseconds for alignment with device telemetry.
Pass times come from Vulkan GPU timestamps. The summary uses frames
128–255. The short correctness test now reports only RGB error.

Record device state in parallel with
`nvidia-smi --query-gpu=timestamp,pstate,clocks.gr,clocks.mem,utilization.gpu,memory.used --format=csv,noheader,nounits -lms 20`.
Driver 597.16 reported the following states and graphics / memory
clocks in MHz near each sequence's start. Times are median temporal /
spatial milliseconds.

| Launch | Order | Start | Frames 1–17 | Frames 128–255 |
| --- | --- | --- | ---: | ---: |
| Idle, forward | Reference first | P8 315 / 405 | 2.390 / 5.435 | 0.198 / 0.401 |
| | Wavefront second | P3 1320 / 5001 | 0.302 / 0.595 | 0.198 / 0.402 |
| Warm, reverse | Wavefront first | P0 1815 / 8001 | 0.204 / 0.397 | 0.199 / 0.396 |
| | Reference second | P0 1905 / 8001 | 0.197 / 0.400 | 0.198 / 0.402 |
| Idle, reverse | Wavefront first | P8 210 / 405 | 2.410 / 5.338 | 0.198 / 0.395 |
| | Reference second | P3 1395 / 5001 | 0.282 / 0.570 | 0.199 / 0.400 |

The slowdown followed the first workload after idle. Spatial time
exceeded 2 ms on frames 0–19 in the first launch and 0–10 in the
third. No frame exceeded it in the warm launch. A repeat of the first
two launches reproduced this pattern. This implicates GPU power-state
ramp-up and rules out a persistent Reference-only cost as the cause of
the original spread. Clock telemetry lags the timings. In the third
launch P0 was first reported 647 ms after the first frame began, after
the entire Wavefront sequence. The samples cannot isolate graphics
and memory clock effects or identify the exact transition frame.
No clock settings were changed.

## Open Chess Set viewport

The [overlay generator](../../scripts/openpbr_chess.py) uses local
[Open Chess Set](2026-10-29-asset-gap-survey.md) geometry. Both USD
overlays add the same camera, dome and distant light and replace the
original Standard Surface bindings on all 21 traversed meshes. They
share base colours and roughness 0.35. OpenPBR adds diffuse roughness
0.5, coat weight 0.6, coat roughness 0.2 and fuzz weight 0.25.
The comparison measures different shading workloads on one asset.
It cannot establish a regression against a previous build or compare
equal image quality.

With the lookdev Python modules and Release USD viewport available,
run from the repository root with `CHESS_SET` pointing to `chess_set.usda`.

```powershell
python scripts/openpbr_chess.py $env:CHESS_SET
lotus-viewport --hidden --width 960 --height 540 --frames 96 --benchmark-warmup 32 `
    --vsync off --samples 1 --nee on --restir combined --camera /Camera `
    --usd build/chess-openpbr.usda --integrator reference --benchmark build/chess-test.json
```

Repeat with `chess-preview.usda`, `--integrator wavefront` or
`--restir temporal` as indicated below, using distinct output paths.
Each process presented 96 frames with one scene update, eight
candidates, no denoising, no readback and zero reported validation
messages. The table uses the 64 frames after warmup from `measurement`.
GPU frame values are median and p95 in ms. Pass values are means in
ms. The table omits the surface pass (0.23 ms). The frame times
exclude loading and presentation.

| Material | Integrator | ReSTIR | Median | p95 | Path | Initial | Temporal | Spatial |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| OpenPBR | Reference | Combined | 25.42 | 26.25 | 7.39 | 3.46 | 3.82 | 10.50 |
| OpenPBR | Wavefront | Combined | 22.22 | 23.18 | 4.17 | 3.54 | 3.79 | 10.54 |
| OpenPBR | Reference | Temporal | 14.98 | 15.40 | 7.32 | 3.43 | 3.95 | — |
| OpenPBR | Wavefront | Temporal | 11.58 | 12.12 | 4.08 | 3.45 | 3.84 | — |
| UsdPreviewSurface | Reference | Combined | 3.47 | 4.07 | 1.45 | 0.31 | 0.73 | 0.89 |
| UsdPreviewSurface | Wavefront | Combined | 2.90 | 3.24 | 0.83 | 0.31 | 0.72 | 0.86 |

The largest OpenPBR pass was spatial reuse on both integrators.
Removing it reduced median frame time by 10.45 ms on Reference
and 10.64 ms on Wavefront. The path pass accounts for most of the
difference between integrators. The [follow-up](#spatial-target-reuse)
keeps spatial reuse enabled and reduces repeated receiver evaluations.
This experiment did not measure the quality loss from removing reuse.

All six runs reported 170.83 MiB used in 191.47 MiB of reserved scene
pools, 48.32 MiB of acceleration structures and 71.20 MiB of surface
history. Reservoirs used 332.23 MiB combined and 292.68 MiB temporal,
a difference of 80 bytes per pixel or 39.55 MiB. The viewport omits
the CPU mirrors used by the correctness test. These counters cover
specific allocations and cannot be summed to obtain total process
VRAM. The measurements cover one static scene and one run per case.

## Spatial target reuse

The spatial pass can evaluate four incoming selections at the centre,
then evaluate the winning selection at four neighbours for support.
Each miss rebuilds a closure from the stored surface. With a parallel
light, different UVs in the same slot give exactly the same direction,
irradiance and density. The [spatial target rule](../reference/RESTIR.md#spatial-gpu-reuse)
lets both loops use the target stored at the surface being evaluated.
The final RGB evaluation and the shadow query rule still use the
winning sample. The change applies to every material model.

### Isolating the cost

On the Windows RTX A5000 setup above, swap only `path_trace.9.frag.spv`
between runs of the same Release viewport. The baseline is `27e0452`.
The two intermediate shaders enable the shortcut at only one of the
two call sites. The numbers are whole-pass GPU means for Reference
with the parallel light. They include divergence, memory accesses and
the final shading work. The differences are not additive kernel timings.

| Target reused | Spatial mean (ms) |
| --- | ---: |
| Baseline | 10.26 |
| Centre during candidate merging | 6.19 |
| Neighbours during support correction | 5.31 |
| Both, prototype | 1.54 |
| Both, shared helper | 1.63 |

### Viewport comparison

Use the [viewport command](#open-chess-set-viewport) with combined reuse
and the same default sample sequence in both builds. For the cone
control change only `/Key.inputs:angle` from 0 to 30 degrees in the
OpenPBR overlay. Each cell shows baseline → optimized milliseconds
over 64 frames after 32 warmup frames. The Reference parallel row
uses a fresh paired run after the isolation experiment.

| Scene and integrator | Spatial mean | Frame median | Frame p95 |
| --- | ---: | ---: | ---: |
| OpenPBR parallel, Reference | 10.55 → 1.57 | 25.49 → 16.41 | 26.20 → 17.03 |
| OpenPBR parallel, Wavefront | 10.40 → 1.59 | 22.06 → 13.32 | 23.05 → 13.94 |
| OpenPBR cone, Reference | 10.64 → 10.64 | 26.16 → 26.06 | 27.11 → 26.72 |
| UsdPreviewSurface parallel, Reference | 0.87 → 0.55 | 3.47 → 3.16 | 4.14 → 3.85 |

The parallel OpenPBR frame medians fell 35.6% and 39.6% respectively.
The cone control shows no material change. The gain depends on how
often light slots match and whether UV affects reconstruction. These
single pairs do not predict performance under general lighting.
All pairs had identical memory counters, zero readback and zero
reported validation messages. The spatial fragment module grew from
1,730,484 to 1,733,496 bytes.

### Quality checks

A separate local diagnostic build enabled readback and captured
`frame.color.payload` and `frame.restir.spatial` in the Hydra adapter
before presentation. It used 16 frames with a warmup setting of four,
including the initial empty frame and the sample restart. For each
pair the two shaders produced byte-identical RGBA32F images
(132,710,400 bytes) and spatial records (530,841,600 bytes). This
covered OpenPBR parallel under both integrators and the 30° cone under
Reference. The diagnostic edits are excluded from the viewport build.

The permanent `lotus-restir-gpu-test` check now requires changed UVs
and exact equality of the centre and spatial targets for the parallel
OpenPBR case. A 120° distant light over a Lambertian plane checks
the opposite boundary. The cone subtends π steradians, so the expected
target for its winning sample is `1 - 0.5 * u`. Reusing a different
UV's target would violate that check.
