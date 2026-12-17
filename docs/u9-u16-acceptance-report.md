# Keel UI Field-Reactive & Incremental Verification Acceptance Report (U9–U16)

- **Branch**: `feat/u9-u16-field-reactive` (diff base `248c3bc`)
- **Dual Compilers Verified**:
  - Locked u18 SDK (`--sanitize=mem`, leak & memory safety checked): `/tmp/u18root/clean/bin/kova` (`0.5.1-dev-u18`)
  - M15 Stage-3 self-hosted compiler: `/Users/jihuayu/code/keel-wt-m15-perf/build/kova-stage3`
- **Stack Limit**: `ulimit -Ss 32768`
- **Redline Audit (`x/ui` diff since `248c3bc` + strict U9–U16 target audit)**: **0 violations (`PASS`)**
- **Package & Desktop SDK Closure**: **181/181** package sources (`156` entries + fixtures) `PASS`; **120** Desktop SDK install entries verified `PASS`
- **Dual-Compiler Test Matrix**: **19/19 PASS** on u18 (`--sanitize=mem`, 0 leaks) and **19/19 PASS** on M15 `kova-stage3` (**38/38 runs, 0 failures**)

---

## 1. U9–U16 Deliverables Summary

| Track | Scope | Key Modules & Public APIs | Primary Verification |
| --- | --- | --- | --- |
| **U9–U11 (Track U-A)** | Typed `Model[T]`, `ModelHost[T]`, `ModelManager[T]`, lazy field-signal GC, nested invalidation, small-value dedup, single/nested batching & A→B→A coalescing, `@unique` `FieldHandoff[F]` & `SubscriptionOwnerGroup` rollback-safe rebinding | `x.ui` (`ModelId`, `FieldPathId`, `MAX_FIELD_PATH_DEPTH`), `x.ui.model` (`Model`, `ModelHost`, `Field`, `OwnedField`, `FieldProj`, `FieldRef`, `FieldSubscription`, `compose_proj`), `x.ui.model_manager` (`ModelManager`, `ModelStats`, `ModelError`, `FieldSignalKind`, `FieldHandoff`) | `test_model_nested_batch.kova`, `test_model_lazy_gc.kova`, `test_model_unique_lifecycle.kova` |
| **U12 (Track U-B)** | Keyed `Collection[K, V]` with ABA-safe `ItemHandle[K]`, per-item O(1) field updates (0 list-wide invalidation), sparse O(1) `Selection[K]` bucket sugar over `Selector`, `StoreVec[K, T]` keyed extensions, `VariableVirtualList` in-place `SumTree` keyed sync | `x.ui.collection` (`Collection`, `CollectionItem`, `ItemHandle`), `x.ui.selection` (`Selection`), `x.ui.store` (`Store`, `Lens`, `StoreVec`, `store_batch`), `x.ui.surfaces.variable_list` (`VariableVirtualList`, `RecycledSlotBinding`) | `tests/stage1_conformance/collection_contract.kova` |
| **U13 (Track U-C)** | Typed async `Resource[T, E]` (`Idle \| Loading \| Ready \| Failed`), `ResourceHost[T, E]`, deferred `EventCtx.run_latest(...)` / `run_latest_input(...)` / `cancel_resource` / `reset_resource`, `BoundResource`, latest-wins coalescing, exclusive `take_ready`/`take_error` handoff, scope unmount cancellation | `x.ui.resource` (`Resource`, `ResourceHost`, `ResourceState`, `ResourceStatus`, `ResourceJob`, `ResourceLoader`, `ResourceTrigger`, `BoundResource`, `RESOURCE_STATUS_*`), `x.ui.refresh` (`RefreshTrigger`), `x.ui.task_owner` (`DeferredLauncher`, `VisitOutcome`) | `test_resource_lifecycle.kova`, `test_resource_handoff_and_cancel.kova` |
| **U14 (Track U-D)** | End-to-end incremental reactive chain (`Signal/Field/Collection -> Dirty Tier -> Layout Cache -> Retained Paint / VersionedPaintSlot -> GPU DamageRectPx -> 0-pixel RGBA8 diff`), pure safe `Mutex[Option[...]]` `RetainedRecordingArena` refactor | `x.ui.incremental_oracle` (`IncrementalChainOracle`, `IncrementalChainStep`, `IncrementalChainVerdict`, `IncrementalChainSummary`, `check_chain_tier_invariants`, `damage_rect_from_surface_rect_offset`, `CHAIN_INV_*`), `x.ui.drawn_component` (`classify_dirty_tier_bits`, `mark_dirty_tier`, `apply_*_slot_fast`, `bake_retained_tape_into`), `x.ui.retained_recording` | `test_incremental_e2e_chain.kova`, `benchmarks/bench_ui_incremental_chain.kova` |
| **U15 (Track U-E)** | Per-signal / per-update reactive telemetry (`affected_bindings`, `rebuilt_components`, `layout_passes`, `repainted_nodes`, `heap_allocations`, dirty-tier breakdown), `AgentBridge` JSON & reset views, Kit `R1401`–`R1406` reactive diagnostics, CDP `DevReactiveBudget` & `DevReactiveTelemetryReport` | `x.ui.observe` (`ReactiveTelemetryCollector`, `ReactiveTelemetryCounters`, `ReactiveTelemetrySnapshot`, `SignalTelemetryRecord`, `bind_observed_*`), `x.ui.agent` (`AgentBridge`, `AgentHost`), `x.ui.kit.diagnostics` (`audit_reactive_telemetry`, `audit_ui_node_tree_with_telemetry`, `ReactiveDiagnosticsThreshold`, `ReactiveDiagnosticsReport`), `x.ui.cdp_contract` (`DevReactiveBudget`, `DevReactiveTelemetryReport`, `DevTelemetryGateStatus`, `evaluate_reactive_budget`, `is_layout_free_update`, `format_cdp_reactive_telemetry_json`) | `test_reactive_telemetry_diagnostics.kova`, `tests/agent_views/test_agent_reactive_telemetry.kova` |
| **U16 (Track U-F)** | Final public SDK exports (`mod.kova` + `contracts/desktop-sdk-v1.json`), independent pure-safe-Kova blind business-app dogfood + companion edge-case test harness, dual-compiler & redline acceptance | `mod.kova` (120 Desktop SDK install entries), `contracts/desktop-sdk-v1.json`, `examples/dogfood_u16_workspace.kova`, `tests/pure_kova/test_dogfood_u16_workspace.kova`, `docs/u9-u16-acceptance-report.md` | `examples/dogfood_u16_workspace.kova`, `tests/pure_kova/test_dogfood_u16_workspace.kova`, `scripts/test_desktop_sdk.py` |

