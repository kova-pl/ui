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

set(_kova_gtk4_default OFF)
if(UNIX AND NOT APPLE AND NOT ANDROID)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(_KOVA_GTK4_PROBE QUIET gtk4 pangocairo>=1.50 gio-2.0)
        if(_KOVA_GTK4_PROBE_FOUND)
            set(_kova_gtk4_default ON)
        endif()
    endif()
endif()
option(KOVA_UI_ENABLE_GTK4 "Enable native GTK 4 and Pango rendering" ${_kova_gtk4_default})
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
    target_include_directories(kova_apple_common PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>")
    target_compile_features(kova_apple_common PUBLIC cxx_std_20)
    target_compile_options(kova_apple_common PRIVATE -fobjc-arc)
    target_link_libraries(kova_apple_common PRIVATE
        "-framework Foundation" "-framework CoreText" "-framework CoreGraphics" "-framework ImageIO")

    function(kova_add_apple_public_api_gate host sdk)
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
        set(command "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/inspect_public_api.py"
            --sdk "${sdk}" "$<TARGET_FILE:kova_apple_common>" "$<TARGET_FILE:${host}>")
        set(dependencies kova_apple_common "${host}")
        if(TARGET kova_ui)
            list(APPEND command --engine-archive "$<TARGET_FILE:kova_ui>")
            list(APPEND dependencies kova_ui)
        endif()
        add_custom_target(inspect-public-api
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/scripts/test_inspect_public_api.py"
            COMMAND ${command} DEPENDS ${dependencies} VERBATIM)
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

include("${PROJECT_SOURCE_DIR}/cmake/KovaRuntimeLibraries.cmake")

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
    message(FATAL_ERROR "Set KOVA_BIN or put the Kova compiler on PATH for SDK tests.")
endif()

# The Kova project owns all .kova compilation. CMake only consumes its products.
set(KOVA_UI_OUT "${PROJECT_SOURCE_DIR}/kova-out")
function(kova_import_object variable filename)
    set(obj "${KOVA_UI_OUT}/obj/${filename}")
    if(NOT EXISTS "${obj}")
        message(FATAL_ERROR "Missing ${obj}. Run kova build from the UI repository root.")
    endif()
    set_source_files_properties("${obj}" PROPERTIES EXTERNAL_OBJECT TRUE)
    set(${variable} "${obj}" PARENT_SCOPE)
endfunction()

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
kova_import_object(KOVA_KVIEW_RT_OBJ "kova_kview_rt_pure.o")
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

if(_kova_canvas_backend STREQUAL "cairo" OR KOVA_UI_ENABLE_WEBP)
    find_package(PkgConfig REQUIRED)
endif()
if(_kova_canvas_backend STREQUAL "cairo")
    pkg_check_modules(KOVA_CANVAS REQUIRED IMPORTED_TARGET pangocairo>=1.44)
endif()
if(KOVA_UI_ENABLE_WEBP)
    pkg_check_modules(KOVA_WEBP REQUIRED IMPORTED_TARGET libwebp)
endif()

# Pure-Kova C11 ABI objects linked into kova_ui (host ABI exports + SceneCore + TextLayout + Pure-Kova UAX #9/#14/#29).
kova_import_object(KOVA_HOST_ABI_OBJ "kova_host_abi_exports.o")

kova_import_object(KOVA_SCENE_CORE_OBJ "kova_scene_core.o")

kova_import_object(KOVA_TEXT_LAYOUT_OBJ "kova_text_layout.o")

kova_import_object(KOVA_UNICODE_UAX_OBJ "kova_unicode_uax.o")

kova_import_object(KOVA_DESKTOP_HOST_OBJ "kova_desktop_host.o")

add_library(kova_ui STATIC
    "${KOVA_HOST_ABI_OBJ}"
    "${KOVA_SCENE_CORE_OBJ}"
    "${KOVA_TEXT_LAYOUT_OBJ}"
    "${KOVA_UNICODE_UAX_OBJ}"
    "${KOVA_DESKTOP_HOST_OBJ}"
    src/pal/render_pal.cpp
    src/pal/render_pal_codec.cpp
    src/pal/sys_pal.c)
target_include_directories(kova_ui PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:include>")
target_compile_features(kova_ui PUBLIC cxx_std_20)
find_package(ZLIB QUIET)
if(ZLIB_FOUND)
    target_compile_definitions(kova_ui PRIVATE KOVA_PAL_ZLIB=1)
    target_include_directories(kova_ui PRIVATE ${ZLIB_INCLUDE_DIRS})
    target_link_libraries(kova_ui PRIVATE ${ZLIB_LIBRARIES})
endif()
if(_kova_canvas_backend STREQUAL "d2d")
    target_sources(kova_ui PRIVATE src/pal/render_pal_d2d.cpp src/pal/text_pal_dwrite.cpp)
    target_compile_definitions(kova_ui PUBLIC KOVA_UI_CANVAS_D2D=1)
    target_link_libraries(kova_ui PUBLIC "$<BUILD_INTERFACE:kova_ui_runtime>" "$<INSTALL_INTERFACE:KovaUI::Runtime>"
        PRIVATE Threads::Threads d2d1 dwrite windowscodecs ole32 user32 gdi32 dwmapi ${CMAKE_DL_LIBS})
elseif(APPLE)
    target_sources(kova_ui PRIVATE src/pal/render_pal_cg.mm src/pal/text_pal_coretext.mm)
    set_source_files_properties(src/pal/render_pal_cg.mm src/pal/text_pal_coretext.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(kova_ui PUBLIC "$<BUILD_INTERFACE:kova_ui_runtime>" "$<INSTALL_INTERFACE:KovaUI::Runtime>"
        PRIVATE Threads::Threads "-framework Foundation" "-framework CoreText" "-framework CoreGraphics" "-framework ImageIO" ${CMAKE_DL_LIBS})
else()
    target_sources(kova_ui PRIVATE src/pal/render_pal_cairo.cpp src/pal/text_pal_pango.cpp)
    target_link_libraries(kova_ui PUBLIC "$<BUILD_INTERFACE:kova_ui_runtime>" "$<INSTALL_INTERFACE:KovaUI::Runtime>"
        PRIVATE Threads::Threads PkgConfig::KOVA_CANVAS ${CMAKE_DL_LIBS})
endif()
if(KOVA_UI_ENABLE_WEBP)
    target_compile_definitions(kova_ui PUBLIC KOVA_UI_HAS_WEBP=1)
    target_link_libraries(kova_ui PRIVATE PkgConfig::KOVA_WEBP)
else()
    target_compile_definitions(kova_ui PUBLIC KOVA_UI_HAS_WEBP=0)
endif()
set_target_properties(kova_ui PROPERTIES POSITION_INDEPENDENT_CODE ON)

include("${PROJECT_SOURCE_DIR}/cmake/KovaUiHosts.cmake")
include("${PROJECT_SOURCE_DIR}/cmake/KovaDesktopSdk.cmake")

# CTest and SDK packaging use the same executables as the project build.
set(KOVA_UI_EXE "${KOVA_UI_OUT}/bin/kova-ui${CMAKE_EXECUTABLE_SUFFIX}")
set(KOVA_UI_SIM_EXE "${KOVA_UI_OUT}/bin/kova_ui_sim${CMAKE_EXECUTABLE_SUFFIX}")
set(KOVA_UI_DEV_HOST_EXE "${KOVA_UI_OUT}/bin/kova_ui_dev_host${CMAKE_EXECUTABLE_SUFFIX}")
file(COPY "${PROJECT_SOURCE_DIR}/conformance/fixtures" DESTINATION "${PROJECT_BINARY_DIR}/share/kova-ui/conformance")
install(PROGRAMS "${KOVA_UI_EXE}" "${KOVA_UI_SIM_EXE}" "${KOVA_UI_DEV_HOST_EXE}" DESTINATION bin)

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
