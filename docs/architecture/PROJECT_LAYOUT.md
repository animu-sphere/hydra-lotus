# Project layout

The binding structural contract: which targets exist, where new code goes, and
which way dependencies point. Rationale is in
[design/DESIGN_POLICY.md](../design/DESIGN_POLICY.md); what each target can do
today is [reference/CAPABILITY_MATRIX.md](../reference/CAPABILITY_MATRIX.md).
A structural change updates this page first, in its own pull request.

## 1. What the project is

One CMake project, adopted by OpenStrata as a **renderer project**
(`openstrata.renderer.yaml`), not a plugin workspace. Its internal libraries are
CMake targets, not independently versioned packages. The installed `Lotus`
CMake package and the `hdLotus` Hydra module are the distribution boundary.

It was generated with `ost init --template renderer --name lotus` (template
`renderer` 0.5.4, `ost` 0.23.14; recorded in `openstrata.scaffold.yaml`). From
that moment every file is project-owned; the template is not re-applied.

| Name | Value |
| --- | --- |
| repository | `hydra-lotus` |
| OpenStrata project / renderer name | `lotus` |
| CMake project and package | `Lotus` (`find_package(Lotus)`, `Lotus::` targets) |
| C++ namespace | `Lotus` |
| Public header root | `include/lotus/` |
| Hydra module and renderer plugin | `hdLotus` (display name `Lotus`) |
| CMake option prefix | `LOTUS_` |

## 2. Targets today

