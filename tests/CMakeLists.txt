if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    if(CMAKE_OSX_SYSROOT MATCHES "[Ii][Pp]hone[Ss]imulator")
        set(KOVA_IOS_SIMULATOR "" CACHE STRING "Booted simulator UDID for executing UIKit tests")
        add_executable(kova_ui_host_ios_tests MACOSX_BUNDLE test_ui_host_ios.mm)
        target_compile_options(kova_ui_host_ios_tests PRIVATE -fobjc-arc)
        target_link_libraries(kova_ui_host_ios_tests PRIVATE kova_ui_host_ios)
        set_target_properties(kova_ui_host_ios_tests PROPERTIES MACOSX_BUNDLE_INFO_PLIST
            "${PROJECT_SOURCE_DIR}/packaging/apple/HostTests-Info.plist")
        if(KOVA_IOS_SIMULATOR)
            add_test(NAME kova_ui_host_ios_tests
                COMMAND bash "${PROJECT_SOURCE_DIR}/scripts/test_ios_host.sh"
                    "${KOVA_IOS_SIMULATOR}" "$<TARGET_BUNDLE_DIR:kova_ui_host_ios_tests>")
            set_tests_properties(kova_ui_host_ios_tests PROPERTIES TIMEOUT 90)
        endif()
    endif()
    return()
endif()

function(kova_ui_test target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE ${ARGN})
    add_test(NAME ${target} COMMAND ${target})
endfunction()

# Native OS Host Handle, PAL C11 ABI, Font Fallback & Ed25519 Sandbox Tests (<= 2,200 LOC native budget).
kova_ui_test(kova_app_infra_stage1_tests test_app_infra_stage1.cpp kova_ui)
kova_ui_test(kova_render_tape_pixel_tests test_render_tape_pixels.cpp kova_ui)
kova_ui_test(kova_pal_png_tests test_pal_png.cpp kova_ui)
if(APPLE OR WIN32)
    kova_ui_test(kova_pal_text_tests test_pal_text.cpp kova_ui)
endif()
kova_ui_test(kova_app_infra_stage2_tests test_app_infra_stage2.cpp kova_ui)
kova_ui_test(kova_mono_font_fallback_color_emoji_tests test_mono_font_fallback_color_emoji.cpp kova_ui)
kova_ui_test(kova_ui_host_c_abi_tests test_ui_host_c_abi.cpp kova_ui)
kova_ui_test(test_ui_host_android test_ui_host_android.cpp kova_ui_host_android)
kova_ui_test(kova_ui_hosts_pal_smoke_tests test_ui_hosts_pal_smoke.cpp
    kova_ui_host_gtk4 kova_ui_host_win32 kova_ui_host_android kova_ui_host_gpui Threads::Threads)
