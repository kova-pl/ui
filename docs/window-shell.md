# Desktop window shell v1

Use [x.ui.window_shell](../x/ui/window_shell.kova) and the [C header](../include/kova/pal/kova_window_shell.h).
The [Kova smoke app](../tests/pure_kova/test_window_shell.kova) shows the complete create, present, pump and destroy sequence.
Keep all calls on the UI thread. On Apple this must be the main thread.

## Phase B integration

Import the module in place of the app's window PAL and remove the app's shell implementation from its link.
The shell maintains one full-client canvas. Use sync_generic_chrome to update the
caption and appearance. Windows owns a framebuffer HWND directly. Client pixel size
follows WM_SIZE and WM_DPICHANGED. There is no retained scene on Windows, so
uses_kova_ui_host returns false and kova_win_host_scene_node_count returns zero.
macOS retains its host scene. Draw app controls in the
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

## Pointer and file events

Mouse buttons are left 0, right 1, middle 2, Back (WIN_MOUSE_X1) 3 and Forward
(WIN_MOUSE_X2) 4. Handle WIN_EV_MOUSE_LEAVE (12) even when no further move arrives.
Pass a WIN_CURSOR_ constant to set_cursor or kova_win_set_cursor. DEFAULT (0),
POINTER (1), TEXT (2), RESIZE_EW (3), RESIZE_NS (4), MOVE (5) and NOT_ALLOWED (6)
select system cursors. Windows keeps non-client resize and caption cursors native.

Use [HoverController](../x/ui/kit/hover_state.kova) with a monotonic millisecond clock.
Call on_mouse_move(id, x, y, cursor, text, now_ms) with logical coordinates and a
negative id for empty space. Call on_mouse_down(), on_mouse_up(now_ms) and
on_mouse_leave() on the corresponding events. Apply active_cursor after input.
Schedule tick(now_ms) at hover_start_ms + 450 even when the event queue is idle.
Repaint on a visibility change. Call paint_tooltip(mut painter, viewport, shaper, dark)
last. The controller measures shaped runs, flips above the pointer at the bottom
edge and clips long text inside the viewport.

Windows file APIs take absolute UTF-8 paths separated by NUL, with an optional
final NUL. Avoid empty entries. The Kova helpers accept one length-delimited String.

* begin_file_drag / kova_win_begin_file_drag runs the OLE modal loop on the UI
  thread after the left-button drag threshold. Keep the window alive until return.
  CF_HDROP offers copy and optionally move. False covers cancellation and errors.
  Refresh the source on return. Never delete files based on the boolean result.
* clipboard_set_files / kova_win_clipboard_set_files replaces the clipboard with
  CF_HDROP and Preferred DropEffect (copy or cut). No files are moved by this call.
* clipboard_get_files returns Option[ClipboardFiles] with paths and is_cut.
  kova_win_clipboard_get_files(NULL, 0, &cut) queries the byte count including
  one NUL per path. If capacity is insufficient it returns the required size and
  writes no bytes. Zero means no available list. macOS and Linux return unavailable
  for these three operations.

## Native linkage

* **Windows** links the static kova_window_shell.lib and libkova_pal_sys.a from
  build/window/sdk/lib. The exported CMake target is KovaUI::kova_window_shell.
  The shell uses user32.lib, gdi32.lib, d2d1.lib, d3d11.lib, dcomp.lib, dwmapi.lib,
  imm32.lib, shell32.lib, ole32.lib and uuid.lib. The sys PAL adds ws2_32.lib.
  MSVC-compatible builds embed the linker directives and use the static CRT.
  The Kova application supplies its normal runtime and Windows defaults.
  No shell DLL, scene object, render tape backend or additional Kova runtime
  belongs on the shell link line. Link a renderer separately for tape replay.
  The full KovaUI::Desktop target includes the retained scene host. The
  win32_host_contract DLL is exclusively for tests of that separate host.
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
cmake -S . -B build/window-p2 -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -G Ninja -DCMAKE_BUILD_TYPE=Release -DKOVA_SDK_DIR=%KOVA_SDK_DIR% -DKOVA_UI_KOVA_BIN=%KOVA_SDK_DIR%/bin/kova.exe -DKOVA_UI_ENABLE_WEBP=OFF -DKOVA_UI_ENABLE_TAFFY=OFF -DKOVA_UI_ENABLE_SVG=OFF -DKOVA_UI_ENABLE_I18N_NATIVE=OFF -DKOVA_UI_ENABLE_IMAGE_CODECS=OFF -DBUILD_TESTING=ON -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
cmake --build build/window-p2 -j 6
ctest --test-dir build/window-p2 --output-on-failure -R "kova_window_shell"
cmake --install build/window-p2 --component DesktopSDK --prefix build/window/sdk
dumpbin /symbols build\window\sdk\lib\kova_window_shell.lib > build\window-p2\symbols.txt
kova build tests/pure_kova/test_window_shell.kova --release --link-lib=build/window/sdk/lib/kova_window_shell.lib --link-lib=build/window/sdk/lib/libkova_pal_sys.a -o build/window-p2/shell-smoke.exe
dumpbin /dependents build\window-p2\shell-smoke.exe
mkdir build\window-p2\standalone
copy /y build\window-p2\shell-smoke.exe build\window-p2\standalone\
setlocal
cd build\window-p2\standalone
set "PATH=%SystemRoot%\System32;%SystemRoot%"
dir /b
where kova_window_shell.dll
shell-smoke.exe
endlocal
```

The standalone folder should contain only the executable. The where command
should find nothing. Inspect external kova_ symbols for the public kova_win_
functions and the three C PAL calls for PNG, file write and free. The native
test saves shell-frame.png and shell-hwnd.png after partial presentation.
The clipboard test uses a private window station to preserve user data.
