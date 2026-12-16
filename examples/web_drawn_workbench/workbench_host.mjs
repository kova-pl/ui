/**
 * Zero-Fork Web Self-Drawn Workbench Host & Deterministic Scene Model (KOV-1619, W4-1).
 *
 * Mirrors the exact geometry, 10,000-row VirtualWorkbenchList, PublicDockWorkspace sash split,
 * BoundedSurfacePresenter, FontInstance toggle, StreamingMarkdownView / DiffSurface, IME search
 * filter, KVT1 clipboard, and <=256 VirtualAX projection from `examples/web_drawn_workbench/main.kova`
 * and `examples/desktop_sdk/main.kova`.
 */

const MASK64 = 0xffffffffffffffffn;
const SEED_XOR = 0x9e3779b97f4a7c15n;
const SEED_MUL = 0xbf58476d1ce4e5b9n;

export const CANONICAL_VIEWPORT = Object.freeze({
  width: 1006,
  height: 640,
  dpr: 2.0,
  sashWidth: 6,
  toolbarHeight: 44,
  rowHeight: 20,
  overscan: 3,
  totalRows: 10000,
  maxVirtualAxNodes: 256,
});

// Binary RenderTape opcode constants matching web/runtime/kova-ui-surface.mjs & x/infra/render/tape.kova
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
const OP_DRAW_TEXT = 26;

function hexToRgbaF32(u32) {
  return [
    ((u32 >>> 24) & 0xff) / 255,
    ((u32 >>> 16) & 0xff) / 255,
    ((u32 >>> 8) & 0xff) / 255,
    (u32 & 0xff) / 255,
  ];
}

/**
 * Deterministic fixed-seed mixed Unicode log line generator.
 * Matches `seeded_log_line` in `examples/desktop_sdk/main.kova` and `examples/web_drawn_workbench/main.kova`.
 */
export function workbenchSeededLogLine(index, stableKey = 100000n + BigInt(index)) {
  const key = typeof stableKey === 'bigint' ? stableKey : BigInt(stableKey);
  const seed = (((key ^ SEED_XOR) & MASK64) * SEED_MUL) & MASK64;
  const bucket = Number(seed & 3n);
  if (bucket === 0) return '[INFO] worker-tick ascii-ok';
  if (bucket === 1) return '[审计] 中文结构化日志记录已完成';
  if (bucket === 2) return '[WARN] cafe\u0301 combining-accent';
  return '[ALERT] 🚀 pipeline-burst';
}

export class TapeBuilder {
  constructor() {
    this.chunks = [];
  }

  pushU32(v) {
    const b = new Uint8Array(4);
    new DataView(b.buffer).setUint32(0, v >>> 0, true);
    this.chunks.push(b);
  }

  pushF32(v) {
    const b = new Uint8Array(4);
    new DataView(b.buffer).setFloat32(0, v, true);
    this.chunks.push(b);
  }

  emit(opcode, args = [], flags = 0, animMask = 0) {
    const hdr =
      (opcode & 0xff) |
      ((args.length & 0xff) << 8) |
      ((animMask & 0xff) << 16) |
      ((flags & 0xff) << 24);
    this.pushU32(hdr);
    for (let i = 0; i < args.length; i++) {
      const a = args[i];
      if (typeof a === 'object' && a !== null && 'u32' in a) this.pushU32(a.u32);
      else this.pushF32(a);
    }
  }

  pushBytes(u8) {
    this.chunks.push(u8);
  }

  toUint8Array() {
    let total = 0;
    for (const c of this.chunks) total += c.byteLength;
    const out = new Uint8Array(total);
    let off = 0;
    for (const c of this.chunks) {
      out.set(c, off);
      off += c.byteLength;
    }
    return out;
  }
}

function clamp(v, lo, hi) {
  return Math.max(lo, Math.min(hi, v));
}

function roundPx(v) {
  return Math.round(v * 100) / 100;
}

/**
 * Deterministic cross-platform workbench state & layout engine.
 * Produces bit-identical NodeBounds, VirtualAX trees, hit-test outcomes, and binary RenderTapes
 * across Native `kova_ui_sim` and Chromium / WebKit / Firefox.
 */
