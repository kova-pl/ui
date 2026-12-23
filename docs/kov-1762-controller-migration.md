# KOV-1762 (M1) — `Controller` 迁移至 `EntityStore`：旧调用点清点与兼容方案

> 以下是 M1 试点记录。U1–U3 的现行接口见[控件状态与异步结果](widget-controller.md)。同步控件使用挂载作用域内的 `Controller[T]`，异步写入由 `ControllerStore[T]` 负责。

> 对应工单：[KOV-1762](https://linear.app/jihu%61yu/issue/KOV-1762)（隶属 [KOV-1759](https://linear.app/jihu%61yu/issue/KOV-1759)）
> 基线提交：`kova-pl/ui@7ff00a3370950128d0079156baede3e1212f6666`
> 参考标准库：`kova-pl/kova:std/collections/entity_store.kova`（blob `ee1cb41a00360a9c079f521e5492beef182e5948`，`v0.5.0` / `7bd851c` 一致）

## 1. 试点改造总结

- `x/ui/controller.kova` 已完全移除 `ArenaMgr`、`ArenaRef`、`*mut ControllerState[T]` 与全部 `unsafe` 块（当前 **0 `unsafe`、0 裸指针、0 单元素 `Vec`**）。
- UI 线程独占 `@unique ControllerStore[T]`（底层封装 `EntityStore[ControllerState[T]]` + 单调 `store_epoch: u64` + `DeferredReclaimQueue`）。
- `ControllerId` 包装 `EntityId` + `store_epoch: u64`；`MutationTicket` 仅保存纯值 `(ControllerId, epoch: u64)`，跨挂起零借用、零指针。
- **未修改任何其他 UI 产品文件**（严格未触碰 `x/ui/drawn_component.kova`、`x/ui/subscription_owner.kova`、`x/ui/base.kova`、`x/ui/behaviors/*.kova`）。

## 2. 为什么 `pending` 引用计数可以安全删除

| 维度 | 旧实现（`ArenaMgr` + `*mut`） | 新实现（`EntityStore` + `ControllerId`） |
| --- | --- | --- |
| `MutationTicket` 载荷 | 持有 `Controller[T]`（含裸指针 `*mut` 与 `ArenaMgr`） | 仅持有纯值 `ControllerId`（`store_id/index/generation/store_epoch`）+ `epoch: u64` |
| `destroy()` 时仍有在途任务 | **禁止释放**，必须用 `pending > 0` 延迟到最后一个票据 `release_ticket()` 才 `arena.destroy()`，否则 UAF | **可立即 `store.remove()` 释放并执行 `Drop`**（`busy_depth > 0` 时入队 `DeferredReclaimQueue` 帧末释放） |
| 迟到票据 / 槽位复用安全 | 依赖 `retiring` + `pending` 计数 | `EntityStore.validate_id` 按 `generation` 拒绝旧句柄，返回 `Err("unmounted")`，绝不误改新实例 |
| 观测性计数 | 耦合在内存释放逻辑中 | 可选保留只读 `in_flight_tickets`（仅统计用，绝不阻塞内存回收） |

## 3. 旧 `Controller[T]` API 调用点全量清点（基线 `7ff00a33`）

以下文件在基线 `7ff00a33` 中引用旧的可复制 `Controller[T]` 句柄（本 M1 试点按工单范围未修改这些文件，待全仓采纳 M1 结论后分批接线）：

### 产品源码（`x/ui/`）

| 文件 | 典型行号 | 用法 | 迁移兼容方案 |
| --- | --- | --- | --- |
| `x/ui/base.kova` | L8, L78, L84, L111, L200, L237, L336, L413, L490, L551, L581, L981–982, L1144, L1162, L1195 | `ControlSignal[T]`、`TabsController`、Props 中的 `Option[Controller[T]]` | 将 Props 中 `Option[Controller[T]]` 替换为 `Option[ControllerId]`；由 UI 根/宿主传入 `mut ControllerStore[T]` 进行同步 `apply_change` / `read_value` |
| `x/ui/behaviors/combobox.kova` | L268, L298 | 接收 `controller: Controller[K]` | 改为接收 `(mut store: ControllerStore[K], id: ControllerId)` 或由上层分发事件回调 |
| `x/ui/behaviors/form.kova` | L124, L135 | 内部 `Controller[T].create(...)` | 由表单宿主 `FormStore` 持有 `ControllerStore[T]` 并分配 `ControllerId` |
| `x/ui/behaviors/listbox.kova` | L131 | `select(..., controller: Controller[K], ...)` | 改为接收 `(mut store: ControllerStore[K], id: ControllerId)` |
| `x/ui/behaviors/slider.kova` | L168, L175, L238, L246 | `Slider` / `RangeSlider` 绑定 `Controller[f64]` / `Controller[RangeValue]` | 改为保存 `ControllerId`，在 UI 事件处理入口借用对应类型 Store 提交 |
| `x/ui/vocab.kova` | L129, L179 | 文档/词汇表描述字符串 | M1 合入主线后同步更新 API 词条为 `ControllerStore[T]` / `ControllerId` |

### 测试与合规用例（`tests/`）

| 文件 | 典型行号 | 说明 |
| --- | --- | --- |
| `tests/pure_kova/test_clock_controller.kova` | L20, L175, L213, L242, L280, L288 | 旧 `Controller[T]` 并发测试与 `E0729` 负例测试；待全仓切换时更新为 `ControllerStore[i64]` |
| `tests/pure_kova/test_kov1515_guards.kova` | L17, L25–59 | KOV-1515 围栏测试；新 `tests/pure_kova/test_controller_entity_store.kova` 已完整覆盖等价及更强场景 |
| `tests/pure_kova/test_ui_kit_forms.kova` | L17, L78, L89 | 表单组件测试，随 `x/ui/base.kova` 一起切换 |
| `tests/pure_kova/test_ui_kit_full_showcase.kova` | L22, L1040–1050 | Showcase 测试，随 `x/ui/base.kova` 一起切换 |
| `tests/stage1_conformance/ui_behaviors_base.kova` | L149–600 | Behaviors 基准测试，随 `x/ui/behaviors/` 一起切换 |
| `tests/stage1_conformance/ui_behaviors_extended.kova` | L20, L56, L113, L137 | 扩展 Behaviors 测试，随 `x/ui/behaviors/` 一起切换 |

## 4. 本地 MacBook `kova 0.5.0` 复验命令

```bash
# 1. 类型检查与运行 M1 专属回归（含非平凡 Drop 64 轮反复挂载与内存消毒）
kova check x/ui/controller.kova
kova run tests/pure_kova/test_controller_entity_store.kova --sanitize=mem

# 2. 静态门禁
python3 scripts/check_decpp_budget.py --strict
```
