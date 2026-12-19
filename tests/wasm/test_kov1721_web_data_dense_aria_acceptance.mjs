/**
 * KOV-1721: Web SDK Data-Dense Browser / ARIA Acceptance & Benchmarks.
 *
 * Verifies the same public DataProvider / stable RowKey & ColumnKey / EditIntent contract
 * (KOV-1718 `x/ui/surfaces/types.kova`) over real HTTP bounded data across Chromium, Firefox,
 * and Safari profiles while reusing KOV-1617/1619 (`web/runtime/kova-ui-a11y.mjs`,
 * `kova-ui-ime.mjs`, `kova-ui-surface.mjs`, `kova-ui-boot.mjs`, `kova-ui-agent.mjs`,
 * `web_transfer.mjs`) without creating a new browser component system.
 *
 * Runs deterministically via `node --test` (real local HTTP server) and exposes the
 * `KOVA_WEB_PLAYWRIGHT=1` live 3-browser (Chromium / Firefox / WebKit-Safari) E2E gate.
 */

import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { performance } from 'node:perf_hooks';
import { fileURLToPath } from 'node:url';

import {
  bootWebDrawn,
  WEB_DRAWN_BUDGET_LIMITS,
} from '../../web/runtime/kova-ui-boot.mjs';
import {
  decodeRenderTape,
  buildSdfInstancesFromTape,
  replayTapeCanvas2d,
} from '../../web/runtime/kova-ui-surface.mjs';
import {
  createAccessibilityOverlay,
  createCanvasAgentAdapter,
  decodeVirtualAxBackendId,
  DIRTY_COMPOSITE,
  DIRTY_PAINT,
  MAX_VIRTUAL_AX_NODES,
} from '../../web/runtime/kova-ui-a11y.mjs';
import { createAgent } from '../../web/runtime/kova-ui-agent.mjs';
import { RouterRejectReason } from '../../web/runtime/kova-ui-ime.mjs';

import {
  BudgetedDataWindowStore,
  ColumnPin,
  DATA_DENSE_VAX_MAX_NODES,
  DataDenseError,
  HttpBoundedDataProvider,
  ImeEditPhase,
  ValidationStatus,
  WebDataGridController,
  buildCanonical40Columns,
} from './kov1721_data_dense_client.mjs';
import {
  startBoundedDataHttpServer,
  measureShellVsBusinessBundle,
} from './kov1721_http_data_server.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, '../..');

const BROWSER_PROFILES = Object.freeze([
  { name: 'chromium', engine: 'Blink', backend: 'WebGPU-SDF', dpr: 2.0 },
  { name: 'firefox', engine: 'Gecko', backend: 'Canvas2D/WebGPU', dpr: 1.5 },
  { name: 'safari', engine: 'WebKit', backend: 'WebGPU-SDF/Canvas2D', dpr: 2.0 },
]);

function percentile(values, p) {
  const sorted = [...values].sort((a, b) => a - b);
  const idx = Math.min(sorted.length - 1, Math.ceil((p / 100) * sorted.length) - 1);
  return sorted[Math.max(0, idx)];
}

function createMockCanvas2dRecorder() {
  const ops = [];
  return {
    ops,
    fillStyle: '#000',
    strokeStyle: '#000',
    lineWidth: 1,
    font: '14px monospace',
    clearRect(x, y, w, h) { ops.push(['clearRect', x, y, w, h]); },
    setTransform() {},
    fillRect(x, y, w, h) { ops.push(['fillRect', x, y, w, h]); },
    strokeRect(x, y, w, h) { ops.push(['strokeRect', x, y, w, h]); },
    save() { ops.push('save'); },
    restore() { ops.push('restore'); },
    beginPath() { ops.push('beginPath'); },
    closePath() { ops.push('closePath'); },
    rect(x, y, w, h) { ops.push(['rect', x, y, w, h]); },
    roundRect(x, y, w, h, r) { ops.push(['roundRect', x, y, w, h, r]); },
    clip() { ops.push('clip'); },
    fill() { ops.push('fill'); },
    stroke() { ops.push('stroke'); },
    fillText(t, x, y) { ops.push(['fillText', t, x, y]); },
    moveTo() {},
    lineTo() {},
    quadraticCurveTo() {},
    bezierCurveTo() {},
    arcTo() {},
    ellipse() {},
    translate() {},
    rotate() {},
    scale() {},
    transform() {},
  };
}

class MockDomElement {
  constructor(tagName, ownerDocument) {
    this.nodeType = 1;
    this.tagName = tagName.toUpperCase();
    this.ownerDocument = ownerDocument;
    this.parentNode = null;
    this.childNodes = [];
    this.attributes = new Map();
    this.style = {};
    this.listeners = new Map();
    this.textContent = '';
    this.offsetWidth = 0;
    this.offsetHeight = 0;
    this._rect = { left: 0, top: 0, right: 0, bottom: 0 };
  }

  get parentElement() {
    return this.parentNode && this.parentNode.nodeType === 1 ? this.parentNode : null;
  }

  get firstChild() { return this.childNodes[0] ?? null; }

  get nextSibling() {
    if (!this.parentNode) return null;
    const idx = this.parentNode.childNodes.indexOf(this);
    return idx >= 0 ? (this.parentNode.childNodes[idx + 1] ?? null) : null;
  }

  appendChild(child) {
    if (child.parentNode) child.parentNode.removeChild(child);
    child.parentNode = this;
    this.childNodes.push(child);
    return child;
  }

  insertBefore(child, ref) {
    if (child.parentNode) child.parentNode.removeChild(child);
    child.parentNode = this;
    if (!ref) {
      this.childNodes.push(child);
      return child;
    }
    const idx = this.childNodes.indexOf(ref);
    if (idx < 0) this.childNodes.push(child);
    else this.childNodes.splice(idx, 0, child);
    return child;
  }

  removeChild(child) {
    const idx = this.childNodes.indexOf(child);
    if (idx >= 0) {
      this.childNodes.splice(idx, 1);
      child.parentNode = null;
    }
    return child;
  }

  contains(other) {
    let cur = other;
    while (cur) {
      if (cur === this) return true;
      cur = cur.parentNode;
    }
    return false;
  }

