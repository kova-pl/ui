/**
 * KOV-1721 Web SDK Data-Dense Client (Browser + Node ESM, zero framework deps).
 *
 * Mirrors the exact public `x/ui/surfaces/types.kova` (KOV-1718) DataProvider,
 * stable RowKey/ColumnKey, ColumnPin, DataWindowStore (LRU + frame-scoped RowViewToken
 * + snapshot_gen fencing), DataGridState (2D dual-axis windowing, frozen columns,
 * rectangular selection, TSV copy cap, inline edit + Chinese IME guard, pure EditIntent
 * + async ValidationOutcome), and wires directly into the existing KOV-1617 / KOV-1619
 * Web Self-Drawn runtime (`web/runtime/kova-ui-a11y.mjs`, `kova-ui-ime.mjs`,
 * `kova-ui-surface.mjs`, `kova-ui-agent.mjs`, `web_transfer.mjs`).
 *
 * Zero DBX SQL / transaction / driver types; zero new browser component framework.
 */

import {
  MAX_VIRTUAL_AX_NODES,
  VAX_FLAG_CLICKABLE,
  VAX_FLAG_FOCUSED,
  VAX_FLAG_SELECTED,
  encodeVirtualAxBackendId,
} from '../../web/runtime/kova-ui-a11y.mjs';
import {
  ImePhase,
  InputActorOrigin,
  computeScreenImeAnchor,
  createInputImeRouterMirror,
} from '../../web/runtime/kova-ui-ime.mjs';
import {
  encodeTransfer,
  decodeTransfer,
  DEFAULT_CLIPBOARD_LIMIT_BYTES,
} from '../../web/runtime/web_transfer.mjs';

export const DATA_DENSE_VAX_MAX_NODES = MAX_VIRTUAL_AX_NODES; // 256
export const DEFAULT_PREVIEW_MAX_CHARS = 128;

export const ColumnPin = Object.freeze({
  Left: 'Left',
  None: 'None',
  Right: 'Right',
});

export const ImeEditPhase = Object.freeze({
  Idle: 'Idle',
  Composing: 'Composing',
  Committed: 'Committed',
});

export const ValidationStatus = Object.freeze({
  Idle: 'Idle',
  Pending: 'Pending',
  Valid: 'Valid',
  Invalid: 'Invalid',
  StaleRejected: 'StaleRejected',
});

export const DataDenseError = Object.freeze({
  InvalidBudget: 'InvalidBudget',
  InvalidColumns: 'InvalidColumns',
  OutOfBounds: 'OutOfBounds',
  ReadOnlyCell: 'ReadOnlyCell',
  StaleRowView: 'StaleRowView',
  StaleGeneration: 'StaleGeneration',
  Cancelled: 'Cancelled',
  ImeComposing: 'ImeComposing',
  CopyBudgetExceeded: 'CopyBudgetExceeded',
  NotEditing: 'NotEditing',
  Disconnected: 'Disconnected',
});

const UTF8_ENCODER = new TextEncoder();

export function utf8Bytes(str) {
  return str ? UTF8_ENCODER.encode(String(str)).byteLength : 0;
}

export function clamp(v, lo, hi) {
  return Math.max(lo, Math.min(hi, v));
}

export function roundPx(v) {
  return Math.round(v * 100) / 100;
}

/**
 * Truncates huge cell strings for bounded cell-render & ARIA preview without copying full payload.
 */
export function boundedCellPreview(value, maxChars = DEFAULT_PREVIEW_MAX_CHARS) {
  if (value == null) return '';
  const s = String(value);
  if (s.length <= maxChars) return s;
  return `${s.slice(0, maxChars)}…[${utf8Bytes(s)}B]`;
}

/**
 * Mirrors `DataWindowStore` in `x/ui/surfaces/types.kova`:
 * - Open-ended streaming total (`total_rows: null | number`)
 * - Hard row & byte LRU budget (`max_cached_rows`, `max_cached_bytes`)
 * - Frame-scoped `RowViewToken` lease fencing (`begin_frame()`)
 * - Snapshot generation fencing (`snapshot_gen`, `cancelled`, `late_results_rejected`)
 */
export class BudgetedDataWindowStore {
  constructor(budget = {}) {
    const max_cached_rows = Number(budget.max_cached_rows ?? 128);
    const max_cached_bytes = Number(budget.max_cached_bytes ?? 524288);
    if (max_cached_rows <= 0 || max_cached_bytes <= 0) {
      throw new Error(DataDenseError.InvalidBudget);
    }
    this.budget = { max_cached_rows, max_cached_bytes };
    this.frame_epoch = 1;
    this.snapshot_gen = 0;
    this.cancelled = false;
    this.total_rows = null; // null => open-ended streaming total
    this.max_loaded_index = -1;
    this.lru_tick = 0;
    this.cached_bytes = 0;
    this.rows = new Map(); // row_index -> { row_index, row_key, cells, byte_size, last_touch, snapshot_gen }
    this.stats = {
      cached_rows: 0,
      cached_bytes: 0,
      high_water_rows: 0,
      high_water_bytes: 0,
      eviction_count: 0,
      pages_loaded: 0,
      late_results_rejected: 0,
      partial_patches_applied: 0,
    };
  }

  begin_frame() {
    this.frame_epoch += 1;
    return this.frame_epoch;
  }

  begin_snapshot_load(totalHint = null) {
    this.snapshot_gen += 1;
    this.cancelled = false;
    this.total_rows = totalHint;
    this.frame_epoch += 1;
    return this.snapshot_gen;
  }

  cancel_inflight() {
    this.cancelled = true;
    this.snapshot_gen += 1;
    this.frame_epoch += 1;
    return this.snapshot_gen;
  }

