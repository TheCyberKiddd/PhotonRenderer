# Photon Live: the interactive viewer for the cyber_photon path tracer. The
# renderer itself lives in engines/cyber_photon; this sample adds the window,
# the viewport camera, the performance engine, and the showcase scene loop.

if(NOT TARGET cyber_photon)
    return()
endif()

add_executable(cyber_sample_photon_live
    main.cpp
    photon_camera.cpp
    photon_perf.cpp
)
target_include_directories(cyber_sample_photon_live PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(cyber_sample_photon_live PRIVATE
    cyber::core
    cyber::memory
    cyber::platform
    cyber::rhi
    cyber::photon
    gdi32
    advapi32
)
target_compile_definitions(cyber_sample_photon_live PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_features(cyber_sample_photon_live PRIVATE cxx_std_20)
cyber_apply_warnings(cyber_sample_photon_live)

if(CYBER_RUNTIME_OPTIONS)
    target_compile_options(cyber_sample_photon_live PRIVATE ${CYBER_RUNTIME_OPTIONS})
endif()

set_target_properties(cyber_sample_photon_live PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
