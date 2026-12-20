# UI 异步状态与取消

每个 `TaskOwner[T]` 在 UI 线程独占一组可独立挂载的值。`T` 需要满足 `Send`。只有 `Copy` 值可以直接通过 `owner.value(id)` 取快照。独占结果可用 `owner.read(id, |item: Payload| -> i64 { return item.tag })` 同步读取，回调不能移走或释放借入值。新结果发布时释放旧值，已过期的结果在 pump 时释放，卸载释放当前值。后台任务可接收满足 `Send` 的快照或具备同步析构的 `@unique` 作业，返回 `Some(value)` 或 `None`。不要把 UI 上下文、局部 Manager 或可能逃逸的借用切片放进任务。共享通道等句柄必须在任务结束前保持有效。

```kova
import x.ui.task_owner.{TaskOwner, OwnerJob}
import std.task.{TaskMgr, monotonic_now_ns}
import std.time.{Deadline}

@unique
struct Value { n: i64 }

impl Drop for Value {
    fn drop(move self) { println(f"released {self.n}") }
}

impl OwnerJob for Value {
    type Output = i64
    @io
    fn run(move self) -> Option[i64] { return Some(self.n) }
}

fn main() -> i64 {
    let workers = TaskMgr.isolated(1, 4)
    defer workers.destroy()
    let mut owner = TaskOwner[i64].new(1)
    defer owner.drop()
    let id = owner.mount(10)
    let job = Value { n: 42 }
    let accepted = owner.submit(id, workers, move job)
    assert(accepted)
    assert(workers.join(Deadline.at_ns(monotonic_now_ns() + 5000000000)))
    assert_eq(owner.pump(1), 1)
    assert_eq(owner.value(id) ?? -1, 42)
    assert(owner.unmount(id))
    return 0
}
```

作业回调 `run(move self)` 最多执行一次，可将作业继续移交给其他函数。实现旧版 `run(self)` 时请改为显式 `move self`。

提交前就要决定是否移交。调用 `owner.submit(id, workers, move job)` 或 `badge.refresh(id, workers, move source)` 后，即使返回 `false`，也不能取回或再次释放原变量。CountSource.load(self, key) 只在任务执行期间借用数据源，资源依然归作业拥有。

| 场景 | 资源归属与清理 |
|---|---|
| ID 已失效或队列已满 | 提交方同步析构未运行的作业。原有已接纳任务仍可提交结果 |
| 已入队但执行前被取消 | 任务系统释放未运行的闭包。不能依赖作业函数内部的 defer 释放捕获值 |
| 运行期间取消 | 等待清理完成，先执行已注册的 defer，再释放仍持有的值。卸载后的结果不写回 |
| 正常执行 | run 接管资源，可继续移交。显式移出的字段不再由原闭包释放 |

示例用 `join` 固定断言时机，多实例测试见 [test_task_owner.kova](../tests/pure_kova/test_task_owner.kova)。实际 UI 按以下顺序工作。

1. 挂载时保存 `mount(initial)` 返回的 ID。提交时显式传入该 ID 与任务管理器。每个 ID 的最新一次成功提交使更早的结果失效。任务返回 `None` 时保留当前值。提交返回 `false` 时先前的任务仍可生效。
2. 在帧边界调用 `pump(budget)`。预算限制本次查看的请求数，返回值只统计成功写入的数量。如果使用本地任务管理器，另行调用它的 `pump` 推进任务。即使结果已入队，卸载后也不能覆盖新值。
3. `unmount(id)` 立即使该 ID 失效并请求取消，不等待清理。槽位可立即复用。继续按帧收集结果，直至 `in_flight()` 归零。`discarded()` 累计统计没有写入的已结算请求，包含旧结果、空结果、取消和失败，排除提交被拒。
4. 退出前卸载全部 ID、排空已接收任务，随后销毁 Owner、任务管理器及共享句柄。清理超时不能提前销毁仍在使用的资源。

单个计数徽标可以直接实现 [CountSource](../x/ui/async_badge.kova)，调用 `badge.refresh(id, workers, move source)`。同一徽标同时只允许一次挂载。旧任务仍在清理时可先卸载再重新挂载。

## 复验

在 UI 仓库根目录，使用匹配本分支的实验工具链运行以下命令。

```sh
"$KOVA_BIN" run --verify-llvm --sanitize=mem tests/pure_kova/test_task_owner.kova
"$KOVA_BIN" run --verify-llvm --sanitize=mem tests/pure_kova/test_async_badge.kova
python3 tests/pure_kova/test_owned_jobs.kova "$KOVA_BIN"
python3 tests/pure_kova/test_task_owner.kova "$KOVA_BIN"
```
