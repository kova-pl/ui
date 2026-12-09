# `kova-pl/ui` Modular Package Architecture

`kova-pl/ui` follows a **Kova-first, C-ABI thin-host, external-SDK** architecture. The Kova compiler and core runtime are never vendored here; they are consumed exclusively via `kova-pl/setup-kova` (`KOVA_SDK_DIR`).

## 1. Pure-Kova Packages (`x/ui/*` & `mod.kova`)

| Package | Path | Responsibility |
| :--- | :--- | :--- |
| `x.ui` | `x/ui/*.kova` | Core `@view`/`@state`, `UiNode`, `Rx`, `ReactiveGraph`, `Style`, `UiClock`, `Controller`, `AgentPolicy` |
| `x.ui.gpu_view` | `x/ui/gpu_view.kova` | Host-mounted native/WebGPU surface (`GpuView`) |
| `x.ui.behaviors` | `x/ui/behaviors/*.kova` | Headless behavior state machines (`combobox`, `disclosure`, `focus`, `form`, `listbox`, `popup`, `slider`, `splitter`, `text_input`, `toast`) |
| `x.ui.motion` | `x/ui/motion/spring.kova` | Closed-form analytical spring physics & `DIRTY_COMPOSITE` scheduler |
| `x.ui.store` | `x/ui/store/*.kova` | Typed `Store`/`Lens`, `StoreVec`, CSS Grid track parser & layout solver |
| `x.ui.tui` | `x/ui/tui/*.kova` | Pure-Kova terminal `CellBuffer`, VT input parser & headless TUI runner |
| `x.ui.workbench` | `x/ui/workbench/*.kova` | Pure-Kova IDE widgets (`VirtualDataTable`, `DockArea`, `CodeEditor`, `DiffView`, `Window`) |
| `x.ui.vocab` | `x/ui/vocab.kova` | Single-source-of-truth `kova.ui.vocab.v1` specification (generates CLI header at build time) |

## 2. Web / Wasm Runtime Package (`web/runtime/`)

- `@kova-pl/ui-web-runtime` (`web/runtime/package.json`): Zero-dependency ESM modules for SSR resumable hydration (`kova-ui-resume.mjs`), Web Agent semantic bridge (`kova-ui-agent.mjs`), WebGPU/WebGL2 WGSL shader surface (`kova-ui-shader.mjs`), and virtual accessibility (`kova-ui-a11y.mjs`).

## 3. Native C/C++ Targets & Optional Subpackages

| Target / Package | Path | Role & Build Flag |
| :--- | :--- | :--- |
| `kova::obs` (`kova_obs`) | `packages/kova_obs/` | Standalone UI-independent JSONL `AgentStreamSink` |
| `kova_kview_rt` | `src/runtime/` + `third_party/monocypher/` | Signed `.kview` bytecode VM, view budget/egress sandbox, Monocypher Ed25519 verifier |
| `kova_view_backend` | `src/view_backend/` + `third_party/yyjson/` | `ViewHIR`, SSR HTML emitter, WGSL subset validator, `AgentSchema`, `.kview` wire/verifier |
| `kova_ui` | `src/ui/` | Core native layout pipeline, Cairo/Pango offscreen canvas, platform text shaping, `AgentBridge`, `SimWindow`, and C ABI boundary (`include/kova/ffi/kova_ui_host_abi.h`) |
| `kova::ui_host_*` | `src/ui_host/` + `cmake/KovaUiHosts.cmake` | Thin native platform shells (`macos`, `ios`, `win32`, `gtk4`, `android`, `gpui`) |
| `kova::ui_workbench` | `packages/kova_ui_workbench/` | Optional C++ workbench compatibility package (`-DKOVA_UI_BUILD_WORKBENCH=ON/OFF`) |
| `kova::ui_host_tui` | `packages/kova_ui_host_tui/` | Optional C++ TUI host adapter (`-DKOVA_UI_BUILD_TUI=ON/OFF`) |
| `kova-ui` | `tools/kova_ui/` | Developer CLI (`check`, `fmt`, `lint`, `build`, `dev`, `sim`, `verify`, `package`, `vocab`) |
