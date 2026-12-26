---
status: proposed
owner: hydra-lotus
---

# ReSTIR GI transport contract

LOTUS-TRANSPORT-01 defines an opt-in Wavefront experiment. The question
is whether reusing choices for one indirect lighting term can reduce noise
enough to pay for tracing secondary rays again. Reference stays unchanged.
The control uses the same camera samples, bounce limit and light sampler.

The [static comparison](../reports/2026-12-26-gi-comparison.md) bounds
the conclusion to this term, proposal count and reuse rule. A different
estimator needs its own contribution ownership check and fixed comparison
before motion or high-resolution studies. The [path guiding assessment](../reports/2026-12-26-path-guiding.md)
considers changing the continuation density separately from replay.

## Contribution ownership

In [ScatterPath](../../backend/vulkan/shaders/common/transport.slang),
depth zero is the camera hit x. Replace only the throughput-weighted
`DirectLight` addend at depth one (hit y) reached by a continuous reflection
at x. Require light sampling, at least one light entry, a bounce limit
above one and an opaque, non-transmitting x outside any medium. Bypass
the experiment entirely when these preconditions fail.

Also bypass scenes where any intersection can have fractional coverage.
Even a rejected foreground hit can consume an extra random draw in
[scene traversal](../../backend/vulkan/shaders/common/scene.slang)
before an opaque y. The seven coordinates below cover deterministic
cutouts, but cannot reproduce stochastic coverage along that ray.

Use the reconstructed [Material IR v2](MATERIAL_IR_V2.md) closure and the
[BSDF API](BSDF_API.md) in the hit's shading frame. Apply eligibility
after texture evaluation. If a closure cannot prove the conditions below,
keep its term on the ordinary path.

| Event | Owner |
| --- | --- |
| Continuous diffuse or glossy reflection at x and opaque y with continuous reflection | GI, including opaque layered mixtures and coats with their own normals |
| Either closure has any delta, transmission or partial coverage component, even if reflection was sampled | Ordinary path, including medium updates and attenuation |
| Failed sample, wrong geometric side, miss or no scattering at y | Zero GI term. Preserve ordinary termination and miss handling |
| Camera emission, primary NEE or ReSTIR DI, crossed lights, found emission at y or later, all deeper scattering | Ordinary path with its original MIS weights |

Continue the original path using its original BSDF sample and RNG sequence.
Consume the original four light draws wherever `DirectLight` would draw
them. Suppress the ordinary addend **only** for an eligible original
event. The GI estimate is evaluated for every qualifying x, even when
the original ray misses or finds an excluded y. Each replay tests its
own y and contributes zero on exclusion. Never launch ordinary fallback
paths for replayed candidates. Thus for the original term D and eligibility
indicator I the ordinary estimate retains (1 − I)D and GI estimates E[ID]
conditional on x. Gating the whole reservoir on the original y would
apply the selection twice.

## Measure and weights

Reuse random choices in the unit cube. A fresh proposal u contains three
uniform BSDF draws and four uniform light draws, with joint density one
against seven-dimensional volume. Complete unused coordinates from an
independent stream without advancing the path RNG. Replay u unchanged
at the destination x, so the shift Jacobian is one. Trace to the new
first hit with the ordinary offset, sidedness and intersection rules.
Reconstruct y and sample the light there. No source direction, surface
area density, radiance or visibility transfers.

For an eligible replay define the unshadowed RGB value

```text
B(u) = throughput_x * sample_x.weight * BsdfEvaluate_y(wo, wi)
       * light.radiance * mis / light.pdf
F(u) = B(u) * ShadowTransmittance(shadow)
```

Use the same validity checks and shadow segment as `ShadowedLight`.
The medium factor is unity here. The BSDF value includes the cosine.
Keep the returned component or mixture weight at x without another
division by its PDF. At y use the light's solid-angle PDF and the power
heuristic against the full `BsdfPdf`. For a delta light use its sampling
mass and MIS weight one. These factors already account for mapping the
uniform draws through the samplers. Preserve the complementary BSDF-hit
weight on the original continuation.

1. For the no-reuse control return F directly using the original draws.
   A one-entry reservoir must reproduce it, including zero.
