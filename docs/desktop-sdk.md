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
gutter-free selection highlights, and `jihuayu/text`-style 4px drag threshold +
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
is covered separately by `scripts/verify_business_desktop.py`.

## Reproduce

Run from the UI checkout with locked Kova `0.5.0-breaking` (`c553379fedce012616b94531eed01b7945a6a616`, binary SHA-256 `9d603c94f306a626f90c0daee85d32a785aa491baa2565b679ac4135b3498b07`) on `PATH` (older `0.4.5` archive `653c414a...` fails on `SlotMap.insert_reserved` / float bitcast).

```sh
python3 scripts/test_desktop_sdk.py
kova build --release -Ddesktopsdk=true
python3 scripts/test_desktop_sdk.py --installed kova-out/desktop-sdk
kova run tests/pure_kova/test_public_workbench_sdk.kova
kova run tests/pure_kova/test_sdk_surfaces_selection_vax.kova
kova run tests/pure_kova/test_ui_paint_skia_facade.kova
kova run tests/pure_kova/test_rich_surfaces_wave_a.kova
```

The script verifies frozen Host ABI v1 (`kova_ui_host_abi.h`), rejects reverse
`x.terminal` dependencies and terminal domain leaks (`VtParser`, `SshSession`,
`PtyHandle`, `TerminalPane`), checks every install entry, and builds and runs
both `main.kova` and the Wave-A rich surfaces suite outside the checkout without
relative paths or symlinks.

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
| App / Window | `x.app.scope`: `AppScopes`, `ScopeError`, `ScopeId`, `ScopeKind`, `ScopePhase`, `ScopeSnapshot`, `Scoped`, `TaskLink`, `WorkTicket`; `x.app.supervisor`: `AdmissionError`, `JobId`, `JobSnapshot`, `ResourceClass`, `Supervisor`, `SupervisorJob`, `Usage`; `x.app.handoff`: `HandoffError`, `OwnedReply`; `x.ui`: `Button`, `Dialog`, `Menu`, `Popover`, `Select`, `Tabs`, `Tree`, `DataTable`; `x.ui.desktop`: `Backend`, `Capability`, `Availability`, `WindowError`, `WindowEvent`, `WindowEventKind`, `HostReport`, `negotiate`, `DesktopWindow`; `x.ui.workbench.{dock_model,dock_area,data_table}`: `PublicDockWorkspace`, `DockArea`, `DockGroup`, `VirtualDataTable` | `InvalidReport` on backend/capability contradiction; `Unavailable` on missing display/provider; `DeviceLost` on GPU/display reset; `StaleGeneration` on old window callbacks; `Inactive` after `close()`; `Pending` / `Busy` defers `detach()`. | GTK4 (`KOV-1573`), Win32 (`KOV-1572`), AppKit (`KOV-1576`) |
| KeyEvent / TextInput & Ergonomic Selection | `x.ui`: `KeyEvent`, `LogicalKey`, `PhysicalKey`, `ModMask`, `KeyAction`, `CompositionEvent`, `PointerEvent`, `WheelEvent`, `Input`, `InputProps`; `x.ui.behaviors.text_input`: `TextInputSurface`, `TextInputClient`, `TextSelection`; `x.ui.hybrid_input`: `UnifiedInputSession`; `x.ui.workbench.editor_state`: `PointerSelectionState`, `TextEditSession`, `CaretMoveCommand`, `EmptySelectionCopyPolicy`, `word_range_at`, `paragraph_range_at`, `detect_selection_language` | `4px * scale` pointer drag threshold prevents click micro-jitter; `500ms` / `4px * scale` multi-click selects script-homogeneous `Latin`/`Han`/`Kana`/`Hangul` words (`word_cursor_offset` trailing-edge fallback) and `\n\n` paragraphs or code lines; non-Shift directional collapse to `begin`/`end` vs Shift extension; sticky vertical goal column; IME empty-preedit preserves `pending_ime_commit_range`. | Unified HID/logical/IME/capture (`KOV-1577`) + `jihuayu/text` selection model |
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
* **Rollback**: `kova_ui_host_abi.h` SHA-256 remains frozen at `ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702`. Reverting `feat/kov-1658-rich-surfaces-wave-a` to `68a2275` cleanly restores the 43-entry `KOV-1620` baseline without ABI breaks.
