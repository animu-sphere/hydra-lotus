# Standard Surface renderer checkpoint

2026-12-17, LOTUS-MATERIALX-07. See the [design and acceptance criteria](../design/STANDARD_SURFACE.md#9-acceptance-for-lotus-materialx-07).
The renderer accepts Standard Surface directly. Hydra still translates
Standard Surface networks to the older Preview subset. The production
reader and fixture migration must land together.

## Renderer checks

Windows x64 Release, lookdev renderer-hydra2, NVIDIA RTX A5000, driver
597.16. Rebuild from clean objects when switching material layouts.
Objects compiled with the previous variant size caused invalid model tags
and access violations in the incremental build.

- All 42 fast tests passed. The BSDF test took 26.80 seconds. The BSDF probe ran 477 Standard Surface
  configurations. Its largest furnace error was 0.0172, its largest excess
  over one outside the furnace 0.00436, its definition error 0.00371 and
  its stored-closure error zero. The fixed and compact builders gave equal
  values and densities at the sampled directions.
- The GPU readback check writes distinct constants and bindings in all 20
  slots. It checks the material and resident texture contents after upload.
- The 72 furnace cases covered both integrators and both sampling modes.
  The largest absolute difference from the expected mean was 0.0025.
- Coated emission passed for a direct view at three angles and for the
  diffuse receiver against double-precision quadrature. The smooth glass,
  mirrored solid, index-matched wall and white furnace checks passed.
  The rough solid sphere at roughness 0.5 returned 0.6829, a loss of
  0.3171 in both BSDF and MIS sampling.
- The dedicated `lotus-restir-gpu-test <shaders> <images> --standard-only`
  check passed with temporal and spatial reuse in both integrators.
  The full ReSTIR suite was interrupted during the change of builder.

## Rough solid refraction

Worst losses across the CPU probe's outgoing directions, excluding partial
internal reflection cases as in the probe.

| Case | Roughness 0.1 | Roughness 0.6 |
| --- | ---: | ---: |
| Entering | 0.0004 | 0.0594 |
| Leaving | 0.0223 | 0.3159 |
| Extra roughness 0.3 | 0.0061 | 0.1966 |
| Specular 0.5 | 0.0001 | 0.0651 |

## Cost and remaining evidence

The GPU material record grew from 144 to 192 bytes. The stored surface
grew from 160 to 208 bytes. The two-frame history costs another 96 bytes
per pixel, for 768 bytes with temporal reuse and readback and 928 with
spatial reuse and readback.

The first compact builder crossed the 50% renderer creation threshold.
The scene now assigns six fixed slots and shares evaluation and sampling
with glTF. The first fixed build reduced fragment SPIR-V from 3,667,164 to
3,516,940 bytes and compute SPIR-V from 1,703,796 to 1,664,772 bytes.
The previous glTF build used 2,132,032 and 1,099,644 bytes respectively.

An isolated single launch of the same renderer with the previous and
first fixed shader sets took 11.02 and 21.07 seconds with the default
Vulkan layer settings. With the validation layer filtered out the times
were 0.30 and 25.52 seconds. Driver cache state was uncontrolled. These
measurements leave startup cost open. Repeat with matched caches and
measure the fixed benchmark frame times before acceptance.

## Image regression

The first fixed build differed in six glTF extension images by up to
5.76e-6 per channel. Returning the reflected direction before calculating
the thin-wall and solid refraction cases in `SampleDielectric` restored
byte identity. Final SPIR-V sizes were 3,517,080 and 1,665,052 bytes.

All 83 headless PFM files matched the previous core executable's output
by SHA-256 after rerendering both on the same machine. All 13 material
fixtures also reproduced their committed reference samples bit for bit.
The headless report had 33 passes and six skips for the install tree and
separately tested Hydra host checks. No reference was replaced.

Still outstanding are the Hydra reader and its diagnostics, the textured
fixture and three migrated mirrors with their references, the card-level
comparison, full regression evidence and the local asset survey.
