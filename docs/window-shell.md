# Desktop window shell v1

Use [x.ui.window_shell](../x/ui/window_shell.kova) and the [C header](../include/kova/pal/kova_window_shell.h).
The [Kova smoke app](../tests/pure_kova/test_window_shell.kova) shows the complete create, present, pump and destroy sequence.
Keep all calls on the UI thread. On Apple this must be the main thread.

## Phase B integration

Import the module in place of the app's window PAL and remove the app's shell implementation from its link.
The shell maintains one full-client canvas. Use sync_generic_chrome to update its
logical size, accessible name, caption and appearance. Draw app controls in the
framebuffer and handle their input in the application.
Windows maps F1 through F12 to WIN_VKEY_F1 through WIN_VKEY_F12 (0x110010–0x11001b).

The typed helpers are supported, uses_kova_ui_host, create, set_title, destroy, wait_events,
poll_event, poll_resize, sync_generic_chrome, win_clipboard_copy, win_clipboard_paste and win_save_png.
A zero window handle means creation failed. Pump with wait_events and drain poll_event until
WIN_EV_NONE. poll_resize returns an independent Option[WindowSize], including the initial size.
Treat TEXT as committed text and KEYDOWN as a shortcut/navigation signal to avoid duplicate input.
The IME cursor is a byte offset. WinEventC has a 96-byte UTF-8 field. Longer commits are split
and preedit is bounded. The mouse origin is top left, with left button 0 and right button 1.

The raw functions are public Kova externs with the exact C names below. Handles, pointers
and byte lengths use usize. Input buffers must remain valid through the call.

```text
kova_win_supported                 kova_win_uses_kova_ui_host
kova_win_create                    kova_win_destroy
kova_win_set_title                 kova_win_wait_events
kova_win_poll_event                kova_win_poll_resize
kova_win_sync_generic_chrome              kova_win_host_scene_node_count
kova_win_present_rgba              kova_win_present_rgba_dirty
kova_win_present_subrect_dirty     kova_win_rgba_to_bgra_rows
kova_win_set_ime_caret_rect        kova_win_save_png_rgba
kova_win_clipboard_copy            kova_win_clipboard_paste
kova_win_monotonic_ms              kova_win_monotonic_ns
kova_win_sleep_ms                  kova_win_wake
kova_win_set_appearance            kova_win_set_backdrop
kova_win_poll_dropped_file
```

Use tightly packed RGBA8, physical pixels and source-relative half-open dirty rows.
A subrect is the source viewport, presented at the canvas origin. Supply the full source
buffer even on partial updates. New surfaces need a full copy. An empty dirty intersection
requests a full refresh. Use opaque pixels for consistent GDI and IOSurface results.
Clipboard paste with a null destination returns the UTF-8 size. The second call copies
at most capacity bytes without adding a terminator.

## Native linkage

Build the framework once. CMake consumers can use KovaUI::Desktop from KovaDesktop.
The common source is src/ui_host/window_shell.cpp. The existing kova_ui archive supplies
src/pal/sys_pal.c, the renderer and the Kova scene, Unicode and text objects.
Static consumers also need the SDK runtime archives selected by cmake/KovaRuntimeLibraries.cmake.
The system lists below assume optional codecs, GTK and Rust backends disabled.

* **Windows Kova apps** link kova_window_shell.lib (import library) and libkova_pal_sys.a
  for x.pal.sys. Ship kova_window_shell.dll next to the executable. Omit the separate sys
  archive if the app already links sys_pal.c. The DLL isolates private Kova scene symbols
  from application code. The DLL and app exchange plain C records and borrowed buffers.
* **Windows static C++** links kova_ui_host_win32.lib and kova_ui.lib. The host uses
  src/ui_host/win32/{window_shell_win32,win32_host,win32_accessibility}.cpp and
  src/ui_host/os_caps_win32.cpp. The DLL export list is src/ui_host/win32/window_shell.def.
  System libraries are comctl32, user32, gdi32, d2d1, dwrite, d3d11, d3dcompiler, dxgi,
  dcomp, dwmapi, ole32, oleaut32, shell32, imm32, uiautomationcore, windowscodecs,
  synchronization and ws2_32 plus the standard MSVC runtime and Windows default libraries.
