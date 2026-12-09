# ADR-R1：DisplayList、PaintCtx 与 RenderSurface 合同（KOV-935）

## 1. 核心决策
- `keel-render`（`x.infra.render`）定义平台与后端无关的有界 `DisplayList`（上限 65536 ops、clip/transform 栈深上限 64）。
- 所有颜色强制 premultiplied alpha（`r, g, b <= a`），严格保持绘制顺序与 `z_order`。
- `Paintable.paint` 标注 `@no_suspend`，禁止在 paint 期间修改业务状态、阻塞或直接调用 WebGPU。
- 支持确定性序列化与 replay，供软件参考后端、GPU 批处理与离屏测试共用。