  setAttribute(k, v) { this.attributes.set(k, String(v)); }
  getAttribute(k) { return this.attributes.has(k) ? this.attributes.get(k) : null; }
  hasAttribute(k) { return this.attributes.has(k); }
  removeAttribute(k) { this.attributes.delete(k); }

  addEventListener(type, fn) {
    if (!this.listeners.has(type)) this.listeners.set(type, new Set());
    this.listeners.get(type).add(fn);
  }

  removeEventListener(type, fn) {
    this.listeners.get(type)?.delete(fn);
  }

  dispatchEvent(ev) {
    for (const fn of this.listeners.get(ev.type) ?? []) fn(ev);
    return true;
  }

  focus() {
    this.ownerDocument.activeElement = this;
    this.dispatchEvent({ type: 'focus', target: this });
  }

  click() {
    this.dispatchEvent({ type: 'click', target: this });
  }

  querySelectorAll(selector) {
    const attrMatch = selector.match(/^\[([^\]]+)\]$/);
    const out = [];
    const visit = (node) => {
      for (const ch of node.childNodes) {
        if (ch.nodeType === 1) {
          if (attrMatch && ch.hasAttribute(attrMatch[1])) out.push(ch);
          visit(ch);
        }
      }
    };
    visit(this);
    return out;
  }

  getBoundingClientRect() { return { ...this._rect }; }

  compareDocumentPosition(other) {
    const list = [];
    const walk = (n) => {
      list.push(n);
      for (const ch of n.childNodes) walk(ch);
    };
    walk(this.ownerDocument.body);
    const ia = list.indexOf(this);
    const ib = list.indexOf(other);
    if (ia === -1 || ib === -1 || ia === ib) return 0;
    return ia < ib ? 4 : 2;
  }
}

function createMockBrowserDom(width = 1280, height = 720) {
  const rafQueue = [];
  let nextRafId = 1;
  const winListeners = new Map();
  const win = {
    innerWidth: width,
    innerHeight: height,
    Node: { DOCUMENT_POSITION_FOLLOWING: 4 },
    getComputedStyle() {
      return { display: 'block', visibility: 'visible', opacity: '1', transform: 'none', overflowX: 'visible', overflowY: 'visible' };
    },
    addEventListener(type, fn) {
      if (!winListeners.has(type)) winListeners.set(type, new Set());
      winListeners.get(type).add(fn);
    },
    removeEventListener(type, fn) { winListeners.get(type)?.delete(fn); },
    requestAnimationFrame(cb) {
      const id = nextRafId++;
      rafQueue.push({ id, cb });
      return id;
    },
    cancelAnimationFrame(id) {
      const idx = rafQueue.findIndex((r) => r.id === id);
      if (idx >= 0) rafQueue.splice(idx, 1);
    },
    flushRaf() {
      const batch = rafQueue.splice(0, rafQueue.length);
      for (const item of batch) item.cb(performance.now());
      return batch.length;
    },
    pendingRafCount() { return rafQueue.length; },
  };
  const doc = {
    defaultView: win,
    activeElement: null,
    createElement(tag) { return new MockDomElement(tag, doc); },
  };
  doc.body = new MockDomElement('body', doc);
  doc.body._rect = { left: 0, top: 0, right: width, bottom: height };
  doc.body.offsetWidth = width;
  doc.body.offsetHeight = height;

  const beforeBtn = doc.createElement('button');
  beforeBtn.setAttribute('id', 'before-btn');
  doc.body.appendChild(beforeBtn);

  const canvas = doc.createElement('canvas');
  canvas.setAttribute('id', 'kova-canvas');
  canvas.setAttribute('data-kova-node', 'grid-root');
  canvas.offsetWidth = width;
  canvas.offsetHeight = height;
  canvas._rect = { left: 0, top: 0, right: width, bottom: height };
  doc.body.appendChild(canvas);

  const afterBtn = doc.createElement('button');
  afterBtn.setAttribute('id', 'after-btn');
  doc.body.appendChild(afterBtn);

  return { doc, win, canvas, beforeBtn, afterBtn };
}

test('1. Public DataProvider / EditIntent parity with KOV-1718, zero DBX SQL/driver leaks, and KOV-1617/1619 reuse', () => {
  const kovaTypes = ['types.kova', 'data_grid_state.kova']
    .map(name => fs.readFileSync(path.join(REPO_ROOT, 'x/ui/surfaces', name), 'utf8')).join('\n');
  const requiredKovaSymbols = [
    'pub struct RowKey',
    'pub struct ColumnKey',
    'pub enum ColumnPin',
    'pub struct DataWindowStore',
    'pub struct DataGridState',
    'pub struct EditIntent',
    'pub struct ValidationOutcome',
    'pub const DATA_DENSE_VAX_MAX_NODES: i64 = 256',
  ];
  for (const sym of requiredKovaSymbols) {
    assert.ok(kovaTypes.includes(sym), `Missing KOV-1718 public symbol in x/ui/surfaces: ${sym}`);
  }

  const clientSrc = fs.readFileSync(path.join(__dirname, 'kov1721_data_dense_client.mjs'), 'utf8');
  const serverSrc = fs.readFileSync(path.join(__dirname, 'kov1721_http_data_server.mjs'), 'utf8');

  // Verify direct reuse of KOV-1617 / KOV-1618 / KOV-1619 runtime modules
  assert.ok(clientSrc.includes("web/runtime/kova-ui-a11y.mjs"), 'Must reuse KOV-1617 kova-ui-a11y.mjs');
  assert.ok(clientSrc.includes("web/runtime/kova-ui-ime.mjs"), 'Must reuse KOV-1617 kova-ui-ime.mjs');
  assert.ok(clientSrc.includes("web/runtime/web_transfer.mjs"), 'Must reuse KOV-1617 web_transfer.mjs');
  assert.ok(serverSrc.includes("web/runtime/kova-ui-boot.mjs"), 'Must reuse KOV-1618 kova-ui-boot.mjs');

  // Verify zero DBX SQL / transaction / driver type leakage
  const forbiddenPatterns = [
    /\bSqlQuery\b/i,
    /\bDbDriver\b/i,
    /\bPgConnection\b/i,
    /\bMysqlConnection\b/i,
    /\bSqliteConnection\b/i,
    /\bBeginTransaction\b/i,
    /\bSELECT\s+\*\s+FROM\b/i,
  ];
  for (const pat of forbiddenPatterns) {
    assert.ok(!pat.test(clientSrc), `Forbidden DBX/SQL pattern in client: ${pat}`);
    assert.ok(!pat.test(serverSrc), `Forbidden DBX/SQL pattern in server: ${pat}`);
  }
});

