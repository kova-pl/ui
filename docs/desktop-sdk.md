# Desktop SDK v1

The [export manifest](../contracts/desktop-sdk-v1.json) defines the supported
consumer imports. The [sample](../examples/desktop_sdk/main.kova) composes an
Input island, 32 painted cells and a virtual accessibility node, drains a window
and recreates it with the same application and graph.

## Reproduce

Run from the UI checkout with Kova 0.5.0-breaking (c553379) on PATH.
The module manifest predates this compiler. Its original version floor does
not establish compatibility with the installed SDK.

```sh
python3 scripts/test_desktop_sdk.py
kova build --release -Ddesktopsdk=true
python3 scripts/test_desktop_sdk.py --installed kova-out/desktop-sdk
```

The script checks every install entry, then builds and runs main.kova outside
the checkout. Distribute the whole versioned directory and use it as the
consumer package root. Import only manifest symbols. UI carries the private
tape encoder as a transitive implementation detail. Downstream builds need
no extra source paths, symlinks, copied headers, GPU symbols or PAL calls.
Replace old source-tree dependencies together when switching releases.

For native link validation, set KOVA_SDK_DIR to the same installed compiler SDK.
Install platform dependencies listed in the manifest. Run the ordinary UI
build before installing its DesktopSDK component.

```sh
kova build --release
dest=$(mktemp -d)
cmake --install build --component DesktopSDK --prefix "$dest/prefix"
cp -R examples/desktop_sdk "$dest/consumer"
cmake -S "$dest/consumer" -B "$dest/build" -DCMAKE_PREFIX_PATH="$dest/prefix"
cmake --build "$dest/build"
ctest --test-dir "$dest/build" --output-on-failure
```

Native adapters use `find_package(KovaDesktop CONFIG REQUIRED)` and link
`KovaUI::Desktop`. The package resolves the platform shell, UI archive and
runtime dependencies. Only the frozen v1 header is installed. The C probe
checks linkage and ABI version. A node-state host is insufficient evidence
of an OS window. Linux builds without KOVA_UI_ENABLE_GTK4 lack GTK windows.
Any incompatible host change requires a separate versioned entry point.

## Owner loop contract

Run every operation in the table on the owning UI loop. Workers receive only
owned data and tickets. Keep the graph and AppScopes alive until event sources
are disconnected and queued callbacks have returned. For each asynchronous
operation call begin before launch, claim once on publication, then AppScopes.finish
once external access ends even on failed launch, cancellation or stale reply.
Close blocks delivery immediately. Detach after the last receipt. See
[scope ownership](application-and-hybrid.md) for the full drain protocol.

| Family | Public model | Failure, cancellation and destruction | Native work remaining |
| --- | --- | --- | --- |
| App and window | AppScopes, DesktopWindow.attach, HostReport | InvalidReport on backend mismatch, Full on capacity, Inactive after close. Repeated close succeeds until detach. Pending or Busy defers owner disposal. | KOV-1572, 1573, 1576 supply real windows and provider reports |
| Key and text input | KeyEvent, subscribe_key, InputProps.on_input | Drop source registration on close. Queued keys return false. Discard late edits and clear composition on focus loss. | KOV-1577 preedit, commit and caret placement |
| Surface | RectComponent, Placement.record, Present and PresentClock | InvalidSize, UnsupportedComposition or PaintFailed. Destroy recording bytes after last reader. Keep frame tickets through final receipt. | KOV-1574 actual presentation and timing |
| Font | FontToken, FontMetrics capability | Require metrics before measuring. Invalidate cached metrics and finish outstanding work on scale or device change. | KOV-1579 font resolution, fallback and metrics |
| Transfer | TransferData, Transfer, ClipboardRead and ClipboardWrite | Gate by Clipboard. Handle InvalidData, OutOfMemory and Host. Stop polling and destroy each handle once. | KOV-1575 native endpoints |
| Virtual AX | CanvasProps.virtual_accessibility, VirtualAccessNode | Guarded reads return empty after close. Drop snapshots before destroying graph. | Platform adapters publish and unregister OS nodes |

Unsupported means the provider lacks the feature. Unavailable means no provider
or a transient failure. DeviceLost invalidates the affected resource. Renegotiate
before retrying. Native requires actual presentation. Headless requires recording
and cannot advertise native editing, clipboard, AX or presentation. A present
clock requires presentation. HostReport is an explicit provider snapshot.
The model cannot verify a provider's hardware claims.

## Release checks and rollback

Baseline UI 673e4da and downstream bddbe23 had no dedicated installed desktop
contract. The new target exports one manifest, one Kova model example and one
native link target. Host ABI v1 remains byte-identical. Revert the SDK change
and pin the prior UI version to roll back. Existing default build targets remain
available.

* Static gate checks reverse imports, private imports, missing exports and ABI drift.
* Headless exercise checks missing and contradictory reports, device loss, duplicate
  publication, bounded admission, repeated close, pending detach and stale callbacks.
* Native link CI checks the installed target on Linux and macOS. Native window,
  IME, timing and accessibility behavior require separate platform evidence.