  reset() {
    this.snapshot_gen += 1;
    this.cancelled = false;
    this.total_rows = null;
    this.max_loaded_index = -1;
    this.rows.clear();
    this.cached_bytes = 0;
    this.stats.cached_rows = 0;
    this.stats.cached_bytes = 0;
    this.frame_epoch += 1;
    return this.snapshot_gen;
  }

  set_total_rows(snapGen, total) {
    if (this.cancelled) {
      this.stats.late_results_rejected += 1;
      return { ok: false, error: DataDenseError.Cancelled };
    }
    if (snapGen !== this.snapshot_gen) {
      this.stats.late_results_rejected += 1;
      return { ok: false, error: DataDenseError.StaleGeneration };
    }
    this.total_rows = total;
    return { ok: true };
  }

  effective_row_count() {
    if (this.total_rows !== null) return Math.max(0, this.total_rows);
    return Math.max(0, this.max_loaded_index + 1);
  }

  _evictForIncoming(incomingBytes, skipRowIndex = -1) {
    while (
      this.rows.size > 0 &&
      (this.rows.size >= this.budget.max_cached_rows ||
        this.cached_bytes + incomingBytes > this.budget.max_cached_bytes)
    ) {
      let victimKey = null;
      let oldestTick = Infinity;
      for (const [idx, rec] of this.rows.entries()) {
        if (idx === skipRowIndex) continue;
        if (rec.last_touch < oldestTick) {
          oldestTick = rec.last_touch;
          victimKey = idx;
        }
      }
      if (victimKey === null) break;
      const victim = this.rows.get(victimKey);
      this.rows.delete(victimKey);
      this.cached_bytes = Math.max(0, this.cached_bytes - victim.byte_size);
      this.stats.eviction_count += 1;
    }
  }

  apply_snapshot_row(snapGen, rowIndex, rowKey, cells) {
    if (this.cancelled) {
      this.stats.late_results_rejected += 1;
      return { ok: false, error: DataDenseError.Cancelled };
    }
    if (snapGen !== this.snapshot_gen) {
      this.stats.late_results_rejected += 1;
      return { ok: false, error: DataDenseError.StaleGeneration };
    }
    let byteSize = 32;
    for (let i = 0; i < cells.length; i++) {
      byteSize += utf8Bytes(cells[i]);
    }
    // Bound single-row cache accounting if a single huge field exceeds budget:
    // store bounded preview in cache if full row alone exceeds max_cached_bytes.
    let storedCells = cells;
    let truncatedHugeField = false;
    if (byteSize > this.budget.max_cached_bytes) {
      truncatedHugeField = true;
      storedCells = cells.map((c) => boundedCellPreview(c, 512));
      byteSize = 32;
      for (let i = 0; i < storedCells.length; i++) {
        byteSize += utf8Bytes(storedCells[i]);
      }
    }

    const existing = this.rows.get(rowIndex);
    if (existing) {
      this.cached_bytes = Math.max(0, this.cached_bytes - existing.byte_size);
      this.rows.delete(rowIndex);
    }
    this._evictForIncoming(byteSize, rowIndex);

    this.lru_tick += 1;
    this.rows.set(rowIndex, {
      row_index: rowIndex,
      row_key: rowKey,
      cells: storedCells,
      byte_size: byteSize,
      last_touch: this.lru_tick,
      snapshot_gen: snapGen,
      truncated_huge_field: truncatedHugeField,
    });
    this.cached_bytes += byteSize;
    if (rowIndex > this.max_loaded_index) this.max_loaded_index = rowIndex;
    this.stats.cached_rows = this.rows.size;
    this.stats.cached_bytes = this.cached_bytes;
    if (this.rows.size > this.stats.high_water_rows) {
      this.stats.high_water_rows = this.rows.size;
    }
    if (this.cached_bytes > this.stats.high_water_bytes) {
      this.stats.high_water_bytes = this.cached_bytes;
    }
    return { ok: true, truncatedHugeField };
  }

  apply_partial_patch(snapGen, rowIndex, rowKey, colIndex, newValue) {
    if (this.cancelled) {
      this.stats.late_results_rejected += 1;
      return { ok: false, error: DataDenseError.Cancelled };
    }
    if (snapGen !== this.snapshot_gen) {
      this.stats.late_results_rejected += 1;
      return { ok: false, error: DataDenseError.StaleGeneration };
    }
    const existing = this.rows.get(rowIndex);
    if (!existing || existing.row_key !== rowKey) {
      return { ok: false, error: DataDenseError.OutOfBounds };
    }
    if (colIndex < 0 || colIndex >= existing.cells.length) {
      return { ok: false, error: DataDenseError.OutOfBounds };
    }
    const oldBytes = utf8Bytes(existing.cells[colIndex]);
    const nextVal = utf8Bytes(newValue) > this.budget.max_cached_bytes / 2
      ? boundedCellPreview(newValue, 512)
      : String(newValue);
    const newBytes = utf8Bytes(nextVal);
    const delta = newBytes - oldBytes;
    if (delta > 0) this._evictForIncoming(delta, rowIndex);
    existing.cells[colIndex] = nextVal;
    existing.byte_size = Math.max(32, existing.byte_size + delta);
    this.cached_bytes = Math.max(0, this.cached_bytes + delta);
    this.lru_tick += 1;
    existing.last_touch = this.lru_tick;
    this.stats.cached_bytes = this.cached_bytes;
    if (this.cached_bytes > this.stats.high_water_bytes) {
      this.stats.high_water_bytes = this.cached_bytes;
    }
    this.stats.partial_patches_applied += 1;
    return { ok: true };
  }

  record_page_loaded() {
    this.stats.pages_loaded += 1;
  }

