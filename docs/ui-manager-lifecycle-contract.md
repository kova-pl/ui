# UI Manager 生命周期与所有权设计契约（M0 / KOV-1760）

> 对应工单：[KOV-1759](https://linear.app/jihu%61yu/issue/KOV-1759) / [KOV-1760](https://linear.app/jihu%61yu/issue/KOV-1760)
> 状态：M0 架构契约与可执行夹具已落盘（待在 MacBook 本地 `kova 0.5.0` 及 `KOV-1729` 同步基线上执行编译与运行时复验）

## 1. 基线与版本锚点（SHA Provenance）

| 资产 | 仓库 / 路径 | 固定 SHA / Tag | 说明 |
| --- | --- | --- | --- |
| UI 试验基线 | `kova-pl/ui` (PR #263 快照) | `7ff00a3370950128d0079156baede3e1212f6666` (`7ff00a3`) | Kova v0.5.0 所有权迁移快照；最终需在 `KOV-1729` 合入 `main` 后复验 |
| Kova 编译器 `v0.5.0` | `kova-pl/kova` tag `v0.5.0` | tag `b2d6720ac5784bb4e2862ec083e0d8b753c1bd80` → commit `e48c97b833c63969402514da8780fc3c0ad847f9` | 正式 `v0.5.0` 发布基线 |
| Kova 固定提交 `7bd851c` | `kova-pl/kova` | `7bd851c4a2bd0f07dbc85e51bab428c25f5fad88` | `refactor(runtime): remove LocalGC and reserve L1 reclaim (KOV-1710)` |
| `EntityStore` 标准库参考 | `kova-pl/kova:std/collections/entity_store.kova` | blob `ee1cb41a00360a9c079f521e5492beef182e5948` | 经核验在 `v0.5.0` 与 `7bd851c` 两个提交中 blob SHA 完全一致（仅需记录一次） |

---

## 2. 硬禁令（Hard Bans）

在 `KOV-1759` 及其全部子里程碑（M0–M4）的 UI 代码与测试中，以下行为**绝对禁止**：

1. **零裸指针**：严禁新增 `*mut T` / `*const T`、指针算术或 `ptr.from_addr` 读写共享状态。
2. **零 `unsafe`**：严禁新增 `unsafe { ... }` 块（标准库内部 `EntityStore` 封装之外，UI 层必须 100% safe Kova）。
3. **零单元素容器逃逸**：严禁使用单元素 `Vec[T]` / `BoundedVec[T]` 充当可变共享盒（interior mutability workaround）来绕过所有权检查。
4. **零关闭诊断**：严禁通过抑制编译器诊断或修改检查门禁绕过所有权、效果或借用错误。
5. **借用仅限同步段**：任何 `EntityStore` 借用回调必须处于同步段（`@no_suspend`）；跨挂起边界（`TaskMgr` / `select` / 异步事件循环）**只能传递纯值领域 ID（`EntityId` 包装体）、业务 epoch 与独立拥有的数据**。
6. **按类型建 Store，不扩泛型**：每个领域实体（`Controller`、`DrawnComponent`、`Subscription`、`ParagraphCache`）建立独立的按类型单一所有者 Store；不引入类型擦除容器（`dyn Any`）或泛化宏/新语法。
7. **绝不自行扩展语法**：遇到编译器或标准库缺口时，只提交最小复现、诊断码与影响范围，不修改语言语法。

---

## 3. 生命周期状态机（Lifecycle State Machine）

每个由 UI 线程按类型 Store 托管的实体遵循严格单调的五态生命周期，并与 `x.app.scope.ScopePhase`（`Open` → `Draining` → `Quiet`）对齐：

```text
[Unallocated]
      | insert(move state) -> EntityId (gen = g, epoch = 0)
      v
[Active / Mounted]  <--- ScopePhase.Open
      |  - 允许 issue_epoch() / Prepare，递增 business mutation_epoch
      |  - 允许同步 read / modify (受 @no_suspend 借用边界约束)
      |  - 允许 Commit (需同时校验: EntityId 有效 && !unmounted && ticket.epoch == state.mutation_epoch)
      |
      | unmount() 或 destroy()
      v
[Unmounted / Draining]  <--- ScopePhase.Draining
      |  - unmounted = true，禁止新发票 (issue_epoch 返回 Err("unmounted"))
      |  - 所有迟到 Commit 返回 Err("unmounted")，不得写入新实例
      |  - 若当前处于同步回调/遍历的 Busy 窗口：进入 DeferredReclaimQueue，不重入修改 Store
      |  - 若无同步 Busy 租约：可直接 remove() 或入队等待帧末 flush_reclaim()
      v
[DeferredReclaim]  <--- 队列中等待确定性清理
      | flush_reclaim() (UI 线程帧边界 / 事件循环安全点)
      |  - 对每个排队 ID 执行幂等 store.remove(id)
      |  - 保证非平凡 Drop 恰好触发一次 (drop_count == 1)
      v
[Reclaimed / Slot Freed]  <--- ScopePhase.Quiet
      |  - SlotMap 释放槽位并递增槽位 generation (g -> g + 1)
      |  - 后续复用该物理槽位的新实体持有 (index, g + 1)，旧 Handle 必然返回 StaleOrInvalidEntity
```

### 状态不变量

- **单调不可逆**：实体进入 `Unmounted` / `Retiring` 后永不回到 `Active`；重新挂载必须分配新实体（新 `generation`）。
- **精确一次析构（Exactly-Once Drop）**：无论触发路径是同步 `destroy()`、延迟 `flush_reclaim()`、还是 Store 整体 `Drop`，实体的 `Drop` 必须且仅能执行一次；重复 `destroy()` / 重复 `cancel()` / 重复 `remove()` 必须幂等且不二次释放。
- **零静默丢失**：事件循环安全点执行 `flush_reclaim()` 后，`pending_reclaim_len()` 必须归零，禁止把待回收对象静默遗留在队列中。

---

## 4. Owner 树与按类型单一所有者 Store 拓扑

UI 线程是全部 Store 的**唯一逻辑所有者**（Single-Owner Thread Affine）：

```text
UiThreadRoot (AppScopes: ScopeKind.Application)
 ├── ControllerStore[T]      (@unique, owns EntityStore[ControllerState[T]] + DeferredReclaimQueue)  [M1: KOV-1762]
 ├── DrawnComponentStore     (@unique, owns EntityStore[DrawnComponentState] + DeferredReclaimQueue) [M2]
 ├── SubscriptionStore       (@unique, owns EntityStore[SubscriptionEntry]   + DeferredReclaimQueue) [M3]
 └── ParagraphCacheStore     (@unique, owns EntityStore[ParagraphCacheEntry] + DeferredReclaimQueue) [M4]
```

### 跨边界引用规则

- Store 之间**只保存强类型值句柄**（`ControllerId`、`ComponentId`、`SubscriptionId`、`ScopeId`），不保存子 Store 引用或对象指针。
- 业务回调（如 `on_value_change`）必须在 **`EntityStore.modify` 租约释放之后**在 UI 线程触发，避免回调重入触发同一 Store 的借用冲突或结构修改。

---

## 5. 代际 Handle 与双层身份模型

为同时防范 **UAF / 槽位复用** 与 **同实例异步乱序写入（KOV-1515）**，UI Manager 明确区分两层代际编号：

| 层次 | 类型与来源 | 递增时机 | 解决的问题 | 失效返回值 |
| --- | --- | --- | --- | --- |
| **Layer 1：对象代际（Object Generation）** | `EntityId { store_id: u32, index: usize, generation: u32 }`（可选叠加 `store_epoch: u64`） | `EntityStore.remove` 释放槽位并重新 `insert` 时递增 `generation` | 防范悬垂句柄、跨 Store 混用、删除后槽位复用导致旧句柄误改新实例 | `Err(LeaseErr.StaleOrInvalidEntity)` → UI 语义映射为 `Err("unmounted")` |
| **Layer 2：业务纪元（Business Epoch）** | `ControllerState.mutation_epoch: u64` | 同一活跃实体每次 `issue_epoch()` / `Prepare` 或 `destroy()` 时单调递增 `+1` | 防范同一活跃实例的双异步请求乱序回写（旧请求晚于新请求返回） | `Err("stale_mutation")` |

### 地址复用与 `store_id` 边界说明（重要）

查阅 `std/collections/entity_store.kova`（blob `ee1cb41a00360a9c079f521e5492beef182e5948`）第 28–32 行：

```kova
pub fn new() -> EntityStore[T] {
    let slots = SlotMap[T].new()
    let id = builtin.truncate[u32](slots.instance_tag())
    return EntityStore[T] { slots: move slots, store_id: id }
}
```

- `store_id` 由 `slots.instance_tag()` 截断为 `u32` 生成，本质上与底层 `SlotMap` 实例标识/分配地址相关。
- **地址复用条件**：当旧 `EntityStore` 被销毁释放后，若紧接着在同一线程分配器 freelist 上创建新的 `EntityStore`，新实例的 `slots.instance_tag()` **可能复用到相同地址/低 32 位标签**，从而导致旧 `EntityId` 在 `validate_id` 中通过 `id.store_id == self.store_id` 检查并命中新 Store 的 0 号槽位（`generation == 1`）。
- **契约裁定**：
  1. 在测试中“未触发碰撞”**不能**作为全局唯一性证明。
  2. UI 层凡可能跨 Store 重建存活的包装句柄（如 `ControllerId`），必须在创建 Store 时携带显式单调 `store_epoch: u64`（由调用方或 `AppScopes` 根代际分配），并在查找前校验 `id.store_epoch == store.store_epoch`，从根本上杜绝销毁重建后的地址复用碰撞。

---

## 6. `Prepare → Commit → Cleanup` 三段式异步协议

```text
UI Thread (sync, @no_suspend)           Worker / Async Task (may suspend)
─────────────────────────────           ──────────────────────────────────
1. Prepare:
   store.issue_epoch(id)
   - 校验 live && !unmounted
   - mutation_epoch += 1
   - 返回纯值 MutationTicket(id, epoch)
   - [此时不持有任何借用/租约]  ──────>  2. Execute (跨挂起):
                                           仅携带 MutationTicket + 独立拥有数据
                                           执行 I/O / 计算 / select / wait
                                           将 (ticket, owned_result) 投递回 UI 队列
                                <──────
3. Commit (UI 线程事件循环):
   store.commit_ticket(move ticket, next, change)
   - 校验 store_epoch + EntityId live
   - 校验 !unmounted (否则 Err("unmounted"))
   - 校验 ticket.epoch == state.mutation_epoch (否则 Err("stale_mutation"))
   - 运行 @pure @no_alloc @no_suspend validator
   - 在 @no_suspend store.modify 内写入新值并取出通知回调句柄
   - [modify 租约结束]
   - 若存在 on_value_change，在租约外触发通知

4. Cleanup (UI 线程):
   - 取消路径: store.cancel_ticket(move ticket) 消耗票据（幂等无副作用）
   - 卸载路径: store.destroy(id) 或 store.defer_reclaim(id)
   - 帧末安全点: store.flush_reclaim() 确定性执行 remove + Drop
```

---

## 7. 延迟回收与 `Pending / Busy` 语义

### `Busy`（同步重入保护）

- 当 UI 线程正处于某个 Store 的遍历、批处理或回调派发临界区时（`busy_depth > 0`），禁止直接对同一个 Store 做结构性 `remove()`。
- 此时调用 `request_destroy(id)` / `defer_reclaim(id)` 会：
  1. 立即将该实体的逻辑状态置为 `unmounted = true`、`retiring = true`、`mutation_epoch += 1`（**即时生效的逻辑失效围栏**，确保同一帧后续逻辑无法再向其发票或提交）；
  2. 将 `EntityId` 压入 `DeferredReclaimQueue`（去重或幂等处理）；
  3. 当 `busy_depth` 归零后，在安全点调用 `flush_reclaim()` 统一执行 `store.remove(id)`，触发精确一次 `Drop`。

### `Pending`（在途异步任务计数：是否可删的正式结论）

- **旧 `ArenaMgr` + `*mut` 实现为何必须依赖 `pending`**：旧实现中 `MutationTicket` 持有裸指针 `*mut ControllerState[T]`；若在 `pending > 0` 时调用 `arena.destroy()`，在途任务恢复后解引用裸指针会直接触发 UAF。因此旧实现被迫用 `pending` 做手动引用计数延迟释放。
- **新 `EntityStore` 实现下 `pending` 的裁定**：
  - **内存安全维度：`pending` 可以完全删除**。由于 `MutationTicket` 不再持有指针或 `ArenaMgr`，仅持有纯值 `ControllerId + epoch`，`destroy()` 在无同步 `Busy` 租约时可以**立即** `store.remove(id)` 释放后端存储并运行 `Drop`；所有在途迟到票据回到 UI 线程重新查找时，由 `EntityStore.validate_id` 确定性返回 `Err(LeaseErr.StaleOrInvalidEntity)` → `Err("unmounted")`，彻底消除 UAF 与延迟内存驻留。
  - **可观测性维度（可选保留）**：若上层需要与 `AppScopes` 的 `ScopePhase.Draining -> Quiet` 对接或统计在途任务数，可将 `in_flight_tickets: i64` 仅作为 Store 级只读诊断计数器（**严禁**阻塞实体回收与内存释放）。

---

## 8. `EntityStore` v0.5.0 借用、失效与回调边界验证矩阵

> 重要区分：查阅 `std/collections/entity_store.kova`（blob `ee1cb41a`）可知：
> - `modify` 与 `modify_pair` 标注了 `@no_suspend` + `@effects_of(modifier)` 且接收 `mut self`；
> - **`read` 未标注 `@no_suspend` 且接收不可变 `self`**；
> 因此**绝不假定 `read` 与 `modify` 具备相同的挂起与重入防护能力**。

| 编号 | 验证场景 | 预期防护层级 | 诊断码 / 返回值 | 对应夹具 |
| --- | --- | --- | --- | --- |
| M0-01 | 含 `@unique` 容器与 `Drop` 计数器的实体执行 `insert/read/modify/remove` | 正例通过 | `drop_count == 1` | `tests/pure_kova/test_ui_manager_m0_contract.kova` |
| M0-02 | `modify` / `modify_pair` 回调内错误提前返回（`try`/`Err`）后重新 `read`/`modify` | 正例通过 | 写租约正确释放，可重新访问 | `tests/pure_kova/test_ui_manager_m0_contract.kova` |
| M0-03 | 同 ID 调用 `modify_pair(a, a, ...)` | **运行时拒绝** | `Err(LeaseErr.SameEntityPairForbidden)` | `tests/pure_kova/test_ui_manager_m0_contract.kova` |
| M0-04 | 跨 Store 使用 `EntityId`（Store A 的 ID 访问 Store B） | **运行时拒绝** | `Err(LeaseErr.StaleOrInvalidEntity)` | `tests/pure_kova/test_ui_manager_m0_contract.kova` |
| M0-05 | 删除后复用物理槽位（`remove(a)` 后再 `insert` 新实体），用旧 ID 访问 | **运行时拒绝** | `Err(LeaseErr.StaleOrInvalidEntity)` | `tests/pure_kova/test_ui_manager_m0_contract.kova` |
| M0-06 | Store 销毁并重建后用旧 ID 访问 | **未完全防护（受地址复用影响）** | 若新 `SlotMap` 未复用地址返回 `StaleOrInvalidEntity`；若复用地址可能碰撞 → **契约要求 UI 层叠加单调 `store_epoch: u64`** | `tests/pure_kova/test_ui_manager_m0_contract.kova` |
| M0-07 | `modify` 回调内跨挂起（`select { tick_ns(0) => 0 }`） | **编译期拒绝** | `E0943` | `tests/pure_kova/manager_m0_negative/neg_modify_suspend.kova` |
| M0-08 | `modify` 回调返回或捕获实体切片/借用（`[]T` / `ref`） | **编译期拒绝** | `E0707` / `E0943` | `tests/pure_kova/manager_m0_negative/neg_escape_borrow.kova` |
| M0-09 | `modify` 回调内对同一 `EntityStore` 重入执行结构修改（`store.remove` / `store.insert`） | **编译期拒绝** | 独占 `mut self` 借用冲突 / `E0943` | `tests/pure_kova/manager_m0_negative/neg_reentrant_structural_mut.kova` |
| M0-10 | 将 `fn(mut T) -> R` 逃逸保存到结构体字段 | **编译期拒绝** | `E0943` | `tests/pure_kova/manager_m0_negative/neg_store_callback_in_struct.kova` |
| M0-11 | `read` 回调内重入/挂起差异核查 | **不假定等同 `modify`（契约禁用）** | `EntityStore.read` 无 `@no_suspend` 且取不可变 `self`；UI Manager 规范要求所有 `read` 回调同样标注/保持同步无副作用，不跨挂起 | 契约硬约束 + 本地复验记录 |
| M0-12 | 仅携带领域 ID 与拥有结果回到 UI 线程的最小事件循环 | 正例通过 | 顺序与乱序回包均在 UI 线程安全提交 | `tests/pure_kova/test_ui_manager_m0_contract.kova` |

---

## 9. 可复现验证命令

### A. 在 `kova-pl/kova` 仓库复跑 C4 基线测试（正式 `v0.5.0` 与 `7bd851c`）

```bash
# 1. C4 scoped mutable callback CLI 回归套件
KOVA_BIN=/path/to/kova pytest tests/cli/test_c4_scoped_mut_fn.py -v

# 2. C4 EntityStore lease 运行时与内存消毒测试
/path/to/kova run tests/conformance/c4_entity_store_lease.kova --sanitize=mem
```

### B. 在 `kova-pl/ui` 仓库运行 M0 契约夹具与负例检查

```bash
# 1. 静态边界与预算门禁（无 kova 编译器也可运行）
python3 scripts/check_decpp_budget.py --strict

# 2. 运行 M0 正例契约测试（携带 KOVA_BIN 时自动触发全部负例编译拒绝校验）
KOVA_BIN=/path/to/kova KOVA_UI_SOURCE_DIR=. \
  /path/to/kova run tests/pure_kova/test_ui_manager_m0_contract.kova

# 3. 单独校验各预期失败负例（均应返回非零退出码）
/path/to/kova check tests/pure_kova/manager_m0_negative/neg_modify_suspend.kova
/path/to/kova check tests/pure_kova/manager_m0_negative/neg_escape_borrow.kova
/path/to/kova check tests/pure_kova/manager_m0_negative/neg_reentrant_structural_mut.kova
/path/to/kova check tests/pure_kova/manager_m0_negative/neg_store_callback_in_struct.kova
```

---

## 10. M1–M4 分项采用结论与安全试验子集

| 里程碑 | 目标域 | M0 裁定 | 安全试验子集与前提约束 |
| --- | --- | --- | --- |
| **M1 (`KOV-1762`)** | `Controller` | **采用（Go）** | UI 线程独占 `ControllerStore[T]`（封装 `EntityStore[ControllerState[T]]` + `store_epoch` + `DeferredReclaimQueue`）；`ControllerId` 包装 `EntityId` + `store_epoch`；`MutationTicket` 仅保存值身份与业务 `epoch`；通知回调在 `modify` 租约外执行。 |
| **M2** | `DrawnComponent` 主体 | **采用（Go，受契约约束）** | 仅在 UI 线程同步阶段借用 `DrawnComponentStore`；销毁期间若处于绘制/遍历 `Busy` 窗口必须走 `DeferredReclaimQueue`，帧末 `flush_reclaim()` 统一析构；集成阶段由 M2 统一接线 M3 订阅辅助模块。 |
| **M3** | 订阅辅助模块 | **采用（Go，独立写集）** | 订阅表由独立 `SubscriptionStore` 拥有；跨组件/跨异步只传 `SubscriptionId`；不修改 `drawn_component.kova`，待 M2 集成接线。 |
| **M4** | 段落缓存与长期 Lease 裁定 | **有条件试验（Conditional）** | 当前 `EntityStore` 仅提供短生命周期非逃逸回调租约（`@no_suspend`），不提供跨挂起长期 Lease；M4 优先验证“按 ID 重新查找 + 拥有快照/段缓存句柄”是否足够，只有确认存在高频真实缺口时才提议下沉 std。 |
