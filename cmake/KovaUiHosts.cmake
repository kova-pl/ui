# Native platform host targets for kova-pl/ui (thin platform shells over kova_ui Pure-Kova scene_core)

add_library(kova_ui_host_core INTERFACE)
target_link_libraries(kova_ui_host_core INTERFACE kova_ui)
add_library(kova::ui_host_core ALIAS kova_ui_host_core)

add_library(kova_ui_host_android STATIC
    "${PROJECT_SOURCE_DIR}/src/ui_host/android/android_host.cpp")
add_library(kova::ui_host_android ALIAS kova_ui_host_android)
target_link_libraries(kova_ui_host_android PUBLIC kova_ui kova_ui_host_core)

add_library(kova_ui_host_gtk4 STATIC
    "${PROJECT_SOURCE_DIR}/src/ui_host/gtk4/gtk4_host.cpp"
    "${PROJECT_SOURCE_DIR}/src/ui_host/gtk4/gtk4_portal.cpp")
add_library(kova::ui_host_gtk4 ALIAS kova_ui_host_gtk4)
target_link_libraries(kova_ui_host_gtk4 PUBLIC kova_ui kova_ui_host_core)
if(KOVA_UI_ENABLE_GTK4)
    target_sources(kova_ui_host_gtk4 PRIVATE "${PROJECT_SOURCE_DIR}/src/ui_host/os_caps_gtk4.cpp")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(KOVA_GTK4 REQUIRED IMPORTED_TARGET gtk4 pangocairo>=1.50 gio-2.0)
    target_compile_definitions(kova_ui PRIVATE KOVA_HAVE_GTK4=1)
    target_link_libraries(kova_ui PRIVATE PkgConfig::KOVA_GTK4)
    target_link_libraries(kova_ui_host_gtk4 PUBLIC PkgConfig::KOVA_GTK4)
    target_compile_definitions(kova_ui_host_gtk4 PUBLIC KOVA_HAVE_GTK4=1)
endif()

add_library(kova_ui_host_win32 STATIC "${PROJECT_SOURCE_DIR}/src/ui_host/win32/win32_host.cpp")
add_library(kova::ui_host_win32 ALIAS kova_ui_host_win32)
target_link_libraries(kova_ui_host_win32 PUBLIC kova_ui kova_ui_host_core)
if(WIN32)
    target_link_libraries(kova_ui PRIVATE dwrite)
    target_sources(kova_ui_host_win32 PRIVATE
        "${PROJECT_SOURCE_DIR}/src/ui_host/os_caps_win32.cpp"
        "${PROJECT_SOURCE_DIR}/src/ui_host/win32/win32_accessibility.cpp")
    target_link_libraries(kova_ui_host_win32 PRIVATE
        comctl32 d2d1 dwrite d3d11 dxgi dcomp dwmapi ole32 oleaut32 shell32 imm32 uiautomationcore)
endif()

if(APPLE)
    target_link_libraries(kova_ui PRIVATE "-framework Foundation" "-framework CoreText")

    add_library(kova_ui_host_macos STATIC
        "${PROJECT_SOURCE_DIR}/src/ui_host/macos/os_caps_macos.mm"
        "${PROJECT_SOURCE_DIR}/src/ui_host/macos/macos_host.mm")
    add_library(kova::ui_host_macos ALIAS kova_ui_host_macos)
    target_compile_options(kova_ui_host_macos PRIVATE -fobjc-arc)
    target_link_libraries(kova_ui_host_macos PUBLIC kova_ui
        PRIVATE kova_apple_common "-framework Cocoa" "-framework QuartzCore" "-framework CoreText" "-framework CoreGraphics" "-framework IOSurface")
    kova_add_apple_public_api_gate(kova_ui_host_macos macosx)
endif()

# Keep the C shell in the exported platform archive (KovaUI::Desktop).
if(WIN32)
    target_sources(kova_ui_host_win32 PRIVATE src/ui_host/window_shell.cpp
        src/ui_host/win32/window_shell_win32.cpp)
    # Isolate private scene_core Kova symbols from downstream Kova executables.
    add_library(kova_window_shell SHARED src/ui_host/win32/window_shell.def)
    set_target_properties(kova_window_shell PROPERTIES LINKER_LANGUAGE CXX)
    target_link_libraries(kova_window_shell PRIVATE kova_ui_host_win32)
    install(TARGETS kova_window_shell RUNTIME DESTINATION bin COMPONENT DesktopSDK
        ARCHIVE DESTINATION lib COMPONENT DesktopSDK)
elseif(APPLE)
    target_sources(kova_ui_host_macos PRIVATE src/ui_host/window_shell.cpp
        src/ui_host/macos/window_shell_macos.mm)
elseif(UNIX AND NOT ANDROID)
    target_sources(kova_ui_host_gtk4 PRIVATE src/ui_host/window_shell.cpp)
endif()
