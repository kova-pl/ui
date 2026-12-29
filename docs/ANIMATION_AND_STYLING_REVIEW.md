# Kova UI 动画与样式架构评审

**先让高频操作稳定，再给少数浮层增加材质。** 第一批应让文件列表的悬停与选中连续、任务表的数字列稳定、终端的分隔线锐利。三者都能复用现有绘制能力。高刷调度要同步开工。把局部模糊放到独立图层和帧预算可测之后，避免滚动时为一块半透明菜单重画整个窗口。

## 1. 现状盘点（基于真实源码）

### 1.1 证据范围与可复核结果

2026-12-29 工作树，HEAD `ce9b3d6275a744ab9afc5964d14a8c18adc022cc`。含并行改动，例如 Win32 窗口壳有本地修改，`x/ui/modifier_env.kova`、`x/ui/kit/quick_look.kova` 为审阅时未跟踪文件。下文按磁盘内容评审，不代表该提交单独具备全部功能。

15 个指定文件按下表从上到下、同格从左到右取原始字节 SHA-256，把大写十六进制摘要无分隔拼接成 UTF-8 再取 SHA-256，得到 `A644EA5EF3C9750CA19F5DB040275F8D11C6CDFF5F9EE4B1858BF21E4147AD29`。此为源码快照指纹。此次只读静态审计，未构建或运行宿主，无二进制摘要、帧 ID、ViewHIR 轨迹或实机截图。下文所有时长、预算和阈值均为提议值。CPU、掉帧、材料可见性与像素质量待实机验证。

| 核查入口 | 已实现 | 仍需打通或验证 |
|---|---|---|
| `x/ui/motion/spring.kova` | SpringSpec 分阻尼求解，SpringValue 支持冲量、停稳、改目标和 SnapImmediate，CompositeMotion 同步驱动两轴位移、两轴缩放及透明度 | 跨节点共用时间戳、统一提交与取消 |
| `x/ui/style.kova` | Style 平铺布局、颜色、阴影、透明度、重绘边界。FontSpec 有回退列表，FontInstance 有网格度量和缓存失效 | 状态组合和属性级过渡需额外的解析层 |
| `x/ui/theme/theme.kova`、`x/ui/theme/resolve.kova` | 包入口导入 resolve，解析符号色槽并检查指令参数、变长载荷，支持填充、描边、阴影和渐变停靠点 | 运行时切换模式后需保证保留录制与组件使用同一套解析结果 |
| `x/ui/theme/theme_runtime.kova`、`x/ui/theme/palette/palette.kova` | ThemeRuntime 有跟随开关、修订号、相同值抑制、三种密度和高对比模式。palette 的 1–30 号槽按 dark 布尔值查表 | 二值查表不能独立表达系统高对比配色和自定义强调色 |
| `x/ui/kit/tokens.kova` | KitThemeResolved、InteractiveState、KitElevation、KitFocusRing、数字变体、APCA 与 WCAG 检查函数均已存在 | 另有 `x/ui/kit/v2_components.kova` 的 C 布局 KitThemeTokens，需建立显式映射并防止两套默认值漂移 |
| `x/ui/paint.kova`、`x/ui/paint_primitives.kova` | PaintRecording 可改槽，Painter 有路径、圆角、图层、裁剪和阴影。Paint 将 Brush 与描边样式分开，支持线性和径向渐变描边 | BoxShadow.inset 已声明，draw_shadow 只处理扩张和外投影，未读取该开关 |
| `x/ui/shader.kova`、`x/ui/svg.kova`、`x/ui/image.kova` | ShaderView 将 WGSL 源与 uniforms 挂到 UiNode。SVG 可解析并输出 RGBA，也有 Unavailable 分支。图像支持探测、解码、PNG/JPEG 编码 | D2D 指令分发中未见通用 WGSL 执行入口。图标需有不依赖运行时 SVG 的路径 |
| `src/pal/render_pal_d2d.cpp` | WIC 软件目标、96 DPI、灰度文字抗锯齿，支持路径、蒙版、文字、段落轮廓与位图。blurred_shadow 单独使用软件目标 | 尚无局部背景采样指令。大面积动态阴影需单测开销 |
| `src/pal/text_pal_dwrite.cpp` | tabular() 已设置 TABULAR_FIGURES，普通测量及富文本均可启用。富文本按 token 选 Segoe UI 或 Consolas，支持字重和斜体 | 简单文本回放另建正常字重的格式，尚需统一字体特性、回退与测绘参数 |
| `src/ui_host/win32/window_shell_win32.cpp` | Per-Monitor V2、GetDpiForWindow、WM_DPICHANGED，DWM 属性 20/38 请求暗色和 Mica、Tabbed、Acrylic。D3D11 + D2D + DComp 提交，失败可走 BitBlt | 单根 visual，交换链忽略 alpha，DWM 设置返回值被丢弃。整面不透明内容可能遮住材料，需要截图核验 |

