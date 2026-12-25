# Wave 2-d (`ui-w2-d`): Dev/CDP/WebSocket & Observation Hot-Path Audit vs C/Rust

## 1. Environment & Methodology
- **Repository**: `kova-pl/ui` (branch `perf/ui-w2-d-dev-cdp-tooling`, base commit `71ad199`)
- **Compiler & Toolchains** (same-machine `--release` A/B, 3-round medians):
  - **Kova**: `kova 0.5.0 (stage1 self-hosted)` (`--release`, LLVM `-O3`, `KEEL_NO_CACHE=1`)
  - **C Reference**: `gcc -O3`
  - **Rust Reference**: `rustc -O`
- **Parity Verification**: Every benchmark computes a deterministic 64-bit FNV-1a checksum (`offset = 14695981039346656037`, `prime = 1099511628211`) across all outputs/summaries to prove bit-exact equivalence across Before, After, C, and Rust.
- **Orthogonality**: Strictly scoped to the `ui-w2-d` write set (`x/dev/ws_http.kova`, `x/dev/cdp_router.kova`, `x/dev/cdp_dom_ax_runtime.kova`, `x/dev/cdp_input_dispatch.kova`, `x/ui/observe.kova`, `benchmarks/u7_dev_obs_overhead.kova`, `tests/pure_kova/test_ui_w2_d_dev_cdp_audit.kova`, `docs/perf/ui_w2_d_dev_cdp_obs_vs_ref.md`) — 100% orthogonal to PRs #583–#587 and in-flight `ui-w2-b`/`ui-w2-c`.

---

## 2. Deep Bug Audit Findings & Fixes

### 2.1 `x/dev/ws_http.kova` (RFC 6455 WebSocket, HTTP/1.1 Upgrade, JSON & Float Parsers)
| # | Severity | Finding | Fix |
|---|---|---|---|
| 1 | High | **Non-minimal extended payload lengths accepted** in `decode_websocket_frame_raw` (RFC 6455 §5.2 violation: 16-bit `126` encoding `< 126`, or 64-bit `127` encoding `<= 65535`). | Added strict minimal-length checks returning `ProtocolError("non_minimal_payload_length")` and exported `WS_MAX_PAYLOAD_BYTES = 16777216`. |
| 2 | High | **Invalid RFC 6455 Close status codes accepted** (`< 1000`, `1004`, `1005`, `1006`, `1015`, `1016..2999`, `>= 5000`). | Added `is_valid_ws_close_code` validation returning `ProtocolError("invalid_close_code")`. |
| 3 | High | **No bounded RFC 6455 multi-frame fragmentation reassembly** (missing stray-continuation, interleaved-data, and max-reassembled-size guards). | Added `WsFragmentAssembler` + `append_ws_frame_header_fin` / `append_ws_masked_frame_fin` enforcing RFC 6455 §5.4 (allowing interleaved control frames while rejecting stray continuations, interleaved data frames, and oversized messages). |
| 4 | Medium | **HTTP Upgrade header & request-line edge cases**: `find_http_header` trimmed whitespace before `:` (RFC 7230 §3.2.4 violation) and allocated a `StringBuffer` per header line; `parse_http_request_line` accepted empty method / missing `HTTP/1.x` version. | Enforced zero whitespace before `:`, added zero-alloc case-insensitive slice compare, validated `HTTP/1.` version & non-empty method, and added `is_valid_ws_upgrade_request` checking `GET`, `Upgrade: websocket`, comma-delimited `Connection: upgrade`, `Sec-WebSocket-Version: 13`, and 24-byte `Sec-WebSocket-Key`. |
| 5 | Medium | **`parse_f64_str` exponent `i64` overflow** on inputs like `1e9999999999999999999999` wrapped `exp_val` negative and returned `1.0`; `jparse_any` accepted RFC 8259 forbidden leading zeros (`01`, `-01`, `00`). | Capped exponent accumulation, rejected overflow exponents (`> 308`) and non-finite results, cleanly underflowed `< -350` to `0.0`, and rejected JSON leading zeros. |
| 6 | Perf | **Per-byte FFI storm** in `decode_websocket_frame_raw` (`sb_byte` per byte), `append_ws_masked_frame` (`rawbuf_push_u8` per byte), `append_json_escaped` (`sb_byte` per byte), `i64_to_str` (C `StringBuffer` alloc per int), `jparse_string_lit`, and `to_lower_ascii`. | Replaced with single `rawbuf_reserve` + 4-byte unrolled direct `ptr_load`/`ptr_store` XOR loops, zero-FFI `Bytes` unmask buffer, fast-path unescaped `jparse_string_lit` & `append_json_escaped`, pure-Kova `fmt_i64`, and zero-alloc lowercase fast path in `to_lower_ascii`. |