* **macOS** uses src/ui_host/macos/{window_shell_macos,macos_host,os_caps_macos}.mm and
  src/ui_host/apple_common/apple_common.mm with ARC and C++20. Link libkova_ui_host_macos.a,
  libkova_apple_common.a, libkova_ui.a, libc++, libpng, libm, Cocoa, Foundation,
  QuartzCore, CoreText, CoreGraphics, ImageIO, Metal and IOSurface. Use -Wl,-no_fixup_chains.
* **Linux** provides a headless shell in libkova_ui_host_gtk4.a. The archive also contains
  src/ui_host/gtk4/{gtk4_host,gtk4_portal}.cpp. Link libkova_ui.a, libstdc++, pthread, dl,
  m, libpng and the pkg-config pangocairo dependencies. The window and clipboard operations
  are unavailable. Support queries return false. PNG, clocks, sleep and conversion work
  independently of a display. Enabling GTK does not enable an interactive shell.

Include zlib when detected by CMake and any enabled optional dependencies from the exported target.
The macOS bridge was adapted from the user-supplied terminal window_shell_macos.mm. Confirm
inbound licensing and human review before merge.

## Reproduce the Windows verification

Run in cmd.exe from D:\oss\kova-ui. The build uses clang-cl with the VS 2022 SDK and static CRT.
These commands keep the native output separate from any existing build cache.

```bat
set "KOVA_SDK_DIR=D:\oss\kova-sdk-nightly-202612242142\kova-v0.0.0-nightly.202612242142-windows-x86_64"
set "PATH=%KOVA_SDK_DIR%\bin;D:\oss\kova-toolchain-sdk\bin;%PATH%"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
kova build --release -Dnative=false > build/shell-kova.log 2>&1
cmake -S . -B build/window -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -G Ninja -DCMAKE_BUILD_TYPE=Release -DKOVA_SDK_DIR=%KOVA_SDK_DIR% -DKOVA_UI_KOVA_BIN=%KOVA_SDK_DIR%/bin/kova.exe -DKOVA_UI_ENABLE_WEBP=OFF -DKOVA_UI_ENABLE_TAFFY=OFF -DKOVA_UI_ENABLE_SVG=OFF -DKOVA_UI_ENABLE_I18N_NATIVE=OFF -DKOVA_UI_ENABLE_IMAGE_CODECS=OFF -DBUILD_TESTING=ON -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
cmake --build build/window --target kova_ime_a11y_host_contract_tests kova_window_shell kova_window_shell_tests kova_ui_host_win32 kova_pal_sys kova_pal_png_tests kova_ui_gpu_view_tests kova_ui_host_regression_tests -j 6 > build/window-build.log 2>&1
ctest --test-dir build/window --output-on-failure -R "kova_(ime_a11y_host_contract|ui_gpu_view|ui_host_regression|pal_png|desktop_sdk_contract|win32_host_contract|unified_input_ime|surface_partial_present|window_shell).*" > build/window-tests.log 2>&1
ctest --test-dir build/window -R "^kova_window_shell_tests$" --output-on-failure
kova build --release -Ddesktopsdk=true -Dnative=false -Dobjects=false -Dtools=false > build/window-sdk.log 2>&1
cmake --install build/window --component DesktopSDK --prefix build/window/sdk > build/window-install.log 2>&1
kova build tests/pure_kova/test_window_shell.kova --release --link-lib=build/window/sdk/lib/kova_window_shell.lib --link-lib=build/window/sdk/lib/libkova_pal_sys.a -o build/window/sdk/bin/shell-smoke.exe && build\window\sdk\bin\shell-smoke.exe
```

The portable Kova module installs under kova-out/desktop-sdk/x. Native libraries install
under build/window/sdk/lib and the Windows DLL under build/window/sdk/bin.
The native test writes shell-frame.png from the source and shell-hwnd.png from a Win32
client-area BitBlt after the second present. It reads clipboard size without changing content.

