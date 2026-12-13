# Desktop SDK v1

The [export manifest](../contracts/desktop-sdk-v1.json) defines the supported
consumer imports across the six minimal interface families (`App/Window`,
`KeyEvent/TextInput`, `Surface`, `Font`, `Transfer`, and `VirtualAX`) plus the
portable Workbench modules (`x.ui.workbench.dock_model`,
`x.ui.workbench.dock_area`, and `x.ui.workbench.window`). The standalone
[dual-pane log viewer & editor sample](../examples/desktop_sdk/main.kova)
composes a 10,000-row keyed `VirtualWorkbenchList` (mixed ASCII, Chinese,
combining accents, and Emoji with single-item badge patching and visible
`VirtualAX` projection), a scrollable `BoundedSurfacePresenter` surface with an
`Input` filter island inside a `PublicDockWorkspace` / `DockArea` split tree,
an instance-scoped `FontInstance` `14pt -> 16pt` switch, a slow-source
`AsyncClipboardService` snapshot read, host-vetoable tab close & re-mount, and
an ordered per-window event queue with `Resize` and `Wake` coalescing.

## Reproduce

Run from the UI checkout with Kova 0.5.0-breaking (`c553379`) on `PATH`.

```sh
python3 scripts/test_desktop_sdk.py
kova build --release -Ddesktopsdk=true
python3 scripts/test_desktop_sdk.py --installed kova-out/desktop-sdk
kova run tests/pure_kova/test_public_workbench_sdk.kova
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
| App / Window | `x.app.scope`: `AppScopes`, `ScopeId`, `ScopeKind`, `ScopePhase`, `ScopeSnapshot`, `WorkTicket`; `x.ui.desktop`: `Backend`, `Capability`, `Availability`, `WindowError`, `WindowEvent`, `WindowEventKind`, `HostReport`, `negotiate`, `DesktopWindow`; `x.ui.workbench.{dock_model,dock_area}`: `PublicDockWorkspace`, `DockArea`, `DockGroup`, `DockCloseIntent`, `DockCloseDecision` | `InvalidReport` on backend/capability contradiction; `Unavailable` on missing display/provider; `DeviceLost` on GPU/display reset; `StaleGeneration` on old window callbacks; `Inactive` after `close()`; `Pending` / `Busy` defers `detach()`. Dock content lifecycle is decoupled from layout slots (`VetoKeepOpen` vs `AllowDetachLayout`). | GTK4 (`KOV-1573`), Win32 (`KOV-1572`), AppKit (`KOV-1576`) |
| KeyEvent / TextInput | `x.ui`: `KeyEvent`, `LogicalKey`, `PhysicalKey`, `ModMask`, `KeyAction`, `CompositionEvent`, `PointerEvent`, `WheelEvent`, `Input`, `InputProps`; `x.ui.hybrid_input`: `UnifiedInputSession`; `DesktopWindow.subscribe_key` | `close()` fences subscribed key callbacks and queued `WindowEvent` items immediately. Late input callbacks after `close()` are ignored; focus loss cancels active IME preedit and releases pointer capture. | Unified HID/logical/IME/capture contract (`KOV-1577`) |
| Surface | `x.ui.hybrid`: `BoundedSurfacePresenter`, `DamageRectPx`, `ScrollBlitDesc`, `FrameReceipt`, `FramePresentStatus`, `SurfaceBackendCaps`, `HybridComponent`, `Placement`, `SurfacePath`, `HostCapabilities`, `Extent`, `Revisions`, `Invalidation`, `changes`; `x.ui.hybrid_shapes`: `RectComponent`, `Fill` | `InvalidSize`, `UnsupportedComposition`, `Inactive`, `PaintFailed`, `InvalidDamageRect`, `BackpressureDropped`. Partial damage upload and O(1) ring scroll execute with zero readbacks; hold `WorkTicket` through final presentation receipt. | Partial damage, ring scroll & frame receipts (`KOV-1574`) |
| Font | `x.ui`: `FontSpec`, `FontInstance`, `FontGridMetrics`, `FontCacheKey`, `FontMetricsInvalidation`, `FontToken`, `Style.font`, `create_grapheme_stream`, `segment_graphemes`, `inspect_grapheme`, `query_unicode_version`; `Capability.FontMetrics` | Gate measurement on `Capability.FontMetrics`. Instance-scoped `FontInstance.reconfigure` invalidates only its own cached metrics without mutating global Fontconfig or sibling surfaces; streaming UAX #29 handles arbitrary chunk splits. | Instance-scoped `FontSpec` & streaming UAX #29 (`KOV-1579`) |
| Transfer | `x.ui`: `AsyncClipboardService`, `AsyncClipboardRequest`, `ClipboardReadSpec`, `ClipboardSnapshot`, `ClipboardBackendMode`, `Transfer`, `TransferData`, `TransferError`, `ClipboardRead`, `ClipboardWrite`; `x.ui.desktop`: `DesktopServiceMatrix`, `ServiceSupportLevel`, `NotificationRequest`, `NotificationReceipt`, `query_desktop_service_matrix` | Single immutable snapshot per read with explicit `max_bytes` (`64 KiB` default), cancellation, `(owner, generation)` fencing (`StaleOwner`), and distinct `Empty`/`ExceedsLimit`/`Unavailable`/`PermissionDenied` errors; memory backend allowed only in `ExplicitMemoryTest`. | Async snapshot, byte limit, menu & notification (`KOV-1575`) |
| VirtualAX & VirtualList | `x.ui`: `VirtualAccessNode`, `VirtualAccessibilityProvider`, `AccessibilityBounds`, `AccessibilityState`, `Role`, `VirtualList`, `VirtualListProps`, `CanvasProps.virtual_accessibility`; `x.ui.workbench.window`: `VirtualWorkbenchList`, `VirtualRowItem`, `VirtualLayoutSnapshot`, `VirtualScrollbarMetrics`, `VirtualOverlayProjection`, `VirtualWorkbenchError` | Lays out only visible rows plus bounded overscan; single-item badge patches trigger zero full-tree rebuilds; scroll anchoring preserves visual position on prepend; `destroy_list()` immediately rejects late operations with `VirtualWorkbenchError.Destroyed`. | OS UIA / NSAccessibility / GtkAccessible adapters & public workbench (`KOV-1581`) |

## Existing Surface & Table Public-Export Audit (`KOV-1581`)

Per `KOV-1581`, `DiffSurface`, `MonoCodeSurface`, and `DataTable` were audited
for portable out-of-tree `desktop-sdk/` export without rewriting the editor
widgets in this slice:

1. **`x.ui.surfaces.diff_surface` (`DiffSurface`) & `x.ui.surfaces.mono_code_surface` (`MonoCodeSurface`)**:
   * **Blocker**: Both modules directly import private PAL allocators and C11 FFI
     render bridges (`import x.pal.sys.{kova_pal_calloc, kova_pal_free}` and
     `import x.infra.render.mono_grid_pal.{MonoGridRenderOut, ...}`), and their
     workbench wrappers (`x/ui/workbench/{diff_view,code_editor}.kova`) transitively
     import `x/ui/surfaces/types.kova` -> `x/ui/text_layout.kova` ->
     `x.infra.text.text_pal` (whose internal signatures are frozen by `KOV-1503`
     `tests/surfaces/test_surface_contracts.kova`).
   * **Minimal out-of-tree reproducer**:
     ```sh
     tmpdir=$(mktemp -d)
     cp -R kova-out/desktop-sdk/* "$tmpdir/"
     printf 'package main\nimport x.ui.surfaces.diff_surface.{DiffSurface}\nfn main() -> void {}\n' > "$tmpdir/repro_diff.kova"
     (cd "$tmpdir" && kova check repro_diff.kova)
     # Fails out-of-tree: `x/ui/surfaces/diff_surface.kova` is not in portable `desktop-sdk/` because linking requires native `kova_ui` PAL symbols (`kova_mono_grid_*`, `kova_pal_calloc`).
     ```
   * **Downstream guidance**: Portable model/SDK consumers compose self-drawn code
     or log panes via `x.ui.hybrid.BoundedSurfacePresenter` + `x.ui.FontInstance`
     + `x.ui.workbench.window.VirtualWorkbenchList` (as demonstrated in
     `examples/desktop_sdk/main.kova`); native CMake linkers requiring C11
     `MonoGrid` rasterization link `KovaUI::Desktop`.
2. **`x.ui.workbench.data_table` (`VirtualDataTable` / `DataTable`)**:
   * **Blocker**: `x/ui/workbench/data_table.kova` imports
     `x.ui.base.{TableColumn, TableRow}` (where `x/ui/base.kova` declares
     `package x.ui`) and `x.ui.behaviors.listbox.{VirtualDataSource}`, which in
     turn imports `x.pal.sys.{StringBuffer, sb_byte, sb_finish, sb_new}` (`extern`
     C PAL buffer helpers).
   * **Minimal out-of-tree reproducer**:
     ```sh
     tmpdir=$(mktemp -d)
     cp -R kova-out/desktop-sdk/* "$tmpdir/"
     printf 'package main\nimport x.ui.workbench.data_table.{VirtualDataTable}\nfn main() -> void {}\n' > "$tmpdir/repro_table.kova"
     (cd "$tmpdir" && kova check repro_table.kova)
     # Fails out-of-tree: `data_table.kova` depends on `x.ui.behaviors.listbox` -> `x.pal.sys.StringBuffer`.
     ```
   * **Downstream guidance**: Portable `desktop-sdk/` consumers use the exported
     pure-Kova windowing, sorting, selection, and keyed virtual list primitives in
     `x.ui.workbench.window` (`SortOrder`, `SortState`, `TableSelectionState`,
     `fixed_window`, `align_window_shift`, `VirtualWorkbenchList`).

## Downstream dependency manifest & rollback

* **Kova model consumers**: depend only on the installed `desktop-sdk/` directory (`contracts/desktop-sdk-v1.json` + 22 `.kova` package files and 3 license files).
* **Native link consumers**: depend on `KovaDesktopConfig.cmake` (`KovaUI::Desktop`), `KOVA_SDK_DIR`, and platform libraries declared in `contracts/desktop-sdk-v1.json` (`pangocairo>=1.50` + `gtk4` on Linux; `Cocoa`/`CoreText`/`QuartzCore`/`IOSurface` on macOS; `Direct2D`/`DirectWrite`/`DComp`/`IMM32` on Windows; optional `libwebp`).
* **Rollback**: `kova_ui_host_abi.h` SHA-256 remains frozen at `ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702`. Reverting this layer (`feat/kov-1581-public-dock-virtuallist-workbench`) to `feat/kov-1579-instance-font-unicode-stream` (`45d57a1`) or `main` (`d000561`) cleanly restores the pre-workbench export manifest without ABI breaks.
