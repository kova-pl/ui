# `kova-pl/ui` Pure-Kova UI & Independent App SDK Architecture

`kova-pl/ui` implements a **Pure-Kova-first, frozen C/C++20 and ObjC++ thin OS-shell/PAL, external-SDK** architecture (`P-KOV-166` De-C++ Wave 2). The UI has one authoritative, forward-only path from its declarative semantic tree through scene computation to platform output. Layout, reactive scheduling, text caching, UAX #9/#14/#29 Unicode segmentation, 2D vector command recording/damage/hit-testing, self-drawn surfaces, streaming Agent views, and VirtualAX/CDP projection run in **100% Pure Kova** (`x/**`). The rendering-independent App SDK lives separately in `x/app/**`. Native C/C++20 and ObjC++ are strictly confined to thin OS widget shells (`src/ui_host/*`) and stateless OS raster/shaping PAL backends (`src/pal/*`). The transitional Rust Taffy C ABI remains an optional layout bridge under `third_party/taffy_c_abi`, with Pure-Kova layout contracts authoritative at the boundary.

## 1. UI Rendering Data Flow and Source of Truth

```text
Layer 1: ViewTree
    -> Layer 2: SceneCore
        -> Layer 3a: RenderTape (WebGPU / Canvas2D / Desktop / Sim)
        -> Layer 3b: CellBuffer (TUI)

Layer 4: x/app/ App SDK (independent of the rendering pipeline)
```

| Layer | Authoritative role |
| :--- | :--- |
| **1: `ViewTree`** | The unified declarative semantic tree and the single source of truth for UI structure and meaning. |
| **2: `SceneCore`** | The sole owner of derived scene state: layout, hit-testing, dirty rectangles, IME geometry, and `VirtualAxSubtree`. It derives this state from `ViewTree` and sends it forward to an output backend. |
| **3: Render outputs** | `RenderTape` carries self-drawn graphics to WebGPU, Canvas2D, Desktop, and Sim; `CellBuffer` carries the terminal representation to TUI. These are outputs, not alternate sources of UI state. |
| **4: `x/app/` App SDK** | Rendering-independent application APIs, including scopes, services, and plugin lifecycle/contributions. This SDK is outside the UI rendering flow. |

`ViewTree -> SceneCore -> RenderTape/CellBuffer` is unidirectional: each layer consumes the authoritative result from the preceding layer, and rendering output does not feed back as a competing UI model.

## 2. Unified Pure-Kova Three-Spine Core (`x/ui/*` & `x/infra/*`)

| Spine / Package | Path | Responsibility |
| :--- | :--- | :--- |
| **Spine 1: Unified Text & UAX** | `x/ui/paragraph_shaper.kova`, `x/infra/text/unicode_{grapheme,linebreak,bidi}.kova` | Dual-tier `ParagraphLayoutCache` (`RetainedImmutable(2048)` O(1) hash + `TransientStream(4)`), `StrutMetrics`, zero-width UTF-16 `InlineBoxSpec`, box-aware IME geometry, and Pure-Kova UAX #9/#14/#29 tables (zero ICU) |
| **Spine 2: Unified RenderTape & MonoGrid** | `x/ui/canvas.kova`, `x/infra/render/{tape,damage,hit_test,mono_grid_pal}.kova` | Single 2D vector `RenderTape` (`CubicTo`, `EvenOdd`, `DrawParagraphSpan`), analytical single-pass damage rects, pure-Kova geometric hit-test, and 3-band ring-seam clipping over O(1) ring-scrolled `MonoGrid` textures |
| **Spine 3: Unified SceneCore & VirtualAX** | `x/infra/compositor/scene_core.kova`, `x/ui/cdp_dom_ax.kova` | Authoritative retained mount scene, `VirtualAxSubtree` (`<= 256` cap, `DIRTY_PAINT` / `0 DIRTY_TREE`), 4-way AX/Agent JSON projection, and 64-bit `(node_id << 32) \| virtual_id` CDP action routing |
| **General Self-Drawn Surfaces (`x.ui.surfaces`)** | `x/ui/surfaces/{variable_list,mono_code_surface,diff_surface,rich_doc_surface,rich_input_surface,timeline_lane,annotation_overlay,waveform_strip}.kova` | Zero-Agent-coupled high-FPS surfaces: `VariableVirtualList` (`f32` Fenwick sum-tree + bidirectional anchor), `MonoCodeSurface`/`DiffSurface` (sibling `Overlay` `BlockDecorationSlot`), single-canvas `RichDocumentSurface`, `RichInputSurface`, `TimelineLaneSurface` (us..hr log zoom + live open spans), `SceneAnnotationOverlay` (`[0,1]` normalized HiDPI/crop-invariant vector overlay), and `WaveformStripSurface` |
| **Streaming Agent Views (`x.ui.agent_views`)** | `x/ui/agent_views/{md_stream,markdown_view,timeline,patch_card,composer,trace_waterfall,computer_use_overlay}.kova` | Agent specializations layered strictly on `x.ui.surfaces`: two-phase `StreamingMarkdownParser` (`CommittedPrefix` + `ActiveTail`), `StreamingMarkdownView`, `AgentTimeline` (< 1.0 ms p99 at 4K@120Hz, 0% retained eviction), `StreamingPatchCard`, `AgentPromptComposer`, `AgentTraceWaterfall`, and `ComputerUseOverlay` |
| **Core UI, Behaviors, Motion, TUI & Tooling** | `x/ui/{behaviors,motion,store,tui,workbench,vocab}`, `x/tooling/*`, `cmd/*` | Declarative `@view`/`@state`, closed-form damped springs, CSS Grid solver, terminal `CellBuffer`, and 100% Pure-Kova `kova-ui`, `kova_ui_sim`, and `kova_ui_dev_host` binaries (zero `yyjson`) |

## 3. Web / Wasm Runtime Package (`web/runtime/`)

- `@kova-pl/ui-web-runtime` (`web/runtime/package.json`): Web uses the same `SceneCore`-derived `RenderTape` in a self-drawn WebGPU or Canvas2D path; it does not emit HTML DOM as rendered output. Zero-dependency ESM modules provide the Web Agent semantic bridge (`kova-ui-agent.mjs`), WebGPU/WebGL2 WGSL shader surface (`kova-ui-shader.mjs`), and virtual accessibility (`kova-ui-a11y.mjs`).

## 4. Thin Native C/C++20 and ObjC++ PAL & 5-OS Host Shells (`<= 9,458 LOC` Ratchet)

| Target | Path | Role & Budget Constraint |
| :--- | :--- | :--- |
| `kova_ui` | `src/pal/*` + Pure-Kova `@export` `.o` archives | Stateless platform raster & glyph shaping PAL (`CoreGraphics`/`CoreText` on Apple, `Direct2D`/`DirectWrite` on Windows, `Cairo`/`Pango` on Linux) + `sys_pal.c`; zero `src/ui/`, zero `ICU`, zero `yyjson` |

The PAL and host ratchet is measured by `scripts/check_decpp_budget.py`. Existing native code is retained as a thin compatibility shell while new UI behavior stays in Pure-Kova.
| `kova_ui_host_*` | `src/ui_host/{macos,ios,win32,gtk4,android,gpui}/*` | Thin native OS window/input/IME shells & 5-OS `VirtualAX` bridges (`NSAccessibilityElement`, `UIAccessibilityElement`, Win32 UIA, GTK4 AT-SPI, Android `AccessibilityNodeProvider` JNI) |

The PAL and host ratchet is measured by `scripts/check_decpp_budget.py`. Existing native code is retained as a thin compatibility shell while new UI behavior stays in Pure-Kova.
