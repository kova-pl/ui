# 宿主订阅回调的作用域

在 UI 线程的写入阶段，把绑定成功时返回的 `SubscriptionBindingInfo` 随事件保存。处理事件时传回该快照和当前的 `WriteCtx`。如果改用处理时最新的绑定，框架将无法识别延迟到达的旧事件。

```kova
let handled = group.with_callback(write, info, |owner| -> bool {
    if should_close { return owner.request_close(write) }
    return false
})
```

- `None` 表示未进入回调。外来图、同代的兄弟订阅、已被替换的绑定和正在关闭的订阅都会被拒绝。
- `Some(result)` 保留处理器的返回值。例中 `Some(false)` 表示处理器运行了，没有新发起关闭。返回 `Result[T, E]` 时，业务错误以 `Some(Err(e))` 交给调用者。
- `request_close` 立即阻止新回调，实际注销和子 Owner 释放由最外层回调退出时执行。提前返回也会退出当前作用域。仍由宿主在卸载时对尚未关闭的组调用 `close`，最终用原图的写入上下文执行 `destroy`。
- 处理器通过 `@no_suspend fn(mut SubscriptionOwnerGroup) -> R` 借用组。等待、直接调用可能执行用户清理逻辑的 `close` 都会被拒绝。需要后台工作的事件先返回请求，再在作用域外调度任务。不要将 `WriteCtx` 保存到后台任务。
- `begin_callback` 和 `end_callback` 保留给需要跨宿主接口成对进出的适配器。普通处理器使用 `with_callback`，无需维护深度或令牌。这个接口处理同步的宿主事件，响应式订阅的 `on_pull` 和 `on_value` 仍用 `SubscriptionCallbackAction` 表达关闭。

## 复验

从 UI 仓库根目录运行，`KOVA_BIN` 指向支持可变借用回调的 M11.5 或后续实验工具链。测试无需视图或渲染宿主。

```sh
"$KOVA_BIN" run --verify-llvm --sanitize=mem tests/pure_kova/test_subscription_owner_scope.kova
"$KOVA_BIN" run --verify-llvm --sanitize=mem tests/pure_kova/test_subscription_owner_rollback.kova
python3 tests/pure_kova/test_subscription_owner_scope.kova "$KOVA_BIN"
```

作用域测试检查实际图中的活跃 Owner、节点、绑定数量回到基线。它还覆盖内层请求关闭后外层仍能访问子 Owner、退出后只释放一次，以及错误返回与未执行的区别。
