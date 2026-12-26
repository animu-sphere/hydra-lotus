# Static Wavefront GI reuse at 128²

**Stop these three candidates.** Spatial produced the lowest average
error at all three budgets on both scenes. The improvement never moved
the target to an earlier checkpoint. All three took longer than local
Replay on both scenes. On many lights, each also missed the required
20% reduction relative to Wavefront by a wide margin. The Cornell clocks
leave that comparison unresolved, but adoption requires both scenes.

## Method

LOTUS-RESTIR-GI-02 follows the [fixed comparison](2026-12-25-transport-baseline.md).
The [ownership and reset checks](2026-12-25-gi-control.md) preceded this run.
The [headless benchmark](../design/RESTIR_GI.md#static-headless-reuse-checks)
starts each measured sequence with empty GI history. Temporal reuses one
reprojected proposal, Spatial one right neighbour and Combined both.
Replay evaluates the local proposal alone.

The RTX A5000 ran driver 597.16 on Windows x64 Release with unlocked clocks.
Both static authored views used MIS, 64 bounces, one sample per frame,
eight discarded warmups and no denoising or DI reuse. Many lights used
the default 256 spheres. The two saved 4096 spp Reference images per
scene define the mean target. Their hashes and the paired Reference and
Wavefront hashes must match the [original controls](2026-12-25-transport-baseline.json).

For each scene and budget, run the six modes in table order at start
65536, in reverse at 131072 and in table order at 196608. Run each
twice in separate processes before moving on. Only one image per start
contributes to linear RGB errors. Each GPU time is the median of six
checkpoint totals, including clears and both additional metadata passes
for reuse, excluding readback. No interpolation between checkpoints.

## Results

The first qualifying checkpoint must stay below or equal to half the
frozen 16 spp Wavefront MSE through the final budget. Times in the
tables are observed GPU milliseconds. For each attempt, take the median
graphics clock during the process window, then the median across six
attempts at the qualifying checkpoint. The window includes startup and
warmup. These readings cannot establish the clock during a specific frame.
Compare two times only if the higher median is at most 1.05× the lower.

### Cornell

| Mode | MSE 4 | MSE 16 | MSE 64 | ms 4 | ms 16 | ms 64 | MHz 64 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Reference | 0.091850 | 0.022704 | 0.005951 | 0.418 | 1.666 | 6.933 | 1695 |
| Wavefront | 0.091850 | 0.022704 | 0.005951 | 1.029 | 4.181 | 17.332 | 1695 |
| Replay | 0.091850 | 0.022704 | 0.005951 | 1.139 | 4.600 | 18.708 | 1890 |
| Temporal | 0.092361 | 0.022771 | 0.005963 | 1.423 | 5.726 | 22.928 | 1890 |
| Spatial | 0.088888 | 0.022003 | 0.005766 | 1.426 | 5.648 | 22.830 | 1890 |
| Combined | 0.089477 | 0.022139 | 0.005805 | 1.475 | 5.767 | 23.325 | 1830 |

All six modes first reached 0.01135185546 at 64 spp. Spatial lowered
MSE by 3.1% relative to Replay at that budget. Temporal, Spatial and
Combined took 22.6%, 22.0% and 24.7% longer than Replay respectively.
All three comparisons with Replay pass the clock check. None of the
three comparisons with Wavefront does.

### Many lights

| Mode | MSE 4 | MSE 16 | MSE 64 | ms 4 | ms 16 | ms 64 | MHz 64 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Reference | 0.472817 | 0.120331 | 0.029898 | 0.529 | 2.150 | 8.614 | 1717.5 |
| Wavefront | 0.472817 | 0.120331 | 0.029898 | 1.514 | 6.215 | 24.242 | 1890 |
| Replay | 0.472817 | 0.120331 | 0.029898 | 1.760 | 7.227 | 29.559 | 1890 |
| Temporal | 0.475040 | 0.120515 | 0.029956 | 2.179 | 8.482 | 33.798 | 1890 |
| Spatial | 0.461519 | 0.117530 | 0.029179 | 2.021 | 8.436 | 34.748 | 1890 |
| Combined | 0.464052 | 0.118106 | 0.029334 | 2.050 | 9.017 | 33.921 | 1890 |

All six modes first reached 0.06016570601 at 64 spp. Across both scenes
there were zero target misses in twelve curves. Spatial lowered MSE by
2.4% relative to Replay at 64 spp on many lights. Temporal, Spatial and
Combined took 14.3%, 17.6% and 14.8% longer than Replay, or 39.4%,
43.3% and 39.9% longer than Wavefront. These comparisons pass the clock
check. Reference falls outside the clock tolerance here.

### Error and cost checks

All 216 attempts passed without validation messages. The two repetitions
agreed bitwise for each cell. Both controls matched their frozen hashes.
The maximum scaled Replay channel difference from paired Wavefront was
below 2.65e-7 across both scenes. Reference, Wavefront and Replay agree
at the precision shown in the control rows below.

| Scene | Mode at 64 spp | Worst 16² tile MSE | Variance | Signed mean RGB error |
| --- | --- | ---: | ---: | --- |
| Cornell | Controls | 0.043866 | 0.005851 | −0.000527, −0.000593, −0.000403 |
| Cornell | Temporal | 0.043964 | 0.005861 | −0.000505, −0.000576, −0.000394 |
| Cornell | Spatial | 0.043788 | 0.005661 | −0.000497, −0.000576, −0.000395 |
| Cornell | Combined | 0.043845 | 0.005702 | −0.000508, −0.000583, −0.000400 |
| Many lights | Controls | 0.107676 | 0.029661 | +0.000177, −0.000293, −0.000466 |
| Many lights | Temporal | 0.108243 | 0.029718 | +0.000187, −0.000244, −0.000451 |
| Many lights | Spatial | 0.106405 | 0.028978 | +0.000200, −0.000256, −0.000468 |
| Many lights | Combined | 0.106997 | 0.029119 | +0.000197, −0.000268, −0.000478 |

Every candidate passed the 1.10× worst tile and +0.001 absolute channel
mean gates. The signed means include sampling noise from three streams.
These checks cannot establish unbiasedness. Median combined surface and
reprojection costs ranged from 1.87 to 1.91 ms per 64 samples across
the six reuse curves. Those costs are already in the totals.

The [measurements](2026-12-26-gi-comparison.json) retain all budgets,
hashes, per-attempt totals, per-frame pass means, clocks and memory
observations. A null time ratio indicates an unavailable comparison.
Scene pool reservations stayed at 20 MiB. Whole-device usage peaked at
10,880 MiB during polling and includes other processes. Neither figure
measures incremental GI residency.

### Scope of the decision

Apply the [research stop rule](../design/POST_V060_STRATEGY.md#6-research-track-and-stop-rule)
to this implementation and budget. Keep the experiment opt-in and leave
ordinary MIS and Reference unchanged. No candidate advances to motion
(LOTUS-RESTIR-GI-03) or 1080p and 4K residency and bandwidth measurements
(LOTUS-RESTIR-GI-04). Those P1 checks were conditional on a surviving
candidate. Motion quality and the 128 extra bytes per pixel limit remain
unverified. This result covers only the fixed one-bounce replay term,
two static scenes and three checkpoints.

## Reproduction

Use the saved [baseline captures](2026-12-25-transport-baseline.md#reproduction)
in `build/gi-controls` and an empty destination. The renderer came from
`a1e1c29` with `LOTUS_GI_CONTROL=ON`. The executable SHA-256 was
`21951b71f21d6d25072c3839bd70840678307f46fe80eaed43d50250de839552`.
The [comparison script](../../scripts/gi_compare.py) is in `01d3290`.
Let the build's renderer report finish before starting the campaign.

```powershell
$core = "build/cy2026-windows-x86_64-py313-core"
cmake -S . -B $core -DLOTUS_GI_CONTROL=ON
cmake --build $core --target lotus-headless lotus-gi-control
python scripts/gi_compare.py build/gi128 --controls build/gi-controls --headless "$core/adapters/headless/lotus-headless.exe" --label a1e1c29-Release
python scripts/gi_compare.py build/gi128 --controls build/gi-controls
cmake -S . -B $core -DLOTUS_GI_CONTROL=OFF
cmake --build $core --target lotus-headless
```

Run these commands in a configured MSVC developer shell. The second
Python invocation repeats only the reduction. Keep the raw PFM files,
frame reports and telemetry in the capture directory.
