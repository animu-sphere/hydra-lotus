# MaterialX transport regression

2026-12-20, LOTUS-MATERIALX-07, 09 and 10. Windows x64, MSVC Release,
RTX A5000. This follows the [Hydra fixture review](2026-12-20-standard-surface-hydra.md)
and the [OpenPBR receiver test](2026-12-19-openpbr-renderer.md#restir-receiver-reconstruction).

## Fixed workloads

The six fixed workloads use only PreviewSurface. Even the fastest of four
runs on `b92b12e` took 2.59–3.49 times the baseline GPU time in Reference
and 1.73–2.08 times in Wavefront. This comparison spans both Standard
Surface and OpenPBR. It cannot assign the cost to either model alone.

The fix specializes the radiance pass and the wavefront shade kernel
when every entry in the uploaded material table is PreviewSurface.
Slang compiles the preview variants with a fixed model and no medium
stack lookup. This lets the driver discard unused closures. The renderer
checks the table only on replacement, including switches back to Preview.
Mixed scenes, the tail kernel and the separate reservoir passes retain
the general implementation. Two additional pipelines use
`path_trace.1.preview.frag.spv` and `wavefront.2.preview.comp.spv`.
Material and path storage are unchanged.

Run [the fixed benchmark](../guides/BUILDING.md#fixed-performance-baseline)
with `--benchmark-size 1024` for both integrators, default light sampling,
validation filtered out through `VK_LOADER_LAYERS_DISABLE=VK_LAYER_KHRONOS_validation`.
Each cell is the lowest run median in GPU milliseconds per sample,
following the [glTF comparison](2026-11-16-gltf-pbr-core.md).
Baseline is a fresh core build of `a78306e` immediately before Standard
Surface. Main is the lookdev Hydra build of `b92b12e`. Fixed uses the
same profile with separate modules. Baseline and main alternated for
four runs each. Fixed uses runs 3–5. Runs 1 and 2 overlapped the
install-tree test and are excluded from timing. Clocks were unlocked,
some early baseline runs overlapped builds, and driver caches were
uncontrolled. Small differences need a locked-clock comparison.

| Workload | Reference baseline | Main | Fixed | Wavefront baseline | Main | Fixed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| cornell-v1 | 2.632 | 8.905 | 1.561 | 2.402 | 4.998 | 2.439 |
| textured-v1 | 1.478 | 4.042 | 0.967 | 1.373 | 2.378 | 1.341 |
| instanced-v1 | 1.252 | 3.894 | 0.860 | 1.263 | 2.247 | 1.276 |
| geometry-v1 | 2.073 | 7.233 | 1.378 | 2.475 | 4.454 | 2.312 |
| lights-v1 | 2.464 | 6.379 | 1.411 | 1.926 | 3.600 | 1.895 |
| environment-v1 | 1.143 | 2.997 | 0.750 | 1.122 | 2.023 | 1.136 |

## Mixed materials

Run the same command in the final core build with
`--benchmark-workload cornell-materialx-v1`. This opt-in
[workload](../reference/SCENE.md#fixed-benchmarks) puts all four models
in a single scene without changing the default six. Three runs alternated
between integrators, each with eight warmup frames and 64 timed frames.

| Integrator | GPU ms per sample, three medians | Scene pool used | Scene pool reserved |
| --- | --- | ---: | ---: |
| Reference | 60.287 / 60.054 / 60.236 | 663,616 B | 20,971,520 B |
| Wavefront | 39.711 / 39.580 / 39.974 | 663,616 B | 20,971,520 B |

All six PFM files have the same SHA-256 digest. The scene pool counts
match the preview Cornell box. They exclude targets, path storage and
driver allocations. See the [memory breakdown](2026-12-19-openpbr-renderer.md#cost-and-limits)
for the 96-byte wavefront path state and 208-byte reservoir receiver.

The large gap to the preview Cornell box warrants investigation.
This workload changes BSDFs and secondary paths. Timings alone cannot
separate their cost from branch divergence or register pressure.
The [mixed-model profiling task](../design/MATERIAL_IR_V2.md#61-switch-dispatch-one-kernel)
and locked-clock confirmation remain open. This is a regression
checkpoint, not the release gate.

## Renderer creation

An initial trial set the model with a Vulkan specialization constant.
This recovered frame time but increased repeated renderer creation with
validation to 4.60–4.88 seconds. Compiling the two variants separately
restored the startup budget. The 15 indexed fragment modules total
8,948,132 bytes and the five compute modules 3,961,504 bytes, up from
7,615,312 and 2,678,308 on main. All 34 indexed modules passed
`spirv-val --target-env vulkan1.3`. Both installed shader directories
must include the variants. The package tests remove each in turn.

Three consecutive calls to `CreateOffscreenRenderer` per build and
validation setting, in seconds, using each build's own library and
shader directory. As in the [per-pass measurements](2026-12-18-renderer-creation.md),
driver caches were uncontrolled. Some tests ran concurrently. Compare
repeated calls only. The initial times include possible compilation stalls.

| Build | Validation enabled | Validation filtered out |
| --- | --- | --- |
| Main, lookdev | 49.130 / 0.745 / 0.737 | 0.369 / 0.201 / 0.177 |
| Vulkan specialization trial, core | 55.872 / 4.600 / 4.881 | 0.332 / 0.210 / 0.186 |
| Separate modules, lookdev | 57.447 / 0.859 / 0.876 | 0.363 / 0.209 / 0.195 |

## Image checks

Every fixed run reproduced the first baseline run for the same integrator
byte for byte, including all 60 images after the fix. The default
[ReSTIR comparison](../guides/BUILDING.md#reservoir-comparison) produced
85 PFM files per integrator. Main and the fix each matched all 170 baseline
files byte for byte. This covers the default static and moving many-light
comparison. The local JSON reports and images are in `build/mx07check`.

## MaterialX receiver checks

The [parallel-light check](2026-12-19-openpbr-renderer.md#restir-receiver-reconstruction)
now runs for glTF PBR and Standard Surface too. Each receiver uses a
tilted coat map and a metal/dielectric mix. The underlying layer includes
sheen on the two additional models. With a single delta light the
selected direction is fixed. The temporal and spatial contributions must
match fresh RGB at every pixel, while the candidate counts must increase.
After each case the same renderer switches to a PreviewSurface plane
and a finite cone whose selected UV affects the expected radiance.

Maximum absolute channel errors over 18 frames at 64×64, limit 0.00002.

| Model | Reference | Wavefront |
| --- | ---: | ---: |
| glTF PBR | 1.19e-6 | 1.19e-6 |
| Standard Surface | 9.54e-7 | 9.54e-7 |
| OpenPBR | 5.96e-7 | 5.96e-7 |

The lookdev Hydra build passed the full `lotus-renderer-restir-gpu`
test in 181.56 seconds, synchronization validation, the three
device-free Hydra material tests and the install-tree test (187.70 s).
The 115 Python tests passed.

## Internal reflection review

Accept the [sampling change](2026-12-20-standard-surface-hydra.md#sampling-inside-rough-glass).
For a transmitting Standard Surface viewed from inside (`eta < 1`),
slot 2 uses peak compensated specular colour for selection above the
roughness floor. Directional albedo still attenuates the underlying layer.
The stored receiver retains eta, alpha, colour, transmission and dimming,
so reconstruction makes the same choice. Thin walls use the exterior
index. The change to roulette also applies at the smooth limit. It keeps
the random draw, divides surviving throughput by the actual probability
and retains the depth bound. A path with throughput at least one no
longer compounds the 0.95 survival correction inside this glass.

The core headless report passed 35 checks with six install and host skips.
The BSDF test passed 4,457 configurations in 29.82 seconds. The
[scene reference](../reference/SCENE.md#materialx-openpbr) now accounts
for all 41 OpenPBR definition inputs, including inactive parameters.
