# `KOV-1388` Audit Report: `src/obs` -> `std.obs` Closure & `src/runtime` / Portable-vs-Host Ledger

- **Issue**: `KOV-1388` (`[kova-ui] 替换 C++ src/obs 为 std.obs、冻结便携层 C++ 增长并渐进迁移 UI 核心至纯 Kova`)
- **Baseline**: `kova-pl/ui` `main @ f73657f72d` (`P-KOV-166` De-C++ Wave 2 M4)

## 1. Executive Summary & LOC Progression

| Directory / Layer | Original `KOV-1388` Baseline | Current State (Post-PR) | Budget Cap (`scripts/decpp_budget.json`) | Disposition |
| :--- | ---: | ---: | ---: | :--- |
| `src/obs` | 469 LOC | **0 LOC** | `src_obs_max: 0` | Removed; replaced by `std.obs` + `x/infra/headless/obs_bridge.kova` |
| `include/kova/obs` | — | **0 LOC** | `include_kova_obs_max: 0` | Locked at 0 LOC in `check_decpp_budget.py --strict` |
| `src/ui` | 16,600 LOC | **0 LOC** | `src_ui_max: 0` | Migrated 100% to Pure Kova `x/ui/**` |
| `include/kova/ui` | — | **0 LOC** | `include_kova_ui_max: 0` | Locked at 0 LOC |
| `src/dev` | 2,200 LOC | **0 LOC** | — | Migrated 100% to Pure Kova `x/dev/**` |
| `src/view_backend` | 6,200 LOC | **0 LOC** | — | Migrated 100% to Pure Kova `x/view_backend/**` |
| `src/runtime` | 23,050 LOC | **69 LOC** | `src_runtime_max: 69` | Minimal frozen Ed25519 + KView VM TLS/float shim (`rt_ed25519.c`) |
| `include/kova` (all) | — | **787 LOC** (down from 827) | `include_kova_max: 787` (tightened from 900) | `-40 LOC` dead duplicate shims (`sdk_process.h`, `sdk_types.h`) removed |
| `src/pal` | — | **2,720 LOC** | `src_pal_max: 2720` | Stateless OS raster/shaping/sys PAL (`NEVER` rewrite CoreText/CG/Pango+Cairo/D2D/DWrite/ImageIO/libwebp) |
| `src/ui_host` | 14,400 LOC | **2,449 LOC** | `src_ui_host_max: 2670` | Thin 5-OS host shells (`NEVER` rewrite Cocoa/UIKit/GTK4/Win32/Android JNI) |
| **Total `src/` C/C++/ObjC++** | **~108,000 LOC** | **5,238 LOC** | `src_native_total_max: 5800` | Well below the original ~15K LOC convergence target |

## 2. `src/obs` -> `std.obs` Replacement & Gate Enforcement

1. **Zero residual C++ `src/obs`**: Repository-wide audit confirmed zero files under `src/obs/` or `include/kova/obs/` and zero references to legacy observability symbols in `src/`, `include/`, `tests/`, `CMakeLists.txt`, or `x/`.
2. **Permanent 0-LOC ratchet**: Added `src_obs_max: 0` and `include_kova_obs_max: 0` to `scripts/decpp_budget.json` and directory/file enforcement to `scripts/check_decpp_budget.py`, verified by negative tests in `tests/pure_kova/test_std_obs_bridge.kova`.
3. **Pure-Kova `std.obs` bridge**: Added `x/infra/headless/obs_bridge.kova` (with `tests/pure_kova/test_std_obs_bridge.kova`), routing structured headless UI render diagnostics (`Logger`, `LogLevel`, `LogFields`) and W3C `traceparent` parsing/formatting directly through `std.obs` and `std.obs.trace` without introducing any C/C++ code or layer-boundary violations (`scripts/check_ui_layer_boundaries.py`: 0 violations).

## 3. `src/runtime` & `include/kova/runtime` Duplication Audit vs `kova-pl/kova/runtime/native/`

### Current SDK compatibility evidence

The pinned SDK compiler has SHA-256 `79d3df1b66f4293e012687669249c5650ffdc72eaca8ad90edb863fdd6e70906`; its matching source is `31a509e26ae7907953bf3cd682dd403cb19461b5`. CI separately builds compiler source `7bd851c4a2bd0f07dbc85e51bab428c25f5fad88`. Inspection of each revision gives the following evidence, not a blanket compatibility guarantee:

- Both revisions declare `keel_coro_yield`, `keel_str_value_try_copy`, `keel_rt_host_write`, `keel_rt_audit_live_bytes`, `keel_rt_audit_live_handles`, and `keel_rt_audit_alloc_total`, and implement `keel_bench_thread_native_calls`. The pinned SDK exports all of these. UI FFI calls and test counters must retain those names for that SDK.
- Both parsers recognize the `keel_typed_alloc_raw` compiler builtin used by stage1 conformance tests. This is a compiler builtin, not a runtime archive symbol.
- Both source revisions install `libkeel_rt.a` and `libkeel_crypto_rt.a`, build `libkova_rt_core.a`, and contain `include/keel/runtime/rt_types.h` under the runtime ABI tree. The pinned SDK contains those files. The UI's alternate archive and header lookup paths do not by themselves establish compatibility with other SDKs.
- The CI compiler configuration uses `KEEL_BOOTSTRAP_FROM_SEED`, `KEEL_PREBUILT_STAGE1_COMPILER`, `KEEL_CACHE_STAGE1_OBJECTS`, and `KEEL_SHARED_LLVM_BRIDGE`; all four are defined in both source revisions.
- Both compiler revisions emit `keel.analysis.v1`. UI analysis consumers also accept `kova.analysis.v1`, but sharing a version suffix does not prove payload compatibility. UI produces `kova.view_hir.v1`; the simulator accepts `keel.view_hir.v1` as well, but neither inspected compiler revision establishes the layout of that legacy ViewHIR format. Its acceptance is unverified compatibility, not evidence that the formats are interchangeable.

