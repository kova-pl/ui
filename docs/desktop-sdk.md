# Desktop SDK v1

The [export manifest](../contracts/desktop-sdk-v1.json) defines the supported
consumer imports across the six minimal interface families (`App/Window`,
`KeyEvent/TextInput`, `Surface`, `Font`, `Transfer`, and `VirtualAX`). The
[sample](../examples/desktop_sdk/main.kova) composes an `Input` island, 32
painted cells, a `FontToken.Mono` style, a `TransferData` envelope, a
`VirtualAccessNode` provider, and an ordered per-window event queue with
`Resize` and `Wake` coalescing, then drains and recreates the window on the
same `AppScopes` and `ReactiveGraph`.

## Reproduce

Run from the UI checkout with Kova 0.5.0-breaking (`c553379`) on `PATH`.

```sh
python3 scripts/test_desktop_sdk.py
kova build --release -Ddesktopsdk=true
python3 scripts/test_desktop_sdk.py --installed kova-out/desktop-sdk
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
| App / Window | `x.app.scope`: `AppScopes`, `ScopeId`, `ScopeKind`, `ScopePhase`, `ScopeSnapshot`, `WorkTicket`; `x.ui.desktop`: `Backend`, `Capability`, `Availability`, `WindowError`, `WindowEvent`, `WindowEventKind`, `HostReport`, `negotiate`, `DesktopWindow` | `InvalidReport` on backend/capability contradiction; `Unavailable` on missing display/provider; `DeviceLost` on GPU/display reset; `StaleGeneration` on old window callbacks; `Inactive` after `close()`; `Pending` / `Busy` defers `detach()`. Adjacent `Resize` events coalesce in place without dropping `Focus`, `Blur`, `Key`, `TextInput`, or `CloseRequested`. | GTK4 (`KOV-1573`), Win32 (`KOV-1572`), AppKit (`KOV-1576`) |
| KeyEvent / TextInput | `x.ui`: `KeyEvent`, `LogicalKey`, `PhysicalKey`, `ModMask`, `PointerEvent`, `WheelEvent`, `Input`, `InputProps`; `DesktopWindow.subscribe_key` | `close()` fences subscribed key callbacks and queued `WindowEvent` items immediately. Late input callbacks after `close()` are ignored; focus loss cancels active IME preedit. | Unified HID/logical/IME/capture contract (`KOV-1577`) |
| Surface | `x.ui.hybrid`: `HybridComponent`, `Placement`, `SurfacePath`, `HostCapabilities`, `Extent`, `Revisions`, `Invalidation`, `changes`; `x.ui.hybrid_shapes`: `RectComponent`, `Fill` | `InvalidSize`, `UnsupportedComposition`, `Inactive`, `PaintFailed`. Destroy recorded `Bytes` after replay; hold `WorkTicket` through final presentation receipt. | Partial damage, ring scroll & frame receipts (`KOV-1574`) |
| Font | `x.ui`: `FontToken`, `Style.font`; `Capability.FontMetrics` | Gate measurement on `Capability.FontMetrics`. Invalidate cached metrics and finish in-flight work on DPI scale, font swap, or `DeviceLost`. | Instance-scoped `FontSpec` & streaming UAX #29 (`KOV-1579`) |
| Transfer | `x.ui`: `AsyncClipboardService`, `AsyncClipboardRequest`, `ClipboardReadSpec`, `ClipboardSnapshot`, `ClipboardBackendMode`, `Transfer`, `TransferData`, `TransferError`, `ClipboardRead`, `ClipboardWrite`; `x.ui.desktop`: `DesktopServiceMatrix`, `ServiceSupportLevel`, `NotificationRequest`, `NotificationReceipt`, `query_desktop_service_matrix` | Single immutable snapshot per read with explicit `max_bytes` (`64 KiB` default), cancellation, `(owner, generation)` fencing (`StaleOwner`), and distinct `Empty`/`ExceedsLimit`/`Unavailable`/`PermissionDenied` errors; memory backend allowed only in `ExplicitMemoryTest`. Menus and notifications dispatch only generic `action_id` values with explicit `Degraded` reporting. | Async snapshot, byte limit, menu & notification (`KOV-1575`) |
| VirtualAX | `x.ui`: `VirtualAccessNode`, `VirtualAccessibilityProvider`, `AccessibilityBounds`, `AccessibilityState`, `Role`, `CanvasProps.virtual_accessibility` | Guarded providers return `len == 0` immediately after `close()`. Drop accessibility snapshots before disposing `ReactiveGraph`. | OS UIA / NSAccessibility / GtkAccessible adapters & public workbench (`KOV-1581`) |

## Downstream dependency manifest & rollback

* **Kova model consumers**: depend only on the installed `desktop-sdk/` directory (`contracts/desktop-sdk-v1.json` + 17 `.kova` package files and 3 license files).
* **Native link consumers**: depend on `KovaDesktopConfig.cmake` (`KovaUI::Desktop`), `KOVA_SDK_DIR`, and platform libraries declared in `contracts/desktop-sdk-v1.json` (`pangocairo>=1.44` + optional `gtk4` on Linux; `Cocoa`/`CoreText`/`QuartzCore`/`IOSurface` on macOS; `Direct2D`/`DirectWrite`/`DComp`/`IMM32` on Windows; optional `libwebp`).
* **Rollback**: `kova_ui_host_abi.h` SHA-256 remains frozen at `ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702`. Reverting to `d000561` or `673e4da` restores prior packaging without breaking existing targets.