test('2. Real HTTP bounded data across Chromium/Firefox/Safari profiles: streaming total, 2D windowing, frozen cols, LRU budget & RowViewToken', async () => {
  const srv = await startBoundedDataHttpServer({ logicalTotalRows: 1_000_000, colCount: 40 });
  try {
    for (const profile of BROWSER_PROFILES) {
      const cols = buildCanonical40Columns();
      const store = new BudgetedDataWindowStore({ max_cached_rows: 128, max_cached_bytes: 524288 });
      const provider = new HttpBoundedDataProvider(srv.baseUrl);
      const grid = new WebDataGridController(cols, {
        width: 1280,
        height: 720,
        header_height: 32,
        row_height: 24,
        overscan_rows: 2,
        overscan_cols: 1,
        zoom: 1.0,
        dpr: profile.dpr,
      });

      // Phase A: open-ended streaming load (total_rows: null)
      const gen = store.begin_snapshot_load(null);
      grid.sync_generation(gen);
      const streamRes = await provider.fetchWindow(store, {
        snapshot_gen: gen,
        offset: 0,
        limit: 32,
        mode: 'streaming',
      });
      assert.equal(streamRes.ok, true, `${profile.name} streaming HTTP load failed`);
      assert.equal(store.total_rows, null, `${profile.name} streaming total must stay null`);
      assert.equal(store.effective_row_count(), 32);

      // Phase B: final total_rows arrives (1,000,000) without pre-allocating 1M rows
      const finalRes = await provider.fetchWindow(store, {
        snapshot_gen: gen,
        offset: 500_000,
        limit: 32,
        mode: 'final',
      });
      assert.equal(finalRes.ok, true);
      assert.equal(store.total_rows, 1_000_000);
      assert.equal(store.effective_row_count(), 1_000_000);
      assert.ok(store.cached_row_count() <= 128, `${profile.name} exceeded max_cached_rows`);

      // Frame-scoped RowViewToken fencing
      const tok = store.acquire_row_view(500_000);
      assert.ok(tok !== null);
      assert.equal(tok.row_key, 600_000);
      const cellOk = store.read_cell(tok, 0);
      assert.equal(cellOk.ok, true);
      assert.equal(cellOk.value, 'R-600000');
      store.begin_frame();
      const staleCell = store.read_cell(tok, 0);
      assert.equal(staleCell.ok, false);
      assert.equal(staleCell.error, DataDenseError.StaleRowView);

      // Dual-axis 2D windowing + frozen left/right columns during deep scroll
      grid.scroll_to(1400, 500_000 * 24, store.effective_row_count());
      const win = grid.compute_window_2d(store.effective_row_count());
      assert.equal(win.left_pinned_cols.length, 2, `${profile.name} left frozen count`);
      assert.equal(win.right_pinned_cols.length, 2, `${profile.name} right frozen count`);
      assert.equal(win.left_pinned_cols[0].x, 0, `${profile.name} left col 0 pinned at x=0`);
      assert.equal(win.left_pinned_cols[1].x, 92, `${profile.name} left col 1 pinned at x=92`);
      assert.ok(win.scrollable_cols.length > 0 && win.scrollable_cols.length < 36, `${profile.name} center columns must be horizontally windowed`);
      assert.ok(win.scrollable_cols[0].index > 5, `${profile.name} horizontal scroll must advance scrollable col start`);
      assert.equal(win.visible_row_start, 500_000);

      // Real RenderTape decode + WebGPU SDF + Canvas2D replay
      const tape = grid.encode_render_tape(store.effective_row_count());
      const decoded = decodeRenderTape(tape);
      assert.equal(decoded.ok, true);
      const sdf = buildSdfInstancesFromTape(decoded.ops, { width: 1280, height: 720 });
      assert.ok(sdf.instances.length > 20, `${profile.name} SDF instances must be non-empty`);
      const mockCtx = createMockCanvas2dRecorder();
      replayTapeCanvas2d(mockCtx, decoded.ops, { width: 1280, height: 720 });
      assert.ok(mockCtx.ops.length > 20, `${profile.name} Canvas2D replay must be non-empty`);

      // Trigger LRU eviction over multiple 1M-row HTTP jumps
      for (const off of [100_000, 250_000, 750_000, 999_900]) {
        const r = await provider.fetchWindow(store, { snapshot_gen: gen, offset: off, limit: 32, mode: 'final' });
        assert.equal(r.ok, true);
      }
      assert.ok(store.stats.high_water_rows <= 128);
      assert.ok(store.stats.high_water_bytes <= 524288);
      assert.ok(store.stats.eviction_count > 0, `${profile.name} must trigger LRU eviction`);
    }
  } finally {
    await srv.close();
  }
});

