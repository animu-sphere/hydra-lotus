# Renderer creation with per-pass shaders

2026-12-18. Follow-up to the [Standard Surface checkpoint](2026-12-17-standard-surface-renderer.md).
Windows x64 Release, lookdev renderer-hydra2, RTX A5000, driver 597.16.

## Where the time went

The old path supplied a 3,517,080-byte fragment module to 15 graphics
pipelines and a 1,665,052-byte compute module to four compute pipelines.
Specialization constant 0 selected the work at pipeline creation. Timing
just the Vulkan calls on one launch gave 3.16 s for camera, 3.08 s for
depth and 2.75 s for resolve. Even these small passes paid seconds before
the first frame. With pass selection in Slang, the camera fragment module
is 14,800 bytes. A prototype took 0.048 s for camera and 0.040 s for depth.

The build now emits 14 vertex/fragment pairs and four compute modules.
Vertex outputs match the surviving inputs of each fragment pass. The
camera and depth pipelines share pass 0. The 14 fragment files total
3,621,496 bytes, the vertex files 14,680 bytes and compute 1,693,964 bytes.
The trade-off is more files and more build steps. All pipelines still
exist before the first draw.

## Timing

Time CreateOffscreenRenderer with a steady clock. Supply ShadersIn for
the new layout. For the old layout, override its scene vertex, fragment
and wavefront paths with the three original files from 9200687. Check
ray-query support and destroy each renderer before the next call.
Run new, old, new, old, new in one process, then repeat in a fresh process
with VK_LOADER_LAYERS_DISABLE set to VK_LAYER_KHRONOS_validation.

| Layer configuration | First new | First old | Second new | Second old | Third new |
| --- | ---: | ---: | ---: | ---: | ---: |
| Default validation, seconds | 18.781 | 94.984 | 0.793 | 31.365 | 0.419 |
| Validation filtered out, seconds | 0.331 | 0.351 | 0.174 | 0.356 | 0.160 |

Compare the second creation of each layout within a row. With validation
enabled, repeated creation fell from 31.36 s to 0.79 s. The smaller
difference without validation is consistent with driver caching. Driver
caches were not cleared and some builds and tests overlapped the run.
The first observations do not measure controlled cold starts. These
numbers do not establish the fixed benchmarks' GPU frame times.

## Checks

All 32 indexed modules passed spirv-val for Vulkan 1.3. Headless reported
33 passes and six skips for install-tree and Hydra checks run separately.
Synchronization validation reported no messages. All 83 regenerated PFM
files matched the previous checkpoint's baseline by SHA-256. No reference
was updated.

All 42 fast tests, 13 release script tests, the full ReSTIR GPU test,
synchronization validation, Hydra integrator and material fixture checks
(CPU and GPU), and the install-tree smoke test passed. The new Standard
Surface fixture awaits Hydra translation and reference registration, so
the image checks here cover the existing fixtures.
