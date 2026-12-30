# Kova UI Android 原生架构设计（`KRT1` / `KAI1` 系统 Skia 复用方案）

> 状态：Step 1 冻结契约（对应 `include/kova/pal/kova_android_tape_wire.h` v1）  
> 目标版本：`minSdk = 28`（Android 9） · `compileSdk = 36` · `ABI = arm64-v8a / x86_64`  
> 关联文档：[KOVA_ANDROID_TOOLCHAIN_FEEDBACK.md](file:///D:/oss/kova-ui/docs/KOVA_ANDROID_TOOLCHAIN_FEEDBACK.md) · [KOVA_COMPILER_SIZE_FEEDBACK.md](file:///D:/oss/kova-ui/docs/KOVA_COMPILER_SIZE_FEEDBACK.md) · [packaging/android/README.md](file:///D:/oss/kova-ui/packaging/android/README.md)

---

## 一、 核心设计原则与体积对比

Android 平台自带经过长期硬件加速与厂商调优的 **系统级 Skia**（通过 `android.graphics.Canvas` / `RenderNode` / `RenderEffect` 暴露）、**Minikin/HarfBuzz/ICU** 文本排版栈（通过 `StaticLayout.Builder` 暴露）以及 **硬解图像栈**（通过 `ImageDecoder` 暴露）。

`kova-ui` Android 后端采用 **“Kova 纯业务与布局 → 紧凑二进制帧指令流 `KRT1` → 系统 Skia 硬件加速重放”** 的架构，从根源上规避跨平台框架的体积与维护税：

| 方案 | 额外渲染引擎体积 | 文本/CJK/Emoji 字体回退 | 闲置 CPU 占用 | 与系统毛玻璃/预测返回集成 |
| :--- | ---: | :--- | :--- | :--- |
| Flutter（自带 Impeller/Skia + Dart VM） | **~15–20 MiB** | 需自行管理或裁剪回退字体 | 低（仍有引擎线程开销） | 需平台通道桥接 |
| React Native（JS 引擎 + 原生桥） | **~8–15 MiB** | 系统视图原生，但通信开销高 | 低至中 | 原生控件较好，自定义绘制弱 |
| Kova 自带静态 Skia 方案 | **~12–16 MiB** | 需额外捆绑 HarfBuzz/FreeType | 低 | 难以复用 `RenderEffect` |
| **Kova `KRT1` + 系统 Skia（本方案）** | **0 MiB（复用系统）** | **100% 复用系统字体/BiDi/Emoji** | **0%（脏标驱动唤醒）** | **原生 `RenderEffect` / `WindowInsetsCompat` / 预测返回** |

> **关键约束**：不破坏现有 `kova-notes` 桌面端消费路径（`x/ui/window_shell.kova`、`x/ui/shadcn/*`、`include/kova/pal/kova_window_shell.h`、`x/infra/render/tape.kova`、`src/pal/render_pal*.cpp`、`build/window/sdk/`）。`KRT1` 作为独立的新增协议层存在，并通过纯 Kova 桥接器无损承接现有 `Painter` / `PaintRecording` 指令流。

---

## 二、 总体分层架构与现有 `KMB1` 共存

仓库内 `packaging/android/` 已经存在一套面向原生控件树的 **`KMB1` 挂载器**（`0x31424D4B`，定义于 [kova_mount_wire.h](file:///D:/oss/kova-ui/include/kova/pal/kova_mount_wire.h)，实现于 `src/ui_host/android/{android_host,android_jni}.cpp` 与 `KovaView.kt` / `KovaMounter.kt`）。

`KRT1` 渲染通道与 `KMB1` 原生视图挂载器采用**完全并存、互不侵入**的双轨架构：
- **`KMB1`（保留不变）**：适合需要直接嵌入系统原生表单控件、无障碍节点树或与宿主混合布局的场景。
- **`KRT1`（本方案新增）**：适合高帧率自绘、设计系统像素级一致性（Shadcn Zinc / 阴影 / 渐变 / 毛玻璃 / 自定义路径）以及 0 依赖跨端同源渲染。

```mermaid
flowchart TB
    subgraph KovaLayer["Kova 业务与 UI 核心（跨平台复用）"]
        App["应用状态 / 组件树 / x/ui/shadcn"]
        Mobile["x/ui/mobile.kova<br/>SafeArea / 多点触控 / 手势识别 / IME / SizeClass"]
        Painter["x/ui/paint.kova<br/>Painter / PaintRecording (x/infra/render/tape.kova)"]
        Bridge["x/ui/android_tape.kova<br/>KrtEncoder + Painter→KRT1 无损桥接 + KAI1 编解码"]
        App --> Mobile
        App --> Painter
        Painter --> Bridge
    end

    subgraph Wire["冻结跨语言二进制契约（include/kova/pal/kova_android_tape_wire.h）"]
        KRT1["KRT1 帧指令流<br/>32B 帧头 + 变长指令 (LE, 0xRRGGBBAA, dp)"]
        KAI1["KAI1 输入事件包<br/>40B 固定头 + 0..256B UTF-8"]
    end

    subgraph NativeCpp["C++20 原生宿主层（src/ui_host/android/window_shell_android.cpp）"]
        Shell["AndroidTapeShell<br/>双缓冲最新 KRT1 + atomic dirty<br/>MPSC KAI1 输入队列 + AChoreographer 回调"]
        JNI["JNI 桥接<br/>NewDirectByteBuffer 零拷贝输出<br/>DirectByteBuffer/ByteArray 输入"]
        Shell <--> JNI
    end

    subgraph AndroidKotlin["Android Kotlin 宿主层（packaging/android/src/main/java/org/kova/ui/）"]
        Activity["KovaHostActivity<br/>Edge-to-Edge / WindowInsetsCompat / 预测性返回"]
        Surface["KovaSurfaceView<br/>仅脏标时注册 Choreographer (0% 闲置 CPU)"]
        Decoder["KovaTapeDecoder (纯 Kotlin/JVM)<br/>零 android.* 依赖，可脱离模拟器单测"]
        Renderer["KovaTapeRenderer (系统 Skia Canvas)<br/>StaticLayout LRU / ImageDecoder LRU / RenderEffect"]
        IME["KovaImeInputConnection<br/>commit / preedit / delete / action"]
        Activity --> Surface
        IME --> Surface
        Surface --> Decoder --> Renderer
    end

    subgraph Coexist["现有原生控件挂载轨道（保持不变）"]
        KMB1["KMB1 (0x31424D4B)<br/>KovaView / KovaMounter / android_host.cpp"]
    end

    Bridge -->|"完整帧字节"| KRT1 --> Shell
    JNI -->|"DirectByteBuffer (零拷贝)"| Surface
    Surface -->|"MotionEvent / IME / Insets / Back"| KAI1 --> JNI
    KAI1 --> Mobile
```

---

## 三、 帧调度与 0% 闲置 CPU 机制

核心原则：**无状态变更、无动画、无输入时，不向 `Choreographer` 注册任何回调，UI 线程与渲染线程完全休眠（0% CPU 占用）。**

```mermaid
sequenceDiagram
    participant User as 用户 / 系统事件
    participant Act as KovaHostActivity / IME
    participant View as KovaSurfaceView
    participant Shell as C++ AndroidTapeShell
    participant Eng as Kova 引擎线程
    participant Skia as 系统 Skia Canvas

    Note over View,Shell: 闲置态：未注册 Choreographer，CPU = 0%
    User->>View: 触摸 / 输入法 / 旋转 / 预测返回
    View->>Shell: nativePushInputPacket(KAI1)
    Shell->>Eng: MPSC 队列唤醒
    Eng->>Eng: 更新状态 / 布局 / 生成 PaintRecording
    Eng->>Eng: 桥接为 KRT1 帧
    Eng->>Shell: submit_tape(KRT1)（写入后台缓冲并原子交换 + dirty=true）
    Shell->>View: 触发 wake 回调（若尚未预约下一 VSync）
    View->>View: Choreographer.postFrameCallback(this)
    Note over View: 下一 VSync 到达
    View->>Shell: nativeAcquireTapeBuffer()（zero-copy DirectByteBuffer）
    View->>View: KovaTapeDecoder.decode(buffer)
    View->>Skia: KovaTapeRenderer.render(canvas, frame)
    View->>View: dirty 已消费；若无新脏标则不再注册下一帧回调
    Note over View,Shell: 回到闲置态，CPU = 0%
```

关键线程与并发安全不变量：
1. **最新帧合并（Coalescing）**：引擎在高刷新率下若连续提交多帧，`AndroidTapeShell` 双缓冲只保留最新一帧完整 `KRT1`，避免帧积压导致的触控延迟飙升。
2. **输入保序（FIFO）**：`KAI1` 输入事件经互斥保护的 FIFO 队列按到达顺序传递，严禁丢弃 `TOUCH_UP`、`TOUCH_CANCEL` 或 `IME_COMMIT` 状态转换事件。
3. **零拷贝传输**：`nativeAcquireTapeBuffer` 通过 `NewDirectByteBuffer` 直接将双缓冲只读视图暴露给 Kotlin `KovaTapeDecoder`，每帧免去整帧字节数组分配与拷贝。
4. **单次 VSync 预约去重**：通过 `frameScheduled` 标志避免在同一 VSync 周期重复调用 `postFrameCallback`。

---

## 四、 冻结二进制线协议（`KRT1` + `KAI1`）

权威机器可读定义位于 [kova_android_tape_wire.h](file:///D:/oss/kova-ui/include/kova/pal/kova_android_tape_wire.h)。

通用约定：
- 全部整数与 IEEE-754 `f32` 均为 **小端字节序（Little-Endian）**。
- 颜色统一采用非预乘 **`0xRRGGBBAA`**；Android `Canvas` 端转换为 `ARGB`：`((c & 0xFF) << 24) | (c >>> 8)`。
- 坐标单位为逻辑 **`dp`**，重放时统一乘以帧头 `density`。
- 严格边界校验：任意未知操作码、非法 `version`/`magic`、非有限 `f32`、`density <= 0`、`cursor + 4 + payload_len > total` 或末尾存在未消费字节时，**必须立即拒绝且不得越界或崩溃**。

### 4.1 `KRT1` 帧头（固定 32 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| `0` | `u32` | `magic` | 固定 `0x3154524B`（小端字节 `"KRT1"`） |
| `4` | `u16` | `version` | 固定 `1` |
| `6` | `u16` | `flags` | `bit0=DARK_MODE (0x01)` · `bit1=DIRTY_RECT (0x02)` · `bit2=EDGE_TO_EDGE (0x04)` |
| `8` | `u32` | `op_count` | 后续命令的精确条数 |
| `12` | `u32` | `payload_bytes` | 32 字节帧头后的载荷总字节数（`total = 32 + payload_bytes`） |
| `16` | `f32` | `viewport_w_dp` | 逻辑视口宽度（dp），须有限且 `>= 0` |
| `20` | `f32` | `viewport_h_dp` | 逻辑视口高度（dp），须有限且 `>= 0` |
| `24` | `f32` | `density` | 像素密度缩放系数，须有限且 `> 0` |
| `28` | `u32` | `clear_rgba` | 清屏颜色 `0xRRGGBBAA`；`0` 表示不清屏 |

### 4.2 `KRT1` 命令头与 19 个操作码

每条命令前导 4 字节：`u8 op`, `u8 flags`, `u16 payload_len`（不含此 4 字节头）。

| Op | 名称 | `payload_len` | 载荷布局（小端）与 `flags` |
|---:|---|---:|---|
| `0x01` | `KRT_OP_SAVE` | `0` | — |
| `0x02` | `KRT_OP_RESTORE` | `0` | — |
| `0x03` | `KRT_OP_TRANSLATE` | `8` | `f32 dx, dy` |
| `0x04` | `KRT_OP_SCALE` | `8` | `f32 sx, sy` |
| `0x05` | `KRT_OP_ROTATE` | `4` | `f32 radians` |
| `0x06` | `KRT_OP_CLIP_RECT` | `16` | `f32 x, y, w, h` |
| `0x07` | `KRT_OP_CLIP_RRECT` | `20` | `f32 x, y, w, h, radius` |
| `0x08` | `KRT_OP_DRAW_RECT` | `24` | `f32 x, y, w, h; u32 rgba; f32 stroke_w`（`bit0: 0=Fill, 1=Stroke`） |
| `0x09` | `KRT_OP_DRAW_RRECT` | `28` | `f32 x, y, w, h, radius; u32 rgba; f32 stroke_w`（`bit0: 0=Fill, 1=Stroke`） |
| `0x0A` | `KRT_OP_DRAW_CIRCLE` | `20` | `f32 cx, cy, r; u32 rgba; f32 stroke_w`（`bit0: 0=Fill, 1=Stroke`） |
| `0x0B` | `KRT_OP_DRAW_LINE` | `24` | `f32 x0, y0, x1, y1; u32 rgba; f32 stroke_w` |
| `0x0C` | `KRT_OP_DRAW_SHADOW` | `36` | `f32 x, y, w, h, radius, dx, dy, blur_sigma; u32 rgba` |
| `0x0D` | `KRT_OP_DRAW_GRADIENT_RRECT` | `44` | `f32 x, y, w, h, radius, x0, y0, x1, y1; u32 rgba0, rgba1`（`bit0: 0=Linear, 1=Radial(cx=x0,cy=y0,r=x1)`） |
| `0x0E` | `KRT_OP_DRAW_TEXT` | `24+utf8_len` | `f32 x, y, max_w, font_size; u32 rgba; u16 weight; u16 utf8_len; u8[utf8_len]`（`bit0=italic, bit1=mono, bit2=tnum, bit3=ellipsize, bit4=top_left_y`） |
| `0x0F` | `KRT_OP_DRAW_IMAGE` | `32` | `u64 image_id; f32 x, y, w, h, radius, opacity`（`bits0..1: 0=Cover, 1=Contain, 2=Fill`） |
| `0x10` | `KRT_OP_BACKDROP_BLUR` | `28` | `f32 x, y, w, h, radius, blur_sigma; u32 tint_rgba` |
| `0x11` | `KRT_OP_DRAW_PATH` | `12+nv+nf*4` | `u32 rgba; f32 stroke_w; u16 nv; u16 nf; u8[nv] verbs; f32[nf] coords`（动词：`0=Move(2f), 1=Line(2f), 2=Quad(4f), 3=Cubic(6f), 4=Close(0f)`；`bit0=Stroke, bit1=EvenOdd`） |
| `0x12` | `KRT_OP_PUSH_ALPHA` | `4` | `f32 alpha`（`[0.0..1.0]`） |
| `0x13` | `KRT_OP_POP_ALPHA` | `0` | — |

### 4.3 `KAI1` 输入事件包（固定 40 字节 + `utf8_len`）

| 偏移 | 类型 | 字段 | 按 `kind` 的语义 |
|---:|---|---|---|
| `0` | `u32` | `magic` | 固定 `0x3149414B`（小端字节 `"KAI1"`） |
| `4` | `u16` | `kind` | `1=TOUCH_DOWN, 2=TOUCH_MOVE, 3=TOUCH_UP, 4=TOUCH_CANCEL, 5=RESIZE, 6=INSETS, 7=IME_COMMIT, 8=IME_PREEDIT, 9=IME_STATE, 10=BACK_GESTURE, 11=LIFECYCLE, 12=KEY` |
| `6` | `u16` | `utf8_len` | `0..256` 尾随 UTF-8 字节数（仅 `IME_COMMIT`/`IME_PREEDIT`） |
| `8` | `i32` | `arg0` | `pointer_id` / `preedit_cursor` / `ime_visible(0/1)` / `back_phase(0=Start,1=Prog,2=Commit,3=Cancel)` / `lifecycle(0=Resume,1=Pause,2=LowMem,3=SurfLost,4=Dark,5=Light)` / `key_code` |
| `12` | `i32` | `arg1` | `pointer_count` / `ime_action` / `back_edge(0=Left,1=Right)` / `key_mods` |
| `16` | `u64` | `timestamp_ms` | 单调毫秒时间戳 |
| `24` | `f32` | `a` | `touch_x` / `w_dp` / `inset_top` / `back_progress` |
| `28` | `f32` | `b` | `touch_y` / `h_dp` / `inset_bottom` / `ime_height_dp` |
| `32` | `f32` | `c` | `pressure` / `density` / `inset_left` |
| `36` | `f32` | `d` | `touch_major` / `inset_right` |

### 4.4 跨语言黄金验证向量（`GOLDEN_KRT1_V1`，155 字节）

Kova、C++、Kotlin 三端解码器与编码器均须逐字节对齐以下 6 命令基准帧：
- 帧头：`412.0 × 915.0 dp`, `density = 3.0`, `flags = 0x05`（`DARK_MODE | EDGE_TO_EDGE`）, `clear_rgba = 0x09090BFF`, `op_count = 6`
- 命令序列：
  1. `DRAW_RRECT(16, 60, 380, 120, 12, 0x18181BFF, 0, flags=0)` → `4 + 28 = 32 B`
  2. `BACKDROP_BLUR(16, 200, 380, 64, 16, 12.0, 0x141418CC)` → `4 + 28 = 32 B`
  3. `SAVE()` → `4 B`
  4. `TRANSLATE(24, 96)` → `4 + 8 = 12 B`
  5. `DRAW_TEXT(0, 0, 340, 16.0, 0xFAFAFAFF, weight=600, utf8="你好 Kova", flags=0)`（UTF-8 `E4 BD A0 E5 A5 BD 20 4B 6F 76 61`，11 B）→ `4 + 24 + 11 = 39 B`
  6. `RESTORE()` → `4 B`
- 长度：`payload_bytes = 32 + 32 + 4 + 12 + 39 + 4 = 123`，`total = 32 + 123 = 155` 字节。

---

## 五、 系统渲染能力复用与 API 分级策略

| 能力 | Android API 复用实现 | 兼容与降级策略 |
| :--- | :--- | :--- |
| 硬件加速矢量/图形 | `android.graphics.Canvas` + `Path` + `Paint.setAntiAlias(true)` | `minSdk = 28` 全版本一致 |
| 渐变与阴影 | `LinearGradient` / `RadialGradient` + `Paint.setShadowLayer` | 全版本一致；圆角裁剪通过 `clipPath` |
| 文本排版（CJK / Emoji / BiDi） | `StaticLayout.Builder` + 字体/字重/等宽/`tnum` 特征 + **LRU 布局缓存** | 零自带字体文件，自动命中系统回退字体链 |
| 图片解码与纹理 | `ImageDecoder` + `Bitmap` **LRU 资源注册表**（按 `image_id` 索引） | 支持 `Cover` / `Contain` / `Fill` 与圆角裁剪 |
| 实时背景毛玻璃（`BACKDROP_BLUR`） | **API 31+**：`RenderEffect.createBlurEffect` + `RenderNode` | **API 28–30**：优雅降级为同色系半透明 Scrim 遮罩 |
| Edge-to-Edge 与 SafeArea | `WindowCompat.setDecorFitsSystemWindows(window, false)` + `WindowInsetsCompat`（`systemBars` + `displayCutout` + `ime`） | 统一换算为 `dp` 后经 `KAI1` `INSETS` / `IME_STATE` 派发 |
| 多点触控与输入法 | `MotionEvent` 多指轨迹（含 `pointer_id` / `pressure` / `touch_major`） + `BaseInputConnection` | `IME_COMMIT` / `IME_PREEDIT` UTF-8 长度上限 256B |
| 预测性返回（Android 14+） | `OnBackPressedCallback`（`handleOnBackStarted/Progressed/Pressed/Cancelled`） | 实时上报 `back_phase`、`back_edge`、`back_progress ∈ [0,1]` |

---

## 六、 三步演进路线图

1. **Step 1（契约与反馈 — Slice A1）**
   - 冻结 `include/kova/pal/kova_android_tape_wire.h`（C11/C++20 零依赖通过 `-Wall -Wextra -Wpedantic -Wconversion -Werror` 与 `/W4 /WX`）。
   - 交付本架构文档与基于实证探针的 [KOVA_ANDROID_TOOLCHAIN_FEEDBACK.md](file:///D:/oss/kova-ui/docs/KOVA_ANDROID_TOOLCHAIN_FEEDBACK.md)。
2. **Step 2（纯 Kova 能力与桌面 Android 15 模拟器预览 — Slice A2）**
   - 交付 `x/ui/mobile.kova`（SafeArea、10 指固定数组触控、确定性时钟手势识别器、IME、预测性返回、震动队列、断点分类）。
   - 交付 `x/ui/android_tape.kova`（`KRT1` 编解码、`Painter` → `KRT1` 无损桥接、`KAI1` 编解码、`GOLDEN_KRT1_V1`）。
   - 交付 `x/ui/mobile_preview.kova` 及桌面端可交互预览（暗色/亮色切换、虚拟 IME 键盘弹起、触控波纹、实时 `KRT1` 字节数/指令数/耗时遥测 HUD）。
3. **Step 3（Android NDK/JNI 宿主与 Kotlin 系统 Skia 重放 — Slice A3）**
   - 交付 `include/kova/ui_host/android_tape_shell.hpp` 与 `src/ui_host/android/window_shell_android.cpp`（双缓冲 + 0% 闲置 CPU + NDK `AChoreographer_postFrameCallback64` + JNI 零拷贝）。
   - 交付 `KovaTapeDecoder.kt`（纯 JVM 可测）、`KovaTapeRenderer.kt`（系统 Skia）、`KovaSurfaceView.kt`、`KovaImeInputConnection.kt`、`KovaHostActivity.kt` 与 `KovaTapeRendererTest.kt`。
   - **后续真机打包阶段（待 Kova SDK 补齐 Android 目标后启用）**：直接将 Step 2 的纯 Kova 应用编译为 `libkova_app.so`（`arm64-v8a` / `x86_64`），接入 `AndroidTapeShell::submit_tape`，执行 `:assembleRelease` 与 `:connectedDebugAndroidTest` 真机验收。
