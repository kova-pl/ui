# Kova UI host semantics v1

This directory is the executable contract for the five Kova UI hosts covered by
the v0.5.0 release:

- macOS / AppKit
- Windows / Win32
- Linux / GTK 4
- iOS / UIKit
- Android / Views

The contract fixes the semantic behavior that is shared by those hosts. Native
adapter code remains responsible for translating the semantics to platform
focus, accessibility, text input, file-picker, drag-and-drop, clipboard and
window-lifecycle APIs.

File grants use the `kova.authority` capability vocabulary: the `native_ui`
boundary, `fs.read`/`fs.write` actions, and absolute path or terminal `/**`
resource selectors. Dialog, drag-and-drop and clipboard acquisition only narrow
that authority.

The normative text is [host-semantics.v1.md](host-semantics.v1.md). Canonical
JSON Schemas are under [schemas/](schemas/), and five host adapters plus the
shared behavioral cases are under [fixtures/](fixtures/).

## Verify

The executable reference cases are covered by the pure-Kova suites:

```sh
KOVA_STD_DIR="$KOVA_STD_DIR" "$KOVA_BIN" test tests/pure_kova/test_component_sim_verify.kova
KOVA_STD_DIR="$KOVA_STD_DIR" "$KOVA_BIN" test tests/pure_kova/test_cdp_focus_press_guard.kova
```

The suites execute focus and accessibility assertions through the shared Kova
models. The fixture JSON and schemas remain the reviewable contract data.

The fixture suite is a reference model. It does not replace native
VoiceOver/TalkBack/Narrator/Orca certification, hardware IME testing, or an
interactive file-picker qualification run.
