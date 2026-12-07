# ADR-P1：平台宿主、窗口、SurfaceSlot 与事件合同（KOV-933）

## 1. 核心决策
- `keel-platform`（当前仓库包路径 `x.infra.platform`）提供与后端无关的 `AppHost / Window / SurfaceSlot / HostEvent / FrameClockTick / HostCapabilities`。
- **零 SDL 泄露**：公共 API 严禁出现任何 `SDL_*` 类型或常量；SDL3 仅作为 V1 顶层窗口的默认私有适配器。
- **单一事件模型**：`HostEvent` 直接承载 `x.ui.events.{KeyEvent, PointerEvent, WheelEvent}`，绝不定义第二套键盘/指针/滚轮结构。

## 2. 线程亲和与关闭/取消顺序
- 默认强制主线程亲和（`main_thread_required = true`），跨线程调用返回 `HostError.WrongThread`。
- 严格五阶段关闭顺序：`Running -> CancelingChildren -> DetachingSurfaces -> FlushingEvents -> DestroyingWindow -> Stopped`，杜绝 surface 释放后仍分发事件或回调悬空。
