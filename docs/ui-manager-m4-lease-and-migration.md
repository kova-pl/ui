# UI Manager M4: Paragraph Cache Lease Boundary, Static Redline Gate & Migration Checklist (`KOV-1761` / `KOV-1759`)

## 1. Baseline & Provenance

| Item | Value |
| --- | --- |
| UI Baseline Commit | `7ff00a3370950128d0079156baede3e1212f6666` (`feat(kov-1729): merge origin/main and complete Kova v0.5.0 ownership migration`) |
| `EntityStore` Reference | `kova-pl/kova@v0.5.0` — `std/collections/entity_store.kova` |
| Prototype Module | `x/ui/paragraph_cache_lease.kova` (0 raw pointers, 0 `unsafe`, 0 single-element containers) |
| Pure-Kova Test Suite | `tests/pure_kova/test_paragraph_cache_lease.kova` (`kova_paragraph_cache_lease_tests`) |
| Static Redline Gate | `scripts/audit_ui_lifecycle_redlines.py` + `scripts/ui_lifecycle_redline_baseline.json` |
| Python Regression Tests | `tests/app_infra/test_ui_lifecycle_redlines.py` |

> **Verification Status Separation**
> - **Source-Ready & Static-Gate Verified (Sandbox)**: `scripts/check_decpp_budget.py --strict`, `scripts/audit_ui_lifecycle_redlines.py` (`--strict`, `--diff-base`, and baseline ratchet), and `python3 -m unittest tests/app_infra/test_ui_lifecycle_redlines.py -v` all PASS.
> - **Compile & Runtime P99 Verification (MacBook `kova 0.5.0`)**: Sandbox lacks the `kova` compiler binary; run the reproducible commands in Section 4 on a host with `kova 0.5.0` to record frame P99, peak memory, and hit-rate comparison against `x/ui/text_layout.kova`.

---

## 2. Short Borrow vs Explicit Lease Boundary (`x/ui/text_layout.kova` -> `x/ui/paragraph_cache_lease.kova`)

### Three-Layer Separation

1. **Cache Ownership**: `EntityStore[ParagraphSlotRecord]` owns every shaped paragraph record. The `TransientStream` ring (`(revision, slot_hint)`) and `RetainedImmutable` LRU index (`(key_hash, width_bits)`) store only generation-fenced `ParagraphId` (`EntityId`) handles.
2. **External Usage Right**:
   - **Mode A — Synchronous Short Borrow (`with_paragraph_sync`)**: Validates `ParagraphId` **once per paragraph** via `EntityStore.read` (never per glyph) and rejects any destroyed cache, stale generation, or detached/evicted ID.
   - **Mode B — Explicit Cross-Frame Lease (`acquire_lease` / `read_leased` / `release_lease`)**: Issued only when a caller holds a paragraph across potential `TransientStream` ring overwrites, LRU evictions, or cache teardown (e.g., overlapped async paint / compositor upload).
3. **Physical Release**:
   - On `TransientStream` overwrite, `RetainedImmutable` LRU eviction, or `destroy_or_retire()`, the entry is immediately marked `detached_from_cache = true` and removed from cache indices (so new lookups and `with_paragraph_sync` immediately reject the old `ParagraphId`).
   - If `active_leases == 0`, physical removal (`EntityStore.remove`) executes immediately (`physical_frees += 1`).
   - If `active_leases > 0`, physical removal is deferred until the **final** `release_lease` drops `active_leases` to `0`, guaranteeing zero use-after-free, zero double-free, and zero residual paragraphs.

### Boundary Verdict & Budget Policy

- **Where Short Borrow Suffices (Default — Stop Expanding)**:
  - Same-frame UI-thread layout queries, caret/hit-testing, `compute_box_aware_ime_geometry`, and synchronous `Painter` recording require **no** cross-frame lease. One `EntityStore.read` per paragraph eliminates per-glyph handle checks without retaining evicted memory.
- **Where Explicit Lease Is Needed (Bounded Exception)**:
  - Cross-frame retained paint / background rasterization overlapping with `TransientStream` ring wraparound or `RetainedImmutable` LRU pressure.
  - **Retained Byte Cap (`max_retained_lease_bytes`)**: Only detached-but-leased paragraphs count against `retained_lease_bytes`. Recommended production cap: `4 MiB` per document viewport (configurable per cache instance).
  - **Over-Budget Behavior**: `acquire_lease` deterministically returns `Err(ParagraphLeaseError.LeaseBudgetExceeded { requested_bytes, retained_bytes, budget_bytes })` and increments `lease_budget_rejections`. Callers fall back to frame-local synchronous `with_paragraph_sync` (or flush pending frame leases) rather than allowing unbounded memory retention.
