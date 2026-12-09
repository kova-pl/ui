add_library(kova_ui_lowerer STATIC view_hir_lowerer.cpp state_snap.cpp ui_check.cpp)
target_include_directories(kova_ui_lowerer PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(kova_ui_lowerer PUBLIC kova_view_backend)

add_library(kova_ui_compiler_client STATIC kova_client.cpp)
target_include_directories(kova_ui_compiler_client PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(kova_ui_compiler_client PRIVATE KOVA_UI_SOURCE_ROOT="${PROJECT_SOURCE_DIR}")
if(KOVA_UI_KOVA_BIN)
    target_compile_definitions(kova_ui_compiler_client PRIVATE KOVA_UI_DEFAULT_KOVA_BIN="${KOVA_UI_KOVA_BIN}")
endif()
target_link_libraries(kova_ui_compiler_client PRIVATE kova_obs kova_ui_runtime)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(KOVA_GENERATED_VOCAB_HPP "${CMAKE_CURRENT_BINARY_DIR}/generated_vocab.hpp")
add_custom_command(
    OUTPUT "${KOVA_GENERATED_VOCAB_HPP}"
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/extract_kova_vocab.py"
            "${PROJECT_SOURCE_DIR}/x/ui/vocab.kova" "${KOVA_GENERATED_VOCAB_HPP}"
    DEPENDS "${PROJECT_SOURCE_DIR}/scripts/extract_kova_vocab.py"
            "${PROJECT_SOURCE_DIR}/x/ui/vocab.kova"
    VERBATIM
)

set(KOVA_UI_CLI_SOURCES
    main.cpp ui_build.cpp ui_dev.cpp ui_package.cpp ui_run.cpp ui_sim.cpp
    ui_verify.cpp ui_fmt.cpp ui_lint.cpp ui_vocab.cpp ui_evidence.cpp
    "${KOVA_GENERATED_VOCAB_HPP}")
if(KOVA_UI_BUILD_WORKBENCH)
    list(APPEND KOVA_UI_CLI_SOURCES ui_workbench_trace.cpp)
endif()

add_executable(kova-ui ${KOVA_UI_CLI_SOURCES})
target_include_directories(kova-ui PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
list(JOIN kova_runtime_targets "\",\"" kova_runtime_target_array)
target_compile_definitions(kova-ui PRIVATE KOVA_UI_SOURCE_ROOT="${PROJECT_SOURCE_DIR}" KOVA_HAS_UI_SIM=1
    "KOVA_UI_RUNTIME_TARGETS=\"${kova_runtime_target_array}\"")
target_link_libraries(kova-ui PRIVATE kova_ui kova_ui_compiler_client kova_ui_lowerer kova_ui_conformance
    kova_dev kova_ui_runtime)
if(KOVA_UI_BUILD_WORKBENCH)
    target_compile_definitions(kova-ui PRIVATE KOVA_HAS_UI_WORKBENCH=1)
    target_link_libraries(kova-ui PRIVATE kova_ui_workbench)
endif()
if(KOVA_UI_BUILD_TUI)
    target_compile_definitions(kova-ui PRIVATE KOVA_HAS_UI_TUI=1)
    target_link_libraries(kova-ui PRIVATE kova_ui_host_tui)
endif()
set_target_properties(kova-ui PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
add_dependencies(kova-ui kova_kview_rt)
add_custom_command(TARGET kova-ui POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
        "${PROJECT_SOURCE_DIR}/conformance/fixtures"
        "${PROJECT_BINARY_DIR}/share/kova-ui/conformance/fixtures")
install(TARGETS kova-ui RUNTIME DESTINATION bin)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/conformance/fixtures/"
    DESTINATION share/kova-ui/conformance/fixtures)

# Include a small source distribution for Gradle builds from an installed CLI.
set(kova_package_share share/kova-ui)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/packaging/android"
    DESTINATION "${kova_package_share}/packaging"
    PATTERN ".gradle" EXCLUDE PATTERN ".cxx" EXCLUDE PATTERN ".kotlin" EXCLUDE
    PATTERN "build" EXCLUDE PATTERN "local.properties" EXCLUDE PATTERN ".gitignore" EXCLUDE
    PATTERN "androidTest" EXCLUDE)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/kova" DESTINATION "${kova_package_share}/include")
install(DIRECTORY "${PROJECT_SOURCE_DIR}/packages/kova_obs/include/kova" DESTINATION "${kova_package_share}/include")
if(KOVA_UI_BUILD_WORKBENCH)
    install(DIRECTORY "${PROJECT_SOURCE_DIR}/packages/kova_ui_workbench/include/kova" DESTINATION "${kova_package_share}/include")
endif()
if(KOVA_UI_BUILD_TUI)
    install(DIRECTORY "${PROJECT_SOURCE_DIR}/packages/kova_ui_host_tui/include/kova" DESTINATION "${kova_package_share}/include")
endif()
install(DIRECTORY "${PROJECT_SOURCE_DIR}/third_party/yyjson" DESTINATION "${kova_package_share}/third_party")
install(DIRECTORY "${PROJECT_SOURCE_DIR}/src/ui_host/android/"
    DESTINATION "${kova_package_share}/src/ui_host/android")
install(FILES "${PROJECT_SOURCE_DIR}/src/ui/agent_bridge.cpp" DESTINATION "${kova_package_share}/src/ui")
install(FILES "${PROJECT_SOURCE_DIR}/packages/kova_obs/src/agent_stream.cpp" DESTINATION "${kova_package_share}/packages/kova_obs/src")
install(FILES
    "${PROJECT_SOURCE_DIR}/src/view_backend/agent_schema.cpp"
    "${PROJECT_SOURCE_DIR}/src/view_backend/view_hir.cpp"
    "${PROJECT_SOURCE_DIR}/src/view_backend/kview_wire.cpp"
    "${PROJECT_SOURCE_DIR}/src/view_backend/kview_verifier.cpp"
    "${PROJECT_SOURCE_DIR}/src/view_backend/utf8.hpp"
    DESTINATION "${kova_package_share}/src/view_backend")