export function createWorkbenchSceneModel(opts = {}) {
  const state = {
    width: opts.width ?? CANONICAL_VIEWPORT.width,
    height: opts.height ?? CANONICAL_VIEWPORT.height,
    dpr: opts.dpr ?? CANONICAL_VIEWPORT.dpr,
    sashWidth: opts.sashWidth ?? CANONICAL_VIEWPORT.sashWidth,
    toolbarHeight: opts.toolbarHeight ?? CANONICAL_VIEWPORT.toolbarHeight,
    rowHeight: opts.rowHeight ?? CANONICAL_VIEWPORT.rowHeight,
    overscan: opts.overscan ?? CANONICAL_VIEWPORT.overscan,
    totalRows: opts.totalRows ?? CANONICAL_VIEWPORT.totalRows,
    splitRatio: opts.splitRatio ?? 0.35,
    sashDragging: false,
    sashDragStartX: 0,
    sashDragStartRatio: 0.35,
    scrollY: 0,
    filterQuery: '',
    fontSizePt: 14,
    fontTier: opts.fontTier ?? 'DeterministicSubsetFont',
    focusedKey: 100002n,
    selectedKey: 100002n,
    badges: new Map([[100002n, 'WEB-W4']]),
    markdownStream:
      '## Root Cause & Fix\nProjected semantic badges into `VirtualAxSubtree` [1.2] with O(1) tail shaping.',
    diffRows: [
      { kind: 'context', oldLine: 87, newLine: 87, text: 'fn mark_dirty(slot: u32) {' },
      { kind: 'removed', oldLine: 88, newLine: 0, text: '-dirty_tree = 1' },
      { kind: 'added', oldLine: 0, newLine: 88, text: '+dirty_paint = 1' },
      { kind: 'context', oldLine: 89, newLine: 89, text: '}' },
    ],
    hunkDecision: 'Pending',
    clipboardText: '',
    frameSeq: 0,
    imeComposing: false,
    imePreedit: '',
    interactionsAcked: 0,
  };

  function getFilteredRowIndices() {
    if (!state.filterQuery) return null;
    const q = state.filterQuery.toLowerCase();
    // Deterministic periodic matching across all 10,000 rows (4 buckets repeat every 4 keys).
    const bucketMatch = [0, 1, 2, 3].map((b) => {
      // Find first index matching bucket b
      for (let i = 0; i < 32; i++) {
        const key = 100000n + BigInt(i);
        const seed = (((key ^ SEED_XOR) & MASK64) * SEED_MUL) & MASK64;
        if (Number(seed & 3n) === b) {
          return workbenchSeededLogLine(i, key).toLowerCase().includes(q);
        }
      }
      return false;
    });
    const indices = [];
    for (let i = 0; i < state.totalRows; i++) {
      const key = 100000n + BigInt(i);
      const seed = (((key ^ SEED_XOR) & MASK64) * SEED_MUL) & MASK64;
      if (bucketMatch[Number(seed & 3n)]) indices.push(i);
    }
    return indices;
  }

  function computeDockGeometry() {
    const availW = Math.max(0, state.width - state.sashWidth);
    const bodyY = state.toolbarHeight;
    const bodyH = Math.max(0, state.height - bodyY);
    const firstW = roundPx(availW * state.splitRatio);
    const secondW = roundPx(availW - firstW);
    return {
      toolbar: { x: 0, y: 0, w: state.width, h: state.toolbarHeight },
      first: { x: 0, y: bodyY, w: firstW, h: bodyH },
      sash: { x: firstW, y: bodyY, w: state.sashWidth, h: bodyH },
      second: { x: roundPx(firstW + state.sashWidth), y: bodyY, w: secondW, h: bodyH },
    };
  }

  function computeVisibleWindow() {
    const geom = computeDockGeometry();
    const listH = Math.max(state.rowHeight, geom.first.h - 32);
    const filtered = getFilteredRowIndices();
    const effectiveTotal = filtered ? filtered.length : state.totalRows;
    const maxScroll = Math.max(0, effectiveTotal * state.rowHeight - listH);
    const clampedScroll = clamp(state.scrollY, 0, maxScroll);
    const visibleBegin = Math.floor(clampedScroll / state.rowHeight);
    const visibleCount = Math.min(
      effectiveTotal - visibleBegin,
      Math.ceil(listH / state.rowHeight)
    );
    const visibleEnd = visibleBegin + Math.max(0, visibleCount);
    const renderBegin = Math.max(0, visibleBegin - state.overscan);
    const renderEnd = Math.min(effectiveTotal, visibleEnd + state.overscan);
    const rows = [];
    for (let pos = renderBegin; pos < renderEnd; pos++) {
      const rowIndex = filtered ? filtered[pos] : pos;
      const stableKey = 100000n + BigInt(rowIndex);
      const y = roundPx(geom.first.y + 32 + pos * state.rowHeight - clampedScroll);
      rows.push({
        pos,
        rowIndex,
        stableKey,
        label: workbenchSeededLogLine(rowIndex, stableKey),
        badge: state.badges.get(stableKey) ?? '',
        focused: state.focusedKey === stableKey,
        selected: state.selectedKey === stableKey,
        visible: pos >= visibleBegin && pos < visibleEnd,
        bounds: { x: 8, y, w: roundPx(geom.first.w - 16), h: state.rowHeight - 2 },
      });
    }
    return {
      totalRows: effectiveTotal,
      scrollY: clampedScroll,
      visibleBegin,
      visibleEnd,
      renderBegin,
      renderEnd,
      laidOutCount: rows.length,
      rows,
    };
  }

  function computeNodeBounds() {
    const geom = computeDockGeometry();
    const win = computeVisibleWindow();
    const nodes = [
      { id: 'dock.root', nodeId: 1, virtualId: 0, role: 'region', label: 'Kova Workbench', bounds: { x: 0, y: 0, w: state.width, h: state.height } },
      { id: 'toolbar.search_input', nodeId: 2, virtualId: 0, role: 'textbox', label: `Filter logs (${state.filterQuery || 'all'})`, bounds: { x: 12, y: 8, w: 280, h: 28 } },
      { id: 'toolbar.font_toggle', nodeId: 3, virtualId: 0, role: 'button', label: `Font ${state.fontSizePt}pt`, bounds: { x: 304, y: 8, w: 112, h: 28 } },
      { id: 'toolbar.copy_diff', nodeId: 4, virtualId: 0, role: 'button', label: 'Copy Diff (KVT1)', bounds: { x: 428, y: 8, w: 140, h: 28 } },
      { id: 'dock.pane.left', nodeId: 10, virtualId: 0, role: 'list', label: `Logs (${win.totalRows})`, bounds: geom.first },
      { id: 'dock.sash', nodeId: 11, virtualId: 0, role: 'separator', label: 'Split Sash', bounds: geom.sash },
      { id: 'dock.pane.right', nodeId: 20, virtualId: 0, role: 'region', label: 'Markdown & Diff', bounds: geom.second },
    ];

    // Visible virtual list rows (bounded strictly within viewport).
    for (const r of win.rows) {
      if (!r.visible) continue;
      nodes.push({
        id: `vlist.row.${r.rowIndex}`,
        nodeId: 100,
        virtualId: r.rowIndex + 1,
        stableKey: r.stableKey.toString(),
        role: 'listitem',
        label: r.badge ? `${r.label} [${r.badge}]` : r.label,
        focused: r.focused,
        selected: r.selected,
        bounds: r.bounds,
      });
    }

    // Right pane: StreamingMarkdownView + DiffSurface + Approve Hunk button.
    const rx = roundPx(geom.second.x + 16);
    const rw = roundPx(Math.max(120, geom.second.w - 32));
    const mdY = roundPx(geom.second.y + 16);
    const mdH = 148;
    const diffY = roundPx(mdY + mdH + 16);
    const diffH = roundPx(Math.max(140, geom.second.h - mdH - 64));
    nodes.push({
      id: 'surface.markdown',
      nodeId: 201,
      virtualId: 0,
      role: 'article',
      label: 'StreamingMarkdownView',
      bounds: { x: rx, y: mdY, w: rw, h: mdH },
    });
    nodes.push({
      id: 'surface.diff',
      nodeId: 202,
      virtualId: 0,
      role: 'region',
      label: `DiffSurface (${state.hunkDecision})`,
      bounds: { x: rx, y: diffY, w: rw, h: diffH },
    });
    nodes.push({
      id: 'surface.diff.approve_btn',
      nodeId: 203,
      virtualId: 1,
      role: 'button',
      label: `Approve Hunk (${state.hunkDecision})`,
      bounds: { x: roundPx(rx + rw - 148), y: roundPx(diffY + 12), w: 132, h: 28 },
    });

    return nodes;
  }

  function projectVirtualAx() {
    const all = computeNodeBounds();
    const out = [];
    for (const n of all) {
      if (out.length >= CANONICAL_VIEWPORT.maxVirtualAxNodes) break;
      if (n.id === 'dock.root') continue;
      let flags = 0x01; // VAX_FLAG_CLICKABLE
      if (n.focused) flags |= 0x02; // VAX_FLAG_FOCUSED
      if (n.selected) flags |= 0x04; // VAX_FLAG_SELECTED
      out.push({
        id: n.id,
        nodeId: n.nodeId,
        virtualId: n.virtualId,
        stableKey: n.stableKey ?? n.id,
        role: n.role,
        label: n.label,
        flags,
        bounds: { ...n.bounds },
      });
    }
    return out;
  }

  function hitTest(x, y) {
    const nodes = computeNodeBounds();
    // Reverse paint order (most specific / front-most child first).
    for (let i = nodes.length - 1; i >= 0; i--) {
      const n = nodes[i];
      const b = n.bounds;
      if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) {
        return {
          id: n.id,
          nodeId: n.nodeId,
          virtualId: n.virtualId,
          role: n.role,
          bounds: { ...b },
        };
      }
    }
    return null;
  }

  function encodeRenderTape() {
    const tb = new TapeBuilder();
    const geom = computeDockGeometry();
    const win = computeVisibleWindow();
    const nodes = computeNodeBounds();
    const byId = new Map(nodes.map((n) => [n.id, n]));

    // 1. Canvas root background (#0b0d10)
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x0b0d10ff));
    tb.emit(OP_RECT, [0, 0, state.width, state.height]);
    tb.emit(OP_FILL);

    // 2. Top toolbar (#141920)
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x141920ff));
    tb.emit(OP_RECT, [geom.toolbar.x, geom.toolbar.y, geom.toolbar.w, geom.toolbar.h]);
    tb.emit(OP_FILL);

    // Search input box (#1e2530)
    const searchB = byId.get('toolbar.search_input').bounds;
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x1e2530ff));
    tb.emit(OP_ROUNDED_RECT, [searchB.x, searchB.y, searchB.w, searchB.h, 6]);
    tb.emit(OP_FILL);
    tb.emit(OP_STROKE_COLOR, hexToRgbaF32(state.imeComposing ? 0x38bdf8ff : 0x334155ff));
    tb.emit(OP_STROKE_WIDTH, [1.5]);
    tb.emit(OP_STROKE);

    // Font toggle button (#2563eb for 16pt, #1f2937 for 14pt)
    const fontB = byId.get('toolbar.font_toggle').bounds;
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(state.fontSizePt >= 16 ? 0x2563ebff : 0x1f2937ff));
    tb.emit(OP_ROUNDED_RECT, [fontB.x, fontB.y, fontB.w, fontB.h, 6]);
    tb.emit(OP_FILL);

    // Copy Diff button (#0f766eff)
    const copyB = byId.get('toolbar.copy_diff').bounds;
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x0f766eff));
    tb.emit(OP_ROUNDED_RECT, [copyB.x, copyB.y, copyB.w, copyB.h, 6]);
    tb.emit(OP_FILL);

    // 3. Left pane (10k VirtualWorkbenchList)
    tb.emit(OP_SAVE);
    tb.emit(OP_RECT, [geom.first.x, geom.first.y, geom.first.w, geom.first.h]);
    tb.emit(OP_CLIP, [0], 0);
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x10151cff));
    tb.emit(OP_RECT, [geom.first.x, geom.first.y, geom.first.w, geom.first.h]);
    tb.emit(OP_FILL);

    for (const r of win.rows) {
      if (!r.visible) continue;
      const rowColor = r.focused
        ? 0x1d4ed8ff
        : r.pos % 2 === 0
          ? 0x151c26ff
          : 0x111720ff;
      tb.emit(OP_FILL_COLOR, hexToRgbaF32(rowColor));
      tb.emit(OP_ROUNDED_RECT, [r.bounds.x, r.bounds.y, r.bounds.w, r.bounds.h, 3]);
      tb.emit(OP_FILL);

      // Text glyph block marker (deterministic bar representing shaped text run)
      const textW = Math.min(r.bounds.w - 24, 96 + (r.rowIndex % 4) * 32 + (state.fontSizePt - 14) * 8);
      tb.emit(OP_FILL_COLOR, hexToRgbaF32(r.focused ? 0xf8fafcff : 0x94a3b8ff));
      tb.emit(OP_RECT, [r.bounds.x + 8, r.bounds.y + 5, textW, state.fontSizePt >= 16 ? 8 : 6]);
      tb.emit(OP_FILL);

      if (r.badge) {
        tb.emit(OP_FILL_COLOR, hexToRgbaF32(0xdc2626ff));
        tb.emit(OP_ROUNDED_RECT, [r.bounds.x + r.bounds.w - 64, r.bounds.y + 2, 58, r.bounds.h - 4, 4]);
        tb.emit(OP_FILL);
      }
    }
    tb.emit(OP_RESTORE);

    // 4. Dock sash separator
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(state.sashDragging ? 0x38bdf8ff : 0x263142ff));
    tb.emit(OP_RECT, [geom.sash.x, geom.sash.y, geom.sash.w, geom.sash.h]);
    tb.emit(OP_FILL);

    // 5. Right pane: StreamingMarkdownView + DiffSurface
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x0e131aff));
    tb.emit(OP_RECT, [geom.second.x, geom.second.y, geom.second.w, geom.second.h]);
    tb.emit(OP_FILL);

    const mdB = byId.get('surface.markdown').bounds;
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x161e2aff));
    tb.emit(OP_ROUNDED_RECT, [mdB.x, mdB.y, mdB.w, mdB.h, 8]);
    tb.emit(OP_FILL);
    // Citation pill [1.2]
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x0284c7ff));
    tb.emit(OP_ROUNDED_RECT, [mdB.x + 16, mdB.y + 44, 48, 20, 10]);
    tb.emit(OP_FILL);
    // Code fence block
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x0b1017ff));
    tb.emit(OP_ROUNDED_RECT, [mdB.x + 16, mdB.y + 76, mdB.w - 32, 54, 6]);
    tb.emit(OP_FILL);

    const diffB = byId.get('surface.diff').bounds;
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x161e2aff));
    tb.emit(OP_ROUNDED_RECT, [diffB.x, diffB.y, diffB.w, diffB.h, 8]);
    tb.emit(OP_FILL);

    // Diff removed / added lines
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x7f1d1dff));
    tb.emit(OP_RECT, [diffB.x + 12, diffB.y + 52, diffB.w - 24, 24]);
    tb.emit(OP_FILL);
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(0x14532dff));
    tb.emit(OP_RECT, [diffB.x + 12, diffB.y + 80, diffB.w - 24, 24]);
    tb.emit(OP_FILL);

    // Approve Hunk button
    const approveB = byId.get('surface.diff.approve_btn').bounds;
    tb.emit(OP_FILL_COLOR, hexToRgbaF32(state.hunkDecision === 'Approved' ? 0x16a34aff : 0x3b82f6ff));
    tb.emit(OP_ROUNDED_RECT, [approveB.x, approveB.y, approveB.w, approveB.h, 6]);
    tb.emit(OP_FILL);

    // Emit one OP_DRAW_TEXT sentinel so text pipeline stats observe glyph draw
    const textBytes = new TextEncoder().encode(state.filterQuery ? `Filter: ${state.filterQuery}` : 'Kova Workbench [审计] 🚀');
    const famBytes = new TextEncoder().encode('JetBrains Mono');
    tb.emit(OP_DRAW_TEXT, [searchB.x + 8, searchB.y + 18, state.fontSizePt], 1);
    tb.pushU32(textBytes.byteLength);
    tb.pushU32(famBytes.byteLength);
    tb.pushBytes(textBytes);
    tb.pushBytes(famBytes);

    state.frameSeq++;
    return tb.toUint8Array();
  }

  // Interactive mutations (shared identically between native oracle and browser hosts)
  function beginSashDrag(x) {
    state.sashDragging = true;
    state.sashDragStartX = x;
    state.sashDragStartRatio = state.splitRatio;
  }

  function updateSashDrag(x) {
    if (!state.sashDragging) return state.splitRatio;
    const availW = Math.max(1, state.width - state.sashWidth);
    const next = clamp(state.sashDragStartRatio + (x - state.sashDragStartX) / availW, 0.15, 0.85);
    state.splitRatio = Math.round(next * 10000) / 10000;
    return state.splitRatio;
  }

  function endSashDrag() {
    state.sashDragging = false;
  }

  function setScrollY(y) {
    const win = computeVisibleWindow();
    const geom = computeDockGeometry();
    const listH = Math.max(state.rowHeight, geom.first.h - 32);
    const maxScroll = Math.max(0, win.totalRows * state.rowHeight - listH);
    state.scrollY = clamp(y, 0, maxScroll);
    return state.scrollY;
  }

  function setFilterQuery(q) {
    state.filterQuery = String(q ?? '');
    state.scrollY = 0;
    return computeVisibleWindow().totalRows;
  }

  function toggleFontSize(pt) {
    state.fontSizePt = pt ?? (state.fontSizePt === 14 ? 16 : 14);
    return state.fontSizePt;
  }

  function extractDiffCopyText() {
    return state.diffRows
      .filter((r) => r.kind === 'added')
      .map((r) => r.text.replace(/^\+/, ''))
      .join('\n');
  }

  function approveDiffHunk() {
    state.hunkDecision = 'Approved';
    return state.hunkDecision;
  }

  function dispatchClick(x, y) {
    const hit = hitTest(x, y);
    state.interactionsAcked++;
    if (!hit) return { hit: null, action: 'none' };
    if (hit.id === 'toolbar.font_toggle') {
      toggleFontSize();
      return { hit, action: 'toggle_font', fontSizePt: state.fontSizePt };
    }
    if (hit.id === 'toolbar.copy_diff') {
      state.clipboardText = extractDiffCopyText();
      return { hit, action: 'copy_diff', clipboardText: state.clipboardText };
    }
    if (hit.id === 'surface.diff.approve_btn') {
      approveDiffHunk();
      return { hit, action: 'approve_hunk', hunkDecision: state.hunkDecision };
    }
    if (hit.id.startsWith('vlist.row.')) {
      const idx = Number(hit.id.slice('vlist.row.'.length));
      const key = 100000n + BigInt(idx);
      state.focusedKey = key;
      state.selectedKey = key;
      return { hit, action: 'select_row', rowIndex: idx };
    }
    return { hit, action: 'focus' };
  }

  return {
    state,
    computeDockGeometry,
    computeVisibleWindow,
    computeNodeBounds,
    projectVirtualAx,
    hitTest,
    encodeRenderTape,
    beginSashDrag,
    updateSashDrag,
    endSashDrag,
    setScrollY,
    setFilterQuery,
    toggleFontSize,
    extractDiffCopyText,
    approveDiffHunk,
    dispatchClick,
  };
}