### Final Public Exports (`mod.kova` & `contracts/desktop-sdk-v1.json`)
- Updated `mod.kova` Desktop SDK installation manifest from **106 -> 120** files, closing all U9–U15 transitive dependencies (`model.kova`, `model_manager.kova`, `collection.kova`, `selection.kova`, `resource.kova`, `observe.kova`, `history.kova`, `agent.kova`, `cdp_contract.kova`, and `x/ui/store/*` needed by `collection`/`selection`), while keeping `x.ui.store.graph_identity` unexposed in the public package contract (`test_desktop_sdk.py` negative policy test still passes).
- Updated `contracts/desktop-sdk-v1.json` with all new U9–U15 public packages and symbols (`x.ui.model`, `x.ui.model_manager`, `x.ui.collection`, `x.ui.selection`, `x.ui.resource`, `x.ui.cdp_contract`, `x.ui.store`, plus new symbols under `x.ui`, `x.ui.drawn_component`, `x.ui.incremental_oracle`, `x.ui.kit.diagnostics`, `x.ui.refresh`, and `x.ui.task_owner`).
- Preserved `x/ui/ui.kova` acyclic package root (re-exporting `rx` / `reactive` including `ModelId`, `FieldPathId`, `DIRTY_*`, `Rx`, `ReactiveGraph`, without introducing circular sibling imports into `model`/`observe`/`incremental_oracle`).

