<p><a href="https://github.com/kova-pl/kova"><img src="https://raw.githubusercontent.com/kova-pl/kova/main/assets/brand/kova-logo.svg" alt="Kova" width="44" /></a></p>

# kova-pl/ui

> **Experimental:** Kova and its ecosystem packages are under active early development. APIs, syntax, tooling, and binary formats may change without notice and are not yet recommended for production use.

Pure-Kova user-interface framework, high-performance self-drawn surfaces (`x.ui.surfaces`), streaming Agent views (`x.ui.agent_views`), and thin C11 native platform host runtime for the Kova programming language.

## Architecture Highlights

- **100% Pure-Kova Core & Tooling (`x/**`, `cmd/**`)**: Declarative `@view`/`@state` reactive graph, dual-tier text layout cache with Pure-Kova Unicode UAX #9/#14/#29 segmentation (zero ICU), unified 2D `RenderTape` & `MonoGrid` scroll-blit surfaces, `SceneCore` + `VirtualAxSubtree` 64-bit CDP loop, and Pure-Kova `kova-ui` / `kova_ui_sim` / `kova_ui_dev_host` CLIs (zero `yyjson`).
- **General Self-Drawn Surfaces (`x.ui.surfaces`) & Agent Specializations (`x.ui.agent_views`)**: `VariableVirtualList`, `MonoCodeSurface`, `DiffSurface`, single-canvas `RichDocumentSurface`, `RichInputSurface`, `TimelineLaneSurface`, `SceneAnnotationOverlay`, and `WaveformStripSurface` powering `StreamingMarkdownView`, `AgentTimeline` (`< 1.0 ms` p99 at 4K@120Hz), `StreamingPatchCard`, `AgentPromptComposer`, `AgentTraceWaterfall`, and `ComputerUseOverlay`.
- **Frozen C11 Host ABI & Thin 5-OS Shells**: Native C/C++/ObjC++ is ratcheted by `scripts/check_decpp_budget.py --strict` (`src/ <= 5,800 LOC`, `src/ui/ = 0`, `third_party/yyjson = 0`) across macOS AppKit, iOS UIKit, Windows Win32/Direct2D, Linux GTK4/Cairo/Pango, Android JNI, and GPUI/Web/Wasm.

## Desktop Build & Verification

Set `KOVA_SDK_DIR` to the installed Kova SDK root (`kova-pl/setup-kova`) and configure with CMake:

```sh
cmake -S . -B build -DKOVA_SDK_DIR="$KOVA_SDK_DIR" \
  -DKOVA_UI_KOVA_BIN="$KOVA_SDK_DIR/bin/kova"
cmake --build build --parallel
python3 scripts/check_decpp_budget.py --strict
ctest --test-dir build --output-on-failure
```

See [ARCHITECTURE.md](./ARCHITECTURE.md) for package layering and native PAL boundaries.

## Governance & Licensing

Original Kova code and documentation are available under [Apache 2.0](./LICENSE-APACHE) or [MIT](./LICENSE-MIT) at your option (`Apache-2.0 OR MIT`). See [LICENSE](./LICENSE).
See the [governance](https://github.com/kova-pl/.github/blob/main/GOVERNANCE.md), [contribution guide](https://github.com/kova-pl/.github/blob/main/CONTRIBUTING.md), [AI policy](https://github.com/kova-pl/.github/blob/main/AI_POLICY.md), and [trademark and brand artwork policy](https://github.com/kova-pl/.github/blob/main/TRADEMARK.md).

Third-party components and data files retain their original licenses; see [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md).
