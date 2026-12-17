# Compose a page

Import the small constructors from `x.ui.view`. They return ordinary
`UiNode` values, so a page can mix them with any primitive from `x.ui`.

```kova
import x.ui.{Rx, Style, UiNode}
import x.ui.view.{button, column_style, label, row, text_field}

fn profile(name: Rx[String], edit: fn(String) -> void, save: fn() -> void) -> UiNode {
    return column_style(Style { gap: 12 }, [
        row([label("Profile"), button("Save", save)]),
        text_field(name, "Name", edit),
    ])
}
```

A host can pass `Rx.const("Ada")` for a static preview. For live input,
pass a reactive value and an edit callback that updates the same state.
The field forwards the new string to the callback. It does not write back
on its own.

| Constructor | Result |
| --- | --- |
| `label("Ready")` | Constant text |
| `bound_text(value)` | Text bound to an `Rx[String]` |
| `row(children)`, `column(children)` | Horizontal or vertical group |
| `row_style(style, children)`, `column_style(style, children)` | Group with a `Style`, including its gap |
| `button(title, action)`, `button_style(style, title, action)` | Clickable row with a text child and button role |
| `text_field(value, placeholder, edit)` | Text input with the text box role |

Groups preserve input order and keep their own child sequence. An empty
array is valid. A button stores a zero-argument callback for click dispatch.
Its default style is empty. For custom key handling, focus, rich content
or other properties use the underlying props or a kit control.

The view constructors run synchronously. Event handlers can outlive the
function that built the view. Keep the mount alive during dispatch and
use scoped actions when updating UI state. A host must also keep the
allocation domain of a retained node or handler alive while it is used.

Run `kova run tests/pure_kova/test_view_constructors.kova --verify-llvm --sanitize=mem`
to check nested children, field values and event dispatch.

## Mounted and exported views

In [Showcase](../examples/showcase/main.kova), `showcase_view` accepts
`Rx` properties and actions. The mounted version creates typed state via
`UiScope.mount`, calls `state.rx()`, and binds actions with
`scope.action` or `scope.input`. A deferred `scope.close()` invalidates
all those actions, including callbacks retained by the host. The native
preview invokes one such callback after closing the scope but before
destroying the graph.

The exported `@x.ui.view` entry still uses `SignalHandle` fields in its
wire schema and named callbacks for host linkage. These details belong to
that adapter. A native page can use the typed bindings directly.

### Verify the Showcase bundle

Run this from the repository root with the UI tool and compiler you built.

```sh
python3 -B tests/test_showcase_canvas.py ./kova-out/bin/kova-ui examples/showcase "$KOVA_BIN"
```

This checks ViewHIR round-tripping, the state schema, the canvas host and
its JavaScript assets. A repeated build must preserve the KView module's
modification time. A separate cache must produce the same module bytes.
It also starts the development host once and runs the native event sequence.
Browser rendering and GPU frame timing require separate measurements.

[The web architecture](../ARCHITECTURE.md) uses a canvas for drawing.
KOV-1752 ([#269](https://github.com/kova-pl/ui/pull/269)) removed the
DOM renderer and the CLI's `--emit-resume-fixture` command. Two older
tests still check that historical contract. `kova_showcase_app` expects
`app.css` and server-rendered component markup. The C++ SSR case in
`kova_wasm_ui_resume` invokes the removed command. The canvas check
runs independently and leaves both failures visible.
