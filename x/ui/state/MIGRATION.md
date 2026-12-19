# Migration Guide: 5 Legacy UI State Layers -> Unified `x/ui/state/` Core (v2)

This guide maps the five overlapping legacy state subsystems (`reactive`, `rx`, `binding`, `model`/`model_manager`, `store`, plus legacy `resource`) onto the unified 3-primitive state kernel under `x/ui/state/`.

## Overview of the Unified Core

| Module | Primary Primitives | Responsibility |
| --- | --- | --- |
| `x.ui.state.signal` | `StateRuntime`, `SignalId`, `ComputedId`, `EffectId`, `ScopeOwner`, `StateGraphStats` | Fine-grained glitch-free reactive DAG, topological diamond resolution, nested batching, equality guards, cycle detection, and scoped bulk teardown. |
| `x.ui.state.model` | `ModelStore`, `ModelHandle`, `SnapshotEntry`, `HotSnapshot`, `encode_hot_snapshot` / `decode_hot_snapshot` | Structured domain/document models with deterministic revisions, transactional commits, bounded undo/redo history ring, `StateRuntime` signal notification, and lossless hot-reload snapshot serialization keyed by `(type_tag, model_key)`. |
| `x.ui.state.resource` | `ResourceTracker`, `ResourceId`, `ResourceState`, `CompletionResult`, `ReadyData` | Deterministic async/IO state machine (`Idle` / `Loading(request_gen)` / `Ready(data_rev, stale)` / `Failed(err_code, err_msg)`), generation-counter stale-response cancellation, stale-while-revalidate `reload()`, and reactive `invalidate()`. |

---

## Legacy-to-v2 Mapping

### 1. `x/ui/reactive.kova` + `x/ui/reactive_graph.kova` -> `x/ui/state/signal.kova`

| Legacy API (`x.ui`) | Unified v2 API (`x.ui.state.signal`) | Notes |
| --- | --- | --- |
| `ReactiveGraph` + `GraphStorage` + `ArenaMgr` | `StateRuntime.new()` | Contiguous flat arenas with generational IDs; no `UnsafeCell` or manual arena lifetime juggling. |
| `SignalHandle` / `create_signal_value` | `SignalId` / `rt.create_signal_*` | Built-in `StateValue.equals` no-op write suppression (`stats().skipped_noop_writes`). |
| `Memo` / `create_memo` | `ComputedId` / `rt.create_computed(deps, eval)` | Kahn topological evaluation guarantees glitch-free diamonds (join node evaluates at most once per flush wave) plus output equality cutoff. |
| `Effect` / `OwnerHandle` | `EffectId` + `ScopeOwner` (`rt.create_scope`, `owner.dispose(mut rt)`) | Recursive parent/child scope teardown removes all incoming/outgoing edges with zero leaked subscriptions (`rt.subscriber_count(dep) == 0`). |
| `begin_batch` / `end_batch` | `rt.begin_batch()` / `rt.end_batch()` | Nested batch depth coalesces all writes into a single flush wave at depth `0`. |
| Ad-hoc cycle asserts | `StateError.CycleDetected` (`stats().cycle_errors`) | Checked eagerly on `set_computed_deps` / `add_computed_dep` and defensively during topological flush. |

### 2. `x/ui/rx.kova` -> `x/ui/state/signal.kova`

| Legacy API (`x.ui`) | Unified v2 API (`x.ui.state.signal`) | Notes |
| --- | --- | --- |
| `Rx[T]` / `SignalHandle` / `ModelId` | `DepId.Signal(SignalId)` / `DepId.Computed(ComputedId)` | One uniform dependency reference type across signals, computeds, and effects. |
| Dirty-tier constants (`DIRTY_COMPOSITE`..`DIRTY_TREE`) | Explicit derived `ComputedId` / `EffectId` observers | Layout/paint layers subscribe directly to relevant signals or model revision signals without coupling the state kernel to renderer dirty flags. |

### 3. `x/ui/binding.kova` -> `x/ui/state/signal.kova`

| Legacy API (`x.ui.binding`) | Unified v2 API (`x.ui.state.signal`) | Notes |
| --- | --- | --- |
| `SignalValue` (`Int`, `Real`, `Flag`, `Text`) | `StateValue` (`Empty`, `Int`, `Uint`, `Float`, `Bool`, `Text`) | Single canonical tagged value enum across the reactive kernel (bit-exact `f64` equality avoids `NaN` infinite invalidation loops). |
| `UiScope` / `BindingHandle` / `BindingSlot` | `ScopeOwner` + `EffectId` | Mounts create a `ScopeOwner`, attach their signals/computeds/effects, and call `owner.dispose(mut rt)` on unmount. |

