/**
 * Real HTTP Bounded Data Server & Shell/Business Bundle Ledger for KOV-1721.
 *
 * Serves:
 *   - Real <8 KiB Web Self-Drawn shell (`renderWebDrawnHtml` from `web/runtime/kova-ui-boot.mjs`)
 *   - Real freestanding `app.wasm` (`application/wasm`)
 *   - Real `web/runtime/*.mjs` modules (KOV-1617 / KOV-1618 / KOV-1619)
 *   - Real business client module (`/app/kov1721_data_dense_client.mjs`)
 *   - Real bounded HTTP data endpoints (`/api/data/window`, `/api/data/patch`, `/api/data/validate`)
 *   - Real Shell vs Business bundle byte breakdown (`/api/bundle-ledger`)
 */

import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import zlib from 'node:zlib';
import { fileURLToPath } from 'node:url';

import { renderWebDrawnHtml } from '../../web/runtime/kova-ui-boot.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, '../..');
const WEB_RUNTIME_DIR = path.join(REPO_ROOT, 'web', 'runtime');

// Minimal valid freestanding wasm32 module (matches scripts/check_web_drawn_budget.py)
export const MINIMAL_FREESTANDING_WASM = Uint8Array.from([
  0x00, 0x61, 0x73, 0x6d,
  0x01, 0x00, 0x00, 0x00,
  0x01, 0x06, 0x01, 0x60, 0x01, 0x7e, 0x01, 0x7f,
  0x03, 0x02, 0x01, 0x00,
  0x05, 0x03, 0x01, 0x00, 0x01,
  0x07, 0x20, 0x02,
  0x06, ...Buffer.from('memory'), 0x02, 0x00,
  0x13, ...Buffer.from('kova_web_frame_tick'), 0x00, 0x00,
  0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x00, 0x0b,
]);

const UI_SHELL_CORE_FILES = [
  'kova-ui-boot.mjs',
  'kova-ui-wasm-mem.mjs',
  'kova-ui-surface.mjs',
  'kova-ui-text-pal.mjs',
  'kova-ui-ime.mjs',
];

const UI_SHELL_LAZY_FILES = [
  'kova-ui-a11y.mjs',
  'kova-ui-agent.mjs',
  'kova-ui-webmcp.mjs',
  'web_transfer.mjs',
];

function compressStats(buf) {
  const raw = buf.byteLength;
  const gzip = zlib.gzipSync(buf, { level: 9 }).byteLength;
  const brotli = zlib.brotliCompressSync(buf, {
    params: { [zlib.constants.BROTLI_PARAM_QUALITY]: 11 },
  }).byteLength;
  return { raw, gzip, brotli };
}

export function buildShellHtml() {
  const baseHtml = renderWebDrawnHtml({
    title: 'Kova UI Data-Dense Web/ARIA Acceptance (KOV-1721)',
    wasmUrl: '/app.wasm',
    runtimeUrl: '/web/runtime/kova-ui-boot.mjs',
    dataUrl: '/api/data/window?gen=1&offset=0&limit=32&mode=streaming',
  });
  return baseHtml;
}

