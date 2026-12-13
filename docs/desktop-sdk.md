# Desktop SDK v1 (`v1.1` Complete Portable Surfaces, Ergonomic Selection & 5-Platform VirtualAX)

The [export manifest](../contracts/desktop-sdk-v1.json) defines the supported
consumer imports across the six minimal interface families (`App/Window`,
`KeyEvent/TextInput`, `Surface`, `Font`, `Transfer`, and `VirtualAX`), the full
portable Workbench suite (`x.ui.workbench.{dock_model,dock_area,window,data_table,code_editor,diff_view,editor_state,diff_state}`),
and the self-drawn monospace code & diff surfaces (`x.ui.surfaces.{types,mono_code_surface,diff_surface}`).
The standalone [dual-pane log viewer & editor sample](../examples/desktop_sdk/main.kova)
composes a 10,000-row keyed `VirtualWorkbenchList`, portable `VirtualDataTable` /
`DataTable`, self-drawn `MonoCodeSurface` (with incremental row scroll-blit,
gutter-free selection highlights, and `jihuayu/text`-style 4px drag threshold +
500ms script-aware multi-click word/paragraph selection + clean copy),
Unified/Side-by-Side `DiffSurface` (with pane-clean copy extraction), a
`BoundedSurfacePresenter` surface inside a `PublicDockWorkspace` / `DockArea`
split tree, an instance-scoped `FontInstance` `14pt -> 16pt` switch, a slow-source
`AsyncClipboardService` snapshot read, on-demand `AccessibilityState.project_on_demand`
`VirtualAX` projection, and an ordered per-window event queue.

## Reproduce

Run from the UI checkout with Kova 0.5.0-breaking (`c553379`) on `PATH`.

```sh
python3 scripts/test_desktop_sdk.py
kova build --release -Ddesktopsdk=true
python3 scripts/test_desktop_sdk.py --installed kova-out/desktop-sdk
kova run tests/pure_kova/test_public_workbench_sdk.kova
kova run tests/pure_kova/test_sdk_surfaces_selection_vax.kova
```

The script verifies frozen Host ABI v1 (`kova_ui_host_abi.h`), rejects reverse
`x.terminal` dependencies and terminal domain leaks (`VtParser`, `SshSession`,
`PtyHandle`, `TerminalPane`), checks every install entry, and builds and runs
`main.kova` outside the checkout without relative paths or symlinks.

For native CMake package and link validation, set `KOVA_SDK_DIR` to the same
installed compiler SDK, build `kova-pl/ui`, and run `--cmake-build`:

```sh
kova build --release
python3 scripts/test_desktop_sdk.py --installed kova-out/desktop-sdk --cmake-build build
```

Downstream native targets call `find_package(KovaDesktop CONFIG REQUIRED)` and
link `KovaUI::Desktop`. Only the frozen v1 C header
`include/kova/ffi/kova_ui_host_abi.h` is installed—no private `x/infra`
symlinks, copied headers, or private `src/ui_host` sources are needed.

## Six-family public inventory & owner loop contract

All lifecycle transitions run on the owning UI loop. Workers receive only owned
payloads, `WorkTicket` values, and `(ScopeId, generation)` tokens.

