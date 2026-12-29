# Desktop SDK v1 (`v1.2` Unified Skia-lite `x.ui.paint` Self-Drawn Facade, Portable Rich Surfaces & 5-Platform VirtualAX)

The [export manifest](../contracts/desktop-sdk-v1.json) defines the supported
consumer imports across the six minimal interface families (`App/Window`,
`KeyEvent/TextInput`, `Surface`, `Font`, `Transfer`, and `VirtualAX`), the
unified zero-footprint Skia-lite self-drawn facade (`x.ui.paint` + `PaintComponent`),
the full portable Workbench suite (`x.ui.workbench.{dock_model,dock_area,window,data_table,code_editor,diff_view,editor_state,diff_state}`),
the portable rich surfaces (`x.ui.surfaces.{types,mono_code_surface,diff_surface,sum_tree,variable_list,waveform_strip,timeline_lane,annotation_overlay}`),
and the self-drawn Agent trace & computer-use overlays (`x.ui.agent_views.{trace_waterfall,computer_use_overlay}`).
The standalone [dual-pane log viewer & editor sample](../examples/desktop_sdk/main.kova)
composes a 10,000-row keyed `VirtualWorkbenchList`, portable `VirtualDataTable` /
`DataTable`, self-drawn `MonoCodeSurface` (with incremental row scroll-blit,
gutter-free selection highlights, and a 4px drag threshold +
500ms script-aware multi-click word/paragraph selection + clean copy),
Unified/Side-by-Side `DiffSurface` (with pane-clean copy extraction), a custom
Skia-lite `x.ui.paint.Painter` / `PaintComponent` telemetry card (asymmetric
`RRect`, `StrokeAlign.Inside` 1px border, analytical `BoxShadow`, `KOV-1611`
`ShapedRun` text, scoped `with_layer`, and 120Hz `PaintSlot` zero-re-record
updates), a `BoundedSurfacePresenter` surface inside a `PublicDockWorkspace` /
`DockArea` split tree, an instance-scoped `FontInstance` `14pt -> 16pt` switch,
a slow-source `AsyncClipboardService` snapshot read, on-demand
`AccessibilityState.project_on_demand` `VirtualAX` projection, and an ordered
per-window event queue.

## Run a desktop app with the prebuilt SDK

Use [x.ui.desktop_app](../x/ui/desktop_app.kova) on the UI thread (the main
thread on macOS). Use [x.ui.window_shell](window-shell.md) directly for a
custom loop. The deprecated `x.ui.desktop_native` GDI facade stays closed.

