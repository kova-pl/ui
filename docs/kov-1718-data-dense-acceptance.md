# KOV-1718: Native/Headless Data-Dense Component Gap Audit & Public API Acceptance (`DBX-13` Unblock)

**Date**: 2026-12-16  
**Scope**: Native/headless minimal public data-dense component slice (`kova-pl/ui`) to unblock `DBX-13` (`[DBX M1 S7] 流式 Result Store 与 DataGrid 浏览/编辑`). Web / 3-browser / ARIA acceptance is tracked separately under `KOV-1721`.  
**Frozen Host ABI**: `include/kova/ffi/kova_ui_host_abi.h` (`SHA-256: ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702`, unmodified).

---

## 1. Existing Public API Audit (`KOV-1581` / `KOV-1498` / `KOV-993`)

| Component | Existing Public Package(s) | Verified Capabilities | Empirical Gaps for `DBX-13` |
|---|---|---|---|
| **Dock** | `x.ui.workbench.dock_model`, `x.ui.workbench.dock_area` | `PublicDockWorkspace`, stable `DockContentId`/`DockSlotId` decoupled from layout lifecycle, sash drag capture/clamping, cross-split drag, host-vetoable `DockCloseIntent`, `DockNavKey` tab/split navigation. | None for M1 Native/headless. |
| **MonoCodeSurface** | `x.ui.surfaces.mono_code_surface`, `x.ui.workbench.code_editor`, `x.ui.workbench.editor_state` | Monospace grid rendering, syntax token runs (`MonoSyntaxToken`), word highlights, decoration slots, keyboard/IME editing. | None for M1 Native/headless. |
| **DiffSurface** | `x.ui.surfaces.diff_surface`, `x.ui.workbench.diff_view`, `x.ui.workbench.diff_state` | Split/unified diff rows, word-level diff spans (`DiffWordSpan`), pane-scoped copy extraction (`extract_diff_copy_text`). | None for M1 Native/headless. |
| **VirtualList** | `x.ui.workbench.window`, `x.ui.surfaces.variable_list`, `x.ui.behaviors.listbox` | 1D row windowing (`VirtualWorkbenchList` 10k rows, `VariableVirtualList` prefix-sum heights), scroll anchoring, focus recovery, 1D `VirtualDataSource`. | No unknown/open-ended streaming total (`Option[i64]`); no row+byte memory budget & LRU eviction; no frame-scoped `RowView` lease fencing. |
| **DataTable** | `x.ui.workbench.data_table`, `x.ui.base`, `x.ui.kit.composites` | 1D virtualized `VirtualDataTable` with sticky header, single-row click selection, basic sort trigger. | Missing: (1) 2D dual-axis row+column virtualized windowing; (2) typed stable `RowKey`/`ColumnKey`; (3) left/right frozen columns (`ColumnPin`); (4) cell & rectangular range selection + TSV copy payload with byte cap; (5) inline edit + IME composition guard + pure `EditIntent` emission; (6) async `ValidationOutcome` with generation fencing; (7) incremental snapshot / cancel / reset / stale-generation rejection. |
| **Tree & Inspector** | `x.ui.base.Tree` | Eager `TreeNode.children: ListItems[TreeNode]` flattening. | No lazy-loading virtualized tree for 10,000+ objects; no generic Property / JSON / Hex inspector surface. |
| **VirtualAX / Input** | `x.ui.a11y`, `x.ui.events`, `x.ui.surfaces.types` | `VirtualAccessNode` / `VirtualAxBadge` (`<= 256` cap), `AccessibilityState.project_on_demand`, `KeyEvent`/`CompositionEvent`. | No 2D grid / lazy tree / inspector `VirtualAX` projection, 2D keyboard navigation vocabulary, or inline-edit IME preedit guard. |

---

## 2. Additive Public Gap-Fill API (`x.ui.surfaces.types`)

All 29 gap-fill public symbols were added directly to the already-exported, `mod.kova`-installed `x/ui/surfaces/types.kova` module (zero changes to `mod.kova`, `contracts/desktop-sdk-v1.json`, `README.md`, `AGENTS.md`, or C/C++ host code; zero `unsafe`, zero raw pointers, zero SQL/DB-driver/credential dependencies):

- **Stable Identity & Pinning**: `RowKey`, `ColumnKey`, `ColumnPin` (`Left | None | Right`), `DataGridColumnSpec`.
- **Budgeted Streaming Window Store & Frame-Scoped RowView**:
  - `DataBudgetConfig`, `DataBudgetStats`, `RowViewToken`, `DataRowRecord`, `DataWindowStore`.
  - Supports open-ended streaming (`total_rows: Option[i64]` transitioning `None -> Some(1_000_000)` without pre-allocating a million-row array).
  - Enforces hard `max_cached_rows` and `max_cached_bytes` caps via deterministic LRU eviction (`eviction_count`, `high_water_rows`, `high_water_bytes`).
  - Frame-scoped `RowViewToken`: `begin_frame()` advances `frame_epoch` so dereferencing any prior-frame, evicted, or reset `RowViewToken` deterministically returns `Err(DataDenseError.StaleRowView)`.
  - Snapshot generation fencing: `begin_snapshot_load`, `apply_snapshot_row`, `cancel_inflight`, `reset` deterministically reject late/stale chunks (`Err(DataDenseError.StaleGeneration)` / `Err(DataDenseError.Cancelled)`) and track `late_results_rejected`.
