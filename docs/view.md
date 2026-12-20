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
python3 -B tests/pure_kova/test_ui_kit_full_showcase.kova ./kova-out/bin/kova-ui examples/showcase "$KOVA_BIN"
python3 -B tests/pure_kova/test_ui_kit_showcase.kova ./kova-out/bin/kova-ui examples/showcase "$KOVA_BIN"
```

`kova_showcase_app` follows the exported ViewHIR tree from the root. It
checks the title default, labels, typography, layout, theme slots, input
binding, shader and all eight event targets. The packaged KView module
must contain the same labels, callback names and shader source. The
canvas host must include the root light and dark background colors and
omit component markup, DOM handlers and atomic CSS. The native preview
checks resolved input colors and exercises count, toggle, all three
surface choices and note editing on the mounted graph.

`kova_showcase_canvas` also checks ViewHIR round-tripping and browser
module publication. A repeated build must preserve the KView module's
modification time. A separate cache must produce the same module bytes.
Both checks start the development host once and run the native event
sequence. Browser rendering and GPU frame timing require separate
measurements.

[The web architecture](../ARCHITECTURE.md) uses a canvas for drawing.
KOV-1752 ([#269](https://github.com/kova-pl/ui/pull/269)) removed the
DOM renderer and the CLI's `--emit-resume-fixture` command. To compare
an archived SSR export against the former markup and CSS contract,
run `python3 tests/pure_kova/test_ui_kit_full_showcase.kova path/to/old/export`. That
historical check applies only to exports made before #269.

### 验证绑定文字

在宿主调用 `frame.flush_frame()` 后，可以从节点读取实际绑定的信号。
下面的例子使用[筛选页](../tests/pure_kova/test_public_filter.kova)的第四个子节点。
`text.initial` 只表示初始值。这里遇到静态文本或失效绑定就返回 None，避免测试误通过。

```kova
fn visible_title(frame: WriteCtx, page: UiNode) -> Option[String] {
    let node = page.children.get(3) ?? { return None }
    let text = node.text ?? { return None }
    return match text.binding {
        .Signal(id) => frame.peek_str(id),
        _ => None,
    }
}
```

在测试里断言 `(visible_title(frame, page) ?? "") == "Users (2)"`。
这能验证节点接到了正确的值。字形绘制和遮挡仍需窗口或像素测试。