**静态计数。** 提取 `x/infra/render/tape.kova` 的 OP 常量值，与 D2D 主回放 switch 的数字 case 做集合差，结果为 **31/31，编号 0–30，双向差集为空**。已排除辅助路径解析的 switch。19/20 用目标位选择填充或描边，26 用 flags 位 0 开启等宽数字，27 填充段落轮廓，29/30 管理线性蒙版。分支覆盖不能证明每个参数组合像素正确。`tests/test_render_pal_d2d.cpp` 提供原生像素断言入口。

### 1.2 两处关键断点

**动画时钟。** `x/ui/runtime/frame_scheduler.kova` 已有 Linear、EaseOut、SpringDamped、活动队列、定时器和 IdleSleep。set_refresh_hz 把所有 ≥100 Hz 映射到 8 ms / 8300 µs，step 用整数毫秒预算截断 elapsed。按源码代入，144 和 240 Hz 都会选 8 ms，显示周期分别约 6.94 和 4.17 ms。set_frame_budget_us 只改微秒字段，step 仍消费 frame_budget_ms。SpringValue 的定时驱动在未指定间隔时取 16 ms，set_target 在正常运动中保留速度。并行新增的 `x/ui/motion/transaction.kova` 已提供 AnimationTransaction、Immediate/Linear/Spring、子级覆盖及减动策略。MotionTrackStore.retarget 拒绝倒退时间，先推进旧轨道再换目标，保留弹簧速度，支持 slot_version 与 cancel_owner。step_transaction 当前遍历全部轨道。复核时在 x/ui 内仅该文件命中 MotionTrackStore，下一步是接通帧调度和真实绘制槽，避免静止轨道随活动轨道全量扫描。

**脏标记到屏幕。** `x/ui/rx.kova` 定义 COMPOSITE、PAINT、LAYOUT、TREE 四级。`x/ui/drawn_component.kova` 可原位更新标量、RGBA、平移槽。窗口 Presenter 仍对脏矩形执行 CopyFromMemory、DrawBitmap、Present1(1, …)，首次提交绑定根 visual。槽更新可以省掉 Painter 重录，仍可能发生 WIC 光栅化、上传和呈现。应分别计数。消息泵已有 MsgWaitForMultipleObjectsEx 与显式唤醒，当前等待对象数为 0，未见 WaitForVBlank 或 DwmFlush 驱动这一循环。

## 2. 动画系统最需要补强的 7 个维度

### 2.1 高刷帧同步与按需驱动

让每个窗口只有一个帧请求源。首个活动轨道、失效或输入将 pending 从假置真并唤醒。显示回调只投递一次带单调时间戳的请求，UI 线程批量采样、布局、绘制、提交。最后一帧写入精确终值后撤销订阅。只剩定时器时将 TimerDue 的绝对时间转为剩余等待时长，完全空闲则无限等消息。清 pending 后复查队列，防止并发唤醒丢失。最小化或遮挡暂停装饰动画，恢复时重置时基。