- **2D Virtualized Grid (`DataGridState`)**:
  - `GridViewport2D`, `GridWindow2D`, `CellCoord`, `CellRange`, `GridNavKey`.
  - Dual-axis windowing separating left-pinned, horizontally windowed scrollable, and right-pinned columns.
  - Rectangular cell-range selection + `extract_copy_tsv` with byte-budget enforcement.
  - Inline edit + IME composition guard (`ImeEditPhase`: `Idle | Composing | Committed`): `Enter` during active IME preedit returns `Err(DataDenseError.ImeComposing)` and `Escape` cancels only preedit without discarding the edit session.
  - Pure UI `EditIntent` emission (`row_key`, `column_key`, `old_value`, `new_value`, `snapshot_gen`, `intent_seq`) + async `ValidationOutcome` / `ValidationStatus` (`Idle | Pending | Valid | Invalid | StaleRejected`) with strict `(intent_seq, snapshot_gen)` fencing.
  - Native `VirtualAX` projection (`project_virtual_ax`) strictly bounded to `<= 256` (`DATA_DENSE_VAX_MAX_NODES`) nodes with stable `grid:r<row_key>:c<col_key>` keys.
- **10,000-Object Lazy Tree (`LazyTreeState`)**:
  - `TreeNodeKey`, `LazyTreeNode`, `TreeNavKey`, `LazyTreeState`.
  - Lazy on-demand child expansion (`expand_with_children`) and subtree collapse (`collapse`) without eager materialization of collapsed subtrees, plus O(visible) `visible_window`, keyboard navigation, and bounded `VirtualAX` projection.
- **Generic Property / JSON / Hex Inspector (`InspectorSurfaceState`)**:
  - `InspectorMode` (`Property | Json | Hex`), `InspectorProperty`, `HexDumpRow`, `InspectorSurfaceState`.
  - Virtualized line windowing, formatted copy extraction, and bounded `VirtualAX` projection.

---

## 3. Acceptance & Benchmark Evidence

Executed via `python3 scripts/test_kov1718_data_dense_acceptance.py` (staging an isolated downstream consumer containing ONLY installed `x/ui/surfaces/types.kova`, compiled in `--release` mode with `kova 0.5.0-breaking (stage1 self-hosted)`):

### Functional Consumers Verified
- **DBX-Style Consumer (SQL-free)**: 1,000,000 logical rows × 40 columns (2 left-pinned, 36 scrollable, 2 right-pinned), streaming unknown total `None -> Some(1_000_000)`, frame-scoped `RowViewToken` rejection, LRU row/byte budget enforcement, cell/range selection & TSV copy cap, keyboard nav, read-only guard, IME composition guard, pure `EditIntent` emission, async validation + stale-generation rejection, cancel, late-result rejection, reset, 10,000-object lazy tree, and Property/JSON/Hex inspector.
- **Generic Telemetry Consumer**: Domain-agnostic metrics grid (`ts` left-pinned, `svc`, editable `tag`) with `EditIntent` and `ValidationStatus.Invalid` (`E_LOCKED`) handling.

### Measured Latency & Memory High-Water Marks (`--release`, `MonoInstant.now()`)

| Workload | Iterations | P50 (µs) | P95 (µs) | P99 (µs) | 60Hz Budget (16,667 µs) | 120Hz Budget (8,333 µs) |
|---|---:|---:|---:|---:|---|---|
| **1M-Row 2D Scroll + 24-Row×40-Col Page Load + Window Compute** | 200 | 696 µs | 1,330 µs | 1,585 µs | PASS (10.5× headroom) | PASS (5.3× headroom) |
| **Native `VirtualAX` 2D Grid Projection (`<= 256` nodes)** | 200 | 240 µs | 290 µs | 777 µs | PASS (21.4× headroom) | PASS (10.7× headroom) |
| **10,000-Object Lazy Tree Expand (100 children) + Window + Collapse** | 100 | 95 µs | 107 µs | 537 µs | PASS (31.0× headroom) | PASS (15.5× headroom) |

- **Memory High-Water Mark** (across 200 random 1M-row jumps):
  - `high_water_rows`: **128 / 128** (hard cap enforced)
  - `high_water_bytes`: **166,273 B (~162.4 KiB) / 524,288 B (512 KiB)**
  - `evictions`: **4,672** deterministic LRU evictions

### Static & Contract Gates
- `python3 scripts/test_kov1718_data_dense_acceptance.py`: **PASS** (29 public symbols, ABI frozen, 0 DB/SQL leaks, isolated downstream consumer PASS)
- `python3 scripts/audit_ui_boundaries.py`: **PASS** (`0 violation(s)`)
- `python3 scripts/check_decpp_budget.py --strict`: **PASS** (0 new C/C++)
- `python3 scripts/audit_ui_lifecycle_redlines.py`: **PASS** (0 new `unsafe`, raw pointers, single-elem `Vec`, or diag suppression)