test('3. Keyboard selection, rectangular range TSV copy cap, KVT1 clipboard transfer & 128 KiB huge-field isolation', async () => {
  const srv = await startBoundedDataHttpServer({ logicalTotalRows: 100_000, colCount: 40 });
  try {
    const cols = buildCanonical40Columns();
    const store = new BudgetedDataWindowStore({ max_cached_rows: 128, max_cached_bytes: 524288 });
    const provider = new HttpBoundedDataProvider(srv.baseUrl);
    const grid = new WebDataGridController(cols, { width: 1280, height: 720 });
    const gen = store.begin_snapshot_load(100_000);
    grid.sync_generation(gen);

    // Fetch real HTTP window containing 128 KiB CJK huge fields on rows 0, 4, 8, ...
    const res = await provider.fetchWindow(store, {
      snapshot_gen: gen,
      offset: 0,
      limit: 16,
      hugeFieldBytes: 131072,
      mode: 'final',
    });
    assert.equal(res.ok, true);
    assert.ok(store.stats.high_water_bytes <= 524288, 'Huge-field rows must stay within max_cached_bytes budget');

    // Keyboard navigation + Shift rectangular selection across rows 1..3, cols 0..2
    assert.equal(grid.select_cell(1, 0, 100_000).ok, true);
    grid.handle_key('ArrowDown', true, store, 100_000);
    grid.handle_key('ArrowDown', true, store, 100_000);
    grid.handle_key('ArrowRight', true, store, 100_000);
    grid.handle_key('ArrowRight', true, store, 100_000);
    const range = grid.get_selection_range();
    assert.deepEqual(range, { start: { row: 1, col: 0 }, end: { row: 3, col: 2 } });

    // TSV + KVT1 clipboard roundtrip
    const kvt1 = grid.build_kvt1_clipboard_payload(store, 65536);
    assert.equal(kvt1.ok, true);
    assert.equal(kvt1.mimeCount, 1);
    assert.equal(kvt1.tsv.split('\n').length, 3);
    assert.ok(kvt1.tsv.includes('R-100001\tentity_001'));

    // Select huge-field cell (row 0, col 3) and enforce tight copy byte cap
    assert.equal(grid.select_cell(0, 3, 100_000).ok, true);
    const hugeTsvTooBig = grid.extract_copy_tsv(store, 1024);
    assert.equal(hugeTsvTooBig.ok, false);
    assert.equal(hugeTsvTooBig.error, DataDenseError.CopyBudgetExceeded);

    // VirtualAX preview of huge-field cell remains bounded (never dumps 128 KiB into DOM)
    const vax = grid.project_virtual_ax_descriptors(store, 100_000);
    const hugeVax = vax.find((n) => n.stable_key === 'grid:r100000:c4');
    assert.ok(hugeVax, 'Huge-field cell must be projected into VirtualAX');
    assert.ok(hugeVax.value.length <= 96, `VirtualAX huge-field preview must be bounded, got ${hugeVax.value.length}`);
  } finally {
    await srv.close();
  }
});

test('4. Chinese IME composition protection, BoxAwareImeGeometry anchor, WebMCP human_editing guard & EditIntent HTTP validation', async () => {
  const srv = await startBoundedDataHttpServer({ logicalTotalRows: 10_000, colCount: 40 });
  try {
    const cols = buildCanonical40Columns();
    const store = new BudgetedDataWindowStore({ max_cached_rows: 128, max_cached_bytes: 524288 });
    const provider = new HttpBoundedDataProvider(srv.baseUrl);
    const grid = new WebDataGridController(cols, { width: 1280, height: 720, zoom: 1.25 });
    const gen = store.begin_snapshot_load(10_000);
    grid.sync_generation(gen);
    await provider.fetchWindow(store, { snapshot_gen: gen, offset: 0, limit: 32, mode: 'final' });

    // Read-only cell (col 0) rejects edit
    grid.select_cell(0, 0, 10_000);
    const roRes = grid.begin_edit(store);
    assert.equal(roRes.ok, false);
    assert.equal(roRes.error, DataDenseError.ReadOnlyCell);

    // Editable cell (row 2, col 2 = Note)
    grid.select_cell(2, 2, 10_000);
    assert.equal(grid.begin_edit(store).ok, true);
    grid.update_draft('前导_');

    // BoxAwareImeGeometry anchor within < 2px of expected cell position under 1.25x zoom
    const anchor = grid.compute_active_cell_ime_anchor({ left: 0, top: 0, width: 1280, height: 720 });
    const expectedX = (92 + 120 + 6) * 1.25;
    const expectedY = (32 + 2 * 24 + 4) * 1.25;
    assert.ok(Math.abs(anchor.x - expectedX) < 2.0, `IME anchor X drift >= 2px (${anchor.x} vs ${expectedX})`);
    assert.ok(Math.abs(anchor.y - expectedY) < 2.0, `IME anchor Y drift >= 2px (${anchor.y} vs ${expectedY})`);

    // Active Chinese IME composition
    grid.ime_composition_update('zhongwen');
    assert.equal(grid.ime_phase, ImeEditPhase.Composing);
    assert.equal(grid.is_ime_composing(), true);

    // 1) Enter during IME composition MUST be blocked with ImeComposing
    const enterBlocked = grid.handle_key('Enter', false, store, 10_000);
    assert.equal(enterBlocked.ok, false);
    assert.equal(enterBlocked.error, DataDenseError.ImeComposing);
    assert.equal(grid.editing, true);

    // 2) WebMCP / Agent adapter MUST reject synthetic act with human_editing during IME composition
    const { doc, canvas } = createMockBrowserDom(1280, 720);
    const overlay = createAccessibilityOverlay({ root: doc.body }, { active: true });
    overlay.attach(canvas, () => grid.project_virtual_ax_descriptors(store, 10_000));
    overlay.refresh();
    const adapter = createCanvasAgentAdapter(overlay, {
      allow: () => true,
      isHumanEditing: () => grid.editing || grid.is_ime_composing(),
    });
    const agentState = {
      root: doc.body,
      disposed: false,
      isHumanEditing: () => grid.editing || grid.is_ime_composing(),
    };
    const agent = createAgent(agentState, adapter);
    const actDuringIme = await agent.invoke('act', {
      steps: [{ ref: 'grid:r100002:c3', action: 'click', args: [] }],
    });
    assert.equal(actDuringIme.ok, false);
    assert.equal(actDuringIme.failed_step.code, 'human_editing');
    overlay.dispose();

    // 3) Escape during IME composition cancels ONLY preedit, keeping edit session & draft intact
    const escPreedit = grid.handle_key('Escape', false, store, 10_000);
    assert.equal(escPreedit.ok, true);
    assert.equal(escPreedit.action, 'ime_preedit_cancelled');
    assert.equal(grid.editing, true);
    assert.equal(grid.edit_draft, '前导_');

    // 4) Commit Chinese IME text + suppress DuplicatePostCommitChar
    grid.ime_composition_update('zhongwen');
    const commitRes = grid.ime_composition_commit('中文提交');
    assert.equal(commitRes.ok, true);
    assert.equal(grid.edit_draft, '前导_中文提交');
    const dupRes = grid.ime_post_commit_char('中文提交');
    assert.equal(dupRes.ok, false);
    assert.equal(dupRes.reason, RouterRejectReason.DuplicatePostCommitChar);

    // 5) Commit edit -> pure EditIntent -> real HTTP POST /api/data/validate
    const intentRes = grid.handle_key('Enter', false, store, 10_000);
    assert.equal(intentRes.ok, true);
    assert.equal(intentRes.intent.row_key, 100002);
    assert.equal(intentRes.intent.column_key, 3);
    assert.equal(intentRes.intent.new_value, '前导_中文提交');
    assert.equal(intentRes.intent.snapshot_gen, gen);

    const valResp = await provider.validateEditIntent(intentRes.intent);
    assert.equal(valResp.ok, true);
    assert.equal(valResp.outcome.status, ValidationStatus.Valid);
    assert.equal(grid.apply_validation(valResp.outcome), true);
    assert.equal(grid.last_validation.status, ValidationStatus.Valid);

    // 6) Stale async validation arriving after new snapshot_gen MUST be rejected
    grid.select_cell(2, 2, 10_000);
    grid.begin_edit(store);
    grid.update_draft('LOCKED:stale_attempt');
    const staleIntent = grid.commit_edit(store).intent;
    const slowValidationPromise = provider.validateEditIntent(staleIntent, { delayMs: 60 });
    const nextGen = store.begin_snapshot_load(10_000);
    grid.sync_generation(nextGen);
    const lateVal = await slowValidationPromise;
    assert.equal(lateVal.ok, true);
    assert.equal(lateVal.outcome.status, ValidationStatus.Invalid);
    assert.equal(grid.apply_validation(lateVal.outcome), false);
    assert.equal(grid.last_validation.status, ValidationStatus.StaleRejected);
  } finally {
    await srv.close();
  }
});