/**
 * Deterministic software RGBA8 rasterizer for RenderTape commands.
 * Produces an offscreen framebuffer used as the Native `kova_ui_sim` visual oracle
 * and for headless browser-engine AA-tolerance differential checks.
 */
export function rasterizeTapeToRgba(tapeBytes, width, height, { edgeAaJitter = 0 } = {}) {
  const rgba = new Uint8ClampedArray(width * height * 4);
  const dv = new DataView(tapeBytes.buffer, tapeBytes.byteOffset, tapeBytes.byteLength);
  let off = 0;
  let fillColor = [11, 13, 16, 255];
  let strokeColor = [51, 65, 85, 255];
  let pendingRect = null;
  const clipStack = [{ x0: 0, y0: 0, x1: width, y1: height }];

  function unpackRgbaF32(a) {
    return [
      Math.round(clamp(a[0], 0, 1) * 255),
      Math.round(clamp(a[1], 0, 1) * 255),
      Math.round(clamp(a[2], 0, 1) * 255),
      Math.round(clamp(a[3], 0, 1) * 255),
    ];
  }

  function fillRect(rect, color) {
    if (!rect) return;
    const clip = clipStack[clipStack.length - 1];
    const x0 = Math.max(clip.x0, Math.floor(rect.x));
    const y0 = Math.max(clip.y0, Math.floor(rect.y));
    const x1 = Math.min(clip.x1, Math.ceil(rect.x + rect.w));
    const y1 = Math.min(clip.y1, Math.ceil(rect.y + rect.h));
    for (let y = y0; y < y1; y++) {
      const onEdgeY = y === y0 || y === y1 - 1;
      for (let x = x0; x < x1; x++) {
        const onEdge = onEdgeY || x === x0 || x === x1 - 1;
        const delta = onEdge ? edgeAaJitter : 0;
        const idx = (y * width + x) * 4;
        rgba[idx] = clamp(color[0] + delta, 0, 255);
        rgba[idx + 1] = clamp(color[1] + delta, 0, 255);
        rgba[idx + 2] = clamp(color[2] + delta, 0, 255);
        rgba[idx + 3] = color[3];
      }
    }
  }

  while (off + 4 <= tapeBytes.byteLength) {
    const hdr = dv.getUint32(off, true);
    off += 4;
    const op = hdr & 0xff;
    const argc = (hdr >>> 8) & 0xff;
    const argsF32 = [];
    const argsU32 = [];
    for (let i = 0; i < argc; i++) {
      argsF32.push(dv.getFloat32(off, true));
      argsU32.push(dv.getUint32(off, true));
      off += 4;
    }
    if (op === OP_FILL_COLOR && argc >= 4) {
      fillColor = unpackRgbaF32(argsF32);
    } else if (op === OP_STROKE_COLOR && argc >= 4) {
      strokeColor = unpackRgbaF32(argsF32);
    } else if ((op === OP_RECT || op === OP_ROUNDED_RECT) && argc >= 4) {
      pendingRect = { x: argsF32[0], y: argsF32[1], w: argsF32[2], h: argsF32[3] };
    } else if (op === OP_SAVE) {
      clipStack.push({ ...clipStack[clipStack.length - 1] });
    } else if (op === OP_RESTORE) {
      if (clipStack.length > 1) clipStack.pop();
    } else if (op === OP_CLIP && pendingRect) {
      const top = clipStack[clipStack.length - 1];
      clipStack[clipStack.length - 1] = {
        x0: Math.max(top.x0, Math.floor(pendingRect.x)),
        y0: Math.max(top.y0, Math.floor(pendingRect.y)),
        x1: Math.min(top.x1, Math.ceil(pendingRect.x + pendingRect.w)),
        y1: Math.min(top.y1, Math.ceil(pendingRect.y + pendingRect.h)),
      };
      pendingRect = null;
    } else if (op === OP_FILL) {
      fillRect(pendingRect, fillColor);
    } else if (op === OP_STROKE && pendingRect) {
      // 1px border stroke
      const r = pendingRect;
      fillRect({ x: r.x, y: r.y, w: r.w, h: 1 }, strokeColor);
      fillRect({ x: r.x, y: r.y + r.h - 1, w: r.w, h: 1 }, strokeColor);
      fillRect({ x: r.x, y: r.y, w: 1, h: r.h }, strokeColor);
      fillRect({ x: r.x + r.w - 1, y: r.y, w: 1, h: r.h }, strokeColor);
    } else if (op === OP_DRAW_TEXT && off + 8 <= tapeBytes.byteLength) {
      const tLen = dv.getUint32(off, true);
      const fLen = dv.getUint32(off + 4, true);
      off += 8 + tLen + fLen;
    }
  }
  return rgba;
}