  acquire_row_view(rowIndex) {
    const rec = this.rows.get(rowIndex);
    if (!rec) return null;
    this.lru_tick += 1;
    rec.last_touch = this.lru_tick;
    return Object.freeze({
      row_index: rec.row_index,
      row_key: rec.row_key,
      frame_epoch: this.frame_epoch,
      snapshot_gen: this.snapshot_gen,
    });
  }

  read_cell(token, colIndex) {
    if (
      !token ||
      token.frame_epoch !== this.frame_epoch ||
      token.snapshot_gen !== this.snapshot_gen
    ) {
      return { ok: false, error: DataDenseError.StaleRowView };
    }
    const rec = this.rows.get(token.row_index);
    if (!rec || rec.row_key !== token.row_key) {
      return { ok: false, error: DataDenseError.StaleRowView };
    }
    if (colIndex < 0 || colIndex >= rec.cells.length) {
      return { ok: false, error: DataDenseError.OutOfBounds };
    }
    return { ok: true, value: rec.cells[colIndex] };
  }

  read_cell_direct(rowIndex, colIndex) {
    const rec = this.rows.get(rowIndex);
    if (!rec || colIndex < 0 || colIndex >= rec.cells.length) return null;
    return rec.cells[colIndex];
  }

  row_key_at(rowIndex) {
    return this.rows.get(rowIndex)?.row_key ?? null;
  }

  cached_row_count() {
    return this.rows.size;
  }
}

/**
 * Real HTTP Bounded DataProvider backed by `fetch` + `AbortController`.
 */
export class HttpBoundedDataProvider {
  constructor(baseUrl, options = {}) {
    this.baseUrl = String(baseUrl).replace(/\/$/, '');
    this.fetchImpl = options.fetch ?? globalThis.fetch.bind(globalThis);
    this.inflight = new Set();
    this.metrics = {
      requestsStarted: 0,
      requestsSucceeded: 0,
      abortedCount: 0,
      disconnectErrors: 0,
      lateResponsesIgnored: 0,
      bytesReceived: 0,
    };
  }

  cancelAllInflight() {
    let count = 0;
    for (const ctrl of this.inflight) {
      ctrl.abort(new Error('Cancelled by DataProvider'));
      count += 1;
    }
    this.inflight.clear();
    return count;
  }

  async fetchWindow(store, params = {}) {
    const snapGen = params.snapshot_gen ?? store.snapshot_gen;
    const offset = Math.max(0, Number(params.offset ?? 0));
    const limit = Math.max(1, Number(params.limit ?? 32));
    const colOffset = Math.max(0, Number(params.colOffset ?? 0));
    const colLimit = Math.max(1, Number(params.colLimit ?? 40));
    const qs = new URLSearchParams({
      gen: String(snapGen),
      offset: String(offset),
      limit: String(limit),
      colOffset: String(colOffset),
      colLimit: String(colLimit),
    });
    if (params.delayMs) qs.set('delayMs', String(params.delayMs));
    if (params.dropAfterBytes) qs.set('dropAfterBytes', String(params.dropAfterBytes));
    if (params.hugeFieldBytes) qs.set('hugeFieldBytes', String(params.hugeFieldBytes));
    if (params.mode) qs.set('mode', String(params.mode));

    const controller = new AbortController();
    this.inflight.add(controller);
    this.metrics.requestsStarted += 1;
    try {
      const resp = await this.fetchImpl(`${this.baseUrl}/api/data/window?${qs.toString()}`, {
        signal: controller.signal,
      });
      if (!resp.ok) {
        this.metrics.disconnectErrors += 1;
        return { ok: false, error: DataDenseError.Disconnected, status: resp.status };
      }
      const rawText = await resp.text();
      this.metrics.bytesReceived += utf8Bytes(rawText);
      const payload = JSON.parse(rawText);

      // Apply total_rows hint & rows into store under strict snapshot_gen fencing
      const totalRes = store.set_total_rows(payload.snapshot_gen, payload.total_rows ?? null);
      if (!totalRes.ok) {
        this.metrics.lateResponsesIgnored += 1;
        return { ok: false, error: totalRes.error, late: true };
      }
      let applied = 0;
      let rejected = 0;
      let truncatedHugeFields = 0;
      for (const row of payload.rows) {
        const res = store.apply_snapshot_row(
          payload.snapshot_gen,
          row.row_index,
          row.row_key,
          row.cells,
        );
        if (res.ok) {
          applied += 1;
          if (res.truncatedHugeField) truncatedHugeFields += 1;
        } else {
          rejected += 1;
        }
      }
      if (applied > 0) store.record_page_loaded();
      this.metrics.requestsSucceeded += 1;
      return {
        ok: true,
        snapshot_gen: payload.snapshot_gen,
        total_rows: payload.total_rows,
        applied,
        rejected,
        truncatedHugeFields,
      };
    } catch (err) {
      if (controller.signal.aborted || err?.name === 'AbortError') {
        this.metrics.abortedCount += 1;
        return { ok: false, error: DataDenseError.Cancelled };
      }
      this.metrics.disconnectErrors += 1;
      return { ok: false, error: DataDenseError.Disconnected, detail: String(err?.message ?? err) };
    } finally {
      this.inflight.delete(controller);
    }
  }