test('5. ARIA / VirtualAX <= 256 windowing, DIRTY_COMPOSITE skip, rAF batch, 64-bit reverse routing & zero-trap Tab focus ring', async () => {
  const srv = await startBoundedDataHttpServer({ logicalTotalRows: 1_000_000, colCount: 40 });
  try {
    const cols = buildCanonical40Columns();
    const store = new BudgetedDataWindowStore({ max_cached_rows: 128, max_cached_bytes: 524288 });
    const provider = new HttpBoundedDataProvider(srv.baseUrl);
    const grid = new WebDataGridController(cols, { width: 1280, height: 720 });
    const gen = store.begin_snapshot_load(1_000_000);
    grid.sync_generation(gen);
    await provider.fetchWindow(store, { snapshot_gen: gen, offset: 0, limit: 40, mode: 'final' });

    const { doc, win, canvas, beforeBtn, afterBtn } = createMockBrowserDom(1280, 720);
    const reverseActions = [];
    const overlay = createAccessibilityOverlay(
      { root: doc.body },
      {
        active: true,
        onAction: (payload) => reverseActions.push(payload),
      },
    );
    overlay.attach(canvas, () => grid.project_virtual_ax_descriptors(store, store.effective_row_count()));
    const snap = overlay.refresh();

    // Hard <= 256 cap even with 1,000,000 rows x 40 cols
    assert.ok(snap.length > 0 && snap.length <= MAX_VIRTUAL_AX_NODES);
    assert.ok(overlay.getMetrics().nodeCount <= DATA_DENSE_VAX_MAX_NODES);
    assert.ok(overlay.overlayElement.childNodes.length <= MAX_VIRTUAL_AX_NODES);

    // Establish viewport signature, then verify pure DIRTY_COMPOSITE is skipped with 0 rAF
    overlay.notifyDirty(DIRTY_PAINT, 'vp:1280x720:0,0');
    win.flushRaf();
    const m0 = overlay.getMetrics();
    const scheduledComposite = overlay.notifyDirty(DIRTY_COMPOSITE, 'vp:1280x720:0,0');
    assert.equal(scheduledComposite, false);
    const scheduledComposite2 = overlay.notifyDirty(DIRTY_COMPOSITE, 'vp:1280x720:0,0');
    assert.equal(scheduledComposite2, false);
    assert.equal(overlay.getMetrics().skippedCompositeCount, m0.skippedCompositeCount + 2);
    assert.equal(win.pendingRafCount(), 0);

    // Burst of DIRTY_PAINT coalesces into a single rAF callback
    overlay.notifyDirty(DIRTY_PAINT, 'vp:1280x720:0,24');
    overlay.notifyDirty(DIRTY_PAINT, 'vp:1280x720:0,48');
    assert.equal(win.pendingRafCount(), 1);
    assert.equal(win.flushRaf(), 1);

    // 64-bit backend_node_id reverse routing on screen reader click & scrollIntoView
    const firstCell = snap.find((n) => n.role === 'Cell');
    assert.ok(firstCell);
    const domEl = overlay.getElementByKey(firstCell.stable_key);
    assert.ok(domEl);
    assert.equal(domEl.getAttribute('role'), 'cell');
    domEl.click();
    domEl.scrollIntoView({ block: 'nearest' });
    const clickEvt = reverseActions.find((a) => a.action === 'click' && a.stable_key === firstCell.stable_key);
    const scrollEvt = reverseActions.find((a) => a.action === 'scrollIntoView' && a.stable_key === firstCell.stable_key);
    assert.ok(clickEvt && scrollEvt);
    const decodedId = decodeVirtualAxBackendId(clickEvt.backend_node_id);
    assert.equal(decodedId.node_id, grid.surfaceNodeId);
    assert.equal(decodedId.virtual_id, firstCell.virtual_id);

    // Bidirectional Tab / Shift+Tab focus ring: beforeBtn -> canvas virtual cells -> afterBtn (NO Focus Trap!)
    beforeBtn.focus();
    assert.equal(doc.activeElement, beforeBtn);
    const enterCanvas = overlay.stepFocus(false);
    assert.equal(enterCanvas.kind, 'virtual');
    assert.ok(overlay.getFocusedNode() !== null);

    // Shift+Tab exits canvas back to beforeBtn cleanly
    const backToBefore = overlay.stepFocus(true);
    assert.equal(backToBefore.kind, 'native');
    assert.equal(backToBefore.element, beforeBtn);
    assert.equal(overlay.getFocusedNode(), null);

    // Walk forward until exiting canvas to afterBtn (bounded by <= 256 + 2)
    let steppedToAfter = false;
    for (let i = 0; i < MAX_VIRTUAL_AX_NODES + 5; i++) {
      const next = overlay.stepFocus(false);
      if (next && next.kind === 'native' && next.element === afterBtn) {
        steppedToAfter = true;
        break;
      }
    }
    assert.equal(steppedToAfter, true, 'Tab traversal must exit canvas to after-btn without Focus Trap');
    overlay.dispose();
  } finally {
    await srv.close();
  }
});

