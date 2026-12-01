# cyber_photon: the hybrid GPU path tracer (Photon Live). Direct3D 12 only for
# now: the shaders are compiled offline with the Windows SDK's FXC and embedded,
# so a renderer starts without a multi-second runtime shader compile.

if(NOT WIN32 OR NOT CYBER_RHI_ENABLE_D3D12)
    return()
endif()

set(_photon_fxc_hints)
file(GLOB _photon_sdk_bins LIST_DIRECTORIES true
     "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin/10.*/x64")
list(SORT _photon_sdk_bins COMPARE NATURAL ORDER DESCENDING)
find_program(PHOTON_FXC fxc HINTS ${_photon_sdk_bins} "$ENV{WindowsSdkVerBinPath}/x64")
if(NOT PHOTON_FXC)
    message(WARNING "fxc.exe was not found; cyber_photon and its products are skipped")
    return()
endif()

set(_photon_shader_dir "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
set(_photon_out_dir "${CMAKE_CURRENT_BINARY_DIR}/shaders")
# Every shader includes others (common, scene, cache...): any change rebuilds
# them all, so an edited include can never leave a stale compiled shader.
file(GLOB _photon_shader_sources CONFIGURE_DEPENDS "${_photon_shader_dir}/*.hlsl")
file(MAKE_DIRECTORY "${_photon_out_dir}")

# name | source | profile | defines
set(_photon_variants
    "kProbeTrace|probe_trace.hlsl|cs_5_1|"
    "kProbeBlendIrradiance|probe_blend.hlsl|cs_5_1|"
    "kProbeBlendDistance|probe_blend.hlsl|cs_5_1|DISTANCE=1"
    "kGbuffer|gbuffer.hlsl|cs_5_1|"
    "kLightVis|lightvis.hlsl|cs_5_1|"
    "kReflect|reflect.hlsl|cs_5_1|"
    "kGlossy|glossy.hlsl|cs_5_1|"
    "kGlossyFilter|glossy_filter.hlsl|cs_5_1|"
    "kShade|shade.hlsl|cs_5_1|"
    "kEdgeArgs|edge.hlsl|cs_5_1|EDGE_ARGS=1"
    "kEdgeAa|edge.hlsl|cs_5_1|"
    "kEdgeResolve|edge.hlsl|cs_5_1|EDGE_RESOLVE=1"
    "kTsr|tsr.hlsl|cs_5_1|"
    "kSelection|selection.hlsl|cs_5_1|"
    "kLinesClear|lines.hlsl|cs_5_1|LINES_CLEAR=1"
    "kLinesDraw|lines.hlsl|cs_5_1|"
    "kBloomDown|bloom.hlsl|cs_5_1|DOWNSAMPLE=1"
    "kBloomExposure|bloom.hlsl|cs_5_1|EXPOSURE=1"
    "kBloomBlurH|bloom.hlsl|cs_5_1|BLUR_H=1"
    "kBloomBlurV|bloom.hlsl|cs_5_1|BLUR_V=1"
    "kPresentVs|present.hlsl|vs_5_1|VERTEX=1"
    "kPresentPs|present.hlsl|ps_5_1|"
)

set(_photon_names)
set(_photon_objects)
foreach(variant IN LISTS _photon_variants)
    string(REPLACE "|" ";" parts "${variant}")
    list(GET parts 0 name)
    list(GET parts 1 source)
    list(GET parts 2 profile)
    list(LENGTH parts partCount)
    set(defineArgs)
    if(partCount GREATER 3)
        list(GET parts 3 define)
        if(define)
            set(defineArgs /D ${define})
        endif()
    endif()
    set(object "${_photon_out_dir}/${name}.cso")
    add_custom_command(
        OUTPUT "${object}"
        COMMAND "${PHOTON_FXC}" /nologo /T ${profile} /E main /O3 /Ges ${defineArgs}
                /I "${_photon_shader_dir}" /Fo "${object}" "${_photon_shader_dir}/${source}"
        DEPENDS ${_photon_shader_sources}
        COMMENT "Compiling Photon shader ${name}"
        VERBATIM
    )
    list(APPEND _photon_names ${name})
    list(APPEND _photon_objects "${object}")
endforeach()

set(_photon_header "${CMAKE_CURRENT_BINARY_DIR}/generated/photon_shaders.h")
string(REPLACE ";" "|" _photon_names_arg "${_photon_names}")
string(REPLACE ";" "|" _photon_objects_arg "${_photon_objects}")
add_custom_command(
    OUTPUT "${_photon_header}"
    COMMAND "${CMAKE_COMMAND}" "-DOUTPUT=${_photon_header}" "-DNAMES=${_photon_names_arg}"
            "-DFILES=${_photon_objects_arg}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_shaders.cmake"
    DEPENDS ${_photon_objects} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_shaders.cmake"
    COMMENT "Embedding Photon shaders"
    VERBATIM
)

cyber_add_module(
    NAME photon
    LAYER 3
    SOURCES
        src/dynamic_resolution.cpp
        src/live_renderer.cpp
        src/scalability.cpp
        src/scene.cpp
        src/sky.cpp
    PUBLIC_HEADERS
        include/cyber/photon/dynamic_resolution.h
        include/cyber/photon/live_renderer.h
        include/cyber/photon/math.h
        include/cyber/photon/scalability.h
        include/cyber/photon/scene.h
        include/cyber/photon/sky.h
    DEPENDS
        cyber_core
        cyber_memory
        cyber_platform
        cyber_rhi
)

target_sources(cyber_photon PRIVATE "${_photon_header}")
target_include_directories(cyber_photon PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(cyber_photon PRIVATE _CRT_SECURE_NO_WARNINGS)

# The scalability controller is plain arithmetic: tested without a GPU.
cyber_add_test(
    NAME photon_scalability
    SOURCES tests/scalability_test.cpp
    DEPENDS photon
)