  async fetchPartialPatch(store, params = {}) {
    const qs = new URLSearchParams({
      gen: String(params.snapshot_gen ?? store.snapshot_gen),
      rowIndex: String(params.rowIndex ?? 0),
      colIndex: String(params.colIndex ?? 2),
      value: String(params.value ?? 'patched'),
    });
    if (params.delayMs) qs.set('delayMs', String(params.delayMs));
    const controller = new AbortController();
    this.inflight.add(controller);
    this.metrics.requestsStarted += 1;
    try {
      const resp = await this.fetchImpl(`${this.baseUrl}/api/data/patch?${qs.toString()}`, {
        signal: controller.signal,
      });
      const rawText = await resp.text();
      this.metrics.bytesReceived += utf8Bytes(rawText);
      const patch = JSON.parse(rawText);
      const res = store.apply_partial_patch(
        patch.snapshot_gen,
        patch.row_index,
        patch.row_key,
        patch.col_index,
        patch.new_value,
      );
      if (!res.ok) {
        this.metrics.lateResponsesIgnored += 1;
        return { ok: false, error: res.error };
      }
      this.metrics.requestsSucceeded += 1;
      return { ok: true, patch };
    } catch (err) {
      if (controller.signal.aborted || err?.name === 'AbortError') {
        this.metrics.abortedCount += 1;
        return { ok: false, error: DataDenseError.Cancelled };
      }
      this.metrics.disconnectErrors += 1;
      return { ok: false, error: DataDenseError.Disconnected };
    } finally {
      this.inflight.delete(controller);
    }
  }

  async validateEditIntent(editIntent, options = {}) {
    const qs = options.delayMs ? `?delayMs=${encodeURIComponent(options.delayMs)}` : '';
    const controller = new AbortController();
    this.inflight.add(controller);
    this.metrics.requestsStarted += 1;
    try {
      const resp = await this.fetchImpl(`${this.baseUrl}/api/data/validate${qs}`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(editIntent),
        signal: controller.signal,
      });
      const rawText = await resp.text();
      this.metrics.bytesReceived += utf8Bytes(rawText);
      const outcome = JSON.parse(rawText);
      this.metrics.requestsSucceeded += 1;
      return { ok: true, outcome };
    } catch (err) {
      if (controller.signal.aborted || err?.name === 'AbortError') {
        this.metrics.abortedCount += 1;
        return { ok: false, error: DataDenseError.Cancelled };
      }
      this.metrics.disconnectErrors += 1;
      return { ok: false, error: DataDenseError.Disconnected };
    } finally {
      this.inflight.delete(controller);
    }
  }
}

// Binary RenderTape opcode constants matching web/runtime/kova-ui-surface.mjs
const OP_BEGIN_PATH = 0;
const OP_RECT = 7;
const OP_ROUNDED_RECT = 8;
const OP_SAVE = 10;
const OP_RESTORE = 11;
const OP_FILL_COLOR = 16;
const OP_STROKE_COLOR = 17;
const OP_STROKE_WIDTH = 18;
const OP_CLIP = 23;
const OP_FILL = 24;
const OP_STROKE = 25;

class MiniTapeBuilder {
  constructor() {
    this.words = [];
  }

  emit(opcode, args = [], flags = 0, animMask = 0) {
    const hdr =
      (opcode & 0xff) |
      ((args.length & 0xff) << 8) |
      ((animMask & 0xff) << 16) |
      ((flags & 0xff) << 24);
    this.words.push({ kind: 'u32', v: hdr >>> 0 });
    for (let i = 0; i < args.length; i++) {
      this.words.push({ kind: 'f32', v: args[i] });
    }
  }

  toUint8Array() {
    const out = new Uint8Array(this.words.length * 4);
    const dv = new DataView(out.buffer);
    for (let i = 0; i < this.words.length; i++) {
      const w = this.words[i];
      if (w.kind === 'u32') dv.setUint32(i * 4, w.v, true);
      else dv.setFloat32(i * 4, w.v, true);
    }
    return out;
  }
}

/**
 * Mirrors `DataGridState` in `x/ui/surfaces/types.kova` and wires it into
 * KOV-1617 (`kova-ui-a11y.mjs`, `kova-ui-ime.mjs`, `kova-ui-agent.mjs`) &
 * KOV-1619 (`kova-ui-surface.mjs`, `web_transfer.mjs`).
 */
export class WebDataGridController {
  constructor(columns, viewport = {}, options = {}) {
    if (!Array.isArray(columns) || columns.length === 0) {
      throw new Error(DataDenseError.InvalidColumns);
    }
    this.columns = columns.map((c, idx) => ({
      index: idx,
      col_key: Number(c.col_key),
      title: String(c.title),
      width: Math.max(24, Number(c.width ?? 120)),
      pin: c.pin ?? ColumnPin.None,
      editable: Boolean(c.editable),
    }));
    this.viewport = {
      width: Number(viewport.width ?? 1280),
      height: Number(viewport.height ?? 720),
      header_height: Number(viewport.header_height ?? 32),
      row_height: Number(viewport.row_height ?? 24),
      overscan_rows: Number(viewport.overscan_rows ?? 2),
      overscan_cols: Number(viewport.overscan_cols ?? 1),
      zoom: Number(viewport.zoom ?? 1.0),
      dpr: Number(viewport.dpr ?? 2.0),
    };
    this.scroll_x = 0;
    this.scroll_y = 0;
    this.active_cell = { row: 0, col: 0 };
    this.selection_anchor = { row: 0, col: 0 };
    this.snapshot_gen = 0;
    this.editing = false;
    this.edit_draft = '';
    this.edit_original = '';
    this.ime_phase = ImeEditPhase.Idle;
    this.ime_preedit = '';
    this.intent_seq = 0;
    this.last_validation = {
      intent_seq: 0,
      snapshot_gen: 0,
      status: ValidationStatus.Idle,
      message: '',
    };
    this.imeRouter = options.imeRouter ?? createInputImeRouterMirror();
    this.surfaceNodeId = Number(options.surfaceNodeId ?? 700);
    this.imeEventSeq = 1;
    this.imeRouter.focusTarget(this.surfaceNodeId, true);
  }

  sync_generation(snapGen) {
    if (snapGen !== this.snapshot_gen) {
      this.snapshot_gen = snapGen;
      if (this.editing) this.cancel_edit();
    }
  }

