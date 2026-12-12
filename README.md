<p><a href="https://github.com/kova-pl/kova"><img src="https://raw.githubusercontent.com/kova-pl/kova/main/assets/brand/kova-logo.svg" alt="Kova" width="44" /></a></p>

# kova-pl/ui

> **Experimental:** Kova and its ecosystem packages are under active early development. APIs, syntax, tooling, and binary formats may change without notice and are not yet recommended for production use.

Pure-Kova user-interface framework, high-performance self-drawn surfaces (`x.ui.surfaces`), streaming Agent views (`x.ui.agent_views`), and thin C11 native platform host runtime for the Kova programming language.

## Architecture Highlights

- **100% Pure-Kova Core & Tooling (`x/**`, `cmd/**`)**: Declarative `@view`/`@state` reactive graph, dual-tier text layout cache with Pure-Kova Unicode UAX #9/#14/#29 segmentation (zero ICU), unified 2D `RenderTape` & `MonoGrid` scroll-blit surfaces, `SceneCore` + `VirtualAxSubtree` 64-bit CDP loop, and Pure-Kova `kova-ui` / `kova_ui_sim` / `kova_ui_dev_host` CLIs (zero `yyjson`).
- **General Self-Drawn Surfaces (`x.ui.surfaces`) & Agent Specializations (`x.ui.agent_views`)**: `VariableVirtualList`, `MonoCodeSurface`, `DiffSurface`, single-canvas `RichDocumentSurface`, `RichInputSurface`, `TimelineLaneSurface`, `SceneAnnotationOverlay`, and `WaveformStripSurface` powering `StreamingMarkdownView`, `AgentTimeline` (`< 1.0 ms` p99 at 4K@120Hz), `StreamingPatchCard`, `AgentPromptComposer`, `AgentTraceWaterfall`, and `ComputerUseOverlay`.
- **Frozen C11 Host ABI & Thin 5-OS Shells**: Native C/C++/ObjC++ is ratcheted by `scripts/check_decpp_budget.py --strict` (`src/ <= 5,800 LOC`, `src/ui/ = 0`, `third_party/yyjson = 0`) across macOS AppKit, iOS UIKit, Windows Win32/Direct2D, Linux GTK4/Cairo/Pango, Android JNI, and GPUI/Web/Wasm.

See [Scope-bound hybrid components](docs/application-and-hybrid.md) for typed services, bounded work, native input overlays and executable examples.

## Desktop Build & Verification

Run the desktop build from the repository root with a compatible Kova SDK
(dev/0.4.6 dialect). Keep the compiler and SDK on the same version.

```sh
export PATH="$KOVA_SDK_DIR/bin:$PATH"
kova build --release
python3 scripts/run_sdk_ctests.py --test-dir build
```

[`mod.kova`](mod.kova) declares the CLI, simulator, dev host, system PAL
and C ABI object exports. The default desktop graph installs these under
`kova-out/bin` and `kova-out/obj` before invoking CMake for native libraries,
platform hosts and CTest adapters in `build/`. Run `kova build --release`
after changing Kova sources. Use `kova build --release -Dnative=false`
to skip the CMake stage. A host C compiler is still required for the tools.

Run `scripts/test.sh` for the build, dependency budgets, SDK tests and
simulator verification. Apple mobile and Android packaging keep their
platform-specific entry points.

See [ARCHITECTURE.md](./ARCHITECTURE.md) for package layering and native PAL boundaries.

## Governance & Licensing

Original Kova code and documentation are available under [Apache 2.0](./LICENSE-APACHE) or [MIT](./LICENSE-MIT) at your option (`Apache-2.0 OR MIT`). See [LICENSE](./LICENSE).
See the [governance](https://github.com/kova-pl/.github/blob/main/GOVERNANCE.md), [contribution guide](https://github.com/kova-pl/.github/blob/main/CONTRIBUTING.md), [AI policy](https://github.com/kova-pl/.github/blob/main/AI_POLICY.md), and [trademark and brand artwork policy](https://github.com/kova-pl/.github/blob/main/TRADEMARK.md).

Third-party components and data files retain their original licenses; see [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md).
