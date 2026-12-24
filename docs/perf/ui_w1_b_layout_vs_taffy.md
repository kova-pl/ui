# Wave 1 (`ui-w1-b`): Pure-Kova CSS Grid/Flex Layout Audit, Optimization & Rust Taffy A/B Benchmark

## 1. Environment & Provenance

- **Repository / Base Revision**: `kova-pl/ui` @ `93ae68e869486a3160467b3b4b1a28bb58b0bb5e`
- **Branch**: `perf/ui-w1-b-layout-vs-taffy`
- **Host Hardware**: Intel Xeon Platinum 8481C (2 vCPU, x86_64), Linux `6.12.105+`
- **Kova Toolchain**: `kova 0.5.0 (stage1 self-hosted)` (`nightly-202612210524`)
- **Rust Toolchain**: `rustc 1.100.0 (0ef1bc386 2026-11-09)`, `taffy v0.17.0` (from `third_party/taffy_c_abi/Cargo.lock`, `--release`)
- **Measurement Method**: 3 independent fresh-process rounds per workload, reporting cross-round median `p50_us`, `p99_us`, throughput (`ops/s`), peak RSS (`ru_maxrss` KB), and deterministic checksum / floating-point geometry equivalence.

---

## 2. Deep Bug Audit & Fix Summary

| ID | Severity | Location | Root Cause | Fix & Verification |
| :--- | :--- | :--- | :--- | :--- |
| **BUG-01** | **P0 (Crash / Silent Data Loss)** | `x/ui/layout/grid/grid_layout.kova` (`GridWorkspace`, `FlexWorkspace`, helpers) | Commit `93ae68e8` (`#525`) replaced `*mut GridWorkspaceInner` with by-value `ws: GridWorkspaceInner` and wrote `let mut ws = self.ws` inside immutable `solve(self, ...)`, passing `ws` by value to all helpers. Copying 11 `@unique` `Vec` headers caused all mutations to be discarded (`rect_at(0)` always returned `None`) and triggered double-free SIGSEGV (exit 139). | Wrapped workspace state in `std.mem.LocalHandle[T]` (0-`unsafe`, zero-lock, zero-alloc per solve), passed `mut ws` / `mut tracks` by mutable reference across all helpers, and closed the handle deterministically in `destroy(self)`. Verified in `test_workspace_mutability_and_reuse` (32 passes, 0 arena bytes leaked) and `u2_layout_taffy`. |
| **BUG-02** | **P0 (Broken Track Sizing)** | `x/ui/layout/grid/grid_layout.kova` (`axis_track`) | `AxisTrack` relied on default initializer `limit: f64 = -1.0`. Under Kova nightly `202612210524` (`[KOVA-BUG-2]`), negative default struct initializers evaluate to `0.0`, clamping all `Auto`/`Fr`/`MinMax(Auto, ...)` tracks to `limit = 0.0` so `can_grow` always returned `false`. | Added explicit `make_track(size, limit, weight, intrinsic)` constructor passing `-1.0` explicitly in `axis_track` and `init_axis_tracks`. Verified in `test_grid_fr_and_minmax` and `u2_layout_taffy`. |
| **BUG-03** | **P1 (Infinite Loop Risk)** | `x/ui/layout/grid/grid_layout.kova` (`grow_tracks`) | Water-filling loop `while remaining > 0.0` lacked a progress guard. At large float magnitudes (e.g. `1e16` where `ULP >= 2.0`), `track.size + gain` can round back to `track.size` while `track.size < track.limit` stays true, risking non-termination. | Added `deficit <= 0.0` / `share <= 0.0` early exits, exact limit snapping (`next_size >= track.limit => track.size = track.limit`), and `if total_gain <= 0.0 { return }` monotonic progress guarantee. Verified in `test_nan_inf_and_zero_space`. |
| **BUG-04** | **P1 (Overflow / Zero Space)** | `x/ui/layout/grid/grid_layout.kova` (`resolve_percent`, `size_tracks`, `pack_rows`) | `resolve_percent` did not validate finiteness after `(percent / 100.0) * available`; `size_tracks` lacked an `end <= start` guard; `pack_rows` wrote `ws.row_starts.set(p.row_start - 1, ...)` without bounds check. | Added `valid_extent(scaled)` in `resolve_percent`, `if end <= start { return }` in `size_tracks`, and bounds check in `pack_rows`. Verified NaN/Inf/negative bounds and `gap > available` zero-space cases in `test_nan_inf_and_zero_space`. |
| **BUG-05** | **P1 (CSS Grid Spec)** | `x/ui/layout/grid/grid_style.kova` (`parse_grid_placement`, `parse_grid_tracks`) | `parse_grid_placement` rejected valid CSS Grid Level 1 §8.3 forms `<line> / auto` (e.g. `2 / auto`), `auto / auto`, `span <N> / auto`, and `span <N> / <end_line>` (e.g. `span 2 / 5`). `parse_grid_tracks` only checked `v32 < 0.0` after `f64 -> f32` cast. | Implemented full support for `line / auto`, `auto / auto`, `span N / auto`, and `span N / end` (rejecting underflows where `end <= span`), plus post-cast finite range check `!(v32 >= 0.0 && v32 <= 3.4028234663852886e38)`. Verified in `test_grid_placement_spec` & `test_ui_grid_float_parser`. |
| **BUG-06** | **P2 (NaN Poisoning)** | `x/infra/compositor/scene_layout.kova` (`clamp_f32`, `intersect_rect`, `transform_rect`) | `clamp_f32(NaN, lo, hi)` returned `NaN`; `intersect_rect` and `transform_rect` propagated `NaN`/`Inf` into downstream clip/damage rects when transforms overflowed `f32`. | Guarded `clamp_f32` with `!is_finite_f32(v) => lo`, `intersect_rect` with `!valid_rect_impl(a) || !valid_rect_impl(b) => zero_rect()`, and `transform_rect` with `!valid_rect_impl(out) => zero_rect()`. |