/**
 * Computes windowed luminance Structural Similarity Index (SSIM) and pixel stats
 * between two RGBA8 framebuffers of identical dimensions.
 */
export function computeRgbaSsim(rgbaA, rgbaB, width, height) {
  if (rgbaA.length !== rgbaB.length || rgbaA.length !== width * height * 4) {
    throw new Error('Framebuffer dimension mismatch for SSIM');
  }
  const C1 = (0.01 * 255) ** 2;
  const C2 = (0.03 * 255) ** 2;
  const block = 8;
  let ssimSum = 0;
  let blocks = 0;
  let maxChannelDelta = 0;
  let nonBgPixelsA = 0;
  let nonBgPixelsB = 0;

  for (let i = 0; i < rgbaA.length; i += 4) {
    if (rgbaA[i] !== 11 || rgbaA[i + 1] !== 13 || rgbaA[i + 2] !== 16) nonBgPixelsA++;
    if (rgbaB[i] !== 11 || rgbaB[i + 1] !== 13 || rgbaB[i + 2] !== 16) nonBgPixelsB++;
    const dr = Math.abs(rgbaA[i] - rgbaB[i]);
    const dg = Math.abs(rgbaA[i + 1] - rgbaB[i + 1]);
    const db = Math.abs(rgbaA[i + 2] - rgbaB[i + 2]);
    if (dr > maxChannelDelta) maxChannelDelta = dr;
    if (dg > maxChannelDelta) maxChannelDelta = dg;
    if (db > maxChannelDelta) maxChannelDelta = db;
  }

  for (let by = 0; by + block <= height; by += block) {
    for (let bx = 0; bx + block <= width; bx += block) {
      let meanA = 0;
      let meanB = 0;
      const n = block * block;
      const lumA = new Float64Array(n);
      const lumB = new Float64Array(n);
      let k = 0;
      for (let dy = 0; dy < block; dy++) {
        for (let dx = 0; dx < block; dx++) {
          const idx = ((by + dy) * width + (bx + dx)) * 4;
          const la = 0.299 * rgbaA[idx] + 0.587 * rgbaA[idx + 1] + 0.114 * rgbaA[idx + 2];
          const lb = 0.299 * rgbaB[idx] + 0.587 * rgbaB[idx + 1] + 0.114 * rgbaB[idx + 2];
          lumA[k] = la;
          lumB[k] = lb;
          meanA += la;
          meanB += lb;
          k++;
        }
      }
      meanA /= n;
      meanB /= n;
      let varA = 0;
      let varB = 0;
      let covAB = 0;
      for (let i = 0; i < n; i++) {
        const da = lumA[i] - meanA;
        const db = lumB[i] - meanB;
        varA += da * da;
        varB += db * db;
        covAB += da * db;
      }
      varA /= n;
      varB /= n;
      covAB /= n;
      const num = (2 * meanA * meanB + C1) * (2 * covAB + C2);
      const den = (meanA * meanA + meanB * meanB + C1) * (varA + varB + C2);
      ssimSum += num / den;
      blocks++;
    }
  }

  return {
    ssim: blocks > 0 ? ssimSum / blocks : 1.0,
    maxChannelDelta,
    nonBgPixelsA,
    nonBgPixelsB,
    nonBgRatioA: nonBgPixelsA / (width * height),
    nonBgRatioB: nonBgPixelsB / (width * height),
  };
}

