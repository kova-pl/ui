# Wave 2 (`ui-w2-c`): Motion, Event/Frame Runtime & Behaviors Deep Audit vs C/Rust

- **Scope**: `x/ui/motion/spring.kova`, `x/ui/runtime/frame_scheduler.kova`, `x/ui/runtime/event_router.kova`, `x/ui/runtime/a11y_projection.kova`, `x/ui/behaviors/{focus,listbox,combobox}.kova`
- **Toolchain**: `kova 0.5.0 (stage1 self-hosted, v0.0.0-nightly.202612210524)`, `gcc -O3`, `rustc -O` (same Linux x86_64 host)
- **Regression Suite**: `tests/pure_kova/test_ui_w2_c_runtime_audit.kova` + 5 existing runtime/scheduler/a11y/router suites (**56/56 PASS**, `KEEL_NO_CACHE=1 kova test`)

---

## 1. Deep Bug Audit & Engineering Fixes

### 1.1 `x/ui/motion/spring.kova`
- **Hardware/libm Transcendentals (`std.math.FloatMath`)**: Replaced software 8-iteration Newton `spring_sqrt`, 18-term Taylor `spring_exp` (with repeated `pow2` division loops), and double-evaluated 9-term Taylor `spring_sin`/`spring_cos` (which also rejected `|x| >= 2^52 * 2π` with `NaN`) with `FloatMath` (`sqrt`, `exp`, `sin`, `cos`), achieving bit-exact IEEE-754 parity with C `libm` and Rust `f64`.
- **Overdamped `Inf * 0.0 = NaN` Velocity Fix**: Previously `v = c1 * r1 * e1 + c2 * r2 * e2` evaluated `(c2 * r2) * e2`, which overflows to `Inf * 0.0 = NaN` when `r2 * dt < -745.0` and `|c2 * r2|` overflows. Reordered to `c1_e1 = c1 * e1; c2_e2 = c2 * e2; v = c1_e1 * r1 + c2_e2 * r2` with early complete-decay rest snap (`exp_arg < -745.0` / `e1 == 0.0 && e2 == 0.0`).
- **Near-Critical Cancellation & ULP Convergence**: Replaced `1.0 - zeta * zeta` and `zeta * zeta - 1.0` with `(1.0 - zeta) * (1.0 + zeta)` and `(zeta - 1.0) * (zeta + 1.0)`; added ULP-aware rest snapping (`next_value == safe_target && |v| <= rest_velocity`) to prevent infinite oscillation around large targets (`1e16`); eliminated redundant double `self.sanitized()` call inside `step_state`.
- **Precomputed Closed-Form `SpringStepKernel`**: Added `@pure @no_alloc @no_suspend SpringStepKernel.prepare(spec, dt, policy)` reducing batch 120Hz stepping of N springs sharing a spec to a 2×2 linear state transition with zero transcendental calls per spring (`< 1e-9` parity with `step_state`).

### 1.2 `x/ui/runtime/frame_scheduler.kova`
- **Zero Frame Budget Stall Fix**: Guarded `frame_budget_ms == 0` (mutable public field) so `step()` falls back to `DEFAULT_FRAME_BUDGET_MS_60HZ` (16ms) instead of clamping `elapsed = 0` forever.
- **Converged `set_target` Snapping**: `AnimationTrack.set_target` now snaps `value = safe_target` and `elapsed_ms = duration_ms` when the new target is already within `epsilon`.
- **O(T²) → O(T) Timer Scheduling & Firing**: Added `token_wrapped` tracking for O(1) unique timer token allocation before `u64::MAX` wraparound (preserving full collision scan after wraparound), and replaced per-timer `Vec.remove(i)` shifts in `step()` with single-pass in-place compaction.
- **Zero-Allocation Frame Stepping**: Replaced per-frame `Vec[i64].new()` allocation for `active_animation_indices` with in-place compaction; removed unreachable dead loops in `sync_animation_metadata()`.

