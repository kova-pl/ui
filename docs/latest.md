# 最新请求与宿主帧循环

## 业务页面

`jobs.bind(scope, initial)` 返回 `Refresh[T]`。把提交逻辑提取成函数时可以按下面的签名传参。调用方写 `submit_filter(mut jobs, target, scope, request)`，并在接收成功后清除请求。`clear` 由页面定义，通过 `scope.dispatch` 把请求重置为空字符串。完整的[独立消费测试](../tests/pure_kova/test_public_filter.kova)演示了用户提交后继续编辑、请求合并和卸载重挂。

```kova
import x.ui.refresh.{Refresh, RefreshHost}

@io
fn submit_filter(mut jobs: RefreshHost[i64], target: Refresh[i64],
                 scope: UiScope, request: State[String]) -> bool {
    let filter = scope.read(request.signal()) ?? ""
    if filter == "" { return false }
    if !jobs.run_latest(target, Fetch { filter: filter }) { return false }
    clear(scope, request)
    return true
}
```

## 最小可运行示例

常规图形页面用 `RefreshHost` 将异步结果写回 [UiScope](binding.md) 的类型化状态。下面是可运行的完整程序，输出 `Unread 42`。可在 UI 仓库新建一个目录，将示例保存为其中的 `main.kova`，然后在仓库根目录执行 `kova run 目录名/main.kova --verify-llvm`。

按钮事件只表达请求。宿主在事件结束后通过 `scope.read(requested.signal())` 读取请求标记并提交任务，成功后才清除标记。这里用布尔状态合并同一帧内的多次点击。若需携带不同参数，可以保存最后一次输入和一个待提交标记。拒收后保留标记并在下一帧创建新作业，不能再次移交已经被消费的作业。

```kova
package main

import std.task.{monotonic_now_ns}
import x.ui.{ReactiveGraph, WriteCtx}
import x.ui.binding.{UiScope, EventCtx}
import x.ui.refresh.{RefreshHost}
import x.ui.task_owner.{OwnerJob}
import x.ui.view.{button}

struct Fetch { count: i64 }

impl OwnerJob for Fetch {
    type Output = i64
    @io
    fn run(move self) -> Option[i64] { return Some(self.count) }
}

@io
fn inbox(write: WriteCtx) {
    let scope = UiScope.mount(write)
    defer scope.close()
    let mut jobs = RefreshHost[i64].new(2, 8)
    defer jobs.destroy()
    let unread = jobs.bind(scope, 0)
    let requested = scope.state(false)
    let refresh = button("Refresh", scope.action(|ctx: EventCtx| {
        let _ = ctx.set(requested, true)
    }))

    // Only the demo drives the button and frames itself.
    let Some(click) = refresh.on_click else { assert(false) }
    click()
    click()
    let deadline = monotonic_now_ns() + 5000000000
    while true {
        assert(monotonic_now_ns() < deadline)
        if scope.read(requested.signal()) ?? false {
            if jobs.run_latest(unread, Fetch { count: 42 }) {
                let _ = scope.dispatch(|ctx: EventCtx| { let _ = ctx.set(requested, false) })
            }
        }
        let _ = jobs.frame(4)
        if jobs.pending() == 0 && !(scope.read(requested.signal()) ?? false) { break }
    }
    let count = scope.read(unread.state.signal()) ?? -1
    assert_eq(count, 42)
    println(f"Unread {count}")
    assert(jobs.shutdown(5000000000))
}

fn main() {
    let mut graph = ReactiveGraph.create()
    defer graph.destroy()
    graph.with_write(|write: WriteCtx| { inbox(write) })
}
```

示例为了独立运行而主动触发两次点击并循环推进。真实窗口由事件循环调用按钮，每帧只执行循环体中的一次请求检查和一次 `jobs.frame(4)`，不要在绘制回调中用循环等待。图形宿主持有整个窗口共用的 `RefreshHost`，只在窗口退出时关闭它。单个页面只需要关闭自己的 `scope`。

视图使用 `unread.state.rx()`，事件中用 `ctx.get(unread.state)` 读取。每次绑定都创建独立请求键。新请求覆盖相同绑定的旧请求。关闭 `scope` 立即使旧绑定无法再提交或写回。业务不需要保存任务句柄或等待工作线程。

