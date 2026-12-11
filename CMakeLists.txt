cmake_minimum_required(VERSION 3.20)
project(kova-ui LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    add_compile_options(/utf-8)
endif()

option(KOVA_UI_ENABLE_GTK4 "Enable native GTK 4 and Pango rendering" OFF)
option(KOVA_UI_ENABLE_WEBP "Enable WebP image encode/decode support via libwebp" ON)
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

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    set(CMAKE_OBJCXX_EXTENSIONS OFF)
    add_library(kova_apple_common STATIC src/ui_host/apple_common/apple_common.mm)
    target_include_directories(kova_apple_common PUBLIC include)
    target_compile_features(kova_apple_common PUBLIC cxx_std_20)
    target_compile_options(kova_apple_common PRIVATE -fobjc-arc)
    target_link_libraries(kova_apple_common PRIVATE
        "-framework Foundation" "-framework CoreText" "-framework CoreGraphics" "-framework ImageIO")

    function(kova_add_apple_public_api_gate host sdk)
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
        set(command "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/inspect_public_api.py"
            --sdk "${sdk}" "$<TARGET_FILE:kova_apple_common>" "$<TARGET_FILE:${host}>")
        add_custom_target(inspect-public-api COMMAND ${command}
            DEPENDS kova_apple_common "${host}" VERBATIM)
        if(BUILD_TESTING)
            add_test(NAME inspect-public-api COMMAND ${command})
        endif()
    endfunction()
endif()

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
if(NOT APPLE AND OpenSSL_FOUND)
    target_compile_definitions(kova_sdk_headers INTERFACE KOVA_HAVE_OPENSSL_SHA256=1)
    target_link_libraries(kova_sdk_headers INTERFACE OpenSSL::Crypto)
endif()

add_library(kova_ui_runtime INTERFACE)
target_include_directories(kova_ui_runtime INTERFACE include)
target_link_libraries(kova_ui_runtime INTERFACE
    kova_sdk_headers
    ${KOVA_SDK_RUNTIME_LIBS}
    Threads::Threads
    ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(kova_ui_runtime INTERFACE ws2_32)
elseif(UNIX)
    target_link_libraries(kova_ui_runtime INTERFACE m)
endif()

if(NOT KOVA_UI_KOVA_BIN)
    message(FATAL_ERROR "KOVA_UI_KOVA_BIN is required to compile Pure-Kova runtime, core, and CLI modules.")
endif()

# Thin C11 OS/socket/process/PNG PAL consumed by Pure-Kova CLI, dev host, and runtime libraries.
add_library(kova_pal_sys STATIC src/pal/sys_pal.c)
target_include_directories(kova_pal_sys PUBLIC include)
set_target_properties(kova_pal_sys PROPERTIES
    OUTPUT_NAME kova_pal_sys PREFIX lib SUFFIX .a POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    set_property(TARGET kova_pal_sys PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(WIN32)
    target_link_libraries(kova_pal_sys INTERFACE ws2_32)
endif()

# Pure-Kova KView VM + Ed25519 signature verifier archive.
set(KOVA_KVIEW_RT_OBJ "${CMAKE_CURRENT_BINARY_DIR}/kova_kview_rt_pure${CMAKE_C_OUTPUT_EXTENSION}")
add_custom_command(
    OUTPUT "${KOVA_KVIEW_RT_OBJ}"
    COMMAND "${CMAKE_COMMAND}" -E env "KOVA_CACHE_DIR=${CMAKE_CURRENT_BINARY_DIR}/.kova-cache-b1"
        "${KOVA_UI_KOVA_BIN}" build
        "${PROJECT_SOURCE_DIR}/x/runtime/kview_vm.kova"
        --emit-obj --export-only --release
        -o "${KOVA_KVIEW_RT_OBJ}"
    DEPENDS
        "${PROJECT_SOURCE_DIR}/x/runtime/kview_vm.kova"
        "${PROJECT_SOURCE_DIR}/x/runtime/view_sandbox.kova"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    VERBATIM
)
set_source_files_properties("${KOVA_KVIEW_RT_OBJ}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
add_library(kova_kview_rt STATIC
    "${KOVA_KVIEW_RT_OBJ}"
    src/runtime/rt_ed25519.c
    third_party/monocypher/monocypher.c
    third_party/monocypher/monocypher-ed25519.c
)
target_include_directories(kova_kview_rt PUBLIC include PRIVATE third_party/monocypher)
target_link_libraries(kova_kview_rt PUBLIC kova_sdk_headers)
set_target_properties(kova_kview_rt PROPERTIES
    OUTPUT_NAME kova_kview_rt PREFIX lib SUFFIX .a POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    set_property(TARGET kova_kview_rt PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(UNIX)
    target_link_libraries(kova_kview_rt PRIVATE m)
elseif(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(kova_kview_rt PRIVATE /experimental:c11atomics)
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

option(KOVA_UI_WIN32_INBOX_ICU "Use Windows 10/11 inbox icu.dll instead of external ICU on Windows" ON)
set(KOVA_UI_CANVAS_BACKEND "auto" CACHE STRING "Offscreen canvas raster backend: auto|d2d|cg|cairo")
set_property(CACHE KOVA_UI_CANVAS_BACKEND PROPERTY STRINGS auto d2d cg cairo)

set(_kova_canvas_backend "${KOVA_UI_CANVAS_BACKEND}")
if(_kova_canvas_backend STREQUAL "direct2d")
    set(_kova_canvas_backend "d2d")
endif()
if(_kova_canvas_backend STREQUAL "auto")
    if(WIN32)
        set(_kova_canvas_backend "d2d")
    elseif(APPLE)
        set(_kova_canvas_backend "cg")
    else()
        set(_kova_canvas_backend "cairo")
    endif()
endif()
if(_kova_canvas_backend STREQUAL "d2d" AND NOT WIN32)
    message(FATAL_ERROR "KOVA_UI_CANVAS_BACKEND=d2d requires Windows")
elseif(_kova_canvas_backend STREQUAL "cg" AND NOT APPLE)
    message(FATAL_ERROR "KOVA_UI_CANVAS_BACKEND=cg requires Apple")
elseif(NOT _kova_canvas_backend MATCHES "^(d2d|cg|cairo)$")
    message(FATAL_ERROR "Unsupported KOVA_UI_CANVAS_BACKEND='${KOVA_UI_CANVAS_BACKEND}'")
endif()

if(WIN32 AND KOVA_UI_WIN32_INBOX_ICU)
    set(_kova_inbox_icu_dir "${CMAKE_CURRENT_BINARY_DIR}/win32_inbox_icu")
    foreach(_icu_hdr ubidi.h ubrk.h uchar.h unorm2.h ustring.h utext.h utf8.h utf16.h)
        file(WRITE "${_kova_inbox_icu_dir}/unicode/${_icu_hdr}" "#pragma once\n#include <icu.h>\n")
    endforeach()
    if(NOT TARGET ICU::uc)
        add_library(kova_win32_inbox_icu INTERFACE)
        target_include_directories(kova_win32_inbox_icu INTERFACE "${_kova_inbox_icu_dir}")
        target_compile_definitions(kova_win32_inbox_icu INTERFACE
            KOVA_UI_WIN32_INBOX_ICU=1
            KOVA_UI_USE_WIN32_INBOX_ICU=1)
        target_link_libraries(kova_win32_inbox_icu INTERFACE icu)
        add_library(ICU::uc ALIAS kova_win32_inbox_icu)
        add_library(ICU::i18n ALIAS kova_win32_inbox_icu)
    endif()
else()
    if(APPLE AND NOT ICU_ROOT)
        find_path(KOVA_UI_ICU_ROOT NAMES include/unicode/utypes.h
            PATHS /opt/homebrew/opt/icu4c /usr/local/opt/icu4c NO_DEFAULT_PATH)
        if(KOVA_UI_ICU_ROOT)
            set(ICU_ROOT "${KOVA_UI_ICU_ROOT}")
        endif()
    endif()
    find_package(ICU REQUIRED COMPONENTS uc i18n)
endif()

if(_kova_canvas_backend STREQUAL "cairo" OR KOVA_UI_ENABLE_WEBP)
    find_package(PkgConfig REQUIRED)
endif()
if(_kova_canvas_backend STREQUAL "cairo")
    pkg_check_modules(KOVA_CANVAS REQUIRED IMPORTED_TARGET pangocairo>=1.44)
endif()
if(KOVA_UI_ENABLE_WEBP)
    pkg_check_modules(KOVA_WEBP REQUIRED IMPORTED_TARGET libwebp)
endif()

# Pure-Kova C11 ABI objects linked into kova_ui (host ABI exports + shared scene compositor core).
set(KOVA_HOST_ABI_OBJ "${CMAKE_CURRENT_BINARY_DIR}/kova_host_abi_exports${CMAKE_C_OUTPUT_EXTENSION}")
add_custom_command(
    OUTPUT "${KOVA_HOST_ABI_OBJ}"
    COMMAND "${CMAKE_COMMAND}" -E env "KOVA_CACHE_DIR=${CMAKE_CURRENT_BINARY_DIR}/.kova-cache-b2"
        "${KOVA_UI_KOVA_BIN}" build
        "${PROJECT_SOURCE_DIR}/x/ui/ffi/host_abi_exports.kova"
        --emit-obj --export-only --release
        -o "${KOVA_HOST_ABI_OBJ}"
    DEPENDS
        "${PROJECT_SOURCE_DIR}/x/ui/ffi/host_abi_exports.kova"
        "${PROJECT_SOURCE_DIR}/x/pal/sys.kova"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    VERBATIM
)
set_source_files_properties("${KOVA_HOST_ABI_OBJ}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)

set(KOVA_SCENE_CORE_OBJ "${CMAKE_CURRENT_BINARY_DIR}/kova_scene_core${CMAKE_C_OUTPUT_EXTENSION}")
add_custom_command(
    OUTPUT "${KOVA_SCENE_CORE_OBJ}"
    COMMAND "${CMAKE_COMMAND}" -E env "KOVA_CACHE_DIR=${CMAKE_CURRENT_BINARY_DIR}/.kova-cache-b3"
        "${KOVA_UI_KOVA_BIN}" build
        "${PROJECT_SOURCE_DIR}/x/infra/compositor/scene_core.kova"
        --emit-obj --export-only --release
        -o "${KOVA_SCENE_CORE_OBJ}"
    DEPENDS
        "${PROJECT_SOURCE_DIR}/x/infra/compositor/scene_core.kova"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    VERBATIM
)
set_source_files_properties("${KOVA_SCENE_CORE_OBJ}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)

set(KOVA_TEXT_LAYOUT_OBJ "${CMAKE_CURRENT_BINARY_DIR}/kova_text_layout${CMAKE_C_OUTPUT_EXTENSION}")
add_custom_command(
    OUTPUT "${KOVA_TEXT_LAYOUT_OBJ}"
    COMMAND "${CMAKE_COMMAND}" -E env "KOVA_CACHE_DIR=${CMAKE_CURRENT_BINARY_DIR}/.kova-cache-b3t"
        "${KOVA_UI_KOVA_BIN}" build
        "${PROJECT_SOURCE_DIR}/x/ui/text_layout.kova"
        --emit-obj --export-only --release
        -o "${KOVA_TEXT_LAYOUT_OBJ}"
    DEPENDS
        "${PROJECT_SOURCE_DIR}/x/ui/text_layout.kova"
        "${PROJECT_SOURCE_DIR}/x/infra/text/text_pal.kova"
        "${PROJECT_SOURCE_DIR}/x/pal/sys.kova"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    VERBATIM
)
set_source_files_properties("${KOVA_TEXT_LAYOUT_OBJ}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)

add_library(kova_ui STATIC
    "${KOVA_HOST_ABI_OBJ}"
    "${KOVA_SCENE_CORE_OBJ}"
    "${KOVA_TEXT_LAYOUT_OBJ}"
    src/pal/render_pal.cpp
    src/pal/render_pal_codec.cpp
    src/pal/unicode_pal_icu.c
    src/pal/sys_pal.c)
target_include_directories(kova_ui PUBLIC include)
target_compile_features(kova_ui PUBLIC cxx_std_20)
if(_kova_canvas_backend STREQUAL "d2d")
    target_sources(kova_ui PRIVATE src/pal/render_pal_d2d.cpp src/pal/text_pal_dwrite.cpp)
    target_compile_definitions(kova_ui PUBLIC KOVA_UI_CANVAS_D2D=1)
    target_link_libraries(kova_ui PUBLIC kova_ui_runtime
        PRIVATE ICU::uc ICU::i18n Threads::Threads d2d1 dwrite windowscodecs ole32 ${CMAKE_DL_LIBS})
elseif(APPLE)
    target_sources(kova_ui PRIVATE src/pal/render_pal_cg.mm src/pal/text_pal_coretext.mm)
    set_source_files_properties(src/pal/render_pal_cg.mm src/pal/text_pal_coretext.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(kova_ui PUBLIC kova_ui_runtime
        PRIVATE ICU::uc ICU::i18n Threads::Threads "-framework Foundation" "-framework CoreText" "-framework CoreGraphics" "-framework ImageIO" ${CMAKE_DL_LIBS})
else()
    target_sources(kova_ui PRIVATE src/pal/render_pal_cairo.cpp src/pal/text_pal_pango.cpp)
    target_link_libraries(kova_ui PUBLIC kova_ui_runtime
        PRIVATE ICU::uc ICU::i18n Threads::Threads PkgConfig::KOVA_CANVAS ${CMAKE_DL_LIBS})
endif()
if(KOVA_UI_ENABLE_WEBP)
    target_compile_definitions(kova_ui PUBLIC KOVA_UI_HAS_WEBP=1)
    target_link_libraries(kova_ui PRIVATE PkgConfig::KOVA_WEBP)
else()
    target_compile_definitions(kova_ui PUBLIC KOVA_UI_HAS_WEBP=0)
endif()
set_target_properties(kova_ui PROPERTIES POSITION_INDEPENDENT_CODE ON)

include("${PROJECT_SOURCE_DIR}/cmake/KovaUiHosts.cmake")

# Pure-Kova CLI executables: kova-ui, kova_ui_sim, and kova_ui_dev_host.
file(GLOB_RECURSE KOVA_PURE_X_SOURCES CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/x/*.kova")
file(COPY "${PROJECT_SOURCE_DIR}/conformance/fixtures"
    DESTINATION "${PROJECT_BINARY_DIR}/share/kova-ui/conformance")

set(KOVA_UI_EXE "${PROJECT_BINARY_DIR}/kova-ui${CMAKE_EXECUTABLE_SUFFIX}")
add_custom_command(
    OUTPUT "${KOVA_UI_EXE}"
    COMMAND "${CMAKE_COMMAND}" -E env "KOVA_CACHE_DIR=${CMAKE_CURRENT_BINARY_DIR}/.kova-cache-b4"
        "${KOVA_UI_KOVA_BIN}" build
        "${PROJECT_SOURCE_DIR}/cmd/kova_ui/main.kova"
        --release
        "--link-lib=$<TARGET_FILE:kova_pal_sys>"
        -o "${KOVA_UI_EXE}"
    DEPENDS
        kova_pal_sys
        "${PROJECT_SOURCE_DIR}/cmd/kova_ui/main.kova"
        ${KOVA_PURE_X_SOURCES}
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    VERBATIM
)
add_custom_target(kova_ui_bin ALL DEPENDS "${KOVA_UI_EXE}")

set(KOVA_UI_SIM_EXE "${PROJECT_BINARY_DIR}/kova_ui_sim${CMAKE_EXECUTABLE_SUFFIX}")
add_custom_command(
    OUTPUT "${KOVA_UI_SIM_EXE}"
    COMMAND "${CMAKE_COMMAND}" -E env "KOVA_CACHE_DIR=${CMAKE_CURRENT_BINARY_DIR}/.kova-cache-b5"
        "${KOVA_UI_KOVA_BIN}" build
        "${PROJECT_SOURCE_DIR}/cmd/kova_ui_sim/main.kova"
        --release
        "--link-lib=$<TARGET_FILE:kova_pal_sys>"
        -o "${KOVA_UI_SIM_EXE}"
    DEPENDS
        kova_pal_sys
        "${PROJECT_SOURCE_DIR}/cmd/kova_ui_sim/main.kova"
        ${KOVA_PURE_X_SOURCES}
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    VERBATIM
)
add_custom_target(kova_ui_sim_bin ALL DEPENDS "${KOVA_UI_SIM_EXE}")

install(PROGRAMS "${KOVA_UI_EXE}" "${KOVA_UI_SIM_EXE}" DESTINATION bin)

if(UNIX OR WIN32)
    set(KOVA_UI_DEV_HOST_EXE "${PROJECT_BINARY_DIR}/kova_ui_dev_host${CMAKE_EXECUTABLE_SUFFIX}")
    add_custom_command(
        OUTPUT "${KOVA_UI_DEV_HOST_EXE}"
        COMMAND "${CMAKE_COMMAND}" -E env "KOVA_CACHE_DIR=${CMAKE_CURRENT_BINARY_DIR}/.kova-cache-b6"
            "${KOVA_UI_KOVA_BIN}" build
            "${PROJECT_SOURCE_DIR}/cmd/kova_ui_dev_host/main.kova"
            --release
            "--link-lib=$<TARGET_FILE:kova_pal_sys>"
            -o "${KOVA_UI_DEV_HOST_EXE}"
        DEPENDS
            kova_pal_sys
            "${PROJECT_SOURCE_DIR}/cmd/kova_ui_dev_host/main.kova"
            ${KOVA_PURE_X_SOURCES}
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        VERBATIM
    )
    add_custom_target(kova_ui_dev_host_bin ALL DEPENDS "${KOVA_UI_DEV_HOST_EXE}")
    install(PROGRAMS "${KOVA_UI_DEV_HOST_EXE}" DESTINATION bin)
endif()

add_subdirectory(benchmarks)

install(DIRECTORY conformance/fixtures DESTINATION share/kova-ui/conformance)
install(FILES web/runtime/kova-ui-resume.mjs web/runtime/kova-ui-resume.src.mjs
    web/runtime/kova-ui-agent.mjs web/runtime/kova-ui-agent.src.mjs
    web/runtime/kova-ui-shader.mjs web/runtime/kova-ui-a11y.mjs
    web/runtime/kova-ui-hatch.c
    DESTINATION web/runtime)
install(DIRECTORY x/ui x/pal x/runtime x/infra x/view_backend x/tooling x/dev DESTINATION x)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