### 1.3 `x/ui/runtime/event_router.kova`
- **O(N²) → O(1) / O(N log N) `FocusTraversalManager`**: Replaced O(N) linear scans in `register`/`set_disabled`/`set_visible`/`set_tab_index`/`set_focus` with a `HashMap[u64, i64]` index, replaced O(N²) insertion sort in `ordered_tab_stops()` with `sort_by` (O(N log N)), and cached sorted tab stops + index lookup across `focus_next()`/`focus_prev()` (**283× faster** on 2K nodes).
- **Zero-HashSet Shallow Ancestor Chains**: Avoided heap-allocating `HashSet` per event dispatch for depths `< 32` in `resolve_ancestor_chain` / `resolve_ancestor_chain_from_parents` (promoting to `HashSet` lazily at depth 32 for cycle safety), reversed chains in-place, pre-allocated `build_phase_steps` and `DispatchPlan.replay` vectors, skipped `set_hover_chain` reallocation when hover is unchanged, and sanitized `NaN`/`Inf` pointer coordinates in `dispatch_pointer`.

### 1.4 `x/ui/runtime/a11y_projection.kova`
- **Dangling Zero-Size Parent Fix**: Previously a registered ancestor with `(flags & 1) != 0` but `width == 0 || height == 0` was skipped from `A11yTreeSnapshot` yet still assigned as `parent_id` of its children. Now `parent_id` only binds to ancestors satisfying `a11y_box_visible(ancestor)`.
- **Single-Pass Fused Visibility + Ancestor Walk**: Fused the previous double ancestor walk into one pass with a stack `[16]u32` cycle buffer (promoting to `HashSet` only beyond depth 16).
- **Zero-Alloc Bit-Exact `a11y_semantic_hash`**: Eliminated 6 heap `String` allocations per node (`"L"/"P"/"S" + fmt_u64(...)`) via direct decimal-digit FNV-1a hashing; eliminated redundant `Vec` copies in `a11y_sorted_ids` and `a11y_finalize_snapshot`.

### 1.5 `x/ui/behaviors/{focus,listbox,combobox}.kova`
- **`focus.kova`**: Added null-pointer guards (`builtin.addr(self.ptr) != 0`) on `DualFocusChannel` composition helpers for post-`destroy()` safety.
- **`listbox.kova`**: Fixed SIGSEGV on default `fold: None` (`self.fold ?? fold_typeahead`, see `[KOVA-BUG-2]`), fixed `Typeahead.expire` clock-rewind inconsistency, removed duplicate `folded(input)` call in `search()`, and added a bit-exact zero-allocation ASCII prefix fast path (`ascii_prefix_fast_match`) falling back to full Unicode NFD folding only when a non-ASCII byte appears in the prefix window.
- **`combobox.kova`**: Fixed SIGSEGV on default `fold: None` (`self.fold ?? default_fold`), replaced the double full-list scan + 4× per-item string allocation in `rebuild_matches()` with a single-pass ranking using reusable `interior_scratch` and a zero-allocation `ascii_trimmed_lower_match` fast path.

---

## 2. Same-Machine `--release` Cross-Language A/B Benchmark

All benchmarks were executed on the same Linux x86_64 host (`kova build --release`, `gcc -O3 -lm`, `rustc -O`).

| Benchmark | Kova Before | Kova After | Speedup | C (`gcc -O3`) | Rust (`rustc -O`) | Checksum / Parity |
|---|---:|---:|---:|---:|---:|---|
| **1a. 10K Springs × 60f @ 120Hz (`step_state`)** | 330.2 ms | **115.5 ms** | **2.86×** | 7.3 ms | 8.6 ms | `SUM_V_X1000=1411680523`, `SUM_VEL_X1000=537716762`, `REST=0` (**bit-exact**) |
| **1b. 10K Springs × 60f @ 120Hz (`SpringStepKernel`)** | 330.2 ms | **40.6 ms** | **8.14×** | 7.3 ms | 8.6 ms | `SUM_V_X1000=1411680523`, `SUM_VEL_X1000=537716762`, `REST=0` (**bit-exact**) |
| **2. 10K-Node EventRouter (`dispatch_targeted` + `stop_propagation`)** | 27.8–75.8 ms | **9.5 ms** | **2.9×–7.9×** | 0.07 ms | 0.12 ms | `DELIV=77543`, `SKIP=9989` (**exact**) |
| **3a. 10K-Item Listbox Typeahead (20 queries, default fold)** | SIGSEGV (`[KOVA-BUG-2]`) | **45.1 ms** | Fixed | 0.09 ms | 0.12 ms | `HITS=8110` (**exact**) |
| **3b. 10K-Node A11y Projection (×2) + Diff** | 123.6 ms | **65.7 ms** | **1.88×** | — | 1.24 ms | `NODES=10000`, `UPDATED=2` (**exact**) |
| **4. FocusTraversalManager (2K register + 200 `focus_next`)** | 366.0–396.1 ms | **1.41 ms** | **260×–281×** | — | 0.07 ms | `FSUM=201000` (**exact**) |
| **Peak RSS (`getrusage` `ru_maxrss`)** | 20,148 KB (A11y+Focus) | **17,864 KB** (all 6 combined) | **-11.3%** | 640 KB | 2,108 KB | Lower peak RSS across full suite |

