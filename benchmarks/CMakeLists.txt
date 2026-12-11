if(BUILD_TESTING AND KOVA_UI_KOVA_BIN)
    add_test(NAME kova_ui_reactive_10k_bench COMMAND "${KOVA_UI_KOVA_BIN}" run
        "${CMAKE_CURRENT_SOURCE_DIR}/bench_ui_reactive_10k.kova")
    set_tests_properties(kova_ui_reactive_10k_bench PROPERTIES
        TIMEOUT 90
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        ENVIRONMENT "KOVA_CACHE_DIR=${PROJECT_BINARY_DIR}/.kova-cache")
endif()
