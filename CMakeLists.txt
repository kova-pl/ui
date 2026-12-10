cmake_minimum_required(VERSION 3.20)
project(kova-ui LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(KOVA_UI_ENABLE_GTK4 "Enable native GTK 4 and Pango rendering" OFF)
option(KOVA_UI_BUILD_WORKBENCH "Build optional C++ workbench widgets (superseded by Pure-Kova x.ui.workbench)" ON)
option(KOVA_UI_BUILD_TUI "Build optional C++ TUI host adapter" ON)
if(NOT DEFINED KOVA_UI_KOVA_BIN)
    if(NOT "$ENV{KOVA_BIN}" STREQUAL "")
        set(KOVA_UI_KOVA_BIN "$ENV{KOVA_BIN}" CACHE FILEPATH "Path to an external kova executable")
    else()
        find_program(KOVA_UI_KOVA_BIN NAMES kova DOC "Path to an external kova executable")
    endif()
endif()
if(KOVA_UI_KOVA_BIN)
    get_filename_component(KOVA_UI_KOVA_BIN "${KOVA_UI_KOVA_BIN}" ABSOLUTE)
endif()

include(CTest)
if(BUILD_TESTING)
    if(KOVA_UI_KOVA_BIN)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
    else()
        find_package(Python3 QUIET COMPONENTS Interpreter)
    endif()
endif()

add_library(kova_yyjson STATIC third_party/yyjson/yyjson.c)
target_include_directories(kova_yyjson PUBLIC "${PROJECT_SOURCE_DIR}/third_party/yyjson")
set_target_properties(kova_yyjson PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    set(CMAKE_OBJCXX_EXTENSIONS OFF)
    add_library(kova_apple_common STATIC src/ui_host/apple_common/apple_common.mm)
    target_include_directories(kova_apple_common PUBLIC include packages/kova_obs/include)
    target_link_libraries(kova_apple_common PUBLIC kova_yyjson)
    target_compile_features(kova_apple_common PUBLIC cxx_std_20)
    target_compile_options(kova_apple_common PRIVATE -fobjc-arc)
    target_link_libraries(kova_apple_common PRIVATE
        "-framework Foundation" "-framework CoreText" "-framework CoreGraphics" "-framework ImageIO")

    function(kova_add_apple_public_api_gate host sdk)
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
        set(command "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/inspect_public_api.py"
            --sdk "${sdk}" "$<TARGET_FILE:kova_yyjson>" "$<TARGET_FILE:kova_apple_common>" "$<TARGET_FILE:${host}>")
        add_custom_target(inspect-public-api COMMAND ${command}
            DEPENDS kova_yyjson kova_apple_common "${host}" VERBATIM)
        if(BUILD_TESTING)
            add_test(NAME inspect-public-api COMMAND ${command})
        endif()
    endfunction()
endif()

# The UIKit host consumes the MountBatch and agent schema headers. Desktop
# tools and their host ICU dependency are outside the iOS build.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    add_library(kova_ui_host_ios STATIC src/ui_host/ios/ios_host.mm)
    target_compile_options(kova_ui_host_ios PRIVATE -fobjc-arc)
    target_link_libraries(kova_ui_host_ios PUBLIC kova_apple_common
        PRIVATE "-framework UIKit" "-framework QuartzCore" "-framework IOSurface")
    if(CMAKE_OSX_SYSROOT MATCHES "[Ii][Pp]hone[Ss]imulator")
        kova_add_apple_public_api_gate(kova_ui_host_ios iphonesimulator)
    else()
        kova_add_apple_public_api_gate(kova_ui_host_ios iphoneos)
    endif()
    if(BUILD_TESTING)
        add_subdirectory(tests)
    endif()
    return()
endif()

find_package(Threads REQUIRED)

add_subdirectory(packages/kova_obs)
find_package(OpenSSL QUIET)

# Resolve the upstream Kova runtime SDK (provided by kova-pl/setup-kova or KOVA_SDK_DIR).
if(NOT DEFINED KOVA_SDK_DIR OR "${KOVA_SDK_DIR}" STREQUAL "")
    if(NOT "$ENV{KOVA_SDK_DIR}" STREQUAL "")
        set(KOVA_SDK_DIR "$ENV{KOVA_SDK_DIR}" CACHE PATH "Path to the external Kova SDK (from setup-kova)")
    elseif(KOVA_UI_KOVA_BIN)
        get_filename_component(_kova_bin_dir "${KOVA_UI_KOVA_BIN}" DIRECTORY)
        get_filename_component(_kova_sdk_guess "${_kova_bin_dir}" DIRECTORY)
        if(EXISTS "${_kova_sdk_guess}/lib")
            set(KOVA_SDK_DIR "${_kova_sdk_guess}" CACHE PATH "Path to the external Kova SDK (from setup-kova)")
        endif()
    else()
        find_program(_kova_probe_bin NAMES kova)
        if(_kova_probe_bin)
            get_filename_component(_kova_bin_dir "${_kova_probe_bin}" DIRECTORY)
            get_filename_component(_kova_sdk_guess "${_kova_bin_dir}" DIRECTORY)
            if(EXISTS "${_kova_sdk_guess}/lib")
                set(KOVA_SDK_DIR "${_kova_sdk_guess}" CACHE PATH "Path to the external Kova SDK (from setup-kova)")
            endif()
        endif()
    endif()
endif()
if(NOT KOVA_SDK_DIR OR NOT EXISTS "${KOVA_SDK_DIR}/include")
    message(FATAL_ERROR
        "External Kova SDK not found. Install it via kova-pl/setup-kova and pass -DKOVA_SDK_DIR=<sdk-dir> (or set KOVA_SDK_DIR).")
endif()
get_filename_component(KOVA_SDK_DIR "${KOVA_SDK_DIR}" ABSOLUTE)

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

if(EXISTS "${KOVA_SDK_DIR}/include/kova/runtime/rt_types.h")
    set(KOVA_SDK_USE_KEEL_ABI 0)
elseif(EXISTS "${KOVA_SDK_DIR}/include/keel/runtime/rt_types.h")
    set(KOVA_SDK_USE_KEEL_ABI 1)
else()
    message(FATAL_ERROR
        "Could not find runtime headers (kova/runtime/rt_types.h or keel/runtime/rt_types.h) under ${KOVA_SDK_DIR}/include.")
endif()

add_library(kova_sdk_headers INTERFACE)
target_include_directories(kova_sdk_headers INTERFACE "${KOVA_SDK_DIR}/include")
target_compile_definitions(kova_sdk_headers INTERFACE KOVA_SDK_USE_KEEL_ABI=${KOVA_SDK_USE_KEEL_ABI})
target_link_libraries(kova_sdk_headers INTERFACE kova_yyjson)
if(NOT APPLE AND OpenSSL_FOUND)
    target_compile_definitions(kova_sdk_headers INTERFACE KOVA_HAVE_OPENSSL_SHA256=1)
    target_link_libraries(kova_sdk_headers INTERFACE OpenSSL::Crypto)
endif()

# The CLI process runner and state migration link against the external setup-kova SDK runtime.
add_library(kova_ui_runtime INTERFACE)
target_include_directories(kova_ui_runtime INTERFACE include)
target_link_libraries(kova_ui_runtime INTERFACE
    kova_sdk_headers
    ${KOVA_SDK_RUNTIME_LIBS}
    Threads::Threads
    ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(kova_ui_runtime INTERFACE ws2_32)
endif()

# kova consumes this archive directly, so bundle the signature verifier in it.
add_library(kova_kview_rt STATIC
    src/runtime/rt_kview_vm.c
    src/runtime/rt_view_sandbox.c
    src/runtime/rt_ed25519.c
    third_party/monocypher/monocypher.c
    third_party/monocypher/monocypher-ed25519.c
)
target_include_directories(kova_kview_rt PUBLIC include PRIVATE third_party/monocypher)
target_link_libraries(kova_kview_rt PUBLIC kova_sdk_headers)
set_target_properties(kova_kview_rt PROPERTIES
    OUTPUT_NAME kova_kview_rt PREFIX lib SUFFIX .a POSITION_INDEPENDENT_CODE ON)
if(UNIX)
    target_link_libraries(kova_kview_rt PRIVATE m)
endif()

set(KOVA_UI_RUNTIME_TARGET "" CACHE STRING "Override the target triple of the KView runtime archive")
if(KOVA_UI_RUNTIME_TARGET)
    set(kova_runtime_targets "${KOVA_UI_RUNTIME_TARGET}")
elseif(CMAKE_C_COMPILER_TARGET)
    set(kova_runtime_targets "${CMAKE_C_COMPILER_TARGET}")
else()
    if(APPLE AND CMAKE_OSX_ARCHITECTURES)
        set(kova_runtime_archs ${CMAKE_OSX_ARCHITECTURES})
    elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID)
        set(kova_runtime_archs "${CMAKE_C_COMPILER_ARCHITECTURE_ID}")
    else()
        set(kova_runtime_archs "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(APPLE)
        set(kova_runtime_platform apple-darwin)
    elseif(MINGW)
        set(kova_runtime_platform pc-windows-gnu)
    elseif(WIN32)
        set(kova_runtime_platform pc-windows-msvc)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(kova_runtime_platform unknown-linux-gnu)
    else()
        string(TOLOWER "unknown-${CMAKE_SYSTEM_NAME}" kova_runtime_platform)
    endif()
    foreach(arch IN LISTS kova_runtime_archs)
        string(TOLOWER "${arch}" arch)
        if(arch MATCHES "^(amd64|x64)$")
            set(arch x86_64)
        elseif(arch STREQUAL "x86")
            set(arch i686)
        endif()
        list(APPEND kova_runtime_targets "${arch}-${kova_runtime_platform}")
    endforeach()
endif()
if(NOT kova_runtime_targets)
    message(FATAL_ERROR "Cannot identify the KView runtime target. Set KOVA_UI_RUNTIME_TARGET to its target triple.")
endif()
list(TRANSFORM kova_runtime_targets REPLACE "^arm64-" "aarch64-")
list(REMOVE_DUPLICATES kova_runtime_targets)
foreach(triple IN LISTS kova_runtime_targets)
    if(NOT triple MATCHES "^[A-Za-z0-9][A-Za-z0-9_.-]*$" OR NOT triple MATCHES "-")
        message(FATAL_ERROR "Cannot identify the KView runtime target. Set KOVA_UI_RUNTIME_TARGET to its target triple.")
    endif()
    install(TARGETS kova_kview_rt ARCHIVE DESTINATION "lib/${triple}" COMPONENT KViewRuntime)
endforeach()

add_library(kova_view_backend STATIC
    src/view_backend/agent_schema.cpp
    src/view_backend/view_hir.cpp
    src/view_backend/grid_style.cpp
    src/view_backend/wgsl.cpp
    src/view_backend/html_emitter.cpp
    src/view_backend/kview_wire.cpp
    src/view_backend/kview_verifier.cpp
)
target_include_directories(kova_view_backend PUBLIC include)
target_link_libraries(kova_view_backend PUBLIC kova_sdk_headers)
target_compile_features(kova_view_backend PUBLIC cxx_std_20)
set_target_properties(kova_view_backend PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(kova_dev STATIC
    src/dev/redbox_stream.cpp
    src/dev/fast_refresh.cpp
    src/dev/dev_daemon.cpp
    src/dev/dev_host_lifecycle.cpp
    src/dev/cdp_router.cpp
    src/dev/cdp_dom_ax.cpp
    src/dev/cdp_reload_baseline.cpp
    src/dev/native_ui_lifecycle_adapter.cpp
    src/dev/cdp_targeted_input.cpp
    src/dev/cdp_native_capture.cpp
    src/dev/cdp_screencast.cpp
    src/dev/cdp_client_compat.cpp
    src/dev/cdp_observation_barrier.cpp
    src/dev/cdp_incremental_refresh.cpp
    src/dev/cdp_resource_budget.cpp
    src/dev/cdp_edit_batch_build.cpp
)
target_link_libraries(kova_dev PUBLIC kova_view_backend kova_obs
    PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(kova_dev PRIVATE ws2_32)
endif()

# ICU supplies locale-independent Unicode normalization and word boundaries for agent search.
if(APPLE AND NOT ICU_ROOT)
    find_path(KOVA_UI_ICU_ROOT NAMES include/unicode/utypes.h
        PATHS /opt/homebrew/opt/icu4c /usr/local/opt/icu4c NO_DEFAULT_PATH)
    if(KOVA_UI_ICU_ROOT)
        set(ICU_ROOT "${KOVA_UI_ICU_ROOT}")
    endif()
endif()
find_package(ICU REQUIRED COMPONENTS uc i18n)
find_package(PkgConfig REQUIRED)
pkg_check_modules(KOVA_CANVAS REQUIRED IMPORTED_TARGET pangocairo>=1.44)
pkg_check_modules(KOVA_WEBP REQUIRED IMPORTED_TARGET libwebp)
add_library(kova_ui STATIC
    src/obs/mcp_bridge.cpp
    src/ui/agent_bridge.cpp
    src/ui/canvas.cpp
    src/ui/canvas_replay.cpp
    src/ui/command_registry.cpp
    src/ui/evidence.cpp
    src/ui/gpu_view.cpp
    src/ui/hatch.cpp
    src/ui/app_infra_c_abi.cpp
    src/ui/app_infra_v2_c_abi.cpp
    src/ui/host_c_abi.cpp
    src/ui/layout_pipeline.cpp
    src/ui/offscreen_canvas.cpp
    src/ui/prepared_text.cpp
    src/ui/shader_view.cpp
    src/ui/sim_clock_transfer.cpp
    src/ui/sim_window.cpp
    src/ui/spring_animator.cpp
    src/ui/terminal_vt_abi.cpp
    src/ui/terminal_vt_v2_abi.cpp
    src/ui/terminal_vt_v3_abi.cpp
    src/ui/text_measure_bridge.cpp
    src/ui/virtual_accessibility.cpp)
target_link_libraries(kova_ui PUBLIC kova_view_backend
    PRIVATE kova_obs ICU::uc ICU::i18n Threads::Threads PkgConfig::KOVA_CANVAS PkgConfig::KOVA_WEBP)
set_target_properties(kova_ui PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(kova_canvas SHARED src/ui/canvas_ffi.cpp)
target_link_libraries(kova_canvas PRIVATE kova_ui)
set_target_properties(kova_canvas PROPERTIES CXX_VISIBILITY_PRESET hidden)
install(TARGETS kova_canvas LIBRARY DESTINATION lib RUNTIME DESTINATION bin ARCHIVE DESTINATION lib)

include("${PROJECT_SOURCE_DIR}/cmake/KovaUiHosts.cmake")

if(KOVA_UI_BUILD_WORKBENCH)
    add_subdirectory(packages/kova_ui_workbench)
endif()
if(KOVA_UI_BUILD_TUI)
    add_subdirectory(packages/kova_ui_host_tui)
endif()

add_executable(kova_ui_sim src/ui/sim_main.cpp)
target_link_libraries(kova_ui_sim PRIVATE kova_ui)

if(UNIX)
    add_executable(kova_ui_dev_host tools/kova_ui_dev_host/main.cpp)
    target_link_libraries(kova_ui_dev_host PRIVATE kova_dev Threads::Threads)
    if(APPLE)
        target_link_libraries(kova_ui_dev_host PRIVATE kova_ui_host_macos)
    else()
        target_link_libraries(kova_ui_dev_host PRIVATE kova_ui_host_gtk4)
    endif()
endif()

add_subdirectory(conformance/runner)
add_subdirectory(tools/kova_ui)
add_subdirectory(benchmarks)

install(FILES web/runtime/kova-ui-resume.mjs web/runtime/kova-ui-resume.src.mjs
    web/runtime/kova-ui-agent.mjs web/runtime/kova-ui-agent.src.mjs
    web/runtime/kova-ui-shader.mjs web/runtime/kova-ui-a11y.mjs
    web/runtime/kova-ui-hatch.c
    DESTINATION web/runtime)
install(DIRECTORY x/ui DESTINATION x)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