test('6. Zoom (1.0x -> 1.5x -> 2.0x), DPR & viewport resize re-windowing, focus retention & IME anchor accuracy', async () => {
  const srv = await startBoundedDataHttpServer({ logicalTotalRows: 100_000, colCount: 40 });
  try {
    const cols = buildCanonical40Columns();
    const store = new BudgetedDataWindowStore({ max_cached_rows: 128, max_cached_bytes: 524288 });
    const provider = new HttpBoundedDataProvider(srv.baseUrl);
    const grid = new WebDataGridController(cols, { width: 1280, height: 720, zoom: 1.0, dpr: 1.0 });
    const gen = store.begin_snapshot_load(100_000);
    grid.sync_generation(gen);
    await provider.fetchWindow(store, { snapshot_gen: gen, offset: 0, limit: 40, mode: 'final' });
    grid.select_cell(3, 2, 100_000);

    const w1 = grid.compute_window_2d(100_000);
    const wZoom15 = grid.resize(1280, 720, 1.5, 2.0, 100_000);
    const wCompact = grid.resize(800, 480, 2.0, 2.0, 100_000);
    const wWide = grid.resize(1440, 900, 1.0, 2.0, 100_000);

    // Zooming in reduces effective visible row count; widening increases it
    assert.ok((wZoom15.visible_row_end - wZoom15.visible_row_start) < (w1.visible_row_end - w1.visible_row_start));
    assert.ok((wCompact.visible_row_end - wCompact.visible_row_start) < (wZoom15.visible_row_end - wZoom15.visible_row_start));
    assert.ok((wWide.visible_row_end - wWide.visible_row_start) > (w1.visible_row_end - w1.visible_row_start));

    // Frozen columns stay intact and active cell identity is preserved across every resize/zoom
    assert.equal(wCompact.left_pinned_cols.length, 2);
    assert.equal(wCompact.right_pinned_cols.length, 2);
    assert.deepEqual(grid.active_cell, { row: 3, col: 2 });

    // ARIA overlay stays <= 256 even at 1440x900 1.0x zoom
    const vaxWide = grid.project_virtual_ax_descriptors(store, 100_000);
    assert.ok(vaxWide.length <= MAX_VIRTUAL_AX_NODES);

    // IME anchor tracks zoomed & resized cell within < 2px
    grid.resize(1280, 720, 1.5, 2.0, 100_000);
    const anchor = grid.compute_active_cell_ime_anchor({ left: 10, top: 20, width: 1280, height: 720 });
    const expX = 10 + (92 + 120 + 6) * 1.5;
    const expY = 20 + (32 + 3 * 24 + 4) * 1.5;
    assert.ok(Math.abs(anchor.x - expX) < 2.0);
    assert.ok(Math.abs(anchor.y - expY) < 2.0);
  } finally {
    await srv.close();
  }
});

test('7. Real HTTP connection drop, AbortController cancel, partial incremental patch & out-of-order late data isolation', async () => {
  const srv = await startBoundedDataHttpServer({ logicalTotalRows: 100_000, colCount: 40 });
  try {
    const store = new BudgetedDataWindowStore({ max_cached_rows: 128, max_cached_bytes: 524288 });
    const provider = new HttpBoundedDataProvider(srv.baseUrl);
    const gen1 = store.begin_snapshot_load(100_000);

    // 1) Initial healthy HTTP window load
    const ok1 = await provider.fetchWindow(store, { snapshot_gen: gen1, offset: 0, limit: 16, mode: 'final' });
    assert.equal(ok1.ok, true);
    assert.equal(store.read_cell_direct(0, 2), '审计备注_0_中文');

    // 2) Real abrupt HTTP connection drop mid-body (res.socket.destroy())
    const dropped = await provider.fetchWindow(store, {
      snapshot_gen: gen1,
      offset: 32,
      limit: 16,
      dropAfterBytes: 48,
      mode: 'final',
    });
    assert.equal(dropped.ok, false);
    assert.equal(dropped.error, DataDenseError.Disconnected);
    assert.ok(provider.metrics.disconnectErrors >= 1);
    // Existing cached rows remain intact after disconnect
    assert.equal(store.read_cell_direct(0, 2), '审计备注_0_中文');

    // 3) Real HTTP partial incremental patch
    const patchRes = await provider.fetchPartialPatch(store, {
      snapshot_gen: gen1,
      rowIndex: 0,
      colIndex: 2,
      value: '局部增量更新_v2',
    });
    assert.equal(patchRes.ok, true);
    assert.equal(store.read_cell_direct(0, 2), '局部增量更新_v2');
    assert.equal(store.stats.partial_patches_applied, 1);

    // 4) Real AbortController cancel of an in-flight slow HTTP window
    const slowCancelPromise = provider.fetchWindow(store, {
      snapshot_gen: gen1,
      offset: 64,
      limit: 16,
      delayMs: 300,
      mode: 'final',
    });
    await new Promise((r) => setTimeout(r, 20));
    const cancelledCount = provider.cancelAllInflight();
    assert.equal(cancelledCount, 1);
    const cancelRes = await slowCancelPromise;
    assert.equal(cancelRes.ok, false);
    assert.equal(cancelRes.error, DataDenseError.Cancelled);
    assert.ok(provider.metrics.abortedCount >= 1);

    // 5) Out-of-order late HTTP window + late HTTP patch arriving AFTER gen2 starts
    const lateWindowPromise = provider.fetchWindow(store, {
      snapshot_gen: gen1,
      offset: 0,
      limit: 8,
      delayMs: 70,
      mode: 'final',
    });
    const latePatchPromise = provider.fetchPartialPatch(store, {
      snapshot_gen: gen1,
      rowIndex: 0,
      colIndex: 2,
      value: 'STALE_OVERWRITE',
      delayMs: 70,
    });

    // Advance snapshot generation before the gen1 HTTP responses return
    const gen2 = store.begin_snapshot_load(100_000);
    const freshGen2 = await provider.fetchWindow(store, {
      snapshot_gen: gen2,
      offset: 0,
      limit: 8,
      mode: 'final',
    });
    assert.equal(freshGen2.ok, true);
    await provider.fetchPartialPatch(store, {
      snapshot_gen: gen2,
      rowIndex: 0,
      colIndex: 2,
      value: 'GEN2_AUTHORITATIVE',
    });

    const [lateWinRes, latePatchRes] = await Promise.all([lateWindowPromise, latePatchPromise]);
    assert.equal(lateWinRes.ok, false);
    assert.equal(lateWinRes.error, DataDenseError.StaleGeneration);
    assert.equal(latePatchRes.ok, false);
    assert.equal(latePatchRes.error, DataDenseError.StaleGeneration);
    assert.equal(store.read_cell_direct(0, 2), 'GEN2_AUTHORITATIVE', 'Late gen1 data must NEVER overwrite gen2');
    assert.ok(store.stats.late_results_rejected >= 2);
  } finally {
    await srv.close();
  }
});