| Directory | Target | Alias | Role |
| --- | --- | --- | --- |
| `core/render-world/` | `lotus-render-world` | `Lotus::RenderWorld` | host-neutral camera and CPU scene state, keyed geometry/material resources, immutable snapshots and shared geometry; technical behavior is owned by the [scene reference](../reference/SCENE.md) |
| `core/render-extraction/` | `lotus-render-extraction` | `Lotus::RenderExtraction` | the scene update plan: snapshot changes → geometry uploads and releases, instance and material table rewrites ([scene reference](../reference/SCENE.md#update-plan)) |
| `backend/vulkan/` | `lotus-render-vulkan` | `Lotus::Vulkan` | Vulkan backend: persistent offscreen colour/depth attachments, clear control and CPU-content restoration using persistent staging, GPU scene buffers and BLAS/TLAS with private memory pools, the reference path-tracing pass, the wavefront integrator's compute kernels and GPU timestamps, swapchain presentation of the scene colour for a renderer created with a window surface, Slang shaders |
| `adapters/headless/` | `lotus-headless` | — | headless runner; writes `renderer-report.json`, renders the reference scene and compares it with the committed reference; its separate benchmark mode writes timing JSON and PFM images ([scene reference](../reference/SCENE.md#fixed-benchmarks)) |
| `adapters/viewport/` | `lotus-viewport` | — | standalone GLFW window, with a Dear ImGui developer UI for the renderer controls, debug views and timing HUD, presenting the renderer's progressive output: the headless reference scene by default, a USD stage through the Hydra runtime when built with `LOTUS_ENABLE_HYDRA2` as well ([building guide](../guides/BUILDING.md#the-standalone-viewport)); optional (`LOTUS_ENABLE_VIEWPORT`) |
| `adapters/hydra2/` | `hdLotus`, `lotus-hydra2-runtime`, `lotus-hydra2-host-dependencies` | — | the `HdRenderDelegate` adapter, coarse mesh extraction with authored or computed shading normals into the core scene ([scene reference](../reference/SCENE.md#hydra-extraction)), constant dome lighting ([lights](../reference/SCENE.md#lights)), and CPU AOV storage/binding validation ([AOV reference](../reference/AOVS.md)); the interface target carries the host-side OpenUSD libraries for the Hydra-enabled viewport; optional (`LOTUS_ENABLE_HYDRA2`) |
| `validation/` | CTest executables and scripts | — | core boundary, evidence and install-tree checks; `lotus-synchronization-validation-test` uses the private Vulkan instance helper to check clean writes and an intentionally missing barrier (`LOTUS_ENABLE_VULKAN` only, not installed); `validation/reference/` holds the committed reference images; `validation/materials/` holds the generated `UsdPreviewSurface` fixture stages and, in `textures/`, their PNG images; `validation/assets/` holds third-party inputs (OpenUSD's Stinson Beach image) with their licence and a `manifest.json` of source, revision, size and SHA-256, which `lotus-validation-assets` checks |

`adapters/hydra2/` is OpenStrata's name for the Hydra scene-input slot; the code
is a classic `HdRenderDelegate` ([DESIGN_POLICY.md](../design/DESIGN_POLICY.md)
§52).

The Vulkan-only `lotus-renderer-synchronization-no-driver` CTest script runs
the synchronization executable with driver discovery restricted to a missing
manifest in its child process and requires an explained SKIP (exit 77).

Private scene memory ownership stays in `backend/vulkan/` within the same
backend target. The Vulkan-only `lotus-memory-ranges-test` and
`lotus-memory-pool-test` are uninstalled validation executables for CPU
placement and GPU allocation lifecycle; `lotus-renderer-memory-pool-no-driver`
checks the latter's explained SKIP using the missing-driver script.

Temporal metadata and shared validity also stay in `backend/vulkan/`, in
`temporal.cpp` within `lotus-render-vulkan`. Their plain-C++ public boundary
is `include/lotus/temporal.hpp`; this source and the uninstalled
`lotus-temporal-test` validation executable build even without Vulkan. The
[temporal reference](../reference/TEMPORAL.md) owns behavior and integration
limits.

`temporal_metadata.cpp` and its private header maintain stable placement and
material identities without GPU dependencies in the same backend target.
`vulkan_backend.cpp` owns the primary-surface and shared-validity passes,
their persistent history/debug buffers and separate timestamps;
`shaders/common/temporal.slang` generates surface products and fetches/rejects
history through the shared scene shader. The plain-C++ packed products and
CPU fetch oracle are in `temporal.hpp` and `temporal.cpp`. The uninstalled
`lotus-temporal-gpu-test` validates both integrators and reports a capability
SKIP without Vulkan; its missing-driver regression is Vulkan-only.
The same backend and shader also own the opt-in bounded radiance pass,
colour/count history, automatic reset classification and third timestamp
pair. The same GPU validation executable compares fresh batches and moving
references ([radiance contract](../reference/TEMPORAL.md#temporal-radiance-accumulation)).

Direct-light reservoir arithmetic stays in the same backend target:
`reservoir.cpp` is a Vulkan-independent CPU oracle with a private header.
`shaders/sampling/reservoir.slang` ports its streaming arithmetic;
`shaders/common/restir.slang` owns initial candidates, selected visibility and
temporal/spatial reuse with private exact-shading records. Persistent resources,
separate current input/destination storage and timestamps live in
`vulkan_backend.cpp`; shared temporal metadata stays in its existing module.
The public settings and packed debug products are in `vulkan_backend.hpp`.
The uninstalled `lotus-restir-gpu-test` compares both integrators with the
CPU oracle and independent lighting integrals; without Vulkan it explains a
SKIP, with a Vulkan-only missing-driver regression. The
[reservoir reference](../reference/RESTIR.md) owns behavior and limits.
The shared reservoir shader also reuses same-frame receiver transmittance for
unchanged light-slot/UV selections, with moving fractional-occluder validation
in that executable.
The same shader partitions its final unweighted RGB against BSDF continuation
in `shaders/common/transport.slang`, using the existing power-table NEE density
from `scene.slang` (the cone density for spheres). The same GPU executable
checks independent per-sample complementary weights and narrow-glossy furnace
integrals under every candidate proposal and reuse mode.

Headless temporal-error measurement is private to
`adapters/headless/benchmarks/temporal_statistics.hpp`. The uninstalled, runtime-free
`lotus-restir-statistics-test` checks its streaming moments and lag-one
autocorrelation against independent finite-sequence definitions. The
[reservoir comparison contract](../reference/RESTIR.md#headless-reservoir-comparison)
owns the JSON metrics and their limits.

`lotus-bsdf-test` (`LOTUS_ENABLE_VULKAN` only, not installed) runs the
real `bsdf.slang` on the CPU: `slangc -target cpp` compiles
`validation/bsdf-probe.slang`, which exports the
[BSDF API](../design/BSDF_API.md#7-tests)'s functions and the
[composed closures'](../design/LAYERED_BSDF.md#7-tests), and the generated
C++ links into the test without the project's warning set. The composed
closures' albedo tables are committed data,
`backend/vulkan/bsdf-albedo-tables.inc`, which the GPU scene embeds and
uploads: `lotus-bsdf-tables` (not installed)
regenerates them from the lobes through the same probe, and
`lotus-bsdf-tables --check` compares every node and cell centre with a
fresh quadrature.

The same Hydra runtime translates reservoir settings and final diagnostic
AOVs. The uninstalled `lotus-hydra2-restir-test` exercises synthetic contracts
and moving UsdImaging stages; GPU mode explains unavailable capabilities.
The existing installed usdview host test also exercises these controls.

The Vulkan-only `lotus-acceleration-compaction-test` is an uninstalled
size/copy experiment, separate from production scene storage. Its
`lotus-renderer-acceleration-compaction-no-driver` CTest checks an explained
missing-driver SKIP.

`lotus-renderer-benchmark` checks the headless benchmark's workload counts,
report schema, images, unavailable metrics and CLI rejection in every build.
The Vulkan-only `lotus-renderer-benchmark-no-driver` checks explained SKIPs in
an isolated child process. Both use `validation/benchmark-test.cmake` and
keep benchmark data separate from renderer correctness evidence.

`adapters/common/workloads.{hpp,cpp}` owns versioned procedural benchmark
fixtures; `adapters/common/reference.{hpp,cpp}` owns the Cornell fixture,
image I/O and reference comparisons; `adapters/common/material_fixtures.{hpp,cpp}`
owns the C++ mirrors of the committed USD material fixtures in
`validation/materials/`, which `scripts/material_fixtures.py` generates.
Headless, viewport, the reservoir GPU test and the Hydra fixture test compile
these shared sources directly; no new library or core dependency is
introduced. The internal `LotusHeadless` namespace is retained.
`validation/performance-workloads.json` fixes static comparison settings and
workload IDs. `scripts/performance_baseline.py` drives either or both adapters
sequentially and preserves raw reports, logs and image hashes.
`scripts/gpu_telemetry.py` optionally observes whole-device NVIDIA clock,
power-state and memory counters around each process. It is a Python
standard-library collector, with no renderer or installed dependency; the
[benchmark reference](../reference/SCENE.md#fixed-benchmarks) owns its scopes.
`scripts/quality_curve.py` reuses the baseline runner for independent-sequence
static-workload error checkpoints, reads RGB PFMs with the Python standard
library and reduces raw rendering times into observed finite-reference error
thresholds. It adds no installed target or renderer dependency; the same
benchmark reference owns its procedure and limits. Cornell defaults to its
committed image; other workloads use validated finite Reference PT baseline
evidence, copied with the comparison output.

`adapters/headless/benchmarks/restir_benchmark.cpp` adds a separate reservoir comparison
mode to the same installed `lotus-headless` target. Its versioned workloads,
metrics and CLI are owned by the [reservoir reference](../reference/RESTIR.md#headless-reservoir-comparison).
The same module owns the opt-in mixed area/environment and material/depth
boundary workload pair and its regional error metrics.
It also owns the opt-in narrow-glossy, camera-disocclusion workload pair and
its fixed central/right screen-band errors.
The same module owns the rough dielectric/metal, rect/sphere-light workload
pair and its additional left dielectric screen-band errors.
`validation/restir-benchmark-test.cmake` checks both integrators, all three
candidate proposals and capability handling, with a Vulkan-only missing-driver
regression; the workload and proposal variants are research-tier tests. Proposal selection and marginal densities live in
`shaders/common/scene.slang`; the plain-C++ `RestirProposal` selector stays in
`PathTracingSettings`. No new library target is introduced.

The same headless module selects measured/reference scattering depth and the
finite-reference seed. `validation/restir-controls-test.cmake` checks default
procedures, reference-seed isolation from measured radiance, and the effect of
scattering depth on saved images under both integrators (research tier).

`scripts/restir_budget.py` reduces repeated headless comparison reports into
observed static quality budgets and moving error summaries. It uses Python's
standard library and introduces no installed target or renderer dependency.
It retains exact/finite reference identities, reference split discrepancies
and boundary-region error populations.
`scripts/test_restir_budget.py` checks independent reducer fixtures, including
overlapping seeds, missing budgets/timestamps and temporal recrossings.

## 3. Where new code goes

The design policy's components map onto this layout as follows. A row is a
placement rule; it does not say the component exists. The right-hand column
names the directory of the implementation direction's sketch
([DESIGN_POLICY.md](../design/DESIGN_POLICY.md) §33) that the row replaces.

| Design policy component | Directory | Target | Direction §33 |
| --- | --- | --- | --- |
| `LotusScene`: geometry, instances, materials, textures, lights, cameras, render settings (§4.1) — the scaffold's `RenderWorld` is its seed | `core/render-world/` | `lotus-render-world` | `src/lotus/scene/` |
| The update plan: which `LotusScene` changes become which GPU uploads, BLAS refits or rebuilds (§4.2, §20) | `core/render-extraction/` | `lotus-render-extraction` | — |
| Lotus material IR (§18) | `include/lotus/material.hpp`, header-only; `core/material/` once it needs code | `lotus-render-world`; a new core target then | `src/lotus/material/` |
| Integrator selection, interactive / progressive mode, deterministic-mode settings (§21, §26, §34) | `core/integrator/` when it exists | new core target | `src/lotus/integrator/` |
| Render graph (§35) | `core/render-graph/` when it exists | new core target | — |
| Vulkan device, memory, descriptors, pipelines, GPU timers | `backend/vulkan/` | `lotus-render-vulkan` | `src/vulkan/{device,memory,descriptor,pipeline}/` |
| `GpuScene`, BLAS / TLAS, `TraversalBackend` (§4.2, §6, §20) | `backend/vulkan/` | `lotus-render-vulkan` | `src/lotus/gpu/`, `src/vulkan/raytracing/` |
| Integrator implementations: reference, wavefront, ReSTIR (§7–§14, §34) | `backend/vulkan/` | `lotus-render-vulkan` | `src/lotus/{integrator,sampling,restir}/` |
| Temporal history, `DenoiserBackend` and denoisers (§15–§16) | `backend/vulkan/` | `lotus-render-vulkan` | `src/lotus/denoise/` |
| Slang shaders: `common/`, `bsdf/`, `sampling/`, `wavefront/`, `restir/`, `denoise/` | `backend/vulkan/shaders/<group>/` | — | `shaders/<group>/` |
| Hydra prims, render pass, AOVs, material translator (§3.1, §18, §32) | `adapters/hydra2/src/` | `lotus-hydra2-runtime` | `src/hdLotus/` |
| Headless runner, benchmark, test-scene runner (§3.1) | `adapters/headless/`; a separate executable gets `adapters/<name>/` | `lotus-headless` | `tools/`, `examples/` |
| Golden-image and correctness tests (§26) | `validation/` | CTest | `tests/` |
| Public headers — core (`render_world.hpp`, `extraction.hpp`) and backend (`vulkan_backend.hpp`, `vulkan_present.hpp` with the window-surface types) | `include/lotus/` | — | — |

Once `backend/vulkan/` grows, it is split into subdirectories inside the same
target before it is split into targets.

### Adapter source organization

The executable directories keep only `main.cpp` and `CMakeLists.txt` at their
root. Related implementation/header pairs stay together:

| Directory | Responsibility |
| --- | --- |
| `adapters/common/` | Shared procedural fixtures, image I/O and statistical reference comparison; standard library and renderer-world types only. |
| `adapters/headless/benchmarks/` | Fixed, reservoir and SVGF benchmark entry points and temporal-error statistics. |
| `adapters/viewport/app/` | CLI options, renderer controls, frame loop and timing records. |
| `adapters/viewport/camera/` | Free-camera mathematics and navigation. |
| `adapters/viewport/platform/` | Window boundary, input events and GLFW implementation. |
| `adapters/viewport/scenes/` | Built-in scene and optional Hydra stage runners. |
| `adapters/viewport/ui/` | Dear ImGui developer UI and optional native stage picker. |

These are source groups inside existing targets, not separate libraries.
Viewport headers use paths relative to its private include root, such as
`app/controls.hpp`; shared fixture includes use `common/reference.hpp`
relative to `adapters/`. Tests that compile frontend sources use those same
private include roots. Neither frontend compiles sources from the other.
Executable output directories, install destinations and command-line modes
remain owned by their existing adapter targets.

## 4. Dependency directions

```text
adapters/{headless,viewport,hydra2}
        │        (viewport ──→ hydra2 runtime, Hydra-enabled viewport build only)
        ▼
backend/vulkan ──→ core/render-extraction ──→ core/render-world
```

1. `core/` depends on nothing but the C++ standard library.
2. Public core headers contain no OpenUSD, Hydra, Vulkan, Slang, windowing or
   DCC type. Backend headers share `include/lotus/` but expose no Vulkan type
   either: the backend hands out plain C++ results, and Vulkan stays in its
   `.cpp` files. `validation/check-core-boundary.cmake.in` discovers all public
   `.h`, `.hpp`, `.hh`, `.hxx` and `.inl` files recursively under
   `include/lotus/` at test time, including the backend headers. New headers
   need no manual registration. It rejects foreign dependency tokens; it is
   a source check, not a C++ type-system proof.
3. A backend depends on `core/`, never on an adapter or on another backend.
4. OpenUSD appears only under `adapters/hydra2/`, with one edge out of it:
   a viewport built with both `LOTUS_ENABLE_VIEWPORT` and
   `LOTUS_ENABLE_HYDRA2` may link `lotus-hydra2-runtime` and the host-side
   OpenUSD libraries (`usd`, `usdGeom`, `usdImaging`) that `adapters/hydra2/`
   exports for it, to open a USD stage
   ([DES-Q8](../design/DESIGN_POLICY.md#53-open-questions)). The default
   viewport build has no OpenUSD dependency, and nothing else links the Hydra
   runtime. GLFW, Dear ImGui and nativefiledialog-extended appear only under
   `adapters/viewport/`.
5. No target links a sibling renderer or a format repository
   ([integration scope §4](../design/INTEGRATION_SCOPE_POLICY.md#4-dependency-rules)).

## 5. Build intents and runtime profiles

| Build | How | Runtime profile | OpenUSD |
| --- | --- | --- | --- |
| default | `ost build` | `core` (from `openstrata.toml`) | none |
| research-tier tests | `ost build --intent research` | `core` | none |
| core CI | `ost build --without-runtime --intent ci-core` | none; Vulkan disabled | none |
| Hydra adapter | `ost build --profile lookdev --intent hydra` | `lookdev` or `usd` (a real runtime) | yes |
| standalone viewport | `ost renderer viewport` | `core` | none |
| viewport opening USD stages | `ost renderer viewport --intent viewport-usd --profile lookdev` | `lookdev` or `usd` | yes |

The `hydra` intent is declared in `openstrata.toml`
(`LOTUS_ENABLE_HYDRA2=ON`), and so is `viewport-usd`
(`LOTUS_ENABLE_HYDRA2=ON`, `LOTUS_ENABLE_VIEWPORT=ON`), and `research`
(`LOTUS_RESEARCH_TESTS=ON`, the [research tier](../design/TEST_POLICY.md#2-tiers)). `ost renderer view` requests the same adapter
through `OST_RENDERER_ADAPTERS=hydra2`.

`openstrata.ci.yaml` owns the CI cells and runtime artifact pins. The registered
external workflow `.github/workflows/renderer-ci.yml` consumes their resolved
values through `ost ci matrix`, runs both cells on Windows hosted runners for
PRs (except those changing only documentation), main pushes and manual
dispatch, and uploads reports and test logs.
OpenStrata's plugin workspace generator is not used for this renderer
([measured limitations](../reports/2026-10-04-foundation-ci.md)).

## 6. Install tree

```text
<prefix>/
├── bin/lotus-headless, bin/shaders/*.spv, bin/reference/*.pfm
├── include/lotus/
├── lib/lotus-render-*.lib|.a
├── lib/cmake/Lotus/           LotusConfig.cmake, LotusTargets.cmake
├── lib/usd/hdLotus/           hdLotus module, resources/plugInfo.json, shaders/   (Hydra build only)
└── share/lotus/               openstrata.renderer.yaml, openstrata.scaffold.yaml, tests/usdview-smoke.usda
```

## 7. Build structure

Each directory owns its targets, finds its own dependencies and installs its
own artifacts. The top-level `CMakeLists.txt` only declares the project,
includes the shared modules and adds the directories.

| Module or directory | Owns |
| --- | --- |
| `cmake/LotusOptions.cmake` | The `LOTUS_` options and their consistency checks |
| `cmake/LotusTesting.cmake` | `lotus_test_tier`, which gives a CTest its [tier](../design/TEST_POLICY.md#2-tiers) |
| `cmake/LotusWarnings.cmake` | `Lotus::Warnings`, the compiler policy every Lotus target links `PRIVATE` |
| `cmake/LotusShaders.cmake` | `lotus_add_slang_shader`, `lotus_stage_shaders`, `lotus_install_shaders` |
| `cmake/LotusInstall.cmake` | The SDK install (core and backend libraries, headers, OpenStrata descriptors) and the `Lotus` package export |
| `backend/vulkan/` | Vulkan discovery; `backend/vulkan/shaders/` finds `slangc` and declares the shader graph and its `lotus-shaders` aggregate, and installs `bin/shaders/` |
| `adapters/headless/`, `adapters/viewport/` | Their executables, staged resources and install rules; GLFW is found by the viewport |
| `adapters/hydra2/` | OpenUSD discovery, the runtime, `hdLotus` and its resources and install; `adapters/hydra2/tests/` holds its CTests |

1. A host never names a shader file. It depends on `lotus-shaders` through
   `lotus_stage_shaders`, which copies the aggregate into `shaders/` beside
   the host's binary, and passes that directory to `ShadersIn`
   (`include/lotus/vulkan_backend.hpp`). A new shader is one
   `lotus_add_slang_shader` call and one `ShadersIn` field in the backend.
   For scene passes and wavefront kernels the build supplies an index to
   Slang. The backend resolves `{index}` in each shader filename before
   loading the matching module.
2. No directory exports variables to its parent (`PARENT_SCOPE`). A value
   another directory needs is a target property, such as `lotus-shaders`'
   `LOTUS_SHADER_OUTPUTS` or `lotus-hydra2-host-dependencies`'
   `LOTUS_PXR_ROOT`.
3. No global compile options or C++ standard: targets state
   `cxx_std_20` and link `Lotus::Warnings`, so fetched dependencies keep
   their own flags.
4. An enabled option whose dependency is missing fails configuration.
   `LOTUS_ENABLE_VULKAN=OFF` is the explicit CPU-only build.
5. Renderer features (reuse modes, passes, denoisers) are runtime settings,
   not CMake options.
6. A helper removes repeated boilerplate and does one thing; a
   `CMakeLists.txt` stays readable without knowing it.