if(TARGET kova_kview_rt)
    kova_ui_test(kova_ed25519_sandbox_tests test_ed25519_sandbox.cpp kova_kview_rt)
    if(MSVC)
        set_property(TARGET kova_ed25519_sandbox_tests PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
endif()
kova_ui_test(kova_ui_gpu_view_tests test_ui_gpu_view.cpp kova_ui_host_win32 Threads::Threads)
set_tests_properties(kova_ui_gpu_view_tests PROPERTIES TIMEOUT 30)
if(KOVA_UI_ENABLE_GTK4)
    target_link_libraries(kova_ui_gpu_view_tests PRIVATE kova_ui_host_gtk4)
    add_test(NAME kova_gtk4_x11_wayland_tests COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/scripts/test_gtk4_x11_wayland.py"
        --kova "${KOVA_UI_KOVA_BIN}" --build-dir "${PROJECT_BINARY_DIR}")
    set_tests_properties(kova_gtk4_x11_wayland_tests PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180
        ENVIRONMENT "TMPDIR=${PROJECT_BINARY_DIR}")
endif()
if(APPLE)
    set_source_files_properties(test_ui_gpu_view.cpp PROPERTIES LANGUAGE OBJCXX)
    target_compile_options(kova_ui_gpu_view_tests PRIVATE -fobjc-arc)
    target_link_libraries(kova_ui_gpu_view_tests PRIVATE kova_ui_host_macos)
endif()

# Dynamic glibc dlopen() + Pure-Kova state_snap_migration_runner harness for test_stage1_state_snap.py.
kova_import_object(KOVA_STATE_SNAP_MIGRATION_OBJ "state_snap_migration_runner.o")
add_executable(kova_stage1_state_snap_migration
    support/migration_entry.c
    "${PROJECT_SOURCE_DIR}/src/pal/sys_pal.c"
    "${KOVA_STATE_SNAP_MIGRATION_OBJ}")
target_link_libraries(kova_stage1_state_snap_migration PRIVATE kova_ui_runtime)

# Pure-Kova Comprehensive Unit, CLI, Clock/Controller & Packaging Test Suites (zero yyjson / zero C++ KovaClient).
add_test(NAME kova_handoff_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_handoff.kova")
set_tests_properties(kova_handoff_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180)
add_test(NAME kova_text_tape_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_text_tape.kova")
set_tests_properties(kova_text_tape_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180)
add_test(NAME kova_supervisor_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_supervisor.kova")
set_tests_properties(kova_supervisor_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180)
add_test(NAME kova_app_scopes_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_app_scopes.kova")
add_test(NAME kova_app_mcp_host_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_app_mcp_host.kova")
add_test(NAME kova_desktop_sdk_contract_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_desktop_sdk_contract.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_appkit_host_contract_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_appkit_host_contract.kova")
add_test(NAME kova_unified_input_ime_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_unified_input_ime.kova")
add_test(NAME kova_async_transfer_services_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_async_transfer_services.kova")
add_test(NAME kova_surface_partial_present_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_surface_partial_present.kova")
add_test(NAME kova_instance_font_unicode_stream_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_instance_font_unicode_stream.kova")
add_test(NAME kova_public_workbench_sdk_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_public_workbench_sdk.kova")
add_test(NAME kova_pure_view_backend_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_view_backend.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_pure_tooling_cli_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_tooling_cli.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_pure_cdp_dev_host_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_cdp_dev_host.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_pure_cdp_document_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_cdp_document.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_pure_cdp_focus_press_guard_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_cdp_focus_press_guard.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_pure_scene_core_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_scene_core.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_hybrid_sdk_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${PROJECT_SOURCE_DIR}/examples/hybrid_chart/main.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_pure_tui_workbench_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_tui_workbench.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_ui_clock_controller_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_clock_controller.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_ui_kov1515_guards_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_kov1515_guards.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_ui_rendertape_color_token_themes_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_rendertape_color_token_themes.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME kova_ui_fmt_lint_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_fmt_lint.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
add_test(NAME test_ui_package_cli COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_package_evidence.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
set_tests_properties(
    kova_app_scopes_tests
    kova_app_mcp_host_tests
    kova_desktop_sdk_contract_tests
    kova_appkit_host_contract_tests
    kova_unified_input_ime_tests
    kova_async_transfer_services_tests
    kova_surface_partial_present_tests
    kova_instance_font_unicode_stream_tests
    kova_public_workbench_sdk_tests
    kova_pure_view_backend_tests
    kova_pure_tooling_cli_tests
    kova_pure_cdp_dev_host_tests
    kova_pure_cdp_document_tests
    kova_pure_cdp_focus_press_guard_tests
    kova_pure_scene_core_tests
    kova_hybrid_sdk_tests
    kova_pure_tui_workbench_tests
    kova_ui_clock_controller_tests
    kova_ui_kov1515_guards_tests
    kova_ui_rendertape_color_token_themes_tests
    kova_ui_fmt_lint_tests
    test_ui_package_cli
    PROPERTIES
        TIMEOUT 180
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_UI_SOURCE_DIR=${PROJECT_SOURCE_DIR};KOVA_UI_BIN=${KOVA_UI_EXE};KOVA_UI_SIM_BIN=${KOVA_UI_SIM_EXE};KOVA_UI_FIXTURES=${PROJECT_SOURCE_DIR}/conformance/fixtures;KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
if(UNIX)
    add_test(NAME kova_pure_ansi_tui_host_hygiene_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ansi_tui_host_hygiene.kova"
        "--link-lib=$<TARGET_FILE:kova_pal_sys>")
    set_tests_properties(kova_pure_ansi_tui_host_hygiene_tests PROPERTIES
        TIMEOUT 180
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_UI_SOURCE_DIR=${PROJECT_SOURCE_DIR};KOVA_UI_BIN=${KOVA_UI_EXE};KOVA_UI_SIM_BIN=${KOVA_UI_SIM_EXE};KOVA_UI_FIXTURES=${PROJECT_SOURCE_DIR}/conformance/fixtures;KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
endif()

# Pure-Kova CLI Conformance & 120k-Row Workbench Frame-Budget Traces.
add_test(NAME kova_ui_verify_settings COMMAND "${KOVA_UI_EXE}" verify
    --fixtures "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    --format=json)
set_tests_properties(kova_ui_verify_settings PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 30)

foreach(scenario IN ITEMS data-table diff-view)
    add_test(NAME kova_ui_trace_${scenario}
        COMMAND "${KOVA_UI_EXE}" sim --trace --workbench ${scenario})
    set_tests_properties(kova_ui_trace_${scenario} PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 30)
endforeach()

# Stage-1 Conformance, Self-Drawn Surfaces, Agent Views & PAL Link Arguments (zero ICU!).
set(kova_ui_pal_link_args "--link-lib=$<TARGET_FILE:kova_ui>")
if(NOT WIN32)
    list(APPEND kova_ui_pal_link_args "--link-lib=$<TARGET_FILE:PNG::PNG>")
endif()
if(ZLIB_FOUND)
    list(APPEND kova_ui_pal_link_args "--link-lib=$<TARGET_FILE:ZLIB::ZLIB>")
endif()
if(WIN32)
    list(APPEND kova_ui_pal_link_args "--link-lib=-ld2d1" "--link-lib=-ldwrite" "--link-lib=-lwindowscodecs" "--link-lib=-lole32")
elseif(APPLE)
    list(APPEND kova_ui_pal_link_args "--link-lib=-framework" "--link-lib=Foundation" "--link-lib=-framework" "--link-lib=CoreText" "--link-lib=-framework" "--link-lib=CoreGraphics" "--link-lib=-framework" "--link-lib=ImageIO" "--link-lib=-lc++")
    if(KOVA_UI_ENABLE_WEBP)
        foreach(_lib IN LISTS KOVA_WEBP_LINK_LIBRARIES)
            list(APPEND kova_ui_pal_link_args "--link-lib=${_lib}")
        endforeach()
    endif()
else()
    foreach(_lib IN LISTS KOVA_CANVAS_LINK_LIBRARIES)
        list(APPEND kova_ui_pal_link_args "--link-lib=${_lib}")
    endforeach()
    if(KOVA_UI_ENABLE_WEBP)
        foreach(_lib IN LISTS KOVA_WEBP_LINK_LIBRARIES)
            list(APPEND kova_ui_pal_link_args "--link-lib=${_lib}")
        endforeach()
    endif()
    list(APPEND kova_ui_pal_link_args "--link-lib=-lstdc++" "--link-lib=-lm")
endif()

add_test(NAME kova_win32_host_contract_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_win32_host_contract.kova"
    "--link-lib=$<TARGET_FILE:kova_ui_host_win32>" ${kova_ui_pal_link_args})
set_tests_properties(kova_win32_host_contract_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180
    ENVIRONMENT "TMPDIR=${PROJECT_BINARY_DIR};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
add_test(NAME kova_hybrid_component_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_hybrid.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_hybrid_component_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180)
add_test(NAME kova_ui_canvas_recorder_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_canvas_recorder.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_ui_canvas_recorder_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180)
add_test(NAME kova_ui_canvas_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_canvas_and_mono_grid.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_surface_variable_list_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_variable_list.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_surface_diff_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_diff_surface.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_surface_rich_doc_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_rich_doc_surface.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_surface_rich_input_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_rich_input.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_surface_wave2_timeline_overlay_tests COMMAND "${KOVA_UI_KOVA_BIN}" run --release
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_timeline_overlay.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_agent_md_stream_invariance_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/agent_views/test_md_stream_invariance.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_agent_interactions_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/agent_views/test_agent_interactions.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_agent_stream_4k_120hz_bench COMMAND "${KOVA_UI_KOVA_BIN}" run --release
    "${PROJECT_SOURCE_DIR}/benchmarks/bench_ui_agent_stream.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_example_agent_workbench COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${PROJECT_SOURCE_DIR}/examples/agent_workbench/main.kova" ${kova_ui_pal_link_args})
set_tests_properties(
    kova_ui_canvas_tests
    kova_surface_variable_list_tests
    kova_surface_diff_tests
    kova_surface_rich_doc_tests
    kova_surface_rich_input_tests
    kova_surface_wave2_timeline_overlay_tests
    kova_agent_md_stream_invariance_tests
    kova_agent_interactions_tests
    kova_agent_stream_4k_120hz_bench
    kova_example_agent_workbench
    PROPERTIES TIMEOUT 150 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_canvas COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/ui_canvas.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_stage1_ui_shaped_paragraph COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_shaped_paragraph.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_pure_m1_oracles_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_m1_oracles.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_ui_canvas kova_stage1_ui_shaped_paragraph kova_pure_m1_oracles_tests PROPERTIES
    TIMEOUT 120
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

set(kview_runtime_tests)
if(TARGET kova_kview_rt)
    add_test(NAME kova_kview_runtime_link COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/kview_runtime_link.kova"
        "--link-lib=$<TARGET_FILE:kova_kview_rt>")
    add_test(NAME kova_kview_package_opt_in COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/kview_package_opt_in.kova")
    list(APPEND kview_runtime_tests kova_kview_runtime_link kova_kview_package_opt_in)
endif()
set(view_tests_script "${CMAKE_CURRENT_SOURCE_DIR}/test_stage1_ui_views.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${view_tests_script}")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${view_tests_script}" --list-groups
    OUTPUT_VARIABLE view_groups OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
set(view_tests)
foreach(group IN LISTS view_groups)
    set(view_test kova_stage1_ui_views_${group})
    list(APPEND view_tests "${view_test}")
    add_test(NAME "${view_test}" COMMAND "${Python3_EXECUTABLE}" "${view_tests_script}"
        "${KOVA_UI_KOVA_BIN}" "${KOVA_UI_EXE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance" "${KOVA_UI_EXE}" "${group}")
endforeach()
add_test(NAME kova_stage1_state_snap COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_stage1_state_snap.py"
    "${KOVA_UI_KOVA_BIN}" "$<TARGET_FILE:kova_stage1_state_snap_migration>" "${KOVA_UI_EXE}")
set_tests_properties(${kview_runtime_tests} ${view_tests} kova_stage1_state_snap PROPERTIES
    TIMEOUT 180
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
if(WIN32)
    set_tests_properties(${view_tests} PROPERTIES TIMEOUT 600)
    set_tests_properties(kova_stage1_state_snap PROPERTIES TIMEOUT 360)
endif()

add_test(NAME kova_ui_gpu_view COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_gpu_view.kova")
add_test(NAME kova_ui_hatch_check COMMAND "${KOVA_UI_KOVA_BIN}" check
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_hatch.kova")
add_test(NAME kova_ui_workbench COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_workbench.kova")
add_test(NAME kova_ui_workbench_table COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_workbench_table.kova")
add_test(NAME kova_stage1_ui_rx_selector COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_rx_selector.kova")
# The native allocator hooks instrument executable/static malloc, calloc
# and realloc calls. Keep the portable capacity/semantic gate on every host.
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME kova_stage1_ui_rx_selector_native COMMAND "${KOVA_UI_KOVA_BIN}" bench
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_rx_selector_native.kova"
        --iterations=1 --warmup=0 --track-alloc=native --json)
    set_tests_properties(kova_stage1_ui_rx_selector_native PROPERTIES
        TIMEOUT 180
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
endif()
add_test(NAME kova_stage1_ui_behaviors_base COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_behaviors_base.kova")
add_test(NAME kova_stage1_ui_text_input_client COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_text_input_client.kova")
add_test(NAME kova_stage1_ui_motion_spring COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_motion_spring.kova")
set_tests_properties(
    kova_ui_gpu_view
    kova_ui_hatch_check
    kova_ui_workbench
    kova_ui_workbench_table
    kova_stage1_ui_rx_selector
    kova_stage1_ui_behaviors_base
    kova_stage1_ui_text_input_client
    kova_stage1_ui_motion_spring
    PROPERTIES
        TIMEOUT 180
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
if(WIN32)
    set_tests_properties(kova_stage1_ui_behaviors_base PROPERTIES TIMEOUT 600)
endif()

add_test(NAME kova_showcase_app COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_showcase.py" "${KOVA_UI_EXE}"
    "${PROJECT_SOURCE_DIR}/examples/showcase" "${KOVA_UI_KOVA_BIN}")
set_tests_properties(kova_showcase_app PROPERTIES
    TIMEOUT 180
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
add_test(NAME kova_showcase_canvas COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_showcase_canvas.py" "${KOVA_UI_EXE}"
    "${PROJECT_SOURCE_DIR}/examples/showcase" "${KOVA_UI_KOVA_BIN}")
set_tests_properties(kova_showcase_canvas PROPERTIES
    TIMEOUT 180
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

# Wasm / Web Runtime Node.js Tests.
find_program(KOVA_NODE_EXECUTABLE NAMES node nodejs)
if(KOVA_NODE_EXECUTABLE)
    add_test(NAME kova_wasm_ui_shader COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_wasm_ui_shader.mjs")
    add_test(NAME kova_wasm_ui_resume COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_wasm_ui_resume.mjs")
    add_test(NAME kova_web_transfer COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_web_transfer.mjs")
    set_tests_properties(kova_wasm_ui_resume PROPERTIES
        TIMEOUT 120
        ENVIRONMENT "KOVA_SDK_DIR=${KOVA_SDK_DIR}")
endif()

# Live CDP / Dev-Session / Contract / App-Infra Python E2E Suites against Pure-Kova kova_ui_dev_host.
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME kova_cdp_dev_session_contract_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/contracts/cdp-dev-session/verify.py")
    add_test(NAME kova_worktree_isolation_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_worktree_isolation.py")
    add_test(NAME kova_app_infra_v1_tests
        COMMAND "${Python3_EXECUTABLE}" -m unittest
            "${PROJECT_SOURCE_DIR}/tests/app_infra/test_r1_display_list.py"
            "${PROJECT_SOURCE_DIR}/tests/app_infra/test_u1_drawn_surface.py"
            "${PROJECT_SOURCE_DIR}/tests/app_infra/test_u2_hybrid_chart_slice.py")
    set_tests_properties(kova_cdp_dev_session_contract_tests kova_worktree_isolation_tests kova_app_infra_v1_tests
        PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 30)

    if(UNIX OR WIN32)
        add_test(NAME kova_evidence_bundle_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_evidence_bundle.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        add_test(NAME kova_fixture_replay_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_fixture_replay.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        add_test(NAME kova_dev_host_e2e_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_dev_host_e2e.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        add_test(NAME kova_cdp_wire_e2e_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_cdp_wire_e2e.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        add_test(NAME kova_resource_budget_reaper_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_resource_budget_reaper.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        add_test(NAME kova_hline_live_cdp_e2e_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_hline_edit_to_observe_e2e.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        add_test(NAME kova_agent_loop_e2e_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_agent_loop_e2e.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        add_test(NAME kova_dual_worktree_signoff_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_dual_worktree_signoff.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        add_test(NAME kova_edit_batch_builder_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_edit_batch_builder.py"
                "${KOVA_UI_DEV_HOST_EXE}")
        set_tests_properties(
            kova_evidence_bundle_tests
            kova_fixture_replay_tests
            kova_dev_host_e2e_tests
            kova_cdp_wire_e2e_tests
            kova_resource_budget_reaper_tests
            kova_hline_live_cdp_e2e_tests
            kova_agent_loop_e2e_tests
            kova_edit_batch_builder_tests
            PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 60)
        set_tests_properties(kova_dual_worktree_signoff_tests
            PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 90)
        # Both invoke the compiler and lower real KVW1 snapshots while a live
        # host serves timed WebSocket requests. Keep the existing deadlines.
        set_tests_properties(kova_edit_batch_builder_tests kova_fixture_replay_tests
            PROPERTIES RUN_SERIAL TRUE)
        set_property(TEST kova_edit_batch_builder_tests kova_fixture_replay_tests APPEND PROPERTY
            ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_UI_BIN=${KOVA_UI_EXE};KOVA_UI_SOURCE_DIR=${PROJECT_SOURCE_DIR};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    endif()
endif()

# De-C++ Wave 2 quantitative budget & frozen-ABI gate + frozen surfaces contracts (KOV-1503 / KOV-1510).
add_test(NAME kova_decpp_budget_gate
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/check_decpp_budget.py" --strict)
set_tests_properties(kova_decpp_budget_gate PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 30)

add_test(NAME kova_surfaces_contracts_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_surface_contracts.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
set_tests_properties(kova_surfaces_contracts_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 90
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_handoff_rejections COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/negative/check_handoff.py" "${KOVA_UI_KOVA_BIN}")

add_test(NAME kova_sdk_surfaces_selection_vax_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_sdk_surfaces_selection_vax.kova")
set_tests_properties(kova_sdk_surfaces_selection_vax_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_paint_skia_facade_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_paint_skia_facade.kova")
set_tests_properties(kova_ui_paint_skia_facade_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_rich_surfaces_wave_a_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_rich_surfaces_wave_a.kova")
set_tests_properties(kova_rich_surfaces_wave_a_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_rich_surfaces_wave_b_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_paragraph_shaper_and_rich_doc.kova")
set_tests_properties(kova_rich_surfaces_wave_b_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_viewport_session_lifecycle_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_viewport_session_lifecycle.kova")
set_tests_properties(kova_viewport_session_lifecycle_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_fulltext_ax_and_text_mapping_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_fulltext_ax_and_text_mapping.kova")
set_tests_properties(kova_fulltext_ax_and_text_mapping_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_snapshot_signal_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_snapshot_signal.kova")
set_tests_properties(kova_snapshot_signal_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_drawn_component_lifecycle_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_drawn_component_lifecycle.kova")
set_tests_properties(kova_drawn_component_lifecycle_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_subscription_owner_rollback_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_subscription_owner_rollback.kova")
set_tests_properties(kova_subscription_owner_rollback_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
add_test(NAME kova_paragraph_cache_lease_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_paragraph_cache_lease.kova")
set_tests_properties(kova_paragraph_cache_lease_tests PROPERTIES
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    LABELS "pure_kova;ui_manager;kov_1761"
)

add_test(NAME kova_retained_recording_and_paintslot_gen_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_retained_recording_and_paintslot_gen.kova")
set_tests_properties(kova_retained_recording_and_paintslot_gen_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_independent_scroll_domain_damage_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_independent_scroll_domain_damage.kova")
set_tests_properties(kova_independent_scroll_domain_damage_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_incremental_render_oracle_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_incremental_render_oracle.kova")
set_tests_properties(kova_incremental_render_oracle_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_notebook_dual_engine_sdk_consumer_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${PROJECT_SOURCE_DIR}/examples/desktop_sdk/notebook_dual_engine_consumer.kova")
set_tests_properties(kova_notebook_dual_engine_sdk_consumer_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_kit_tokens_and_primitives_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_kit_tokens_and_primitives.kova")
set_tests_properties(kova_ui_kit_tokens_and_primitives_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_kit_composites_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_kit_composites.kova")
set_tests_properties(kova_ui_kit_composites_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_aesthetic_diagnostics_w1301_w1306_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_aesthetic_diagnostics_w1301_w1306.kova")
set_tests_properties(kova_aesthetic_diagnostics_w1301_w1306_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_violation_overlay_and_provenance_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_violation_overlay_and_provenance.kova")
set_tests_properties(kova_violation_overlay_and_provenance_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_kit_elements_and_theme_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_kit_elements_and_theme.kova")
set_tests_properties(kova_ui_kit_elements_and_theme_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_kit_forms_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_kit_forms.kova")
set_tests_properties(kova_ui_kit_forms_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_kit_overlays_and_nav_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_kit_overlays_and_nav.kova")
set_tests_properties(kova_ui_kit_overlays_and_nav_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_notebook_dual_engine_core_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${PROJECT_SOURCE_DIR}/examples/notebook_workbench/test_notebook_dual_engine_core.kova")
set_tests_properties(kova_notebook_dual_engine_core_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_kit_full_showcase_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_kit_full_showcase.kova")
set_tests_properties(kova_ui_kit_full_showcase_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_notebook_workbench_and_oracle_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${PROJECT_SOURCE_DIR}/examples/notebook_workbench/test_notebook_workbench_and_oracle.kova")
set_tests_properties(kova_notebook_workbench_and_oracle_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_example_notebook_workbench_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${PROJECT_SOURCE_DIR}/examples/notebook_workbench/main.kova")
set_tests_properties(kova_example_notebook_workbench_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_component_sim_verify_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_component_sim_verify.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
set_tests_properties(kova_component_sim_verify_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_UI_BIN=${KOVA_UI_EXE};KOVA_UI_SOURCE_DIR=${PROJECT_SOURCE_DIR};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
