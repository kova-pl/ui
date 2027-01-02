if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    if(CMAKE_OSX_SYSROOT MATCHES "[Ii][Pp]hone[Ss]imulator")
        set(KOVA_IOS_SIMULATOR "" CACHE STRING "Booted simulator UDID for executing UIKit tests")
    endif()
    return()
endif()

function(kova_ui_test target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE ${ARGN})
    add_test(NAME ${target} COMMAND ${target})
endfunction()

add_executable(kova_os_caps_abi_tests os_caps_sim/test_os_caps_abi.c)
target_link_libraries(kova_os_caps_abi_tests PRIVATE kova_ui)
target_include_directories(kova_os_caps_abi_tests PRIVATE "${PROJECT_SOURCE_DIR}/include")
set_target_properties(kova_os_caps_abi_tests PROPERTIES C_STANDARD 11 LINKER_LANGUAGE CXX)
add_test(NAME kova_os_caps_abi_tests COMMAND kova_os_caps_abi_tests)

kova_ui_test(kova_ime_a11y_host_contract_tests ime_a11y/test_ime_a11y_host_contract.cpp
    kova_ui_host_win32 kova_ui_host_gtk4 $<TARGET_NAME_IF_EXISTS:kova_apple_common> kova_ui)
target_link_options(kova_ime_a11y_host_contract_tests PRIVATE
    "$<$<PLATFORM_ID:Darwin>:LINKER:-dead_strip>"
    "$<$<AND:$<BOOL:${UNIX}>,$<NOT:$<BOOL:${APPLE}>>>:LINKER:--gc-sections>")

# Native OS Host Handle, PAL C11 ABI and Font Fallback Tests (<= 2,200 LOC native budget).
kova_ui_test(kova_gpu_batch_tests gpu_batch_tests.cpp kova_ui)
kova_ui_test(kova_render_tape_pixel_tests test_render_tape_pixels.cpp kova_ui)
kova_ui_test(kova_pal_png_tests test_pal_png.cpp kova_ui)
if(APPLE OR WIN32)
    kova_ui_test(kova_pal_text_tests test_pal_text.cpp kova_ui)
endif()
kova_ui_test(kova_mono_font_fallback_color_emoji_tests test_mono_font_fallback_color_emoji.cpp kova_ui)
kova_ui_test(kova_ui_gpu_view_tests test_ui_gpu_view.cpp kova_ui_host_win32 Threads::Threads)
set_tests_properties(kova_ui_gpu_view_tests PROPERTIES TIMEOUT 30)
add_executable(kova_desktop_shell_mixed_dpi_tests
    test_ui_desktop_shell_mixed_dpi.cpp
    "${PROJECT_SOURCE_DIR}/src/ui_host/win32/desktop_shell_win32.cpp")
target_compile_definitions(kova_desktop_shell_mixed_dpi_tests PRIVATE KOVA_DESKTOP_SHELL_TESTING=1)
if(WIN32)
    target_link_libraries(kova_desktop_shell_mixed_dpi_tests PRIVATE advapi32 gdi32 ole32 shell32 user32)
