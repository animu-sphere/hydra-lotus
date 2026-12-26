# Current

The only active task checklist. Phase/release status and targets belong in
[the canonical table](README.md#status-at-a-glance); priorities are defined
by the [development strategy](../design/POST_V060_STRATEGY.md).

## Execution order

The [MaterialX Shading Models milestone](../releases/v0.10.0.md) is closed.
The [release review](../reports/2026-12-25-v0.10.0-release-gate.md) records
the mixed-material cost and the limits of the clock comparison.

### Advanced Transport Foundation (v0.11.0 proposal)

The [candidate direction](README.md#later-directions-and-entry-conditions)
is a bounded ReSTIR GI evaluation (Renderer Phase 7) with an optional path
guiding study (Renderer Phase 9). The release target remains tentative.
P0 tasks are required for this proposal. Run P1 experiments only while the
evidence supports continuing. P2 is optional. A documented negative result
can close the evaluation.

The [no-reuse control](../reports/2026-12-25-gi-control.md) passed the
[fixed correctness gates](../reports/2026-12-25-transport-baseline.md).
Repeat its timings sequentially with the reuse candidates.

- [ ] **LOTUS-RESTIR-GI-02 — Compare reuse modes (P1).**
  The [CPU oracle](../../backend/vulkan/gi_reuse.hpp) and its
  [opt-in test](../../validation/gi-reuse-test.cpp) cover K=1 selection,
  zero weights, receiver compatibility and forced history resets.
  The [GPU probes](../design/RESTIR_GI.md#gpu-reservoir-checks) cover
  same-pixel storage, dark-to-bright replay, zero weights, competing
  synthetic positive weights and static-view history resets while progressive
  radiance continues. An off-axis camera pair checks reprojection and
  out-of-bounds rejection. Injected receiver changes check validity,
  instance, primitive, depth and normal per pixel. The probes check
  expiry and recovery after stream interruptions, scene edits, changes
  to sampling, windows and resolution, and bypass through BSDF sampling
  or Reference. [Proposal reuse](../design/RESTIR_GI.md#wavefront-proposal-reuse)
  evaluates accepted temporal and right-neighbour proposals. The same
  renderer checks all six transitions among temporal, spatial and combined
  reuse. Allocation checks cover spatial-only storage, explicit disable,
  sampling bypass and re-enabling with empty history.
  The [static headless checks](../design/RESTIR_GI.md#static-headless-reuse-checks)
  exercise cold starts and progressive reuse on both fixtures at 64².
  Measure temporal and spatial reuse separately, then together, against the
  no-reuse control. Verify invalidation and stop candidates whose gains do
  not justify their cost.
- [ ] **LOTUS-RESTIR-GI-03 — Check surviving candidates in motion (P1).**
  Report bias, variance and local errors alongside ghosting, temporal
  stability and recovery after camera, object and lighting changes.
- [ ] **LOTUS-RESTIR-GI-04 — Measure reservoir costs (P1).**
  Measure incremental reservoir and history residency and bandwidth at
  1080p and 4K. Compare compression or CPU/GPU layout changes only where
  measurements justify them.
- [ ] **LOTUS-GUIDING-01 — Assess path guiding feasibility (P2).**
  Identify difficult indirect-lighting cases and outline sampling, PDF/MIS
  handling and a comparison that includes training warmup, updates and guide
  memory.
- [ ] **LOTUS-TRANSPORT-03 — Decide and review the release (P0).**
  Apply the decision criteria below. Report quality, performance, memory,
  limitations and the decision for each experiment. Explain skipped and
  stopped work. Complete regression checks, update the roadmap, changelog,
  release record and relevant design and reference documents, and save
  build, test, validation and release evidence.

### Measurement protocol

Keep experiments opt-in and host-independent. Run primarily headless.
Instrument each new GPU pass with timestamps, a debug AOV and memory
measurements. Keep the research campaign outside ordinary CI.

- Select a small fixed set from Cornell box colour bleeding, occluded
  interiors or small openings, rough reflection, transmission and layered
  materials, moving scenes and many lights interacting with NEE/MIS and
  ReSTIR DI.
- Record scenes, cameras, resolution, GPU, driver, build settings, random
  streams, sample budgets and repeat counts. Warm up and repeat timings
  under matched clocks where possible. Verify convergence of high-sample
  Reference images and evaluate with independent streams.
- Compare raw linear HDR images across Reference, Wavefront and each
  implemented GI mode. Track MSE, local errors, bias and variance over
  increasing sample counts. Report denoised display quality separately.
  Record per-pass and whole-frame GPU time, VRAM and time to the same error
  target, including any failure to reach it.

### Decision and regression criteria

Recommend adoption only for workloads with reproducible time-to-equal-quality
gains within the agreed correctness, quality and cost limits. Keep promising
but unresolved cases experimental and document their limits. Stop on
unverified correctness, inadequate benefit or regressions. Keep the original
thresholds and comparison set. Follow the
[research stop rule](../design/POST_V060_STRATEGY.md#6-research-track-and-stop-rule)
and retain the [ReSTIR DI decision](../releases/v0.5.1.md).

Check committed references, Reference and Wavefront, NEE/MIS, ReSTIR DI,
SVGF, quality presets and Hydra/headless agreement. Preserve the supported
glTF PBR, Standard Surface, OpenPBR and `UsdPreviewSurface` behaviour.
Keep NEE/MIS as the default and Reference as the comparison standard.
The gate requires neither GI adoption nor a path guiding implementation.
Full ReSTIR PT, neural denoising, spectral rendering, UI redesign and full
Renderer Phase 7 or Renderer Phase 9 completion are outside scope.

### Open host issue

The [asset gap survey](../reports/2026-10-29-asset-gap-survey.md#decision) also found that `usdrecord --renderer Storm` creates the Lotus
renderer when `hdLotus` is on the plugin path. Its cause is unexplained and
unassigned; investigate it before any Hydra host relies on renderer
selection.

## Deferred adapter work

These retain their parent-phase assignments. The
[cross-phase rule](../design/ROADMAP_POLICY.md#cross-phase-delivery) permits
only foundation subsets; broader parent-phase work stays outside this queue.

LOTUS-MATERIAL-02 took the material candidate fixes the survey justified.
The constant tangent normal's `st`, path classification and
`ND_tiledimage` tiling wait in Renderer Phase 8, and light selection and the light-table estimates in Renderer
Phase 9, until an asset or measurement demonstrates the need
([material review](../reports/2026-10-28-material-foundation-closure.md#deferred-and-accepted-items),
[practical foundation review](../reports/2026-10-28-practical-foundation-closure.md#deferred-and-accepted-items),
[asset gap survey](../reports/2026-10-29-asset-gap-survey.md#decision)).

## Previous delivery evidence

Completed work is tracked by the [release records](../releases/README.md),
including [interactive quality](../releases/v0.9.0.md),
[materials and lighting](../releases/v0.8.0.md),
the [practical foundation](../releases/v0.7.0.md),
[ReSTIR DI exit review](../reports/2026-10-17-renderer-phase5-exit.md),
[viewport foundation](../releases/v0.5.2.md),
[SVGF exit review](../reports/2026-10-18-svgf-viewport.md#renderer-phase-6-exit)
and [interactive-rendering release gate](../reports/2026-10-18-v0.6.0-release-gate.md).
The [archive index](../archive/README.md) preserves earlier plan citations.
