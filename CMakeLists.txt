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
option(KOVA_UI_ENABLE_IMAGE_CODECS "Enable backend-agnostic image codecs C99 backend (kova_ui_image_backend)" ON)
find_program(KOVA_UI_CARGO_BIN NAMES cargo DOC "Path to Cargo for building Rust C ABI static libraries")
set(_kova_taffy_default OFF)
if(KOVA_UI_CARGO_BIN AND EXISTS "${PROJECT_SOURCE_DIR}/third_party/taffy_c_abi/Cargo.toml")
    set(_kova_taffy_default ON)
endif()
option(KOVA_UI_ENABLE_TAFFY "Build and expose the transitional optional Rust Taffy C ABI static library (kova_taffy_c_abi)" ${_kova_taffy_default})
set(_kova_svg_default OFF)
if(KOVA_UI_CARGO_BIN AND EXISTS "${PROJECT_SOURCE_DIR}/native/svg_backend/Cargo.toml")
    set(_kova_svg_default ON)
endif()
option(KOVA_UI_ENABLE_SVG "Build and expose the Rust SVG rasterizer C ABI static library (kova_ui_svg_backend)" ${_kova_svg_default})
set(_kova_i18n_native_default OFF)
if(KOVA_UI_CARGO_BIN AND EXISTS "${PROJECT_SOURCE_DIR}/native/i18n_backend/Cargo.toml")
    set(_kova_i18n_native_default ON)
endif()
option(KOVA_UI_ENABLE_I18N_NATIVE "Build and expose the Rust i18n C ABI static library (kova_ui_i18n_backend)" ${_kova_i18n_native_default})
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

# Optional/auto Rust Taffy C ABI static library (third_party/taffy_c_abi -> kova_taffy_c_abi).
if(KOVA_UI_ENABLE_TAFFY)
    if(NOT KOVA_UI_CARGO_BIN)
        message(FATAL_ERROR "KOVA_UI_ENABLE_TAFFY is ON, but cargo was not found on PATH.")
    endif()
    set(KOVA_TAFFY_MANIFEST "${PROJECT_SOURCE_DIR}/third_party/taffy_c_abi/Cargo.toml")
    if(MSVC)
        set(KOVA_TAFFY_LIB_PATH "${PROJECT_SOURCE_DIR}/third_party/taffy_c_abi/target/release/kova_taffy_c_abi.lib")
    else()
        set(KOVA_TAFFY_LIB_PATH "${PROJECT_SOURCE_DIR}/third_party/taffy_c_abi/target/release/libkova_taffy_c_abi.a")
    endif()
    add_custom_command(
        OUTPUT "${KOVA_TAFFY_LIB_PATH}"
        COMMAND "${KOVA_UI_CARGO_BIN}" build --release --manifest-path "${KOVA_TAFFY_MANIFEST}"
        DEPENDS
            "${KOVA_TAFFY_MANIFEST}"
            "${PROJECT_SOURCE_DIR}/third_party/taffy_c_abi/Cargo.lock"
            "${PROJECT_SOURCE_DIR}/third_party/taffy_c_abi/src/lib.rs"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        COMMENT "Building Rust Taffy C ABI static library (kova_taffy_c_abi)"
        VERBATIM)
    add_custom_target(kova_taffy_c_abi_build DEPENDS "${KOVA_TAFFY_LIB_PATH}")
    add_library(kova_taffy_c_abi STATIC IMPORTED GLOBAL)
    set_target_properties(kova_taffy_c_abi PROPERTIES
        IMPORTED_LOCATION "${KOVA_TAFFY_LIB_PATH}")
    add_dependencies(kova_taffy_c_abi kova_taffy_c_abi_build)
    if(WIN32)
        set_target_properties(kova_taffy_c_abi PROPERTIES
            INTERFACE_LINK_LIBRARIES "ws2_32;userenv;bcrypt;ntdll")
    elseif(APPLE)
        set_target_properties(kova_taffy_c_abi PROPERTIES
            INTERFACE_LINK_LIBRARIES "m;pthread")
    elseif(UNIX)
        set_target_properties(kova_taffy_c_abi PROPERTIES
            INTERFACE_LINK_LIBRARIES "m;pthread;dl")
    endif()
endif()

