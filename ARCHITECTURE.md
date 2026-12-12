# `kova-pl/ui` Pure-Kova Unified 3-Spine & Thin C11 PAL Architecture

`kova-pl/ui` implements a **Pure-Kova-first, frozen C11 thin-PAL/host, external-SDK** architecture (`P-KOV-166` De-C++ Wave 2). All layout, reactive scheduling, text caching, UAX #9/#14/#29 Unicode segmentation, 2D vector command recording/damage/hit-testing, self-drawn surfaces, streaming Agent views, and VirtualAX/CDP projection run in **100% Pure Kova** (`x/**`). Native C/C++/ObjC++ is strictly confined to thin OS widget shells (`src/ui_host/*`), stateless OS raster/shaping PAL backends (`src/pal/*`), and the frozen 69-LOC Ed25519 `.kview` signature shim (`src/runtime/rt_ed25519.c` + `third_party/monocypher/`).

## 1. Unified Pure-Kova Three-Spine Core (`x/ui/*` & `x/infra/*`)

| Spine / Package | Path | Responsibility |
| :--- | :--- | :--- |
| **Spine 1: Unified Text & UAX** | `x/ui/text_layout.kova`, `x/infra/text/unicode_{grapheme,linebreak,bidi}.kova` | Dual-tier `ParagraphLayoutCache` (`RetainedImmutable(2048)` O(1) hash + `TransientStream(4)`), `StrutMetrics`, zero-width UTF-16 `InlineBoxSpec`, box-aware IME geometry, and Pure-Kova UAX #9/#14/#29 tables (zero ICU) |
| **Spine 2: Unified RenderTape & MonoGrid** | `x/ui/canvas.kova`, `x/infra/render/{tape,damage,hit_test,mono_grid_pal}.kova` | Single 2D vector `RenderTape` (`CubicTo`, `EvenOdd`, `DrawParagraphSpan`), analytical single-pass damage rects, pure-Kova geometric hit-test, and 3-band ring-seam clipping over O(1) ring-scrolled `MonoGrid` textures |
| **Spine 3: Unified SceneCore & VirtualAX** | `x/infra/compositor/scene_core.kova`, `x/ui/cdp_dom_ax.kova` | Authoritative retained mount scene, `VirtualAxSubtree` (`<= 256` cap, `DIRTY_PAINT` / `0 DIRTY_TREE`), 4-way AX/Agent JSON projection, and 64-bit `(node_id << 32) \| virtual_id` CDP action routing |
| **General Self-Drawn Surfaces (`x.ui.surfaces`)** | `x/ui/surfaces/{variable_list,mono_code_surface,diff_surface,rich_doc_surface,rich_input_surface,timeline_lane,annotation_overlay,waveform_strip}.kova` | Zero-Agent-coupled high-FPS surfaces: `VariableVirtualList` (`f32` Fenwick sum-tree + bidirectional anchor), `MonoCodeSurface`/`DiffSurface` (sibling `Overlay` `BlockDecorationSlot`), single-canvas `RichDocumentSurface`, `RichInputSurface`, `TimelineLaneSurface` (us..hr log zoom + live open spans), `SceneAnnotationOverlay` (`[0,1]` normalized HiDPI/crop-invariant vector overlay), and `WaveformStripSurface` |
| **Streaming Agent Views (`x.ui.agent_views`)** | `x/ui/agent_views/{md_stream,markdown_view,timeline,patch_card,composer,trace_waterfall,computer_use_overlay}.kova` | Agent specializations layered strictly on `x.ui.surfaces`: two-phase `StreamingMarkdownParser` (`CommittedPrefix` + `ActiveTail`), `StreamingMarkdownView`, `AgentTimeline` (< 1.0 ms p99 at 4K@120Hz, 0% retained eviction), `StreamingPatchCard`, `AgentPromptComposer`, `AgentTraceWaterfall`, and `ComputerUseOverlay` |
| **Core UI, Behaviors, Motion, TUI & Tooling** | `x/ui/{behaviors,motion,store,tui,workbench,vocab}`, `x/tooling/*`, `cmd/*` | Declarative `@view`/`@state`, closed-form damped springs, CSS Grid solver, terminal `CellBuffer`, and 100% Pure-Kova `kova-ui`, `kova_ui_sim`, and `kova_ui_dev_host` binaries (zero `yyjson`) |

## 2. Web / Wasm Runtime Package (`web/runtime/`)

- `@kova-pl/ui-web-runtime` (`web/runtime/package.json`): Zero-dependency ESM modules for SSR resumable hydration (`kova-ui-resume.mjs`), Web Agent semantic bridge (`kova-ui-agent.mjs`), WebGPU/WebGL2 WGSL shader surface (`kova-ui-shader.mjs`), and virtual accessibility (`kova-ui-a11y.mjs`).

## 3. Thin Native C11 PAL & 5-OS Host Shells (`<= 5,800 LOC` Ratchet)

| Target | Path | Role & Budget Constraint |
| :--- | :--- | :--- |
| `kova_ui` | `src/pal/*` + Pure-Kova `@export` `.o` archives | Stateless platform raster & glyph shaping PAL (`CoreGraphics`/`CoreText` on Apple, `Direct2D`/`DirectWrite` on Windows, `Cairo`/`Pango` on Linux) + `sys_pal.c`; zero `src/ui/`, zero `ICU`, zero `yyjson` |
| `kova_kview_rt` | `x/runtime/*.kova` + `src/runtime/rt_ed25519.c` + `third_party/monocypher/` | Pure-Kova `.kview` bytecode VM & egress sandbox + frozen 69-LOC Monocypher Ed25519 signature verifier |
| `kova_ui_host_*` | `src/ui_host/{macos,ios,win32,gtk4,android,gpui}/*` | Thin native OS window/input/IME shells & 5-OS `VirtualAX` bridges (`NSAccessibilityElement`, `UIAccessibilityElement`, Win32 UIA, GTK4 AT-SPI, Android `AccessibilityNodeProvider` JNI) |
| Frozen C11 Host ABI | `include/kova/ffi/kova_ui_host_abi.h`, `include/kova/pal/kova_mount_wire.h` | SHA-256-locked (`KOVA_UI_ABI_VERSION == 1u`) C11 host boundary & POD mount wire contract enforced in CI by `scripts/check_decpp_budget.py --strict` |
