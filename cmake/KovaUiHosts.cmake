# Native platform host targets for kova-pl/ui (thin platform shells over kova_ui + kova_ui_host_core)

add_library(kova_ui_host_core STATIC "${PROJECT_SOURCE_DIR}/src/ui_host/host_scene_core.cpp")
add_library(kova::ui_host_core ALIAS kova_ui_host_core)
target_link_libraries(kova_ui_host_core PUBLIC kova_ui)

add_library(kova_ui_host_android STATIC
    "${PROJECT_SOURCE_DIR}/src/ui_host/android/android_host.cpp"
    "${PROJECT_SOURCE_DIR}/src/ui_host/android/android_agent.cpp")
add_library(kova::ui_host_android ALIAS kova_ui_host_android)
target_link_libraries(kova_ui_host_android PUBLIC kova_ui kova_ui_host_core)

add_library(kova_ui_host_gtk4 STATIC
    "${PROJECT_SOURCE_DIR}/src/ui_host/gtk4/gtk4_host.cpp"
    "${PROJECT_SOURCE_DIR}/src/ui_host/gtk4/gtk4_agent_bridge.cpp"
    "${PROJECT_SOURCE_DIR}/src/ui_host/gtk4/gtk4_portal.cpp"
    "${PROJECT_SOURCE_DIR}/src/ui_host/gtk4/gtk4_dev_host.cpp")
add_library(kova::ui_host_gtk4 ALIAS kova_ui_host_gtk4)
target_link_libraries(kova_ui_host_gtk4 PUBLIC kova_ui kova_ui_host_core kova_dev)
if(KOVA_UI_ENABLE_GTK4)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(KOVA_GTK4 REQUIRED IMPORTED_TARGET gtk4 pangocairo>=1.50 gio-2.0)
    target_sources(kova_ui PRIVATE "${PROJECT_SOURCE_DIR}/src/ui/prepared_text_pango.cpp")
    target_compile_definitions(kova_ui PRIVATE KOVA_HAVE_GTK4=1)
    target_link_libraries(kova_ui PRIVATE PkgConfig::KOVA_GTK4)
    target_link_libraries(kova_ui_host_gtk4 PUBLIC PkgConfig::KOVA_GTK4)
    target_compile_definitions(kova_ui_host_gtk4 PUBLIC KOVA_HAVE_GTK4=1)
endif()

add_library(kova_ui_host_win32 STATIC "${PROJECT_SOURCE_DIR}/src/ui_host/win32/win32_host.cpp")
add_library(kova::ui_host_win32 ALIAS kova_ui_host_win32)
target_link_libraries(kova_ui_host_win32 PUBLIC kova_ui kova_ui_host_core)
if(WIN32)
    target_sources(kova_ui PRIVATE "${PROJECT_SOURCE_DIR}/src/ui/prepared_text_dwrite.cpp")
    target_link_libraries(kova_ui PRIVATE dwrite)
    target_sources(kova_ui_host_win32 PRIVATE "${PROJECT_SOURCE_DIR}/src/ui_host/win32/win32_accessibility.cpp")
    target_link_libraries(kova_ui_host_win32 PRIVATE
        d2d1 dwrite d3d11 dxgi dcomp dwmapi ole32 oleaut32 imm32 uiautomationcore)
endif()

if(APPLE)
    target_sources(kova_ui PRIVATE "${PROJECT_SOURCE_DIR}/src/ui/prepared_text_coretext.mm")
    set_source_files_properties("${PROJECT_SOURCE_DIR}/src/ui/prepared_text_coretext.mm" PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(kova_ui PRIVATE "-framework Foundation" "-framework CoreText")

    add_library(kova_ui_host_macos STATIC
        "${PROJECT_SOURCE_DIR}/src/ui_host/macos/macos_host.mm"
        "${PROJECT_SOURCE_DIR}/src/ui_host/macos/macos_dev_host.mm")
    add_library(kova::ui_host_macos ALIAS kova_ui_host_macos)
    target_compile_options(kova_ui_host_macos PRIVATE -fobjc-arc)
    target_link_libraries(kova_ui_host_macos PUBLIC kova_ui kova_dev
        PRIVATE kova_apple_common "-framework Cocoa" "-framework QuartzCore" "-framework CoreText" "-framework CoreGraphics" "-framework IOSurface")
    kova_add_apple_public_api_gate(kova_ui_host_macos macosx)
endif()

add_library(kova_ui_host_gpui STATIC "${PROJECT_SOURCE_DIR}/src/ui_host/gpui/gpui_embed.cpp")
add_library(kova::ui_host_gpui ALIAS kova_ui_host_gpui)
target_link_libraries(kova_ui_host_gpui PUBLIC kova_ui kova_ui_host_core PRIVATE Threads::Threads)
