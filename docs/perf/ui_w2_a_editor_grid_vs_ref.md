# Wave 2-a (`ui-w2-a`): Workbench Code Editor, DataGrid v2 & TreeView Bug Audit and Cross-Language `--release` Benchmarks

## 1. Environment & Measurement Protocol

- **Host**: Linux x86_64 (`6.12.105+`), 2 vCPU, 7.8 GiB RAM
- **Kova Toolchain**: `kova 0.5.0 (stage1 self-hosted)` (`kova-v0.0.0-nightly.202612210524-linux-x86_64`), built with `KOVA_NO_CACHE=1 kova build --release`
- **Reference Toolchains**: `gcc -O3 -march=native` (C), `rustc -O` (Rust)
- **Protocol**: 3 independent process rounds per binary, reporting cross-round medians (`us`), Peak RSS via `wait4(RUSAGE_CHILDREN)` (`ru_maxrss`), and 64-bit FNV-1a checksums verifying bit-exact output parity across Kova Before, Kova After, C, and Rust.

---

## 2. Deep Bug Audit & Fixes

| ID | File | Severity | Root Cause | Fix |
|----|------|----------|------------|-----|
| **E1** | `x/ui/workbench/editor_state.kova` | High | `decode_scalar_at` did not validate UTF-8 continuation bytes `(b & 0xC0) == 0x80`, overlong encodings, UTF-16 surrogates (`0xD800..=0xDFFF`), or `> 0x10FFFF`, allowing malformed bytes to swallow following valid ASCII/LF bytes. | Enforced strict RFC 3629 UTF-8 validation in `decode_scalar_at`, advancing 1 byte with `U+FFFD` on any invalid lead/continuation byte. |
| **E2** | `x/ui/workbench/editor_state.kova` | High | `line_range_at` and `paragraph_range_at` backed up by `cur - 1` at EOF (`cur == n`), landing mid-character when the final character is multi-byte UTF-8 (CJK/Emoji). | Replaced `cur - 1` with `previous_scalar_boundary(text, cur)`. |
| **E3** | `x/ui/workbench/editor_state.kova` | High | `hit_test_mono_line_byte` and `PointerSelectionState` did not guard against `NaN`/`Inf` coordinates or `dpi_scale`: `NaN < thresh` evaluated to `false`, falsely triggering drag selection or returning `Some(n)`. | Added `is_finite_f32` guards rejecting non-finite coordinates and sanitizing `cell_w_px` / `dpi_scale`. |
| **E4** | `x/ui/workbench/editor_state.kova` | Critical | `splice_utf8_range` copied the entire document byte-by-byte (`O(K * N)` / `O(N^2)` reflow on 100K-line files, ~25.4 ms/edit), `normalize_inserted_text` allocated even when no `\r` existed, and there was no PieceTable, O(log P) line index, bounded Undo/Redo, or fold mapper. | Replaced byte-loop splice with `Buf` slice copy; added zero-alloc fast path in `normalize_inserted_text`; added `PieceTableDocument` (O(log P) byte & LF prefix index, UTF-8 boundary snapping, piece coalescing, bounded `max_undo_entries` + `max_undo_bytes` Undo/Redo) and bounds-safe O(log F) `FoldMap`. |
| **C1** | `x/ui/workbench/code_editor.kova` | Medium | `CodeEditor` & `CodeEditorMonoSurface` passed unclamped `first_line`/`line_count`/`line_height`/`gutter_width` and multiplied `total_rows * ch` in `u32` before lossy cast to `i32` (risking wraparound to negative height). | Added `clamp_editor_window` and saturating `compute_mono_surface_height` (`[0, i32::MAX]`); guarded negative `line.index`, `line_height`, and `gutter_width`. |
| **T1** | `x/ui/workbench/data_table.kova` | Medium | `VirtualDataTable` passed unclamped `first_row`/`row_count`, allowed non-positive `row_height`/`header_height`, and omitted `index >= 0` check before `item.cells.at(index)`. | Added `clamp_table_row_window`, `sanitize_table_scroll_offset` (NaN/Inf/range guard), and explicit `index >= 0` / positive height guards. |
| **G1** | `x/ui/kit/data_grid_v2.kova` | High | `row_matches_filters` called `to_lower(spec.query)` and `to_lower(val)` on every row (200K+ heap allocations per 100K-row filter pass). `compute_view_row_indices` called `store.read_cell_direct` inside `compare_rows` (`O(N log N)` HashMap lookups) and copied `scratch -> out` every merge pass. | Pre-lowercased filter needles once + zero-allocation `contains_ignore_ascii_case`; Schwartzian dense key extraction (`O(N)` store reads) + 8-byte big-endian `u64` prefix keys + insertion-sort base runs (`RUN = 16`) + ping-pong merge sort. |
| **G2** | `x/ui/kit/data_grid_v2.kova` | High | `scroll_to_f64`, `compute_visible_window`, `begin_column_resize`, and `update_column_resize` did not reject `NaN`/`Inf` scroll or pointer inputs; `compute_view_row_indices` did not filter OOB candidate rows (`< 0` or `>= total_logical_rows`). | Added explicit `is_finite_f32`/`is_finite_f64` sanitization and OOB candidate filtering. |
| **V1** | `x/ui/kit/tree_view.kova` | Critical | Compile-time type error at line 806 (`parent_depth + 1` on `HashMap.get` slice `[]i32` instead of `parent_depth[0] + 1`). | Fixed to `parent_depth[0] + 1`. |
| **V2** | `x/ui/kit/tree_view.kova` | High | `collapse_node` ran nested `subtree_end_index` + linear `stash_pending_lazy_drop` (`O(N^2)`–`O(N^3)`) and redundantly re-scanned `visible_nodes` via `self.tree.collapse`; `provide_children` & `collapse_node` did not keep `drag.target_index` in sync and `provide_children` always allocated 3 `HashMap`s; `sync_scene` & `clear_selection` dropped/reallocated `Vec`/`HashMap` every frame; `build_a11y_registry` called `sibling_position_and_size` per visible row (`O(V * N)`). | Collapsed unloaded-folder stashing into a single linear pass and direct splice; added zero-HashMap fast path for sequential direct children + `drag.target_index` shift on expand/collapse; reused capacities in `sync_scene`/`clear_selection`; added zero-HashMap depth-stack active-block cache in `build_a11y_registry` (`O(N)` total instead of `O(V * N)` with exact `sibling_position_and_size` parity). |
| **U0** | `x/ui/kit/data_grid_v2.kova`, `x/ui/kit/tree_view.kova`, `x/ui/kit/v2_components.kova` | Blocker | Under Kova nightly `v0.0.0-nightly.202612242142`, struct literals via the `x.ui.layout.layout_contract.LayoutBoxC` type alias failed (`[E0201] unknown struct LayoutBoxC`) and `LayoutDisplay.Block.code()` collided with `std.mem.Block` (`[E0201] no associated function code on type std.mem.Block`). (Note: `SurfaceRect` export from `x/ui/ui.kova` was already landed on `main` in `#580`.) | Imported concrete `LayoutBoxC`/`LayoutSnapshot` from `x.infra.layout.contract` and bound `let block = LayoutDisplay.Block; block.code()` before calling `.code()`. |

