<p><a href="https://github.com/kova-pl/kova"><img src="https://raw.githubusercontent.com/kova-pl/kova/main/assets/brand/kova-logo.svg" alt="Kova" width="44" /></a></p>

# kova-pl/ui

> **Experimental:** Kova and its ecosystem packages are under active early development. APIs, syntax, tooling, and binary formats may change without notice and are not yet recommended for production use.

Pure-Kova user-interface framework, 0-unsafe layout engine, WebGPU SDF rendering runtime, and thin C11 native platform host for the Kova programming language.

## Pure-Kova 5-Package Architecture

Kova UI is built around five Pure-Kova core packages (with domain extensions in `x/ui/*` and `x/infra/*`):

| Package | Path | Responsibility |
| :--- | :--- | :--- |
| `x.ui` | `x/ui/*.kova` | Declarative `@view`/`@state`, `UiNode`, `Rx`, `ReactiveGraph`, `Style`, `Controller` |
| `x.ui.store` | `x/ui/store/*.kova` | Typed `Store`/`Lens`, `StoreVec`, and **0-unsafe** CSS Grid & Flex layout solver (`GridWorkspace`) |
| `x.ui.motion` | `x/ui/motion/spring.kova` | Closed-form analytical damped spring physics & `DIRTY_COMPOSITE` scheduler |
| `x.ui.gpu_view` | `x/ui/gpu_view.kova` | Host-mounted native & WebGPU SDF declarative surface (`GpuView`) & `DisplayList` lowering |
| `x.ui.behaviors` | `x/ui/behaviors/*.kova` | Headless behavior state machines (`combobox`, `disclosure`, `focus`, `form`, `listbox`, `popup`, `slider`, `splitter`, `text_input`, `toast`) |

Additional Pure-Kova packages include `x.ui.tui` (terminal `CellBuffer` and headless TUI runner), `x.ui.workbench` (`VirtualDataTable`, `DockArea`, `CodeEditor`, `DiffView`), and `x.ui.vocab` (deterministic component and agent vocabulary).

## Key Capabilities

- **`@state` Stores & `HotSerializable` Reload**: Annotating a state struct with `@state` generates `<Name>Store` projections and FNV-1a layout fingerprints (`HotSerializable`) for safe live reloads that preserve the active session on compile errors.
- **0-Unsafe CSS Grid & Fine-Grained Lenses**: `GridWorkspace` solves CSS Grid tracks and placements in Pure Kova without `unsafe` blocks, paired with per-leaf `Lens` signals and `store_batch` updates.
- **WebGPU SDF & Native Thin Hosts**: Signed-distance-field rendering via `kova-ui-shader.mjs` (WebGPU/WebGL2 WGSL) and a thin C11 Host ABI across macOS AppKit, iOS UIKit, Windows Win32/Direct2D, Linux GTK4, and Android JNI.
- **`kova-studio` Single-Page HTML Storybook**: Zero-bundler Pure-Kova component preview and theme/layout inspector exported as a self-contained single-page HTML Storybook.
- **Agent-Ready CLI & Headless Sim**: Pure-Kova `kova-ui` CLI (`check`, `dev`, `sim`, `verify`, `build`, `package`, `vocab`, `evidence`) with deterministic ViewHIR tracing and semantic `snapshot`/`query`/`act`/`commands` inspection.

## Quick Start

Consume the Kova SDK via `KOVA_SDK_DIR` and build the Pure-Kova tools and UI targets:

```sh
export PATH="$KOVA_SDK_DIR/bin:$PATH"
kova build --release -Dnative=false
export PATH="$PWD/kova-out/bin:$PATH"

kova-ui check examples/hello.kova --emit-view-hir=kova-out/view.jsonl
kova-ui sim --trace kova-out/view.jsonl
kova-ui dev examples/hello.kova
```

For full native desktop builds (including the thin C11 host adapters):

```sh
kova build --release
ctest --test-dir build --output-on-failure --no-tests=error
```

See [ARCHITECTURE.md](./ARCHITECTURE.md) for package layering and native PAL boundaries, and read the UI chapter in [`kova-pl/docs`](https://github.com/kova-pl/docs).

## Governance & Licensing

Original Kova code and documentation are available under [Apache 2.0](./LICENSE-APACHE) or [MIT](./LICENSE-MIT) at your option (`Apache-2.0 OR MIT`). See [LICENSE](./LICENSE).
See the [governance](https://github.com/kova-pl/.github/blob/main/GOVERNANCE.md), [contribution guide](https://github.com/kova-pl/.github/blob/main/CONTRIBUTING.md), [AI policy](https://github.com/kova-pl/.github/blob/main/AI_POLICY.md), and [trademark and brand artwork policy](https://github.com/kova-pl/.github/blob/main/TRADEMARK.md).

Third-party components and data files retain their original licenses; see [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md).