### 3.1 `src/runtime/rt_ed25519.c` (69 LOC — Only Remaining File in `src/runtime/`)

An earlier version of this audit described a weak trap fallback for standalone
tests. That fallback is no longer present in the UI sources or tests. The pinned
SDK supplies its own strong trap implementation; this historical fallback is
not a current UI runtime requirement.

| Symbol Group | Lines | Callers in `kova-pl/ui` | Overlap with `kova/runtime/native/` | Action / Disposition |
| :--- | :---: | :--- | :--- | :--- |
| `kova_rt_leaf_scratch_ptr`, `kova_rt_tls_frame_push`, `kova_rt_tls_frame_pop` | 5 | `x/runtime/kview_vm.kova` (lines 23–25, 182, 504, 510, 1667, 1721, 1840, 1878, 2321, 2467) | None (`kova/runtime/native` does not expose KView VM `_Thread_local` frame stacks) | **Keep**: required for zero-heap-alloc KView VM execution. |
| `kova_rt_f32_math_op`, `kova_rt_f64_math_op` | 16 | `x/runtime/kview_vm.kova` (lines 26–27, 851, 863) | None (KView bytecode bit-level IEEE-754 ALU) | **Keep**: minimal 16-LOC bitcast ALU until Pure-Kova float-bit intrinsics replace FFI. |
| `kova_ed25519_public_key_from_seed`, `kova_ed25519_sign`, `ed25519_point_reject_small_order`, `kova_ed25519_verify_parts`, `kova_ed25519_verify` | 34 | `x/runtime/view_sandbox.kova` (line 49, 188), `tests/test_ed25519_sandbox.cpp` | **Verified non-duplicate**: `kova-pl/kova/runtime/native/rt_crypto_provider.h` provides ChaCha20-Poly1305, AES-256-GCM, SHA-512, X25519, and P-256, but **does not provide Ed25519** | **Keep**: backed by SHA-256-frozen `third_party/monocypher/`. Future deduplication is gated on upstream `std.crypto.ed25519`. |

### 3.2 `include/kova/runtime/` Headers (136 LOC -> 96 LOC, `-40 LOC` Removed)

| Header | LOC | References | Disposition |
| :--- | ---: | :---: | :--- |
| `include/kova/runtime/rt_ed25519.h` | 17 | 3 (`src/runtime/rt_ed25519.c`, `rt_view_sandbox.h`, `tests/test_ed25519_sandbox.cpp`) | **Keep** (active C11 ABI) |
| `include/kova/runtime/rt_view_sandbox.h` | 25 | 5 (`rt_kview_vm.h`, `x/runtime/view_sandbox.kova`, `tests/test_ed25519_sandbox.cpp`) | **Keep** (active C11 ABI) |
| `include/kova/runtime/rt_kview_vm.h` | 54 | 2 (`x/runtime/kview_vm.kova`) | **Keep** (active C11 ABI) |
| `include/kova/runtime/sdk_process.h` | 19 | **0** | **Removed (`-19 LOC`)**: dead compatibility wrapper for process execution, superseded by `src/pal/sys_pal.c` and external Kova SDK |
| `include/kova/runtime/sdk_types.h` | 21 | **0** | **Removed (`-21 LOC`)**: dead string type compatibility shim from before the external SDK |

### 3.3 Follow-Up Deduplication Note: `src/pal/sys_pal.c` (421 LOC)

`src/pal/sys_pal.c` contains thin cross-platform OS wrappers (file I/O, loopback TCP sockets, process capture, monotonic clock, TTY raw mode, PNG encoding) exported as `kova_pal_*` C11 symbols for `kova_pal_sys` and Pure-Kova CLI/dev-host tests. Several primitives (filesystem, monotonic clock, process spawn) conceptually overlap with `kova/runtime/native/kova_pal_{fs,io,net}.c`, but remain distinct because `kova_pal_sys` is linked as an independent C11 archive without requiring internal runtime headers. Any future consolidation should happen via a dedicated `std.fs`/`std.net`/`std.process` migration PR after confirming all `kova_ui` CLI and `desktop-sdk` targets pass without `kova_pal_sys`.

## 4. Portable Layer vs. Platform Host Layer Split Ledger

| Layer | Paths | Language | Native Rewrite Policy |
| :--- | :--- | :--- | :--- |
| **Portable UI Core & Tooling** | `x/ui/**`, `x/infra/**`, `x/view_backend/**`, `x/dev/**`, `x/tooling/**`, `x/app/**`, `x/runtime/**` | 100% Pure Kova | All new portable UI features land exclusively in `.kova` with headless deterministic tests; `src/ui`, `include/kova/ui`, `src/obs`, `include/kova/obs` locked at 0 LOC. |
| **Stateless Platform PAL (`NEVER` Rewrite)** | `src/pal/render_pal*.{cpp,mm}`, `src/pal/text_pal_*.{cpp,mm}`, `src/pal/sys_pal.c` | C / C++ / ObjC++ (2,720 LOC) | Wraps OS-native `CoreText`, `CoreGraphics`, `Pango+Cairo`, `Direct2D`, `DirectWrite`, `ImageIO`, `libwebp`. |
| **5-OS Native Host Shells (`NEVER` Rewrite)** | `src/ui_host/{macos,ios,win32,gtk4,android,gpui}/*`, `src/ui_host/desktop_host_c_abi.cpp` | C++ / ObjC++ (2,449 LOC) | Wraps OS-native `Cocoa`, `UIKit`, `GTK 4`, `Win32`, `Android JNI`, and native accessibility bridges. |