---

## 3. Cross-Language Same-Machine `--release` A/B Benchmarks

### 3.1 100K-Line Editor — Direct Before/After Parity (100 Random Edits + 200 Line Queries)

Dataset: 100,000 lines (~2.60 MB), deterministic LCG PRNG (`0x517cc1b727220a95`), alternating random inserts (`"/*edit*/\n"`) and 12-byte deletes followed by 200 random `line_byte_range` + first-byte lookups.

| Implementation | 100 Edits (us) | 200 Line Queries (us) | Edit Speedup vs Before | Query Speedup vs Before | Final Bytes | 64-bit FNV-1a Hash |
|----------------|---------------:|----------------------:|-----------------------:|------------------------:|------------:|--------------------|
| **Kova Before** (`TextEditSession` flat `String`) | 2,541,830 | 518,469 | 1.0x | 1.0x | 2,599,850 | `2832235867955554698` |
| **Kova After** (`PieceTableDocument`) | **571** | **32** | **4,451x** | **16,202x** | 2,599,850 | `2832235867955554698` |
| **C (`gcc -O3`)** (`PieceTable`) | 72 | 32 | 35,303x | 16,202x | 2,599,850 | `2832235867955554698` |
| **Rust (`rustc -O`)** (`PieceTable`) | 66 | 26 | 38,513x | 19,941x | 2,599,850 | `2832235867955554698` |

> **Result**: 4-way bit-exact hash match (`2832235867955554698`). Kova After `line_byte_range` matches `gcc -O3` (`32 us` == `32 us`).

### 3.2 100K-Line Editor — High-Scale Stress (2,000 Random Edits + 20,000 Line Queries)

| Implementation | 2,000 Edits (us) | 20,000 Line Queries (us) | Final Bytes | 64-bit FNV-1a Hash |
|----------------|-----------------:|-------------------------:|------------:|--------------------|
| **Kova After** (`PieceTableDocument`) | 177,565 | 7,357 | 2,597,000 | `13186458451462021536` |
| **C (`gcc -O3`)** (`PieceTable`) | 7,263 | 2,583 | 2,597,000 | `13186458451462021536` |
| **Rust (`rustc -O`)** (`PieceTable`) | 8,567 | 3,527 | 2,597,000 | `13186458451462021536` |

> **Analysis**: 3-way bit-exact hash match (`13186458451462021536`). Random line queries run in `0.37 us/query` (2.1x of Rust). The remaining gap on 2,000 edits (~20x vs Rust) is driven by element-by-element `Vec[PieceSpan]` copy loops in Kova vs `memcpy` of POD slices in C/Rust; upgrading to a chunked B-Tree / piece-tree in Wave 3 will reduce edit cost from `O(P)` to `O(log P)`.

