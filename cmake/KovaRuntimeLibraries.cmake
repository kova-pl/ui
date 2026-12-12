find_library(KOVA_SDK_RUNTIME_LIB
    NAMES kova_rt keel_rt
    PATHS "${KOVA_SDK_DIR}/lib"
    NO_DEFAULT_PATH)
if(NOT KOVA_SDK_RUNTIME_LIB)
    message(FATAL_ERROR
        "Could not find libkova_rt.a or libkeel_rt.a under ${KOVA_SDK_DIR}/lib.")
endif()
find_library(KOVA_SDK_RUNTIME_CORE_LIB
    NAMES kova_rt_core keel_rt_core
    PATHS "${KOVA_SDK_DIR}/lib"
    NO_DEFAULT_PATH)
set(KOVA_SDK_RUNTIME_LIBS "${KOVA_SDK_RUNTIME_LIB}")
if(KOVA_SDK_RUNTIME_CORE_LIB)
    list(APPEND KOVA_SDK_RUNTIME_LIBS "${KOVA_SDK_RUNTIME_CORE_LIB}" "${KOVA_SDK_RUNTIME_LIB}")
endif()
