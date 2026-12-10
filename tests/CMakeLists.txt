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

set(KOVA_UI_SIM_CASE_RESULTS "${PROJECT_BINARY_DIR}/.kova-cache/sim-case-results.json")
set(KOVA_UI_SIM_EVIDENCE "${PROJECT_BINARY_DIR}/.kova-cache/ui-evidence.jsonl")

kova_ui_test(kova_ui_layout_parity_tests test_layout_parity.cpp kova_ui)
kova_ui_test(kova_ui_motion_tests test_ui_motion.cpp kova_ui)
add_executable(kova_terminal_stage3_tests test_terminal_stage3.cpp)
target_link_libraries(kova_terminal_stage3_tests PRIVATE kova_ui kova_view_backend)
add_test(NAME kova_terminal_stage3_tests COMMAND kova_terminal_stage3_tests)

add_executable(kova_terminal_stage2_tests test_terminal_stage2.cpp)
target_link_libraries(kova_terminal_stage2_tests PRIVATE kova_ui kova_view_backend)
add_test(NAME kova_terminal_stage2_tests COMMAND kova_terminal_stage2_tests)

add_executable(kova_terminal_stage1_tests test_terminal_stage1.cpp)
target_link_libraries(kova_terminal_stage1_tests PRIVATE kova_ui kova_view_backend)
add_test(NAME kova_terminal_stage1_tests COMMAND kova_terminal_stage1_tests)

add_executable(kova_app_infra_stage2_tests test_app_infra_stage2.cpp)
target_link_libraries(kova_app_infra_stage2_tests PRIVATE kova_ui kova_view_backend)
add_test(NAME kova_app_infra_stage2_tests COMMAND kova_app_infra_stage2_tests)

add_executable(kova_app_infra_stage1_tests test_app_infra_stage1.cpp)
target_link_libraries(kova_app_infra_stage1_tests PRIVATE kova_ui kova_view_backend)
add_test(NAME kova_app_infra_stage1_tests COMMAND kova_app_infra_stage1_tests)

kova_ui_test(kova_ui_host_c_abi_tests test_ui_host_c_abi.cpp kova_ui)
kova_ui_test(test_ui_host_android test_ui_host_android.cpp kova_ui_host_android)

