# 用类型化状态编写页面

页面只需要宿主提供一个 `UiScope`。挂载时创建状态，事件里拿 `EventCtx` 读写，渲染时用 `.rx()` 接入[视图构造器](view.md)。下面的程序包含一个保存按钮和一个可独立运行的最小宿主。

```kova
package main

import x.ui.{ReactiveGraph, UiNode, WriteCtx}
import x.ui.binding.{EventCtx, UiScope}
import x.ui.view.{bound_text, button, column, text_field}

@io
fn editor(scope: UiScope) -> UiNode {
    let draft = scope.state("")
    let saved = scope.state("No changes")
    return column([
        text_field(draft.rx(), "Name", scope.input(|ctx: EventCtx, value: String| {
            let _ = ctx.set(draft, value)
        })),
        button("Save", scope.action(|ctx: EventCtx| {
            let name = ctx.get(draft) ?? ""
            let _ = ctx.set(saved, if name == "" { "Enter a name" } else { name })
        })),
        bound_text(saved.rx()),
    ])
}

fn main() {
    let mut graph = ReactiveGraph.create()
    defer graph.destroy()
    graph.with_write(|write: WriteCtx| {
        let scope = UiScope.mount(write)
        defer scope.close()
        let form = editor(scope)
        let field = form.children.get(0) ?? { assert(false); return }
        let save = form.children.get(1) ?? { assert(false); return }
        let edit = field.on_input ?? { assert(false); return }
        let click = save.on_click ?? { assert(false); return }
        edit("Ada")
        click()
        let mut frame = write
        let _ = frame.flush_frame()
    })
}
```

已有图形宿主只需要页面函数。窗口在挂载时调用一次 `editor(scope)`，保留节点，按输入调用回调，每帧在 UI 线程执行一次 `flush_frame()`。窗口卸载时才关闭作用域。如果视图会在函数返回后继续显示，请让宿主持有作用域，别在页面函数返回时就关闭。

## 状态读写

| 操作 | 语义 |
| --- | --- |
| `let count = scope.state(0)` | 创建属于此挂载的 `State[i64]`。内置值支持 `i64`、`f64`、`bool`、`String` |
| `count.signal()` | 生成只读的 `Signal[i64]`，适合传给展示组件 |
| `count.rx()` 或 `count.signal().rx()` | 获取同一张图使用的视图属性。其 `initial` 始终是建槽时的静态初值 |
| `ctx.get(count)` | 读可写状态，返回 `Option[i64]` |
| `ctx.read(count.signal())` | 读只读信号，返回 `Option[i64]` |
| `ctx.set(count, 3)` | 实际改变时返回 `true`。重复写相同值、外部挂载或过期事件均返回 `false` |
| `scope.dispatch(callback)` | 同步派发一次事件，返回是否进入回调。可用于宿主输入和任务完成事件 |

用 `import x.ui.binding.{State, Signal}` 在页面模型中显式声明字段。绑定自定义值时需要实现 `Bindable`，它要求值无析构，并且编解码是纯同步函数。每个类型应始终编码到同一类 `SignalValue`。普通页面用内置值即可。管理需要析构的资源时，把持有者留在宿主或控制器中，状态只保存显示值。

## 订阅

下面的函数在同一挂载内订阅未读数。

```kova
import x.ui.binding.{EventCtx, Signal, State, UiScope}

@io
fn mirror(scope: UiScope, unread: Signal[i64], title: State[String]) -> bool {
    let sub = scope.subscribe(unread, |ctx: EventCtx, n: i64| {
        let _ = ctx.set(title, f"Inbox ({n})")
    })
    return sub.is_some()
}
```

`scope.subscribe` 返回 `Option[Subscription]`。已关闭、处于计算阶段或信号属于其他挂载时返回 `None`。成功订阅在下一帧第一次收到当时的值，之后每帧合并连续变更。回调写入导致的下游更新在下一帧处理。测试或离线宿主可以用 `frame.settle()` 排空，调用方应处理超过帧数上限的错误。

订阅由挂载持有。需要提前取消时保存返回的 `Subscription` 并调用 `sub.cancel()`。首次成功取消返回 `true`。关闭整个挂载时，无需逐个取消。不要在回调内递归刷新。

## 在宿主中读取快照

事件结束后，宿主用 `scope.read(state.signal())` 读取一次最新值。它只读，不创建订阅，也不触发刷新。跨图、跨挂载、作用域已关闭、当前作用域正在派发事件或图处于计算阶段时返回 `None`。回调内部继续用 `ctx.get(state)` 或 `ctx.read(signal)`。从按钮发起后台任务的完整例子见[最新请求与宿主帧循环](latest.md)。

## 生命周期约定

- 事件及订阅回调必须同步。只在当前回调内使用 `EventCtx`。嵌套事件执行时，外层上下文暂停写入，内层退出后恢复。退出后保存的上下文不能再读写。
- `scope.close()` 可以重复调用。在回调中关闭会立刻阻止新的派发和写入，最外层回调返回时才释放图中的状态和订阅。请在响应式计算阶段之外创建、关闭挂载。
- 图、挂载、回调和长字符串必须处于有效的宿主内存域中。旧回调在作用域关闭或图销毁后会忽略输入，前提是回调自身所在的内存域仍然有效。不要把临时帧内存中的字符串保存到长期状态。
- 不向工作线程传递图、作用域或写入上下文。后台刷新使用[最新请求与宿主帧循环](latest.md)。

## 验证

```sh
kova run tests/pure_kova/test_graph_lifetime.kova --verify-llvm --sanitize=mem
kova run tests/pure_kova/test_ui_binding.kova --verify-llvm --sanitize=mem
kova run tests/pure_kova/test_ui_subscribe.kova --verify-llvm --sanitize=mem
python3 tests/pure_kova/test_ui_binding.kova "$(command -v kova)"
```