# Tier 2B: Backend-agnostic SVG rasterizer static library (`native/svg_backend` or C99 stub).
if(KOVA_UI_ENABLE_SVG)
    if(NOT KOVA_UI_CARGO_BIN)
        message(FATAL_ERROR "KOVA_UI_ENABLE_SVG is ON, but cargo was not found on PATH.")
    endif()
    set(KOVA_SVG_MANIFEST "${PROJECT_SOURCE_DIR}/native/svg_backend/Cargo.toml")
    if(MSVC)
        set(KOVA_SVG_LIB_PATH "${PROJECT_SOURCE_DIR}/native/svg_backend/target/release/kova_ui_svg_backend.lib")
    else()
        set(KOVA_SVG_LIB_PATH "${PROJECT_SOURCE_DIR}/native/svg_backend/target/release/libkova_ui_svg_backend.a")
    endif()
    add_custom_command(
        OUTPUT "${KOVA_SVG_LIB_PATH}"
        COMMAND "${KOVA_UI_CARGO_BIN}" build --release --manifest-path "${KOVA_SVG_MANIFEST}"
        DEPENDS
            "${KOVA_SVG_MANIFEST}"
            "${PROJECT_SOURCE_DIR}/native/svg_backend/Cargo.lock"
            "${PROJECT_SOURCE_DIR}/native/svg_backend/src/lib.rs"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        COMMENT "Building Rust SVG C ABI static library (kova_ui_svg_backend)"
        VERBATIM)
    add_custom_target(kova_ui_svg_backend_build ALL DEPENDS "${KOVA_SVG_LIB_PATH}")
    add_library(kova_ui_svg_backend STATIC IMPORTED GLOBAL)
    set_target_properties(kova_ui_svg_backend PROPERTIES
        IMPORTED_LOCATION "${KOVA_SVG_LIB_PATH}")
    add_dependencies(kova_ui_svg_backend kova_ui_svg_backend_build)
    if(WIN32)
        set_target_properties(kova_ui_svg_backend PROPERTIES
            INTERFACE_LINK_LIBRARIES "ws2_32;userenv;bcrypt;ntdll")
    elseif(APPLE)
        set_target_properties(kova_ui_svg_backend PROPERTIES
            INTERFACE_LINK_LIBRARIES "m;pthread")
    elseif(UNIX)
        set_target_properties(kova_ui_svg_backend PROPERTIES
            INTERFACE_LINK_LIBRARIES "m;pthread;dl")
    endif()