---

## 2. Independent Blind Business-App Dogfood (U16)

Built a realistic pure-safe-Kova **Issue & Release Triage Workbench** using strictly public `keel-ui` APIs (0 raw pointers, 0 `unsafe`, 0 single-element `Vec`/`BoundedVec` cells, 0 diagnostic suppressions):

- **Application**: [`examples/dogfood_u16_workspace.kova`](../examples/dogfood_u16_workspace.kova)
- **Companion Edge-Case Harness**: [`tests/pure_kova/test_dogfood_u16_workspace.kova`](../tests/pure_kova/test_dogfood_u16_workspace.kova)

### Pillars Exercised End-to-End
1. **Nested `Model[WorkspaceModel]` (`HeaderState`, `FilterState`, `TriageStats`, unobserved `internal_audit_note`)**:
   - Unobserved writes allocate `0` lazy field signals (`total_unobserved_writes == 1`, `total_lazy_allocations == 0`).
   - Batched filter updates (`host.batch`) coalesce multi-field writes + equal-write dedup into 1 ancestor delivery with sibling subtrees untouched.
   - `unsubscribe` reclaims lazy signals immediately (`total_lazy_gcs` increments, `!field_signal_is_allocated`).
   - Companion harness additionally proves A→B→A batch coalescing (0 binding fires), selective `replace_subtree` dedup, and `SubscriptionOwnerGroup` rollback-safe rebinding (`rebind_i64_group`).
2. **Keyed `Collection[i64, IssueRow]` + `StoreVec[i64, MilestoneRow]` + `VariableVirtualList` + Single/Multi `Selection`**:
   - O(1) sparse single-select active inspector via `Selection[i64]` (switching `101 -> 102` fires exactly `2` bindings, `0` unrelated rows, layout-free).
   - Multi-select bulk triage via per-item `checked: Lens[bool]` causes `0` list-order memo invalidations.
   - Reorder, open-issue filtering, custom expanded row height (`96px` / `88px`) preserved across `VariableVirtualList.sync_keyed_items` and item removal/re-insertion.
   - ABA stale `ItemHandle[i64]` rejection across remove + re-insert of the same business key, `Selection.retire_key` isolation, and `StoreVec` token-checked replacement.
3. **Typed Async `Resource[IssueDetailPayload, String]` + `EventCtx.run_latest(...)`**:
   - Deferred `@no_suspend` button closures (`UiScope.action`) enqueue work without borrowing `ResourceHost`.
   - Rapid clicks (`101 -> 102 -> 103`) coalesce latest-wins (`queued == 1`) before hitting workers.
   - Full `Idle -> Loading -> Ready -> Failed -> take_error -> Retry -> Ready -> take_ready -> Idle` lifecycle.
   - Unmount cancellation: closing a secondary drawer `UiScope` while a `Completion`-gated worker job is blocked cancels/retires the slot cleanly without leaking or writing to closed signals.
   - Companion harness verifies `BoundResource` (`ResourceLoader` + `EventCtx.run_latest_input`), cross-scope and escaped `EventCtx` rejection, and `EventCtx.reset_resource`.
4. **Incremental Dirty-Tier Verification (`IncrementalChainOracle`)**:
   - Composed 3-panel + drawer workbench (`Header` with live sync pulse `PaintSlot`, `FilterBadge`, `DetailPane`, `Drawer`):
     - Frame 1 (`DIRTY_TREE` mount) → Frame 2 (`DIRTY_COMPOSITE` pulse animation, `1.6%` damage, 0 layout / 0 paint re-record) → Frame 3 (`DIRTY_PAINT` badge color flip, `5.4%` damage, 0 layout) → Frame 4 (`DIRTY_LAYOUT` detail line expansion, `42.0%` damage, 0 tree rebuild, 2 siblings untouched) → Frame 5 (`DIRTY_TREE` drawer mount).
     - **0 invariant failures**, **0 mismatched RGBA8 pixels**, **69.3% overall pixel-write savings** (`composite_dmg=16pm`, `paint_dmg=54pm`, `layout_dmg=420pm`, `pixel_savings=693pm`).
   - Companion harness verifies non-vacuous fault injection via `check_chain_tier_invariants` catching unexpected tree/layout/paint/full-damage regressions.
