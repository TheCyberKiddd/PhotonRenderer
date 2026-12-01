add_library(cyber_software_renderer_plugin SHARED
    ../engines/cyber_software_renderer/plugin/software_plugin.cpp
)
target_compile_features(cyber_software_renderer_plugin PRIVATE cxx_std_20)
target_compile_definitions(cyber_software_renderer_plugin PRIVATE CG_PLUGIN_BUILD)
target_link_libraries(cyber_software_renderer_plugin PRIVATE
    cyber::graphics_api
    cyber::software_renderer
)
cyber_apply_warnings(cyber_software_renderer_plugin)
if(CYBER_RUNTIME_OPTIONS)
    target_compile_options(cyber_software_renderer_plugin PRIVATE ${CYBER_RUNTIME_OPTIONS})
endif()
set_target_properties(cyber_software_renderer_plugin PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
    OUTPUT_NAME cyber_software_renderer
)
install(TARGETS cyber_software_renderer_plugin
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

if(CYBER_RHI_ENABLE_D3D12 AND WIN32)
    add_library(cyber_d3d12_renderer_plugin SHARED d3d12_renderer_plugin.cpp)
    target_compile_features(cyber_d3d12_renderer_plugin PRIVATE cxx_std_20)
    target_compile_definitions(cyber_d3d12_renderer_plugin PRIVATE CG_PLUGIN_BUILD)
    target_link_libraries(cyber_d3d12_renderer_plugin PRIVATE
        cyber::graphics_api
        cyber::math
        cyber::memory
        cyber::rhi
    )
    cyber_apply_warnings(cyber_d3d12_renderer_plugin)
    if(CYBER_RUNTIME_OPTIONS)
        target_compile_options(cyber_d3d12_renderer_plugin PRIVATE ${CYBER_RUNTIME_OPTIONS})
    endif()
    set_target_properties(cyber_d3d12_renderer_plugin PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS NO
        OUTPUT_NAME cyber_d3d12_renderer
    )
    install(TARGETS cyber_d3d12_renderer_plugin
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
endif()

# The Photon path tracer as a renderer product: headless, or presenting into a
# host window (ADR 0035).
if(TARGET cyber_photon)
    add_library(cyber_photon_renderer_plugin SHARED
        photon_renderer_plugin.cpp
        photon_display.cpp
        photon_display.h
    )
    target_compile_features(cyber_photon_renderer_plugin PRIVATE cxx_std_20)
    target_compile_definitions(cyber_photon_renderer_plugin PRIVATE CG_PLUGIN_BUILD)
    target_link_libraries(cyber_photon_renderer_plugin PRIVATE
        cyber::graphics_api
        cyber::core
        cyber::memory
        cyber::platform
        cyber::rhi
        cyber::photon
    )
    if(WIN32)
        # The display's refresh timing for frame pacing.
        target_link_libraries(cyber_photon_renderer_plugin PRIVATE dwmapi user32)
    endif()
    cyber_apply_warnings(cyber_photon_renderer_plugin)
    if(CYBER_RUNTIME_OPTIONS)
        target_compile_options(cyber_photon_renderer_plugin PRIVATE ${CYBER_RUNTIME_OPTIONS})
    endif()
    set_target_properties(cyber_photon_renderer_plugin PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS NO
        OUTPUT_NAME cyber_photon_renderer
    )
    install(TARGETS cyber_photon_renderer_plugin
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )

    cyber_add_test(
        NAME photon_renderer_plugin
        SOURCES tests/photon_plugin_test.cpp
        DEPENDS plugin_host
    )
    if(TARGET cyber_test_photon_renderer_plugin)
        target_compile_definitions(cyber_test_photon_renderer_plugin PRIVATE
            CYBER_TEST_PHOTON_PLUGIN_PATH="$<TARGET_FILE:cyber_photon_renderer_plugin>"
        )
        add_dependencies(cyber_test_photon_renderer_plugin cyber_photon_renderer_plugin)
        set_tests_properties(photon_renderer_plugin PROPERTIES SKIP_RETURN_CODE 77)
    endif()
endif()
