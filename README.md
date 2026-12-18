<p><a href="https://github.com/kova-pl/kova"><img src="https://raw.githubusercontent.com/kova-pl/kova/main/assets/brand/kova-logo.svg" alt="Kova" width="44" /></a></p>

# kova-pl/ui

> **Experimental:** Kova and its ecosystem packages are under active early development. APIs, syntax, tooling, and binary formats may change without notice and are not yet recommended for production use.

Pure-Kova user-interface framework, high-performance self-drawn surfaces (`x.ui.surfaces`), streaming Agent views (`x.ui.agent_views`), and thin C11 native platform host runtime for the Kova programming language.
[UI dogfooding and acceptance guide (U1–U8)](docs/ui-dogfooding.md)


## Architecture Highlights

- **100% Pure-Kova Core & Tooling (`x/**`, `cmd/**`)**: Declarative `@view`/`@state` reactive graph, dual-tier text layout cache with Pure-Kova Unicode UAX #9/#14/#29 segmentation (zero ICU), unified 2D `RenderTape` & `MonoGrid` scroll-blit surfaces, `SceneCore` + `VirtualAxSubtree` 64-bit CDP loop, and Pure-Kova `kova-ui` / `kova_ui_sim` / `kova_ui_dev_host` CLIs (zero `yyjson`).
- **General Self-Drawn Surfaces (`x.ui.surfaces`) & Agent Specializations (`x.ui.agent_views`)**: `VariableVirtualList`, `MonoCodeSurface`, `DiffSurface`, single-canvas `RichDocumentSurface`, `RichInputSurface`, `TimelineLaneSurface`, `SceneAnnotationOverlay`, and `WaveformStripSurface` powering `StreamingMarkdownView`, `AgentTimeline`, `StreamingPatchCard`, `AgentPromptComposer`, `AgentTraceWaterfall`, and `ComputerUseOverlay`.
- **Frozen C11 Host ABI & Thin 5-OS Shells**: Native C/C++/ObjC++ is ratcheted by `scripts/check_decpp_budget.py --strict` (`src/ <= 5,800 LOC`, `src/ui/ = 0`, `third_party/yyjson = 0`) across macOS AppKit, iOS UIKit, Windows Win32/Direct2D, Linux GTK4/Cairo/Pango, Android JNI, and GPUI/Web/Wasm.

See [Scope-bound hybrid components](docs/application-and-hybrid.md) for typed services, bounded work, native input overlays and executable examples.

See [Desktop SDK v1](docs/desktop-sdk.md) for the installed consumer, capability model and native link package.

## Agent quick start

For application code, start with [typed signals and events](docs/binding.md),
[view constructors](docs/view.md) and [refresh jobs](docs/latest.md).
The [desktop example](docs/business-desktop.md) exercises all three on macOS.

The compiler still prints `0.5.0`. The development label below identifies the
source revision, not a published SDK. The macOS arm64 hash is for the Release
stage-3 executable after `scripts/verify_bootstrap.sh`. Install the SDK from
that checkout and copy `build/kova-stage3` to its `bin/kova` to reproduce it.

Use the locked `kova 0.5.1-dev-u18` (`stage1 self-hosted`, commit `31a509e26ae7907953bf3cd682dd403cb19461b5`,
binary SHA-256 `79d3df1b66f4293e012687669249c5650ffdc72eaca8ad90edb863fdd6e70906`, UI baseline
`3e60940fa1f2a023e7bfbc8a2f1bee21118a87ac`, frozen Host ABI v1 `ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702`)
compiler and SDK. Older `0.4.5` archives (`653c414a...`) are incompatible and fail on `SlotMap.insert_reserved` and
float bitcasts. From the checkout root, build the tools, write a small component and inspect its first simulated frame.

```sh
kova build --release -Dnative=false
export PATH="$PWD/kova-out/bin:$PATH"
kova-ui vocab --recipes
mkdir -p kova-out/tutorial
cd kova-out/tutorial
cat > main.kova <<'KOVA'
package main
import x.ui

@x.ui.view
pub fn hello() -> UiNode {
    return Text(TextProps { text: Rx[String].const("Welcome") })
}
fn main() -> i64 { return 0 }
KOVA
cd ../..
kova-ui check kova-out/tutorial/main.kova --emit-view-hir=kova-out/tutorial/view.jsonl
kova-ui lint kova-out/tutorial/main.kova
kova-ui sim --trace kova-out/tutorial/view.jsonl
```

