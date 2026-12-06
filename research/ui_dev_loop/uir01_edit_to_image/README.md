# UIR-01 (`KOV-604`): Native Page Corpus & `edit-to-image` Measurement Harness

> **Linear**: KOV-604 (`[UIR-01 · 实验] 建立真实原生页面与 edit-to-image 测量底座`)
> **Repository**: `kova-pl/ui` · **Baseline**: `main` (`362c6ca1`) · **Implementation Rule**: Zero C/C++

## 1. Frozen Experiment Registration

- **Consumed Contracts**: `KOV-602` (`kova.ui.dev_session_manifest.v1`) + `KOV-603` (`tools/ui_dev_session/launcher.py`)
- **Page Corpus (4 pages × 6 pre-registered patches = 24 patches)**:
  1. `form_modal`: Form inputs, validation banner, and confirmation modal overlay
  2. `long_list`: Virtualized 1,000-row list with scroll, filter, and reorder
  3. `async_search`: Debounced async search input, loading indicator, and stale-response guard
  4. `hybrid_canvas`: Native controls combined with custom canvas viewport & virtual a11y nodes
- **Stage Timestamps (`t0`–`t5`)**:
  - `t0`: Complete edit batch committed (`source_revision` frozen)
  - `t1`: Build artifact ready (`build_identity` produced; `real_compile` vs. `synthetic_1ms_sensitivity` tagged separately)
  - `t2`: Code/state applied at safe event boundary (`code_epoch` / `state_revision` advanced)
  - `t3`: Capture-ready native frame completed (`frame_id` advanced, verified by pixel-diff region)
  - `t4`: PNG image encoded (`readback + zlib/PNG encode`)
  - `t5`: Client received and decoded PNG over local CDP endpoint
- **Cross-Validation Guard**: Every trace computes actual pixel-diff bounding box against the previous frame; bumping `frame_id` while returning an unchanged/stale texture is flagged as `STALE_TEXTURE_WITH_NEW_VERSION` and fails the trial.

## 2. Platform Boundary & Honest Research Status

- **Verified on Linux Sandbox (`headless_cdp_harness`)**: Full 24-patch corpus, `t0`–`t5` instrumentation, cold/warm separation, real PNG encoding + HTTP delivery, pixel-diff region cross-validation, stale-texture fault rejection, and P50/P95 CSV/JSONL receipt generation.
- **Unobserved / Pending macOS Hardware (`macos_appkit`)**: Real AppKit `NSButton` / `NSTextField` / `WindowServer` compositor readback latency cannot be measured on a Linux container. Running `harness.py --backend macos_appkit` on Apple Silicon macOS populates real AppKit receipts without changing schema or patch corpus.
- **Research Verdict**: `Inconclusive (Linux harness verified; macOS AppKit hardware run required before adopting refresh defaults)` — never claims "1ms UI".

## 3. Real Linux GTK3/X11 Baseline Receipt (`baselines/linux_gtk3_x11_baseline.json`)

- **Environment**: `Linux-6.12.105+-x86_64-with-glibc2.36`, Python `3.11.2`, GTK `3.24.38`, X11 `DISPLAY=:1`, viewport `320x240`
- **Coverage**: 4 real GTK3 widget pages (`Gtk.Button`, `Gtk.ListBox`, `Gtk.Entry`, Cairo-backed `Gtk.Image`) × 24 patches × 2 modes = **48/48 ok**, plus stale-texture-with-new-version fault injection caught (`2/2` rejected)
- **Measured Timings (`synthetic_1ms_sensitivity`)**:
  - **Cold (n=24)**: e2e P50 = `38.44ms` (P95 = `48.63ms`) — layout + X11 readback P50 = `35.51ms` (`92.4%`), PNG encode P50 = `0.67ms`, HTTP deliver P50 = `1.18ms`
  - **Warm (n=24)**: e2e P50 = `37.02ms` (P95 = `38.37ms`) — layout + X11 readback P50 = `35.22ms` (`95.1%`), PNG encode P50 = `0.66ms`, HTTP deliver P50 = `1.09ms`
- **Bottleneck Finding**: Even with 1ms local compile sensitivity, native layout/pump + X11 framebuffer readback accounts for >92% of end-to-end `edit-to-image` latency; next optimization lever is frame-ready notification + damage-rect capture rather than shrinking compile below 1ms.
