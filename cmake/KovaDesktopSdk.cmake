# A single downstream target includes the platform shell and its link closure.
set(_desktop_targets kova_ui kova_ui_host_core)
if(APPLE)
    set(_desktop_host kova_ui_host_macos)
    list(APPEND _desktop_targets kova_apple_common)
elseif(WIN32)
    set(_desktop_host kova_ui_host_win32)
elseif(UNIX AND NOT ANDROID)
    set(_desktop_host kova_ui_host_gtk4)
else()
    return()
endif()
set_target_properties(${_desktop_host} PROPERTIES EXPORT_NAME Desktop)
# KovaUiHosts already installs the Windows DLL and import library. Pull the
# renderer from kova_ui into that DLL so Kova consumers need no C++ link step.
if(TARGET kova_window_shell)
    if(MSVC)
        target_link_options(kova_window_shell PRIVATE /EXPORT:kova_pal_render_tape_replay_rgba)
    elseif(WIN32)
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/desktop_replay.def"
             "EXPORTS\n    kova_pal_render_tape_replay_rgba\n")
        target_sources(kova_window_shell PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/desktop_replay.def")
    endif()
    install(TARGETS kova_window_shell EXPORT KovaDesktopTargets
            ARCHIVE DESTINATION lib COMPONENT DesktopSDK
            LIBRARY DESTINATION lib COMPONENT DesktopSDK
            RUNTIME DESTINATION bin COMPONENT DesktopSDK)
endif()

# The standalone sys target uses a source-tree include directory. Export a
# relocatable include path alongside its archive.
set_property(TARGET kova_pal_sys PROPERTY INTERFACE_INCLUDE_DIRECTORIES
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:include>")
list(APPEND _desktop_targets kova_pal_sys)
foreach(_pal IN ITEMS render_pal text_pal kova_render_pal kova_text_pal kova_pal_render kova_pal_text)
    if(TARGET ${_pal})
        get_target_property(_kind ${_pal} TYPE)
        get_target_property(_alias ${_pal} ALIASED_TARGET)
        if(_kind STREQUAL "STATIC_LIBRARY" AND NOT _alias)
            list(APPEND _desktop_targets ${_pal})
        endif()
    endif()
endforeach()
install(FILES x/ui/desktop_app.kova x/ui/window_shell.kova DESTINATION x/ui COMPONENT DesktopSDK)
install(FILES x/infra/render/tape.kova x/infra/render/tape_pal.kova x/infra/render/frame_arena.kova
        DESTINATION x/infra/render COMPONENT DesktopSDK)
install(FILES x/pal/sys.kova x/pal/web_pal.kova x/pal/web_gpu_offscreen.kova x/pal/effects.kova
        DESTINATION x/pal COMPONENT DesktopSDK)
install(DIRECTORY include/kova DESTINATION include COMPONENT DesktopSDK)
install(TARGETS ${_desktop_targets} ${_desktop_host} EXPORT KovaDesktopTargets
        ARCHIVE DESTINATION lib COMPONENT DesktopSDK)
install(EXPORT KovaDesktopTargets NAMESPACE KovaUI::
        DESTINATION lib/cmake/KovaDesktop COMPONENT DesktopSDK)
configure_file(cmake/KovaDesktopConfig.cmake.in
               "${CMAKE_CURRENT_BINARY_DIR}/KovaDesktopConfig.cmake" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/KovaDesktopConfig.cmake" cmake/KovaRuntimeLibraries.cmake
        DESTINATION lib/cmake/KovaDesktop COMPONENT DesktopSDK)