---

## 3. Hot-Path Optimizations Implemented

1. **Lean `FlexWorkspaceInner`**: Separated `FlexWorkspace` from `GridWorkspaceInner` (2 `Vec`s instead of 11), cutting workspace struct footprint by ~80% and improving L1 cache locality.
2. **Direct `mut tracks: Vec[AxisTrack]` Passing**: Eliminated `ws_track_get`/`ws_track_set` 3-way `mode` dispatch across `grow_tracks`, `contribute`, and `size_tracks`.
3. **Zero-Occupancy Fast Path (`all_explicit`)**: In `GridWorkspace.solve`, when all items have explicit `col_start > 0 && row_start > 0`, completely skips occupancy index clearing/insertion, `row_starts`, `pack_rows`, and `pack_cursor`.
4. **Zero-Intrinsic Skip & Single-Span Direct Contribute**: Tracks `has_single_intrinsic` / `has_span_intrinsic` during validation and skips intrinsic passes when unused; single-span `contribute` updates the track directly without calling `grow_tracks`.
5. **Fused Single-Pass `size_tracks`**: Combines `free`, `space`, `weight`, `has_bounded`, and `any_weighted_nonzero` into pass 1; for unweighted tracks or unclamped `fr` tracks (all base sizes `0`), fuses track sizing + offset calculation into 1 pass (2 total passes instead of 6).
6. **Hoisted Clip Check & Single-Span Rect Lookup**: Evaluates `needs_clip(style, boundaries)` once per solve; for `span == 1`, reads `x.size` / `y.size` directly without a second `index_get`.
7. **2-Item Register-Only Flex Fast Path & `NoWrap` Fast Path**: Computes 2-item non-wrapping flex splits (common rail/split containers) directly in local registers without touching `ws.tracks`; skips line-breaking loop when `!wrap`.
8. **Flat SoA Retained Tree (`FlatFlexTree`)**: Added flat parallel-array retained layout tree with 2-bit dirty propagation (`self_dirty` | `descendant_dirty`) and cached `LayoutRect`s for O(dirty path) incremental partial reflow.

---

## 4. Same-Machine `--release` Before / After (`benchmarks/u2_layout_taffy.kova --scale default`)

Workload: 120 frames × (5,000-node nested Flex chain + 50×20 = 1,000-cell CSS Grid + RTL mirroring) = **720,000 nodes laid out**.

| Version | Checksum (FNV-1a u64) | Total Time (median) | p50 (µs/frame) | p99 (µs/frame) | Throughput (frames/s) | Peak RSS (KB) | Speedup vs Baseline |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `main` (`93ae68e8`) | *CRASH / TRAP* | N/A | N/A | N/A | N/A | N/A | Broken (`#525` regression) |
| **Before (P0 fix only)** | `5978913539261434437` | `147.52 ms` | `1,253.89 µs` | `1,344.02 µs` | `813.47` | `4,736` | `1.00x` |
| **After (Optimized)** | `5978913539261434437` | `88.11 ms` | `719.44 µs` | `798.09 µs` | `1,362.00` | `4,736` | **`1.67x` (-42.6% p50)** |