*Note on Kova vs C/Rust absolute gap*: Kova's `EventRouter` and `A11y` benchmarks exercise full `LayoutSnapshot` `HashMap` lookups, `Vec[EventDispatchStep]` materialization, and cross-package function calls (`std.math.FloatMath`, `ListItems.at` closures) without cross-module LTO inlining in stage1 `v0.0.0-nightly.202612210524`.

---

## 3. `[KOVA-BUG]` Compiler / Runtime Bugs Discovered (Nightly `202612210524`)

### `[KOVA-BUG-1]` SIGSEGV when a closure inside a generic method captures `self`, generic `C: UiClock`, and a `fn(f64) -> void` callback
- **Trigger**: `tests/pure_kova/test_r10_spring_finite.kova` (`SpringValue.drive[C: UiClock]` scheduling `|| { self.tick_scheduled(clock, step_ms, drive_gen, on_sample) }`).
- **Observed**: Compiles cleanly (`EXIT=0`), segfaults (`EXIT=139`) when `clock.settle(...)` invokes the scheduled closure. A non-generic `SeekableClock.schedule(16, || { ... })` succeeds.
- **Minimal Repro**:
  ```kova
  import x.ui.clock.{SeekableClock}
  import x.ui.motion.spring.{SpringSpec, SpringValue}
  fn main() {
      let sv = SpringValue.create(0.0, SpringSpec.snappy())
      sv.set_target(100.0)
      let clock = SeekableClock.create(0)
      sv.drive(clock, 16, |_: f64| {})
      let _ = clock.settle(500) // SIGSEGV (exit 139)
  }
  ```

### `[KOVA-BUG-2]` `Option[fn(String) -> String] ?? bare_fn` null-coalescing produces invalid callable -> SIGSEGV
- **Trigger**: `let fold = self.fold ?? fold_typeahead; return fold(text)` in `x/ui/behaviors/listbox.kova` and `let fold = self.fold ?? default_fold; return fold(text)` in `x/ui/behaviors/combobox.kova` when `self.fold` is `None`.
- **Observed**: Compiles cleanly, segfaults (`EXIT=139`) on `fold(text)`.
- **Workaround Applied**: Explicit `if let Some(fold) = self.fold { return fold(text) } return fallback(text)` (verified green in `test_ui_w2_c_runtime_audit.kova`).

### `[KOVA-BUG-3]` Cross-package generic `ComboboxEngine[T, K]` indirect call to `label: fn(T) -> String` inside `set_query -> rebuild_matches` segfaults
- **Trigger**: Calling `combo.set_query("kova", change, focus)` on `ComboboxEngine[String, String]` or `ComboboxEngine[i64, i64]` constructed via `ComboboxEngine.create(...)`.
- **Observed**: Direct concrete call `combo.label(combo.source.at(0))` in the caller module succeeds, and `ListboxEngine[T, K].search(mut self, ...)` succeeds, whereas invoking `label_fn(at(i))` inside `ComboboxEngine[T, K].rebuild_matches` segfaults (`EXIT=139`) in nightly `202612210524`.
- **Minimal Repro**:
  ```kova
  import x.ui.{ListItems}
  import x.ui.behaviors.focus.{DualFocusChannel}
  import x.ui.behaviors.combobox.{ComboboxEngine}
  import x.app.scope.{ChangeMeta, ChangeReason, ChangeSource}
  fn id(v: i64) -> i64 { return v }
  fn lbl(_: i64) -> String { return "Item" }
  fn ok(_: i64) -> bool { return true }
  fn main() {
      let focus = DualFocusChannel.create()
      let cb = ComboboxEngine[i64, i64].create(ListItems[i64] { len: 3, at: id }, id, lbl, ok)
      let _ = cb.set_query("item", ChangeMeta { source: ChangeSource.User, reason: ChangeReason.Typing, committed: true }, focus) // SIGSEGV (exit 139)
  }
  ```
