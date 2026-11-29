cmake_minimum_required(VERSION 3.20)
project(kovar-ui LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(KOVAR_UI_ENABLE_GTK4 "Enable native GTK 4 and Pango rendering" OFF)
if(NOT DEFINED KOVAR_UI_KOVAR_BIN)
    if(NOT "$ENV{KOVAR_BIN}" STREQUAL "")
        set(KOVAR_UI_KOVAR_BIN "$ENV{KOVAR_BIN}" CACHE FILEPATH "Path to an external kovar executable")
    else()
        find_program(KOVAR_UI_KOVAR_BIN NAMES kovar DOC "Path to an external kovar executable")
    endif()
endif()
if(KOVAR_UI_KOVAR_BIN)
    get_filename_component(KOVAR_UI_KOVAR_BIN "${KOVAR_UI_KOVAR_BIN}" ABSOLUTE)
endif()

include(CTest)
if(BUILD_TESTING)
    if(KOVAR_UI_KOVAR_BIN)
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
    add_library(kovar_apple_common STATIC src/ui_host/apple_common/apple_common.mm)
    target_include_directories(kovar_apple_common PUBLIC include)
    target_compile_features(kovar_apple_common PUBLIC cxx_std_20)
    target_compile_options(kovar_apple_common PRIVATE -fobjc-arc)
    target_link_libraries(kovar_apple_common PRIVATE
        "-framework Foundation" "-framework CoreText" "-framework CoreGraphics" "-framework ImageIO")

    function(kovar_add_apple_public_api_gate host sdk)
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
        set(command "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/inspect_public_api.py"
            --sdk "${sdk}" "$<TARGET_FILE:kovar_apple_common>" "$<TARGET_FILE:${host}>")
        add_custom_target(inspect-public-api COMMAND ${command}
            DEPENDS kovar_apple_common "${host}" VERBATIM)
        if(BUILD_TESTING)
            add_test(NAME inspect-public-api COMMAND ${command})
        endif()
    endfunction()
endif()

# The UIKit host consumes the MountBatch and agent schema headers. Desktop
# tools and their host ICU dependency are outside the iOS build.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    add_library(kovar_ui_host_ios STATIC src/ui_host/ios/ios_host.mm)
    target_compile_options(kovar_ui_host_ios PRIVATE -fobjc-arc)
    target_link_libraries(kovar_ui_host_ios PUBLIC kovar_apple_common
        PRIVATE "-framework UIKit" "-framework QuartzCore" "-framework IOSurface")
    if(CMAKE_OSX_SYSROOT MATCHES "[Ii][Pp]hone[Ss]imulator")
        kovar_add_apple_public_api_gate(kovar_ui_host_ios iphonesimulator)
    else()
        kovar_add_apple_public_api_gate(kovar_ui_host_ios iphoneos)
    endif()
    if(BUILD_TESTING)
        add_subdirectory(tests)
    endif()
    return()
endif()

find_package(Threads REQUIRED)

add_library(kovar_obs STATIC src/obs/agent_stream.cpp)
target_include_directories(kovar_obs PUBLIC include)
target_link_libraries(kovar_obs PRIVATE Threads::Threads)

# The CLI process runner and state migration use the upstream host runtime ABI.
add_library(kovar_ui_runtime STATIC
    src/runtime/kovar_rt.c
    src/runtime/rt_bytes.c
    src/runtime/rt_carrier.c
    src/runtime/rt_core.c
    src/runtime/rt_coro.c
    src/runtime/rt_debug.c
    src/runtime/rt_err_cold.c
    src/runtime/rt_io.c
    src/runtime/rt_mem_arena.c
    src/runtime/rt_mem_legacy.c
    src/runtime/rt_net_public.c
    src/runtime/rt_os_crypto.c
    src/runtime/rt_sched.c
    src/runtime/rt_stack.c
    src/runtime/rt_stackless.c
    src/runtime/rt_sync.c
    src/runtime/rt_types_core.c
    src/runtime/rt_wasm_debug.c
)
target_include_directories(kovar_ui_runtime PUBLIC include)
target_link_libraries(kovar_ui_runtime PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
    target_compile_definitions(kovar_ui_runtime PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(kovar_ui_runtime PRIVATE ws2_32)
    if(MSVC)
        target_compile_options(kovar_ui_runtime PRIVATE /utf-8 /experimental:c11atomics)
        target_compile_definitions(kovar_ui_runtime PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
endif()

# kovar consumes this archive directly, so bundle the signature verifier in it.
add_library(kovar_kview_rt STATIC
    src/runtime/rt_kview_vm.c
    src/runtime/rt_view_sandbox.c
    src/runtime/rt_ed25519.c
)
target_include_directories(kovar_kview_rt PUBLIC include)
set_target_properties(kovar_kview_rt PROPERTIES
    OUTPUT_NAME kovar_kview_rt PREFIX lib SUFFIX .a POSITION_INDEPENDENT_CODE ON)
if(UNIX)
    target_link_libraries(kovar_kview_rt PRIVATE m)
endif()

set(KOVAR_UI_RUNTIME_TARGET "" CACHE STRING "Override the target triple of the KView runtime archive")
if(KOVAR_UI_RUNTIME_TARGET)
    set(kovar_runtime_targets "${KOVAR_UI_RUNTIME_TARGET}")
elseif(CMAKE_C_COMPILER_TARGET)
    set(kovar_runtime_targets "${CMAKE_C_COMPILER_TARGET}")
else()
    if(APPLE AND CMAKE_OSX_ARCHITECTURES)
        set(kovar_runtime_archs ${CMAKE_OSX_ARCHITECTURES})
    elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID)
        set(kovar_runtime_archs "${CMAKE_C_COMPILER_ARCHITECTURE_ID}")
    else()
        set(kovar_runtime_archs "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(APPLE)
        set(kovar_runtime_platform apple-darwin)
    elseif(MINGW)
        set(kovar_runtime_platform pc-windows-gnu)
    elseif(WIN32)
        set(kovar_runtime_platform pc-windows-msvc)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(kovar_runtime_platform unknown-linux-gnu)
    else()
        string(TOLOWER "unknown-${CMAKE_SYSTEM_NAME}" kovar_runtime_platform)
    endif()
    foreach(arch IN LISTS kovar_runtime_archs)
        string(TOLOWER "${arch}" arch)
        if(arch MATCHES "^(amd64|x64)$")
            set(arch x86_64)
        elseif(arch STREQUAL "x86")
            set(arch i686)
        endif()
        list(APPEND kovar_runtime_targets "${arch}-${kovar_runtime_platform}")
    endforeach()
endif()
if(NOT kovar_runtime_targets)
    message(FATAL_ERROR "Cannot identify the KView runtime target. Set KOVAR_UI_RUNTIME_TARGET to its target triple.")
endif()
list(TRANSFORM kovar_runtime_targets REPLACE "^arm64-" "aarch64-")
list(REMOVE_DUPLICATES kovar_runtime_targets)
foreach(triple IN LISTS kovar_runtime_targets)
    if(NOT triple MATCHES "^[A-Za-z0-9][A-Za-z0-9_.-]*$" OR NOT triple MATCHES "-")
        message(FATAL_ERROR "Cannot identify the KView runtime target. Set KOVAR_UI_RUNTIME_TARGET to its target triple.")
    endif()
    install(TARGETS kovar_kview_rt ARCHIVE DESTINATION "lib/${triple}" COMPONENT KViewRuntime)
endforeach()

add_library(kovar_view_backend STATIC
    src/view_backend/agent_schema.cpp
    src/view_backend/view_hir.cpp
    src/view_backend/grid_style.cpp
    src/view_backend/wgsl.cpp
    src/view_backend/html_emitter.cpp
    src/view_backend/kview_wire.cpp
    src/view_backend/kview_verifier.cpp
)
target_include_directories(kovar_view_backend PUBLIC include)
target_compile_features(kovar_view_backend PUBLIC cxx_std_20)

add_library(kovar_dev STATIC
    src/dev/redbox_stream.cpp
    src/dev/fast_refresh.cpp
    src/dev/dev_daemon.cpp
)
target_link_libraries(kovar_dev PUBLIC kovar_view_backend kovar_obs
    PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(kovar_dev PRIVATE ws2_32)
endif()

# ICU supplies locale-independent Unicode normalization and word boundaries for agent search.
if(APPLE AND NOT ICU_ROOT)
    find_path(KOVAR_UI_ICU_ROOT NAMES include/unicode/utypes.h
        PATHS /opt/homebrew/opt/icu4c /usr/local/opt/icu4c NO_DEFAULT_PATH)
    if(KOVAR_UI_ICU_ROOT)
        set(ICU_ROOT "${KOVAR_UI_ICU_ROOT}")
    endif()
endif()
find_package(ICU REQUIRED COMPONENTS uc i18n)
find_package(PkgConfig REQUIRED)
pkg_check_modules(KOVAR_CANVAS REQUIRED IMPORTED_TARGET pangocairo>=1.44)
pkg_check_modules(KOVAR_WEBP REQUIRED IMPORTED_TARGET libwebp)
add_library(kovar_ui STATIC
    src/obs/mcp_bridge.cpp
    src/ui/agent_bridge.cpp
    src/ui/canvas.cpp
    src/ui/canvas_replay.cpp
    src/ui/command_registry.cpp
    src/ui/evidence.cpp
    src/ui/gpu_view.cpp
    src/ui/hatch.cpp
    src/ui/layout_pipeline.cpp
    src/ui/offscreen_canvas.cpp
    src/ui/prepared_text.cpp
    src/ui/shader_view.cpp
    src/ui/sim_window.cpp
    src/ui/virtual_accessibility.cpp)
target_link_libraries(kovar_ui PUBLIC kovar_view_backend
    PRIVATE kovar_obs ICU::uc ICU::i18n Threads::Threads PkgConfig::KOVAR_CANVAS PkgConfig::KOVAR_WEBP)
set_target_properties(kovar_ui PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(kovar_canvas SHARED src/ui/canvas_ffi.cpp)
target_link_libraries(kovar_canvas PRIVATE kovar_ui)
set_target_properties(kovar_canvas PROPERTIES CXX_VISIBILITY_PRESET hidden)
install(TARGETS kovar_canvas LIBRARY DESTINATION lib RUNTIME DESTINATION bin ARCHIVE DESTINATION lib)

add_library(kovar_ui_workbench STATIC src/ui/data_table.cpp src/ui/dock_area.cpp src/ui/code_editor.cpp src/ui/diff_view.cpp)
target_link_libraries(kovar_ui_workbench PUBLIC kovar_ui PRIVATE ICU::uc)

add_library(kovar_ui_host_android STATIC
    src/ui_host/android/android_host.cpp src/ui_host/android/android_agent.cpp)
target_link_libraries(kovar_ui_host_android PUBLIC kovar_ui)

add_library(kovar_ui_host_gtk4 STATIC
    src/ui_host/gtk4/gtk4_host.cpp
    src/ui_host/gtk4/gtk4_agent_bridge.cpp
    src/ui_host/gtk4/gtk4_portal.cpp)
target_link_libraries(kovar_ui_host_gtk4 PUBLIC kovar_ui)
if(KOVAR_UI_ENABLE_GTK4)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(KOVAR_GTK4 REQUIRED IMPORTED_TARGET gtk4 pangocairo>=1.50 gio-2.0)
    target_sources(kovar_ui PRIVATE src/ui/prepared_text_pango.cpp)
    target_compile_definitions(kovar_ui PRIVATE KOVAR_HAVE_GTK4=1)
    target_link_libraries(kovar_ui PRIVATE PkgConfig::KOVAR_GTK4)
    target_link_libraries(kovar_ui_host_gtk4 PUBLIC PkgConfig::KOVAR_GTK4)
    target_compile_definitions(kovar_ui_host_gtk4 PUBLIC KOVAR_HAVE_GTK4=1)
endif()

add_library(kovar_ui_host_win32 STATIC src/ui_host/win32/win32_host.cpp)
target_link_libraries(kovar_ui_host_win32 PUBLIC kovar_ui)
if(WIN32)
    target_sources(kovar_ui PRIVATE src/ui/prepared_text_dwrite.cpp)
    target_link_libraries(kovar_ui PRIVATE dwrite)
    target_sources(kovar_ui_host_win32 PRIVATE src/ui_host/win32/win32_accessibility.cpp)
    target_link_libraries(kovar_ui_host_win32 PRIVATE
        d2d1 dwrite d3d11 dxgi dcomp dwmapi ole32 oleaut32 imm32 uiautomationcore)
endif()

if(APPLE)
    target_sources(kovar_ui PRIVATE src/ui/prepared_text_coretext.mm)
    set_source_files_properties(src/ui/prepared_text_coretext.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(kovar_ui PRIVATE "-framework Foundation" "-framework CoreText")

    add_library(kovar_ui_host_macos STATIC src/ui_host/macos/macos_host.mm)
    target_compile_options(kovar_ui_host_macos PRIVATE -fobjc-arc)
    target_link_libraries(kovar_ui_host_macos PUBLIC kovar_ui
        PRIVATE kovar_apple_common "-framework Cocoa" "-framework QuartzCore" "-framework CoreText" "-framework IOSurface")
    kovar_add_apple_public_api_gate(kovar_ui_host_macos macosx)
endif()

add_library(kovar_ui_host_tui STATIC src/ui_host/tui/tui_host.cpp)
target_link_libraries(kovar_ui_host_tui PUBLIC kovar_ui PRIVATE ICU::uc ICU::i18n Threads::Threads)

add_library(kovar_ui_host_gpui STATIC src/ui_host/gpui/gpui_embed.cpp)
target_link_libraries(kovar_ui_host_gpui PUBLIC kovar_ui PRIVATE Threads::Threads)

add_executable(kovar_ui_sim src/ui/sim_main.cpp)
target_link_libraries(kovar_ui_sim PRIVATE kovar_ui)

add_subdirectory(conformance/runner)
add_subdirectory(tools/kovar_ui)
add_subdirectory(benchmarks)

install(FILES std/wasm/loader/kovar-ui-resume.mjs std/wasm/loader/kovar-ui-resume.src.mjs
    std/wasm/loader/kovar-ui-agent.mjs std/wasm/loader/kovar-ui-agent.src.mjs
    std/wasm/loader/kovar-ui-shader.mjs std/wasm/loader/kovar-ui-a11y.mjs
    std/wasm/loader/kovar-ui-hatch.c
    DESTINATION std/wasm/loader)
install(FILES std/ui/gpu_view.kova DESTINATION std/ui)
install(DIRECTORY x/ui DESTINATION x)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