export function buildLiveBrowserHarnessHtml() {
  // Dedicated live-browser acceptance page for Playwright (Chromium / Firefox / WebKit-Safari)
  // that mounts real native DOM controls before/after the self-drawn <canvas>, boots the
  // real KOV-1617 AccessibilityOverlay + IME router + KOV-1721 HttpBoundedDataProvider.
  return `<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>KOV-1721 Live Browser Data-Dense / ARIA Acceptance</title>
<style>
  html, body { margin: 0; padding: 0; background: #0b0d10; color: #e2e8f0; font-family: system-ui, sans-serif; }
  #toolbar { display: flex; gap: 8px; padding: 8px; background: #141920; }
  #kova-canvas { display: block; width: 1000px; height: 560px; outline: none; }
</style>
</head>
<body>
  <div id="toolbar">
    <button id="before-btn" type="button">Before Grid</button>
    <span id="status">booting</span>
  </div>
  <canvas id="kova-canvas" width="1000" height="560" tabindex="0" data-kova-node="grid-root"></canvas>
  <div id="footer">
    <button id="after-btn" type="button">After Grid</button>
  </div>
  <script type="module">
    import { bootWebDrawn } from '/web/runtime/kova-ui-boot.mjs';
    import { createAccessibilityOverlay, DIRTY_PAINT, DIRTY_COMPOSITE } from '/web/runtime/kova-ui-a11y.mjs';
    import { decodeRenderTape, replayTapeCanvas2d } from '/web/runtime/kova-ui-surface.mjs';
    import {
      BudgetedDataWindowStore,
      HttpBoundedDataProvider,
      WebDataGridController,
      buildCanonical40Columns,
    } from '/app/kov1721_data_dense_client.mjs';

    const t0 = performance.now();
    const canvas = document.getElementById('kova-canvas');
    const ctx2d = canvas.getContext('2d');
    const bootRes = await bootWebDrawn({ wasmUrl: '/app.wasm', document });
    const cols = buildCanonical40Columns();
    const store = new BudgetedDataWindowStore({ max_cached_rows: 128, max_cached_bytes: 524288 });
    const provider = new HttpBoundedDataProvider(window.location.origin);
    const grid = new WebDataGridController(cols, {
      width: 1000,
      height: 560,
      header_height: 32,
      row_height: 24,
      overscan_rows: 2,
      overscan_cols: 1,
      zoom: 1.0,
      dpr: window.devicePixelRatio || 1,
    });

    const gen = store.begin_snapshot_load(null);
    grid.sync_generation(gen);
    const firstWindow = await provider.fetchWindow(store, {
      snapshot_gen: gen,
      offset: 0,
      limit: 32,
      mode: 'final',
    });

    const overlay = createAccessibilityOverlay({ root: document.body }, { active: true });
    overlay.attach(canvas, () => grid.project_virtual_ax_descriptors(store, store.effective_row_count()));
    overlay.refresh();

    function repaint() {
      const tape = grid.encode_render_tape(store.effective_row_count());
      const decoded = decodeRenderTape(tape);
      if (decoded.ok && ctx2d) {
        replayTapeCanvas2d(ctx2d, decoded.ops, { width: canvas.width, height: canvas.height });
      }
      return { tapeBytes: tape.byteLength, opCount: decoded.ops.length };
    }

    const firstPaintInfo = repaint();
    const firstPaintMs = performance.now() - t0;
    document.getElementById('status').textContent = 'ready';

    window.__KOVA_DATA_DENSE__ = {
      bootRes,
      firstWindow,
      firstPaintMs,
      firstPaintInfo,
      store,
      provider,
      grid,
      overlay,
      repaint,
      DIRTY_PAINT,
      DIRTY_COMPOSITE,
    };
  </script>
</body>
</html>`;
}

export function measureShellVsBusinessBundle() {
  const htmlBuf = Buffer.from(buildShellHtml(), 'utf8');
  const htmlStats = compressStats(htmlBuf);
  const wasmStats = compressStats(Buffer.from(MINIMAL_FREESTANDING_WASM));

  const shellCoreEntries = [
    { name: 'index.html', category: 'ui_shell_html', ...htmlStats },
    { name: 'app.wasm', category: 'ui_shell_wasm', ...wasmStats },
  ];
  for (const file of UI_SHELL_CORE_FILES) {
    const buf = fs.readFileSync(path.join(WEB_RUNTIME_DIR, file));
    shellCoreEntries.push({ name: file, category: 'ui_shell_first_paint_js', ...compressStats(buf) });
  }

  const shellLazyEntries = [];
  for (const file of UI_SHELL_LAZY_FILES) {
    const buf = fs.readFileSync(path.join(WEB_RUNTIME_DIR, file));
    shellLazyEntries.push({ name: file, category: 'ui_shell_lazy_js', ...compressStats(buf) });
  }

  const bizPath = path.join(__dirname, 'kov1721_data_dense_client.mjs');
  const bizBuf = fs.readFileSync(bizPath);
  const businessEntries = [
    { name: 'kov1721_data_dense_client.mjs', category: 'business_data_grid_bundle', ...compressStats(bizBuf) },
  ];

  const sum = (arr) => arr.reduce(
    (acc, item) => ({
      raw: acc.raw + item.raw,
      gzip: acc.gzip + item.gzip,
      brotli: acc.brotli + item.brotli,
    }),
    { raw: 0, gzip: 0, brotli: 0 },
  );

  const shellCoreTotal = sum(shellCoreEntries);
  const shellLazyTotal = sum(shellLazyEntries);
  const businessTotal = sum(businessEntries);
  const combinedFirstPaint = {
    raw: shellCoreTotal.raw + businessTotal.raw,
    gzip: shellCoreTotal.gzip + businessTotal.gzip,
    brotli: shellCoreTotal.brotli + businessTotal.brotli,
  };

  return {
    ui_shell_core: { entries: shellCoreEntries, totals: shellCoreTotal },
    ui_shell_lazy: { entries: shellLazyEntries, totals: shellLazyTotal },
    business_bundle: { entries: businessEntries, totals: businessTotal },
    combined_first_paint: combinedFirstPaint,
  };
}