2. For reuse, construct each source reservoir from a fixed K independent
   fresh draws (including the original). Select proportional to
   h = max(abs(B.r), abs(B.g), abs(B.b)) + ε, with a fixed positive
   finite ε in scene radiance units. Set B to zero for null events.
   Store selected u and W = sum(h) / (K h_selected). Even a source
   with all null events exports a uniform draw. K = 1 gives W = 1.
3. Merge the local source and accepted sources at the destination.
   Recompute B for each. Select with weights a = W * max(abs(B.rgb))
   using the largest channel magnitude. For N sources return
   F_selected * sum(a) / (N * max(abs(B_selected.rgb))).
   Count zero weights in N. Return black if all vanish. Trace the
   selected shadow at the destination even on a temporal match.

Conditioned on the inputs, final selection averages W times destination F.
Taking the source selection expectation cancels h and gives the mean
over its K uniform proposals. The positive floor preserves support when
a dark source maps to a bright destination. Use independent selection
draws and choose source addresses before inspecting proposal values.
No extra bias is intended relative to the finite-depth baseline. Reuse
can correlate pixels and frames, and a poor target can amplify variance.
Clipping W, dropping dark sources or reusing stale visibility can bias
the result. Count non-finite weights as validation failures.

## Lifetime and checks

Wavefront owns two per-view, per-pixel buffers of fresh source records
(u, W, K, validity, frame and scene generation, receiver identity, depth
and geometric normal). Finish all fresh writes before spatial reads.
Use a fixed neighbour pattern in the current buffer and at most one
reprojected previous-frame source. Reject out-of-bounds, disoccluded,
incompatible or stale receivers using only primary data. Never export
merged results. Swap after reads complete and expire after one frame.

Invalidate on camera cuts, missing reprojection, scene edits including
geometry, materials and lighting, resolution or sampling changes, mode
switches and explicit resets. For continuous camera motion require a
matching primitive and consistent reprojected depth and normal. Release
storage when disabled. Keep GI validity and allocation separate from
radiance accumulation, SVGF and DI. Clearing accumulated colour for a
camera move alone does not validate or invalidate a GI match.

