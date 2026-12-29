# Kova UI 架构对标与演进设计

**结论**　保留字段信号、按键复用、Taffy 和保留式绘制。近期最有价值的改动，是让每次读取说明它影响哪个阶段，让所有输入入口复用同一次能力判定，让手势竞争有明确的失败与取消语义。编译器优先消除手写投影，等遥测证明构建成本占主导后再考虑自动分组。

以一个文件工作台贯穿全文。左侧是可重排的长目录，中间混排吸顶标题、缩略图和变高文本，右侧检查器可随时反向收起。用户能按快捷键、点菜单或让 Agent 打开同一项。三个核心断言分别是改色不测量、一次交互只执行一次、排序和复用后操作仍指向原业务对象。

## 0. 仓库基线和证据范围

2026-12-29 工作区只读抽查，HEAD 为 `ce9b3d6275a744ab9afc5964d14a8c18adc022cc`。以下路径相对仓库根。源码描述以本次读取为准，并行任务可能改变工作树。目标工具链为 `0.5.1-dev-u18`。本次是架构研究，未构建、采帧或跑性能测试，产物摘要与帧 ID 均无。历史结果、设计推论和拟议门槛分别标明。

| 层次 | 已有证据 | 设计边界 |
|---|---|---|
| 模型与依赖 | [U9–U16 验收](u9-u16-acceptance-report.md)记录两套编译器各 19/19。`x/ui/model.kova`、`x/ui/model_manager.kova` 的 `ModelHost[T]` 支持嵌套路径、惰性字段信号、小值去重和嵌套批次 A→B→A 合并。`x/ui/reactive_graph.kova` 已跟踪信号与 memo 依赖 | 回收无订阅的字段信号属于显式生命周期管理。无 GC 仍有注册、分配和回收成本 |
| 数据与异步 | `x/ui/collection.kova` 的 `Collection[K, V]` 与防 ABA 的 `ItemHandle[K]`、`x/ui/selection.kova` 的稀疏 `Selection[K]` 支持局部变更。`x/ui/resource.kova` 的 `ResourceHost[T, E]` 已有最新请求胜出、取消、卸载和结果移交 | 删除后同键重建要验代际。资源结果的独占提取不能交给可重复执行的绘制函数 |
| 构建与帧 | `x/ui/view.kova` 的 row、column、button、bound_text 等简写构造 UiNode，回调延后执行。`x/ui/style.kova` 定义 Style、颜色、字体与布局值。`x/ui/runtime/app_loop.kova` 的 `tick_frame` 先 flush，再同步布局脏标记，首帧或布局脏时计算快照，绘制分支计算损伤并提交场景 | `x/ui/layout/taffy_bridge.kova` 通过 Rust 静态库 C ABI 驱动 Flex、Grid、Block，支持测量回调。调用根快照接口不能推断所有子节点都重算 |
| 自绘与观测 | `x/ui/drawn_component.kova` 已分 `DIRTY_COMPOSITE / DIRTY_PAINT / DIRTY_LAYOUT / DIRTY_TREE`。`x/ui/incremental_oracle.kova` 的 `IncrementalChainOracle`、`x/ui/retained_recording.kova`、`x/ui/observe.kova` 覆盖分级、保留录制、版本槽、损伤与计数。U16 记录样例 RGBA8 零差异 | 自绘差分、AppFrameLoop 场景提交和原生窗口呈现是不同证据。软件全量参考通过不能证明每个 GPU 后端都通过 |
| 所有权 | [生命周期契约](ui-manager-lifecycle-contract.md)要求按类型单一所有者 `EntityStore`，同步借用，Busy 期间进 `DeferredReclaimQueue`，可安全修改时排空。UI 层零裸指针、零 unsafe、禁单元素容器逃逸 | 契约列出的迁移里程碑不能当作所有模块都已完成的证明。下文新增状态只存值、带代际 ID 或独占数据，跨挂起附 epoch，禁止保存借用 |
| Windows 外壳 | [窗口说明](window-shell.md)与 `src/ui_host/win32/window_shell_win32.cpp` 确认 C 接口、C++ 实现、静态 `kova_window_shell.lib`、静态 CRT、D3D11/D2D1、DirectComposition 和 DXGI `FLIP_SEQUENTIAL`，保留软件回退。Windows 壳持有 framebuffer，宿主场景节点数可为零 | **805 KiB 原生单文件**是题设给出的样例量级，本次未找到配套二进制和摘要。无托管 GC、静态链接、按需引入模块是值得保护的部署优势。壳还链接 PAL 与系统库，完整 UI 可带 Taffy，不能把样例外推到全功能应用 |

### 0.1 Kit 现有清单

`x/ui/kit/` 共 35 个直接子文件，下表省略 `.kova`，按使用场景归类。文件数量不代表独立组件数。

| 场景 | 文件 |
|---|---|
| 基础与组合 | kit、tokens、elements、primitives、composites、composite_forms_v2、v2_components、forms |
| 导航与工作区 | breadcrumb_bar、miller_columns、navigation、tab_workspace、workspace_ux_v2、quick_look |
| 表格、树与展示 | data_grid_v2、tree_data_grid、tree_view、virtual_grid、charts、selection_model |
| 编辑与传输 | color_picker、date_picker、inline_edit、markdown_editor、image_and_drop、transfer_queue |
| 菜单、交互与诊断 | command_history、context_menu、dialogs、hover_state、input_bindings、menu_bar、overlays、diagnostics、violation_overlay |

