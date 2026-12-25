# The GPU checks below link the Vulkan loader directly.
if(LOTUS_ENABLE_VULKAN)
  find_package(Vulkan 1.3 REQUIRED)
endif()

configure_file(
  run-install-smoke.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/run-install-smoke.cmake"
  @ONLY)
configure_file(
  check-core-boundary.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/check-core-boundary.cmake"
  @ONLY)

add_test(NAME lotus-renderer-core-boundary
  COMMAND "${CMAKE_COMMAND}"
    -P "${CMAKE_CURRENT_BINARY_DIR}/check-core-boundary.cmake")

add_test(NAME lotus-renderer-core-boundary-discovery
  COMMAND "${CMAKE_COMMAND}"
    "-DCHECKER=${CMAKE_CURRENT_BINARY_DIR}/check-core-boundary.cmake"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/core-boundary-test.cmake")

add_executable(lotus-viewport-camera-test viewport-camera-test.cpp
  ../adapters/viewport/camera/orbit_camera.cpp)
target_link_libraries(lotus-viewport-camera-test PRIVATE Lotus::Warnings)
target_compile_features(lotus-viewport-camera-test PRIVATE cxx_std_20)
add_test(NAME lotus-viewport-camera COMMAND lotus-viewport-camera-test)

# The controls name the backend's settings types; the headers are enough.
add_executable(lotus-viewport-options-test viewport-options-test.cpp
  ../adapters/viewport/app/options.cpp
  ../adapters/viewport/app/controls.cpp)
target_link_libraries(lotus-viewport-options-test PRIVATE
  Lotus::RenderExtraction Lotus::Warnings)
target_compile_features(lotus-viewport-options-test PRIVATE cxx_std_20)
add_test(NAME lotus-viewport-options COMMAND lotus-viewport-options-test)

add_executable(lotus-viewport-controls-test viewport-controls-test.cpp
  ../adapters/viewport/app/controls.cpp)
target_link_libraries(lotus-viewport-controls-test PRIVATE
  Lotus::RenderExtraction Lotus::Warnings)
target_compile_features(lotus-viewport-controls-test PRIVATE cxx_std_20)
add_test(NAME lotus-viewport-controls COMMAND lotus-viewport-controls-test)

add_executable(lotus-viewport-timings-test viewport-timings-test.cpp
  ../adapters/viewport/app/timings.cpp)
target_link_libraries(lotus-viewport-timings-test PRIVATE
  Lotus::RenderExtraction Lotus::Warnings)
target_compile_features(lotus-viewport-timings-test PRIVATE cxx_std_20)
add_test(NAME lotus-viewport-timings COMMAND lotus-viewport-timings-test)

# Frontend sources use the same private include roots in tests as in their host.
foreach(_viewport_test IN ITEMS lotus-viewport-camera-test lotus-viewport-options-test
    lotus-viewport-controls-test lotus-viewport-timings-test)
  target_include_directories(${_viewport_test} PRIVATE
    "${PROJECT_SOURCE_DIR}/adapters"
    "${PROJECT_SOURCE_DIR}/adapters/viewport")
endforeach()

add_executable(lotus-render-world-mesh-test render-world-mesh-test.cpp)
target_link_libraries(lotus-render-world-mesh-test PRIVATE Lotus::RenderExtraction Lotus::Warnings)
add_test(NAME lotus-renderer-scene-mesh COMMAND lotus-render-world-mesh-test)

add_executable(lotus-scene-update-test scene-update-test.cpp)
target_link_libraries(lotus-scene-update-test PRIVATE Lotus::RenderExtraction Lotus::Warnings)
add_test(NAME lotus-renderer-scene-update COMMAND lotus-scene-update-test)

add_executable(lotus-temporal-test temporal-test.cpp)
target_link_libraries(lotus-temporal-test PRIVATE Lotus::Vulkan Lotus::Warnings)
add_test(NAME lotus-renderer-temporal COMMAND lotus-temporal-test)

add_executable(lotus-reservoir-test reservoir-test.cpp)
target_link_libraries(lotus-reservoir-test PRIVATE Lotus::Vulkan Lotus::Warnings)
add_test(NAME lotus-renderer-reservoir COMMAND lotus-reservoir-test)

add_executable(lotus-restir-statistics-test restir-statistics-test.cpp)
target_link_libraries(lotus-restir-statistics-test PRIVATE Lotus::Warnings)
target_compile_features(lotus-restir-statistics-test PRIVATE cxx_std_20)
add_test(NAME lotus-renderer-restir-statistics COMMAND lotus-restir-statistics-test)

# The BSDF API's consistency tests (docs/design/BSDF_API.md section 7) run
# the real bsdf.slang on the CPU: slangc compiles the probe module and the
# modules it imports to C++, prelude included, so no Vulkan device is
# needed. Every Vulkan-enabled build has slangc.
if(LOTUS_ENABLE_VULKAN)
  set(_lotus_shader_root "${PROJECT_SOURCE_DIR}/backend/vulkan/shaders")
  set(_lotus_bsdf_probe "${CMAKE_CURRENT_BINARY_DIR}/bsdf-probe.cpp")
  add_custom_command(
    OUTPUT "${_lotus_bsdf_probe}"
    COMMAND "${LOTUS_SLANGC_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/bsdf-probe.slang"
      -I "${_lotus_shader_root}" -target cpp -warnings-as-errors all
      # The deepest stack the tests compose; the scene passes carry the
      # implemented models' (composed.slang).
      -DLOTUS_MAX_LOBES=6 -DLOTUS_COMPOSED_FULL=1 -DLOTUS_OPENPBR=1
      -o "${_lotus_bsdf_probe}"
    DEPENDS bsdf-probe.slang
      "${_lotus_shader_root}/bsdf/bsdf.slang"
      "${_lotus_shader_root}/bsdf/preview.slang"
      "${_lotus_shader_root}/bsdf/gltf_pbr.slang"
      "${_lotus_shader_root}/bsdf/openpbr.slang"
      "${_lotus_shader_root}/bsdf/standard_surface.slang"
      "${_lotus_shader_root}/bsdf/lobes.slang"
      "${_lotus_shader_root}/bsdf/albedo.slang"
      "${_lotus_shader_root}/bsdf/composed.slang"
      "${_lotus_shader_root}/common/spectrum.slang"
      "${_lotus_shader_root}/sampling/sampling.slang"
    VERBATIM)
  # Generated code: compiled without the project's warning set.
  add_library(lotus-bsdf-probe OBJECT "${_lotus_bsdf_probe}")
  target_compile_features(lotus-bsdf-probe PRIVATE cxx_std_20)
  if(MSVC)
    target_compile_options(lotus-bsdf-probe PRIVATE /w)
  else()
    target_compile_options(lotus-bsdf-probe PRIVATE -w)
  endif()
  find_package(Threads REQUIRED)
  # The composed closures' albedo tables (docs/design/LAYERED_BSDF.md
  # section 5.6) are committed data: lotus-bsdf-tables regenerates
  # backend/vulkan/bsdf-albedo-tables.inc, which the GPU scene uploads,
  # from the lobes, and lotus-bsdf-test checks that it still matches them.
  add_executable(lotus-bsdf-tables bsdf-tables.cpp)
  target_link_libraries(lotus-bsdf-tables PRIVATE lotus-bsdf-probe
    Lotus::Warnings Threads::Threads)
  target_compile_features(lotus-bsdf-tables PRIVATE cxx_std_20)
  add_executable(lotus-bsdf-test bsdf-test.cpp)
  target_link_libraries(lotus-bsdf-test PRIVATE lotus-bsdf-probe Lotus::Warnings)
  target_compile_features(lotus-bsdf-test PRIVATE cxx_std_20)
  target_include_directories(lotus-bsdf-test PRIVATE
    "${PROJECT_SOURCE_DIR}/backend/vulkan")
  target_link_libraries(lotus-bsdf-test PRIVATE Threads::Threads)
  add_test(NAME lotus-renderer-bsdf COMMAND lotus-bsdf-test)
  # The full CPU quadrature and table checks can exceed the 300 s OST
  # default on hosted Windows runners. Keep the full grid in the fast tier.
  set_tests_properties(lotus-renderer-bsdf PROPERTIES TIMEOUT 600)
  lotus_test_tier(fast lotus-renderer-bsdf)
endif()

add_executable(lotus-temporal-gpu-test temporal-gpu-test.cpp)
target_link_libraries(lotus-temporal-gpu-test PRIVATE Lotus::Vulkan Lotus::Warnings)
if(LOTUS_ENABLE_VULKAN)
  # The GPU checks load the backend's shaders from its build directory.
  set(_shaders "$<TARGET_PROPERTY:lotus-shaders,LOTUS_SHADER_DIRECTORY>")
  add_dependencies(lotus-temporal-gpu-test lotus-shaders)
  add_test(NAME lotus-renderer-temporal-gpu
    COMMAND lotus-temporal-gpu-test "${_shaders}")
  add_test(NAME lotus-renderer-temporal-gpu-no-driver
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-temporal-gpu-test>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/temporal-no-driver"
      "-DARGUMENTS=${_shaders}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/synchronization-no-driver-test.cmake")
else()
  add_test(NAME lotus-renderer-temporal-gpu COMMAND lotus-temporal-gpu-test)
endif()
set_tests_properties(lotus-renderer-temporal-gpu PROPERTIES SKIP_RETURN_CODE 77)

if(LOTUS_ENABLE_VULKAN AND LOTUS_GI_CONTROL)
  add_executable(lotus-gi-reuse-test gi-reuse-test.cpp)
  target_link_libraries(lotus-gi-reuse-test PRIVATE Lotus::Vulkan Lotus::Warnings)
  add_test(NAME lotus-renderer-gi-reuse COMMAND lotus-gi-reuse-test)
  lotus_test_tier(fast lotus-renderer-gi-reuse)

  add_executable(lotus-gi-control gi-control.cpp ../adapters/common/reference.cpp)
  target_link_libraries(lotus-gi-control PRIVATE Lotus::Vulkan Lotus::Warnings)
  add_dependencies(lotus-gi-control lotus-shaders)
endif()

add_executable(lotus-restir-gpu-test restir-gpu-test.cpp ../adapters/common/reference.cpp)
target_link_libraries(lotus-restir-gpu-test PRIVATE Lotus::Vulkan Lotus::Warnings)
if(LOTUS_ENABLE_VULKAN)
  add_dependencies(lotus-restir-gpu-test lotus-shaders)
  add_test(NAME lotus-renderer-restir-gpu COMMAND lotus-restir-gpu-test
    "${_shaders}" "${CMAKE_BINARY_DIR}/restir-initial-images")
  add_test(NAME lotus-renderer-restir-gpu-no-driver
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-restir-gpu-test>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/restir-no-driver"
      "-DARGUMENTS=${_shaders}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/synchronization-no-driver-test.cmake")
else()
  add_test(NAME lotus-renderer-restir-gpu COMMAND lotus-restir-gpu-test)
endif()
set_tests_properties(lotus-renderer-restir-gpu PROPERTIES SKIP_RETURN_CODE 77)

# The committed third-party validation assets match their manifest.
add_test(NAME lotus-validation-assets
  COMMAND "${CMAKE_COMMAND}"
    "-DASSETS=${CMAKE_CURRENT_SOURCE_DIR}/assets"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/assets-test.cmake")

add_test(NAME lotus-renderer-host-capability-gate
  COMMAND "${CMAKE_COMMAND}"
    "-DGATE=${CMAKE_SOURCE_DIR}/adapters/hydra2/tests/check_gpu_evidence.cmake"
    "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/host-capability-gate"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/host-capability-gate-test.cmake")

add_test(NAME lotus-renderer-evidence
  COMMAND "$<TARGET_FILE:lotus-headless>"
    --report "${CMAKE_BINARY_DIR}/renderer-ctest-report.json"
    --images "${CMAKE_BINARY_DIR}/reference-images")

add_test(NAME lotus-renderer-install-tree
  COMMAND "${CMAKE_COMMAND}"
    "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
    "-DCONFIG=$<CONFIG>"
    "-DPREFIX=${CMAKE_BINARY_DIR}/renderer-install"
    -P "${CMAKE_CURRENT_BINARY_DIR}/run-install-smoke.cmake")
set_tests_properties(lotus-renderer-install-tree PROPERTIES RUN_SERIAL TRUE)

add_test(NAME lotus-renderer-benchmark
  COMMAND "${CMAKE_COMMAND}"
    "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
    "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/benchmark"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/benchmark-test.cmake")
set_tests_properties(lotus-renderer-benchmark PROPERTIES RUN_SERIAL TRUE)
add_test(NAME lotus-renderer-benchmark-wavefront
  COMMAND "${CMAKE_COMMAND}"
    "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
    "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/benchmark-wavefront"
    -DINTEGRATOR=wavefront
    -P "${CMAKE_CURRENT_SOURCE_DIR}/benchmark-test.cmake")
set_tests_properties(lotus-renderer-benchmark-wavefront PROPERTIES RUN_SERIAL TRUE)
add_test(NAME lotus-renderer-benchmark-mis
  COMMAND "${CMAKE_COMMAND}"
    "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
    "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/benchmark-mis"
    -DLIGHT_SAMPLING=mis
    -P "${CMAKE_CURRENT_SOURCE_DIR}/benchmark-test.cmake")
set_tests_properties(lotus-renderer-benchmark-mis PROPERTIES RUN_SERIAL TRUE)

if(LOTUS_ENABLE_VULKAN)
  add_test(NAME lotus-renderer-benchmark-no-driver
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/benchmark-no-driver"
      -DNO_DRIVER=ON
      -P "${CMAKE_CURRENT_SOURCE_DIR}/benchmark-test.cmake")
  add_executable(lotus-acceleration-compaction-test acceleration-compaction-test.cpp)
  target_link_libraries(lotus-acceleration-compaction-test PRIVATE Lotus::Vulkan Vulkan::Vulkan Lotus::Warnings)
  add_test(NAME lotus-renderer-acceleration-compaction COMMAND lotus-acceleration-compaction-test)
  set_tests_properties(lotus-renderer-acceleration-compaction PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME lotus-renderer-acceleration-compaction-no-driver
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-acceleration-compaction-test>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/compaction-no-driver"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/synchronization-no-driver-test.cmake")
  add_executable(lotus-memory-ranges-test memory-ranges-test.cpp)
  target_link_libraries(lotus-memory-ranges-test PRIVATE Lotus::Vulkan Vulkan::Vulkan Lotus::Warnings)
  add_test(NAME lotus-renderer-memory-ranges COMMAND lotus-memory-ranges-test)
  add_executable(lotus-memory-pool-test memory-pool-test.cpp)
  target_link_libraries(lotus-memory-pool-test PRIVATE Lotus::Vulkan Vulkan::Vulkan Lotus::Warnings)
  add_test(NAME lotus-renderer-memory-pool COMMAND lotus-memory-pool-test)
  set_tests_properties(lotus-renderer-memory-pool PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME lotus-renderer-memory-pool-no-driver
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-memory-pool-test>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/memory-pool-no-driver"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/synchronization-no-driver-test.cmake")

  add_executable(lotus-synchronization-validation-test
    synchronization-validation-test.cpp)
  target_link_libraries(lotus-synchronization-validation-test PRIVATE
    Vulkan::Vulkan Lotus::RenderExtraction Lotus::Warnings)
  add_test(NAME lotus-renderer-synchronization-validation
    COMMAND lotus-synchronization-validation-test)
  set_tests_properties(lotus-renderer-synchronization-validation PROPERTIES
    SKIP_RETURN_CODE 77)
  add_test(NAME lotus-renderer-synchronization-no-driver
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-synchronization-validation-test>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/synchronization-no-driver"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/synchronization-no-driver-test.cmake")
endif()

# ReSTIR checks assert reports and validation messages, never timing, so they
# may share the GPU under `ost test --jobs N`. The fixed performance baseline
# and install tree above stay serial. The distant workload checks the
# benchmark's report, reuse modes and CLI under both integrators.
foreach(integrator reference wavefront)
  add_test(NAME lotus-renderer-restir-benchmark-${integrator}
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/restir-benchmark-${integrator}"
      "-DINTEGRATOR=${integrator}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/restir-benchmark-test.cmake")
  lotus_test_tier(gpu lotus-renderer-restir-benchmark-${integrator})
endforeach()
# Renderer Phase 5's campaign workloads, proposals and procedure controls.
# Their conclusions are in the reports; the research tier re-runs them when
# the reservoir code or the benchmark changes.
if(LOTUS_RESEARCH_TESTS)
  foreach(integrator reference wavefront)
    add_test(NAME lotus-renderer-restir-controls-${integrator}
      COMMAND "${CMAKE_COMMAND}"
        "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
        "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/restir-controls-${integrator}"
        "-DINTEGRATOR=${integrator}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/restir-controls-test.cmake")
    lotus_test_tier(research lotus-renderer-restir-controls-${integrator})
    foreach(variant
        "mixed|-DWORKLOAD=mixed-boundaries"
        "glossy|-DWORKLOAD=glossy-disocclusion"
        "spheres|-DWORKLOAD=glossy-spheres"
        "multibounce|-DWORKLOAD=glossy-spheres;-DBOUNCES=4;-DREFERENCE_SEED=18874368"
        "interreflection|-DWORKLOAD=interreflection;-DBOUNCES=4"
        "animation|-DWORKLOAD=animation"
        "uniform|-DPROPOSAL=uniform"
        "power-uniform|-DPROPOSAL=power-uniform")
      string(REPLACE "|" ";" variant "${variant}")
      list(POP_FRONT variant suffix)
      set(name lotus-renderer-restir-benchmark-${integrator}-${suffix})
      add_test(NAME ${name}
        COMMAND "${CMAKE_COMMAND}"
          "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
          "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/restir-benchmark-${integrator}-${suffix}"
          "-DINTEGRATOR=${integrator}" ${variant}
          -P "${CMAKE_CURRENT_SOURCE_DIR}/restir-benchmark-test.cmake")
      lotus_test_tier(research ${name})
    endforeach()
  endforeach()
  # Renderer Phase 6's SVGF comparison: raw, temporal and filtered radiance
  # against a high-spp reference, rendered twice for determinism.
  foreach(integrator reference wavefront)
    add_test(NAME lotus-renderer-svgf-benchmark-${integrator}
      COMMAND "${CMAKE_COMMAND}"
        "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
        "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/svgf-benchmark-${integrator}"
        "-DINTEGRATOR=${integrator}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/svgf-benchmark-test.cmake")
    lotus_test_tier(research lotus-renderer-svgf-benchmark-${integrator})
  endforeach()
endif()
# The renderer's allocation inventory and heap usage in every frame-state
# mode; it asserts owners and per-pixel lower bounds, never VRAM totals.
add_test(NAME lotus-renderer-residency-benchmark
  COMMAND "${CMAKE_COMMAND}"
    "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
    "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/residency-benchmark"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/residency-benchmark-test.cmake")
lotus_test_tier(gpu lotus-renderer-residency-benchmark)
if(LOTUS_ENABLE_VULKAN)
  add_test(NAME lotus-renderer-residency-benchmark-no-driver
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/residency-benchmark-no-driver"
      -DNO_DRIVER=ON -P "${CMAKE_CURRENT_SOURCE_DIR}/residency-benchmark-test.cmake")
  lotus_test_tier(fast lotus-renderer-residency-benchmark-no-driver)
  add_test(NAME lotus-renderer-restir-benchmark-no-driver
    COMMAND "${CMAKE_COMMAND}"
      "-DEXECUTABLE=$<TARGET_FILE:lotus-headless>"
      "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/restir-benchmark-no-driver"
      -DNO_DRIVER=ON -P "${CMAKE_CURRENT_SOURCE_DIR}/restir-benchmark-test.cmake")
endif()

# Tiers (docs/design/TEST_POLICY.md): `fast` needs no Vulkan device; `gpu`
# renders on one when present and otherwise reports an explained SKIP.
lotus_test_tier(fast
  lotus-renderer-core-boundary lotus-renderer-core-boundary-discovery
  lotus-viewport-camera lotus-viewport-options lotus-viewport-controls
  lotus-viewport-timings lotus-renderer-scene-mesh lotus-renderer-scene-update
  lotus-renderer-temporal lotus-renderer-reservoir lotus-renderer-restir-statistics
  lotus-validation-assets lotus-renderer-host-capability-gate)
lotus_test_tier(gpu
  lotus-renderer-temporal-gpu lotus-renderer-restir-gpu lotus-renderer-evidence
  lotus-renderer-install-tree lotus-renderer-benchmark
  lotus-renderer-benchmark-wavefront lotus-renderer-benchmark-mis)
if(LOTUS_ENABLE_VULKAN)
  lotus_test_tier(fast
    lotus-renderer-temporal-gpu-no-driver lotus-renderer-restir-gpu-no-driver
    lotus-renderer-benchmark-no-driver lotus-renderer-acceleration-compaction-no-driver
    lotus-renderer-memory-ranges lotus-renderer-memory-pool-no-driver
    lotus-renderer-synchronization-no-driver lotus-renderer-restir-benchmark-no-driver)
  lotus_test_tier(gpu
    lotus-renderer-acceleration-compaction lotus-renderer-memory-pool
    lotus-renderer-synchronization-validation)
endif()

# Every registered test, in every directory, has exactly one tier. The
# validation directory is added last, so the whole tree is registered here.
add_test(NAME lotus-test-tiers
  COMMAND "${CMAKE_COMMAND}"
    "-DCTEST=${CMAKE_CTEST_COMMAND}"
    "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
    "-DCONFIG=$<CONFIG>"
    "-DRESEARCH=${LOTUS_RESEARCH_TESTS}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/test-tiers-test.cmake")
lotus_test_tier(fast lotus-test-tiers)