5. **Live Telemetry & Agent/Dev Diagnostics**:
   - `ReactiveTelemetryCollector` wired through `Observation` into `AgentBridge` (`reactive_telemetry_json()`, `diagnostics_view_json()`, `reset_reactive_telemetry_json()`).
   - `DevReactiveBudget` / `evaluate_reactive_budget` passes (`"pass"`) on the `COMPOSITE + PAINT` layout-free window and rejects layout-tier updates when `require_layout_free: true`.
   - `audit_ui_node_tree_with_telemetry` and `audit_reactive_telemetry` pass clean (`"clean":true`) on the healthy workbench window and emit structured findings (`"clean":false`) on intentional budget breach; `DevReactiveTelemetryReport.to_json()` validated for session, outcome, and per-signal attribution fields.

---

## 3. Ergonomics & Friction Findings from Blind Dogfooding

Building the workbench strictly against public APIs surfaced six concrete developer-experience observations for follow-up polish:

1. **Manual `FieldPathId` + getter/setter closures in `Model[T]`**: Defining numeric `SEG_*` constants and passing both getter and setter closures to `child_field` / `host.set` works reliably and is 100% safe, but verbose for large nested business models. *Mitigation ready*: The newly integrated M16 compiler track (`field(Root.a.b) -> Field[Root, Leaf]`, associative FNV-1a `path_id`) can directly replace manual `FieldPathId` + getter/setter boilerplate in a follow-up `Model[T]` adapter.
2. **Single-select `Selection[K]` vs. Multi-select bulk workflows**: `Selection[K]` provides O(1) sparse single-selection sugar over `Selector`, which is ideal for an active inspector row. Business multi-select checkboxes compose cleanly today using per-item `Lens[bool]` fields (0 list invalidation), though a first-class `MultiSelection[K]` helper with `toggle_many` / `select_range` / `selected_count` would reduce app boilerplate.
3. **Explicit generic arguments on `EventCtx.run_latest_input` / `reset_resource`**: When calling `ctx.run_latest_input[I, T, E](bound, input)` or `ctx.reset_resource[T, E](res)` inside closures, type arguments currently must be spelled explicitly (unlike `ctx.run_latest(trigger, job)` where `J` is inferred from the job literal).
4. **Eager GC in `ModelHost.unsubscribe` vs. `host.batch` return value**: `model_host.unsubscribe(sub)` eagerly GCs unused lazy signals immediately (good default, though callers expecting a subsequent `gc_field_subscriptions` to return `>= 1` should check `stats().total_lazy_gcs` instead). Similarly, `host.batch(...)` returns `Ok(true)` after A→B→A graph flush even when value-equality dedup suppresses all subscriber callbacks; documenting that `Ok(bool)` reflects graph flush rather than non-zero callback count avoids confusion.
5. **Strict `AppScopes` teardown order**: `AppScopes.destroy()` traps unless both child scopes (`app_scope`) AND `app.root()` are explicitly closed and retired beforehand (`app.close(...)` + `app.retire(...)`). Providing a convenience `app.shutdown_all()` helper for simple apps would prevent easy teardown traps.
6. **Discovery of `ResourceHost.drain_until` and `VariableVirtualList.update_height_by_key` return type**: `ResourceHost.drain_until(budget, timeout_ns)` is far cleaner than manual `frame()` polling loops and should be highlighted in `docs/latest.md`. `VariableVirtualList.update_height_by_key` returns `f32` (height delta) rather than `bool`, which is worth noting in list docs.

---

## 4. Verification Gates & Dual-Compiler Test Matrix

