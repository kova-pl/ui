# `kova-pl/ui` Pure-Kova UI & Independent App SDK Architecture

`kova-pl/ui` implements a **Pure-Kova-first, strictly budgeted native PAL/OS-shell and bounded Rust-kernel** architecture (`P-KOV-166` De-C++ Wave 2). The UI has one authoritative, forward-only path from its declarative semantic tree through scene computation to platform output. Layout, reactive scheduling, text caching, UAX #9/#14/#29 Unicode segmentation, 2D vector command recording/damage/hit-testing, self-drawn surfaces, streaming Agent views, and VirtualAX/CDP projection run in **100% Pure Kova** (`x/**`). The rendering-independent App SDK lives separately in `x/app/**`. Native C/C++20 and ObjC++ are confined to thin OS widget shells (`src/ui_host/*`), stateless OS raster/shaping PAL backends (`src/pal/*`), and backend-agnostic C99 image/ABI shims (`pal/*`). Mature, spec-heavy Rust algorithmic kernels (`native/i18n_backend`, `native/svg_backend`) sit cleanly behind C11 ABIs and Pure-Kova public APIs, while `third_party/taffy_c_abi` remains a transitional, optional layout bridge with Pure-Kova layout contracts authoritative at the boundary.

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

## 4. Honest Native Footprint Budget (`<= 15,916 LOC` Total Production Native Ratchet)

All non-Kova native source and header footprints are measured and strictly capped by `scripts/check_decpp_budget.py --strict` against `scripts/decpp_budget.json` (excluding Cargo `target/` and CMake `build/` artifacts):

| Footprint Layer | Path | Language | Cap (LOC) | Role & Constraint |
| :--- | :--- | :--- | :---: | :--- |
| **OS Raster / Shaping / Sys PAL** | `src/pal/*` | C11 / C++20 / ObjC++ | `4,541` | Stateless platform raster & glyph shaping (`CoreGraphics`/`CoreText`, `Direct2D`/`DirectWrite`, `Cairo`/`Pango`), GPU offscreen replay, and `sys_pal.c`; zero `src/ui/`, `src/obs/`, `src/runtime/`, zero C/C++ ICU4C, zero `yyjson` |
| **5-OS Native Host Shells** | `src/ui_host/{macos,ios,win32,gtk4,android,apple_common}/*` | C11 / C++20 / ObjC++ | `5,598` | Thin OS window/input/IME shells & 5-OS `VirtualAX` bridges (`NSAccessibility`, `UIAccessibility`, Win32 D3D11/D2D/DComp + TSF + UIA, GTK4 AT-SPI, Android JNI). Windows converges on the single hardware-accelerated `src/ui_host/win32/` path (legacy GDI `x/pal/desktop_host_win32.kova` retired) |
| **Native Public C/C++ Headers** | `include/kova/*` | C11 / C++20 | `837` | Frozen C11/C++20 PAL, FFI, and host ABI headers (`include/kova/ui` `<= 80`, `include/kova/ui_host` `<= 126`, `include/kova/obs` `== 0`) |
| **Backend-Agnostic C99 PAL & Stubs** | `pal/*` | C99 / C11 | `2,027` | Pure C99 image codecs backend (`kova_ui_image_{abi.h,backend.c}`) and C11 ABI headers + no-op fallback stubs for SVG & i18n (`kova_ui_{svg,i18n}_{abi.h,stub.c}`) |
| **Approved Rust Kernels (`native/*`)** | `native/{i18n_backend,svg_backend}/src/*.rs` | Rust | `1,103` | Spec-heavy algorithmic kernels behind C11 ABIs (`i18n_backend` `<= 723` via ICU4X; `svg_backend` `<= 380` via `resvg`) |
| **Transitional Rust Layout Bridge** | `third_party/taffy_c_abi/src/*.rs` | Rust | `1,491` | Optional transitional Taffy C ABI wrapper (`KOVA_UI_ENABLE_TAFFY`; `third_party/yyjson` `== 0`) |
| **Freestanding Wasm Import Shim** | `web/runtime/kova-ui-pal.c` | C11 (wasm32) | `319` | Zero-WASI/zero-`env` Wasm import trampolines for `kova:web_pal` and `kova:web_gpu_offscreen` |
| **Total Production Native Cap** | `total_all_native_max` | C / C++ / ObjC++ / Rust | **`15,916`** | Hard sum across `src/` + `include/` + `pal/` + `native/` + `third_party/` + `web/runtime/*.c` |

Native test harnesses under `tests/` are capped separately (`tests_native_max <= 3,351 LOC`). Existing native shells are maintained as thin compatibility layers while all new UI behavior stays in Pure Kova (`x/**`).

## 5. Rust Algorithmic Boundary Policy & Zero-Double-Track Ratchet

- **Approved Rust Algorithmic Kernels (`native/*`)**: Mature, specification-heavy algorithmic domains where re-implementing full upstream conformance tables in Kova adds risk without architectural benefit are permitted as tightly bounded Rust `staticlib` crates under `native/` when all three rules hold:
  1. Exposed strictly behind a minimal, panic-safe C11 ABI header in `pal/` with a matching C99 fallback stub so non-Cargo builds remain valid (`KOVA_UI_ENABLE_SVG`, `KOVA_UI_ENABLE_I18N_NATIVE`).
  2. Wrapped in safe, RAII (`impl Drop`) Pure-Kova public packages (`x.ui.i18n`, `x.ui.svg`) so callers never touch raw pointers or Rust symbols.
  3. Strictly LOC-capped in `scripts/decpp_budget.json` (`native_i18n_rust_max`, `native_svg_rust_max`, `native_rust_total_max`).
  - Current approved kernels: `native/i18n_backend` (ICU4X `icu_locale`/`icu_segmenter`/`icu_collator`, replacing C/C++ ICU4C) and `native/svg_backend` (`resvg` SVG/SVGZ rasterizer).
- **Transitional / Optional Bridge (`third_party/taffy_c_abi`)**: Marked explicitly **transitional and optional** (`KOVA_UI_ENABLE_TAFFY`; not part of the default CMake `ALL` target). Pure-Kova layout contracts (`x.infra.layout.contract`) are authoritative at the boundary.
  - **Sunset criteria**: Once Pure-Kova flexbox and CSS Grid solvers achieve 100% pass rate on all `test_ui_taffy_layout.kova` parity vectors and `x/ui/layout/taffy_bridge.kova` has zero remaining callers, remove `third_party/taffy_c_abi/` and `KOVA_UI_ENABLE_TAFFY`, dropping `third_party_taffy_rust_max` and `third_party_all_native_max` to `0`.
- **Zero-Double-Track Allowlist**: `scripts/decpp_budget.json` rejects new `*_v2`/`*_v3` files and duplicate stems across layers. The three existing `x/ui/kit/{composite_forms_v2,data_grid_v2,workspace_ux_v2}.kova` modules (and their matching `tests/pure_kova/test_ui_*_v2.kova` suites) remain explicitly allowlisted because their public package paths (`x.ui.kit.*_v2`) are exported in `packages/ui-kit/mod.kova` and imported by benchmarks and regression tests; any future removal requires a coordinated package-path migration.