### 3.3 100K-Row Virtual DataGrid v2 (Filter + 2-Column Composite Sort + 1,000 Viewport Slices)

Dataset: 100,000 rows × 4 columns; case-insensitive substring filter `"AL"` (50,004 matched rows); 2-column composite stable sort (`Prio Asc`, `Metric Desc`, row-index tiebreak); 1,000 virtual scroll viewport window computations.

| Implementation | Filter + Sort (us) | 1,000 Scroll Slices (us) | Filter+Sort Speedup | Peak RSS (KB) | 64-bit FNV-1a Hash |
|----------------|-------------------:|-------------------------:|--------------------:|--------------:|--------------------|
| **Kova Before** (`KitDataGridV2`) | 476,106 | 1,935 | 1.00x | 563,040 | `15493922348836414515` |
| **Kova After** (`KitDataGridV2`) | **117,829** | **849** | **4.04x** | **498,716** | `15493922348836414515` |
| **C (`gcc -O3`)** (`qsort` + direct array) | 14,076 | 26 | 33.8x | 5,892 | `15493922348836414515` |
| **Rust (`rustc -O`)** (`slice::sort_by`) | 14,857 | 27 | 32.0x | 9,764 | `15493922348836414515` |

> **Result**: 4-way bit-exact hash match (`15493922348836414515`). Pre-lowercased zero-alloc filtering + Schwartzian key extraction + 8-byte `u64` prefix keys delivered **4.04x** speedup on filter+sort, **2.28x** speedup on viewport slicing, and **64.3 MB** lower Peak RSS. (Note: Kova's `KitDataGridV2` reads through the generation-fenced LRU `DataWindowStore` `HashMap` + `VariableVirtualList`, whereas the C/Rust references index flat contiguous arrays directly.)

### 3.4 20K-Node Virtual TreeView (100 Lazy Expands + 50 Collapses + 20 Viewport A11y Passes)

| Implementation | Expand + Collapse (us) | 20 Viewport A11y Builds (us) | A11y Speedup | 64-bit FNV-1a Hash |
|----------------|-----------------------:|-----------------------------:|-------------:|--------------------|
| **Kova Before** (`KitTreeView`) | 192,295 | 78,793 | 1.00x | `4883416664363652022` |
| **Kova After** (`KitTreeView`) | **169,744** | **2,210** | **35.65x** | `4883416664363652022` |
| **C (`gcc -O3`)** (POD `memmove`) | 1,536 | < 1 | — | — |
| **Rust (`rustc -O`)** (`Vec::splice`) | 946 | < 1 | — | — |

> **Result**: Bit-exact Kova Before/After hash match (`4883416664363652022`). Caching active sibling blocks via a depth stack in `build_a11y_registry` eliminated the `O(V * N)` quadratic scan, cutting 20 A11y passes from `78.8 ms` to `2.21 ms` (**35.65x faster**, ~0.11 ms/frame).

---

## 4. Verification (`KOVA_NO_CACHE=1 kova test`)

All targeted regression and existing pure-Kova test suites pass:
- `KOVA_NO_CACHE=1 kova test tests/pure_kova/test_ui_w2_a_workbench_audit.kova` — **6/6 PASS** (new Wave 2-a suite)
- `KOVA_NO_CACHE=1 kova test tests/pure_kova/test_ui_r18_editor_navigation.kova` — **6/6 PASS**
- `KOVA_NO_CACHE=1 kova test tests/pure_kova/test_r8_data_grid_rows.kova` — **ALL PASS**
- `KOVA_NO_CACHE=1 kova test tests/pure_kova/test_sum_tree_storage.kova` — **PASS**

---

## 5. `[KOVA-BUG]` Compiler / Lowering Finding

### `[KOVA-BUG-1]` CBPIR-to-LLVM Lowering Failure on `Bytes.extend_from_slice(...) catch { break }` inside `while` loop

- **Toolchain**: `kova 0.5.0 (stage1 self-hosted)` (`kova-v0.0.0-nightly.202612210524-linux-x86_64`)
- **Command**: `KOVA_NO_CACHE=1 kova build --release /tmp/repro_kova_bug_w2a.kova -o /tmp/repro_kova_bug_w2a`
- **Diagnostic**:
  ```text
  kova: error: lower CBPIR to LLVM IR (bridge status 4): cbpir: propagate op (63) on non-struct LLVM value (ptr) in <main_fn>
  ```
- **Minimal Repro**:
  ```kova
  package main

  import std.bytes.{Bytes}

  pub fn main() -> void {
      let mut b = Bytes.try_with_capacity(64) catch { return }
      let s = "hello\n"
      let mut i: i64 = 0
      while i < 2 {
          b.extend_from_slice(s.as_bytes()) catch { break }
          i += 1
      }
  }
  ```
- **Workaround**: Use `std.fmt.Buf` (`buf.push_str(...)` + `buf.finish()`) instead of `Bytes.extend_from_slice(...) catch { break }`.