test('8. Real HTTP benchmarks (first paint, P95/P99 frame times, peak memory, scroll & huge-field) + UI shell vs business bundle split', async () => {
  const srv = await startBoundedDataHttpServer({ logicalTotalRows: 1_000_000, colCount: 40 });
  try {
    const cols = buildCanonical40Columns();
    const store = new BudgetedDataWindowStore({ max_cached_rows: 128, max_cached_bytes: 524288 });
    const provider = new HttpBoundedDataProvider(srv.baseUrl);
    const grid = new WebDataGridController(cols, { width: 1280, height: 720, dpr: 2.0 });

    // 1. Measure real First Paint (bootWebDrawn + initial HTTP bounded window + first RenderTape + SDF)
    const mockDoc = {
      querySelector(sel) {
        if (sel.includes('kova-skeleton')) return { style: {}, remove() {} };
        if (sel.includes('kova-canvas')) return { style: { opacity: '0' }, setAttribute() {} };
        return null;
      },
    };
    const tFirstPaintStart = performance.now();
    const bootRes = await bootWebDrawn({ wasmUrl: `${srv.baseUrl}/app.wasm`, document: mockDoc });
    const gen = store.begin_snapshot_load(null);
    grid.sync_generation(gen);
    const firstWin = await provider.fetchWindow(store, { snapshot_gen: gen, offset: 0, limit: 32, mode: 'final' });
    assert.equal(firstWin.ok, true);
    const firstTape = grid.encode_render_tape(store.effective_row_count());
    const firstDecoded = decodeRenderTape(firstTape);
    assert.equal(firstDecoded.ok, true);
    const firstSdf = buildSdfInstancesFromTape(firstDecoded.ops, { width: 1280, height: 720 });
    assert.ok(firstSdf.instances.length > 0);
    const firstPaintMs = performance.now() - tFirstPaintStart;

    // 2. Measure 120 iterations of 1M-row 2D scroll + real HTTP bounded page fetch + RenderTape frame
    const scrollFrameMs = [];
    let peakRssBytes = process.memoryUsage().rss;
    let peakHeapUsedBytes = process.memoryUsage().heapUsed;
    for (let i = 0; i < 120; i++) {
      const targetRow = (i * 8191) % 999_900;
      const targetX = (i * 137) % 2400;
      const t0 = performance.now();
      store.begin_frame();
      const r = await provider.fetchWindow(store, {
        snapshot_gen: gen,
        offset: targetRow,
        limit: 24,
        mode: 'final',
      });
      assert.equal(r.ok, true);
      grid.scroll_to(targetX, targetRow * 24, store.effective_row_count());
      const tape = grid.encode_render_tape(store.effective_row_count());
      const dec = decodeRenderTape(tape);
      buildSdfInstancesFromTape(dec.ops, { width: 1280, height: 720 });
      scrollFrameMs.push(performance.now() - t0);
      const mem = process.memoryUsage();
      if (mem.rss > peakRssBytes) peakRssBytes = mem.rss;
      if (mem.heapUsed > peakHeapUsedBytes) peakHeapUsedBytes = mem.heapUsed;
    }

    // 3. Measure 120 iterations of ARIA / VirtualAX <=256 projection + overlay refresh
    const { doc, canvas } = createMockBrowserDom(1280, 720);
    const overlay = createAccessibilityOverlay({ root: doc.body }, { active: true });
    overlay.attach(canvas, () => grid.project_virtual_ax_descriptors(store, store.effective_row_count()));
    const ariaFrameMs = [];
    for (let i = 0; i < 120; i++) {
      const t0 = performance.now();
      const snap = overlay.refresh();
      assert.ok(snap.length <= MAX_VIRTUAL_AX_NODES);
      ariaFrameMs.push(performance.now() - t0);
    }
    overlay.dispose();

    // 4. Measure 40 iterations of 128 KiB huge-field HTTP scroll + bounded preview + RenderTape
    const hugeFieldFrameMs = [];
    for (let i = 0; i < 40; i++) {
      const targetRow = (i * 257) % 100_000;
      const t0 = performance.now();
      const r = await provider.fetchWindow(store, {
        snapshot_gen: gen,
        offset: targetRow,
        limit: 8,
        hugeFieldBytes: 131072,
        mode: 'final',
      });
      assert.equal(r.ok, true);
      grid.scroll_to(120, targetRow * 24, store.effective_row_count());
      const vax = grid.project_virtual_ax_descriptors(store, store.effective_row_count());
      assert.ok(vax.length <= MAX_VIRTUAL_AX_NODES);
      const tape = grid.encode_render_tape(store.effective_row_count());
      decodeRenderTape(tape);
      hugeFieldFrameMs.push(performance.now() - t0);
      const mem = process.memoryUsage();
      if (mem.rss > peakRssBytes) peakRssBytes = mem.rss;
      if (mem.heapUsed > peakHeapUsedBytes) peakHeapUsedBytes = mem.heapUsed;
    }

    // 5. Fetch real UI Shell vs Business Bundle ledger over HTTP
    const ledgerResp = await fetch(`${srv.baseUrl}/api/bundle-ledger`);
    assert.equal(ledgerResp.status, 200);
    const bundleLedger = await ledgerResp.json();
    assert.ok(
      bundleLedger.ui_shell_core.totals.brotli <= WEB_DRAWN_BUDGET_LIMITS.totalCompressedBytes,
      'UI shell core brotli must fit within <=550 KiB budget',
    );
    assert.ok(bundleLedger.business_bundle.totals.raw > 0);

    const summary = {
      first_paint_ms: Number(firstPaintMs.toFixed(3)),
      wasm_streaming: Boolean(bootRes?.wasmResult?.streaming),
      scroll_1m_http_frame_ms: {
        samples: scrollFrameMs.length,
        p50: Number(percentile(scrollFrameMs, 50).toFixed(3)),
        p95: Number(percentile(scrollFrameMs, 95).toFixed(3)),
        p99: Number(percentile(scrollFrameMs, 99).toFixed(3)),
      },
      aria_vax_256_frame_ms: {
        samples: ariaFrameMs.length,
        p50: Number(percentile(ariaFrameMs, 50).toFixed(3)),
        p95: Number(percentile(ariaFrameMs, 95).toFixed(3)),
        p99: Number(percentile(ariaFrameMs, 99).toFixed(3)),
      },
      huge_field_128kib_http_frame_ms: {
        samples: hugeFieldFrameMs.length,
        p50: Number(percentile(hugeFieldFrameMs, 50).toFixed(3)),
        p95: Number(percentile(hugeFieldFrameMs, 95).toFixed(3)),
        p99: Number(percentile(hugeFieldFrameMs, 99).toFixed(3)),
      },
      memory: {
        peak_rss_mb: Number((peakRssBytes / (1024 * 1024)).toFixed(2)),
        peak_heap_used_mb: Number((peakHeapUsedBytes / (1024 * 1024)).toFixed(2)),
        store_high_water_rows: store.stats.high_water_rows,
        store_high_water_bytes: store.stats.high_water_bytes,
        store_max_cached_bytes: store.budget.max_cached_bytes,
        store_evictions: store.stats.eviction_count,
      },
      bundle_split: {
        ui_shell_core: bundleLedger.ui_shell_core.totals,
        ui_shell_lazy: bundleLedger.ui_shell_lazy.totals,
        business_bundle: bundleLedger.business_bundle.totals,
        combined_first_paint: bundleLedger.combined_first_paint,
      },
    };

    // Performance & memory hard assertions
    assert.ok(summary.first_paint_ms < 1000, `First paint too slow: ${summary.first_paint_ms}ms`);
    assert.ok(summary.scroll_1m_http_frame_ms.p95 < 16.67, `1M-row HTTP scroll P95 >= 16.67ms: ${summary.scroll_1m_http_frame_ms.p95}ms`);
    assert.ok(summary.aria_vax_256_frame_ms.p95 < 16.67, `ARIA VirtualAX P95 >= 16.67ms: ${summary.aria_vax_256_frame_ms.p95}ms`);
    assert.ok(summary.memory.store_high_water_rows <= 128);
    assert.ok(summary.memory.store_high_water_bytes <= 524288);

    console.log('[KOV-1721-BENCH]', JSON.stringify(summary));
    if (process.env.KOVA_KOV1721_REPORT_PATH) {
      fs.mkdirSync(path.dirname(process.env.KOVA_KOV1721_REPORT_PATH), { recursive: true });
      fs.writeFileSync(process.env.KOVA_KOV1721_REPORT_PATH, JSON.stringify({ summary, bundleLedger }, null, 2));
    }
  } finally {
    await srv.close();
  }
});

