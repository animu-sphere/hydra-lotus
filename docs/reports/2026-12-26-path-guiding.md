# Path guiding feasibility

**Defer implementation to Renderer Phase 9.** LOTUS-GUIDING-01 reviewed
the Wavefront estimator and the [static controls](2026-12-25-transport-baseline.md).
Neither control separates variance due to the first continuation direction
from noise in light selection. The [reuse comparison](2026-12-26-gi-comparison.md)
tested a different estimator. No guide was trained or timed.

## Where a guide could pay

In Cornell, a receiver behind a block may get most of its indirect light
from a small illuminated patch of coloured wall. A broad reflection proposal
can miss that patch repeatedly. The same problem arises in an interior lit
through a narrow opening. The [many-light scene](../reference/SCENE.md#fixed-benchmarks)
keeps the blocks but replaces the panel with 256 spheres. It tests whether
the benefit survives noise in the secondary light sample. Guiding the
first bounce cannot choose a better light at the second.

The fixed target is half the 16 spp Wavefront MSE. With equal cost per
sample plus guide overhead, the candidate needs to reach it by 16 spp
instead of 64. At 16 spp that means halving MSE despite spending four
samples on unguided training. Using the recorded 64 spp Wavefront
medians, the illustrative time ceilings are 13.69 ms for Cornell and
19.39 ms for many lights (80% of 17.108 and 24.236 ms). Recompute
these ceilings from concurrent controls in the same campaign.

Before building a sampler, measure how much error the
first direction can explain. Group independent Wavefront samples by
direction at each pixel and estimate the variance of the conditional
mean of the secondary direct contribution, correcting for within-bin
noise. Defer if the signal is unresolved. A strong signal warrants a
trial but does not predict the gain from sharing bins across pixels.

## One bounded trial

Use opt-in headless Wavefront with continuous reflection only at the
primary vertex. Leave mixed delta, transmission and all later vertices
on their original sampling paths. Share a histogram per 16×16 screen
tile. Split world azimuth and direction z into four equal intervals each.
Each of the 16 bins covers Ω = 4π/16 steradians. Sample a bin by its
normalized mass and draw uniformly in azimuth and z inside it.

For the first four accumulated frames use the BSDF alone. Then use
`q(w) = 0.5 p_bsdf(w) + 0.5 mass[bin(w)] / Ω` for either draw.
Empty tiles stay BSDF-only. Keep the existing side checks and count
invalid draws as zero without resampling. The BSDF branch preserves
support even when training misses a bright direction.

In [transport.slang](../../backend/vulkan/shaders/common/transport.slang),
divide the cosine-weighted `BsdfEvaluate` by q for both branches.
Use the same frozen q at the NEE direction in the power heuristic and
store q at the sampled direction in `lastPdf` for emitter, analytic
light and environment hits. Preserve delta light weights and the
[Wavefront](../../backend/vulkan/shaders/wavefront/wavefront.slang)
unweighted sentinel. Check density normalization, agreement of sampled
and evaluated PDFs, complementary MIS weights and BSDF-only replay
before timing. Test a bright bin across a tile boundary and an empty tile.

Record one bin index and the luminance of the throughput-weighted
secondary NEE contribution per pixel, including zeros for terminated
paths. This already includes the primary proposal division. Sum in
pixel order into cumulative bins and normalize after every four frames.
Publish only to future frames. Reset on every new sequence or scene,
camera or sampling change. At 128², two float tables need
64 × 16 × 2 × 4 = 8192 bytes and the records need 131072 bytes.
The 8.5 bytes/pixel estimate excludes allocation padding, scratch and
diagnostics. Measure peak additional residency including all three.

## Cost and decision

Reuse the [fixed budget and gates](2026-12-25-transport-baseline.md#fixed-budget)
for Cornell and many lights, including the hardware, streams, target
noise check and clock tolerance. Compare Reference, Wavefront and one
guided mode at 4, 16 and 64 spp with three starts and two timings each
(108 attempts). Discard process warmup and clear all learned state.
Charge initialization, the four training frames, record writes and
every update to total GPU time. Save per-pass timestamps, a guide mass
debug AOV and peak allocation evidence. Keep this outside CI.

Stop for failed estimator checks, non-finite output, unexplained bias
or failed signed-error or worst-tile gates. Require the same sustained
raw RGB MSE target, at least 20% lower median time than Wavefront on
both scenes and at most 128 additional resident bytes/pixel. Stop if
neither scene benefits under comparable clocks. Defer mixed or incomplete
evidence. A pass qualifies only for motion, residency and regression
review before adoption. Keep the fixture set fixed.