  resize(width, height, zoom = this.viewport.zoom, dpr = this.viewport.dpr, totalRowsKnown = 0) {
    this.viewport.width = Math.max(160, Number(width));
    this.viewport.height = Math.max(120, Number(height));
    this.viewport.zoom = clamp(Number(zoom), 0.5, 4.0);
    this.viewport.dpr = clamp(Number(dpr), 1.0, 4.0);
    this.scroll_to(this.scroll_x, this.scroll_y, totalRowsKnown);
    return this.compute_window_2d(totalRowsKnown);
  }

  _partitionColumns() {
    const left = [];
    const scroll = [];
    const right = [];
    for (const c of this.columns) {
      if (c.pin === ColumnPin.Left) left.push(c);
      else if (c.pin === ColumnPin.Right) right.push(c);
      else scroll.push(c);
    }
    return { left, scroll, right };
  }

  scroll_to(x, y, totalRowsKnown) {
    const { left, scroll, right } = this._partitionColumns();
    const leftW = left.reduce((s, c) => s + c.width, 0);
    const rightW = right.reduce((s, c) => s + c.width, 0);
    const scrollTotalW = scroll.reduce((s, c) => s + c.width, 0);
    const effW = this.viewport.width / this.viewport.zoom;
    const effH = this.viewport.height / this.viewport.zoom;
    const centerW = Math.max(0, effW - leftW - rightW);
    const maxScrollX = Math.max(0, scrollTotalW - centerW);
    const bodyH = Math.max(0, effH - this.viewport.header_height);
    const maxScrollY = Math.max(0, totalRowsKnown * this.viewport.row_height - bodyH);
    this.scroll_x = clamp(Number(x), 0, maxScrollX);
    this.scroll_y = clamp(Number(y), 0, maxScrollY);
  }

  compute_window_2d(totalRowsKnown) {
    const { left, scroll, right } = this._partitionColumns();
    const effW = this.viewport.width / this.viewport.zoom;
    const effH = this.viewport.height / this.viewport.zoom;
    const leftW = left.reduce((s, c) => s + c.width, 0);
    const rightW = right.reduce((s, c) => s + c.width, 0);
    const centerW = Math.max(0, effW - leftW - rightW);
    const bodyH = Math.max(0, effH - this.viewport.header_height);
    const rowH = this.viewport.row_height;

    const total = Math.max(0, totalRowsKnown);
    const maxScrollY = Math.max(0, total * rowH - bodyH);
    const sy = clamp(this.scroll_y, 0, maxScrollY);
    const visRowStart = Math.min(total, Math.floor(sy / rowH));
    const visRowCount = total > 0 ? Math.min(total - visRowStart, Math.ceil(bodyH / rowH)) : 0;
    const visRowEnd = visRowStart + visRowCount;
    const renderRowStart = Math.max(0, visRowStart - this.viewport.overscan_rows);
    const renderRowEnd = Math.min(total, visRowEnd + this.viewport.overscan_rows);

    const scrollTotalW = scroll.reduce((s, c) => s + c.width, 0);
    const sx = clamp(this.scroll_x, 0, Math.max(0, scrollTotalW - centerW));

    let curX = 0;
    let firstVisScroll = -1;
    let lastVisScroll = -1;
    for (let i = 0; i < scroll.length; i++) {
      const colStart = curX;
      const colEnd = curX + scroll[i].width;
      curX = colEnd;
      if (colEnd > sx && colStart < sx + centerW) {
        if (firstVisScroll === -1) firstVisScroll = i;
        lastVisScroll = i;
      }
    }
    const scrollStart = firstVisScroll === -1
      ? 0
      : Math.max(0, firstVisScroll - this.viewport.overscan_cols);
    const scrollEnd = lastVisScroll === -1
      ? 0
      : Math.min(scroll.length, lastVisScroll + 1 + this.viewport.overscan_cols);

    const leftPinned = [];
    let lx = 0;
    for (const c of left) {
      leftPinned.push({ ...c, x: roundPx(lx) });
      lx += c.width;
    }

    const scrollableVisible = [];
    let accX = 0;
    for (let i = 0; i < scroll.length; i++) {
      if (i >= scrollStart && i < scrollEnd) {
        scrollableVisible.push({ ...scroll[i], x: roundPx(leftW + (accX - sx)) });
      }
      accX += scroll[i].width;
    }

    const rightPinned = [];
    let rx = Math.max(leftW, effW - rightW);
    for (const c of right) {
      rightPinned.push({ ...c, x: roundPx(rx) });
      rx += c.width;
    }

    return {
      effective_width: roundPx(effW),
      effective_height: roundPx(effH),
      scroll_x: roundPx(sx),
      scroll_y: roundPx(sy),
      visible_row_start: visRowStart,
      visible_row_end: visRowEnd,
      render_row_start: renderRowStart,
      render_row_end: renderRowEnd,
      left_pinned_width: leftW,
      right_pinned_width: rightW,
      center_viewport_width: roundPx(centerW),
      left_pinned_cols: leftPinned,
      scrollable_cols: scrollableVisible,
      right_pinned_cols: rightPinned,
    };
  }

  get_selection_range() {
    const r0 = Math.min(this.selection_anchor.row, this.active_cell.row);
    const r1 = Math.max(this.selection_anchor.row, this.active_cell.row);
    const c0 = Math.min(this.selection_anchor.col, this.active_cell.col);
    const c1 = Math.max(this.selection_anchor.col, this.active_cell.col);
    return { start: { row: r0, col: c0 }, end: { row: r1, col: c1 } };
  }

  select_cell(row, col, totalRowsKnown) {
    if (row < 0 || row >= totalRowsKnown || col < 0 || col >= this.columns.length) {
      return { ok: false, error: DataDenseError.OutOfBounds };
    }
    this.active_cell = { row, col };
    this.selection_anchor = { row, col };
    return { ok: true };
  }