## 1. Flutter 最值得学习的六项设计

### 1.1 三棵树分工与两种传播边界

[Inside Flutter](https://docs.flutter.dev/resources/inside-flutter) 将短命的不可变 Widget 配置、跨构建存活的 Element 和负责几何及绘制的 RenderObject 分开。父级协调同一槽位时，类型与 key 相容才可更新原 Element。组合型 Widget 可以只展开子配置，因此三者没有逐节点一一对应关系。状态寿命由挂载身份决定，几何寿命由约束和脏标记决定。

[布局入口](https://api.flutter.dev/flutter/rendering/RenderObject/layout.html)中父级声明是否使用子尺寸。父级不依赖子尺寸、约束紧致或尺寸由父约束决定等条件允许截断向上失效。relayout boundary 是协议推导出的性质。[RepaintBoundary](https://api.flutter.dev/flutter/widgets/RepaintBoundary-class.html) 则隔离绘制录制，允许复用独立层，是否缓存纹理由引擎裁量。边界太细会增加层数、显存与合成成本。

**对 Kova**　保留现有 UiNode、布局快照和 RenderTape。给固定尺寸图表记录父级是否消费测量值，给频繁变化的光标独立绘制槽。字体变化若改变基线，必须越过原先只隔离绘制的边界。四级标记回答“做什么”，依赖边界回答“做到哪里”。

### 1.2 单遍约束与 Sliver 视口协议

普通盒子中父下发宽高区间，子返回区间内具体尺寸，父再定位。下行一次、上行一次是常见快路径。紧约束可以提前知道结果，固有尺寸探测和自定义布局会增加工作。这个模型不要求 CSS Grid 也只测一次。

[SliverConstraints](https://api.flutter.dev/flutter/rendering/SliverConstraints-class.html) 把局部滚动偏移、前序滚动长度、交叠、横轴范围、剩余绘制和缓存预算传给每一段。[SliverGeometry](https://api.flutter.dev/flutter/rendering/SliverGeometry-class.html) 分开报告总可滚动长度、实际绘制长度、推进后继的布局长度以及偏移修正。吸顶头可以继续画而少占布局流。列表按累计高度定位，网格按行定位，瀑布流另需列尾高度及跳转索引，协议本身不会生成瀑布流算法。

**对 Kova**　`x/ui/surfaces/variable_list.kova` 已有 SumTree、锚点、可见区和回收绑定，`x/ui/kit/virtual_grid.kova` 已按列数算可见范围。缺口在跨段共享预算与校正。`x/ui/scroll_domain.kova` 解决像素搬移和损伤合并，不能代替可见业务项选择。

### 1.3 触发器、意图与可执行能力

[Shortcuts 与 Actions](https://docs.flutter.dev/ui/interactivity/actions-and-shortcuts) 将 ShortcutActivator 匹配、Intent 的业务含义、焦点上下文中的 Action 实现分开。Action 可按意图判断 isEnabled，焦点遍历策略决定下一目标。复制命令在编辑器和文件列表可以有不同实现，菜单显示和键盘执行都应读取当前目标的能力。

引擎 [PointerData](https://raw.githubusercontent.com/flutter/flutter/master/engine/src/flutter/lib/ui/window/pointer_data.h) 用 `int64_t buttons` 传递按下集合，[Dart API](https://api.flutter.dev/flutter/gestures/PointerEvent/buttons.html) 暴露整数位掩码。64 位是原生传输宽度，不保证每个平台上报 64 个按钮。[PointerSignalResolver](https://api.flutter.dev/flutter/gestures/PointerSignalResolver-class.html) 在命中分发后择一处理滚轮等离散信号，避免嵌套容器重复滚动。

**对 Kova**　`x/ui/runtime/event_router.kova` 已有捕获、目标、冒泡、Tab 遍历和组合键。`x/ui/kit/input_bindings.kova` 已支持鼠标、多击、滚轮、用户覆盖与冲突查询。`x/ui/command_reg.kova` 已按焦点作用域和 `read().enabled` 筛选。应统一触发后的解析与执行复核。`x/ui/events.kova` 的 Back、Forward 和 WheelPhase 应保留，另区分变化键与当前按键集合。

### 1.4 手势竞技场

[手势分发](https://docs.flutter.dev/ui/interactivity/gestures)先确定命中路径，识别器按指针参加[竞技场](https://api.flutter.dev/flutter/gestures/GestureArenaManager-class.html)。首个接受者或最后未拒绝者胜出。关闭入场、等待判决和最终清算是不同操作。双击需要跨两次按下维护时限，长按需要定时器，方向拖动需要越过容差。Pointer capture 只决定后续事件送给谁。

**工作台推演**　空白处按下暂显框选起点，纵向越阈值且滚动可用时按设备策略让滚动胜出，撤销框选预览并取消长按。若从拖动柄开始则优先拖动。单击选择可即时预览，双击打开只提交一次。窗口失焦、节点卸载、指针取消都要释放捕获并清理计时器。散落的 `if dragging` 无法表达落败者应撤销哪些副作用。已有 `tests/pure_kova/test_w9_drag_drop_scroll_gesture.kova` 可作为兼容性起点。

### 1.5 OverlayPortal 和继承依赖

[InheritedWidget 查找](https://api.flutter.dev/flutter/widgets/BuildContext/dependOnInheritedWidgetOfExactType.html)借助 Element 维护的继承索引，以常数时间查找最近同类型值并登记依赖。更新通知仍随订阅者数量增长。[OverlayPortal](https://api.flutter.dev/flutter/widgets/OverlayPortal-class.html) 让浮层在目标 Overlay 绘制，同时继承发起点环境，寿命受发起点约束。逻辑归属、绘制顺序和可访问性挂载需要分开考虑。

**对 Kova**　`x/ui/runtime/overlay_portal.kova` 已提供层序、命中、Esc、焦点圈定和 `solve_portal_anchor`。可为菜单、Tooltip 增加来源作用域 ID。虚拟行回收时，即使几何位置仍有效，也要按来源代际关闭浮层并安全恢复焦点。

### 1.6 Impeller 的确定性与成本边界

[Impeller](https://docs.flutter.dev/perf/impeller) 将引擎着色器编译及反射尽量移到构建期，提前规划管线状态，降低首次遇到效果的编译抖动。资源上传、驱动建管线、字形生成及离屏分配仍可能拖慢首帧。DisplayList 是可回放的绘制记录，Impeller 是执行渲染的后端，二者应分层度量。

**对 Kova**　以 RenderTape 操作包围盒与损伤相交做粗裁剪，模糊半径和阴影要外扩，背景采样与混合组无法证明独立时整体重放。离屏缓存按内容版本、比例、裁剪和效果键控，设字节上限。先量首次录制、首次上传与 Present，再决定预热哪些组合。Windows 壳已能提交脏区，无法据此推断它已实现通用 GPU 着色器预编译。


## 2. SwiftUI 最值得学习的六项设计

### 2.1 Observation 与属性依赖图

[Observation](https://developer.apple.com/videos/play/wwdc2023/10149/) 通过 `@Observable` 宏为属性访问与变更插入登记逻辑，运行时根据本次 body 实际读取建立依赖。计算属性读取的底层可观察字段也能成为依赖。检查器关闭时若没有读取详情，详情变化无需唤醒它。重新打开时要重建读集并撤掉旧分支订阅。

[SwiftUI 性能模型](https://developer.apple.com/videos/play/wwdc2023/10160/)强调身份、依赖与更新成本。可以用 AttributeGraph 的属性依赖 DAG 来推演一次无环求值中的失效和按需重算。具体存储、调度、环处理属于内部实现，公开契约没有承诺整张动态图永久无环。向上报告尺寸再回写影响自身尺寸的状态，仍可能形成反馈。

**对 Kova**　`examples/dogfood_u16_workspace.kova` 中的 SEG_HEADER、SEG_FILTERS 等常量说明手写路径的成本。`x/ui/model.kova` 已有 `FieldProj`、`compose_proj` 和 `Model.field`。验收报告提到 M16 投影，源码注释又提到 M14。锁定 u18 上不能仅凭注释认定自动投影已接通。可分两步消除样板。

1. 编译器生成 `field(Root.a.b)` 的类型化路径与同步访问器，库适配现有订阅。写入仍走 host 批次，独占值使用 handoff。仅解决“读哪个字段”。
2. 构建、测量、绘制分别开启短生命周期的读集收集器，成功后替换订阅，失败保留旧集。要做到直接写 `root.a.b` 即自动登记，还需访问器插桩或受控代理，且不能把中间对象的每次导航都扩大为整棵子树订阅。

### 2.2 Environment 下发与 PreferenceKey 上报

[Environment](https://developer.apple.com/documentation/swiftui/environment) 由祖先提供默认值，局部覆盖语言、密度、主题或应用自定义快捷键上下文。[PreferenceKey](https://developer.apple.com/documentation/swiftui/preferencekey) 由子树贡献值，祖先用默认值与 reduce 合并。尺寸可以取最大值，标题可以按活动分支择一，工具栏候选项可以按业务键去重，锚点宜到共同坐标系再解析。这些是应用设计示例，不能据此推断系统工具栏的私有实现。

**对 Kova**　`x/ui/theme/theme_runtime.kova` 已按 ThemeMode、DensityMode 生成 tokens，以信号发布并抑制同值更新。扩展时让菜单继承来源窗口的环境版本，让列头上报宽度，折叠后移除贡献。按帧先收集再归约，仅对有效变化发通知。测量循环优先交给布局协议，禁止绘制中反写模型。

### 2.3 ViewModifier 和 Layout

[ViewModifier](https://developer.apple.com/documentation/swiftui/viewmodifier) 包装内容并产生新的视图值，外层看到内层的结果。先设背景再加外边距与相反顺序的覆盖区域不同。[Layout](https://developer.apple.com/videos/play/wwdc2022/10056/) 将 `sizeThatFits` 的尺寸协商和 `placeSubviews` 的定位分开。父可用不同 proposal 多次探测，子可回答理想尺寸。缓存必须区分提议宽度、字体、方向和内容版本。

**对 Kova**　让现有 View 简写继续负责构造。业务标签流可先按可用宽度规划折行，再按同一计划定位。将测量缓存交给布局所有者，Style 保持为解析结果。不要把 SwiftUI 的可拒绝提议直接当成 Flutter 的硬约束或 Taffy 的确定宽度。

### 2.4 Transaction、插值与可中断弹簧

[Transaction](https://developer.apple.com/documentation/swiftui/transaction) 携带本次更新的动画策略。`withAnimation(.spring)` 影响更新上下文，[Animatable](https://developer.apple.com/videos/play/wwdc2023/10156/) 将可插值状态映射到向量空间。可兼容的[弹簧](https://developer.apple.com/videos/play/wwdc2023/10158/)重定向从当前呈现位置和速度继续。若目标改为 x₁，质量 m、阻尼 c、刚度 k 给出加速度 `a = (k(x₁ − x) − cv) / m`。目标可跳变，位置和速度可以连续，加速度允许变化。

**对 Kova**　`x/ui/motion/spring.kova` 的 `SpringValue.set_target`、`CompositeMotion.retarget` 已能改目标，普通运动保留状态，SnapImmediate 与静止收敛可清零速度。缺的是多属性共享一次更新策略。检查器反向时从同一时刻采样平移和透明度，减少动态效果时立即收敛。若侧栏挤压正文导致折行，必须重新布局，不能只缩放旧纹理。

### 2.5 语义化自适应组件

[Commands](https://developer.apple.com/documentation/swiftui/commands) 表达命令分组，[Table](https://developer.apple.com/documentation/swiftui/table) 表达列、排序和选择，[NavigationSplitView](https://developer.apple.com/documentation/swiftui/navigationsplitview) 表达导航角色，[Inspector](https://developer.apple.com/documentation/swiftui/view/inspector(ispresented:content:)) 表达附属检查区。业务声明“有哪些动作和区域”，平台结合空间与输入方式选择承载方式。折叠前应保存选中 ID、活动列和焦点恢复目标。

**对 Kova**　SwiftUI 没有承诺 Windows 标题栏适配。可由 Kova 将同一命令组投影到 macOS 菜单栏、Windows 自绘标题区或窄屏溢出菜单，复用 `x/ui/kit/menu_bar.kova`、`x/ui/kit/data_grid_v2.kova` 和 `x/ui/kit/workspace_ux_v2.kova`。标题区要保留拖窗和系统按钮命中，触控增大目标，键鼠模式保留助记键与 Tab 顺序。平台能力不足时降为普通工具栏。

### 2.6 结构身份与显式身份

[SwiftUI 身份模型](https://developer.apple.com/videos/play/wwdc2021/10022/)以类型和结构位置区分分支，以显式 `id` 区分同类兄弟。改变 id 可能结束旧状态寿命。每次构建重新生成随机 ID 会丢失编辑、焦点与动画连续性。值类型有利于廉价描述，但字符串、捕获环境和动态状态仍可能分配。

**对 Kova**　静态子项用父作用域、调用点和分支编号，动态项用集合键与代际。热路径比较定长 ID 可以不新增逐节点堆分配，状态本体仍由 Store 持有。`x/ui/dev_fast_refresh.kova` 已用路径限定 key，热更新迁移还应检查类型与模式版本。[GPUI Entity](https://docs.rs/gpui/latest/gpui/struct.Entity.html) 同样区分实体和句柄，Kova 可借鉴访问边界，保持自己的单一所有者回收规则。

## 3. Kotlin Jetpack Compose 最值得学习的六项设计

### 3.1 Slot Table、位置记忆化与跳过

[Compose 运行时设计](https://android.googlesource.com/platform/frameworks/support/+/androidx-main/compose/runtime/design/how-compose-works.md)描述经典 Slot Table 的两组线性存储。Group 元数据记录 key、父关系、子树范围和槽索引，槽保存 remember 等值。Gap Buffer 让邻近插删复用空隙，远距离移动仍有搬移成本。编译器插入组边界和调用点 key，运行时按当前位置取回上次结果。循环中相同调用点需业务 key 才能跨重排保持身份。此处讨论经典实现，内部数据结构可随版本改变。

重组可定位失效作用域、跳过完整组并向 Applier 提交变化，无需先构造两棵完整描述树再全量 diff。布局节点和输出树仍然存在。[Strong skipping](https://developer.android.com/develop/ui/compose/performance/stability/strongskipping) 下可重启函数通常也可跳过，稳定参数按值相等比较，不稳定参数按实例比较。作用域自身读到的状态失效仍能触发重组。错误声明稳定性可能留下旧 UI。

**对 Kova**　先利用 Collection、现有路径和组件版本测出重复构建热点。可在静态槽登记输入版本和依赖 epoch，未知可变输入保守重算。裸 EntityId 相同只能证明实体相同，不能证明内容相同。

### 3.2 Snapshot MVCC 与派生去重

[Snapshot](https://developer.android.com/reference/kotlin/androidx/compose/runtime/snapshots/Snapshot) 让读取者看到所属版本的状态记录，隔离可变快照中的写入，apply 成功后对外原子可见。并发读通常不需要获取业务互斥锁，不能据此承诺运行时所有路径无锁。并发写同一状态时，[SnapshotMutationPolicy](https://developer.android.com/reference/kotlin/androidx/compose/runtime/SnapshotMutationPolicy) 可判等或尝试合并，无法合并就要处理提交失败。长寿命快照会延长旧记录寿命。

[derivedStateOf](https://developer.android.com/develop/ui/compose/side-effects#derivedstateof) 适合把高频偏移压缩成“是否显示回顶部”。依赖变化时可能仍要计算布尔值，结果未变可避免下游无意义更新。简单字符串拼接若输入和输出同频，维护依赖反而可能更贵。

**对 Kova**　`x/ui/store/snapshot_signal.kova` 已有 SnapshotSignal、DeltaEnvelope 和分帧重置，模型也能合批。多消费者增量传输、通知合并和隔离写事务是三种保证。优先让后台只交付拥有的数据与基准版本，在 UI 单写者处验证并提交。计数增量可合并，重命名冲突显式拒绝，过期搜索结果走 ResourceHost。

### 3.3 有序 Modifier 管线

[Modifier](https://developer.android.com/develop/ui/compose/modifiers) 从外向内包裹后续内容。`padding(8).background(red)` 在留白内画红色，`background(red).padding(8)` 连留白也涂红。把 clickable 放在 padding 外还会扩大命中区。同一顺序对 Layout、Draw、PointerInput、Semantics 各有影响。声明链可以是不可变数据，实际 Modifier.Node 可持有生命周期状态，不能把回调当作可任意复制的纯值。

**对 Kova**　`x/ui/props.kova` 保留组件特有参数，公共效果改用有序操作。以外宽 100、左右各 8 为例，两种次序红区分别为 84 和 100。只合并可证明可交换的相邻操作。跨 clip、变换和输入边界展平，可能造成可见区域与可点击区域不一致。

### 3.4 SubcomposeLayout 与 IntrinsicSize

[SubcomposeLayout](https://developer.android.com/reference/kotlin/androidx/compose/ui/layout/package-summary#SubcomposeLayout(androidx.compose.ui.Modifier,kotlin.Function2)) 允许在测量时根据约束或前一个子项的结果选择接下来组合的槽。[槽复用](https://developer.android.com/reference/kotlin/androidx/compose/ui/layout/SubcomposeLayoutState)使虚拟列表可保留有限候选项。折叠工具栏可先量固定按钮，再按剩余宽度选择完整标签或更多菜单。

[IntrinsicSize](https://developer.android.com/develop/ui/compose/layouts/intrinsic-measurements) 用于正式测量前查询最小或最大固有尺寸，例如让分隔线跟随最高文本。标准 SubcomposeLayout 不支持通用固有尺寸查询，因为内容本身依赖实测约束。不要为了求理想高度提前实例化整张虚拟表。

**对 Kova**　可以在进入 Taffy 前先生成可见槽计划，测量回调只读已有度量。发现估算错误时交由下一次受限校正，避免持有布局借用时重入修改节点树。宽度分档切换应有滞回，避免阈值附近反复挂卸。

### 3.5 Semantics 统一无障碍、测试与 Agent

[Compose Semantics](https://developer.android.com/develop/ui/compose/accessibility/semantics) 描述角色、文案、状态和动作。合并后一个带图标的按钮可作为单个目标，未合并树保留细节。测试可选择视图，无障碍服务还有自己的归并规则。Agent 是可建立在该契约上的第三个消费者。

**对 Kova**　`x/ui/runtime/a11y_projection.kova` 已有 A11yNodeMeta、A11yTreeSnapshot 和 A11yDiff，`x/ui/cdp_dom_ax.kova`、`x/ui/agent.kova` 已有观察入口。统一的是业务键、动作 ID、可用性和快照版本。测试可看子图标，Agent 应只调用允许的动作，密码值和隐藏内容不得因调试投影而泄露。虚拟行离屏后先滚动与重查，再执行。

### 3.6 三阶段独立跳过

[Compose phases](https://developer.android.com/develop/ui/compose/phases) 将状态读取关联到组合、布局和绘制，布局又区分测量与放置。在组合时先算出偏移再传给 lambda 已经建立了上游依赖。让放置 lambda 自己读滚动量才可能仅重放定位，绘制 lambda 读颜色才可能只重画。

**对 Kova**　四级脏标记提供更细的合成路径。将平移读放到合成槽，文本颜色读放到画笔槽，字体读放到测量，条件子树读留在构建。若一个值还影响命中与语义几何，相关投影必须同步更新。只检查画面会漏掉“按钮移走但旧位置还能点击”的错误。


## 4. 四方横向对比矩阵

比较单位为默认架构和常见宿主。Compose 以 Android 为主，SwiftUI 以 Apple 平台为主。没有同业务、同硬件和相同打包口径的测量，故不对内存或速度做数值排名。

| 维度 | Flutter | SwiftUI | Jetpack Compose | kova-ui 当前证据 |
|---|---|---|---|---|
| 状态粒度 | setState 标记 Element，继承依赖可缩小范围 | Observation 跟随 body 实际字段读取 | Snapshot 读作用域与派生值 | ModelHost 嵌套字段、按键集合、稀疏选择、资源批次 |
| 编译期协作 | Dart 类型、const、发布 AOT，挂载协调在运行时 | 宏、结果构建器、泛型结构 | 编译器插入组、变化标志、稳定性与跳过逻辑 | 泛型投影、所有权和效果约束，示例仍手写路径 |
| 内存与包体 | Dart GC、引擎、应用与资源，另有原生图形内存 | 值描述、ARC、系统框架，状态与图层仍占内存 | Android ART GC、运行时库、槽与布局节点 | 无托管 GC、静态原生壳、单 exe，805 KiB 为待复核样例。还需计入 Store、字体和离屏面 |
| 布局 | RenderBox 约束与 Sliver 几何 | proposal、响应、放置和缓存 | 测量与放置分离，可延迟组合 | Taffy Flex/Grid/Block，独立变高列表与网格 |
| 手势仲裁 | 按指针竞技场，离散信号单独决议 | 组合、同时、排他及优先手势 | 指针分发轮次、消费标记和识别器协作 | 路由、捕获及控件状态已有，所查入口未见通用竞争协议 |
| 修饰与样式 | 嵌套 Widget 与 RenderObject | 泛型 ViewModifier 包装 | 有序 Modifier 与节点复用 | Props、Style、tokens 与 View 简写 |
| 输入能力 | Activator → Intent → Action，焦点查找 | Commands 与焦点上下文 | 焦点、按键修饰器与语义动作 | InputBindingRegistry、ChordKeymapRouter、CommandRegistry 相关能力分布在不同模块 |
| A11y 与 Agent | Semantics 与测试查找 | 可访问性修饰与系统自动化 | 合并和未合并语义树 | A11y 投影、CDP DOM/AX、AgentBridge 已有，需验证动作一致性 |
| 动画中断与合成 | Controller、模拟器、分层重绘 | Transaction 与可中断弹簧 | Animatable、spring、graphicsLayer | SpringValue、CompositeMotion、版本槽和四级脏标记 |
| 热更新 | [调试热重载](https://docs.flutter.dev/tools/hot-reload)通常保留状态，部分变化需重启 | [Xcode Previews](https://developer.apple.com/documentation/swiftui/previews-in-xcode) 预览刷新，不能假设进程状态保留 | [Live Edit](https://developer.android.com/develop/ui/compose/tooling/iterative-development) 有编辑范围限制 | `x/dev/app_loop_hot_reload.kova` 用 KLHP1 桥接 HotReloadVault，帧循环导出恢复模型，另有 .kview 路径键 |

**决策依据**　Kova 已在字段级失效、显式回收和增量差分上具备较细的控制。直接引入另一套长期驻留树会增加身份映射与回收责任。优先改造现有节点之间的协议，每个改动都应能单独关闭并回到完整计算路径。

## 5. Top 10 落地清单

以下接口名和阈值均为提案。成本指相对工程范围，低为单模块适配，中为跨模块协议与回归，高为宿主、布局或编译器协同。P0 先保障行为正确和可观测，P1 扩展工作台能力，P2 由实测决定是否投入。语言改动单独在编译器项目评审，库内始终保留当前 SDK 可用路径。

### P0-01　按读取阶段订阅并限制脏传播

**来源与问题**　Compose 阶段读取、Flutter 双边界。`x/ui/drawn_component.kova` 能分类，`x/ui/runtime/app_loop.kova` 能跳过布局，仍需证明从具体字段到每个消费阶段都选择了最小安全范围。

**库层**　在现有订阅上附加消费者 ID、阶段、边界 ID、代际。按消费者合并一次批次中最强的必要失效，同时保留独立语义和命中标记。只在约束、父级使用的尺寸与基线都可证明稳定时停止几何传播。未知依赖升级到完整路径。读集在同步回调中暂存，成功后用 `x/ui/subscription_owner.kova` 管理替换和释放。

**语言与代价**　无需新语法。成本中，增加依赖边内存，收益是避免滚动、悬停带来的重复构建。**验收**　首帧后单改颜色应无布局，平移应更新命中，字体变化必须重测。对照独立全量画面与 `x/ui/incremental_oracle.kova` 的级别断言，记录每次更新的绑定数与分配数。

### P0-02　让触发器、菜单和 Agent 共用能力判定

**来源与问题**　Flutter Actions、SwiftUI Commands。`x/ui/kit/input_bindings.kova` 按 context 解析字符串，`x/ui/command_reg.kova` 按焦点路径读 enabled，`x/ui/runtime/event_router.kova` 又维护组合键等待。菜单打开后焦点或选区可能改变。

**库层**　定义值类型意图和统一查询结果，包含命令 ID、目标代际、焦点版本、禁用原因。菜单与面板复用查询，执行前重新验证作用域、权限和 enabled。用户重绑只改变触发映射。文字提交仍走 IME。保留冻结 Host ABI v1 的 `x/ui/window_shell.kova` 单键字段，在适配层维护已知按键掩码，失焦归零。完整硬件按键快照需版本化宿主扩展，未知位不可伪造。滚轮信号由最内层可消费容器先认领。

**语言与代价**　库层中等，完整宿主扩展成本高，不依赖编译器。收益是消除入口漂移。**验收**　同一禁用命令从快捷键、菜单、面板和 Agent 均不可执行。焦点变化取消待决组合键，嵌套滚动一次只消费一次。

### P0-03　建立可回放的手势竞争与取消协议

**来源与问题**　Flutter Gesture Arena。`x/ui/events.kova` 的 PointerEvent 有 seq、focus_generation、button 和 clicks，缺少可直接用于多指并行的持久指针标识。`x/ui/runtime/event_router.kova` 的捕获表不负责决定单击和拖动谁赢。

**库层**　窗口拥有识别器记录和计时器，候选只存目标 ID 与代际。先覆盖桌面单鼠标序列，未来使用宿主真实设备和指针 ID，禁止拿事件 seq 冒充指针 ID。按下登记，越过阈值、超时或抬起时决议，落败者收到一次 cancel，胜者才提交不可逆操作。回调结束后统一释放。滚轮留在 P0-02。

**语言与代价**　无需语法，成本中，跨设备扩展另计。收益是交互结果可复现。**验收**　以虚拟时钟回放双击边界、长按前移动、框选遇滚动、捕获后卸载、窗口失焦。断言提交次数、取消顺序、残留捕获和计时器，再用原生宿主复核真实输入。

### P0-04　类型化字段投影适配

**来源与问题**　SwiftUI Observation。`examples/dogfood_u16_workspace.kova` 与 `x/ui/model.kova` 可见手工段号、投影和访问闭包并存，字段重命名或嵌套组合容易造成路径与取值不一致。

**库层**　以现有 FieldProj 为兼容入口，集中定义可复用投影，保留父子路径和批次语义。独占字段走 OwnedField 与 FieldHandoff，不复制业务资源。**编译器**　用最小示例验证 `field(Root.a.b)` 的实际类型、路径表示和读写能力。若只提供哈希，需额外保留祖先关系与碰撞校验，不能直接替换分段路径。编译器生成访问器不得跨挂起保存借用。

**收益与成本**　适配成本低，自动插桩成本高。先减少手工映射错误。**验收**　手写与生成版本对父替换、兄弟字段不变、A→B→A、超深路径和独占移交产生等价结果。锁定 SDK 不支持时继续跑手写路径，生成路径标为未验证。

### P1-05　语义动作与自适应工作区共用业务身份

**来源与问题**　Compose Semantics、SwiftUI 自适应容器。`x/ui/runtime/a11y_projection.kova` 负责语义差分，`x/ui/cdp_dom_ax.kova` 已区分模板、实例和原生代际。虚拟行重绑、检查器折叠都可能使旧坐标或旧实例失效。

**库层**　从 Kit 的列、选择、导航角色和 P0-02 命令生成同版本语义快照。按消费者生成合并树与调试细树，Agent 只持可撤销的动作引用。宽屏保留表与检查器，窄屏折叠为详情页。切换表现后按 ItemHandle 复位焦点，失效则回退到容器。平台菜单和自绘标题栏只负责展示。

**语言与代价**　无需编译器，成本中至高。收益是减少平台与自动化的重复业务逻辑。**验收**　排序后按语义打开相同文件，删除同键重建后拒绝旧动作。比较 A11y、测试和 Agent 的名称、选中态与禁用态，原生 UIA 单独验收。

### P1-06　按段共享惰性视口与测量预算

**来源与问题**　Flutter Sliver、Compose SubcomposeLayout。`x/ui/surfaces/variable_list.kova` 和 `x/ui/kit/virtual_grid.kova` 各能求可见项，混排时尚需协调吸顶遮挡、剩余空间和估算偏差。

**库层**　视口拥有分段索引。下发局部 offset、横向约束、overlap、paint/cache 预算，返回 scroll、paint、layout 长度和锚点修正。常规尺寸交给 `x/ui/layout/taffy_bridge.kova`，延迟建槽在测量借用外进行。每帧最多一次同步校正，其余延期。瀑布流按批保存列高检查点，宽度变更废弃旧检查点。回收时先注销旧订阅与任务。

**语言与代价**　无需语言改动，成本高，收益是让活动槽数量随可见区与预取区增长。**验收**　固定视口扩大总行数，分别记录活动槽与全量索引内存。对照小数据全布局，核对快速跳转、首行前插、图片迟到、吸顶命中与滚动锚点。

### P1-07　引入有序修饰操作和作用域环境

**来源与问题**　Compose Modifier、SwiftUI Environment 与 PreferenceKey、Flutter OverlayPortal。`x/ui/view.kova`、`x/ui/style.kova` 表达常用构造和最终样式，单一结果值无法区分多层 padding、背景与点击的相对位置。`x/ui/runtime/overlay_portal.kova` 还需要明确环境归属。

**库层**　先实现 padding、background、clip、hit、semantics 五种带类型操作，节点所有者保存有序段，回调只用注册 ID。按顺序生成测量、绘制、逆变换命中及语义投影。主题沿用 `x/ui/theme/theme_runtime.kova`，额外环境采用按类型作用域表，菜单捕获来源 ID。上行贡献按稳定子序归约，卸载即撤销。

**语言与代价**　普通函数可起步，builder 糖衣可后置。成本中，收益是减少 Props 膨胀并允许组合。**验收**　验证第 3.3 节两种红区、点击边界、局部密度和菜单来源卸载。测量每节点操作字节数与分配次数。

### P1-08　动画事务与保留绘制预算

**来源与问题**　SwiftUI Transaction、Flutter Impeller。`x/ui/motion/spring.kova` 已有独立弹簧，`x/ui/retained_recording.kova` 已能复用录制。多个属性若分别采样、分别提交，容易出现一帧错位。

**库层**　一次批次持有同一时钟采样、运动策略、目标槽版本与减少动态效果策略。嵌套覆盖只影响子作用域，外层提交时合并最终目标。普通重定向保留速度，卸载取消 drive。内容未变优先更新合成槽，效果越界扩大新旧损伤并集。离屏面由渲染所有者按字节预算回收，设备丢失后重录。

**语言与代价**　显式事务参数即可，成本中。收益是连续运动和可解释的资源峰值。**验收**　在两个采样点间反向，比较同一时刻左右位置与速度，单验立即收敛策略。分别记录冷帧、稳态、缓存逐出后的耗时与像素差。

### P2-09　按需引入版本化提交和派生去重

**来源与问题**　Compose Snapshot。`x/ui/resource.kova` 解决最新任务胜出，`x/ui/store/snapshot_signal.kova` 传输快照增量。多字段后台编辑仍需决定过期写入的处理策略。

**库层**　后台接收独占输入，返回基准版本、读写字段集和变更值。UI 所有者同步验证所有前置条件，在暂存区完成可能失败的计算，再一次发布不可失败的替换。若缺少这种保证则放弃提交并重算。冲突默认拒绝，只有定义了业务合并律的字段允许合并。复用 memo 对派生结果判等，限制旧版本保留量。

**语言与代价**　无需全局 MVCC 或新语法。完整多版本存储成本高，仅在冲突率与复制开销有实测依据时推进。**验收**　并发重命名不能静默覆盖，失败无半提交，过期结果能释放，阈值未跨越时派生订阅者不刷新。

### P2-10　以稳定性证据驱动局部跳过

**来源与问题**　Compose Slot Table、SwiftUI 结构身份。`x/ui/dev_fast_refresh.kova` 已有路径键，`x/dev/app_loop_hot_reload.kova` 已支持模型迁移，它们无法单独证明运行期某组输入未变。

**库层**　只在遥测确认的高频子树试行扁平组索引。组键包含父作用域、调用点和动态业务键，记录类型版本、依赖版本及子范围。复用前核验全部输入，分支退出回收组资源，未知输入始终执行。热更新遇模式不兼容时冷建该组，保留原失败记录。

**编译器与代价**　可选 builder 或 `@composable` 风格降级负责插入边界、变化位和稳定性推断。禁止跳过不可重复副作用或只凭句柄相等认定稳定。成本高，潜在收益是减少构建与临时分配。**验收**　重排、插删、重复键、可变捕获、同 ID 内容变化和热更新均与独立冷建比对。若索引搬移与维护成本抵消收益，保留原构建路径。

## 6. 实施次序与验证口径

先用 `examples/dogfood_u16_workspace.kova` 和 `tests/pure_kova/test_incremental_e2e_chain.kova` 固定基线。P0-01 提供阶段计数，P0-04 可在同一业务样例比较读写等价性。P0-02 先定义唯一执行点，再接 P0-03 的胜出手势和 P1-05 的语义动作。P1-06 先稳定可见身份，再叠加 P1-07 的环境与 P1-08 的动画。P2 两项独立立项，前提分别是出现跨版本写冲突或重复构建占用显著帧时间。

| 实验 | 控制变量与测量来源 | 失败判据 |
|---|---|---|
| 字段变色、移动、变高、切换分支 | 相同初态和事件，记录 `x/ui/observe.kova` 的 affected_bindings、rebuilt_components、layout_passes、repainted_nodes、heap_allocations，用 `x/ui/kit/diagnostics.kova` 与 `x/ui/cdp_contract.kova` 做预算检查 | 漏更、错误跨级、卸载残留或不明计数。缺失计数标未知 |
| 增量与全量 | 同一字体、DPI、视口、时刻与软件栅格器，对照独立从头构建的参考帧。原生截图、命中、焦点、语义另采 | 确定性软件路径要求 RGBA8 差异为零。跨后端单列差异，不能用截图相似掩盖交互错误 |
| 冷启动、热恢复、长滚动 | 记录首个可交互帧、稳态 p50/p95/p99、峰值常驻内存、活动槽、缓存字节与传输量。热恢复对照新进程从相同业务输入冷建 | 任一路径失败均保留首个错误、事件序列和帧。重试成功不覆盖失败 |
| 单文件交付 | 区分空壳、同功能工作台、完整 SDK。固定架构、release、CRT、符号、资源与字体打包方式，报告 exe 字节数除以 1024、附带文件和系统依赖 | 缺少原始产物、构建参数或摘要时，不宣称复现 805 KiB，也不计算跨框架倍数 |

每次运行记录源码修订及工作树差异标识、SDK 版本与二进制 SHA-256、应用产物 SHA-256、后端和设备、场景与输入种子、帧序号、模型 epoch、布局和录制版本、计数来源。先跑仓库 check、lint，定位 ViewHIR 和业务断言，再做改动。只有原生宿主能够提供相应输入与呈现证据。本文的验收条件均为后续实验设计。