else()
    add_library(kova_ui_svg_backend STATIC pal/kova_ui_svg_stub.c)
    target_include_directories(kova_ui_svg_backend PUBLIC "${PROJECT_SOURCE_DIR}")
    set_target_properties(kova_ui_svg_backend PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

# Tier 2B: Backend-agnostic modern i18n static library (`native/i18n_backend` or C99 stub).
if(KOVA_UI_ENABLE_I18N_NATIVE)
    if(NOT KOVA_UI_CARGO_BIN)
        message(FATAL_ERROR "KOVA_UI_ENABLE_I18N_NATIVE is ON, but cargo was not found on PATH.")
    endif()
    set(KOVA_I18N_MANIFEST "${PROJECT_SOURCE_DIR}/native/i18n_backend/Cargo.toml")
    if(MSVC)
        set(KOVA_I18N_LIB_PATH "${PROJECT_SOURCE_DIR}/native/i18n_backend/target/release/kova_ui_i18n_backend.lib")
    else()
        set(KOVA_I18N_LIB_PATH "${PROJECT_SOURCE_DIR}/native/i18n_backend/target/release/libkova_ui_i18n_backend.a")
    endif()
    add_custom_command(
        OUTPUT "${KOVA_I18N_LIB_PATH}"
        COMMAND "${KOVA_UI_CARGO_BIN}" build --release --manifest-path "${KOVA_I18N_MANIFEST}"
        DEPENDS
            "${KOVA_I18N_MANIFEST}"
            "${PROJECT_SOURCE_DIR}/native/i18n_backend/Cargo.lock"
            "${PROJECT_SOURCE_DIR}/native/i18n_backend/src/lib.rs"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        COMMENT "Building Rust i18n C ABI static library (kova_ui_i18n_backend)"
        VERBATIM)
    add_custom_target(kova_ui_i18n_backend_build ALL DEPENDS "${KOVA_I18N_LIB_PATH}")
    add_library(kova_ui_i18n_backend STATIC IMPORTED GLOBAL)
    set_target_properties(kova_ui_i18n_backend PROPERTIES
        IMPORTED_LOCATION "${KOVA_I18N_LIB_PATH}")
    add_dependencies(kova_ui_i18n_backend kova_ui_i18n_backend_build)
    if(WIN32)
        set_target_properties(kova_ui_i18n_backend PROPERTIES
            INTERFACE_LINK_LIBRARIES "ws2_32;userenv;bcrypt;ntdll")
    elseif(APPLE)
        set_target_properties(kova_ui_i18n_backend PROPERTIES
            INTERFACE_LINK_LIBRARIES "m;pthread")
    elseif(UNIX)
        set_target_properties(kova_ui_i18n_backend PROPERTIES
            INTERFACE_LINK_LIBRARIES "m;pthread;dl")
    endif()
else()
    add_library(kova_ui_i18n_backend STATIC pal/kova_ui_i18n_stub.c)
    target_include_directories(kova_ui_i18n_backend PUBLIC "${PROJECT_SOURCE_DIR}")
    set_target_properties(kova_ui_i18n_backend PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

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

# Pure-Kova objects linked into kova_ui (SceneCore + TextLayout + Pure-Kova UAX #9/#14/#29).
kova_import_object(KOVA_SCENE_CORE_OBJ "kova_scene_core.o")

kova_import_object(KOVA_TEXT_LAYOUT_OBJ "kova_text_layout.o")

kova_import_object(KOVA_UNICODE_UAX_OBJ "kova_unicode_uax.o")

add_library(kova_ui STATIC
    src/ui_host/os_caps_host.c
    "${KOVA_SCENE_CORE_OBJ}"
    "${KOVA_TEXT_LAYOUT_OBJ}"
    "${KOVA_UNICODE_UAX_OBJ}"
    src/pal/render_pal.cpp
    src/pal/render_pal_codec.cpp
    src/pal/gpu_offscreen.cpp
    src/pal/gpu_batch_encoder.cpp
    src/pal/native_host_contract.cpp
    src/pal/sys_pal.c)
target_include_directories(kova_ui PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:include>")
target_compile_features(kova_ui PUBLIC cxx_std_20)
if(NOT WIN32)
    find_package(PNG 1.6 REQUIRED)
    target_link_libraries(kova_ui PRIVATE PNG::PNG)
endif()
find_package(ZLIB QUIET)
if(ZLIB_FOUND)
    target_compile_definitions(kova_ui PRIVATE KOVA_PAL_ZLIB=1)
    if(WIN32)
        target_link_libraries(kova_ui PRIVATE ${ZLIB_LIBRARIES})
        target_include_directories(kova_ui PRIVATE ${ZLIB_INCLUDE_DIRS})
    else()
        target_link_libraries(kova_ui PRIVATE "$<BUILD_INTERFACE:ZLIB::ZLIB>" "$<INSTALL_INTERFACE:z>")
    endif()
endif()
if(_kova_canvas_backend STREQUAL "d2d")
    target_sources(kova_ui PRIVATE src/pal/render_pal_d2d.cpp src/pal/text_pal_dwrite.cpp src/pal/gpu_offscreen_d3d11.cpp)
    target_compile_definitions(kova_ui PUBLIC KOVA_UI_CANVAS_D2D=1)
    target_link_libraries(kova_ui PUBLIC "$<BUILD_INTERFACE:kova_ui_runtime>" "$<INSTALL_INTERFACE:KovaUI::Runtime>"
        PRIVATE Threads::Threads d2d1 d3dcompiler dwrite windowscodecs ole32 user32 gdi32 dwmapi ${CMAKE_DL_LIBS})
elseif(APPLE)
    # Kova 0.5 emits packed pointer constants that chained fixups cannot encode.
    target_link_options(kova_ui INTERFACE "LINKER:-no_fixup_chains")
    target_sources(kova_ui PRIVATE src/pal/render_pal_cg.mm src/pal/text_pal_coretext.mm src/pal/gpu_offscreen_metal.mm)
    set_source_files_properties(src/pal/render_pal_cg.mm src/pal/text_pal_coretext.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_source_files_properties(src/pal/gpu_offscreen_metal.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_link_libraries(kova_ui PUBLIC "$<BUILD_INTERFACE:kova_ui_runtime>" "$<INSTALL_INTERFACE:KovaUI::Runtime>"
        PRIVATE Threads::Threads "-framework Foundation" "-framework CoreText" "-framework CoreGraphics" "-framework ImageIO" "-framework CoreImage" "-framework Metal" ${CMAKE_DL_LIBS})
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

# Tier 2B: Pure C99 backend-agnostic image codecs static library (`pal/kova_ui_image_backend.c`).
set(KOVA_UI_IMAGE_BACKEND_LINK_LIBS "")
if(KOVA_UI_ENABLE_IMAGE_CODECS)
    add_library(kova_ui_image_backend STATIC pal/kova_ui_image_backend.c)
    target_include_directories(kova_ui_image_backend PUBLIC "${PROJECT_SOURCE_DIR}")
    set_target_properties(kova_ui_image_backend PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        POSITION_INDEPENDENT_CODE ON)
    if(NOT PkgConfig_FOUND)
        find_package(PkgConfig QUIET)
    endif()
    set(KOVA_UI_IMAGE_HAS_PNG OFF)
    if(PkgConfig_FOUND)
        pkg_check_modules(KOVA_IMG_SPNG QUIET IMPORTED_TARGET spng>=0.7)
        if(NOT KOVA_IMG_SPNG_FOUND)
            pkg_check_modules(KOVA_IMG_SPNG QUIET IMPORTED_TARGET libspng>=0.7)
        endif()
        if(KOVA_IMG_SPNG_FOUND)
            target_compile_definitions(kova_ui_image_backend PRIVATE KOVA_UI_IMG_HAS_SPNG=1)
            target_link_libraries(kova_ui_image_backend PRIVATE PkgConfig::KOVA_IMG_SPNG)
            list(APPEND KOVA_UI_IMAGE_BACKEND_LINK_LIBS ${KOVA_IMG_SPNG_LINK_LIBRARIES})
            set(KOVA_UI_IMAGE_HAS_PNG ON)
        endif()
    endif()
    if(NOT KOVA_UI_IMAGE_HAS_PNG AND TARGET PNG::PNG)
        target_compile_definitions(kova_ui_image_backend PRIVATE KOVA_UI_IMG_HAS_LIBPNG=1)
        target_link_libraries(kova_ui_image_backend PRIVATE PNG::PNG)
        list(APPEND KOVA_UI_IMAGE_BACKEND_LINK_LIBS "$<TARGET_FILE:PNG::PNG>")
        if(ZLIB_FOUND AND TARGET ZLIB::ZLIB)
            list(APPEND KOVA_UI_IMAGE_BACKEND_LINK_LIBS "$<TARGET_FILE:ZLIB::ZLIB>")
        endif()
        set(KOVA_UI_IMAGE_HAS_PNG ON)
    endif()
    if(PkgConfig_FOUND)
        pkg_check_modules(KOVA_IMG_TURBOJPEG QUIET IMPORTED_TARGET libturbojpeg)
        if(KOVA_IMG_TURBOJPEG_FOUND)
            target_compile_definitions(kova_ui_image_backend PRIVATE KOVA_UI_IMG_HAS_TURBOJPEG=1)
            target_link_libraries(kova_ui_image_backend PRIVATE PkgConfig::KOVA_IMG_TURBOJPEG)
            list(APPEND KOVA_UI_IMAGE_BACKEND_LINK_LIBS ${KOVA_IMG_TURBOJPEG_LINK_LIBRARIES})
        endif()
        if(KOVA_UI_ENABLE_WEBP AND TARGET PkgConfig::KOVA_WEBP)
            target_compile_definitions(kova_ui_image_backend PRIVATE KOVA_UI_IMG_HAS_WEBP=1)
            target_link_libraries(kova_ui_image_backend PRIVATE PkgConfig::KOVA_WEBP)
            list(APPEND KOVA_UI_IMAGE_BACKEND_LINK_LIBS ${KOVA_WEBP_LINK_LIBRARIES})
        endif()
        pkg_check_modules(KOVA_IMG_DAV1D QUIET IMPORTED_TARGET dav1d)
        if(KOVA_IMG_DAV1D_FOUND)
            target_compile_definitions(kova_ui_image_backend PRIVATE KOVA_UI_IMG_HAS_DAV1D=1)
            target_link_libraries(kova_ui_image_backend PRIVATE PkgConfig::KOVA_IMG_DAV1D)
            list(APPEND KOVA_UI_IMAGE_BACKEND_LINK_LIBS ${KOVA_IMG_DAV1D_LINK_LIBRARIES})
        endif()
    endif()
    if(UNIX)
        target_link_libraries(kova_ui_image_backend PRIVATE m)
    endif()
endif()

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
install(DIRECTORY web/runtime/ DESTINATION web/runtime FILES_MATCHING PATTERN "*.mjs" PATTERN "kova-ui-pal.c")
install(DIRECTORY x/ui x/infra x/view_backend x/app DESTINATION x)
install(FILES
    x/pal/effects.kova
    x/pal/host_abi.kova
    x/pal/sys.kova
    x/pal/web_pal.kova
    DESTINATION x/pal)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