  extend_selection_to(row, col, totalRowsKnown) {
    if (row < 0 || row >= totalRowsKnown || col < 0 || col >= this.columns.length) {
      return { ok: false, error: DataDenseError.OutOfBounds };
    }
    this.active_cell = { row, col };
    return { ok: true };
  }

  extract_copy_tsv(store, maxBytes = DEFAULT_CLIPBOARD_LIMIT_BYTES) {
    const { start, end } = this.get_selection_range();
    const lines = [];
    let totalBytes = 0;
    for (let r = start.row; r <= end.row; r++) {
      const cells = [];
      for (let c = start.col; c <= end.col; c++) {
        const val = store.read_cell_direct(r, c) ?? '';
        cells.push(val.replace(/\t/g, ' ').replace(/\r?\n/g, ' '));
      }
      const line = cells.join('\t');
      const addBytes = utf8Bytes(line) + (lines.length > 0 ? 1 : 0);
      if (totalBytes + addBytes > maxBytes) {
        return { ok: false, error: DataDenseError.CopyBudgetExceeded, bytesAttempted: totalBytes + addBytes };
      }
      totalBytes += addBytes;
      lines.push(line);
    }
    const text = lines.join('\n');
    return { ok: true, text, bytes: totalBytes };
  }

  build_kvt1_clipboard_payload(store, maxBytes = DEFAULT_CLIPBOARD_LIMIT_BYTES) {
    const tsv = this.extract_copy_tsv(store, maxBytes);
    if (!tsv.ok) return tsv;
    const encoded = encodeTransfer([
      new Map([['text/plain', UTF8_ENCODER.encode(tsv.text)]]),
    ]);
    const roundtrip = decodeTransfer(encoded);
    return {
      ok: true,
      tsv: tsv.text,
      bytes: tsv.bytes,
      kvt1Bytes: encoded.byteLength,
      mimeCount: roundtrip[0].size,
    };
  }

  begin_edit(store) {
    const col = this.columns[this.active_cell.col];
    if (!col) return { ok: false, error: DataDenseError.OutOfBounds };
    if (!col.editable) return { ok: false, error: DataDenseError.ReadOnlyCell };
    const current = store.read_cell_direct(this.active_cell.row, this.active_cell.col);
    if (current === null) return { ok: false, error: DataDenseError.OutOfBounds };
    this.editing = true;
    this.edit_original = current;
    this.edit_draft = current;
    this.ime_phase = ImeEditPhase.Idle;
    this.ime_preedit = '';
    return { ok: true };
  }

  update_draft(draft) {
    if (!this.editing) return;
    this.edit_draft = String(draft);
  }

  ime_composition_update(preedit) {
    if (!this.editing) return;
    this.ime_phase = ImeEditPhase.Composing;
    this.ime_preedit = String(preedit);
    this.imeEventSeq += 1;
    this.imeRouter.beginOrUpdatePreedit(this.imeEventSeq, this.ime_preedit, 0, this.ime_preedit.length);
  }

  ime_composition_commit(committed) {
    if (!this.editing) return { ok: false, error: DataDenseError.NotEditing };
    this.imeEventSeq += 1;
    const res = this.imeRouter.commitImeText(this.imeEventSeq, String(committed));
    this.ime_phase = ImeEditPhase.Committed;
    this.ime_preedit = '';
    if (res.ok) {
      this.edit_draft += String(committed);
    }
    return res;
  }

  ime_composition_cancel() {
    if (!this.editing) return;
    this.imeEventSeq += 1;
    this.imeRouter.cancelImePreedit(this.imeEventSeq);
    this.ime_phase = ImeEditPhase.Idle;
    this.ime_preedit = '';
  }

  ime_post_commit_char(ch) {
    this.imeEventSeq += 1;
    return this.imeRouter.dispatchTextInput(this.imeEventSeq, InputActorOrigin.HumanInteractive, String(ch));
  }

  is_ime_composing() {
    return this.ime_phase === ImeEditPhase.Composing ||
      this.imeRouter.state.imePhase === ImePhase.ComposingPreedit;
  }

  compute_active_cell_ime_anchor(surfaceRect = { left: 0, top: 0, width: this.viewport.width, height: this.viewport.height }) {
    const win = this.compute_window_2d(Math.max(1, this.active_cell.row + 1));
    const allVisibleCols = [
      ...win.left_pinned_cols,
      ...win.scrollable_cols,
      ...win.right_pinned_cols,
    ];
    const colEntry = allVisibleCols.find((c) => c.index === this.active_cell.col) ?? allVisibleCols[0];
    const cellX = colEntry ? colEntry.x : 0;
    const cellY = this.viewport.header_height + (this.active_cell.row * this.viewport.row_height - win.scroll_y);
    const boxGeom = {
      ime_candidate_anchor: {
        x: cellX + 6,
        y: cellY + 4,
        w: 2,
        h: Math.max(14, this.viewport.row_height - 8),
      },
    };
    return computeScreenImeAnchor(boxGeom, surfaceRect, {
      scaleX: this.viewport.zoom,
      scaleY: this.viewport.zoom,
      viewport: { x: 0, y: 0, w: this.viewport.width, h: this.viewport.height },
    });
  }

  commit_edit(store) {
    if (!this.editing) return { ok: false, error: DataDenseError.NotEditing };
    if (this.is_ime_composing()) return { ok: false, error: DataDenseError.ImeComposing };
    const col = this.columns[this.active_cell.col];
    const rowKey = store.row_key_at(this.active_cell.row);
    if (!col || rowKey === null) return { ok: false, error: DataDenseError.OutOfBounds };
    this.intent_seq += 1;
    const intent = {
      row_key: rowKey,
      column_key: col.col_key,
      old_value: this.edit_original,
      new_value: this.edit_draft,
      snapshot_gen: this.snapshot_gen,
      intent_seq: this.intent_seq,
    };
    this.editing = false;
    this.ime_phase = ImeEditPhase.Idle;
    this.ime_preedit = '';
    this.last_validation = {
      intent_seq: intent.intent_seq,
      snapshot_gen: intent.snapshot_gen,
      status: ValidationStatus.Pending,
      message: '',
    };
    return { ok: true, intent };
  }

