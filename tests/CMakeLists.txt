if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    if(CMAKE_OSX_SYSROOT MATCHES "[Ii][Pp]hone[Ss]imulator")
        set(KOVAR_IOS_SIMULATOR "" CACHE STRING "Booted simulator UDID for executing UIKit tests")
        add_executable(kovar_ui_host_ios_tests MACOSX_BUNDLE test_ui_host_ios.mm)
        target_compile_options(kovar_ui_host_ios_tests PRIVATE -fobjc-arc)
        target_link_libraries(kovar_ui_host_ios_tests PRIVATE kovar_ui_host_ios)
        set_target_properties(kovar_ui_host_ios_tests PROPERTIES MACOSX_BUNDLE_INFO_PLIST
            "${PROJECT_SOURCE_DIR}/packaging/apple/HostTests-Info.plist")
        if(KOVAR_IOS_SIMULATOR)
            add_test(NAME kovar_ui_host_ios_tests
                COMMAND bash "${PROJECT_SOURCE_DIR}/scripts/test_ios_host.sh"
                    "${KOVAR_IOS_SIMULATOR}" "$<TARGET_BUNDLE_DIR:kovar_ui_host_ios_tests>")
            set_tests_properties(kovar_ui_host_ios_tests PROPERTIES TIMEOUT 90)
        endif()
    endif()
    return()
endif()

function(kovar_ui_test target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE ${ARGN})
    add_test(NAME ${target} COMMAND ${target})
endfunction()

set(KOVAR_UI_SIM_CASE_RESULTS "${PROJECT_BINARY_DIR}/.kovar-cache/sim-case-results.json")
set(KOVAR_UI_SIM_EVIDENCE "${PROJECT_BINARY_DIR}/.kovar-cache/ui-evidence.jsonl")

kovar_ui_test(kovar_ui_layout_parity_tests test_layout_parity.cpp kovar_ui)
kovar_ui_test(test_ui_host_android test_ui_host_android.cpp kovar_ui_host_android)