endif()
add_test(NAME kova_desktop_shell_mixed_dpi_tests COMMAND kova_desktop_shell_mixed_dpi_tests)
add_executable(kova_rtp2_decoder_tests test_rtp2_decoder.cpp)
target_include_directories(kova_rtp2_decoder_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/ui_host/macos")
add_test(NAME kova_rtp2_decoder_tests COMMAND kova_rtp2_decoder_tests)
add_executable(kova_android_wire_tests
    test_android_wire_cpp.cpp
    "${PROJECT_SOURCE_DIR}/src/ui_host/android/window_shell_android.cpp")
target_include_directories(kova_android_wire_tests PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_compile_features(kova_android_wire_tests PRIVATE cxx_std_20)
add_test(NAME kova_android_wire_tests COMMAND kova_android_wire_tests)
if(KOVA_UI_ENABLE_GTK4)
    target_link_libraries(kova_ui_gpu_view_tests PRIVATE kova_ui_host_gtk4)
endif()
if(APPLE)
    set_source_files_properties(test_ui_gpu_view.cpp PROPERTIES LANGUAGE OBJCXX)
    target_compile_options(kova_ui_gpu_view_tests PRIVATE -fobjc-arc)
    target_link_libraries(kova_ui_gpu_view_tests PRIVATE kova_ui_host_macos)
endif()
kova_ui_test(kova_ui_host_regression_tests test_ui_host_regressions.cpp kova_ui_host_gtk4 kova_ui_host_win32 Threads::Threads)
set_tests_properties(kova_ui_host_regression_tests PROPERTIES TIMEOUT 30)
if(APPLE)
    set_source_files_properties(test_ui_host_regressions.cpp PROPERTIES LANGUAGE OBJCXX)
    target_compile_options(kova_ui_host_regression_tests PRIVATE -fobjc-arc)
    target_link_libraries(kova_ui_host_regression_tests PRIVATE kova_apple_common)
endif()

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
add_test(NAME kova_w25_cdp_and_ws_http_purefix_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_w25_cdp_and_ws_http_purefix.kova"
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
    kova_w25_cdp_and_ws_http_purefix_tests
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
set(KOVA_UI_SIM_CASE_RESULTS "${PROJECT_BINARY_DIR}/.kova-cache/sim-case-results.json")
set(KOVA_UI_SIM_EVIDENCE "${PROJECT_BINARY_DIR}/.kova-cache/ui-evidence.jsonl")

add_test(NAME kova_ui_sim_settings_conformance COMMAND "${KOVA_UI_SIM_EXE}"
    --fixtures "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    --case-results "${KOVA_UI_SIM_CASE_RESULTS}")
set_tests_properties(kova_ui_sim_settings_conformance PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    TIMEOUT 30
    FIXTURES_SETUP kova_ui_sim_case_results)

add_test(NAME kova_ui_record_sim_evidence COMMAND "${KOVA_UI_EXE}" verify
    --fixtures "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    --evidence "${KOVA_UI_SIM_EVIDENCE}"
    --case-results "sim=${KOVA_UI_SIM_CASE_RESULTS}"
    --record-host sim
    --host-binary "sim=${KOVA_UI_SIM_EXE}"
    --format=json)
set_tests_properties(kova_ui_record_sim_evidence PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    TIMEOUT 30
    FIXTURES_REQUIRED kova_ui_sim_case_results
    FIXTURES_SETUP kova_ui_sim_evidence
    DEPENDS kova_ui_sim_settings_conformance)

add_test(NAME kova_ui_verify_settings COMMAND "${KOVA_UI_EXE}" verify
    --fixtures "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    --evidence "${KOVA_UI_SIM_EVIDENCE}"
    --host-binary "sim=${KOVA_UI_SIM_EXE}"
    --require-hosts sim
    --format=json)
set_tests_properties(kova_ui_verify_settings PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    TIMEOUT 30
    FIXTURES_REQUIRED "kova_ui_sim_case_results;kova_ui_sim_evidence"
    DEPENDS kova_ui_record_sim_evidence)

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
    # The Windows stage1 linker expects COFF names, not Unix -l switches.
    list(APPEND kova_ui_pal_link_args "--link-lib=d2d1.lib" "--link-lib=dwrite.lib"
        "--link-lib=windowscodecs.lib" "--link-lib=ole32.lib")
elseif(APPLE)
    list(APPEND kova_ui_pal_link_args "--link-lib=-framework" "--link-lib=Foundation" "--link-lib=-framework" "--link-lib=CoreText" "--link-lib=-framework" "--link-lib=CoreGraphics" "--link-lib=-framework" "--link-lib=ImageIO" "--link-lib=-framework" "--link-lib=CoreImage" "--link-lib=-lc++")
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

if(WIN32)
    # Only the full scene host contract requires an isolated Kova runtime.
    add_library(win32_host_contract SHARED win32_host_contract.def)
    set_target_properties(win32_host_contract PROPERTIES LINKER_LANGUAGE CXX)
    target_link_libraries(win32_host_contract PRIVATE kova_ui_host_win32)
    set(window_contract_link "--link-lib=$<TARGET_LINKER_FILE:win32_host_contract>" "--link-lib=$<TARGET_FILE:kova_pal_sys>")
else()
    set(window_contract_link "--link-lib=$<TARGET_FILE:kova_ui_host_win32>" ${kova_ui_pal_link_args})
endif()
add_test(NAME kova_win32_host_contract_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_win32_host_contract.kova"
    ${window_contract_link})
set_tests_properties(kova_win32_host_contract_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180
    ENVIRONMENT "TMPDIR=${PROJECT_BINARY_DIR};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
if(WIN32)
    set_property(TEST kova_win32_host_contract_tests APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:win32_host_contract>")
endif()
# The pinned nightly otherwise emits duplicate SharedHandle coroutine symbols
# across code generation units for this diagnostics entry point.
add_test(NAME kova_reactive_telemetry_diagnostics COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_reactive_telemetry_diagnostics.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_observe_r18d_telemetry COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_observe_r18d_telemetry.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_observe_destroy_alias COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_observe_destroy_alias.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_reactive_telemetry_diagnostics kova_observe_r18d_telemetry kova_observe_destroy_alias PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180 ENVIRONMENT "KOVA_CGU_COUNT=1")
add_test(NAME kova_hybrid_component_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_hybrid.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_hybrid_component_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180)
add_test(NAME kova_ui_canvas_recorder_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_canvas_recorder.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_ui_canvas_recorder_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180)
set(scene_contract_link ${kova_ui_pal_link_args})
if(WIN32)
    set(scene_contract_link ${window_contract_link})
endif()
add_test(NAME kova_surface_variable_list_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_variable_list.kova" ${scene_contract_link})
if(WIN32)
    set_property(TEST kova_surface_variable_list_tests APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:win32_host_contract>")
endif()
add_test(NAME kova_surface_diff_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_diff_surface.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_surface_rich_doc_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/surfaces/test_rich_doc_surface.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_w20_surfaces_runtime_regressions COMMAND "${KOVA_UI_KOVA_BIN}" test
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_w20_surfaces_and_runtime_regressions.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_w25_workbench_and_tree_view_purefix_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_w25_workbench_and_tree_view_purefix.kova" ${kova_ui_pal_link_args})
add_test(NAME kova_r18_rich_text_runs COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_r18_rich_text_runs.kova" ${kova_ui_pal_link_args})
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
    kova_surface_variable_list_tests
    kova_surface_diff_tests
    kova_surface_rich_doc_tests
    kova_w20_surfaces_runtime_regressions
    kova_w25_workbench_and_tree_view_purefix_tests
    kova_r18_rich_text_runs
    kova_surface_rich_input_tests
    kova_surface_wave2_timeline_overlay_tests
    kova_agent_md_stream_invariance_tests
    kova_agent_interactions_tests
    kova_agent_stream_4k_120hz_bench
    kova_example_agent_workbench
    PROPERTIES TIMEOUT 150 WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_pure_scene_core_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_scene_core.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>" ${kova_ui_pal_link_args})
set_tests_properties(kova_pure_scene_core_tests PROPERTIES
    TIMEOUT 180
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_UI_SOURCE_DIR=${PROJECT_SOURCE_DIR};KOVA_UI_BIN=${KOVA_UI_EXE};KOVA_UI_SIM_BIN=${KOVA_UI_SIM_EXE};KOVA_UI_FIXTURES=${PROJECT_SOURCE_DIR}/conformance/fixtures;KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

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

add_test(NAME kova_ui_gpu_view COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_gpu_view.kova")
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

# Wasm / Web Runtime Node.js Tests.
find_program(KOVA_NODE_EXECUTABLE NAMES node nodejs)
if(KOVA_NODE_EXECUTABLE)
    add_test(NAME kova_wasm_ui_shader COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_wasm_ui_shader.mjs")
    add_test(NAME kova_wasm_ui_a11y_agent COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_wasm_ui_a11y_agent.mjs")
    add_test(NAME kova_web_transfer COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_web_transfer.mjs")
    set_tests_properties(kova_wasm_ui_a11y_agent PROPERTIES
        TIMEOUT 120
        ENVIRONMENT "KOVA_SDK_DIR=${KOVA_SDK_DIR}")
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
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_paragraph_shaper_and_rich_doc.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_rich_surfaces_wave_b_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_viewport_session_lifecycle_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_viewport_session_lifecycle.kova")
set_tests_properties(kova_viewport_session_lifecycle_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_fulltext_ax_and_text_mapping_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_fulltext_ax_and_text_mapping.kova" ${kova_ui_pal_link_args})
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
    "${PROJECT_SOURCE_DIR}/examples/desktop_sdk/notebook_dual_engine_consumer.kova" ${kova_ui_pal_link_args})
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
    "${PROJECT_SOURCE_DIR}/examples/notebook_workbench/test_notebook_dual_engine_core.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_notebook_dual_engine_core_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_kit_full_showcase_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_kit_full_showcase.kova")
set_tests_properties(kova_ui_kit_full_showcase_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_notebook_workbench_and_oracle_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${PROJECT_SOURCE_DIR}/examples/notebook_workbench/test_notebook_workbench_and_oracle.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_notebook_workbench_and_oracle_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_example_notebook_workbench_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${PROJECT_SOURCE_DIR}/examples/notebook_workbench/main.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_example_notebook_workbench_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_component_sim_verify_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_component_sim_verify.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
set_tests_properties(kova_component_sim_verify_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_UI_BIN=${KOVA_UI_EXE};KOVA_UI_SOURCE_DIR=${PROJECT_SOURCE_DIR};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_pure_shared_device_lifecycle_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_shared_device_lifecycle.kova")

set(_kova_w24_san_args "")
if(UNIX)
    list(APPEND _kova_w24_san_args "--sanitize=mem")
endif()
add_test(NAME kova_w24_runtime_pal_render_purefix_tests COMMAND "${KOVA_UI_KOVA_BIN}" test ${_kova_w24_san_args}
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_w24_runtime_pal_render_purefix.kova"
    ${kova_ui_pal_link_args})
set_tests_properties(kova_w24_runtime_pal_render_purefix_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
set_tests_properties(kova_pure_shared_device_lifecycle_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_w29_scene_store_theme_infra_purefix_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_w29_scene_store_theme_infra_purefix.kova")
set_tests_properties(kova_w29_scene_store_theme_infra_purefix_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_py_retire_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_py_retire.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
set_tests_properties(kova_ui_py_retire_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_w28_behaviors_pal_purefix_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_w28_behaviors_pal_purefix.kova" ${kova_ui_pal_link_args})
set_tests_properties(kova_w28_behaviors_pal_purefix_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

# Tier 2B: Backend-agnostic Image Codecs (`x.ui.image`), SVG Rasterizer (`x.ui.svg`), and Modern i18n (`x.ui.i18n`).
set(_kova_tier2b_san_args "")
if(UNIX)
    list(APPEND _kova_tier2b_san_args "--sanitize=mem")
endif()

set(_kova_rust_sys_link_args "")
if(WIN32)
    list(APPEND _kova_rust_sys_link_args
        "--link-lib=-lws2_32" "--link-lib=-luserenv" "--link-lib=-lbcrypt" "--link-lib=-lntdll")
elseif(APPLE)
    list(APPEND _kova_rust_sys_link_args "--link-lib=-lm" "--link-lib=-lpthread")
elseif(UNIX)
    list(APPEND _kova_rust_sys_link_args "--link-lib=-lm" "--link-lib=-lpthread" "--link-lib=-ldl")
endif()

if(TARGET kova_ui_image_backend)
    set(_kova_image_link_args "--link-lib=$<TARGET_FILE:kova_ui_image_backend>")
    foreach(_lib IN LISTS KOVA_UI_IMAGE_BACKEND_LINK_LIBS)
        list(APPEND _kova_image_link_args "--link-lib=${_lib}")
    endforeach()
    if(UNIX AND NOT APPLE)
        list(APPEND _kova_image_link_args "--link-lib=-lm")
    endif()
    if(KOVA_UI_IMAGE_HAS_PNG AND KOVA_IMG_TURBOJPEG_FOUND AND KOVA_UI_ENABLE_WEBP)
        add_test(NAME kova_ui_image_codecs_tests COMMAND "${KOVA_UI_KOVA_BIN}" test ${_kova_tier2b_san_args}
            "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_image_codecs.kova"
            ${_kova_image_link_args})
        set_tests_properties(kova_ui_image_codecs_tests PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
            ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    endif()
    if(KOVA_UI_ENABLE_SVG AND KOVA_UI_IMAGE_HAS_PNG AND TARGET kova_ui_svg_backend)
        add_test(NAME kova_ui_svg_rasterizer_tests COMMAND "${KOVA_UI_KOVA_BIN}" test ${_kova_tier2b_san_args}
            "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_svg_rasterizer.kova"
            "--link-lib=$<TARGET_FILE:kova_ui_svg_backend>"
            ${_kova_image_link_args}
            ${_kova_rust_sys_link_args})
        set_tests_properties(kova_ui_svg_rasterizer_tests PROPERTIES
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
            ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    endif()
endif()

add_test(NAME kova_ui_i18n_modern_tests COMMAND "${KOVA_UI_KOVA_BIN}" test ${_kova_tier2b_san_args}
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_i18n_modern.kova")
set_tests_properties(kova_ui_i18n_modern_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_i18n_shadcn_tests COMMAND "${KOVA_UI_KOVA_BIN}" test ${_kova_tier2b_san_args}
    "${PROJECT_SOURCE_DIR}/x/ui/shadcn/i18n.kova")
set_tests_properties(kova_ui_i18n_shadcn_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

add_test(NAME kova_ui_i18n_pal_bridge_tests COMMAND "${KOVA_UI_KOVA_BIN}" test ${_kova_tier2b_san_args}
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_ui_i18n_pal_bridge.kova"
    "--link-lib=$<TARGET_FILE:kova_pal_sys>")
set_tests_properties(kova_ui_i18n_pal_bridge_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 120
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

# W27 pure-Kova hardening regressions (agent_views, kit, surfaces)
add_test(NAME kova_w27_kit_overlay_input_layout_purefix_tests COMMAND "${KOVA_UI_KOVA_BIN}" test ${_kova_tier2b_san_args}
    "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_w27_kit_overlay_input_layout_purefix.kova"
    ${kova_ui_pal_link_args})
set_tests_properties(kova_w27_kit_overlay_input_layout_purefix_tests PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180
    ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")

if(WIN32)
    kova_ui_test(test_render_pal_d2d test_render_pal_d2d.cpp kova_window_shell kova_ui)
    target_compile_features(test_render_pal_d2d PRIVATE cxx_std_20)
    kova_ui_test(kova_window_shell_tests test_window_shell.cpp kova_window_shell)
    add_test(NAME kova_window_shell_clipboard COMMAND kova_window_shell_tests --clipboard)
elseif(DEFINED _desktop_host)
    kova_ui_test(kova_window_shell_tests test_window_shell.cpp ${_desktop_host})
endif()
if(WIN32)
    set(window_shell_link "--link-lib=$<TARGET_FILE:kova_window_shell>" "--link-lib=$<TARGET_FILE:kova_pal_sys>")
    add_test(NAME kova_window_shell_win32_kova_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_window_shell_win32.kova" ${window_shell_link})
    set_tests_properties(kova_window_shell_win32_kova_tests PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180
        ENVIRONMENT "TMPDIR=${PROJECT_BINARY_DIR};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
elseif(APPLE)
    set(window_shell_link "--link-lib=$<TARGET_FILE:kova_ui_host_macos>"
        "--link-lib=$<TARGET_FILE:kova_apple_common>" ${kova_ui_pal_link_args})
    foreach(framework IN ITEMS Cocoa QuartzCore IOSurface Metal)
        list(APPEND window_shell_link "--link-lib=-framework" "--link-lib=${framework}")
    endforeach()
elseif(KOVA_UI_ENABLE_GTK4)
    set(window_shell_link "--link-lib=$<TARGET_FILE:kova_ui_host_gtk4>" ${kova_ui_pal_link_args})
    foreach(_lib IN LISTS KOVA_GTK4_LINK_LIBRARIES)
        list(APPEND window_shell_link "--link-lib=${_lib}")
    endforeach()
endif()
if(WIN32 OR APPLE OR KOVA_UI_ENABLE_GTK4)
    add_test(NAME kova_window_shell_kova_tests COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/pure_kova/test_window_shell.kova" ${window_shell_link})
    set_tests_properties(kova_window_shell_kova_tests PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 180
        ENVIRONMENT "TMPDIR=${PROJECT_BINARY_DIR};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache-window-shell")
endif()