| Family | Public packages & symbols | Errors, cancellation & destruction | Native platform bindings |
| --- | --- | --- | --- |
| App / Window | `x.app.scope`: `AppScopes`, `ScopeId`, `ScopeKind`, `ScopePhase`, `ScopeSnapshot`, `WorkTicket`; `x.ui`: `Button`, `Dialog`, `Menu`, `Popover`, `Select`, `Tabs`, `Tree`, `DataTable`; `x.ui.desktop`: `Backend`, `Capability`, `Availability`, `WindowError`, `WindowEvent`, `WindowEventKind`, `HostReport`, `negotiate`, `DesktopWindow`; `x.ui.workbench.{dock_model,dock_area,data_table}`: `PublicDockWorkspace`, `DockArea`, `DockGroup`, `VirtualDataTable` | `InvalidReport` on backend/capability contradiction; `Unavailable` on missing display/provider; `DeviceLost` on GPU/display reset; `StaleGeneration` on old window callbacks; `Inactive` after `close()`; `Pending` / `Busy` defers `detach()`. | GTK4 (`KOV-1573`), Win32 (`KOV-1572`), AppKit (`KOV-1576`) |
| KeyEvent / TextInput & Ergonomic Selection | `x.ui`: `KeyEvent`, `LogicalKey`, `PhysicalKey`, `ModMask`, `KeyAction`, `CompositionEvent`, `PointerEvent`, `WheelEvent`, `Input`, `InputProps`; `x.ui.behaviors.text_input`: `TextInputSurface`, `TextInputClient`, `TextSelection`; `x.ui.hybrid_input`: `UnifiedInputSession`; `x.ui.workbench.editor_state`: `PointerSelectionState`, `TextEditSession`, `CaretMoveCommand`, `EmptySelectionCopyPolicy`, `word_range_at`, `paragraph_range_at`, `detect_selection_language` | `4px * scale` pointer drag threshold prevents click micro-jitter; `500ms` / `4px * scale` multi-click selects script-homogeneous `Latin`/`Han`/`Kana`/`Hangul` words (`word_cursor_offset` trailing-edge fallback) and `\n\n` paragraphs or code lines; non-Shift directional collapse to `begin`/`end` vs Shift extension; sticky vertical goal column; IME empty-preedit preserves `pending_ime_commit_range`. | Unified HID/logical/IME/capture (`KOV-1577`) + `jihuayu/text` selection model |
| Surface (`Hybrid`, `MonoCodeSurface`, `DiffSurface`) | `x.ui.hybrid`: `BoundedSurfacePresenter`, `DamageRectPx`, `ScrollBlitDesc`, `FrameReceipt`, `FramePresentStatus`, `SurfaceBackendCaps`, `HybridComponent`; `x.ui.surfaces.types`: `SurfaceRect`, `BlockDecorationSlot`, `SurfaceThemeTokens`, `SurfaceSelectionRange`, `VirtualAxBadge`; `x.ui.surfaces.mono_code_surface`: `MonoCodeSurface`, `MonoCodeLine`, `MonoWordHighlight`; `x.ui.surfaces.diff_surface`: `DiffSurface`, `DiffSurfaceRow`, `DiffCopyPane`, `extract_diff_copy_text`; `x.ui.workbench.{code_editor,diff_view}`: `CodeEditorMonoSurface`, `DiffViewMonoSurface` | Zero `x.pal.sys` / C11 `mono_grid_pal` dependencies in portable SDK; deterministic `O(surviving + dirty)` row scroll-blit invariance; integer-row sibling `Overlay` `BlockDecorationSlot`s (zero inter-island nesting); gutter-free code copy & pane-clean Unified/Side-by-Side diff copy extraction. | Partial damage, ring scroll & portable `MonoGrid` surfaces (`KOV-1574` / v1.1) |
| Font | `x.ui`: `FontSpec`, `FontInstance`, `FontGridMetrics`, `FontCacheKey`, `FontMetricsInvalidation`, `FontToken`, `Style.font`, `create_grapheme_stream`, `segment_graphemes`, `inspect_grapheme`, `query_unicode_version`; `Capability.FontMetrics` | Gate measurement on `Capability.FontMetrics`. Instance-scoped `FontInstance.reconfigure` invalidates only its own cached metrics without mutating global Fontconfig or sibling surfaces; streaming UAX #29 handles arbitrary chunk splits. | Instance-scoped `FontSpec` & streaming UAX #29 (`KOV-1579`) |
| Transfer | `x.ui`: `AsyncClipboardService`, `AsyncClipboardRequest`, `ClipboardReadSpec`, `ClipboardSnapshot`, `ClipboardBackendMode`, `Transfer`, `TransferData`, `TransferError`, `ClipboardRead`, `ClipboardWrite`; `x.ui.desktop`: `DesktopServiceMatrix`, `ServiceSupportLevel`, `NotificationRequest`, `NotificationReceipt`, `query_desktop_service_matrix` | Single immutable snapshot per read with explicit `max_bytes` (`64 KiB` default), cancellation, `(owner, generation)` fencing (`StaleOwner`), and distinct `Empty`/`ExceedsLimit`/`Unavailable`/`PermissionDenied` errors; `EmptySelectionCopyPolicy.NoOp` never overwrites clipboard on empty prose selection. | Async snapshot, byte limit, menu & notification (`KOV-1575`) |
| VirtualAX (5-Platform On-Demand) & VirtualList | `x.ui`: `VirtualAccessNode`, `VirtualAccessibilityProvider`, `AccessibilityBounds`, `AccessibilityState`, `VAX_FLAG_CLICKABLE`, `VAX_FLAG_FOCUSED`, `VAX_FLAG_SELECTED`, `VAX_FLAG_DISABLED`, `encode_virtual_ax_flags`, `Role`, `VirtualList`, `CanvasProps.virtual_accessibility`; `x.ui.workbench.window`: `VirtualWorkbenchList` | `AccessibilityState.project_on_demand` runs with strictly zero provider invocations and zero allocations when assistive tech is inactive, and projects `<= 256` visible virtual items with focus/selection/disabled/heading traits when inspected. | Win32 UIA, macOS `NSAccessibility`, iOS `UIAccessibility`, Linux GTK4 `GtkAccessible`, Android JNI + `AccessibilityNodeProvider` |

