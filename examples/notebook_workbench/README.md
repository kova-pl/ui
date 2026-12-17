# 双引擎笔记本示例

使用配套的 M13 编译器和标准库。在 UI 仓库根目录运行以下入口。

```sh
kova run examples/notebook_workbench/main.kova --verify-llvm
kova run examples/notebook_workbench/test_notebook_dual_engine_core.kova --verify-llvm --sanitize=mem
kova run examples/notebook_workbench/test_notebook_workbench_and_oracle.kova --verify-llvm --sanitize=mem
```

三个入口均在进程内运行。主程序报告绘制和可访问性指标。第一个测试覆盖文本编辑、富文档虚拟列表、输入法事件和引擎切换。第二个测试逐像素比较八帧增量绘制与全量绘制，检查主题、命令面板和 100 个语义节点。这些检查没有驱动真实系统输入法或 GPU 窗口。原生窗口示例见[桌面验证说明](../../docs/business-desktop.md)。

## 业务页面

[工作台](notebook_workbench.kova)将可变字段直接放在 `NotebookWorkbenchState` 中。需要切换标签页或改变主题时，声明 `let mut wb = NotebookWorkbenchState.create()`。渲染时用 `wb.view_props(width, height)` 生成视图参数。状态仅在 UI 线程上使用，离开作用域时释放控件。需要提前结束时调用 `wb.destroy()`，之后不能继续使用它。

普通页面优先参考[绑定与订阅](../../docs/binding.md)。框架内部的 `WriteCtx`、绘制缓存和引擎存储无需交给业务页面管理。

## 引擎和编辑事务

[引擎](notebook_engines.kova)将一次编辑的草稿按值交给回调。返回的草稿决定本次提交的内容。下面的调用来自[双引擎测试](test_notebook_dual_engine_core.kova)，在已创建的 `holder` 上连续插入两段文字并只发布一次快照。测试在提交失败时触发断言，业务调用应向上层返回错误或向用户显示失败原因。

```kova
let snap1 = holder.edit_transaction(write, |initial: CodeEditBuffer| {
    let mut buf = initial
    buf.set_cursor(byte_len(buf.text()))
    buf.insert_user_text("(")
    buf.insert_user_text("x: i64")
    return buf
}) catch { assert(false); return }
```

`NotebookDualEngineSession` 持有两个引擎。切换模式需要可变会话。释放前先结束绘制结果的使用，再在图的写入回调内调用 `session.destroy(write)` 并检查结果。该调用消耗会话。引擎内部仍有手动管理的指针，不能将子控制器句柄留到会话销毁之后。