- Windows 首选让交换链帧延迟等待对象与消息共同唤醒，限制排队深度。它表示可提交，实际呈现节奏另测。备选在专用线程按所在输出调用 [IDXGIOutput::WaitForVBlank](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgioutput-waitforvblank)，跨屏时重绑。保留 Present1 同步间隔，避免在 UI 线程串行再等一轮垂直消隐。[DwmFlush](https://learn.microsoft.com/en-us/windows/win32/api/dwmapi/nf-dwmapi-dwmflush) 仅用于诊断合成等待，勿作常驻节拍器。
- macOS 的 `src/ui_host/macos/macos_host.mm` 已为 GPU 挂载使用 macOS 14+ CADisplayLink，旧系统走 60 Hz 定时器。优先共用前者，旧版可评估 [CVDisplayLink](https://developer.apple.com/documentation/corevideo/cvdisplaylink)，回调只传时间，不跨线程操作视图。
- 保留微秒或更细的单调时钟。按刷新率分数或实测周期 T 预测下一帧，避免逐帧取整累积漂移。持续时间曲线用绝对时间。交互物理初值取 `dt = clamp(raw_dt, 0, min(3T, 32 ms))`，数值积分再按 ≤T 分步，解析弹簧一次采样。长暂停后清惯性或直接到目标。业务超时始终走真实时间。
- 验收在 60/120/144/240 Hz 分别记录 10 秒连续运动，再静置 60 秒，关闭光标闪烁、轮询和业务定时器。目标为动画引起的唤醒、提交和 CPU 占用均为零。用线程 CPU 时间差和唤醒栈核验，另报整个进程 CPU 与采样精度，不能凭任务管理器四舍五入的 0% 判定。

### 2.2 曲线、关键帧与滚动物理

统一采样结果为值、速度、是否结束。Cubic Bézier 需先解 x(t)=进度，再取 y(t)，牛顿法遇近零导数回退二分。内置 linear、标准 ease、偏 Apple 手感的快出慢收候选 (0.2,0,0,1)。Linear 产品的悬停节奏可作视觉参照，此参数为试调值。Keyframes 要求时间递增、端点明确、逐段指定曲线，重复轨道离屏停表。

Win32 的 WM_MOUSEWHEEL 会累积到 WHEEL_DELTA 才发整格，低速输入可能等待。保留旧事件语义，另传精细增量、时间及来源。离散轮滚动合并到目标，触控板直接跟手，已有系统惯性时禁止叠加。建议 DecayPhysics 在释放后使用秒和 DIP，令 k>0，`v₁=v₀·exp(−k·dt)`，`Δx=(v₀−v₁)/k`。新输入立即接管。边界内由 `x/ui/scroll_domain.kova` 管理合法偏移与损伤，保留小数余量。越界只在视觉层施加 `sign(d)·L·|d|/(L+|d|)`，松手以映射后的速度回弹。验证反滚、跨屏、内容突然缩短和嵌套滚动的剩余量传递。

### 2.3 声明式属性过渡

借鉴 [SwiftUI Transaction](https://developer.apple.com/documentation/swiftui/transaction) 的更新上下文、[Compose 值动画](https://developer.android.com/develop/ui/compose/animation/value-based) 的目标驱动和 [CSS transition](https://developer.mozilla.org/en-US/docs/Web/CSS/Reference/Properties/transition) 的属性白名单。沿用 AnimationTransaction 的 sample_time_ms、policy 和减动字段，在绑定端补充取消代次。事件结束只提交一次，同一属性最后一次写入获胜。

```text
设计示意，非当前 Kova API
row.state = { selected, hovered, focused }
row.transition = { background: easeOut(100ms), border: easeOut(120ms) }
selection.target = bounds(selectedKey)
toggle.thumb.targetX = checked ? travel : 0
selection.motion = toggle.thumb.motion = spring.snappy
```

按窗口、稳定节点键、属性、代次保存轨道。目标改变时从同一时间戳采样当前呈现值，弹簧同时继承速度。颜色用线性光、预乘 alpha 插值，写回时按目标格式编码。RGBA 有槽则改槽，否则标 PAINT，尺寸变化才升到 LAYOUT。连续快速划过十行并折返，检查无旧回调覆盖、无颜色闪回、无无关布局。

### 2.4 进出场、列表重排和共享几何

- **退场保活**。将逻辑关闭与视觉销毁拆开。以 QuickLookState.close 当前直接清 open 为例，关闭即撤命中、焦点与辅助功能节点，恢复触发者焦点，单独保留绘制快照。菜单、弹窗和 Toast 可用 100 ms 淡出并从 1 缩到 0.98，抽屉按边缘平移。结束或宿主销毁时释放一次，重开递增代次并反向续播。禁止保活已失效的业务对象。
- **AnimatedList / LayoutTransition**。按稳定业务键记录前后矩形，先提交最终布局，再把旧位置相对新位置的差值动画归零。新增淡入，删除用快照，滚动偏移单独扣除。虚拟列表只处理可见交集和有限退场项，回收时核对代次。文本只平移，避免缩放字形。
- **MatchedGeometry**。借鉴 Arc 侧栏的选中反馈，让同一命名空间只有一条高亮胶囊或 Tab 下划线。把源和目标转换到共同祖先坐标，分别过渡起点与宽度。目标离屏先滚动定位，无法获取边界则淡入。视觉位移中的可交互元素用逆矩阵命中，纯装饰指示条始终穿透输入。

### 2.5 DIRTY_COMPOSITE 的零重绘路径

以 [Flutter Impeller](https://docs.flutter.dev/perf/impeller) 对运行时成本可预测性的要求为参照，先把层创建、纹理分配与稳态帧分开测量。选择静态内容的浮层、选中胶囊做首批试点。复用 transaction 中已有的 RetainedLayerKey、RetainedLayerBudget 和 expand_damage_union。预算表只记录键、字节与使用帧，仍需将逐出、设备丢失与真实 GPU 资源释放绑定。

1. Kova 输出稳定 layer_id、内容版本、局部边界、变换、透明度和矩形裁剪。首次或内容失效时录制并光栅一次。按 Z 序拆分底图、提升层、前景，原底图不能残留提升层副本。
2. Win32 建立独立 DComp visual 和缓存 surface。稳态只更新 transform、opacity 和支持的 clip，统一 Commit。根交换链内容未变时无需为该层重传 DIB。缩放文字到新稳定尺寸后按需重栅一次。
3. 复杂路径裁剪、依赖后景的模糊、设备丢失和内存超限走原有回放。按物理面积 × 每像素字节 × 缓冲数计费，LRU 回收，记录回退原因。主题、DPI、字形或内容版本变化使缓存失效。
4. 验收锁定单层内容版本，预热后连续平移 300 帧。该层 Painter 重录次数、D2D 内容重栅次数、上传字节均应为 0，同时视觉位置必须改变。单列 DComp 提交与 GPU 合成开销，不能把整机绘制成本记成零。

### 2.6 微交互与减弱动态效果

Shimmer 复用线性渐变和蒙版，共享一个相位，加载持续 150 ms 后才显示。确定进度用短时单调追赶，完成时立即到 100%，新任务以新键重置。不确定进度只在可见时循环。键盘焦点环先立即显示达到最低对比度的轮廓，再改变外圈透明度。

启动与系统设置变化时通过 [SystemParametersInfoW](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-systemparametersinfow) 读取 SPI_GETCLIENTAREAANIMATION，映射为统一的 prefers-reduced-motion 策略，同时更新 FrameScheduler 和 ReducedMotion。运行中开启减动要取消循环和位移、提交终值、完成退场清理。骨架改静态填充，进度保留数值与文字提示。高对比和减动分别建模。

### 2.7 调试与预算

在 `x/ui/clock.kova` 的动画时间域提供暂停、单步和 0.25×，切换倍率时锚定当前采样值。输入、业务定时器和性能时间戳不变。将 `x/ui/observe.kova` 的脏级别关联到同一 frame_id 的输入、采样、布局、录制、回放、上传、Present 返回和显示时间。标明 QPC、宿主计数器、ETW 各自来源，缺失显示时间则不推断实际上屏。

| 刷新率 | 单帧周期 | 建议 UI 到提交前 CPU 工作 p95 上限，留 30% 余量 |
|---|---:|---:|
| 60 Hz | 16.67 ms | 11.67 ms |
| 120 Hz | 8.33 ms | 5.83 ms |
| 144 Hz | 6.94 ms | 4.86 ms |
| 240 Hz | 4.17 ms | 2.92 ms |

固定刷新率、持续有动画时按相邻实际显示时间差估算错过的周期，单独列 p50/p95/p99、最长连续漏帧和首个可见反馈延迟。可变刷新率改用实际目标时间，排除主动休眠区间。首开、预热和设备恢复分别报告。

## 3. 样式与视觉质感最需要补强的 8 个维度

### 3.1 交互状态变体

沿用 InteractiveState 的颜色解析与 ModifierChain 的从外到内顺序。参考 [Tailwind 状态变体](https://tailwindcss.com/docs/hover-focus-and-other-states)，引入只存差异字段的 StateStyle，区分“未指定”与“显式透明”。建议解析顺序如下。

| 层 | 文件行示例 | 冲突规则 |
|---|---|---|
| normal → selected | 默认底色 → 持久选中色 | selected 独立于指针 |
| hover → pressed | 轻微提亮 → 压暗 | Active 映射 pressed，按压覆盖悬停，只改声明字段 |
| focused | 外圈、键盘可见提示 | 与 selected 并存，不挤压布局 |
| disabled | 禁止动作，使用禁用前景 | 屏蔽 hover、pressed，保留可辨识的选中语义 |

解析后与上一份目标样式做字段差分，送入第 2.3 节的过渡。避免每帧重建链。`padding → background` 与 `background → padding` 的着色范围须分别截测，验证 clip、clickable、semantics 的顺序未被样式折叠破坏。

### 3.2 桌面材质与高级绘制

**局部毛玻璃。** 以 Raycast 式命令面板为验收场景，让菜单、Quick Look、悬浮进度胶囊共享材质。窗口 Mica/Acrylic 负责窗口背景，面板需要采样同一应用内已画好的下层，禁止把面板自身、文字或桌面截图作为输入。

1. 先为 RenderTape 设计可协商的 OP_BACKDROP_BLUR，参数为局部矩形、σ、圆角，颜色覆盖用后续普通填充。同步更新编码、参数校验、主题扫描、回放与错误用例。冻结 ABI 下先协商能力，旧后端在编码前降级成实色表面和边框，不能直接追加未知指令。
2. 当前 WIC 软件目标无法直接承担此效果。先在 GPU 路径把下层绘到可采样位图，结束该遍绘制后切换目标，用 ID2D1DeviceContext 创建 ID2D1Effect，指定 CLSID_D2D1GaussianBlur。按 [D2D 高斯模糊说明](https://learn.microsoft.com/en-us/windows/win32/direct2d/gaussian-blur) 取约 3σ 的内核半径，采样区域向外扩展 ceil(3σ·scale) 个物理像素，处理窗口边界后裁回圆角区域，再叠 tint、边线和清晰正文。禁止同时读写同一目标。
3. 大区域试用半分辨率并同比缩小像素 σ。缓存键含下层内容版本、采样范围、变换、DPI 和 σ。扩展区域与下层损伤相交才重算。移动面板时更新采样位置。滚动超预算、软件回退、高对比或关闭透明效果时用不透明底色。比较无模糊、全分辨率、半分辨率三组的 GPU 时间、上传量和边缘漏色。

**阴影和高光。** 以 Linear 式轻浮层为试样，浅色先试接触影 (y=1, blur=3, α=0.08) 与环境影 (y=8, blur=24, α=0.10)，单位 DIP。先画外影再覆不透明表面，顶部加一物理像素低透明白线。暗色优先抬高表面亮度。半透明面板要扣除内部阴影填充，避免叠黑。内阴影用反向轮廓偏移、模糊后裁回内部实现，按尺寸、圆角和 σ 缓存遮罩，单独验证 inset 开关有像素差。

**形状与渐变。** 先把现有 Brush.LinearGradient 或 RadialGradient 与 PaintStyle.Stroke 封装为渐变描边。连续圆角可用归一化超椭圆拟合分段三次曲线，在直边接点约束切线和曲率，极小尺寸退回 RRect。填充、裁剪和命中共用轮廓。圆锥渐变用 atan2 归一化角度，明确起始角与首尾接缝，先缓存为位图，确认热点后再做专用后端。ShaderView 声明本身不能保证 D2D 执行。

### 3.3 非整数 DPI 下的锐利细线

分开表达 1 DIP 和 1 个物理像素。对轴对齐、最终屏幕空间中的分隔线，定义输入为期望中心坐标，s 为包含 DPI 和轴缩放的正比例，o 为物理像素平移。建议函数如下。

```text
snap_hairline_px(x, s, o):
    p = x*s + o
    center = floor(p) + 0.5
    return ((center-o)/s, 1/s)     // 逻辑中心、逻辑线宽
```

整数边界平局选右或下侧。125%、150%、175% 下宽度分别为 0.8、0.6667、0.5714 DIP。优先填充 [floor(p), floor(p)+1) 的像素带。闭合边框先对齐外边，再向内缩一像素，避免四角重复混色。布局仍保留浮点精度，跨屏后从原始几何重算。旋转、斜线、连续运动中的内容保留抗锯齿，只在停稳后吸附，避免慢速滑动抖动。

### 3.4 排版与数字稳定性

**先检查数字列是否启用了已有能力。** `x/ui/paragraph_shaper.kova` 已传递 tabular_nums，DirectWrite 的 span 位 4 和普通测量参数会调用 tabular()，简单文本回放则看位 0。把三个入口放在同一用例，避免混用两套标志。kova-task 对 CPU、内存、网速列默认启用 tnum，固定小数位、右对齐数值、单位另占一列。对 11.11、88.88、100.00、负号、百分号和单位切换分别量 advance。等宽数字不能消除位数变化，按最宽合法值留位。字体不支持时换经测量确认的数字字体。

- 在 text_pal_dwrite 的现有 typography 辅助函数上扩展 OpenType tag/value 白名单，测量、整形、简单文本绘制共享有效字重、特性、locale、letter_spacing 和行高。通过支持的布局接口设置字距与行距，加入缓存键。终端采用格宽和基线约束，禁止额外字距累加到列位置。
- 把 FontSpec 回退顺序传到本地布局。中文与拉丁正文优先系统 UI 字体和 CJK 字体，Emoji 按完整字素簇选择彩色字体，私用区图标仅在显式图标槽选 Nerd Font。段落轮廓路径须另验彩色 Emoji，回退时避免拆散 ZWJ 序列。
- end 省略按字素边界二分后复测整串。middle 路径省略保留盘符或共享根及文件名扩展，如 `D:\oss\...\app.kova`，过窄时优先末段。辅助功能、复制与悬停提示保留全文。覆盖双向文字和组合音标。

### 3.5 语义 Token 2.0 与系统主题

将 ThemeRuntime 的修订号作为一次解析的边界，生成不可变快照，分别投影到 ColorToken、KitThemeResolved 与 KitThemeTokens。保留现有编号和 C 布局，新语义先用旁表。对符号色重新解析，对字面量缓存按版本失效。纯换色不改变度量。

| 语义 | 使用位置 | 约束 |
|---|---|---|
| surface.base / raised / overlay / floating | 内容区、工具栏、菜单、悬浮面板 | 同时定义边框、阴影和不透明回退，暗色模式单独调亮度 |
| accent / info / success / warning / danger | 选中、提示、完成、警告、失败 | 每种包含 soft_bg、border、fg，状态另有形状或文本 |
| focus / disabled / selection | 键盘焦点、禁用、非活动选区 | 在每个表面实测合成后颜色，不能只检查原始透明色 |

复用项目 WCAG 检查，普通正文目标 ≥4.5:1，大字与必要非文本边界 ≥3:1。另列项目 APCA 正文 |Lc|≥60、大标题 ≥45 作为诊断，保留极性，独立报告。半透明材料在明暗极端背景都要通过，否则增加底色遮罩或改用实色。高对比优先系统文字、背景、选区色，关闭模糊，保留实线焦点框。

**接通现有监听。** `src/ui_host/win32/desktop_shell_win32.cpp` 已有 AppsUseLightTheme、高对比注册表监听及回调，`x/ui/desktop_shell_bridge.kova` 可同步 SystemAppearance。窗口壳自身未见 WM_SETTINGCHANGE 和 [WM_DWMCOLORIZATIONCOLORCHANGED](https://learn.microsoft.com/en-us/windows/win32/dwm/wm-dwmcolorizationcolorchanged) 分支。将前者的 ImmersiveColorSet 通知、高对比和减动设置变化、后者的着色变化合并成一次 UI 线程重读。判空后再比较消息字符串。重新查询模式与系统强调色，区分 DWM 着色与控件强调色，按对比度生成前景。尊重 follow_system 和用户固定主题，按快照去重后一次更新标题栏、材料与内容。测试重复通知不增加 revision，跨主题切换不出现一帧旧色。

### 3.6 轻量矢量图标与资产

用 Lucide 的线性风格和 SF Symbols 的光学尺寸作为设计参照，优先自绘或选择许可明确的路径，记录来源、版本、许可证和署名，不直接嵌入受限系统图形。按实际引用收集图标，构建期将路径量化为共享坐标表与短操作流，运行时经 PathBuilder 解码，避免带入整包 SVG、字体与 XML 解析器。

为 16、20、24 DIP 分别校正 optical_size、stroke_width、端点和负空间。奇数物理线宽对齐半像素，偶数对齐整像素。几何缓存独立于颜色，位图缓存另含 DPI 和色值。固定工具链与链接选项比较空引用、常用 20 枚、全集三份 release 产物的文件长度和只读数据段。未引用图标增量目标为 0 B，已引用路径必须如实报告字节差。若要求 EXE 零净增长，用替换旧资产或外置资源实现，并同时披露安装包体积。

### 3.7 样式组合与复用

保留 Style 作为最终布局输入。按主题变体 → 密度 → 圆角尺度 → 组件槽 → 状态差量 → 局部覆盖解析，再按原顺序执行 Modifier。按钮、文件行、标签页共用容器、图标、标签、尾部、焦点环五类槽。颜色修改只失效对应槽，字号、内边距才触发重排。

沿用 Compact、Default、Comfortable 的旧值与含义，另提供 Spacious 配方，避免改动枚举编号。以同一文件行试验 Compact/Comfortable/Spacious 三档行高 28/36/44 DIP，字体放大时允许撑开。内角半径用 concentric_inner_radius 随间距收缩。将主题修订号、密度、尺度、变体和状态位作为解析缓存键，避免携带每帧变化的插值颜色。

### 3.8 视觉回归与像素验收

| 场景 | 固定输入与帧 | 验收条件 |
|---|---|---|
| 文件行、菜单、Quick Look | 100/150/200% × 明暗，0/50/100/200 ms、停稳、50 ms 反向 | 退场无残影、关闭后不可点击、重开不被旧回调销毁 |
| 细线、网格、图标 | 加测 125/175%，跨屏往返，纯色底 | 静态轴对齐不透明线中段仅一列或一行满覆盖，相邻背景不变，角点单测 |
| 数字与混排 | 固定字体文件和版本，逐位替换 0–9，长路径与 Emoji | 同位数数字列锚点偏差 ≤0.5 物理像素，省略无半个字素，终端第 120 列无累计漂移 |
| 浮层与滚动 | 高对比、减动、GPU 和软件回退，背景棋盘格 | 文字保持清晰，模糊无越界和自采样，减动无残留循环，回退仍可读 |

执行时先用锁定 SDK 做 check、lint 与 ViewHIR 业务断言，再用原生宿主注入同一输入序列。用可控动画时钟停在指定时间，记录实际呈现帧。WIC 离屏图用于定位回放差异，另取包含 DComp 与 DWM 的窗口实显截图，不能混作同一基线。固定 OS、字体、抗锯齿、壁纸、色彩空间和驱动。纯色区逐像素一致，字形边缘单列差异热图和变化像素比例，禁止用整图平均误差掩盖细线退化。

每例以独立冷启动对照热更新，两臂保存源修订、工作树摘要、制品 SHA-256、场景键、frame_id、tx_id、采样时间、DPI、主题、后端与采集来源。任一臂失败保留首个失败、原图、差异图和日志，禁止用后续重跑覆盖。可扩展 `tests/pure_kova/test_r10_spring_finite.kova`、`tests/pure_kova/test_ui_theme_runtime_signal_order.kova`、`tests/test_render_pal_d2d.cpp` 和 `tests/test_window_shell.cpp`。纯逻辑测试不替代显示帧。

## 4. 分级落地路线图

下表列出本仓库的改动入口。成本为相对估计，小表示现有接口内封装，中表示跨模块联调，大表示需要宿主、资源生命周期或协议变更。应用名称标识建议的验证场景，本次未审计三个应用的独立仓库。

| 优先级与工作项 | 纯 Kova 层 | C++ PAL / 宿主 | 可见收益与成本 |
|---|---|---|---|
| P0 数字列与文本测绘 | `x/ui/style.kova`、`x/ui/paragraph_shaper.kova`、`x/ui/paint.kova` | 先验证 `src/pal/text_pal_dwrite.cpp`、`src/pal/render_pal_d2d.cpp` 的现有标志 | kova-task 数字不横跳，高收益、小 |
| P0 物理细线、渐变边、双层外影 | `x/ui/paint_primitives.kova`、`x/ui/paint.kova`、`x/ui/kit/elements.kova` | 复用现有回放 | terminal 分栏锐利、文件菜单层次清楚，高收益、小 |
| P0 状态槽与可中断过渡 | `x/ui/kit/tokens.kova`、`x/ui/modifier_env.kova`、`x/ui/motion/transaction.kova`、`x/ui/drawn_component.kova` | 无 | kova-files 悬停、选中与开关连续，高收益、中 |
| P0 帧时钟、休眠、减动、统计 | `x/ui/runtime/frame_scheduler.kova`、`x/ui/clock.kova`、`x/ui/window_shell.kova`、`x/ui/observe.kova` | `src/ui_host/win32/window_shell_win32.cpp`、`src/ui_host/macos/macos_host.mm` | 三个应用共用，减少高刷不均和空转，高收益、大 |
| P0 视觉基线与冷启动对照 | `x/ui/incremental_oracle.kova`、`tests/pure_kova/test_ui_theme_runtime_signal_order.kova` | `tests/test_render_pal_d2d.cpp`、`tests/test_window_shell.cpp` | 锁住文字、细线和焦点，间接受益、中 |
| P1 主题、密度、系统强调色 | `x/ui/theme/theme_runtime.kova`、`x/ui/theme/resolve.kova`、`x/ui/theme/palette/palette.kova`、`x/ui/kit/v2_components.kova`、`x/ui/desktop_shell_bridge.kova` | `src/ui_host/win32/desktop_shell_win32.cpp`、`src/ui_host/win32/window_shell_win32.cpp` | 明暗切换无混色，高收益、中 |
| P1 曲线、惯性、加载态 | `x/ui/motion/transaction.kova`、`x/ui/motion/spring.kova`、`x/ui/scroll_domain.kova`、`x/ui/kit/elements.kova` | `src/ui_host/win32/window_shell_win32.cpp` 保留精细滚轮量 | 文件长列表、任务进度更平滑，高收益、中 |
| P1 退场、重排、共享指示条 | `x/ui/kit/quick_look.kova`、`x/ui/motion/transaction.kova`、`x/ui/modifier_env.kova`、`x/ui/drawn_component.kova` | 先复用现有回放 | 文件预览、标签栏有连续空间关系，高收益、中 |
| P1 排版、路径省略、图标 | `x/ui/style.kova`、`x/ui/paragraph_shaper.kova`、`x/ui/svg.kova`、`x/ui/paint.kova`、`mod.kova` | `src/pal/text_pal_dwrite.cpp`、`src/pal/render_pal_d2d.cpp` | 文件路径、终端混排和工具栏一致，高收益、中 |
| P1 独立 visual 试点 | `x/ui/motion/transaction.kova`、`x/ui/drawn_component.kova`、`x/ui/window_shell.kova` | `src/ui_host/win32/window_shell_win32.cpp`、`src/pal/render_pal_d2d.cpp` | 浮层移动时免重栅，收益依场景、大 |
| P2 局部模糊、内影、连续角与圆锥渐变 | `x/infra/render/tape.kova`、`x/ui/paint.kova`、`x/ui/paint_primitives.kova`、`x/ui/theme/resolve.kova` | `src/pal/render_pal_d2d.cpp`、`src/ui_host/win32/window_shell_win32.cpp` | 命令面板、Quick Look 的材质细节，局部高收益、大 |

涉及宿主新增能力时同步检查 `include/kova/pal/kova_window_shell.h` 与 `x/ui/window_shell.kova`，采用版本化扩展，保留旧宿主回退。P0 先建立原生基线再改样式。P1 的布局动画可先走重绘路径，独立 visual 必须通过第 2.5 节计数验收。P2 模糊仅在目标设备帧预算和高对比回退都通过后默认启用。

**首批演示脚本**

- **kova-files**　快速扫过文件行，切换两次侧栏选中项，再打开并立即关闭预览。看胶囊能否中途折返、路径末段是否可读、退场后能否立即操作列表。
- **kova-task**　连续切换 9.99%、11.11%、88.88%、100.00%，同时更新内存和网速。看小数点、单位和列边界是否稳定。高频排序默认不做整表位移动画。
- **terminal**　在 125% 和 175% 屏幕间拖动窗口，切换标签、拖动分栏并输入中英文。只动画标签指示条和外壳反馈，字符网格、输入回显、光标定位保持即时。
