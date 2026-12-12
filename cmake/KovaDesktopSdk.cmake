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
install(TARGETS ${_desktop_targets} ${_desktop_host} EXPORT KovaDesktopTargets
        ARCHIVE DESTINATION lib COMPONENT DesktopSDK)
install(EXPORT KovaDesktopTargets NAMESPACE KovaUI::
        DESTINATION lib/cmake/KovaDesktop COMPONENT DesktopSDK)
install(FILES include/kova/ffi/kova_ui_host_abi.h DESTINATION include/kova/ffi COMPONENT DesktopSDK)
configure_file(cmake/KovaDesktopConfig.cmake.in
               "${CMAKE_CURRENT_BINARY_DIR}/KovaDesktopConfig.cmake" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/KovaDesktopConfig.cmake" cmake/KovaRuntimeLibraries.cmake
        DESTINATION lib/cmake/KovaDesktop COMPONENT DesktopSDK)