### 4.1 Static Redline Audit, Desktop SDK Audit & Package Closure

| Gate | Command | Result |
| --- | --- | --- |
| **Redline Diff Audit (`x/ui`)** | `python3 scripts/audit_ui_lifecycle_redlines.py --diff-base 248c3bc --targets x/ui` | **0 violations (`PASS`)** |
| **Redline Strict Audit (13 U9–U16 files)** | `python3 scripts/audit_ui_lifecycle_redlines.py --strict --targets examples/dogfood_u16_workspace.kova tests/pure_kova/test_dogfood_u16_workspace.kova x/ui/model.kova x/ui/model_manager.kova x/ui/collection.kova x/ui/selection.kova x/ui/resource.kova x/ui/retained_recording.kova x/ui/incremental_oracle.kova x/ui/observe.kova x/ui/agent.kova x/ui/cdp_contract.kova x/ui/kit/diagnostics.kova` | **0 violations (`PASS`)** (`raw_pointer=0`, `unsafe_block=0`, `single_elem_container=0`, `diag_suppression=0`) |
| **Desktop SDK Contract & Closure** | `python3 scripts/test_desktop_sdk.py` | **`PASS`** (`ABI, SDK import policy and 120 install entries verified`) |
| **Full Package Check** | `python3 scripts/check_kova_packages.py /tmp/u18root/clean/bin/kova` | **`PASS`** (`181` package sources through `156` entries + all fixtures) |

### 4.2 Dual-Compiler Execution Matrix (19/19 u18 `--sanitize=mem` + 19/19 M15 `kova-stage3`)

| Track | Test / Benchmark Target | u18 (`--sanitize=mem`) | M15 (`kova-stage3`) |
| --- | --- | :---: | :---: |
| U9–U11 | `tests/pure_kova/test_model_nested_batch.kova` | PASS (6.26s, 0 leaks) | PASS (2.06s) |
| U9–U11 | `tests/pure_kova/test_model_lazy_gc.kova` | PASS (5.86s, 0 leaks) | PASS (4.48s) |
| U9–U11 | `tests/pure_kova/test_model_unique_lifecycle.kova` | PASS (5.69s, 0 leaks) | PASS (1.96s) |
| U12 | `tests/stage1_conformance/collection_contract.kova` | PASS (7.52s, 0 leaks) | PASS (3.20s) |
| U13 | `tests/pure_kova/test_resource_lifecycle.kova` | PASS (6.53s, 0 leaks) | PASS (2.64s) |
| U13 | `tests/pure_kova/test_resource_handoff_and_cancel.kova` | PASS (6.85s, 0 leaks) | PASS (2.83s) |
| U14 | `tests/pure_kova/test_incremental_e2e_chain.kova` | PASS (10.42s, 0 leaks) | PASS (4.72s) |
| U14 Bench | `benchmarks/bench_ui_incremental_chain.kova` | PASS (10.05s, 0 leaks) | PASS (4.41s) |
| U15 | `tests/pure_kova/test_reactive_telemetry_diagnostics.kova` | PASS (11.87s, 0 leaks) | PASS (4.88s) |
| U15 | `tests/agent_views/test_agent_reactive_telemetry.kova` | PASS (11.16s, 0 leaks) | PASS (4.12s) |
| **U16 Dogfood** | `examples/dogfood_u16_workspace.kova` | **PASS (14.02s, 0 leaks)** | **PASS (6.66s)** |
| **U16 Harness** | `tests/pure_kova/test_dogfood_u16_workspace.kova` | **PASS (11.46s, 0 leaks)** | **PASS (5.55s)** |
| Regression | `tests/pure_kova/test_refresh.kova` | PASS (6.22s, 0 leaks) | PASS (2.43s) |
| Regression | `tests/pure_kova/test_task_owner.kova` | PASS (2.79s, 0 leaks) | PASS (1.99s) |
| Regression | `tests/pure_kova/test_subscription_owner_scope.kova` | PASS (5.47s, 0 leaks) | PASS (3.86s) |
| Regression | `tests/pure_kova/test_retained_recording_and_paintslot_gen.kova` | PASS (6.38s, 0 leaks) | PASS (2.33s) |
| Regression | `tests/pure_kova/test_drawn_component_lifecycle.kova` | PASS (8.35s, 0 leaks) | PASS (3.24s) |
| Regression | `tests/pure_kova/test_incremental_render_oracle.kova` | PASS (6.61s, 0 leaks) | PASS (2.57s) |
| Regression | `tests/pure_kova/test_ui_binding.kova` | PASS (4.56s, 0 leaks) | PASS (1.47s) |
| **TOTAL** | **19 targets (12 U9–U16 + 7 regression)** | **19/19 PASS (0 leaks)** | **19/19 PASS** |