// Live Playwright 3-Browser (Chromium / Firefox / WebKit-Safari) E2E gate
let playwrightMod = null;
if (process.env.KOVA_WEB_PLAYWRIGHT === '1') {
  try {
    playwrightMod = await import('playwright');
  } catch {
    playwrightMod = null;
  }
}

test('9. Real Playwright (Chromium / Firefox / Safari-WebKit) live HTTP Data-Dense & ARIA acceptance', {
  skip: playwrightMod
    ? false
    : 'set KOVA_WEB_PLAYWRIGHT=1 with Playwright installed to run live 3-browser Chromium/Firefox/WebKit E2E',
  timeout: 90000,
}, async () => {
  const srv = await startBoundedDataHttpServer({ logicalTotalRows: 1_000_000, colCount: 40 });
  try {
    for (const engineName of ['chromium', 'firefox', 'webkit']) {
      if (!playwrightMod[engineName]) continue;
      const browser = await playwrightMod[engineName].launch();
      try {
        const page = await browser.newPage({ viewport: { width: 1280, height: 720 } });
        const errors = [];
        page.on('pageerror', (e) => errors.push(e.message));
        await page.goto(`${srv.baseUrl}/harness.html`, { waitUntil: 'networkidle' });
        await page.waitForFunction(() => Boolean(window.__KOVA_DATA_DENSE__));

        const res = await page.evaluate(async () => {
          const h = window.__KOVA_DATA_DENSE__;
          const win1 = h.grid.compute_window_2d(h.store.effective_row_count());
          const vaxCount = h.overlay.getMetrics().nodeCount;
          h.grid.resize(800, 480, 1.5, window.devicePixelRatio || 1, h.store.effective_row_count());
          const winResized = h.grid.compute_window_2d(h.store.effective_row_count());
          return {
            firstPaintMs: h.firstPaintMs,
            totalRows: h.store.effective_row_count(),
            leftPinned: win1.left_pinned_cols.length,
            rightPinned: win1.right_pinned_cols.length,
            vaxCount,
            resizedVisibleRows: winResized.visible_row_end - winResized.visible_row_start,
          };
        });

        assert.equal(res.totalRows, 1_000_000, `${engineName} totalRows mismatch`);
        assert.equal(res.leftPinned, 2, `${engineName} leftPinned mismatch`);
        assert.equal(res.rightPinned, 2, `${engineName} rightPinned mismatch`);
        assert.ok(res.vaxCount > 0 && res.vaxCount <= 256, `${engineName} ARIA overlay > 256`);
        assert.deepEqual(errors, [], `${engineName} emitted pageerror`);
      } finally {
        await browser.close();
      }
    }
  } finally {
    await srv.close();
  }
});