function buildRowCells(rowIndex, colCount = 40, hugeFieldBytes = 0) {
  const cells = new Array(colCount);
  const rowKey = 100000 + rowIndex;
  cells[0] = `R-${rowKey}`;
  cells[1] = `entity_${(rowIndex % 997).toString().padStart(3, '0')}`;
  cells[2] = rowIndex % 3 === 0
    ? `审计备注_${rowIndex}_中文`
    : `note_${rowIndex}`;
  if (hugeFieldBytes > 0 && rowIndex % 4 === 0) {
    const chunk = '巨大字段_CJK_PAYLOAD_0123456789_';
    const repeats = Math.max(1, Math.ceil(hugeFieldBytes / Buffer.byteLength(chunk, 'utf8')));
    cells[3] = chunk.repeat(repeats).slice(0, Math.floor(hugeFieldBytes / 2));
  } else {
    cells[3] = `payload_${rowIndex}_v1`;
  }
  for (let c = 4; c < colCount - 2; c++) {
    cells[c] = `v_${rowIndex}_${c}`;
  }
  cells[colCount - 2] = rowIndex % 2 === 0 ? 'READY' : 'SYNC';
  cells[colCount - 1] = `0x${((rowKey * 2654435761) >>> 0).toString(16).padStart(8, '0')}`;
  return cells;
}