## Layered Text Shaping Architecture (`KOV-1611`)

`x.ui.text_shaper` freezes the pluggable `TextShaper` / `ShapedRun` / `ShapedGlyphCluster`
contract so the core Desktop SDK remains 100% free of heavy shaping or BiDi libraries
(`ICU`, `HarfBuzz`, `Pango`, `CoreText`, `DirectWrite`):

* **Core Fast Path (`ScriptComplexity.FastPathLtr`)**: `classify_text_fast_path` runs in `O(N)`
  with zero allocations. Pure ASCII (`1` byte = `1` cell) and Latin/Cyrillic/Greek/CJK/Emoji
  (`segment_graphemes` UAX #29 + `FontInstance` tier metrics) stay entirely on the pure-Kova
  fast path with LTR midpoint hit-testing (`hit_test_shaped_runs_ltr`) and caret layout
  (`caret_x_in_shaped_runs`), incurring **zero** slow-path invocations.
* **Pluggable Complex-Script & BiDi Boundary (`ScriptComplexity.ComplexOrBidi`)**: When Arabic,
  Hebrew, Syriac, Indic/SEA contextual scripts, or explicit BiDi controls (`RLM`, `ALM`,
  `LRE..RLO`, `LRI..PDI`) are detected, `TextShaper` partitions any leading LTR prefix onto the
  fast path and routes only the complex span according to `ComplexScriptPolicy`:
  1. `CoreFastPathOnly` (default): degrades gracefully to UAX #29 cluster segmentation without
     crashing or splitting UTF-8 scalars, incrementing `degraded_complex_runs`.
  2. `HostNativeDylibFallback`: Option A — delegates only complex/BiDi spans to the Host OS
     native dynamic library shaper (`CoreText` / `DirectWrite` / `Pango+HarfBuzz`) via `SlowPathShaperFn`.
  3. `ExternalExtensionShaper`: Option B — delegates complex/BiDi spans to an optional standalone
     extension package implementing `SlowPathShaperFn`.

## Downstream dependency manifest & rollback

* **Kova model consumers**: depend only on the installed `desktop-sdk/` directory (`contracts/desktop-sdk-v1.json` + 38 `.kova` package files and 3 license files = 42 install entries).
* **Native link consumers**: depend on `KovaDesktopConfig.cmake` (`KovaUI::Desktop`), `KOVA_SDK_DIR`, and platform libraries declared in `contracts/desktop-sdk-v1.json` (`pangocairo>=1.50` + `gtk4` on Linux; `Cocoa`/`CoreText`/`QuartzCore`/`IOSurface` on macOS; `Direct2D`/`DirectWrite`/`DComp`/`IMM32` on Windows; optional `libwebp`).
* **Rollback**: `kova_ui_host_abi.h` SHA-256 remains frozen at `ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702`. Reverting `feat/desktop-sdk-v1-1-surfaces-vax-selection` to `feat/kov-1581-public-dock-virtuallist-workbench` (`d93d58f`) cleanly restores the v1.0 baseline without ABI breaks.