- **Host ABI & Allocator**: `x/ui/text_layout.kova` C-ABI exports (`kova_text_layout_engine_*`) and the general allocator remain untouched.

---

## 3. Static Lifecycle Redline Audit Gate (`scripts/audit_ui_lifecycle_redlines.py`)

Enforces four redlines across `x/ui/**/*.kova`:

| Rule | Pattern Detected | Policy |
| --- | --- | --- |
| `raw_pointer` | `*mut`, `*const`, `ptr.from_addr`, `ptr_load`, `ptr_store` | Ratchet-only against baseline; `0` on new/migrated files |
| `unsafe_block` | `unsafe` keyword in code | Ratchet-only against baseline; `0` on new/migrated files |
| `single_elem_container` | `BoundedVec[T].new(1)`, `BoundedVec[T].with_capacity(1)`, `Vec[T].with_capacity(1)` | Ratchet-only against baseline; `0` on new/migrated files |
| `diag_suppression` | `@allow(...)`, `#[allow(...)]`, `nolint`, `suppress_diag`, `kova:ignore`, `kova:allow`, `disable-diag` | Hard `0` everywhere |

### Baseline Inventory on `7ff00a3` (`x/ui/`, 56 legacy files with non-zero counts)

- **Totals**: `raw_pointer = 363`, `unsafe_block = 1707`, `single_elem_container = 56`, `diag_suppression = 0`.
- **Top Migration Priorities**:

| Priority | File | `raw_pointer` | `unsafe_block` | `single_elem_container` | Status / Track |
| --- | --- | ---: | ---: | ---: | --- |
| P0 | `x/ui/drawn_component.kova` | 6 | 57 | 14 | Migrated to `0/0/0` in M2 (`KOV-1763`) |
| P0 | `x/ui/subscription_owner.kova` | 0 | 0 | 0 | Clean `0/0/0` in M3 (`KOV-1764`, PR `#279`) |
| P0 | `x/ui/paragraph_cache_lease.kova` | 0 | 0 | 0 | Clean `0/0/0` in M4 (`KOV-1761`) |
| P1 | `x/ui/text_layout.kova` | 45 | 60 | 0 | Follow-up: adopt `ParagraphLeaseCache` boundary |
| P1 | `x/ui/surfaces/viewport_session.kova` | — | — | — | Follow-up: migrate `ViewportSessionManagerInner` to `EntityStore` |
| P1 | `x/ui/workbench/notebook_engines.kova` | 40 | 89 | 6 | Follow-up: replace `ArenaMgr + *mut` stores |
| P2 | `x/ui/canvas.kova` | 35 | 111 | 1 | Follow-up: typed `EntityStore` migration |
| P2 | `x/ui/agent_views/md_stream.kova` | 3 | 109 | 0 | Follow-up: typed `EntityStore` migration |
| P2 | `x/ui/paragraph_shaper.kova` | 4 | 79 | 0 | Follow-up: typed `EntityStore` migration |
| P2 | `x/ui/store/grid_layout.kova` | 15 | 55 | 0 | Follow-up: typed `EntityStore` migration |
| P2 | `x/ui/paint.kova` | 13 | 42 | 0 | Follow-up: typed `EntityStore` migration |
| P3 | `x/ui/ffi/host_abi_exports.kova` | 60 | 129 | 2 | FFI boundary (exempt from pure-UI zero-unsafe rule; keep isolated) |

---

## 4. Reproducible Verification Commands (Host with `kova 0.5.0`)

```bash
# 1. Static gates (sandbox + CI)
python3 scripts/check_decpp_budget.py --strict
python3 scripts/audit_ui_lifecycle_redlines.py --diff-base 7ff00a3370950128d0079156baede3e1212f6666 --targets x/ui tests/pure_kova
python3 scripts/audit_ui_lifecycle_redlines.py --strict --targets x/ui/paragraph_cache_lease.kova tests/pure_kova/test_paragraph_cache_lease.kova
python3 scripts/audit_ui_lifecycle_redlines.py
python3 -m unittest tests/app_infra/test_ui_lifecycle_redlines.py -v

# 2. Pure-Kova compilation & execution (host with kova 0.5.0)
kova check x/ui/paragraph_cache_lease.kova
kova run tests/pure_kova/test_paragraph_cache_lease.kova

# 3. Full M2 + M3 + M4 regression after KOV-1729 sync
kova run tests/pure_kova/test_drawn_component_lifecycle.kova
kova run tests/pure_kova/test_subscription_owner_rollback.kova
kova run tests/pure_kova/test_paragraph_cache_lease.kova
```
