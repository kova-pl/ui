<p><a href="https://github.com/kova-pl/kova"><img src="https://raw.githubusercontent.com/kova-pl/kova/main/assets/brand/kova-logo.svg" alt="Kova" width="44" /></a></p>

# kova-pl/ui

> **Experimental:** Kova and its ecosystem packages are under active early development. APIs, syntax, tooling, and binary formats may change without notice and are not yet recommended for production use.

Experimental user-interface framework and rendering runtime for the Kova programming language. This repository contains Kova UI packages, the ViewHIR and KView runtime, a deterministic headless simulator, native platform host adapters, and standalone contract test fixtures (including the Python text-editing reference model).

## Independent releases

`kova-pl/ui` is an independently released Kova ecosystem repository. It consumes the
Kova compiler and runtime SDK. The core repository owns its 6-Core C
dependency set. UI, windowing, and rendering dependencies belong to the
ecosystem release. This repository owns Pure-Kova `x.ui`, headless Sim and
CDP, the Web/Wasm runtime, and the thin C11 native host ABI.

The UI package version is declared in `mod.kova`. Its `kova` field declares
the SDK version expected by the package. UI releases can advance independently
of SDK releases and must identify the SDK version they were tested against.
Native hosts and clients must match the version of the C11 ABI or wire
contract they use. The Web runtime declares its own package version in
`web/runtime/package.json`.

## Desktop build

Set `KOVA_SDK_DIR` to the installed SDK root and use its compiler for the
compiler-backed tests.

```sh
cmake -S . -B build -DKOVA_SDK_DIR="$KOVA_SDK_DIR" \
  -DKOVA_UI_KOVA_BIN="$KOVA_SDK_DIR/bin/kova"
cmake --build build
ctest --test-dir build --output-on-failure
```

The supported workbench widget package is Pure-Kova `x.ui.workbench`. The C++
workbench defaults to `OFF`. Configure with `-DKOVA_UI_BUILD_WORKBENCH=ON` to
build the legacy C++ widgets and the conformance fixtures that link them.

## Governance & Licensing

Original Kova code and documentation are available under [Apache 2.0](./LICENSE-APACHE) or [MIT](./LICENSE-MIT) at your option (`Apache-2.0 OR MIT`). See [LICENSE](./LICENSE).
See the [governance](https://github.com/kova-pl/.github/blob/main/GOVERNANCE.md), [contribution guide](https://github.com/kova-pl/.github/blob/main/CONTRIBUTING.md), [AI policy](https://github.com/kova-pl/.github/blob/main/AI_POLICY.md), and [trademark and brand artwork policy](https://github.com/kova-pl/.github/blob/main/TRADEMARK.md).

Third-party components and data files retain their original licenses; see [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md).