Before reuse, compare the isolated term and residual against ordinary
Wavefront with identical draws, including mixed eligible/excluded hits,
occlusion, delta lights and bounce limits one and two. Check the sum
against independent converged Reference images. Test dark-to-bright
replay, all-zero weights and forced history resets. Record per-pass GPU
time, debug AOVs and buffer costs. Stop on double counting, lost support,
unexplained bias or failed invalidation. Freeze K, ε, receiver tolerances
and numerical gates in the experiment brief before measurement. Apply
the [research stop rule](POST_V060_STRATEGY.md#6-research-track-and-stop-rule)
if equal-quality gains fail to cover replay and storage costs.

### CPU checks for the fixed experiment

With `LOTUS_GI_CONTROL=ON`, build `lotus-gi-reuse-test` and run
`ctest --test-dir <build> -R lotus-renderer-gi-reuse --output-on-failure`.
The [test](../../validation/gi-reuse-test.cpp) supplies synthetic RGB values
for the [fixed experiment](../reports/2026-12-25-transport-baseline.md).
It uses the expected depth in the source camera as the denominator for
relative error. Scene generation covers geometry, materials and lighting.
Sampling generation covers estimator and sampling changes. Reset on disable.
The caller must check bounds and supply valid reprojected receiver data.
GPU traversal, reprojection and buffer lifetime still need independent checks.

### GPU reservoir checks

Run [gi_control.py](../../scripts/gi_control.py) with the headless renderer
and boundary probe from the same opt-in build as in the
[control instructions](../reports/2026-12-25-gi-control.md#reproduction).
The split checks include a same-pixel storage probe, `stored-replay`.
After a primary hit the camera kernel copies the RNG, skips the four
primary MIS draws and writes the three BSDF coordinates, W = 1 and four
light coordinates into the unused origin and throughput sections of the
path slot. K = 1 is implicit. The first shade reads both sections before
any continuation can overwrite them. For eligible receivers it checks
W against one and all seven draws against the ordinary stream, including
coordinates that produce null events. A mismatch emits a bright diagnostic.
Replay from the stored values must match the original isolated term within
the same scaled channel tolerance of 1e-5.

Two more modes use synthetic source targets in three slots (7, 0, 7 before adding
the floor). The outer slots replay to null. In `dark-replay` the middle
slot uses the original seven coordinates at the receiver. Evaluate its
unshadowed target before selection and trace visibility only if selected.
All three slots count, so three times the result must match the original
isolated term within the scaled channel tolerance of 1e-5.
The boundary probe also runs `zero-replay`, forcing all destination targets
to zero and requiring exact black. The general benchmark rejects black
images. Invalid reservoir updates emit a bright diagnostic value.

Two deterministic probes use the same source targets but make the last
slot compete with the middle one. For the original unshadowed maximum
channel magnitude t, the destination targets are (0, t, 3t). The last
slot shares the original shadow segment and returns three times the
original contribution in GBR order. For t > 0 its replacement probability
is 3/4. The shader checks the selected slot and the script checks the
image against the isolated term at the same 1e-5 tolerance.

| Mode | Last draw | Selected slot (zero-based) | Normalization | Expected RGB |
| --- | --- | --- | --- | --- |
| `retain-replay` | 0.76 | 1 | 4/3 | 4/3 × original RGB |
| `replace-replay` | 0.74 | 2 | 4/9 | 4/3 × original GBR |

Both modes require black for t = 0. These synthetic candidates check
selection and normalization only. They share a path and do not measure
the distribution of independent proposals.

The boundary probe also runs `persistent-replay` across two calls to
`RenderScene` without an intervening scene upload. This mode adds three
16-byte sections per pixel to the Wavefront path buffer. On the first
submission, eligible primary hits save the seven coordinates, W and the
instance, primitive and barycentrics. The isolated output must be black.
On the second submission the probe repeats the same camera sample,
checks the hit and proposal against the new path and replays the saved
coordinates. Twice the accumulated mean must match the original term.
Changing the starting sample index repeats the pair with fresh records.

The host chooses capture or replay using a separate source key. It records
the view, windows, scene generation, sampling settings, light crossing
method and whether the call belongs to a temporal stream. Publish the key
after the submission fence signals. Discard it when the path buffer is
destroyed or the temporal stream loses its previous frame. The probe
assumes identical coverage and only reads eligible slots.

The `--pairs` sequence repeats the black capture and replay comparison
after restoring opaque coverage, removing geometry, editing a material,
changing light intensity, translating the camera and changing bounce
count. Switch to BSDF sampling and back to MIS, then to Reference and
back to Wavefront. Require agreement between the two bypass images in
each disabled mode and fresh captures on return. Change the data window,
display window and target width (64 to 72) separately. Match each replay
to the original term rendered with that edit at the expected extent.

After the first pair, `--history` makes 15 calls while progressive
radiance continues. Temporal entry, a camera cut, a history key change,
a frame gap, a light crossing method change, an ordinary submission and
temporal re-entry each require a black capture followed by replay.
Keep the temporal indices consecutive across the two ordinary calls
and check the explicit reset reason on return.
A further uninterrupted replay before the cut checks that a
valid source survives more than one read. Recover each contribution from
successive means as n × mean(n) − (n − 1) × mean(n − 1). Check it against
black or the original term at the same 1e-5 threshold. Camera motion still
forces a fresh capture in this same-pixel mode.

The separate `reproject` probe runs `--motion` with centred camera rays.
It initializes a 16-byte slot and identity record per pixel, including
misses. Eligible receivers also write a 16-byte geometric normal and
source-view depth. The second temporal submission transforms eligible
hits by the previous
Vulkan world-to-clip matrix and inverts the unchanged viewport mapping.
Check clip and data bounds before loading the source. The diagnostic
image returns the stored one-based coordinates and receiver status, or (0, 0, 2)
outside. The previous off-axis projection shifts every point by (+12, +8)
pixels at 64×64. Both projections include the same quarter-pixel offset
to keep rays off shared triangle edges. The lookup consumes the capture.

Check every reported address and status. Source columns modulo eight
select an unmodified record, invalid flag, changed instance, changed
primitive, +1.1% depth, normal cosine 0.94, −0.9% depth or normal
cosine 0.96 respectively. Expect statuses (1, 3, 4, 5, 6, 7, 1, 1).
Require all eight cases and outside coverage. Compare against expected
depth in the previous view with 1% relative tolerance and require a
normal dot product of at least 0.95.

The third frame must capture again because the lookup consumed the
source. Interrupt that capture with an ordinary call and verify that
the temporal stream resumes without previous metadata. Both the
interruption and resumed capture must be black. The next lookup must
reproduce the first diagnostic image exactly.

### Wavefront proposal reuse

With `LOTUS_GI_CONTROL=temporal-reuse`, a one-sample temporal Wavefront
call with MIS and deterministic coverage can reuse actual proposals.
The camera kernel clears validity even on misses and writes eligible
fresh hits before the existing camera-to-shade barrier. Each 64-byte
record stores slot, instance, primitive, validity, geometric normal,
linear depth, seven uniform draws and W = 1. K = 1 is implicit. The
two device buffers alternate only after the submission fence signals.
The host owns the frame and scene identity for each complete image.

Shade uses the ordinary jittered ray. It reprojects the current hit,
checks the previous receiver and replays accepted coordinates at the
current closure. The local candidate always participates, including
when it misses. Stream the unshadowed maximum absolute RGB channel
with unit proposal density and a separate selection RNG. Trace only
the winning shadow segment for the GI estimate. Keep the ordinary
continuation and residual unchanged. No merged result enters history.

The `--reuse` check alternates the two off-axis cameras with progressive
colour restarting on every move. Compare a cut with ordinary Wavefront
at the 1e-5 gate. Require visible changes in both directions, no changes
outside the previous image and exact replay after restarting the pair.
This exercises record exchange and recovery, without claiming convergence
or a timing improvement.

The same renderer can select Temporal, Spatial or Combined with the
private [mode control](../../backend/vulkan/gi_reuse.hpp). Spatial reads
one fresh right neighbour inside the data rectangle. Check its identity,
depth and normal in the current view. Combined streams the local proposal,
then the accepted spatial and temporal proposals, in that order. A mode
change drops the previous source before the next read. Selecting the
current mode again preserves it. Spatial never publishes temporal history.

The probe visits all six directed mode changes without intervening cuts.
A first Combined image must equal Spatial, and a first Temporal image
must equal the local control. A second Combined frame must differ from
both single modes. Check the rightmost column against the local control
to catch row wrapping.

The `gi.sources` residency group counts the dedicated Vulkan device
allocations including alignment. Temporal and Combined hold two records
per pixel. Spatial keeps only the fresh image and releases the second
buffer on entry. Passing `std::nullopt` to `SetMode` frees both buffers
immediately. An ineligible render also drops them. Re-enabling allocates
on the first eligible frame and starts with no readable history.

The probe queries residency before and after each transition, including
disable without drawing and bypass through BSDF sampling. Require zero
allocations and zero bytes while disabled. Compare the next two images
after each restart with the cold and warm controls.

In the 64×64 boundary run, the two allocations totalled 524,288 bytes.
Spatial held one allocation of 262,144 bytes. Both explicit disable and
BSDF bypass returned the group to zero bytes. This checks the lifetime
of the proposal buffers only. Measure full renderer residency separately
at the campaign resolutions.

### Static headless reuse checks

With `LOTUS_GI_CONTROL=ON` at build time, set the process variable
`LOTUS_GI_CONTROL` to `temporal-reuse`, `spatial-reuse` or `combined-reuse`
for a static Wavefront MIS benchmark. The headless adapter submits one
metadata-only temporal frame per sample. Raw colour accumulates progressively.
The first measured frame and each independent variance batch start with
a camera cut so that warmup proposals cannot enter the measured sequence.

The measurements identify the mode in `gi_reuse`. The `gpu_frame_ms` series
includes the sample pass and the two metadata passes, also reported as
`gi_surface_gpu_ms` and `gi_reprojection_gpu_ms`. Count these once. Spatial
uses the same metadata path even though it reads only fresh proposals.
The Wavefront kernel breakdown covers the sample pass alone.

[gi_control.py](../../scripts/gi_control.py) checks both fixed fixtures at
64² with eight warmups and sample start 65536. At one sample, compare
Temporal with replay at the 1e-5 gate and Combined with Spatial exactly.
At four samples require pairwise differences above 1e-5 among all four
images to detect a bypassed mode. These are dispatch and history checks.
Use the [fixed protocol](../reports/2026-12-25-transport-baseline.md)
for quality and timing decisions.
