# Kova UI Zero-Fork Web Self-Drawn Workbench (`KOV-1619`, W4-1)

This reference application runs the same Pure-Kova workbench model across Native Desktop (`examples/desktop_sdk` / `kova_ui_sim`) and the Web Self-Drawn runtime (`@kova-pl/ui-web-runtime`):

- **`PublicDockWorkspace`**: Dual-pane horizontal split (`1006 x 640` canonical viewport) with interactive sash dragging (`0.35 -> >0.40`).
- **10,000-Row `VirtualWorkbenchList`**: Fixed-seed mixed Unicode logs (ASCII, Chinese `[审计]`, NFD combining accent `café`, Emoji `🚀`), bounded visible+overscan layout, incremental badge patches, and `<= 256` `VirtualAX` projection.
- **`BoundedSurfacePresenter`**: Partial-damage + O(1) ring-buffer scroll presentation with WebGPU SDF primary / Canvas 2D fallback.
- **Streaming Markdown & `DiffSurface`**: Streaming `StreamingMarkdownView` citations + unified `DiffSurface` hunk approval and copy extraction.
- **IME, Clipboard & Accessibility**: Chinese/Emoji search filter via `kova-ui-ime.mjs`, `KVT1` async clipboard via `web_transfer.mjs`, and `kova-ui-a11y.mjs` `VirtualAX` overlay.

## Build & Verify

```bash
# Package & enforce <=550 KiB first-paint budget
python3 examples/web_drawn_workbench/build.py --out-dir kova-out/web-drawn-workbench

# Run Cross-Platform Parity TCK (Native kova_ui_sim x Chromium / WebKit / Firefox)
node --test tests/wasm/test_cross_platform_parity_tck.mjs

# Run Slow 4G <=5.0s Cold-Load & Warm <=300ms Gate (20 samples)
node --test tests/wasm/test_cold_load_5s_gate.mjs

# Optional: Run with real Playwright browsers when installed
KOVA_WEB_PLAYWRIGHT=1 node --test tests/wasm/test_cross_platform_parity_tck.mjs
KOVA_WEB_PLAYWRIGHT=1 node --test tests/wasm/test_cold_load_5s_gate.mjs
```