kova_ui_test(kova_ui_conformance_tests test_ui_conformance.cpp kova_ui_conformance)
kova_ui_test(kova_ui_canvas_tests test_ui_canvas.cpp kova_ui PkgConfig::KOVA_CANVAS PkgConfig::KOVA_WEBP)
kova_ui_test(kova_ui_screenshot_e2e_tests test_ui_screenshot_e2e.cpp kova_ui kova_ui_host_core PkgConfig::KOVA_CANVAS PkgConfig::KOVA_WEBP)
target_compile_definitions(kova_ui_conformance_tests PRIVATE
    KOVA_UI_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

add_executable(test_ui_package_cli test_ui_package_cli.cpp)
target_include_directories(test_ui_package_cli PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(test_ui_package_cli PRIVATE kova_ui_compiler_client)
add_dependencies(test_ui_package_cli kova-ui)
add_test(NAME test_ui_package_cli COMMAND test_ui_package_cli "$<TARGET_FILE:kova-ui>")

add_executable(test_ui_verify_cli test_ui_verify_cli.cpp)
target_compile_definitions(test_ui_verify_cli PRIVATE
    KOVA_UI_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_include_directories(test_ui_verify_cli PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(test_ui_verify_cli PRIVATE kova_ui_compiler_client kova_ui_conformance)
add_dependencies(test_ui_verify_cli kova-ui)
add_test(NAME kova_ui_verify_cli COMMAND test_ui_verify_cli "$<TARGET_FILE:kova-ui>")

if(KOVA_UI_BUILD_WORKBENCH)
add_test(NAME kova_ui_verify_settings COMMAND "$<TARGET_FILE:kova-ui>" verify
    --fixtures "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    --evidence "${KOVA_UI_SIM_EVIDENCE}"
    --host-binary "sim=$<TARGET_FILE:kova_ui_sim_pipeline_tests>"
    --require-hosts sim --format=json)
set_tests_properties(kova_ui_verify_settings PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    FIXTURES_REQUIRED kova_ui_sim_case_results
    DEPENDS kova_ui_record_sim_evidence)
endif()

foreach(suite IN ITEMS dev_redbox_stream dev_fast_refresh dev_daemon)
    kova_ui_test(kova_${suite}_tests test_${suite}.cpp kova_dev Threads::Threads)
endforeach()
kova_ui_test(kova_macos_dev_host_lifecycle_tests test_macos_dev_host_lifecycle.cpp kova_dev kova_yyjson)
set_tests_properties(kova_dev_daemon_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

kova_ui_test(kova_view_wire_tests test_view_wire.cpp kova_view_backend)
kova_ui_test(kova_agent_schema_tests test_agent_schema.cpp kova_view_backend)
kova_ui_test(kova_view_ssr_html_tests test_view_ssr_html.cpp kova_view_backend)
add_executable(kova_ui_evidence_tests test_ui_evidence.cpp)
target_link_libraries(kova_ui_evidence_tests PRIVATE kova_ui)
add_dependencies(kova_ui_evidence_tests kova-ui)
add_test(NAME kova_ui_evidence_tests COMMAND kova_ui_evidence_tests "$<TARGET_FILE:kova-ui>")
kova_ui_test(kova_ui_shader_tests test_ui_shader.cpp kova_ui kova_ui_compiler_client)
target_compile_definitions(kova_view_ssr_html_tests PRIVATE $<$<CONFIG:Release>:KOVA_SSR_BENCHMARK>)
kova_ui_test(kova_ui_web_publish_tests test_web_publish.cpp kova_yyjson)
target_include_directories(kova_ui_web_publish_tests PRIVATE "${PROJECT_SOURCE_DIR}/tools/kova_ui")
kova_ui_test(kova_rt_kview_vm_tests test_rt_kview_vm.cpp kova_kview_rt kova_view_backend Threads::Threads)
kova_ui_test(kova_ed25519_sandbox_tests test_ed25519_sandbox.cpp kova_kview_rt)
kova_ui_test(test_kova_ui_lowerer test_kova_ui_lowerer.cpp kova_ui_lowerer kova_ui kova_kview_rt)
if(KOVA_UI_BUILD_WORKBENCH)
add_executable(kova_ui_sim_pipeline_tests test_ui_sim_pipeline.cpp)
target_link_libraries(kova_ui_sim_pipeline_tests PRIVATE kova_ui_workbench kova_ui_conformance)
target_compile_definitions(kova_ui_sim_pipeline_tests PRIVATE
    KOVA_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME kova_ui_sim_pipeline_tests
    COMMAND kova_ui_sim_pipeline_tests --case-results "${KOVA_UI_SIM_CASE_RESULTS}")
set_tests_properties(kova_ui_sim_pipeline_tests PROPERTIES
    FIXTURES_SETUP kova_ui_sim_case_results)
add_test(NAME kova_ui_record_sim_evidence COMMAND "$<TARGET_FILE:kova-ui>" verify
    --fixtures "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    --evidence "${KOVA_UI_SIM_EVIDENCE}"
    --case-results "sim=${KOVA_UI_SIM_CASE_RESULTS}"
    --record-host sim
    --host-binary "sim=$<TARGET_FILE:kova_ui_sim_pipeline_tests>"
    --format=json)
set_tests_properties(kova_ui_record_sim_evidence PROPERTIES
    FIXTURES_REQUIRED kova_ui_sim_case_results
    DEPENDS kova_ui_sim_pipeline_tests)
add_executable(kova_ui_sim_agent_cli_tests
    test_ui_sim_agent_cli.cpp "${PROJECT_SOURCE_DIR}/tools/kova_ui/ui_sim.cpp"
    "${PROJECT_SOURCE_DIR}/tools/kova_ui/ui_workbench_trace.cpp")
target_compile_definitions(kova_ui_sim_agent_cli_tests PRIVATE KOVA_HAS_UI_SIM=1 KOVA_HAS_UI_WORKBENCH=1)
target_include_directories(kova_ui_sim_agent_cli_tests PRIVATE
    "${PROJECT_SOURCE_DIR}/tools/kova_ui")
target_link_libraries(kova_ui_sim_agent_cli_tests PRIVATE kova_ui_compiler_client kova_ui_workbench)
add_test(NAME kova_ui_sim_agent_cli_tests COMMAND kova_ui_sim_agent_cli_tests)
endif()
kova_ui_test(kova_ui_agent_bridge_tests test_ui_agent_bridge.cpp kova_ui kova_ui_compiler_client Threads::Threads)
kova_ui_test(kova_ui_agent_cohabitation_tests test_agent_cohabitation.cpp kova_ui)
set_tests_properties(kova_ui_agent_bridge_tests kova_ui_agent_cohabitation_tests PROPERTIES TIMEOUT 30)
add_executable(kova_ui_clock_controller_tests test_ui_clock_controller.cpp)
target_link_libraries(kova_ui_clock_controller_tests PRIVATE kova_ui_compiler_client)
add_test(NAME kova_ui_clock_controller_tests COMMAND kova_ui_clock_controller_tests
    "${PROJECT_SOURCE_DIR}" "${KOVA_UI_KOVA_BIN}")
set_tests_properties(kova_ui_clock_controller_tests PROPERTIES
    TIMEOUT 60 ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
kova_ui_test(kova_ui_gpu_view_tests test_ui_gpu_view.cpp kova_ui_host_win32 Threads::Threads)
if(KOVA_UI_BUILD_WORKBENCH)
kova_ui_test(kova_ui_workbench_tests test_ui_workbench.cpp kova_ui_workbench)
foreach(scenario IN ITEMS data-table diff-view)
    add_test(NAME kova_ui_trace_${scenario}
        COMMAND "$<TARGET_FILE:kova-ui>" sim --trace --workbench ${scenario})
endforeach()
endif()
set_tests_properties(kova_ui_gpu_view_tests PROPERTIES TIMEOUT 20)
if(KOVA_UI_ENABLE_GTK4)
    target_link_libraries(kova_ui_gpu_view_tests PRIVATE kova_ui_host_gtk4)
endif()
if(KOVA_UI_BUILD_TUI)
add_executable(kova_ui_host_tui_tests test_ui_host_tui.cpp)
target_link_libraries(kova_ui_host_tui_tests PRIVATE
    kova_ui_host_tui kova_ui_compiler_client Threads::Threads)
add_dependencies(kova_ui_host_tui_tests kova-ui)
add_test(NAME kova_ui_host_tui_tests COMMAND kova_ui_host_tui_tests)
add_test(NAME kova_ui_run_tui_tests COMMAND kova_ui_host_tui_tests "$<TARGET_FILE:kova-ui>")
set_tests_properties(kova_ui_host_tui_tests kova_ui_run_tui_tests PROPERTIES TIMEOUT 20)
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(kova_ui_host_tui_tests PRIVATE KOVA_TUI_TEST_PTY=1)
    if(NOT APPLE)
        target_link_libraries(kova_ui_host_tui_tests PRIVATE util)
    endif()
endif()
endif()

kova_ui_test(kova_ui_host_gpui_tests test_ui_host_gpui.cpp kova_ui_host_gpui)
set_tests_properties(kova_ui_host_gpui_tests PROPERTIES TIMEOUT 20)

kova_ui_test(kova_ui_host_gtk4_tests test_ui_host_gtk4.cpp kova_ui_host_gtk4)
kova_ui_test(kova_gtk4_dev_host_tests test_gtk4_dev_host.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_target_routing_tests test_cdp_target_routing.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_dom_ax_tests test_cdp_dom_ax.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_reload_baseline_tests test_cdp_reload_baseline.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_native_ui_lifecycle_adapter_tests test_native_ui_lifecycle_adapter.cpp kova_dev Threads::Threads)
kova_ui_test(kova_cdp_targeted_input_tests test_cdp_targeted_input.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_native_capture_tests test_cdp_native_capture.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_screencast_tests test_cdp_screencast.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_client_compat_tests test_cdp_client_compat.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_observation_barrier_tests test_cdp_observation_barrier.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_incremental_refresh_tests test_cdp_incremental_refresh.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_cdp_resource_budget_tests test_cdp_resource_budget.cpp kova_dev kova_yyjson)
kova_ui_test(kova_cdp_edit_batch_build_tests test_cdp_edit_batch_build.cpp kova_ui_host_gtk4 kova_dev kova_yyjson)
kova_ui_test(kova_hline_agent_e2e_tests test_hline_agent_e2e.cpp kova_ui_host_gtk4 kova_dev kova_ui kova_yyjson)
add_test(NAME kova_ui_host_gtk4_virtual_accessibility
    COMMAND kova_ui_host_gtk4_tests --virtual-accessibility)
if(KOVA_UI_ENABLE_GTK4 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(X11 QUIET)
    if(X11_FOUND)
        target_link_libraries(kova_ui_host_gtk4_tests PRIVATE X11::X11)
        target_compile_definitions(kova_ui_host_gtk4_tests PRIVATE KOVA_GTK4_TEST_X11=1)
    endif()
endif()
kova_ui_test(kova_ui_host_win32_tests test_ui_host_win32.cpp kova_ui_host_win32)
target_compile_definitions(kova_ui_host_win32_tests PRIVATE
    KOVA_UI_FIXTURES_DIR="${PROJECT_SOURCE_DIR}/conformance/fixtures")
if(APPLE)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set_source_files_properties(test_ui_gpu_view.cpp PROPERTIES LANGUAGE OBJCXX)
    target_compile_options(kova_ui_gpu_view_tests PRIVATE -fobjc-arc)
    target_link_libraries(kova_ui_gpu_view_tests PRIVATE kova_ui_host_macos)
    kova_ui_test(kova_ui_host_macos_tests test_ui_host_macos.mm kova_ui_host_macos)
    kova_ui_test(kova_macos_dev_host_appkit_tests test_macos_dev_host_appkit.mm kova_ui_host_macos kova_dev kova_yyjson)
    target_compile_options(kova_macos_dev_host_appkit_tests PRIVATE -fobjc-arc)
    add_test(NAME inspect-public-api-hosts COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/scripts/inspect-public-api"
        "$<TARGET_FILE:kova_ui_host_macos>" "$<TARGET_FILE:kova_ui>" "$<TARGET_FILE:kova_ui_host_macos_tests>" "$<TARGET_FILE:kova_macos_dev_host_appkit_tests>")
    target_compile_options(kova_ui_host_macos_tests PRIVATE -fobjc-arc)
    target_compile_definitions(kova_ui_host_macos_tests PRIVATE
        KOVA_UI_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()

add_executable(test_kova_ui_cli test_kova_ui_cli.cpp)
target_link_libraries(test_kova_ui_cli PRIVATE kova_ui_compiler_client kova_view_backend kova_obs Threads::Threads)
add_dependencies(test_kova_ui_cli kova-ui kova_ui_sim)
add_test(NAME test_kova_ui_cli_mock COMMAND test_kova_ui_cli --mock "$<TARGET_FILE:kova-ui>")

add_executable(kova_ui_fmt_lint_tests test_ui_fmt_lint.cpp)
target_include_directories(kova_ui_fmt_lint_tests PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(kova_ui_fmt_lint_tests PRIVATE
    KOVA_UI_SOURCE_ROOT="${PROJECT_SOURCE_DIR}")
target_link_libraries(kova_ui_fmt_lint_tests PRIVATE kova_ui_compiler_client)
add_dependencies(kova_ui_fmt_lint_tests kova-ui)

add_executable(kova_stage1_state_snap_migration test_stage1_state_snap_migration.cpp)
target_link_libraries(kova_stage1_state_snap_migration PRIVATE kova_dev kova_ui_runtime)

if(KOVA_UI_KOVA_BIN)
    set(canvas_link_args "--link-lib=$<TARGET_LINKER_FILE:kova_canvas>")
    if(APPLE)
        list(APPEND canvas_link_args "--link-lib=-Wl,-rpath,$<TARGET_FILE_DIR:kova_canvas>")
    elseif(UNIX)
        list(APPEND canvas_link_args "--link-lib=--rpath=$<TARGET_FILE_DIR:kova_canvas>")
    endif()
    add_test(NAME kova_ui_canvas COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/ui_canvas.kova" ${canvas_link_args})
    set_tests_properties(kova_ui_canvas PROPERTIES
        TIMEOUT 60
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    if(WIN32)
        string(REPLACE ";" "\\;" canvas_test_path "$ENV{PATH}")
        set_property(TEST kova_ui_canvas APPEND PROPERTY
            ENVIRONMENT "PATH=$<TARGET_FILE_DIR:kova_canvas>\\;${canvas_test_path}")
    endif()
    add_test(NAME kova_ui_shader_cli COMMAND kova_ui_shader_tests "$<TARGET_FILE:kova-ui>")
    set_tests_properties(kova_ui_shader_cli PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    add_test(NAME kova_ui_agent_kova_tests COMMAND kova_ui_agent_bridge_tests --kova
        "${PROJECT_SOURCE_DIR}" "${KOVA_UI_KOVA_BIN}")
    set_tests_properties(kova_ui_agent_kova_tests PROPERTIES
        TIMEOUT 60 ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    add_test(NAME test_kova_ui_cli COMMAND test_kova_ui_cli
        "$<TARGET_FILE:kova-ui>" "${KOVA_UI_KOVA_BIN}" "$<TARGET_FILE:kova_ui_sim>")
    set_tests_properties(test_kova_ui_cli PROPERTIES TIMEOUT 120)
    add_test(NAME kova_ui_fmt_lint_tests COMMAND kova_ui_fmt_lint_tests
        "${KOVA_UI_KOVA_BIN}" "$<TARGET_FILE:kova-ui>")
set_tests_properties(kova_ui_fmt_lint_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
    add_test(NAME kova_stage1_ui_views COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_stage1_ui_views.py"
        "${KOVA_UI_KOVA_BIN}" "$<TARGET_FILE:kova_view_wire_tests>"
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance" "$<TARGET_FILE:kova-ui>")
    add_test(NAME kova_stage1_state_snap COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_stage1_state_snap.py"
        "${KOVA_UI_KOVA_BIN}" "$<TARGET_FILE:kova_stage1_state_snap_migration>" "$<TARGET_FILE:kova-ui>")
    set_tests_properties(kova_stage1_ui_views kova_stage1_state_snap PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
    add_test(NAME kova_kview_runtime_link COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/kview_runtime_link.kova"
        "--link-lib=$<TARGET_FILE:kova_kview_rt>")
    set_tests_properties(test_kova_ui_cli kova_ui_fmt_lint_tests kova_stage1_ui_views
        kova_stage1_state_snap kova_kview_runtime_link PROPERTIES
        ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    set_property(TEST test_kova_ui_cli APPEND PROPERTY
        ENVIRONMENT "KOVA_TOOL_PATH=$<TARGET_FILE_DIR:kova-ui>")
    add_test(NAME kova_ui_gpu_view COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_gpu_view.kova")
    set_tests_properties(kova_ui_gpu_view PROPERTIES
        ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    add_test(NAME kova_ui_hatch_check COMMAND "${KOVA_UI_KOVA_BIN}" check
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_hatch.kova")
    set_tests_properties(kova_ui_hatch_check PROPERTIES
        ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    add_test(NAME kova_ui_workbench COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_workbench.kova")
    set_tests_properties(kova_ui_workbench PROPERTIES
        ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    add_test(NAME kova_ui_workbench_table COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_workbench_table.kova")
    set_tests_properties(kova_ui_workbench_table PROPERTIES
        ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    add_test(NAME kova_stage1_ui_rx_selector COMMAND "${CMAKE_COMMAND}" -E env "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache" "${KOVA_UI_KOVA_BIN}" run "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_rx_selector.kova")
    add_test(NAME kova_stage1_ui_behaviors_base COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_behaviors_base.kova")
    add_test(NAME kova_stage1_ui_text_input_client COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_text_input_client.kova")
    add_test(NAME kova_stage1_ui_motion_spring COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_motion_spring.kova")
    set_tests_properties(kova_stage1_ui_behaviors_base kova_stage1_ui_text_input_client kova_stage1_ui_motion_spring PROPERTIES
        TIMEOUT 60 ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    add_test(NAME kova_showcase_app COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_showcase.py" "$<TARGET_FILE:kova-ui>"
        "${PROJECT_SOURCE_DIR}/examples/showcase" "${KOVA_UI_KOVA_BIN}")
    set_tests_properties(kova_showcase_app PROPERTIES
        TIMEOUT 120
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN};KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
endif()

find_program(KOVA_NODE_EXECUTABLE NAMES node nodejs)
if(KOVA_NODE_EXECUTABLE)
    add_test(NAME kova_wasm_ui_shader COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_wasm_ui_shader.mjs")
    add_test(NAME kova_wasm_ui_resume COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_wasm_ui_resume.mjs")
    add_test(NAME kova_web_transfer COMMAND "${KOVA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_web_transfer.mjs")
    set_tests_properties(kova_wasm_ui_resume PROPERTIES
        ENVIRONMENT "KOVA_SSR_TEST_BINARY=$<TARGET_FILE:kova_view_ssr_html_tests>;KOVA_SDK_DIR=${KOVA_SDK_DIR}")
endif()

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND AND UNIX)
    add_test(NAME kova_evidence_bundle_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_evidence_bundle.py"
            "$<TARGET_FILE:kova_ui_dev_host>")
    add_test(NAME kova_fixture_replay_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_fixture_replay.py"
            "$<TARGET_FILE:kova_ui_dev_host>")
    set_tests_properties(kova_evidence_bundle_tests kova_fixture_replay_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 45)
endif()

find_program(KOVA_LAYOUT_BROWSER NAMES chromium chromium-browser google-chrome "Google Chrome" chrome.exe
    PATHS "/Applications/Google Chrome.app/Contents/MacOS"
    DOC "Chromium-compatible browser for the live layout parity test")
if(KOVA_LAYOUT_BROWSER)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME kova_ui_layout_browser_parity COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_layout_browser.py"
            "$<TARGET_FILE:kova_ui_layout_parity_tests>" "${KOVA_LAYOUT_BROWSER}")
        set_tests_properties(kova_ui_layout_browser_parity PROPERTIES TIMEOUT 45)
    endif()
endif()

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME kova_cdp_dev_session_contract_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/contracts/cdp-dev-session/verify.py")
    add_test(NAME kova_worktree_isolation_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_worktree_isolation.py")
    if(UNIX)
        add_test(NAME kova_dev_host_e2e_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_dev_host_e2e.py"
                "$<TARGET_FILE:kova_ui_dev_host>")
        add_test(NAME kova_cdp_wire_e2e_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_cdp_wire_e2e.py"
                "$<TARGET_FILE:kova_ui_dev_host>")
        add_test(NAME kova_resource_budget_reaper_tests
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_resource_budget_reaper.py"
                "$<TARGET_FILE:kova_ui_dev_host>")
        set_tests_properties(kova_dev_host_e2e_tests kova_cdp_wire_e2e_tests kova_resource_budget_reaper_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 45)
    endif()
    add_test(NAME kova_app_infra_v1_tests
        COMMAND "${Python3_EXECUTABLE}" -m unittest
            "${PROJECT_SOURCE_DIR}/tests/app_infra/test_r1_display_list.py"
            "${PROJECT_SOURCE_DIR}/tests/app_infra/test_u1_drawn_surface.py"
            "${PROJECT_SOURCE_DIR}/tests/app_infra/test_u2_hybrid_chart_slice.py")
    set_tests_properties(kova_cdp_dev_session_contract_tests kova_worktree_isolation_tests kova_app_infra_v1_tests
        PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 30)
endif()

if(Python3_Interpreter_FOUND AND UNIX)
    add_test(NAME kova_hline_live_cdp_e2e_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_hline_edit_to_observe_e2e.py"
            "$<TARGET_FILE:kova_ui_dev_host>")
    set_tests_properties(kova_hline_live_cdp_e2e_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 45)
    add_test(NAME kova_agent_loop_e2e_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_agent_loop_e2e.py"
            "$<TARGET_FILE:kova_ui_dev_host>")
    set_tests_properties(kova_agent_loop_e2e_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 45)
endif()

if(Python3_Interpreter_FOUND AND UNIX)
    add_test(NAME kova_dual_worktree_signoff_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_dual_worktree_signoff.py"
            "$<TARGET_FILE:kova_ui_dev_host>")
    set_tests_properties(kova_dual_worktree_signoff_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 60)
endif()

if(Python3_Interpreter_FOUND AND UNIX)
    add_test(NAME kova_edit_batch_builder_tests
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/ui_dev_session/test_edit_batch_builder.py"
            "$<TARGET_FILE:kova_ui_dev_host>")
    set_tests_properties(kova_edit_batch_builder_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 45)
    if(KOVA_UI_KOVA_BIN)
        set_property(TEST kova_edit_batch_builder_tests APPEND PROPERTY
            ENVIRONMENT "KOVA_BIN=${KOVA_UI_KOVA_BIN}")
    endif()
endif()
