# Release records

Each released version gets an immutable record here: its objective, the
capabilities it shipped, compatibility notes, and known limitations. Release
records are history — once written for a released version they are not
rewritten; new work goes to a new record. Active, incomplete work lives in the
[roadmap](../roadmap/), not here.

The [release procedure](../guides/RELEASING.md) owns tag-driven Actions,
dry runs, asset naming and publication.

| Version | Record | Theme |
| --- | --- | --- |
| [v0.11.1](v0.11.1.md) | [Implicit surfaces](v0.11.1.md) | Restore six USD primitive types in Hydra hosts. |
| [v0.11.0](v0.11.0.md) | [Advanced Transport evaluation](v0.11.0.md) | Static Wavefront GI replay and reuse experiments, with no change to production sampling. |
| [v0.10.0](v0.10.0.md) | [MaterialX shading models](v0.10.0.md) | glTF PBR, Standard Surface and OpenPBR subsets, shared layered BSDFs and graph diagnostics. |
| [v0.9.0](v0.9.0.md) | [Interactive quality release](v0.9.0.md) | Interactive, Balanced and Reference presets of one estimator in Hydra and the viewport, per-change history invalidation, Balanced settling into the Reference image bit for bit, a still/moving fixture baseline and a measured negative for three ghosting candidates. |
| [v0.8.0](v0.8.0.md) | [Materials and lighting release](v0.8.0.md) | MaterialX Standard Surface subset, dielectric transmission, texture transforms, per-face materials, colour primvars and skinned meshes, chosen by a survey of third-party USD stages, and a fallback environment image through the Hydra plugin. |
| [v0.7.0](v0.7.0.md) | [Performance and production foundation release](v0.7.0.md) | Shared headless/viewport performance baseline with its three leading costs fixed (cached readback, light crossing hierarchy, changed-section staging), a residency inventory with lazy readback mirrors and split reservoir history, and committed `UsdPreviewSurface` fixtures with reference images and Hydra/headless agreement. |
| [v0.6.0](v0.6.0.md) | [Interactive rendering release](v0.6.0.md) | SVGF-class denoising under both integrators (moments, variance, edge-aware à-trous filtering, reference comparison), switched and inspected at run time in the standalone viewport and through Hydra; test tiers. |
| [v0.5.2](v0.5.2.md) | [Viewport foundation release](v0.5.2.md) | Standalone viewport presenting progressive path tracing without readback, USD stages through Hydra, usdview navigation, run-time renderer controls, GPU debug views and a timing HUD. |
| [v0.5.1](v0.5.1.md) | [ReSTIR DI closure release](v0.5.1.md) | Exit review of the ReSTIR DI investigation: NEE/MIS stays the default, initial-only reservoirs for many lights of similar importance, reuse not worth using as a renderer path. |
| [v0.5.0](v0.5.0.md) | [Experimental ReSTIR DI release](v0.5.0.md) | Opt-in initial, temporal, spatial and combined direct-light reservoirs, Hydra controls/AOVs and measured quality/cost limits. |
| [v0.4.0](v0.4.0.md) | [Temporal infrastructure release](v0.4.0.md) | Frame history, rigid motion, reprojection, shared validity and opt-in bounded radiance under both integrators, with Hydra controls and debug AOVs. |
| [v0.3.0](v0.3.0.md) | [Direct lighting release](v0.3.0.md) | Next event estimation with MIS towards emissive geometry, UsdLux analytic lights and textured domes, under both integrators and through Hydra. |
| [v0.2.0](v0.2.0.md) | [Wavefront release](v0.2.0.md) | Wavefront path tracing that reproduces the reference transport, selectable headless and through Hydra, and the first tag-driven Windows Hydra package. |
| [v0.1.0](v0.1.0.md) | [Foundation release](v0.1.0.md) | Deterministic Vulkan reference rendering for OpenUSD Hydra, minimal materials and measured backend behavior. |
