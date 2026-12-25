# Indirect lighting experiment and controls

LOTUS-TRANSPORT-02 freezes this protocol before candidate measurements.
Under the [transport contract](../design/RESTIR_GI.md), neighbouring
and previous receivers may share useful secondary light choices. The
hypothesis is that the reduction in noise pays for replay on both
colour bleeding and a large light set.

## Fixed budget

Use only the [fixed benchmarks](../reference/SCENE.md#fixed-benchmarks)
`cornell-v1` and `many-lights-v1` (default 256 spheres), static authored
cameras, 128², 64 bounces, one sample/frame, MIS, no DI reuse or filter.
Use Windows x64 Release, RTX A5000, driver 597.16, unlocked clocks.
Run sequentially, eight discarded warmups per process. Average two
4096 spp Reference images starting at 0 and 4096 for the target.
Require their mutual RGB MSE / 4 (estimated target noise) to be at most
5% of 64 spp Wavefront MSE. Otherwise defer that fixture.

For Reference, Wavefront, no reuse, spatial, temporal and combined,
use 4, 16 and 64 spp with paired starts 65536, 131072 and 196608.
Repeat each twice for timing only. No tuning sweep. Measure raw linear
RGB MSE averaged over streams, worst mean MSE over aligned 16² tiles,
signed channel means of the error and mean per-component sample variance
across streams. Bias estimates include finite sampling noise. Use median
total GPU ms across six attempts at the first checkpoint meeting and
staying below half the fixture's 16 spp Wavefront MSE. Count misses
explicitly. Include all replay passes and history initialization.

## Decision gates

Use K = 1, ε = 0.0001, one right neighbour without wrapping and at most
one nearest reprojected receiver. Require matching instance and primitive,
relative linear depth difference ≤ 1% and geometric normal dot ≥ 0.95.
Run the contract checks before reuse. Require isolated, residual and
summed no-reuse absolute channel errors ≤ 1e-5 × max(1, |control|).
Stop on any contract failure, non-finite result or unexplained bias.

At 64 spp require each absolute signed channel mean ≤ the corresponding
Wavefront magnitude + 0.001 and worst tile MSE ≤ 1.10× Wavefront.
Require ≥ 20% less time to target than Wavefront on both scenes and
≤ 128 extra resident bytes/pixel including both histories. Defer timing
claims unless median measured graphics clocks agree within 5%. Stop
if no mode improves time on either scene under comparable clocks.
Defer mixed results. Adoption also requires the roadmap's motion,
residency and regression review. Keep this campaign outside CI.

## Reproduction

Run from the root on revision `80b95df` with the
[campaign script](../../scripts/transport_baseline.py) from this report.
The measured headless executable had SHA-256
`49a97e4ec6155960abccd80677a80523a2375d173765f9e4c3794059a15293c6`.

```powershell
ost build --jobs auto
$exe = "build/cy2026-windows-x86_64-py313-core/adapters/headless/lotus-headless.exe"
python scripts/transport_baseline.py build/gi-controls --headless $exe --label 80b95df-Release
python scripts/transport_baseline.py build/gi-controls
```

The first Python command needs a fresh directory and nvidia-smi.
The second repeats just the reduction. Keep the generated PFM files,
frame populations and logs there. The [summary](2026-12-25-transport-baseline.json)
lists image hashes in start order and attempts in start then repeat order.
Each attempt gives total GPU ms for the checkpoint and, for Wavefront,
mean ms per frame for camera, intersect, shade and tail. Reference has
a single timed sample pass. Frame timestamps include clears and exclude
readback. Process-window median graphics MHz and whole-device maximum
MiB come from 100 ms requested polling, including startup and warmup.
They cannot establish frame clocks or renderer peak residency.

## Control results

All 76 attempts passed with zero validation messages. Both repetitions
and both integrators gave identical PFM hashes at all 18 paired points.
The two high-sample streams estimate target noise at 0.00004163 for
Cornell and 0.00024117 for many lights, respectively 0.70% and 0.81%
of the 64 spp errors. Both pass the 5% gate.

| Scene | spp | RGB MSE | Worst tile | Variance | Reference ms | Wavefront ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Cornell | 4 | 0.091850 | 0.59554 | 0.096724 | 0.402 | 1.058 |
| Cornell | 16 | 0.022704 | 0.15855 | 0.023303 | 1.715 | 4.229 |
| Cornell | 64 | 0.005951 | 0.04387 | 0.005851 | 6.680 | 17.108 |
| Many lights | 4 | 0.472817 | 1.62254 | 0.472883 | 0.534 | 1.530 |
| Many lights | 16 | 0.120331 | 0.44042 | 0.120071 | 2.159 | 5.841 |
| Many lights | 64 | 0.029898 | 0.10768 | 0.029661 | 8.391 | 24.236 |

Both controls first met the fixed MSE targets (0.01135185546 and
0.06016570601) at 64 spp. The table gives observed checkpoint times
without interpolation. Scene pools reserved 20 MiB throughout the
paired runs. Device usage reached 6312 MiB. At 64 spp median clock
observations were 1792.5 vs 1725 MHz and 1852.5 vs 1860 MHz respectively.
The many-light 4 and 16 spp clock pairs differed by over 5%. Treat
these as descriptive timings only and repeat controls alongside candidates.
These runs establish the static comparison only. They provide no evidence
yet for adopting reuse.