kovar_ui_test(kovar_ui_conformance_tests test_ui_conformance.cpp kovar_ui_conformance)
kovar_ui_test(kovar_ui_canvas_tests test_ui_canvas.cpp kovar_ui PkgConfig::KOVAR_CANVAS PkgConfig::KOVAR_WEBP)
target_compile_definitions(kovar_ui_conformance_tests PRIVATE
    KOVAR_UI_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

add_executable(test_ui_package_cli test_ui_package_cli.cpp)
target_include_directories(test_ui_package_cli PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(test_ui_package_cli PRIVATE kovar_ui_compiler_client)
add_dependencies(test_ui_package_cli kovar-ui)
add_test(NAME test_ui_package_cli COMMAND test_ui_package_cli "$<TARGET_FILE:kovar-ui>")

add_executable(test_ui_verify_cli test_ui_verify_cli.cpp)
target_compile_definitions(test_ui_verify_cli PRIVATE
    KOVAR_UI_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_include_directories(test_ui_verify_cli PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(test_ui_verify_cli PRIVATE kovar_ui_compiler_client kovar_ui_conformance)
add_dependencies(test_ui_verify_cli kovar-ui)
add_test(NAME kovar_ui_verify_cli COMMAND test_ui_verify_cli "$<TARGET_FILE:kovar-ui>")

add_test(NAME kovar_ui_verify_settings COMMAND "$<TARGET_FILE:kovar-ui>" verify
    --fixtures "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    --evidence "${KOVAR_UI_SIM_EVIDENCE}"
    --host-binary "sim=$<TARGET_FILE:kovar_ui_sim_pipeline_tests>"
    --require-hosts sim --format=json)
set_tests_properties(kovar_ui_verify_settings PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    FIXTURES_REQUIRED kovar_ui_sim_case_results
    DEPENDS kovar_ui_record_sim_evidence)

foreach(suite IN ITEMS dev_redbox_stream dev_fast_refresh dev_daemon)
    kovar_ui_test(kovar_${suite}_tests test_${suite}.cpp kovar_dev Threads::Threads)
endforeach()
set_tests_properties(kovar_dev_daemon_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

kovar_ui_test(kovar_view_wire_tests test_view_wire.cpp kovar_view_backend)
kovar_ui_test(kovar_agent_schema_tests test_agent_schema.cpp kovar_view_backend)
kovar_ui_test(kovar_view_ssr_html_tests test_view_ssr_html.cpp kovar_view_backend)
add_executable(kovar_ui_evidence_tests test_ui_evidence.cpp)
target_link_libraries(kovar_ui_evidence_tests PRIVATE kovar_ui)
add_dependencies(kovar_ui_evidence_tests kovar-ui)
add_test(NAME kovar_ui_evidence_tests COMMAND kovar_ui_evidence_tests "$<TARGET_FILE:kovar-ui>")
kovar_ui_test(kovar_ui_shader_tests test_ui_shader.cpp kovar_ui kovar_ui_compiler_client)
target_compile_definitions(kovar_view_ssr_html_tests PRIVATE $<$<CONFIG:Release>:KOVAR_SSR_BENCHMARK>)
kovar_ui_test(kovar_ui_web_publish_tests test_web_publish.cpp)
target_include_directories(kovar_ui_web_publish_tests PRIVATE "${PROJECT_SOURCE_DIR}/tools/kovar_ui")
kovar_ui_test(kovar_rt_kview_vm_tests test_rt_kview_vm.cpp kovar_kview_rt kovar_view_backend Threads::Threads)
kovar_ui_test(kovar_ed25519_sandbox_tests test_ed25519_sandbox.cpp kovar_kview_rt)
kovar_ui_test(test_kovar_ui_lowerer test_kovar_ui_lowerer.cpp kovar_ui_lowerer kovar_ui kovar_kview_rt)
add_executable(kovar_ui_sim_pipeline_tests test_ui_sim_pipeline.cpp)
target_link_libraries(kovar_ui_sim_pipeline_tests PRIVATE kovar_ui_workbench kovar_ui_conformance)
target_compile_definitions(kovar_ui_sim_pipeline_tests PRIVATE
    KOVAR_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME kovar_ui_sim_pipeline_tests
    COMMAND kovar_ui_sim_pipeline_tests --case-results "${KOVAR_UI_SIM_CASE_RESULTS}")
set_tests_properties(kovar_ui_sim_pipeline_tests PROPERTIES
    FIXTURES_SETUP kovar_ui_sim_case_results)
add_test(NAME kovar_ui_record_sim_evidence COMMAND "$<TARGET_FILE:kovar-ui>" verify
    --fixtures "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    --evidence "${KOVAR_UI_SIM_EVIDENCE}"
    --case-results "sim=${KOVAR_UI_SIM_CASE_RESULTS}"
    --record-host sim
    --host-binary "sim=$<TARGET_FILE:kovar_ui_sim_pipeline_tests>"
    --format=json)
set_tests_properties(kovar_ui_record_sim_evidence PROPERTIES
    FIXTURES_REQUIRED kovar_ui_sim_case_results
    DEPENDS kovar_ui_sim_pipeline_tests)
add_executable(kovar_ui_sim_agent_cli_tests
    test_ui_sim_agent_cli.cpp "${PROJECT_SOURCE_DIR}/tools/kovar_ui/ui_sim.cpp"
    "${PROJECT_SOURCE_DIR}/tools/kovar_ui/ui_workbench_trace.cpp")
target_compile_definitions(kovar_ui_sim_agent_cli_tests PRIVATE KOVAR_HAS_UI_SIM=1)
target_include_directories(kovar_ui_sim_agent_cli_tests PRIVATE
    "${PROJECT_SOURCE_DIR}/tools/kovar_ui")
target_link_libraries(kovar_ui_sim_agent_cli_tests PRIVATE kovar_ui_compiler_client kovar_ui_workbench)
add_test(NAME kovar_ui_sim_agent_cli_tests COMMAND kovar_ui_sim_agent_cli_tests)
kovar_ui_test(kovar_ui_agent_bridge_tests test_ui_agent_bridge.cpp kovar_ui kovar_ui_compiler_client Threads::Threads)
kovar_ui_test(kovar_ui_agent_cohabitation_tests test_agent_cohabitation.cpp kovar_ui)
set_tests_properties(kovar_ui_agent_bridge_tests kovar_ui_agent_cohabitation_tests PROPERTIES TIMEOUT 30)
add_executable(kovar_ui_clock_controller_tests test_ui_clock_controller.cpp)
target_link_libraries(kovar_ui_clock_controller_tests PRIVATE kovar_ui_compiler_client)
add_test(NAME kovar_ui_clock_controller_tests COMMAND kovar_ui_clock_controller_tests
    "${PROJECT_SOURCE_DIR}" "${KOVAR_UI_KOVAR_BIN}")
set_tests_properties(kovar_ui_clock_controller_tests PROPERTIES
    TIMEOUT 60 ENVIRONMENT "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
kovar_ui_test(kovar_ui_gpu_view_tests test_ui_gpu_view.cpp kovar_ui_host_win32 Threads::Threads)
kovar_ui_test(kovar_ui_workbench_tests test_ui_workbench.cpp kovar_ui_workbench)
foreach(scenario IN ITEMS data-table diff-view)
    add_test(NAME kovar_ui_trace_${scenario}
        COMMAND "$<TARGET_FILE:kovar-ui>" sim --trace --workbench ${scenario})
endforeach()
set_tests_properties(kovar_ui_gpu_view_tests PROPERTIES TIMEOUT 20)
if(KOVAR_UI_ENABLE_GTK4)
    target_link_libraries(kovar_ui_gpu_view_tests PRIVATE kovar_ui_host_gtk4)
endif()
add_executable(kovar_ui_host_tui_tests test_ui_host_tui.cpp)
target_link_libraries(kovar_ui_host_tui_tests PRIVATE
    kovar_ui_host_tui kovar_ui_compiler_client Threads::Threads)
add_dependencies(kovar_ui_host_tui_tests kovar-ui)
add_test(NAME kovar_ui_host_tui_tests COMMAND kovar_ui_host_tui_tests)
add_test(NAME kovar_ui_run_tui_tests COMMAND kovar_ui_host_tui_tests "$<TARGET_FILE:kovar-ui>")
set_tests_properties(kovar_ui_host_tui_tests kovar_ui_run_tui_tests PROPERTIES TIMEOUT 20)
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(kovar_ui_host_tui_tests PRIVATE KOVAR_TUI_TEST_PTY=1)
    if(NOT APPLE)
        target_link_libraries(kovar_ui_host_tui_tests PRIVATE util)
    endif()
endif()

kovar_ui_test(kovar_ui_host_gpui_tests test_ui_host_gpui.cpp kovar_ui_host_gpui)
set_tests_properties(kovar_ui_host_gpui_tests PROPERTIES TIMEOUT 20)

kovar_ui_test(kovar_ui_host_gtk4_tests test_ui_host_gtk4.cpp kovar_ui_host_gtk4)
add_test(NAME kovar_ui_host_gtk4_virtual_accessibility
    COMMAND kovar_ui_host_gtk4_tests --virtual-accessibility)
if(KOVAR_UI_ENABLE_GTK4 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(X11 QUIET)
    if(X11_FOUND)
        target_link_libraries(kovar_ui_host_gtk4_tests PRIVATE X11::X11)
        target_compile_definitions(kovar_ui_host_gtk4_tests PRIVATE KOVAR_GTK4_TEST_X11=1)
    endif()
endif()
kovar_ui_test(kovar_ui_host_win32_tests test_ui_host_win32.cpp kovar_ui_host_win32)
target_compile_definitions(kovar_ui_host_win32_tests PRIVATE
    KOVAR_UI_FIXTURES_DIR="${PROJECT_SOURCE_DIR}/conformance/fixtures")
if(APPLE)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set_source_files_properties(test_ui_gpu_view.cpp PROPERTIES LANGUAGE OBJCXX)
    target_compile_options(kovar_ui_gpu_view_tests PRIVATE -fobjc-arc)
    target_link_libraries(kovar_ui_gpu_view_tests PRIVATE kovar_ui_host_macos)
    kovar_ui_test(kovar_ui_host_macos_tests test_ui_host_macos.mm kovar_ui_host_macos)
    add_test(NAME inspect-public-api-hosts COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/scripts/inspect-public-api"
        "$<TARGET_FILE:kovar_ui_host_macos>" "$<TARGET_FILE:kovar_ui>" "$<TARGET_FILE:kovar_ui_host_macos_tests>")
    target_compile_options(kovar_ui_host_macos_tests PRIVATE -fobjc-arc)
    target_compile_definitions(kovar_ui_host_macos_tests PRIVATE
        KOVAR_UI_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()

add_executable(test_kovar_ui_cli test_kovar_ui_cli.cpp)
target_link_libraries(test_kovar_ui_cli PRIVATE kovar_ui_compiler_client kovar_view_backend kovar_obs Threads::Threads)
add_dependencies(test_kovar_ui_cli kovar-ui kovar_ui_sim)
add_test(NAME test_kovar_ui_cli_mock COMMAND test_kovar_ui_cli --mock "$<TARGET_FILE:kovar-ui>")

add_executable(kovar_ui_fmt_lint_tests test_ui_fmt_lint.cpp)
target_include_directories(kovar_ui_fmt_lint_tests PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(kovar_ui_fmt_lint_tests PRIVATE
    KOVAR_UI_SOURCE_ROOT="${PROJECT_SOURCE_DIR}")
target_link_libraries(kovar_ui_fmt_lint_tests PRIVATE kovar_ui_compiler_client)
add_dependencies(kovar_ui_fmt_lint_tests kovar-ui)

add_executable(kovar_stage1_state_snap_migration test_stage1_state_snap_migration.cpp)
target_link_libraries(kovar_stage1_state_snap_migration PRIVATE kovar_dev kovar_ui_runtime)

if(KOVAR_UI_KOVAR_BIN)
    set(canvas_link_args "--link-lib=$<TARGET_LINKER_FILE:kovar_canvas>")
    if(APPLE)
        list(APPEND canvas_link_args "--link-lib=-Wl,-rpath,$<TARGET_FILE_DIR:kovar_canvas>")
    elseif(UNIX)
        list(APPEND canvas_link_args "--link-lib=--rpath=$<TARGET_FILE_DIR:kovar_canvas>")
    endif()
    add_test(NAME kovar_ui_canvas COMMAND "${KOVAR_UI_KOVAR_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/ui_canvas.kova" ${canvas_link_args})
    set_tests_properties(kovar_ui_canvas PROPERTIES
        TIMEOUT 60
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    if(WIN32)
        string(REPLACE ";" "\\;" canvas_test_path "$ENV{PATH}")
        set_property(TEST kovar_ui_canvas APPEND PROPERTY
            ENVIRONMENT "PATH=$<TARGET_FILE_DIR:kovar_canvas>\\;${canvas_test_path}")
    endif()
    add_test(NAME kovar_ui_shader_cli COMMAND kovar_ui_shader_tests "$<TARGET_FILE:kovar-ui>")
    set_tests_properties(kovar_ui_shader_cli PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVAR_BIN=${KOVAR_UI_KOVAR_BIN};KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    add_test(NAME kovar_ui_agent_kovar_tests COMMAND kovar_ui_agent_bridge_tests --kovar
        "${PROJECT_SOURCE_DIR}" "${KOVAR_UI_KOVAR_BIN}")
    set_tests_properties(kovar_ui_agent_kovar_tests PROPERTIES
        TIMEOUT 60 ENVIRONMENT "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    add_test(NAME test_kovar_ui_cli COMMAND test_kovar_ui_cli
        "$<TARGET_FILE:kovar-ui>" "${KOVAR_UI_KOVAR_BIN}" "$<TARGET_FILE:kovar_ui_sim>")
    set_tests_properties(test_kovar_ui_cli PROPERTIES TIMEOUT 120)
    add_test(NAME kovar_ui_fmt_lint_tests COMMAND kovar_ui_fmt_lint_tests
        "${KOVAR_UI_KOVAR_BIN}" "$<TARGET_FILE:kovar-ui>")
set_tests_properties(kovar_ui_fmt_lint_tests PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
    add_test(NAME kovar_stage1_ui_views COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_stage1_ui_views.py"
        "${KOVAR_UI_KOVAR_BIN}" "$<TARGET_FILE:kovar_view_wire_tests>"
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance" "$<TARGET_FILE:kovar-ui>")
    add_test(NAME kovar_stage1_state_snap COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_stage1_state_snap.py"
        "${KOVAR_UI_KOVAR_BIN}" "$<TARGET_FILE:kovar_stage1_state_snap_migration>" "$<TARGET_FILE:kovar-ui>")
    set_tests_properties(kovar_stage1_ui_views kovar_stage1_state_snap PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
    add_test(NAME kovar_kview_runtime_link COMMAND "${KOVAR_UI_KOVAR_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/kview_runtime_link.kova"
        "--link-lib=$<TARGET_FILE:kovar_kview_rt>")
    set_tests_properties(test_kovar_ui_cli kovar_ui_fmt_lint_tests kovar_stage1_ui_views
        kovar_stage1_state_snap kovar_kview_runtime_link PROPERTIES
        ENVIRONMENT "KOVAR_BIN=${KOVAR_UI_KOVAR_BIN};KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    set_property(TEST test_kovar_ui_cli APPEND PROPERTY
        ENVIRONMENT "KOVAR_TOOL_PATH=$<TARGET_FILE_DIR:kovar-ui>")
    add_test(NAME kovar_ui_gpu_view COMMAND "${KOVAR_UI_KOVAR_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_gpu_view.kova")
    set_tests_properties(kovar_ui_gpu_view PROPERTIES
        ENVIRONMENT "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    add_test(NAME kovar_ui_hatch_check COMMAND "${KOVAR_UI_KOVAR_BIN}" check
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_hatch.kova")
    set_tests_properties(kovar_ui_hatch_check PROPERTIES
        ENVIRONMENT "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    add_test(NAME kovar_ui_workbench COMMAND "${KOVAR_UI_KOVAR_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_workbench.kova")
    set_tests_properties(kovar_ui_workbench PROPERTIES
        ENVIRONMENT "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    add_test(NAME kovar_ui_workbench_table COMMAND "${KOVAR_UI_KOVAR_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_workbench_table.kova")
    set_tests_properties(kovar_ui_workbench_table PROPERTIES
        ENVIRONMENT "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    add_test(NAME kovar_stage1_ui_rx_selector COMMAND "${CMAKE_COMMAND}" -E env "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache" "${KOVAR_UI_KOVAR_BIN}" run "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_rx_selector.kova")
    add_test(NAME kovar_stage1_ui_behaviors_base COMMAND "${KOVAR_UI_KOVAR_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_behaviors_base.kova")
    add_test(NAME kovar_stage1_ui_text_input_client COMMAND "${KOVAR_UI_KOVAR_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/stage1_conformance/ui_text_input_client.kova")
    set_tests_properties(kovar_stage1_ui_behaviors_base kovar_stage1_ui_text_input_client PROPERTIES
        TIMEOUT 60 ENVIRONMENT "KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
    add_test(NAME kovar_showcase_app COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_showcase.py" "$<TARGET_FILE:kovar-ui>"
        "${PROJECT_SOURCE_DIR}/examples/showcase" "${KOVAR_UI_KOVAR_BIN}")
    set_tests_properties(kovar_showcase_app PROPERTIES
        TIMEOUT 120
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVAR_BIN=${KOVAR_UI_KOVAR_BIN};KOVAR_CACHE_DIR=${PROJECT_BINARY_DIR}/.kovar-cache")
endif()

find_program(KOVAR_NODE_EXECUTABLE NAMES node nodejs)
if(KOVAR_NODE_EXECUTABLE)
    add_test(NAME kovar_wasm_ui_shader COMMAND "${KOVAR_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_wasm_ui_shader.mjs")
    add_test(NAME kovar_wasm_ui_resume COMMAND "${KOVAR_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_wasm_ui_resume.mjs")
    add_test(NAME kovar_web_transfer COMMAND "${KOVAR_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm/test_web_transfer.mjs")
    set_tests_properties(kovar_wasm_ui_resume PROPERTIES
        ENVIRONMENT "KOVAR_SSR_TEST_BINARY=$<TARGET_FILE:kovar_view_ssr_html_tests>")
endif()

find_program(KOVAR_LAYOUT_BROWSER NAMES chromium chromium-browser google-chrome "Google Chrome" chrome.exe
    PATHS "/Applications/Google Chrome.app/Contents/MacOS"
    DOC "Chromium-compatible browser for the live layout parity test")
if(KOVAR_LAYOUT_BROWSER)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME kovar_ui_layout_browser_parity COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_layout_browser.py"
            "$<TARGET_FILE:kovar_ui_layout_parity_tests>" "${KOVAR_LAYOUT_BROWSER}")
        set_tests_properties(kovar_ui_layout_browser_parity PROPERTIES TIMEOUT 45)
    endif()
endif()