SDK maintainers can use the [Windows build configuration](window-shell.md#reproduce-the-windows-verification)
and publish one prefix with the runner's Kova sources, headers, libraries
and DLL. Build and install from the same revision.

```bat
cmake --build build/window --config Release --target kova_window_shell kova_pal_sys
cmake --install build/window --config Release --component DesktopSDK --prefix build/window/p0
```

For a downstream Windows x64 project, unpack that prefix at the project
root so `x/ui/desktop_app.kova`, `lib` and `bin` sit beside `main.kova`.
Keep the installed `x` subtree together. For the broader UI library, merge
the matching `kova-out/desktop-sdk/x` distribution with this subtree.
Use the matching compiler and stdlib with `KOVA_SDK_DIR` set and its
`bin` first on PATH in an x64 Visual Studio developer prompt.

```bat
kova build main.kova --release --link-lib=lib/kova_window_shell.lib --link-lib=lib/libkova_pal_sys.a -o bin/app.exe
bin\app.exe
```

Ship `bin/kova_window_shell.dll` beside the executable. Its import library
exposes both window operations and `kova_pal_render_tape_replay_rgba`.
The sys archive supplies allocation and platform helpers. This link needs
no local PAL C/C++ sources. Headless runs still use the renderer, clock
and PNG functions. The current static `kova_ui` archive contains render
and text backends. Separate render/text static targets are installed when
defined. For static CMake consumers use `find_package(KovaDesktop CONFIG REQUIRED)`
and `KovaUI::Desktop`. See [platform link dependencies](window-shell.md#native-linkage)
for macOS and Linux. Linux currently supports headless runs only.

### Two-frame smoke app

Save this as `main.kova`. It writes frame zero from the headless run to
`desktop-app.png`, then opens a window for two frames. Omit the second
run on a headless machine.

```kova
package main

import x.ui.desktop_app.{DesktopAppConfig, DesktopAppEvent, DesktopAppFrame, DesktopAppScene, run_desktop_app}
import x.infra.render.tape.{RenderTape, PaintRect}

fn receive(ev: DesktopAppEvent) -> void {
    if ev.text != "" { println(ev.text) }
}

@io
fn draw(frame: DesktopAppFrame) -> DesktopAppScene {
    let mut tape = RenderTape.new()
    assert(tape.fill_rect(PaintRect {
        width: builtin.lossy_to[f32](frame.width_px),
        height: builtin.lossy_to[f32](frame.height_px),
        color_rgba: 0x336699ff,
    }).is_ok())
    return DesktopAppScene {
        tape: tape, dirty_y0_px: 2, dirty_y1_px: 8, exit_after_present: frame.index == 1,
    }
}

@io
fn main() -> void {
    let mut cfg = DesktopAppConfig {
        width_px: 320, height_px: 200, dark_mode: true, headless: true,
        screenshot_path: "desktop-app.png", auto_exit_ms: 5000,
    }
    let frames = run_desktop_app(cfg, receive, draw) catch { assert(false); return }
    assert(frames == 2)
    cfg.headless = false
    cfg.screenshot_path = ""
    let visible = run_desktop_app(cfg, receive, draw) catch { assert(false); return }
    assert(visible == 2)
    println("desktop app: PASS")
}
```

`run_desktop_app(config, on_event, draw)` returns `Result[u64, DesktopAppError]`.
The count includes successful headless replays. Close is delivered before
shutdown. A zero timeout disables auto-exit and zero FPS disables pacing.
Keep callbacks small by capturing handles to application state. The host
frees the framebuffer and destroys the window on return, including errors.

- `DesktopAppEvent.kind` uses shell constants. Read committed or preedit
  UTF-8 from `text`, an optional path from `dropped_file`, and pointer,
  key, modifier and IME cursor fields from `raw`. Mouse positions are logical.
- `DesktopAppFrame` reports zero-based index, elapsed milliseconds, physical
  extent, scale, resize and dark mode. Use `logical_width()` and
  `logical_height()` for layout. Supply tape geometry in physical pixels.
  The host requests native dark appearance where supported. The app chooses
  its paint colors.
- Return a complete retained `RenderTape` in `DesktopAppScene`. Each frame
  replays from clear. Only presentation uses half-open dirty pixel rows.
  The first frame, resize, DPI change or empty band forces a full copy.
  Set `exit_after_present` to stop after a successful frame.
- The encoder accepts up to 64 nested layers and multiplies opacity into
  each draw. Backend support varies. The current Windows D2D replay switch
  ignores path clips, so avoid relying on clips for content isolation.

## Application components

Start with [typed state and events](binding.md), [view constructors](view.md)
and [background refresh](latest.md). The export manifest lists the supported
symbols. Build a page with `x.ui.view` and `x.ui.binding`. Use `x.ui.refresh`
for mount-bound requests. Hosts that need explicit delivery control can use
`x.ui.latest` and `x.ui.task_owner` directly.

The installed SDK test compiles the [inbox](../cmd/inbox/main.kova) and
[desktop business process](../examples/business_desktop/main.kova) outside
this checkout. It verifies stale replies, form edits and the visible range
of a 100,000-row list using the process protocol. Native AppKit interaction
is covered separately by `tests/pure_kova/test_dogfood_u16_workspace.kova`.

## Reproduce

Run from the UI checkout with locked Kova `0.5.1-dev-u18` (`31a509e26ae7907953bf3cd682dd403cb19461b5`, binary SHA-256 `79d3df1b66f4293e012687669249c5650ffdc72eaca8ad90edb863fdd6e70906`) on `PATH` (older `0.4.5` archive `653c414a...` fails on `SlotMap.insert_reserved` / float bitcast).

```sh
"$KOVA_BIN" test tests/pure_kova/test_desktop_sdk_contract.kova
kova build --release -Ddesktopsdk=true
"$KOVA_BIN" test tests/pure_kova/test_desktop_sdk_contract.kova
kova run tests/pure_kova/test_public_workbench_sdk.kova
kova run tests/pure_kova/test_sdk_surfaces_selection_vax.kova
kova run tests/pure_kova/test_ui_paint_skia_facade.kova
kova run tests/pure_kova/test_rich_surfaces_wave_a.kova
```

The script verifies the desktop PAL contract and rejects reverse
`x.terminal` dependencies and terminal domain leaks (`VtParser`, `SshSession`,
`PtyHandle`, `TerminalPane`), checks every install entry, and builds and runs
both `main.kova` and the Wave-A rich surfaces suite outside the checkout without
relative paths or symlinks.

For native CMake package and link validation, set `KOVA_SDK_DIR` to the same
installed compiler SDK, build `kova-pl/ui`, and run `--cmake-build`:

```sh
kova build --release
"$KOVA_BIN" test tests/pure_kova/test_desktop_sdk_contract.kova
```

Downstream native targets call `find_package(KovaDesktop CONFIG REQUIRED)` and
link `KovaUI::Desktop`. Only the frozen v1 C header
The desktop SDK installs its public CMake target without private `x/infra`
symlinks, copied headers, or private `src/ui_host` sources are needed.

## Six-family public inventory & owner loop contract

All lifecycle transitions run on the owning UI loop. Workers receive only owned
payloads, `WorkTicket` values, and `(ScopeId, generation)` tokens.

| Family | Public packages & symbols | Errors, cancellation & destruction | Native platform bindings |
| --- | --- | --- | --- |
| App / Window | `x.app.scope`: `AppScopes`, `ScopeError`, `ScopeId`, `ScopeKind`, `ScopePhase`, `ScopeSnapshot`, `Scoped`, `TaskLink`, `WorkTicket`; `x.app.supervisor`: `AdmissionError`, `JobId`, `JobSnapshot`, `ResourceClass`, `Supervisor`, `SupervisorJob`, `Usage`; `x.app.handoff`: `HandoffError`, `OwnedReply`; `x.ui`: `Button`, `Dialog`, `Menu`, `Popover`, `Select`, `Tabs`, `Tree`, `DataTable`; `x.ui.desktop`: `Backend`, `Capability`, `Availability`, `WindowError`, `WindowEvent`, `WindowEventKind`, `HostReport`, `negotiate`, `DesktopWindow`; `x.ui.workbench.{dock_model,dock_area,data_table}`: `PublicDockWorkspace`, `DockArea`, `DockGroup`, `VirtualDataTable` | `InvalidReport` on backend/capability contradiction; `Unavailable` on missing display/provider; `DeviceLost` on GPU/display reset; `StaleGeneration` on old window callbacks; `Inactive` after `close()`; `Pending` / `Busy` defers `detach()`. | GTK4 (`KOV-1573`), Win32 (`KOV-1572`), AppKit (`KOV-1576`) |
| KeyEvent / TextInput & Ergonomic Selection | `x.ui`: `KeyEvent`, `LogicalKey`, `PhysicalKey`, `ModMask`, `KeyAction`, `CompositionEvent`, `PointerEvent`, `WheelEvent`, `Input`, `InputProps`; `x.ui.behaviors.text_input`: `TextInputSurface`, `TextInputClient`, `TextSelection`; `x.ui.hybrid_input`: `UnifiedInputSession`; `x.ui.workbench.editor_state`: `PointerSelectionState`, `TextEditSession`, `CaretMoveCommand`, `EmptySelectionCopyPolicy`, `word_range_at`, `paragraph_range_at`, `detect_selection_language` | `4px * scale` pointer drag threshold prevents click micro-jitter; `500ms` / `4px * scale` multi-click selects script-homogeneous `Latin`/`Han`/`Kana`/`Hangul` words (`word_cursor_offset` trailing-edge fallback) and `\n\n` paragraphs or code lines; non-Shift directional collapse to `begin`/`end` vs Shift extension; sticky vertical goal column; IME empty-preedit preserves `pending_ime_commit_range`. | Unified HID/logical/IME/capture (`KOV-1577`) + text selection model |
| Surface (`x.ui.paint`, `Hybrid`, `Surfaces` & `Agent Views`) | `x.ui.paint`: `Painter`, `Paint`, `Brush`, `BlendMode`, `StrokeAlign`, `CornerRadii`, `RRect`, `BoxShadow`, `PathBuilder`, `Path`, `PaintSlot`, `PaintRecording`; `x.ui.hybrid`: `PaintComponent`, `BoundedSurfacePresenter`, `DamageRectPx`, `damage_rect_px_from_surface_rect`, `ScrollBlitDesc`, `FrameReceipt`, `FramePresentStatus`, `SurfaceBackendCaps`, `HybridComponent`; `x.ui.surfaces.types`: `SurfaceRect`, `BlockDecorationSlot`, `SurfaceThemeTokens`, `SurfaceSelectionRange`, `VirtualAxBadge`, `ScrollAnchorMode`, `ViewportWindowY`; `x.ui.surfaces.{mono_code_surface,diff_surface,sum_tree,variable_list,waveform_strip,timeline_lane,annotation_overlay}`: `MonoCodeSurface`, `DiffSurface`, `SumTree`, `VariableVirtualList`, `WaveformStripSurface`, `TimelineLaneSurface`, `SceneAnnotationOverlay`; `x.ui.agent_views.{trace_waterfall,computer_use_overlay}`: `AgentTraceWaterfall`, `ComputerUseOverlay`; `x.ui.workbench.{code_editor,diff_view}`: `CodeEditorMonoSurface`, `DiffViewMonoSurface` | Zero `x.pal.sys`, `x.ui.canvas`, or C11 `ShapedParagraph` dependencies in portable SDK; `SumTree` & `VariableVirtualList` provide `O(log N)` `f64`-accumulated prefix sums, `0.0px` `PinItemOffset` anchor stability, and `0 DIRTY_TREE` slot recycling; `WaveformStripSurface`, `TimelineLaneSurface`, and `SceneAnnotationOverlay` record directly onto `x.ui.paint.Painter` + `ShapedRun` and expose `PaintComponent` builders. | Skia-lite `RenderTape` fast/slow split (`KOV-1620`), Wave-A rich surfaces (`KOV-1658`), partial damage, ring scroll & portable `MonoGrid` surfaces (`KOV-1574` / v1.1) |
| Font | `x.ui`: `FontSpec`, `FontInstance`, `FontGridMetrics`, `FontCacheKey`, `FontMetricsInvalidation`, `FontToken`, `Style.font`, `create_grapheme_stream`, `segment_graphemes`, `inspect_grapheme`, `query_unicode_version`; `x.ui.text_shaper`: `TextShaper`, `ShapedRun`, `ShapedGlyphCluster`, `ComplexScriptPolicy`; `Capability.FontMetrics` | Gate measurement on `Capability.FontMetrics`. Instance-scoped `FontInstance.reconfigure` invalidates only its own cached metrics without mutating global Fontconfig or sibling surfaces; streaming UAX #29 handles arbitrary chunk splits. | Instance-scoped `FontSpec`, streaming UAX #29 (`KOV-1579`) & layered `TextShaper` (`KOV-1611`) |
| Transfer | `x.ui`: `AsyncClipboardService`, `AsyncClipboardRequest`, `ClipboardReadSpec`, `ClipboardSnapshot`, `ClipboardBackendMode`, `Transfer`, `TransferData`, `TransferError`, `ClipboardRead`, `ClipboardWrite`; `x.ui.desktop`: `DesktopServiceMatrix`, `ServiceSupportLevel`, `NotificationRequest`, `NotificationReceipt`, `query_desktop_service_matrix` | Single immutable snapshot per read with explicit `max_bytes` (`64 KiB` default), cancellation, `(owner, generation)` fencing (`StaleOwner`), and distinct `Empty`/`ExceedsLimit`/`Unavailable`/`PermissionDenied` errors; `EmptySelectionCopyPolicy.NoOp` never overwrites clipboard on empty prose selection. | Async snapshot, byte limit, menu & notification (`KOV-1575`) |
| VirtualAX (5-Platform On-Demand) & VirtualList | `x.ui`: `VirtualAccessNode`, `VirtualAccessibilityProvider`, `AccessibilityBounds`, `AccessibilityState`, `VAX_FLAG_CLICKABLE`, `VAX_FLAG_FOCUSED`, `VAX_FLAG_SELECTED`, `VAX_FLAG_DISABLED`, `encode_virtual_ax_flags`, `Role`, `VirtualList`, `CanvasProps.virtual_accessibility`; `x.ui.workbench.window`: `VirtualWorkbenchList` | `AccessibilityState.project_on_demand` runs with strictly zero provider invocations and zero allocations when assistive tech is inactive, and projects `<= 256` visible virtual items with focus/selection/disabled/heading traits when inspected. | Win32 UIA, macOS `NSAccessibility`, iOS `UIAccessibility`, Linux GTK4 `GtkAccessible`, Android JNI + `AccessibilityNodeProvider` |

## Unified Skia-lite Self-Drawn Facade (`KOV-1620`) & Wave-A Portable Rich Surfaces (`KOV-1658`)

`x.ui.paint` and `x.ui.hybrid.PaintComponent` provide a zero-footprint (`0 KB`
Skia binary dependency, `0` `x.pal.sys` imports, `0` FFI handles) unified 2D
drawing API modeled after `SkCanvas` + `SkPaint` + `SkRRect` + `SkPathBuilder`,
now directly powering the Wave-A rich surfaces (`WaveformStripSurface`,
`TimelineLaneSurface`, `SceneAnnotationOverlay`, `AgentTraceWaterfall`, and
`ComputerUseOverlay`):

* **95% UI Primitives -> SDF & Native Fast Path**: `draw_rect`, `draw_rrect`
  (4-corner `CornerRadii` with CSS Backgrounds 3 / `SkRRect` `normalized()`
  proportional scaling), `StrokeAlign { Inside, Center, Outside }` (automatic
  `±0.5 * stroke_width` geometry adjustment and `max(0.0, r - 0.5 * w)` inner
  radius clamping), `draw_drrect` (including `SceneAnnotationOverlay`'s
  `EvenOdd` rounded spotlight cutout), `draw_circle`, `draw_line`, analytical
  `draw_shadow` (`BoxShadow`), `draw_image`, and `draw_shaped_run` /
  `draw_selection_rects` (consuming `KOV-1611` `ShapedRun` directly for lane
  gutter titles and numbered annotation badges) emit
  `TAPE_FLAG_FAST_PRIMITIVE` / `TAPE_FLAG_FAST_RRECT4` / `TAPE_FLAG_FAST_SHADOW`
  tagged `RenderTape` commands.
* **5% Arbitrary Vector Paths -> Automatic Downgrade & Atlas Slow Path**:
  `PathBuilder` produces an immutable `Path` carrying exact analytical quadratic
  and cubic Bézier derivative extrema `tight_bounds: SurfaceRect` (used by
  `TimelineLaneSurface` dependency connectors and `SceneAnnotationOverlay`
  trajectory arrows).
* **Scoped Stack Guards & 120Hz `PaintSlot` Updates**: `with_transform`,
  `with_clip_rect`, `with_clip_rrect`, and `with_layer(bounds, opacity, blend, body)`
  guarantee balanced stack restoration, while `PaintSlot` +
  `PaintRecording.set_slot_f32` mutate animated coordinates in `O(1)` without
  re-recording the tape.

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


## Notebook Dual-Engine & Stateful DrawnComponent SDK (`KOV-1681`–`KOV-1689`)

Out-of-tree flagship applications (such as `notebook` Dual-Engine `CodeTextEngine` + `RichDocEngine`) consume the complete stateful self-drawn pipeline strictly via `desktop-sdk/`:

* `x.ui.store.snapshot_signal`: Single-`SignalHandle` versioned snapshot & bounded count+byte delta ring (`SnapshotSignal[S, D]`, `ChunkedResetPlan`).
* `x.ui.drawn_component`: Single-`UiNode` stateful `DrawnComponentInstance[Props, DomainState, LayoutCache]` over `HybridMount`, per-stage `OwnerHandle` dynamic subscription swap, 4-stage + orthogonal (`SEMANTICS` / `HIT_TEST` / `IME_GEOMETRY`) dirty channels, `FixedExternalViewport` external `measure` isolation, failure baseline preservation, and `(UiKey, mount_generation)` callback fencing.
* `x.ui.retained_recording`: `RetainedRecordingArena`, ABA-proof generation-fenced `VersionedPaintSlot` `O(1)` updates, and shared-Surface subtree tape composition (`compose_shared_surface_tape`).
* `x.ui.scroll_domain`: `IndependentScrollDomain` (`RingBlitExposedStrip`, sub-pane & occluder hazard detection, honest host capability downgrade) and bounded `DamageRegionAccumulator`.
* `x.ui.surfaces.viewport_session` & `x.ui.text_mapping`: `ViewportSessionManager` (`HOLD_IME_COMPOSITION` off-screen retention), UTF-8/16/UAX #29 `TextCoordTriple`, `VersionedOffsetMapping` (`Upstream` / `Downstream`), `MappedImeEditorBuffer` (`TextInputClient` Chinese IME), BiDi-safe `plan_shaping_safe_chunks`, and zero-shaping off-screen `FullTextSemanticDoc`.
* `x.ui.incremental_oracle`: `IncrementalDifferentialOracle` pixel-exact differential verifier & pixel-write savings telemetry.

## Downstream dependency manifest & rollback

* **Headless App SDK consumers (`KOV-1720`)**: depend only on the 3-file headless closure inside `desktop-sdk/` (`x/app/scope.kova`, `x/app/supervisor.kova`, `x/app/handoff.kova`) with zero `x.ui.*`, `x.infra.*`, `x.pal.*`, renderer, window, or GPU dependencies (`examples/desktop_sdk/headless_app_sdk_consumer.kova`). `OwnedReply` is the `@unique` byte-handoff primitive and does not require Native typed RPC serialization. Note honestly that lacking renderer/window/GPU dependencies does **not** imply browser/Wasm compatibility: `x.app.scope` and `x.app.supervisor` depend on `std.task` (`TaskScope`/`TaskMgr`) and host runtime threading/cancellation semantics that differ on Web/Wasm hosts.
* **Kova model consumers**: depend only on the installed `desktop-sdk/` directory (`contracts/desktop-sdk-v1.json` + 102 `.kova` package files and 3 license files = 106 install entries, including the headless App SDK closure `x.app.{scope,supervisor,handoff}`, `x.ui.theme.palette`, `x.ui.paragraph_shaper`, 14 `x.ui.surfaces.*` modules, and 7 `x.ui.agent_views.*` modules).
* **Native link consumers**: depend on `KovaDesktopConfig.cmake` (`KovaUI::Desktop`), `KOVA_SDK_DIR`, and platform libraries declared in `contracts/desktop-sdk-v1.json` (`pangocairo>=1.50` + `gtk4` on Linux; `Cocoa`/`CoreText`/`QuartzCore`/`IOSurface` on macOS; `Direct2D`/`DirectWrite`/`DComp`/`IMM32` on Windows; optional `libwebp`).
* **Rollback**: restore the prior desktop SDK release and its matching compiler artifacts when rolling back a deployment.
