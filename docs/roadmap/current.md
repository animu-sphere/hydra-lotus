# Current

The only active task checklist. Phase/release status and targets belong in
[the canonical table](README.md#status-at-a-glance); priorities are defined
by the [development strategy](../design/POST_V060_STRATEGY.md).

## Execution order

The [MaterialX Shading Models milestone](README.md#v0100--materialx-shading-models)
is active. Its [contract](../design/MATERIALX_SHADING_MODELS.md) comes first,
then the IR v2 design and the BSDF API contract, before any model
([contract §11](../design/MATERIALX_SHADING_MODELS.md#11-recommended-order)).
LOTUS-MATERIALX-09 runs from each stage on rather than at the end.

1. **Contract review.** Done: the
   [contract](../design/MATERIALX_SHADING_MODELS.md) is accepted. Its
   remaining [design-review decisions](../design/MATERIALX_SHADING_MODELS.md#10-decisions-for-the-design-review)
   (§10.5) are settled as the tasks that need them start.
2. **LOTUS-MATERIALX-01.** Material IR v2: the
   [design](../design/MATERIAL_IR_V2.md) is accepted, settling contract
   §10.1, §10.3 and §10.6. Done: `UsdPreviewSurface` renders through the
   tagged material and the 128-byte GPU record with every committed
   reference byte-identical
   ([report](../reports/2026-11-11-material-ir-v2.md)).
3. **LOTUS-MATERIALX-02.** The BSDF API: the
   [contract](../design/BSDF_API.md) is accepted. Done: both integrators
   call `BsdfEvaluate`, `BsdfPdf` and `BsdfSample`, which cover the whole
   sphere, `lotus-bsdf-test` checks them on the CPU in the `fast` tier,
   and every committed reference is byte-identical
   ([report](../reports/2026-11-11-bsdf-api.md)).
4. **LOTUS-MATERIALX-03.** Layer and mix composition: the
   [contract](../design/LAYERED_BSDF.md) is accepted, settling contract
   §10.2. Done: the lobes, operations and albedo tables exist in shader
   modules the CPU probe compiles, `lotus-bsdf-test` passes the furnace,
   energy, reciprocity, structure and table assertions, and no rendered
   image changes ([report](../reports/2026-11-12-layered-bsdf.md)), with
   three accepted changes to the contract's text
   ([§11](../design/LAYERED_BSDF.md#11-changes-found-in-implementation)).
5. **LOTUS-MATERIALX-04.** Translate the
   [supported node subset](../design/MATERIALX_SHADING_MODELS.md#5-boundary-of-materialx-graph-support)
   and diagnose everything else. Its
   [contract](../design/MATERIALX_TRANSLATION.md) is accepted, settling
   contract §10.4. Done: graphs fold into a constant or one lookup,
   everything else raises a structured diagnostic, the held definitions
   are the pinned runtime's, `material-graphs-v1` is committed and every
   existing reference is unchanged
   ([report](../reports/2026-11-15-materialx-graph-translation.md)), with
   five accepted changes to the contract's text
   ([§11](../design/MATERIALX_TRANSLATION.md#11-changes-found-in-implementation)).
6. **LOTUS-MATERIALX-05.** glTF PBR core, the smallest end-to-end slice.
   Its [contract](../design/GLTF_PBR.md) is accepted. Done: the model, its
   closure under both integrators, its translation and `material-gltf-v1`,
   with every existing reference unchanged
   ([report](../reports/2026-11-16-gltf-pbr-core.md)), with six accepted
   changes to the contract's text
   ([§12](../design/GLTF_PBR.md#12-changes-found-in-implementation)).
7. **LOTUS-MATERIALX-06.** glTF PBR's P1 extensions: index of refraction,
   specular, transmission, clearcoat and sheen. Its
   [contract](../design/GLTF_PBR_EXTENSIONS.md) is accepted and
   implemented ([report](../reports/2026-11-17-gltf-pbr-extensions.md)):
   the inputs, the sheen lobe and its table, the six-lobe closure under
   both integrators, their translation and `material-gltf-extensions-v1`,
   with every reference that holds no glTF material unchanged, and seven
   accepted changes to the contract's text
   ([§11](../design/GLTF_PBR_EXTENSIONS.md#11-changes-found-in-implementation)).
8. **LOTUS-MATERIALX-07.** Standard Surface with its own composition. Its
   [contract](../design/STANDARD_SURFACE.md) is accepted, with ten
   [points settled in review](../design/STANDARD_SURFACE.md#10-points-settled-in-review):
   among them anisotropy left to a contract of its own, new references
   for the three fixtures that author Standard Surface, and the growth of
   the material and reservoir records. The IR, device readback, both
   integrators and the headless furnace, transmission and emission checks
   use the new closure. [Renderer creation](../reports/2026-12-18-renderer-creation.md)
   now uses per-pass modules. The [Hydra reader](../reference/SCENE.md#materialx-standard-surface)
   preserves separate weights and colours. The textured fixture and three
   migrated fixtures have matching USD and C++ materials. The
   [fixture report](../reports/2026-12-20-standard-surface-hydra.md)
   records the GPU comparisons and asset survey. The
   [regression review](../reports/2026-12-20-materialx-regression.md)
   accepts the internal reflection change and records the fixed and ReSTIR
   image comparisons. Preview-only transport now uses specialized pipelines.
9. **LOTUS-MATERIALX-08.** OpenPBR, fuzz over coat over base. The CPU
   probe exercises [fuzz over a weighted coat and glossy-diffuse base](../design/OPENPBR.md),
   including EON, partial coverage, coat roughening, angular absorption,
   internal reflection darkening, specular IOR modulation and the
   independent-lobe correction for spurious total internal reflection.
   The opaque base mixes F82-tinted metal with the dielectric slab.
   The [textured subset](../reference/SCENE.md#materialx-openpbr) reaches
   both Vulkan integrators through the IR and Hydra reader. The
   [GPU checks](../reports/2026-12-19-openpbr-renderer.md) cover white
   furnaces and absorption in nested solids. The [fixture](../design/OPENPBR.md#textured-surfaces)
   exercises independent coat normals and textured layers against a
   4096 spp reference. [ReSTIR reuse](../reports/2026-12-19-openpbr-renderer.md#restir-receiver-reconstruction)
   passes with a mapped coat under both integrators. The
   [Open Chess Set measurements](../reports/2026-12-19-openpbr-renderer.md#spatial-target-reuse)
   show lower spatial cost for parallel lights with byte-identical
   images. Finite cones still require direction-dependent evaluation.
10. **LOTUS-MATERIALX-10.** Compatibility tables cover
   [glTF PBR](../reference/SCENE.md#materialx-gltf-pbr),
   [Standard Surface](../reference/SCENE.md#materialx-standard-surface)
   and [OpenPBR](../reference/SCENE.md#materialx-openpbr). Confirm the
   [fixed timings](../reports/2026-12-20-materialx-regression.md#fixed-workloads)
   at locked clocks, profile divergence and register pressure on the
   [mixed scene](../reports/2026-12-20-materialx-regression.md#mixed-materials)
   and review
   the [acceptance evidence](../design/MATERIALX_SHADING_MODELS.md#9-scope-tracking-and-acceptance)
   before the [release procedure](../guides/RELEASING.md).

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