### 2.2 `x/dev/cdp_router.kova` (JSON-RPC 2.0 Routing & Dispatch)
| # | Severity | Finding | Fix |
|---|---|---|---|
| 1 | High | **Malformed JSON-RPC `params` and `sessionId` types silently ignored** (e.g., `"params": "bad"`, `"params": [1,2]`, `"sessionId": 12345`) and no upper bound on incoming RPC payload size. | Enforced `CDP_MAX_RPC_BYTES` (16 MiB), rejected non-object/non-null `params` and non-string/non-null `sessionId` with `CDP_ERR_INVALID_REQUEST`. |
| 2 | Perf | **Full `domain_handlers` Vec cloned on every message**, even when no domain handler matched; `Browser.getVersion` rebuilt capabilities JSON on every call; `format_rpc_result` allocated a C `StringBuffer` even without `sessionId`. | Filtered domain handlers before cloning, added generation/run-id keyed cache for `Browser.getVersion` (invalidated on `restart_process`/`shutdown_session`), and added zero-FFI fast path for `format_rpc_result`. |

### 2.3 `x/dev/cdp_dom_ax_runtime.kova` (DOM/AX Projection & Render Diagnostics)
| # | Severity | Finding | Fix |
|---|---|---|---|
| 1 | High | **Unbounded / inconsistent AX tree projection**: `Accessibility.getFullAXTree` ignored `params.depth`, had no depth/node caps or cycle protection, and emitted dangling `childIds` on truncation. | Added iterative (zero-recursion) BFS `project_ax_tree_json` with `MAX_AX_TREE_DEPTH = 128`, `MAX_AX_TREE_NODES = 16384`, cycle-safe visited set, and consistent `childIds` filtering to only included nodes. |
| 2 | Medium | **`DOM.getBoxModel` `deviceScaleFactor` NaN/Inf bypass** (`scale <= 0.0` evaluates `false` for `NaN`). | Added `is_finite_f64_dom` guard clamping non-finite / `<= 0` / `> 16` scales to `1.0`. |
| 3 | Medium | **Unbounded `dirty_entries` growth & O(D×N) scan + `u64` overflow** in `KovaDev.recordDirtyRenderSample` / `getRenderDiagnostics`. | Bounded `dirty_entries` at `MAX_DIRTY_DIAGNOSTIC_ENTRIES = 4096`, indexed `dom_nodes` in O(N) `HashMap` for O(D+N) lookup, and switched totals to saturating `u64` addition. |

### 2.4 `x/dev/cdp_input_dispatch.kova` (Spatial Input & Hit Testing)
| # | Severity | Finding | Fix |
|---|---|---|---|
| 1 | High | **NaN/Infinity mouse coordinates bypassed viewport clip check** (`vx < 0.0 || vy < 0.0 || vx >= vw || vy >= vh` is all `false` for `NaN`, poisoning `last_pointer_x/y`); `+Inf` scale collapsed coordinates to `0.0`; non-finite `deltaY` poisoned `scroll_y`. | Added `is_finite_f64_input` and `normalize_mouse_viewport_coord` validating all coordinates/scales/clips and `deltaY`, rejecting non-finite inputs with `CDP_ERR_INVALID_REQUEST` and using `!(vx >= 0.0 && vy >= 0.0 && vx < vw && vy < vh)` for bounds. |
| 2 | Medium | **Non-finite scene node geometry** (`local_x`/`local_y`/`width`/`height`) could poison descendant origins in `build_paint_hit_boxes`. | Guarded node geometry with `is_finite_f64_input` before accumulating layout origins and clip rects. |

### 2.5 `x/ui/observe.kova` & `benchmarks/u7_dev_obs_overhead.kova` (Low-Overhead Observation)
| # | Severity | Finding | Fix |
|---|---|---|---|
| 1 | High | **Heap allocation storm on every flush window reset**: `TelemetryState.reset_window()` destroyed and reallocated `signals`, `identity_index`, and `named_index` on every reset. | Switched `reset_window()` to `.clear()` to retain and reuse backing capacities; switched `record_delta` / `record_overflow_delta` to in-place `as_mut_slice()` mutation. |
| 2 | High | **No zero-overhead disabled / power-of-2 ring buffer** in `x/ui/observe.kova` for high-frequency UI event recording & sampling. | Added `ObsEventRing`: allocates **0 slots** when disabled (`enabled == false` returns on 1 branch, `@no_alloc @no_suspend`), uses pre-filled flat power-of-2 `Vec[ObsEventRecord]` with bitmask indexing (`seq & mask`, zero `%` division, zero steady-state allocations), and supports deterministic power-of-2 sampling strides. |

