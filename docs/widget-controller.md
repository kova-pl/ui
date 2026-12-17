# 控件状态与异步结果

普通页面优先通过 [UiScope 和 EventCtx](binding.md) 创建和更新状态。组件作者需要同步校验、通知或与滑块、表单等现有控件集成时，可使用 `x.ui.controller.Controller[T]`。异步请求请用 [TaskOwner](task-owner.md) 或单所有者的 `ControllerStore[T]`。

## 同步控件

下面的控件限制音量范围。回调拿到校验通过后的值。请在 UI 线程和挂载使用的内存作用域内创建和使用控件。

```kova
import std.mem.{ArenaMgr, ByteSize}
import x.ui.controller.{Controller, ChangeMeta, ChangeReason}

@pure
@no_alloc
@no_suspend
fn check_volume(value: i64, change: ChangeMeta) -> Result[void, String] {
    if value < 0 || value > 100 { return Err("volume out of range") }
    return Ok(void)
}

fn main() {
    let arena = ArenaMgr.new(ByteSize.b(65536))
    defer arena.destroy()
    with (mem: arena) {
        let control = Controller[i64].create(30, Some(check_volume), None)
        let alias = control
        let edit = ChangeMeta.programmatic(ChangeReason.InputChange, true)
        assert(alias.apply_change(80, edit).is_ok())
        assert(control.apply_change(200, edit).is_err())
        assert_eq(control.value(), 80)
        control.unmount()
        assert(alias.apply_change(20, edit).is_err())
        control.destroy()
    }
}
```

- `T` 必须是非拥有值，例如数值、`String` 或 `RangeValue`。字符串的后备存储必须覆盖使用期。向控件写入拥有析构资源的值会触发 E0713，诊断可能指向泛型实现。
- `create(initial, validate, notify)` 的通知回调是同步的。校验失败时保留原值，不触发通知。成功时先写入再通知，回调中发生的新写入优先。
- 控件副本共享同一份值和挂载状态。`unmount()` 或 `destroy()` 使所有副本拒绝写入。关闭后依然可以在原内存作用域内读取最后的值。
- 宿主负责回收内存。销毁作用域前必须释放所有保留这些副本的回调。线程约束不能替代对作用域的管理。
- `Controller[T]` 不会自动关联响应式图。需要发布更新时使用已有的 `ControlSignal[T]`，或直接选择页面的 `State[T]`。

## 异步控件

`ControllerStore[T]` 持有真实值，支持拥有析构资源的类型。UI 线程通过 `create` 获取 `ControllerId`。请求成功入队后发出 `issue_epoch(id)` 票据。结果回到 UI 线程后，用同一个 Store 调用 `commit_ticket` 或 `cancel_ticket`，每张票据结算一次。任务只携带独立输入和回复通道，不捕获控件或写入上下文。挂载失效和旧请求分别得到 `unmounted` 与 `stale_mutation`。

[同步控件用例](../tests/pure_kova/test_local_controller.kova)、[跨线程回复用例](../tests/pure_kova/test_clock_controller.kova) 和 [代际 Store 用例](../tests/pure_kova/test_controller_entity_store.kova) 覆盖这些边界。
