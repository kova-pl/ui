add_executable(kova_ui_b9_bench bench_ui_b9.cpp)
target_link_libraries(kova_ui_b9_bench PRIVATE kova_dev kova_ui_lowerer Threads::Threads)
target_compile_features(kova_ui_b9_bench PRIVATE cxx_std_20)

add_executable(kova_ui_runtime_bench bench_ui_runtime.cpp)
target_link_libraries(kova_ui_runtime_bench PRIVATE kova_ui Threads::Threads)
target_compile_features(kova_ui_runtime_bench PRIVATE cxx_std_20)

if(KOVA_UI_BUILD_WORKBENCH)
    add_executable(kova_ui_mygo_bench bench_ui_mygo_compare.cpp)
    target_link_libraries(kova_ui_mygo_bench PRIVATE kova_ui_workbench kova_ui Threads::Threads)
    target_compile_features(kova_ui_mygo_bench PRIVATE cxx_std_20)
endif()

if(BUILD_TESTING)
    add_test(NAME kova_ui_b9_bench_smoke COMMAND kova_ui_b9_bench --smoke --json)
    set_tests_properties(kova_ui_b9_bench_smoke PROPERTIES TIMEOUT 30)
    if(Python3_Interpreter_FOUND)
        add_test(NAME kova_ui_b9_python_smoke COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/bench_ui_b9.py"
            --bin "$<TARGET_FILE:kova_ui_b9_bench>" --smoke --no-check)
        set_tests_properties(kova_ui_b9_python_smoke PROPERTIES TIMEOUT 30)
    endif()
    add_test(NAME kova_ui_runtime_bench_smoke COMMAND kova_ui_runtime_bench --smoke --json)
    set_tests_properties(kova_ui_runtime_bench_smoke PROPERTIES TIMEOUT 60)
    if(KOVA_UI_BUILD_WORKBENCH)
        add_test(NAME kova_ui_mygo_bench_smoke COMMAND kova_ui_mygo_bench --smoke --json)
        set_tests_properties(kova_ui_mygo_bench_smoke PROPERTIES TIMEOUT 60)
    endif()
    if(KOVA_UI_KOVA_BIN)
        add_test(NAME kova_ui_reactive_10k_bench COMMAND "${KOVA_UI_KOVA_BIN}" run
            "${CMAKE_CURRENT_SOURCE_DIR}/bench_ui_reactive_10k.kova")
        set_tests_properties(kova_ui_reactive_10k_bench PROPERTIES
            TIMEOUT 60
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
            ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
    endif()
endif()
