# The backend's shader graph. Slang is the single shader source; hosts see
# only the lotus-shaders aggregate (cmake/LotusShaders.cmake).
include(LotusShaders)

# Slang is the shader source of truth. The Vulkan SDK bundles slangc since
# 1.3.296, so one SDK install provides both the loader and the compiler.
find_program(LOTUS_SLANGC_EXECUTABLE
  NAMES slangc
  HINTS ENV VULKAN_SDK
  PATH_SUFFIXES bin Bin)
if(NOT LOTUS_SLANGC_EXECUTABLE)
  message(FATAL_ERROR
    "LOTUS_ENABLE_VULKAN requires slangc (the Vulkan SDK bundles it since "
    "1.3.296); configure with LOTUS_ENABLE_VULKAN=OFF for a CPU-only build")
endif()

# The modules the path tracer's entry points and the wavefront kernels import.
set(_scene_modules
  bsdf/albedo.slang
  bsdf/bsdf.slang
  bsdf/composed.slang
  bsdf/gltf_pbr.slang
  bsdf/lobes.slang
  bsdf/openpbr.slang
  bsdf/preview.slang
  bsdf/standard_surface.slang
  common/path_state.slang
  common/restir.slang
  common/temporal.slang
  common/scene.slang
  common/spectrum.slang
  common/transport.slang
  sampling/sampling.slang
  sampling/reservoir.slang)
# Texture sampling needs Slang's sm_5_0 capability set and the texture
# table's non-uniform indexing spvShaderNonUniformEXT; declaring them keeps
# slangc from upgrading the profile implicitly, which it warns about. The
# SPIR-V still declares only the capabilities the shader uses.
set(_ray_query_options
  -DLOTUS_OPENPBR=1 -DLOTUS_COMPOSED_FULL=1
  -profile spirv_1_4 -capability spvRayQueryKHR
  -capability spvShaderNonUniformEXT -capability sm_5_0)

lotus_add_slang_shader(
  TARGET lotus-shader-triangle
  SOURCE triangle.slang
  ENTRIES vertex_main:vertex fragment_main:fragment)

# Resolve the pass before Slang emits SPIR-V. Otherwise each pipeline
# asks the driver to process every path through the material and light code.
# Keep these indices in sync with vulkan_backend.cpp and scripts/release.py.
set(_scene_stages "")
foreach(pass RANGE 0 13)
  lotus_add_slang_shader(
    TARGET lotus-shader-pathtrace-${pass}
    SOURCE path_trace.slang INDEX ${pass}
    ENTRIES vertex_main:vertex fragment_main:fragment
    OPTIONS ${_ray_query_options}
    DEPENDS ${_scene_modules})
  list(APPEND _scene_stages lotus-shader-pathtrace-${pass})
endforeach()
foreach(kernel RANGE 0 3)
  lotus_add_slang_shader(
    TARGET lotus-shader-wavefront-${kernel}
    SOURCE wavefront/wavefront.slang INDEX ${kernel}
    ENTRIES wavefront_main:compute
    OPTIONS ${_ray_query_options}
    DEPENDS ${_scene_modules})
  list(APPEND _scene_stages lotus-shader-wavefront-${kernel})
endforeach()

# Preview-only transport uses the same pass indices and vertex stage.
lotus_add_slang_shader(
  TARGET lotus-shader-preview-radiance
  SOURCE path_trace.slang INDEX 1 VARIANT preview
  ENTRIES fragment_main:fragment
  OPTIONS ${_ray_query_options} -DLOTUS_PREVIEW_ONLY=1
  DEPENDS ${_scene_modules})
lotus_add_slang_shader(
  TARGET lotus-shader-preview-shade
  SOURCE wavefront/wavefront.slang INDEX 2 VARIANT preview
  ENTRIES wavefront_main:compute
  OPTIONS ${_ray_query_options} -DLOTUS_PREVIEW_ONLY=1
  DEPENDS ${_scene_modules})
list(APPEND _scene_stages lotus-shader-preview-radiance lotus-shader-preview-shade)

# Keep the original pipelines byte-for-byte available when replay is off.
if(LOTUS_GI_CONTROL)
  foreach(kernel RANGE 0 3)
    lotus_add_slang_shader(
      TARGET lotus-shader-gi-${kernel}
      SOURCE wavefront/wavefront.slang INDEX ${kernel} VARIANT gi
      ENTRIES wavefront_main:compute
      OPTIONS ${_ray_query_options} -DLOTUS_GI_CONTROL=1
      DEPENDS ${_scene_modules})
    list(APPEND _scene_stages lotus-shader-gi-${kernel})
  endforeach()
  lotus_add_slang_shader(
    TARGET lotus-shader-gi-preview
    SOURCE wavefront/wavefront.slang INDEX 2 VARIANT preview.gi
    ENTRIES wavefront_main:compute
    OPTIONS ${_ray_query_options} -DLOTUS_PREVIEW_ONLY=1 -DLOTUS_GI_CONTROL=1
    DEPENDS ${_scene_modules})
  list(APPEND _scene_stages lotus-shader-gi-preview)
endif()

# Present's debug views: the latest frame's debug products as display
# colours.
lotus_add_slang_shader(
  TARGET lotus-shader-present-view
  SOURCE present/present_view.slang
  ENTRIES present_main:compute)

# Every shader a renderer loads, in the one directory that ShadersIn
# (include/lotus/vulkan_backend.hpp) names the files in. Hosts stage or
# install LOTUS_SHADER_OUTPUTS; build-tree checks may read
# LOTUS_SHADER_DIRECTORY in place.
set(_shaders lotus-shader-triangle ${_scene_stages}
  lotus-shader-present-view)
add_custom_target(lotus-shaders)
add_dependencies(lotus-shaders ${_shaders})
foreach(_shader IN LISTS _shaders)
  get_target_property(_outputs ${_shader} LOTUS_SHADER_OUTPUTS)
  set_property(TARGET lotus-shaders APPEND PROPERTY
    LOTUS_SHADER_OUTPUTS ${_outputs})
endforeach()
set_property(TARGET lotus-shaders PROPERTY
  LOTUS_SHADER_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

lotus_install_shaders(DESTINATION "${CMAKE_INSTALL_BINDIR}/shaders")
