# Wavefront indirect lighting replay without reuse

LOTUS-RESTIR-GI-01 tests [the proposed depth-one term](../design/RESTIR_GI.md)
with K = 1 and W = 1. The opt-in Wavefront shade kernel repeats the three
BSDF draws and traces a second ray with the same offset and traversal.
A copy of the RNG provides the four light coordinates. The replay
reconstructs the secondary closure and evaluates MIS and visibility there.
The original path still samples direct lighting and continues with its
original state. It omits only the eligible addend. There is no reservoir
allocation, selection, history or new dispatch. A receiver bit occupies
the continuation ray's otherwise constant zero TMin slot.

## Checks

The [diagnostic script](../../scripts/gi_control.py) compares separate
linear RGB images for the original term, replay term, residual, replay
sum and ordinary Wavefront. It checks the residual against ordinary minus
original and independently adds the replay term to the residual. Each
error is the maximum absolute channel difference divided by the larger
of one and the absolute control value. The limit is 1e-5.

These single-sample checks use 64² at start 65536. The 128² Cornell
benchmark checks the complete image against a committed mean and rejects
isolated components by design. Both fixed fixtures reproduced the isolated
term exactly. The largest residual error was 4.67e-7 or less.

The [boundary probe](../../validation/gi-control.cpp) replaces the panel
with a zero-angle distant light and the red wall with a partially
transmitting mirror-smooth material. At two bounces this exercises
mixed eligibility, visibility around the blocks and delta-light sampling.
The isolated terms matched exactly and the sum differed by at most
1.50e-8. At one bounce all modes returned the ordinary image exactly.
After setting wall opacity to 0.5 at two bounces, the largest difference
from the ordinary image was below 1.50e-8.

### GI-02 follow-up

On 2026-12-26 the [static headless checks](../design/RESTIR_GI.md#static-headless-reuse-checks)
ran on an RTX A5000 with Windows x64 Release. After eight warmups, the
first Temporal sample differed from replay by at most 1.28e-7 on Cornell
and 1.79e-7 on many lights, using the scaled channel error above.
Combined matched Spatial exactly on both first samples. After four
progressive samples, all six pairs among replay and the three reuse
modes differed on each fixture. Each measured reuse frame reported
surface and reprojection timestamps. These 64² checks establish mode
selection and cold starts only. The 128² timing comparison remains open.

The [GPU reservoir checks](../design/RESTIR_GI.md#gpu-reservoir-checks)
used the same 64² single-sample settings on Windows x64 Release. The
maximum scaled error of three times the dark-source result against the
original term was 1.24e-7 for Cornell, 1.63e-7 for many lights and
4.48e-8 or less for the mixed boundary probe. The all-zero probe returned
exact black. Both new modes passed the one-bounce and fractional-coverage
bypass checks. These synthetic source tests establish no timing benefit
and do not test history. The archived GI-01 measurements predate them.

On 2026-12-26 the `stored-replay` probe used the same settings on an
RTX A5000. The maximum scaled channel error against the original term
was zero for Cornell, many lights and the mixed boundary fixture. Both
bypass checks passed. The probe used 32 bytes per primary hit in existing
path slots and added no allocation or dispatch. It tested only the
camera-to-shade transfer within one sample. Run the diagnostic command
below without `--controls` to repeat these checks without the timing campaign.

The `persistent-replay` boundary check on the same GPU used two submissions
per start (65536 and 65537), repeating the camera sample within each pair.
Both first images were black. Twice each second image matched its original
isolated term with zero scaled error. Substituting the first pair's mean
for the second pair's mean failed the gate with a scaled error of 0.372.
The one-bounce and fractional-coverage bypass checks passed. The probe
requested 48 extra bytes per pixel (192 KiB at 64²) in the path buffer
without adding a dispatch. This checks storage across submissions and
replacement on a sampling restart. It does not test moving receivers or
independent GI history resets.

### GI-02 static history resets

On 2026-12-26 a separate run of the mixed fixture on the RTX A5000
continued the two-sample progressive mean through nine temporal calls.
The sample count advanced from 3 to 11. Stream entry, a camera cut,
a changed history key and a skipped frame each produced a fresh capture.
The largest scaled error against black was below 8.95e-8. Each next
frame replayed the source, with maximum scaled error below 1.50e-7
against the original term. The extra uninterrupted replay before the
cut also passed. No validation messages were reported. The separate
sample-index restart check still matched exactly.

These calls used the same camera and random draws throughout. The test
checks whole-frame source validity independently of the progressive
sample count. It does not test reprojection or disocclusion. The buffer
size and dispatch count are unchanged from the storage probe.

## Static quality

The [fixed campaign](2026-12-25-transport-baseline.md) used the original
128² cameras, MIS, 64 bounces, three paired starts, eight warmups and two
timing repetitions. All 36 replay attempts passed with zero validation
messages. The script verifies the saved Wavefront and 4096 spp Reference
image hashes before comparison. The target averages both Reference streams.

| Fixture | spp | RGB MSE | Worst tile MSE | Maximum scaled error vs Wavefront |
| --- | ---: | ---: | ---: | ---: |
| Cornell | 4 | 0.091850 | 0.59554 | 1.93e-7 |
| Cornell | 16 | 0.022704 | 0.15855 | 1.91e-7 |
| Cornell | 64 | 0.005951 | 0.04387 | 1.20e-7 |
| Many lights | 4 | 0.472817 | 1.62254 | 2.65e-7 |
| Many lights | 16 | 0.120331 | 0.44042 | 2.39e-7 |
| Many lights | 64 | 0.029898 | 0.10768 | 2.34e-7 |

Errors are rounded up. Both 64 spp bias and tile gates passed.
The [measurements](2026-12-25-gi-control.json) include signed means,
variance, per-pass and total GPU times, clocks and pool sizes. Both first
reached the target at 64 spp. Some captures overlapped the build's GPU
regression suite. Discard these timings for performance decisions.
Repeat controls sequentially alongside any reuse measurements.

## Decision

Proceed to reuse-specific correctness checks. This result covers the
static MIS control only. The replay kernel still evaluates the ordinary
direct-light sample before dropping its owned contribution. No conclusion
about the cost of optimized replay, history validity or adoption follows.
The control does not exercise DI combinations or every layered material.

## Reproduction

Use the saved controls from the baseline report. On the Windows Release
build, after the initial ordinary build, run from the repository root.

```powershell
$core = "build/cy2026-windows-x86_64-py313-core"
cmake -S . -B $core -DLOTUS_GI_CONTROL=ON
ost build --jobs auto
python scripts/gi_control.py build/gi-run --headless "$core/adapters/headless/lotus-headless.exe" --probe "$core/validation/lotus-gi-control.exe" --controls build/gi-controls
cmake -S . -B $core -DLOTUS_GI_CONTROL=OFF
ost build --jobs auto
```

The script selects one mode per process with `LOTUS_GI_CONTROL`.
An early build sharing the experimental shader with disabled Wavefront
changed 51 of 16384 glass scene components in the bitwise agreement test.
Dedicated shader variants restored the original disabled pipelines.
The final ordinary renderer report passed 35 checks and skipped six.