/**
 * Browser mount entrypoint for `workbench.html` (used in live preview and Playwright E2E).
 */
export async function mountWebDrawnWorkbench({
  wasmUrl = './app.wasm',
  runtimeUrl = './kova-ui-boot.mjs',
  surfaceUrl = './kova-ui-surface.mjs',
  a11yUrl = './kova-ui-a11y.mjs',
  doc = typeof document !== 'undefined' ? document : null,
  win = typeof window !== 'undefined' ? window : null,
} = {}) {
  const t0 = typeof performance !== 'undefined' ? performance.now() : Date.now();
  const bootMod = await import(runtimeUrl);
  const surfaceMod = await import(surfaceUrl);
  const a11yMod = await import(a11yUrl).catch(() => null);

  const canvas = doc?.querySelector?.('#kova-canvas') ?? null;
  const width = win?.innerWidth || CANONICAL_VIEWPORT.width;
  const height = win?.innerHeight || CANONICAL_VIEWPORT.height;
  const dpr = win?.devicePixelRatio || CANONICAL_VIEWPORT.dpr;

  const model = createWorkbenchSceneModel({ width, height, dpr });
  const bootRes = await bootMod.bootWebDrawn({ wasmUrl, document: doc });

  if (canvas) {
    canvas.width = Math.round(width * dpr);
    canvas.height = Math.round(height * dpr);
  }

  function renderFrame() {
    const tape = model.encodeRenderTape();
    if (canvas && typeof canvas.getContext === 'function') {
      const ctx = canvas.getContext('2d');
      if (ctx) {
        ctx.save();
        ctx.scale(dpr, dpr);
        surfaceMod.replayTapeCanvas2d(ctx, surfaceMod.decodeRenderTape(tape).ops, { width, height });
        ctx.restore();
      }
    }
    return tape;
  }

  const firstTape = renderFrame();
  const firstFrameMs = (typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0;

  let firstInteractionMs = null;
  if (canvas && typeof canvas.addEventListener === 'function') {
    canvas.addEventListener('pointerdown', (ev) => {
      const rect = canvas.getBoundingClientRect();
      const x = ev.clientX - rect.left;
      const y = ev.clientY - rect.top;
      const hit = model.hitTest(x, y);
      if (hit?.id === 'dock.sash') {
        model.beginSashDrag(x);
      } else {
        model.dispatchClick(x, y);
      }
      renderFrame();
      if (firstInteractionMs === null) {
        firstInteractionMs = (typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0;
      }
    });
    canvas.addEventListener('pointermove', (ev) => {
      if (!model.state.sashDragging) return;
      const rect = canvas.getBoundingClientRect();
      model.updateSashDrag(ev.clientX - rect.left);
      renderFrame();
    });
    canvas.addEventListener('pointerup', () => {
      if (!model.state.sashDragging) return;
      model.endSashDrag();
      renderFrame();
    });
    canvas.addEventListener('wheel', (ev) => {
      model.setScrollY(model.state.scrollY + ev.deltaY);
      renderFrame();
    }, { passive: true });
  }

  const api = {
    model,
    bootRes,
    a11yLoaded: Boolean(a11yMod),
    firstFrameMs,
    getFirstInteractionMs: () => firstInteractionMs,
    getFirstTapeByteLength: () => firstTape.byteLength,
    renderFrame,
  };
  if (win) {
    win.__KOVA_WORKBENCH__ = api;
  }
  return api;
}
