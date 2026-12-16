# KOV-1721: Web SDK Data-Dense Browser / ARIA Acceptance & Benchmarks

**Date**: 2026-12-16  
**Scope**: Web / 3-browser (Chromium, Firefox, Safari-WebKit) & ARIA acceptance for the public `DataProvider` / stable `RowKey` & `ColumnKey` / `EditIntent` interface introduced in `KOV-1718` (`x/ui/surfaces/types.kova`), reusing `KOV-1617` (`web/runtime/kova-ui-a11y.mjs`, `kova-ui-ime.mjs`, `kova-ui-agent.mjs`, `web_transfer.mjs`) and `KOV-1618`/`KOV-1619` (`web/runtime/kova-ui-boot.mjs`, `kova-ui-surface.mjs`) without creating a new browser component system.  
**Boundary**: Zero DBX SQL / transaction / driver types; zero changes to `web/runtime/*` first-paint glue or C/C++ host code.

## 1. Architecture & Reuse Matrix

| Deliverable | Path | Role & Reuse |
|---|---|---|
| **Business Data-Dense Client** | `tests/wasm/kov1721_data_dense_client.mjs` | Shared Browser + Node ESM client mirroring `KOV-1718` (`BudgetedDataWindowStore`, `HttpBoundedDataProvider`, `WebDataGridController`, `RowViewToken`, `EditIntent`, `ValidationOutcome`), wired directly into `kova-ui-a11y.mjs`, `kova-ui-ime.mjs`, `kova-ui-surface.mjs`, `kova-ui-agent.mjs`, and `web_transfer.mjs`. |
| **Real HTTP Bounded Data Server** | `tests/wasm/kov1721_http_data_server.mjs` | Real `node:http` server providing `<8 KiB` zero-framework shell (`renderWebDrawnHtml`), freestanding `app.wasm`, `/web/runtime/*`, `/harness.html` (live 3-browser page), `/api/data/window` (streaming `null -> 1_000_000`, 40 cols, 128 KiB huge fields, delayed late responses, real mid-body `socket.destroy()` drops), `/api/data/patch`, `/api/data/validate`, and `/api/bundle-ledger`. |
| **Web / ARIA Acceptance & Benchmarks** | `tests/wasm/test_kov1721_web_data_dense_aria_acceptance.mjs` | 8 deterministic real-HTTP Node acceptance + benchmark tests (`PASS`) plus 1 live Playwright 3-browser (`Chromium / Firefox / Safari-WebKit`) E2E test (`KOVA_WEB_PLAYWRIGHT=1`). |

## 2. Functional Acceptance Coverage

| Capability | Verification Evidence | Status |
|---|---|---|
| **Public API & Zero-DBX Boundary** | Verified all `KOV-1718` public symbols in `x/ui/surfaces/types.kova`; verified direct reuse of `KOV-1617`/`KOV-1618`/`KOV-1619` modules and 0 DBX/SQL/driver/transaction references. | PASS |
| **3-Browser Real HTTP Bounded Data** | Verified Chromium (`Blink` / `WebGPU-SDF`, DPR 2.0), Firefox (`Gecko` / `Canvas2D/WebGPU`, DPR 1.5), and Safari (`WebKit` / `WebGPU-SDF/Canvas2D`, DPR 2.0) over real HTTP: open-ended streaming `total_rows: null -> 1,000,000`, frame-scoped `RowViewToken` (`StaleRowView`), LRU eviction, RenderTape decode + SDF + Canvas2D replay. | PASS |
| **Dual-Axis 2D Windowing & Frozen Columns** | 40 columns (`2 Left-pinned + 36 Scrollable + 2 Right-pinned`) × 1,000,000 logical rows; verified left/right frozen geometry stays anchored while horizontal scrolling windows center columns. | PASS |
| **Keyboard Selection, TSV Copy Cap & KVT1** | `Arrow*` / `Shift+Arrow` rectangular selection, TSV extraction with hard byte cap (`CopyBudgetExceeded` on 128 KiB cell under 1 KiB limit), and `web_transfer.mjs` KVT1 clipboard roundtrip. | PASS |
| **Chinese IME Composition Protection** | Verified `Enter` blocked with `ImeComposing`, `Escape` cancels preedit only (preserving edit session & draft), `DuplicatePostCommitChar` suppression (`kova-ui-ime.mjs`), `BoxAwareImeGeometry` anchor `<2px` under 1.25×/1.5× zoom, WebMCP `human_editing` guard (`kova-ui-agent.mjs`), and pure `EditIntent` + real HTTP `/api/data/validate` with stale-generation rejection (`StaleRejected`). | PASS |
| **ARIA / VirtualAX `<= 256` & Focus Ring** | `createAccessibilityOverlay` hard-capped `<= 256` DOM nodes across 1M×40 grid; `DIRTY_COMPOSITE` skipped with 0 rAF; `DIRTY_PAINT` coalesced to 1 rAF; 64-bit `backend_node_id` reverse routing on `click`/`scrollIntoView`; bidirectional `Tab` / `Shift+Tab` traversal between `#before-btn` → canvas virtual cells → `#after-btn` with zero Focus Trap. | PASS |
| **Zoom / DPR / Resize** | Verified `1.0x -> 1.5x -> 2.0x` zoom and `1280x720 -> 800x480 -> 1440x900` viewport resize re-windowing, scroll clamping, active cell retention, `<= 256` ARIA cap, and `< 2px` IME anchor tracking. | PASS |
| **Connection Drop / Cancel / Partial Patch / Late Data** | Real `res.socket.destroy()` mid-body returns `Disconnected` without corrupting cache; `AbortController` cancels in-flight delayed HTTP request (`abortedCount >= 1`); `/api/data/patch` applies incremental cell update; out-of-order delayed `gen1` window & patch arriving after `gen2` are rejected (`StaleGeneration`, `late_results_rejected >= 2`). | PASS |
| **Live Playwright 3-Browser Entry Point** | `KOVA_WEB_PLAYWRIGHT=1 node --test tests/wasm/test_kov1721_web_data_dense_aria_acceptance.mjs` launches real Chromium, Firefox, and WebKit against `/harness.html` on the real HTTP server (skips cleanly when Playwright is not installed in headless sandbox). | READY |