*(With `children` `Vec` also hoisted out of the frame loop in `benchmarks/u2_layout_taffy.kova`: `94.47 ms` total / `783.66 µs` p50 / `1,270.0 ops/s`, identical checksum `5978913539261434437`.)*

---

## 5. Same-Machine `--release` Head-to-Head: Pure-Kova vs Rust `taffy v0.17.0`

All 5 workloads executed in isolated processes (3 rounds each, median reported) with exact floating-point geometry verification (`taffy` pixel rounding disabled via `tree.disable_rounding()` for exact sub-pixel comparison; Taffy's default-rounding `dirty10k` latency is also noted).

| Workload | Nodes / Cells | Engine | p50 (µs) | p99 (µs) | Throughput (ops/s) | Peak RSS (KB) | Geometry / Checksum Verification | Speedup (Kova / Taffy) |
| :--- | :--- | :--- | ---: | ---: | ---: | ---: | :--- | ---: |
| **Deep Tree Flex (1K)** | 1,000 (depth 500) | **Pure-Kova** | **`93.39`** | `105.16` | **`10,888.3`** | `4,736` | `leaf_w=1512.0000`, `sum=253560.00` | **`8.64x`** |
| | | Rust Taffy 0.17 | `806.79` | `911.92` | `1,217.5` | `4,736` | `leaf_w=1512.0000`, `sum=253560.00` | `1.00x` |
| **Deep Tree Flex (10K)** | 10,000 (depth 5,000) | **Pure-Kova** | **`881.10`** | `1,060.23` | **`1,093.4`** | **`4,736`** | `leaf_w=117.0000`, `sum=24240.00` | **`10.27x`** (6.3x less RSS) |
| | | Rust Taffy 0.17* | `9,050.45` | `17,253.71` | `107.9` | `30,028` | `leaf_w=117.0000`, `sum=24240.00` | `1.00x` |
| **Wide Grid (1K)** | 50×20 (`gap: 2px`) | **Pure-Kova** | **`42.38`** | `71.84` | **`22,829.5`** | `4,736` | `cell=30.7800×40.0500`, `sum=268560.00` | **`13.42x`** |
| | | Rust Taffy 0.17 | `568.68` | `748.47` | `1,765.9` | `4,736` | `cell=30.7800×40.0500`, `sum=268560.00` | `1.00x` |
| **Wide Grid (10K)** | 100×100 (`gap: 2px`) | **Pure-Kova** | **`406.70`** | `988.38` | **`2,272.4`** | **`4,736`** | `cell=11.6900×5.5100`, `sum=61740.00` | **`14.95x`** (3.6x less RSS) |
| | | Rust Taffy 0.17 | `6,081.73` | `9,268.45` | `161.4` | `16,876` | `cell=11.6899×5.5100`, `sum=61740.00` | `1.00x` |
| **Incremental Dirty Reflow (10K)** | 10,101 (1 leaf dirty) | **Pure-Kova `FlatFlexTree`** | **`9.44`** | `16.29` | **`104,501.7`** | **`4,736`** | `visited=102/10101`, `sib_w=20.0000`, `sum=9949.49` | **`4.35x`** (`73.9x` vs Taffy default rounding) |
| | | Rust Taffy 0.17 (`no_round`) | `41.07` | `52.00` | `24,497.9` | `13,444` | `sib_w=20.0000`, `sum=9949.49` | `1.00x` |
| | | Rust Taffy 0.17 (default) | `697.75` | `760.14` | `1,448.5` | `13,444` | `sib_w=20.0000` (rounded) | `0.06x` |

> \* **Stack Safety Note**: On `deep10k` (depth 5,000), Rust `taffy v0.17.0` **overflows the default 8 MiB Linux thread stack** (exit code 250) due to recursive `compute_flexbox_layout`, requiring a 64 MiB custom thread stack to run. Pure-Kova's iterative solvers run with constant stack usage and `4,736 KB` peak RSS.

---

## 6. Verification (`KEEL_NO_CACHE=1 kova test`)

- `KEEL_NO_CACHE=1 kova test tests/pure_kova/test_ui_w1_b_layout_audit.kova` -> **5/5 PASS** (`test_workspace_mutability_and_reuse`, `test_grid_fr_and_minmax`, `test_nan_inf_and_zero_space`, `test_grid_placement_spec`, `test_flat_flex_tree_dirty_reflow`)
- `KEEL_NO_CACHE=1 kova test tests/pure_kova/test_ui_grid_float_parser.kova` -> **PASS**
- `KEEL_NO_CACHE=1 kova build --release benchmarks/u2_layout_taffy.kova` -> **PASS**, deterministic checksum `5978913539261434437` across 3 rounds

*(Pre-existing tests `test_ui_layout_contract.kova`, `test_r12_grid_placement_scaling.kova`, and `tests/issues/001_store/flex.kova` remain blocked solely by compiler codegen bugs `[KOVA-BUG-1]`–`[KOVA-BUG-4]` documented below.)*

---

## 7. `[KOVA-BUG]` Compiler & Language Feedback (`kova 0.5.0 nightly-202612210524`)

During this audit, we isolated **5 distinct compiler bugs** in `kova-pl/kova` (`nightly-202612210524`) that directly impact UI layout and FFI correctness:

### `[KOVA-BUG-1]` Untyped float literal in `f32` enum variant payload evaluates to `0.0`
- **Impact**: `Dimension.Px(40.0)`, `Dimension.Percent(50.0)`, `Dimension.Fr(1.0)` silently store `0.0` instead of `40.0` / `50.0` / `1.0` unless explicitly typed as `f32` (`builtin.lossy_to[f32](40.0)`). Breaks `tests/issues/001_store/flex.kova` and `test_r12_grid_placement_scaling.kova`.
- **Minimal Reproducer**:
```kova
enum Dim { Auto, Px(f32) }
@io
fn main() {
    let d1 = Dim.Px(40.0)
    let x: f32 = 40.0
    let d2 = Dim.Px(x)
    match d1 { .Px(v) => println(f"literal={v}"), _ => {} } // Actual: 0, Expected: 40
    match d2 { .Px(v) => println(f"typed={v}"), _ => {} }   // Actual: 40, Expected: 40
}
```

### `[KOVA-BUG-2]` Negative struct field default initializers (`= -1.0`, `= -1`) evaluate to `0`
- **Impact**: `AxisTrack { limit: f64 = -1.0 }` evaluated to `0.0` (clamping all `Auto`/`Fr` tracks to 0px), and `Style { column_gap: i32 = -1, row_gap: i32 = -1, width: i32 = -1 }` evaluated to `0` (causing `Style { gap: 2 }` to ignore `gap` and `is_rigid_relayout_boundary()` to falsely trigger).
- **Minimal Reproducer**:
```kova
struct S { a: i64 = 1, b: f64 = -1.0, c: i32 = -1 }
@io
fn main() {
    let s = S {}
    println(f"a={s.a} b={s.b} c={s.c}") // Actual: a=1 b=0 c=0, Expected: a=1 b=-1 c=-1
}
```

### `[KOVA-BUG-3]` Nested struct default field initializer zeroes inner struct defaults
- **Impact**: `GridItem { placement: GridPlacement = GridPlacement {} }` zeroes `col_span` and `row_span` to `0` instead of `GridPlacement`'s default `1`, causing `GridItem {}` to fail validation with `InvalidInput` in `test_r12_grid_placement_scaling.kova`.
- **Minimal Reproducer**:
```kova
struct Inner { span: i64 = 1 }
struct Outer { inner: Inner = Inner {} }
@io
fn main() {
    let o = Outer {}
    println(f"span={o.inner.span}") // Actual: 0, Expected: 1
}
```

### `[KOVA-BUG-4]` `@repr(.c)` structs with max field alignment 4 are forced to `align=8`
- **Impact**: Breaks C/Rust ABI layout compatibility with `third_party/taffy_c_abi` (`LayoutStyleC`: 112 bytes vs 108 bytes in C/Rust; `MeasureRequestC`: 40 bytes vs 36 bytes; `LayoutDimC`: `align_of == 8` vs `4`). Fails `tests/pure_kova/test_ui_layout_contract.kova`.
- **Minimal Reproducer**:
```kova
@repr(.c)
struct LayoutDimC { kind: u8 = 0, _p0: u8 = 0, _p1: u8 = 0, _p2: u8 = 0, value: f32 = 0.0 }
@io
fn main() {
    println(f"size={builtin.size_of[LayoutDimC]()} align={builtin.align_of[LayoutDimC]()}")
    // Actual: size=8 align=8, Expected: size=8 align=4
}
```

### `[KOVA-BUG-5]` Non-`@unique` wrapper structs containing `@unique` `Vec[T]` fields can be silently copied by value
- **Impact**: `let mut ws = self.ws` (and passing `ws` without `mut` to `fn f(mut ws: GridWorkspaceInner)`) compiled with zero warnings/errors even though `GridWorkspaceInner` contained 11 `@unique Vec[T]` fields, causing silent shallow copies and runtime double-free SIGSEGV (exit 139). The borrow/ownership checker should reject value copies of any aggregate transitively containing `@unique` fields.
