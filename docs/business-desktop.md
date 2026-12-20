# macOS 业务桌面示例

[业务进程](../examples/business_desktop/main.kova) 和 [AppKit 窗口](../examples/business_desktop/Inbox.swift) 各自有独立事件循环。Kova 管理消息数量、表单状态、活动记录索引和任务，Swift 负责原生控件布局、输入转发与显示。进程间通过私有标准输入输出管道传递单行命令和带序号的帧。示例使用本地数据，退出时清空，适合观察挂载、取消和重入时的实际行为。

## 运行

使用 M13 stage3 编译器和配套 SDK，在 UI 仓库根目录执行。需要 macOS 图形会话和 Xcode 命令行工具。

```sh
kova build --release -Dnative=false -Dobjects=false -Dtools=false -Dbusiness=true
swiftc -swift-version 5 examples/business_desktop/Inbox.swift examples/business_desktop/main.swift -o kova-out/bin/Inbox
kova-out/bin/Inbox "$PWD/kova-out/bin/business_desktop"
```

`-Dnative=false` 关闭 UI 仓库默认的 CMake 构建。窗口由上一条 `swiftc` 命令单独生成。业务进程只导入公开的 Kova 库。macOS 下 `x.ui.desktop_native` 的现成窗口实现仍然是占位入口，桌面示例采用独立 AppKit 适配器。这里验证的是 AppKit 显示与 Kova 状态之间的交互。C++ 宿主、KView VM、RenderTape、GPU、输入法合成及系统级按键路由需要各自验收。

## 操作

- 点击 **Refresh**，后台逐条扫描本地生成的 1,000 条通知。结果只在收到 `pump` 时返回界面。每帧最多访问 4 个请求。连续点击会取消旧请求，已提交的新请求拥有提交权。点击 **Reopen** 立即退役原收件箱并挂载初始值为零的新实例。表单与活动记录仍然存活。
- **Profile** 使用 `UiScope.state`、`text_field`、`button` 与 `bound_text`。原生编辑器持有尚未提交的文字。回车或点击 **Save** 时，窗口转发一次编辑和一次保存动作。Kova 校验 1–32 字节的 UTF-8 名称，拒绝首尾 ASCII 空白或控制字节。空值与超长输入不会覆盖上次成功保存的名称。点击 **Restore** 可以恢复它。
- **Activity** 对 100,000 条由三个文本模板生成的活动记录进行测量。每个事件有独立键。初始化时由 `measure_rows` 根据工作量选择串行或并行，测量失败后重试串行版本。UI 线程将高度和键写入 `VariableVirtualList`。点击 **Previous** 或 **Next** 移动一个视口。只有与当前视口相交的行跨进程传输。窗口复用固定数量的标签。
- 关闭窗口时先向 Kova 发送退出命令。Kova 撤销挂载后，在退出阶段等候所有请求结算，再销毁任务和作用域。常规帧不调用阻塞式 `settle`。

## 可复验的证据

```sh
kova run examples/business_desktop/test_activity.kova --verify-llvm --sanitize=mem
python3 tests/pure_kova/test_dogfood_u16_workspace.kova kova-out/business-report
```

报告路径应为新目录。可用 `--app /absolute/path/to/business_desktop` 指向独立构建的业务进程。验证程序分两次启动 AppKit 和业务进程，使用真实 `NSTextView` 插入文本，并通过 `NSButton.performClick` 触发操作。它断言空值校验、Unicode 名称保存、无效输入后的恢复、翻页范围、未结算时卸载以及连续刷新。最终值应为 40。输出包含每次启动的帧日志、应用视图 PNG 和 SHA-256 摘要。PNG 仅捕获当前窗口的内容视图，不采集桌面。

每轮跳过前两次翻页，再记录 24 次交替翻页。计时从发送 AppKit 控件动作开始，经过 Kova 视口计算、管道和 AppKit 控件更新，截止到 `displayIfNeeded()` 返回。未计按钮按压动画和屏幕扫描输出。该数字只描述这个固定数据集的翻页路径，不代表整个框架的帧时间。

### 一次实测

macOS 27.0.1 arm64，在并行构建其他目标时，从 UI 提交 `9a6f2ce9c4d6e7acb6cbfb861228000f69e50686` 导出的源码单独按上面的模块命令构建 Release。验证时工作区版本为 `cab2ade`，示例和验证脚本与导出的版本一致。两次启动均在第 39 帧完成，内容截图同为 1400 × 1200，48 次翻页中位数 2.005 ms。两次首帧耗时分别约 416 ms 和 113 ms，起点为创建验证实例后的窗口设置之前。索引初始化期间出现过约 16–25 ms 的 carrier stalled 警告。加载阶段的同步测量与后台调度还值得单独分析。数据来自本轮运行，未做跨版本性能对照。

| SHA-256 | 对象 |
|---|---|
| `7817d79e93598a76d49a48c2b1773d44c61fc78af2204788b218569fed4c780b` | M13 stage3 编译器 |
| `ec425baf7a708283dc71ece3a1a24770921248b5e6c57cfd96db81fd4efad2b7` | Kova 业务进程 |
| `72b9943d2024575aebaf23aeeee23118408cfa6d3199f6c3d8ee347b0a90f478` | AppKit 验证宿主 |
| `6a6a7210331914899287c8bc29e767d3723fd174c6fcf6c4445fb7b59fed992b` | 两次窗口内容截图 |
