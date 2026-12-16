# Kova UI MCP Capability Matrix (`kova-ui mcp`)

This document specifies the authoritative capability surface, protocol boundaries, and explicit non-goals for the Pure-Kova `kova-ui mcp` server (`KOV-1517`).

## Core Principles & Explicit Non-Goals

- **`full_browser_compatible = false`**: Kova UI is a native/self-drawn UI engine, not a general-purpose Chromium browser. Both CDP discovery (`/json/version`, `KovaDev.getCapabilities`) and MCP `initialize` (`capabilities.experimental.kova.full_browser_compatible`) explicitly advertise `full_browser_compatible = false`.
- **No 3rd Parallel 8-Verb Schema**: `kova-ui mcp` consolidates the existing 5 `kova.ui.agent.v1` tools (`ui.snapshot`, `ui.query`, `ui.act`, `ui.commands`, `observe`) and adds exactly 3 dev-mode composite verbs (`dev.refresh`, `dev.replay`, `dev.diagnose`).
- **No Chrome `Runtime.evaluate` Compatibility**: Arbitrary JavaScript or runtime eval injection is permanently unsupported (`runtime_evaluate_supported = false`). All inspection and interaction route through structured semantic/agent descriptors and deterministic actions.
- **No Kova Core Async Scheduler Intrusion**: Causal diagnostics are strictly **1-Hop** (`ChangeMeta.id -> write_signal -> ComponentRenderSample`), propagated through `WriteCtx` capability values without touching the Kova Core async scheduler or adding process-global tracing slots.

## Unified MCP Tool Matrix (`kova.ui.agent.v1` + Dev Composite Verbs)

| Tool | Category | Purpose | Arguments | Key Return Contract |
| :--- | :--- | :--- | :--- | :--- |
| `ui.snapshot` | `kova.ui.agent.v1` | Read current mounted semantic controls | `{}` | Array of mounted controls (`ref`, `component`, `label`, `value`, `policy_kind`) with secrets redacted |
| `ui.query` | `kova.ui.agent.v1` | Filter semantic tree by text/role/attributes | `{ request: string }` | Filtered `{ entries: [...] }` |
| `ui.act` | `kova.ui.agent.v1` | Execute deterministic steps against mounted controls | `{ request: string }` | Action receipt (`turn_id`, `ok`, `steps`, `reveals`, `values`); increments `state_revision` & `frame_seq`; records 1-hop `SimCausalRenderSample` |
| `ui.commands` | `kova.ui.agent.v1` | Enumerate available controls, actions, policies & arg codecs | `{}` | Array of `{ ref, action, policy_kind, arg_codecs }` |
| `observe` | `kova.ui.agent.v1` | Read committed change journal entries after a cursor | `{ after?: integer }` | Array of journal entries (`id`, `ref_id`, `label`, `key`, `previous`, `value`, `source`, `reason`) |
| `dev.refresh` | Dev composite | Recompile/reload `.kview` (`KVW1`) & atomically return barrier + incremental diff + 7-stage timings + optional screenshot | `{ include_screenshot?: boolean, edit_us?: integer, since_state_revision?: integer }` | Atomic JSON with `frame_barrier`, `incremental: true`, `changed` (changed nodes only), `removed`, `unchanged_count`, `total_nodes`, `timings_us` (7 stages + 1,500ms falsification flag), `screenshot` (when requested), `artifact_sha256` |
| `dev.replay` | Dev composite | Execute a JSON steps scenario on a fresh isolated mount | `{ request: string }` | Replay receipt without mutating the live session's committed journal |
| `dev.diagnose` | Dev composite | Aggregate 1-hop causal diagnostics and source provenance | `{ entity_id?: string, after?: integer }` | `precision` (`"node"` vs `"file"`), `span_precision` (`"exact"` vs `"fallback"`), `span` / `fallback_span`, `causal_diagnostics` (`hops: 1`, `slowest_change_id`, `slowest_entity_id`, `samples[]`), `changes`, `full_browser_compatible: false` |

## Server-Side Incremental Semantic Diff & Batched Metadata

- **MCP (`dev.refresh`)**: Correlates semantic nodes by their 64-bit structural key `(template_id << 32) | structural_slot_id`. On a single-node source edit, `changed` contains only the modified node(s), while `unchanged_count` reports the skipped unmodified nodes. Failed edits never replace the last known good (`LKG`) mounted session or `.kview` artifact.
- **Native Dev Host CDP (`DOM.getDocument`)**: Passing `since_state_revision` (or `withMetadata: true`) returns a batched flat snapshot combining `box` + `provenance` + `node` in a single RPC (eliminating `2N` per-node waterfalls). When `since_state_revision` matches the active run/target/session baseline, `baseline: false` is returned with only modified nodes in `nodes[]`, removed IDs in `removed[]`, plus `total_nodes` and `unchanged_count`.

## 1-Hop Causal Correlation & Provenance Precision

1. **Reactive Write Tagging**: `ReactiveGraph.with_change(change_id, |w| ...)` passes `change_id` through `WriteCtx` into `write_signal`, storing `last_change_id` on the mutated signal node (queryable via `ReactiveGraph.last_change_id` and `ReactiveGraph.causal_tag`).
2. **Dirty Render Attribution**: Dirty render samples (`ComponentRenderSample`, `SimCausalRenderSample`, and CDP `KovaDev.recordDirtyRenderSample` / `KovaDev.getRenderDiagnostics`) carry `last_change_id` and `signal_name`, surfacing `slowest_change_id` / `slowestChangeId` in $O(\text{dirty})$ time.
3. **Explicit Span Precision**:
   - **Exact (`precision: "node"`, `span_precision: "exact"`)**: Returned only when the full 64-bit structural address `(template_id << 32) | structural_slot_id` matches a node carrying a valid `source_span` (`file`, `line > 0`, `col`).
   - **Fallback (`precision: "file"`, `span_precision: "fallback"`)**: Returned whenever `entity_id` is omitted, unmatched, or lacks a node-level `source_span`, explicitly providing `fallback_span` at file granularity without fabricating line numbers.

## 7-Stage Microsecond Timing & Falsification Threshold

Both `kova-ui mcp` (`dev.refresh`) and `kova_ui_dev_host` (`KovaDev.completeEditBatchArtifact` / `KovaDev.loadReadyEditBatches` / `KovaDev.getEditBatchBuildTrace` via `tools/ui_dev_session/edit_batch_builder.py`) report 7 non-conflated microsecond stages:

1. `edit_us` — frozen snapshot staging / source edit capture
2. `compile_us` — real `kova check` + `lowerer` `.kview` (`KVW1`) emission
3. `load_us` — `KVW1` header/SHA-256 verification and ViewHIR load
4. `layout_us` — semantic mount / layout recomputation
5. `paint_us` — incremental diff / frame paint composition
6. `capture_us` — optional same-frame screenshot / capture receipt
7. `client_us` — client-side round-trip attribution

**Falsification Gate**: If incremental compile P50 exceeds **1,500 ms** (`compile_us > 1_500_000`, surfaced as `falsification_triggered: true`), function-level fingerprinting cache in `x/tooling/lowerer.kova` is triggered as the next optimization phase.