  cancel_edit() {
    if (this.is_ime_composing()) {
      this.ime_composition_cancel();
    }
    this.editing = false;
    this.edit_draft = '';
    this.edit_original = '';
    this.ime_phase = ImeEditPhase.Idle;
    this.ime_preedit = '';
  }

  apply_validation(outcome) {
    if (
      outcome.snapshot_gen !== this.snapshot_gen ||
      outcome.intent_seq !== this.intent_seq
    ) {
      this.last_validation = {
        intent_seq: outcome.intent_seq,
        snapshot_gen: outcome.snapshot_gen,
        status: ValidationStatus.StaleRejected,
        message: 'stale validation ignored',
      };
      return false;
    }
    this.last_validation = { ...outcome };
    return true;
  }

  handle_key(key, shiftKey, store, totalRowsKnown) {
    if (this.editing) {
      if (key === 'Escape') {
        if (this.is_ime_composing()) {
          // Cancel ONLY preedit; keep edit session & draft intact!
          this.ime_composition_cancel();
          return { ok: true, action: 'ime_preedit_cancelled' };
        }
        this.cancel_edit();
        return { ok: true, action: 'edit_cancelled' };
      }
      if (key === 'Enter') {
        if (this.is_ime_composing()) {
          return { ok: false, error: DataDenseError.ImeComposing };
        }
        return this.commit_edit(store);
      }
      return { ok: true, action: 'edit_passthrough' };
    }

    const maxRow = Math.max(0, totalRowsKnown - 1);
    const maxCol = this.columns.length - 1;
    let nextRow = this.active_cell.row;
    let nextCol = this.active_cell.col;
    const pageRows = Math.max(1, Math.floor((this.viewport.height / this.viewport.zoom - this.viewport.header_height) / this.viewport.row_height));

    if (key === 'ArrowDown') nextRow = Math.min(maxRow, nextRow + 1);
    else if (key === 'ArrowUp') nextRow = Math.max(0, nextRow - 1);
    else if (key === 'ArrowRight') nextCol = Math.min(maxCol, nextCol + 1);
    else if (key === 'ArrowLeft') nextCol = Math.max(0, nextCol - 1);
    else if (key === 'PageDown') nextRow = Math.min(maxRow, nextRow + pageRows);
    else if (key === 'PageUp') nextRow = Math.max(0, nextRow - pageRows);
    else if (key === 'Home') nextCol = 0;
    else if (key === 'End') nextCol = maxCol;
    else if (key === 'F2' || key === 'Enter') {
      return this.begin_edit(store);
    } else {
      return { ok: true, action: 'noop' };
    }

    if (shiftKey) {
      return this.extend_selection_to(nextRow, nextCol, totalRowsKnown);
    }
    return this.select_cell(nextRow, nextCol, totalRowsKnown);
  }

  /**
   * Projects <= 256 VirtualAX descriptors directly compatible with `web/runtime/kova-ui-a11y.mjs`.
   * Stable keys follow KOV-1718 convention: `grid:r<row_key>:c<col_key>`.
   */
  project_virtual_ax_descriptors(store, totalRowsKnown) {
    const win = this.compute_window_2d(totalRowsKnown);
    const visibleCols = [
      ...win.left_pinned_cols,
      ...win.scrollable_cols,
      ...win.right_pinned_cols,
    ];
    const descriptors = [];
    const range = this.get_selection_range();

    // 1. Column header descriptors (bounded)
    for (let i = 0; i < visibleCols.length && descriptors.length < DATA_DENSE_VAX_MAX_NODES; i++) {
      const col = visibleCols[i];
      const virtualId = (col.col_key & 0xffff) >>> 0;
      descriptors.push({
        stable_key: `grid:hdr:c${col.col_key}`,
        role: 'ColumnHeader',
        label: col.title,
        value: col.pin === ColumnPin.None ? '' : `pinned:${col.pin}`,
        bounds_in_surface: {
          x: roundPx(col.x * this.viewport.zoom),
          y: 0,
          w: roundPx(col.width * this.viewport.zoom),
          h: roundPx(this.viewport.header_height * this.viewport.zoom),
        },
        node_id: this.surfaceNodeId,
        virtual_id: virtualId,
        backend_node_id: encodeVirtualAxBackendId(this.surfaceNodeId, virtualId),
        flags: VAX_FLAG_CLICKABLE,
        focusable: false,
      });
    }

    // 2. Visible 2D cell descriptors (hard-capped <= 256)
    for (
      let r = win.visible_row_start;
      r < win.visible_row_end && descriptors.length < DATA_DENSE_VAX_MAX_NODES;
      r++
    ) {
      const rowKey = store.row_key_at(r) ?? (100000 + r);
      const yCss = (this.viewport.header_height + (r * this.viewport.row_height - win.scroll_y)) * this.viewport.zoom;
      for (
        let ci = 0;
        ci < visibleCols.length && descriptors.length < DATA_DENSE_VAX_MAX_NODES;
        ci++
      ) {
        const col = visibleCols[ci];
        const rawVal = store.read_cell_direct(r, col.index) ?? '';
        const preview = boundedCellPreview(rawVal, 64);
        const isFocused = this.active_cell.row === r && this.active_cell.col === col.index;
        const isSelected =
          r >= range.start.row && r <= range.end.row &&
          col.index >= range.start.col && col.index <= range.end.col;
        let flags = VAX_FLAG_CLICKABLE;
        if (isFocused) flags |= VAX_FLAG_FOCUSED;
        if (isSelected) flags |= VAX_FLAG_SELECTED;
        const virtualId = (((r & 0xffff) << 8) | (col.col_key & 0xff)) >>> 0;
        descriptors.push({
          stable_key: `grid:r${rowKey}:c${col.col_key}`,
          role: 'Cell',
          label: `${col.title} row ${r}`,
          value: preview,
          badge: isFocused ? 'ACTIVE' : '',
          bounds_in_surface: {
            x: roundPx(col.x * this.viewport.zoom),
            y: roundPx(yCss),
            w: roundPx(col.width * this.viewport.zoom),
            h: roundPx(this.viewport.row_height * this.viewport.zoom),
          },
          node_id: this.surfaceNodeId,
          virtual_id: virtualId,
          backend_node_id: encodeVirtualAxBackendId(this.surfaceNodeId, virtualId),
          flags,
          focused: isFocused,
          selected: isSelected,
          focusable: true,
        });
      }
    }
    return descriptors;
  }

