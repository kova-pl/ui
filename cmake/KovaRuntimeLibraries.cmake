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
    # The scheduler in rt references the deque and home stack in core. A
    # single extra rt pass can pull in the scheduler after core was scanned.
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24 AND CMAKE_LINK_GROUP_USING_RESCAN_SUPPORTED)
        set(KOVA_SDK_RUNTIME_LIBS "$<LINK_GROUP:RESCAN,${KOVA_SDK_RUNTIME_LIB},${KOVA_SDK_RUNTIME_CORE_LIB}>")
    else()
        list(APPEND KOVA_SDK_RUNTIME_LIBS
            "${KOVA_SDK_RUNTIME_CORE_LIB}" "${KOVA_SDK_RUNTIME_LIB}"
            "${KOVA_SDK_RUNTIME_CORE_LIB}" "${KOVA_SDK_RUNTIME_LIB}")
    endif()
endif()

# SDKs with the native crypto provider ship its dependencies as a separate
# archive. Keep it after the runtime archives, as in kova print-link-args.
find_library(KOVA_SDK_CRYPTO_RUNTIME
    NAMES kova_crypto_rt keel_crypto_rt
    PATHS "${KOVA_SDK_DIR}/lib"
    NO_DEFAULT_PATH)
if(KOVA_SDK_CRYPTO_RUNTIME)
    list(APPEND KOVA_SDK_RUNTIME_LIBS "${KOVA_SDK_CRYPTO_RUNTIME}")
endif()

if(WIN32)
    # WaitOnAddress and WakeByAddress* in the SDK scheduler.
    list(APPEND KOVA_SDK_RUNTIME_LIBS synchronization)
endif()