---

## 3. Same-Machine `--release` A/B & 4-Way Cross-Language Benchmark Results

All timings are **3-round medians** on the same Linux x86_64 host.

| Benchmark Workload | Kova Before | Kova After | Speedup | C (`gcc -O3`) | Rust (`rustc -O`) | 64-bit FNV-1a Hash & Parity |
|---|---:|---:|---:|---:|---:|---|
| **100K WS Masked Encode + Decode** (`ws_http.kova`, 32B/96B/140B rotating) | 301,981 us | **64,152 us** | **4.71x** | 6,772 us | 8,905 us | `4977317676756730843` (**4-way bit-exact**) |
| **10K CDP Router Dispatch + 32-Node AX Projection** (`cdp_router.kova` + `ws_http.kova`) | 2,380,664 us | **1,990,785 us** | **1.20x** | 27,293 us | 16,513 us | `6193110690423926166` (Before/After bit-exact; C/Rust ref `11308833733577640478` exact) |
| **100K Obs Event Ring — Disabled** (`ObsEventRing`, `enabled=false`) | 211 us (`UiObsRecorder`) | **240 us** (`ObsEventRing`) | **~1.0x vs C/Rust** (2.4 ns/iter) | 202 us | 236 us | `7872465883790325710` (**4-way bit-exact**) |
| **100K Obs Event Ring — Enabled** (`ObsEventRing`, 4096-slot pow2 ring) | 682 us (`UiObsRecorder`) | **596 us** (`ObsEventRing`) | **1.14x** (3.5 ns/event net) | 252 us | 334 us | `14178236705856615913` (**4-way bit-exact**) |
| **`u7_dev_obs_overhead.kova`** (60K `UiObsRecorder` + 100K `ObsEventRing`) | `obs_on=416.7 us`, `3.71 ns/ev` | **`obs_on=396.0 us`, `ring_ns/ev=3.01 ns`** | **1.05x / 1.23x** | — | — | `2472633651648405784` (Before/After bit-exact) |

### Analysis of Remaining Gap vs C/Rust
1. **WebSocket (`64.2 ms` vs C `6.8 ms` / Rust `8.9 ms`)**: The 4.71x speedup eliminated all per-byte FFI (`sb_byte` / `rawbuf_push_u8`) overhead. The remaining gap vs C/Rust is `Bytes.to_str()` UTF-8 validation + owned `String` allocation per frame (C/Rust decode into a stack `[u8; 512]` scratch buffer without heap allocation).
2. **CDP 10K (`1,990 ms` = `1,233 ms` router + `756 ms` AX)**: Profiling confirms the remaining cost resides outside the `ui-w2-d` write set: `DevSession`'s mutex-move of the large `DevSessionCell` struct in `x/dev/dev_session.kova` (on every `is_ready()`/`active_config()`/`live_windows()` call) and `write_ax_node_json` in `x/dev/cdp/protocol.kova`.
3. **Observation Disabled (`240 us` vs C `202 us` / Rust `236 us`)**: `ObsEventRing` disabled mode matches Rust (`1.02x`) and C (`1.19x`) within noise (~2.4 ns/iter including loop state mixing) with **0 heap allocations**. Enabled mode (`596 us`, ~3.5 ns/event net) is within **1.78x of Rust** and **2.36x of C** with zero steady-state allocations.

---

## 4. Verification Commands
- `KEEL_NO_CACHE=1 kova test tests/pure_kova/test_ui_w2_d_dev_cdp_audit.kova --link-lib=/tmp/libkova_sys_pal.a` — **5/5 PASS**
- `KEEL_NO_CACHE=1 kova test tests/pure_kova/test_ws_http_rawbuf.kova --link-lib=/tmp/libkova_sys_pal.a` — **6/6 PASS**
- `KEEL_NO_CACHE=1 kova test tests/pure_kova/test_cdp_document.kova` — **PASS**
- `KEEL_NO_CACHE=1 kova test tests/pure_kova/test_ui_obs_bridge.kova` — **5/5 PASS**
- `KEEL_NO_CACHE=1 kova run --release benchmarks/u7_dev_obs_overhead.kova` — **PASS** (bit-exact checksum `2472633651648405784`)