  /**
   * Emits a real binary RenderTape (compatible with `web/runtime/kova-ui-surface.mjs`)
   * for frozen + scrollable grid regions.
   */
  encode_render_tape(totalRowsKnown) {
    const win = this.compute_window_2d(totalRowsKnown);
    const tb = new MiniTapeBuilder();
    const z = this.viewport.zoom;
    const hdrH = this.viewport.header_height * z;
    const rowH = this.viewport.row_height * z;

    // Background fill
    tb.emit(OP_FILL_COLOR, [0.043, 0.051, 0.063, 1.0]);
    tb.emit(OP_BEGIN_PATH);
    tb.emit(OP_RECT, [0, 0, this.viewport.width, this.viewport.height]);
    tb.emit(OP_FILL);

    // Header bar
    tb.emit(OP_FILL_COLOR, [0.078, 0.098, 0.125, 1.0]);
    tb.emit(OP_BEGIN_PATH);
    tb.emit(OP_RECT, [0, 0, this.viewport.width, hdrH]);
    tb.emit(OP_FILL);

    // Scrollable center clip region
    tb.emit(OP_SAVE);
    tb.emit(OP_BEGIN_PATH);
    tb.emit(OP_RECT, [
      win.left_pinned_width * z,
      hdrH,
      win.center_viewport_width * z,
      Math.max(1, this.viewport.height - hdrH),
    ]);
    tb.emit(OP_CLIP);
    for (let r = win.visible_row_start; r < win.visible_row_end; r++) {
      const y = hdrH + (r * this.viewport.row_height - win.scroll_y) * z;
      const even = (r & 1) === 0;
      tb.emit(OP_FILL_COLOR, even ? [0.055, 0.066, 0.082, 1.0] : [0.068, 0.080, 0.098, 1.0]);
      for (let i = 0; i < win.scrollable_cols.length; i++) {
        const c = win.scrollable_cols[i];
        tb.emit(OP_BEGIN_PATH);
    tb.emit(OP_RECT, [c.x * z + 1, y + 1, Math.max(1, c.width * z - 2), Math.max(1, rowH - 2)]);
        tb.emit(OP_FILL);
      }
    }
    tb.emit(OP_RESTORE);

    // Left + Right frozen columns painted on top of center clip
    const pinned = [...win.left_pinned_cols, ...win.right_pinned_cols];
    for (let r = win.visible_row_start; r < win.visible_row_end; r++) {
      const y = hdrH + (r * this.viewport.row_height - win.scroll_y) * z;
      tb.emit(OP_FILL_COLOR, [0.090, 0.112, 0.145, 1.0]);
      for (let i = 0; i < pinned.length; i++) {
        const c = pinned[i];
        tb.emit(OP_BEGIN_PATH);
    tb.emit(OP_RECT, [c.x * z + 1, y + 1, Math.max(1, c.width * z - 2), Math.max(1, rowH - 2)]);
        tb.emit(OP_FILL);
      }
    }

    // Active cell highlight ring
    const allCols = [...win.left_pinned_cols, ...win.scrollable_cols, ...win.right_pinned_cols];
    const activeCol = allCols.find((c) => c.index === this.active_cell.col);
    if (
      activeCol &&
      this.active_cell.row >= win.visible_row_start &&
      this.active_cell.row < win.visible_row_end
    ) {
      const ay = hdrH + (this.active_cell.row * this.viewport.row_height - win.scroll_y) * z;
      tb.emit(OP_STROKE_COLOR, [0.22, 0.74, 0.97, 1.0]);
      tb.emit(OP_STROKE_WIDTH, [2.0]);
      tb.emit(OP_BEGIN_PATH);
      tb.emit(OP_ROUNDED_RECT, [activeCol.x * z + 1, ay + 1, Math.max(1, activeCol.width * z - 2), Math.max(1, rowH - 2), 3]);
      tb.emit(OP_STROKE);
    }

    return tb.toUint8Array();
  }
}

export function buildCanonical40Columns() {
  const cols = [
    { col_key: 1, title: 'RowID', width: 92, pin: ColumnPin.Left, editable: false },
    { col_key: 2, title: 'EntityKey', width: 120, pin: ColumnPin.Left, editable: false },
  ];
  for (let i = 2; i < 38; i++) {
    cols.push({
      col_key: i + 1,
      title: i === 2 ? 'Note' : i === 3 ? 'Payload' : `Col_${i + 1}`,
      width: i === 3 ? 180 : 112,
      pin: ColumnPin.None,
      editable: i % 2 === 0,
    });
  }
  cols.push({ col_key: 39, title: 'State', width: 96, pin: ColumnPin.Right, editable: true });
  cols.push({ col_key: 40, title: 'Checksum', width: 104, pin: ColumnPin.Right, editable: false });
  return cols;
}
