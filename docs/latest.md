# 最新请求与宿主帧循环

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