---

## 5. Incremental Performance & Telemetry Proof Numbers

### 5.1 End-to-End Chain Oracle (`test_incremental_e2e_chain.kova`, 0-pixel RGBA8 diff)
- **Composed Dashboard (17 frames)**: `DIRTY_COMPOSITE` damage **0.6%** (`6/1000`, 0 layout/paint), `DIRTY_PAINT` damage **16.6%** (`166/1000`, 0 layout), `DIRTY_LAYOUT` damage **19.8%** (`198/1000`, 0 tree/sibling), overall pixel-write savings **89.1%** (`891/1000`).
- **Keyed Scrolling List (12 frames, 6 ring-blits, 0 `DIRTY_TREE`)**: `DIRTY_COMPOSITE` damage **16.9%** (`169/1000`), `DIRTY_PAINT` damage **19.0%** (`190/1000`), overall pixel-write savings **68.8%** (`688/1000`).

### 5.2 Microbenchmark (`benchmarks/bench_ui_incremental_chain.kova`, M15 `kova-stage3`)
- `bench_composite`: 60 frames, **27.65 µs/frame** (`27,650 ns/f`), `layout_runs=0`, `paint_rerecords=0`, `slot_fast=60`, pixel savings **99.4%** (`994/1000`).
- `bench_paint`: 30 frames, **41.97 µs/frame** (`41,966 ns/f`), `layout_runs=0`, `layout_cache_hits=60`, `sibling_paint_runs=0`.
- `bench_layout`: 20 frames, **46.40 µs/frame** (`46,400 ns/f`), `localized_layout_runs=20`, `sibling_layout_runs=0`, `sibling_paint_runs=0`.
- `bench_list_ring_scroll`: 16 frames, **2.96 ms/frame** (`2,962,437 ns/f`), `ring_blits=16`, pixel savings **80.6%** (`806/1000`).

### 5.3 U16 Business-App Dogfood (`examples/dogfood_u16_workspace.kova`, 0-pixel RGBA8 diff)
- **5-Frame Multi-Tier Workbench Run** (`TREE -> COMPOSITE -> PAINT -> LAYOUT -> TREE`):
  - `DIRTY_COMPOSITE` damage: **1.6%** (`16/1000`, 0 layout runs, 0 paint re-records, 2 `slot_fast` mutations)
  - `DIRTY_PAINT` damage: **5.4%** (`54/1000`, 0 layout runs, 3 layout cache hits, 2 siblings untouched)
  - `DIRTY_LAYOUT` damage: **42.0%** (`420/1000`, 0 tree rebuilds, 2 siblings untouched)
  - Overall pixel-write savings: **69.3%** (`693/1000`), **0 mismatched pixels**, **0 invariant failures**.
- **Live Telemetry & Budget Proof**:
  - Single-selection switch (`101 -> 102`): `affected_bindings=2`, `layout_passes=0`, `rebuilt_components=0`, `layout_free=true`.
  - `COMPOSITE + PAINT` window: `affected_bindings=2`, `composite_updates=1`, `paint_updates=1`, `layout_passes=0`, `heap_allocations=0`, `DevReactiveBudget` gate = `"pass"`, Kit `R1401`–`R1406` audit = `"clean":true`.