宿主在响应式计算之外，每帧调用一次 `let delivered = jobs.frame(4)`。这里最多轮询四个挂载槽和四个待处理任务。扫描到关闭的挂载时会请求取消，已完成的关闭挂载也不会收到旧回复。返回值统计已派发更新，包含新旧值相等的情形。刷新任务需要持有 `Send` 数据，结果需要满足 `Bindable + Send + Copy`。

类型化页面状态可以直接保存 `String`，但当前编译器的 `String` 不实现 `Copy`。因此 `RefreshHost[String]` 和 `Latest[String]` 会被拒绝。计数、状态码等可以用 `i64` 传回，再由界面格式化为文本。需要独占结果时请改用 [TaskOwner](task-owner.md) 的同步借用接口。保持宿主和 UI 借用数据所在内存域存活，直至所有使用者退出。

`run_latest` 要求对宿主的独占可变访问。请在宿主处理输入事件时调用，例如 [桌面示例](../examples/business_desktop/main.kova)。保留的 `scope.action` 闭包可以通过事件状态表达刷新请求，由宿主在下一帧提交。不要在该闭包中保留宿主的可变借用。

退出时用 `jobs.shutdown(5000000000)` 关闭接纳、取消仍在处理的工作并最多等待五秒。返回 `false` 时保持宿主存活并重试。成功后用 `jobs.destroy()` 释放宿主，不能在图形帧里阻塞等待。实际测试见 [test_refresh.kova](../tests/pure_kova/test_refresh.kova)。

## 自定义宿主和终端程序

同一页面可能同时刷新未读数和在线人数。每项各用一个挂载 ID，整个窗口共用一个 `Latest[i64]`。不同 ID 的作业互不覆盖。宿主保留任务池直到窗口退出。不要在每个列表项里创建线程池。

```kova
import x.ui.latest.{Latest}
import x.ui.task_owner.{OwnerJob}

struct Fetch { count: i64 }

impl OwnerJob for Fetch {
    type Output = i64

    @io
    fn run(move self) -> Option[i64] {
        return Some(self.count)
    }
}

fn main() {
    let mut jobs = Latest[i64].new(2, 8)
    defer jobs.destroy()
    let id = jobs.mount(0)
    if !jobs.run_latest(id, Fetch { count: 42 }) {
        println("Retry later")
    }
    assert(jobs.settle(5000000000))
    let value = jobs.value(id) ?? 0
    println(f"{value}")
    assert(jobs.unmount(id))
}
```

上面是终端程序。图形窗口要在 UI 线程的帧边界执行以下操作，完成回调只在当前帧临时传入。

```kova
let applied = jobs.frame(4, |target, count| {
    if target.equals(id) {
        let _ = scope.dispatch(|ctx| { let _ = ctx.set(unread, count) })
    }
})
```

- `Latest[T]` 需要 `T: Copy + Send`。可独占资源的结果使用 [TaskOwner](task-owner.md) 的同步借用接口。作业实现 `OwnerJob[Output = T] + Send`，可以持有带同步析构的唯一资源。UI 上下文留在主线程。
- `run_latest` 即使拒收也消费作业。拒收不撤销先前请求。成功入队才更新版本并向同一挂载的旧任务请求取消。取消是协作式的，未及时退出的旧作业仍无法写回。新作业返回 `None` 保留当前值并让旧请求失效。业务错误需要显示时可把状态码作为结果的一部分传回。
- `frame(4, publish)` 最多访问四个请求，未完成的放回队尾。返回本次发布数量。只有新发布的快照调用一次 `publish`，该回调不能挂起。预算限制访问次数，不限制回调自身耗时。额度包括取消中、已完成但尚未收集的请求。
- `unmount(id)` 立即使旧 ID 失效并请求取消，不阻塞。重挂要用新 ID。即使窗口停止绘制，宿主也必须继续收集直至 `pending() == 0`。只有在所有 ID 均卸载并结算后才调用 `destroy()`。
- `settle(timeout_ns)` 用于终端和退出阶段。它等待专用工作池并把最新值写入 `value(id)`，不会调用帧回调。超时保留资源，稍后重试或继续按帧收集。不要在普通图形帧等待。

[交互式收件箱](inbox.md) 展示重挂和连续提交。[原生用例](../tests/pure_kova/test_latest.kova) 在任务真正进入等待后执行替换和卸载，检查取消、拒收释放、预算和过期回复。