export async function startBoundedDataHttpServer(options = {}) {
  const logicalTotalRows = Number(options.logicalTotalRows ?? 1_000_000);
  const colCount = Number(options.colCount ?? 40);
  const requestLog = [];

  const server = http.createServer(async (req, res) => {
    const parsed = new URL(req.url || '/', 'http://127.0.0.1');
    const pathname = parsed.pathname;
    requestLog.push({ method: req.method, pathname, search: parsed.search });

    if (pathname === '/' || pathname === '/index.html') {
      res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
      res.end(buildShellHtml());
      return;
    }

    if (pathname === '/harness.html') {
      res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
      res.end(buildLiveBrowserHarnessHtml());
      return;
    }

    if (pathname === '/app.wasm') {
      res.writeHead(200, {
        'Content-Type': 'application/wasm',
        'Cache-Control': 'public, max-age=31536000, immutable',
      });
      res.end(Buffer.from(MINIMAL_FREESTANDING_WASM));
      return;
    }

    if (pathname.startsWith('/web/runtime/')) {
      const rel = path.basename(pathname);
      const filePath = path.join(WEB_RUNTIME_DIR, rel);
      if (!fs.existsSync(filePath)) {
        res.writeHead(404);
        res.end('not found');
        return;
      }
      res.writeHead(200, { 'Content-Type': 'text/javascript; charset=utf-8' });
      res.end(fs.readFileSync(filePath));
      return;
    }

    if (pathname === '/app/kov1721_data_dense_client.mjs') {
      const filePath = path.join(__dirname, 'kov1721_data_dense_client.mjs');
      res.writeHead(200, { 'Content-Type': 'text/javascript; charset=utf-8' });
      res.end(fs.readFileSync(filePath));
      return;
    }

    if (pathname === '/api/bundle-ledger') {
      res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
      res.end(JSON.stringify(measureShellVsBusinessBundle()));
      return;
    }

    if (pathname === '/api/data/window') {
      const gen = Number(parsed.searchParams.get('gen') ?? 1);
      const offset = Math.max(0, Math.min(logicalTotalRows, Number(parsed.searchParams.get('offset') ?? 0)));
      const limit = Math.max(1, Math.min(256, Number(parsed.searchParams.get('limit') ?? 32)));
      const delayMs = Math.max(0, Number(parsed.searchParams.get('delayMs') ?? 0));
      const dropAfterBytes = Math.max(0, Number(parsed.searchParams.get('dropAfterBytes') ?? 0));
      const hugeFieldBytes = Math.max(0, Number(parsed.searchParams.get('hugeFieldBytes') ?? 0));
      const mode = parsed.searchParams.get('mode') ?? 'final';

      if (delayMs > 0) {
        await new Promise((r) => setTimeout(r, delayMs));
        if (res.destroyed) return;
      }

      const end = Math.min(logicalTotalRows, offset + limit);
      const rows = [];
      for (let i = offset; i < end; i++) {
        rows.push({
          row_index: i,
          row_key: 100000 + i,
          cells: buildRowCells(i, colCount, hugeFieldBytes),
        });
      }

      const body = JSON.stringify({
        snapshot_gen: gen,
        total_rows: mode === 'streaming' ? null : logicalTotalRows,
        offset,
        limit,
        rows,
      });

      if (dropAfterBytes > 0) {
        // Real abrupt HTTP connection drop mid-body!
        res.writeHead(200, {
          'Content-Type': 'application/json; charset=utf-8',
          'Content-Length': String(Buffer.byteLength(body, 'utf8')),
        });
        res.write(body.slice(0, Math.min(dropAfterBytes, Math.max(8, body.length - 16))));
        setTimeout(() => {
          res.socket?.destroy();
        }, 5);
        return;
      }

      res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
      res.end(body);
      return;
    }

    if (pathname === '/api/data/patch') {
      const gen = Number(parsed.searchParams.get('gen') ?? 1);
      const rowIndex = Math.max(0, Number(parsed.searchParams.get('rowIndex') ?? 0));
      const colIndex = Math.max(0, Number(parsed.searchParams.get('colIndex') ?? 2));
      const value = parsed.searchParams.get('value') ?? 'patched_value';
      const delayMs = Math.max(0, Number(parsed.searchParams.get('delayMs') ?? 0));
      if (delayMs > 0) {
        await new Promise((r) => setTimeout(r, delayMs));
        if (res.destroyed) return;
      }
      res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
      res.end(JSON.stringify({
        snapshot_gen: gen,
        row_index: rowIndex,
        row_key: 100000 + rowIndex,
        col_index: colIndex,
        new_value: value,
      }));
      return;
    }

    if (pathname === '/api/data/validate' && req.method === 'POST') {
      const delayMs = Math.max(0, Number(parsed.searchParams.get('delayMs') ?? 0));
      const chunks = [];
      for await (const chunk of req) chunks.push(chunk);
      const intent = JSON.parse(Buffer.concat(chunks).toString('utf8'));
      if (delayMs > 0) {
        await new Promise((r) => setTimeout(r, delayMs));
        if (res.destroyed) return;
      }
      const rejected = String(intent.new_value ?? '').startsWith('LOCKED:');
      res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
      res.end(JSON.stringify({
        intent_seq: intent.intent_seq,
        snapshot_gen: intent.snapshot_gen,
        status: rejected ? 'Invalid' : 'Valid',
        message: rejected ? 'E_POLICY_LOCKED' : 'ok',
      }));
      return;
    }

    res.writeHead(404);
    res.end('not found');
  });

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const baseUrl = `http://127.0.0.1:${port}`;
  return {
    server,
    port,
    baseUrl,
    requestLog,
    close: () => { server.closeAllConnections?.(); return new Promise((resolve) => server.close(() => resolve())); },
  };
}