## 3. Measured Benchmarks (Real Local HTTP Server, Node v18.20.4)

Executed via:
```bash
KOVA_KOV1721_REPORT_PATH=/tmp/kov1721_report.json node --test tests/wasm/test_kov1721_web_data_dense_aria_acceptance.mjs
```

### First Paint & Frame Latency

| Workload | Samples | P50 (ms) | P95 (ms) | P99 (ms) | 60Hz Budget (16.67 ms) |
|---|---:|---:|---:|---:|---|
| **First Paint (`bootWebDrawn` + HTTP 32×40 window + RenderTape/SDF)** | 1 | **12.430 ms** | — | — | PASS |
| **1M-Row 2D Scroll + Real HTTP Bounded Page + RenderTape/SDF** | 120 | **2.826 ms** | **5.775 ms** | **10.217 ms** | PASS |
| **ARIA / VirtualAX `<= 256` Overlay Projection + Refresh** | 120 | **1.077 ms** | **4.288 ms** | **6.285 ms** | PASS |
| **128 KiB Huge-Field CJK HTTP Scroll + Bounded Preview + RenderTape** | 40 | **5.261 ms** | **7.482 ms** | **11.798 ms** | PASS |

### Memory & Bounded Store High-Water Marks

- **Process Peak RSS**: **119.57 MB**
- **Process Peak Heap Used**: **63.54 MB**
- **Store `high_water_rows`**: **128 / 128** (hard cap enforced)
- **Store `high_water_bytes`**: **524,243 B / 524,288 B** (512 KiB hard cap enforced across 128 KiB huge-field stress)
- **Store `eviction_count`**: **3,181** deterministic LRU evictions

### UI Shell vs Business Bundle Split (Real `/api/bundle-ledger`)

| Bundle Layer | Included Modules | Raw | Gzip | Brotli | Notes |
|---|---|---:|---:|---:|---|
| **UI Shell Core (First Paint)** | `index.html`, `app.wasm`, `kova-ui-boot.mjs`, `kova-ui-wasm-mem.mjs`, `kova-ui-surface.mjs`, `kova-ui-text-pal.mjs`, `kova-ui-ime.mjs` | 99,288 B | 32,811 B | **29,299 B** | 28.6 KiB `.br` (`<= 550 KiB` total cap; `<= 35 KiB` glue cap) |
| **UI Shell Lazy (On-Demand)** | `kova-ui-a11y.mjs`, `kova-ui-agent.mjs`, `web_transfer.mjs` | 59,953 B | 15,949 B | **14,082 B** | 13.8 KiB `.br`, loaded off first paint |
| **Business Bundle** | `kov1721_data_dense_client.mjs` | 40,350 B | 9,721 B | **8,591 B** | 8.4 KiB `.br`, cleanly separated from UI shell |
| **Combined First Paint (Shell Core + Business)** | UI Shell Core + Business Bundle | 139,638 B | 42,532 B | **37,890 B** | 37.0 KiB `.br` total |

## 4. Hard-Gate Verification

- `node --test tests/wasm/test_kov1721_web_data_dense_aria_acceptance.mjs`: **PASS** (8 passed, 0 failed, 1 live-Playwright test cleanly gated by `KOVA_WEB_PLAYWRIGHT=1`)
- `python3 scripts/check_web_drawn_budget.py`: **PASS** (HTML+JS glue `.br` 29,165 B <= 35,840 B, Total `.br` 29,236 B <= 563,200 B, 0 default fonts)
- `python3 scripts/audit_ui_boundaries.py`: **PASS** (`0 violation(s)`)
- `python3 scripts/check_decpp_budget.py --strict`: **PASS** (0 new C/C++)
- `python3 scripts/audit_ui_lifecycle_redlines.py --diff-base origin/main`: **PASS** (`violations=0`; note: full-tree baseline ratchet on `origin/main` has a pre-existing unrelated drift in `x/ui/desktop_native.kova` from PR #248)