### 4. `x/ui/model.kova` + `x/ui/model_manager.kova` -> `x/ui/state/model.kova`

| Legacy API (`x.ui.model` / `x.ui.model_manager`) | Unified v2 API (`x.ui.state.model`) | Notes |
| --- | --- | --- |
| `ModelHost[T]` / `ModelManager[T]` | `ModelStore` | Single generational store keyed by stable `(type_tag, model_key)`. |
| `Model[T]` / `ModelId` | `ModelHandle` | Generational handle; use-after-dispose deterministically returns `ModelError.Disposed`. |
| Field write + manual history (`x/ui/history.kova`) | `store.commit_revision(mut rt, handle, payload, label)` + `undo` / `redo` | Transactional revision bump, no-op commit suppression, and bounded undo/redo history ring built in. |
| Lazy field signal subscription | `store.model_signal(handle)` -> `SignalId` | Every model owns a revision `SignalId` in `StateRuntime`; mutations, undo, redo, and hot restores notify dependents automatically. |
| Custom reload persistence | `export_hot_snapshot` / `restore_hot_snapshot` + `encode_hot_snapshot` / `decode_hot_snapshot` | Lossless length-prefixed wire format preserves live UI state across `kova dev` / KLHP hot reloads while safely skipping incompatible `schema_version` entries. |

### 5. `x/ui/store/` (`store.kova`, `store_vec.kova`, `snapshot_signal.kova`) -> `x/ui/state/{signal,model}.kova`

| Legacy API (`x.ui.store`) | Unified v2 API (`x.ui.state`) | Notes |
| --- | --- | --- |
| `Store` + `Lens` + `FieldId` | `ModelStore` + `ComputedId` projections | Derive view slices with glitch-free `ComputedId` projections over `store.model_signal(handle)` instead of parallel `Lens` registries. |
| `SnapshotSignal` | `ModelStore` `HotSnapshot` + `SignalId` | Snapshots are first-class values in `x.ui.state.model` with deterministic revisions. |

### 6. `x/ui/resource.kova` + `x/ui/latest.kova` -> `x/ui/state/resource.kova`

| Legacy API (`x.ui.resource` / `x.ui.latest`) | Unified v2 API (`x.ui.state.resource`) | Notes |
| --- | --- | --- |
| `Resource[T, E]` + `Latest` + `ControllerId` | `ResourceTracker` + `ResourceId` + `ResourceState` | Pure deterministic state machine (`Idle`, `Loading(gen)`, `Ready(rev, stale)`, `Failed(code, msg)`) with zero `UnsafeCell` or host-thread coupling. |
| `run_latest` race suppression | Built-in `request_gen` check in `complete_ok` / `complete_err` | Out-of-order completions return `CompletionResult.IgnoredStale(active_gen)` without mutating state or bumping signals. |
| Manual refresh caching | `reload(mut rt, id)` + `ready_data(id)` | Stale-while-revalidate keeps the previous `Ready` payload readable while `state(id)` is `Loading(next_gen)`. |
| Manual cache busting | `invalidate(mut rt, id)` / `cancel(mut rt, id)` | Cancels any in-flight generation, marks ready data stale, and bumps the resource's backing `SignalId`. |

---

## Incremental Cutover Checklist

1. **New views & surfaces**: import directly from `x.ui.state.{signal,model,resource}`.
2. **Existing surfaces**: replace `ReactiveGraph` / `UiScope` ownership with `StateRuntime` + `ScopeOwner`, migrate domain state + undo stacks to `ModelStore`, and migrate async fetches to `ResourceTracker`.
3. **Hot reload (`kova dev` / KLHP)**: call `encode_hot_snapshot(store.export_hot_snapshot())` before module swap and `store.restore_hot_snapshot(mut rt, decode_hot_snapshot(raw)?)` after re-initializing default models.
4. **Cleanup sweep**: once all callers migrate, remove the legacy duplicates (`x/ui/reactive*.kova`, `x/ui/rx.kova`, `x/ui/binding.kova`, `x/ui/model*.kova`, `x/ui/store/`, `x/ui/resource.kova`, `x/ui/latest.kova`).