Choose a host based on what you want to measure.

| Entry point | What it observes |
| --- | --- |
| `kova-ui dev` | Web preview |
| `kova-ui sim --trace` | Simulated mount operations |
| `kova-ui mcp --source kova-out/tutorial/main.kova --out kova-out/tutorial/web` | A persistent stdio session with source compilation, KVW1 readback and ViewHIR semantics |
| `kova_ui_dev_host` | Native CDP subset with DOM, focus, input, frame barriers and screenshot capture |

Configure your MCP client to launch the command above from this checkout.
Use `ui.snapshot` and `ui.commands` to inspect controls. Static text alone
can produce an empty control list. Edit Welcome to Updated, save and call
`dev.refresh`. Compare the artifact SHA-256 with the emitted file. A semantic
diff covers controls, so a text-only edit can change the artifact without
changing any controls. A compile failure preserves the live session. A
successful refresh starts a new simulated session.

For a component with controls, call `ui.query` with
`{"request":"{\"text\":\"Save\"}"}`. Select a unique ref and an advertised
action. Pass a JSON-encoded steps array in the request string, for example
`{"request":"{\"steps\":[{\"ref\":\"c1\",\"action\":\"click\"}]}"}`
to `ui.act`. Check the receipt and use `observe` with an `after` cursor.
`dev.replay` uses a fresh mount. Pass a changed node's string ID as
`entity_id` to `dev.diagnose` for a source span where available.
File precision alone cannot identify a triggering signal.

Run the executable examples from the checkout root in a Python environment
with the MCP client installed.

```sh
python3 -m pip install mcp==1.26.0
python3 scripts/test_agent_sdk.py
python3 tools/ui_dev_session/test_agent_contract.py
python3 tools/ui_dev_session/test_agent_loop_e2e.py kova-out/bin/kova_ui_dev_host
```

The SDK test creates a two-button case with an expected semantic snapshot,
edits a real source file and checks rollback. See [the case builder](scripts/test_agent_sdk.py)
for the exact input to `kova-ui verify --component view.jsonl --cases cases.json`.
Use the digest of the exact ViewHIR bytes. Each case starts independently.
The report separates simulator results from supplied rectangles, focus order
and counters. `cases_passed` alone cannot certify native rendering.
The native test starts and stops its own host, fills a textbox, clicks a
button, scrolls and checks the resulting state. Refresh stale handles from
the latest DOM. Resolve ambiguous names by backend ID. The CDP subset has
`full_browser_compatible = false` and does not execute JavaScript.

### Repair exercise for a real consumer

In [jihuayu/terminal](https://github.com/jihuayu/terminal), use
[`cmd/kova_terminal/config.kova`](https://github.com/jihuayu/terminal/blob/main/cmd/kova_terminal/config.kova)
as the baseline for a theme contrast regression. In a disposable checkout,
lower one built-in theme's foreground contrast and reproduce a failure with
`kova run cmd/kova_terminal/config.kova`. Repair the palette, rerun the
contrast check for every built-in theme and confirm the default stays
`Kova Dark`. Capture the selected theme before and after a cold start.
This is a proposed consumer exercise. Record results only after running it.

The historical KOV-622 simulated efficiency figures are withdrawn from
acceptance criteria. Workbench fixtures and simulator timings describe
their own workloads. Report device frame times, heap allocations and
edit latency only from instrumented runs with the workload and build ID.

## Desktop Build & Verification

Run the desktop build from the repository root with the locked Kova SDK
(`kova 0.5.1-dev-u18` @ `31a509e26ae7907953bf3cd682dd403cb19461b5`, binary SHA-256
`79d3df1b66f4293e012687669249c5650ffdc72eaca8ad90edb863fdd6e70906`; older `0.4.5` archive `653c414a...`
fails on `SlotMap.insert_reserved` / float bitcast). Keep the compiler and SDK on the same version.

```sh
export PATH="$KOVA_SDK_DIR/bin:$PATH"
kova build --release
python3 scripts/run_sdk_ctests.py --test-dir build
```

[`mod.kova`](mod.kova) declares the CLI, simulator, dev host, system PAL
and C ABI object exports. KView is an optional `kview_rt` target and is not
compiled or linked by default; pass `-Dkview=true` when a host imports
`x.runtime.kview_rt`. The default desktop graph installs these under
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
