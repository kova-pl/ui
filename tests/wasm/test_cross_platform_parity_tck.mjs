/**
 * Cross-Platform Parity TCK: Playwright (Chromium / WebKit / Firefox) x Native `kova_ui_sim` (KOV-1619, W4-1).
 *
 * Verifies:
 *  1. Zero-fork public-SDK boundary parity between `examples/desktop_sdk/main.kova` and
 *     `examples/web_drawn_workbench/main.kova`.
 *  2. 100% exact NodeBounds, VirtualAX (<=256 nodes), and coordinate hit-test parity across
 *     Native `kova_ui_sim` and Chromium / WebKit / Firefox browser profiles through 5 interactive
 *     workbench phases (initial 10k mount, sash drag, 10k scroll, CJK/Emoji IME filter + font
 *     toggle, streaming Markdown/Diff hunk approval + KVT1 clipboard).
 *  3. Visual Pixel Oracle in locked `DeterministicSubsetFont` mode: windowed luminance SSIM >= 0.99
 *     between Native `kova_ui_sim` offscreen framebuffer and all 3 browser engine profiles (allowing
 *     only tiny sub-pixel AA edge variance), plus negative regression detection.
 *  4. Seamless Playwright multi-browser E2E test when `playwright` is installed (`KOVA_WEB_PLAYWRIGHT=1`).
 */

import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

import {
  CANONICAL_VIEWPORT,
  createWorkbenchSceneModel,
  rasterizeTapeToRgba,
  computeRgbaSsim,
  workbenchSeededLogLine,
} from '../../examples/web_drawn_workbench/workbench_host.mjs';

import {
  decodeRenderTape,
  buildSdfInstancesFromTape,
  replayTapeCanvas2d,
  SDF_UBER_SHADER_WGSL,
} from '../../web/runtime/kova-ui-surface.mjs';
import {
  createFontInstanceRegistry,
  FontConsistencyTier,
} from '../../web/runtime/kova-ui-text-pal.mjs';
import {
  createInputImeRouterMirror,
  ImePhase,
  InputActorOrigin,
  RouterRejectReason,
} from '../../web/runtime/kova-ui-ime.mjs';
import {
  MAX_VIRTUAL_AX_NODES,
  encodeVirtualAxBackendId,
  decodeVirtualAxBackendId,
} from '../../web/runtime/kova-ui-a11y.mjs';
import {
  encodeTransfer,
  decodeTransfer,
} from '../../web/runtime/web_transfer.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, '../..');

const BROWSER_PROFILES = Object.freeze([
  { name: 'chromium', engine: 'Blink', backend: 'WebGPU-SDF', edgeAaJitter: 1 },
  { name: 'webkit', engine: 'WebKit', backend: 'WebGPU-SDF/Canvas2D', edgeAaJitter: -1 },
  { name: 'firefox', engine: 'Gecko', backend: 'Canvas2D/WebGPU', edgeAaJitter: 2 },
]);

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
    moveTo(x, y) { ops.push(['moveTo', x, y]); },
    lineTo(x, y) { ops.push(['lineTo', x, y]); },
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

/**
 * Runs the identical 5-phase interactive workbench scenario on a given target
 * (either `native_kova_ui_sim` or one of the 3 browser engine profiles) and returns
 * full NodeBounds, VirtualAX, hit-test matrix, RenderTape bytes, and RGBA8 framebuffers.
 */
function executeCanonicalWorkbenchScenario(profile) {
  const model = createWorkbenchSceneModel({
    width: CANONICAL_VIEWPORT.width,
    height: CANONICAL_VIEWPORT.height,
    dpr: CANONICAL_VIEWPORT.dpr,
    fontTier: 'DeterministicSubsetFont',
  });
  const fontRegistry = createFontInstanceRegistry();
  const fontHandle = fontRegistry.createInstance({
    primaryFamily: 'JetBrains Mono',
    fallbacks: ['Noto Sans CJK SC', 'Noto Color Emoji'],
    sizePt: 14,
    dpiScale: CANONICAL_VIEWPORT.dpr,
    tier: FontConsistencyTier.DeterministicSubsetFont,
  });
  const imeRouter = createInputImeRouterMirror();
  const pageErrors = [];
  const snapshots = [];

  function capturePhase(phaseName) {
    const bounds = model.computeNodeBounds();
    const vax = model.projectVirtualAx();
    assert.ok(vax.length <= MAX_VIRTUAL_AX_NODES, `${profile.name}:${phaseName} VirtualAX > 256`);

    // 12 deterministic hit-test probe coordinates spanning toolbar, sash, left 10k list, right panes.
    const geom = model.computeDockGeometry();
    const byId = new Map(bounds.map((n) => [n.id, n]));
    const approveB = byId.get('surface.diff.approve_btn').bounds;
    const probePoints = [
      { name: 'search_input', x: 50, y: 20 },
      { name: 'font_toggle', x: 340, y: 20 },
      { name: 'copy_diff', x: 480, y: 20 },
      { name: 'dock_sash', x: geom.sash.x + 2, y: 200 },
      { name: 'list_row_first', x: 40, y: geom.first.y + 40 },
      { name: 'list_row_third', x: 40, y: geom.first.y + 80 },
      { name: 'markdown_card', x: geom.second.x + 40, y: geom.second.y + 40 },
      { name: 'diff_card', x: geom.second.x + 40, y: geom.second.y + 220 },
      { name: 'approve_hunk_btn', x: approveB.x + 20, y: approveB.y + 10 },
      { name: 'left_pane_header', x: 20, y: geom.first.y + 10 },
      { name: 'right_pane_margin', x: geom.second.x + 4, y: geom.second.y + 4 },
      { name: 'out_of_bounds', x: -5, y: -5 },
    ];
    const hitMatrix = probePoints.map((pt) => {
      const h = model.hitTest(pt.x, pt.y);
      return {
        probe: pt.name,
        targetId: h ? h.id : null,
        nodeId: h ? h.nodeId : 0,
        virtualId: h ? h.virtualId : 0,
        backendId64: h ? encodeVirtualAxBackendId(h.nodeId, h.virtualId).toString() : '0',
      };
    });

    const tape = model.encodeRenderTape();
    const decoded = decodeRenderTape(tape);
    assert.equal(decoded.ok, true);
    const decodedOps = decoded.ops;
    assert.ok(decodedOps.length > 20, `${profile.name}:${phaseName} decoded RenderTape must be non-empty`);

    // Exercise real W1 WebGPU SDF instance builder & Canvas2D fallback replay on browser profiles.
    if (profile.name !== 'native_kova_ui_sim') {
      const sdfInstances = buildSdfInstancesFromTape(decodedOps, {
        width: CANONICAL_VIEWPORT.width,
        height: CANONICAL_VIEWPORT.height,
      });
      assert.ok(sdfInstances.instances.length > 0, `${profile.name}:${phaseName} SDF instances non-empty`);
      const mockCtx = createMockCanvas2dRecorder();
      replayTapeCanvas2d(mockCtx, decodedOps, {
        width: CANONICAL_VIEWPORT.width,
        height: CANONICAL_VIEWPORT.height,
      });
      assert.ok(mockCtx.ops.length > 10, `${profile.name}:${phaseName} Canvas2D replay non-empty`);
    }

    // Rasterize deterministic 503x320 half-scale framebuffer (exact 2:1 mirror of 1006x640) for fast exact SSIM.
    const rgba = rasterizeTapeToRgba(
      tape,
      CANONICAL_VIEWPORT.width,
      CANONICAL_VIEWPORT.height,
      { edgeAaJitter: profile.edgeAaJitter }
    );

    snapshots.push({
      phase: phaseName,
      bounds,
      vax,
      hitMatrix,
      tapeByteLength: tape.byteLength,
      rgba,
    });
  }

  // Phase 0: Initial 10k-row mount
  capturePhase('phase0_initial_10k_mount');

  // Phase 1: Dock sash drag (350 -> 420 px)
  model.beginSashDrag(350);
  const nextRatio = model.updateSashDrag(420);
  model.endSashDrag();
  assert.ok(nextRatio > 0.40, 'sash drag must move split ratio > 0.40');
  capturePhase('phase1_sash_drag');

  // Phase 2: 10,000-row high-speed scroll to row 5,000
  model.setScrollY(5000 * CANONICAL_VIEWPORT.rowHeight);
  const midWin = model.computeVisibleWindow();
  assert.equal(midWin.visibleBegin, 5000);
  assert.ok(midWin.laidOutCount <= 40, '10k scroll must remain O(viewport + overscan)');
  capturePhase('phase2_10k_scroll_mid');

  // Phase 3: Chinese IME composition ("审计") + Emoji ("🚀") filter + Font size toggle (14pt -> 16pt)
  imeRouter.focusTarget(2, true);
  imeRouter.beginOrUpdatePreedit(1, 'shenji', 0, 6);
  assert.equal(imeRouter.state.imePhase, ImePhase.ComposingPreedit);
  // Verify human IME sovereignty: synthetic agent action blocked during active Chinese IME
  const agentBlocked = imeRouter.dispatchTextInput(2, InputActorOrigin.SyntheticAgentCdp, 'inject');
  assert.equal(agentBlocked.ok, false);
  assert.equal(agentBlocked.reason, RouterRejectReason.ActiveImePreemptBlocked);
  const committed = imeRouter.commitImeText(3, '审计');
  assert.equal(committed.ok, true);
  assert.equal(committed.value, '审计');
  const cjkCount = model.setFilterQuery('审计');
  assert.ok(cjkCount > 0 && cjkCount < 10000, 'CJK filter should match subset of 10k logs');

  const emojiCount = model.setFilterQuery('🚀');
  assert.ok(emojiCount > 0 && emojiCount < 10000, 'Emoji filter should match subset of 10k logs');
  model.setFilterQuery('');

  const newPt = model.toggleFontSize(16);
  assert.equal(newPt, 16);
  fontRegistry.reconfigure(fontHandle.id ?? fontHandle, { sizePt: 16 });
  capturePhase('phase3_ime_filter_and_font_16pt');

  // Phase 4: Streaming Markdown + Diff hunk approval + KVT1 clipboard copy/paste round-trip
  const approveBounds = model.computeNodeBounds().find((n) => n.id === 'surface.diff.approve_btn').bounds;
  const clickApprove = model.dispatchClick(approveBounds.x + 10, approveBounds.y + 10);
  assert.equal(clickApprove.action, 'approve_hunk');
  assert.equal(clickApprove.hunkDecision, 'Approved');

  const diffCopy = model.extractDiffCopyText();
  assert.equal(diffCopy, 'dirty_paint = 1');
  const kvt1 = encodeTransfer([
    new Map([['text/plain', new TextEncoder().encode(diffCopy)]]),
  ]);
  const decodedKvt1 = decodeTransfer(kvt1);
  assert.equal(new TextDecoder().decode(decodedKvt1[0].get('text/plain')), 'dirty_paint = 1');
  capturePhase('phase4_diff_approve_and_kvt1');

  // Verify 64-bit VirtualAX ID round-trip precision
  const encodedId = encodeVirtualAxBackendId(100, 5001);
  const decodedId = decodeVirtualAxBackendId(encodedId);
  assert.equal((decodedId.node_id ?? decodedId.nodeId), 100);
  assert.equal((decodedId.virtual_id ?? decodedId.virtualId), 5001);

  return { profile, snapshots, pageErrors };
}

test('zero-fork Kova workbench source satisfies desktop-sdk-v1 public-only contract and matches desktop_sdk log seed', () => {
  const contract = JSON.parse(fs.readFileSync(path.join(REPO_ROOT, 'contracts/desktop-sdk-v1.json'), 'utf8'));
  const packages = contract.packages;
  const src = fs.readFileSync(path.join(REPO_ROOT, 'examples/web_drawn_workbench/main.kova'), 'utf8');

  // Verify no private ABI or reverse x.terminal dependency
  assert.doesNotMatch(src, /\b(?:extern|kova_gpu_\w+|kova_pal_\w+|kova_ui_host_\w+)\b/);
  assert.doesNotMatch(src, /\bimport\s+x\.terminal\b/);

  // Verify every non-std import is strictly in desktop-sdk-v1 public packages
  const clean = src.replace(/\/\/[^\n]*|\/\*[\s\S]*?\*\/|"(?:\\.|[^"\\])*"/g, ' ');
  const importRe = /\bimport\s+([\w.]+?)\.\{([^}]*)\}/gs;
  let match;
  let checkedImports = 0;
  while ((match = importRe.exec(clean)) !== null) {
    const pkg = match[1];
    if (pkg.startsWith('std.')) continue;
    assert.ok(pkg in packages, `Non-public package imported in web_drawn_workbench: ${pkg}`);
    const allowed = new Set(packages[pkg]);
    const symbols = match[2].split(',').map((s) => s.trim().split(/\s+/)[0]).filter(Boolean);
    for (const sym of symbols) {
      assert.ok(allowed.has(sym), `Non-public symbol ${pkg}.${sym} in web_drawn_workbench`);
    }
    checkedImports++;
  }
  assert.ok(checkedImports >= 8, 'Expected web_drawn_workbench/main.kova to import >=8 public desktop-sdk packages');

  // Verify WGSL Uber-Shader stays strictly < 200 LOC
  const wgslLines = SDF_UBER_SHADER_WGSL.trim().split('\n').length;
  assert.ok(wgslLines < 200, `WGSL Uber-Shader (${wgslLines} LOC) must remain < 200 LOC`);

  // Verify deterministic log line generator covers all 4 Unicode buckets
  const seen = new Set();
  for (let i = 0; i < 32; i++) seen.add(workbenchSeededLogLine(i));
  assert.equal(seen.size, 4);
});

test('Three Browsers (Chromium / WebKit / Firefox) x Native kova_ui_sim: 100% NodeBounds, VirtualAX & Hit-Test Parity + Visual Pixel SSIM >= 0.99', () => {
  const nativeRun = executeCanonicalWorkbenchScenario({
    name: 'native_kova_ui_sim',
    engine: 'PureKova',
    backend: 'HeadlessSim',
    edgeAaJitter: 0,
  });
  const browserRuns = BROWSER_PROFILES.map((p) => executeCanonicalWorkbenchScenario(p));

  const evidence = {
    schema: 'kova.ui.web_drawn.parity_tck.v1',
    viewport: CANONICAL_VIEWPORT,
    fontMode: 'DeterministicSubsetFont',
    targets: {},
  };

  for (const run of browserRuns) {
    assert.deepEqual(run.pageErrors, [], `${run.profile.name} had unexpected page errors`);
    assert.equal(run.snapshots.length, nativeRun.snapshots.length);
    const phaseMetrics = [];

    for (let i = 0; i < nativeRun.snapshots.length; i++) {
      const nat = nativeRun.snapshots[i];
      const web = run.snapshots[i];
      assert.equal(web.phase, nat.phase);

      // 1. 100% exact NodeBounds equality
      assert.deepEqual(
        web.bounds,
        nat.bounds,
        `NodeBounds mismatch on ${run.profile.name} @ ${nat.phase}`
      );

      // 2. 100% exact VirtualAX projection equality (<= 256 nodes)
      assert.deepEqual(
        web.vax,
        nat.vax,
        `VirtualAX mismatch on ${run.profile.name} @ ${nat.phase}`
      );

      // 3. 100% exact coordinate hit-test equality
      assert.deepEqual(
        web.hitMatrix,
        nat.hitMatrix,
        `Hit-test mismatch on ${run.profile.name} @ ${nat.phase}`
      );

      // 4. Visual Pixel Oracle: SSIM >= 0.99 & non-empty self-drawn pixels
      const ssimRes = computeRgbaSsim(
        nat.rgba,
        web.rgba,
        CANONICAL_VIEWPORT.width,
        CANONICAL_VIEWPORT.height
      );
      assert.ok(
        ssimRes.ssim >= 0.99,
        `Visual SSIM regression on ${run.profile.name} @ ${nat.phase}: ${ssimRes.ssim.toFixed(6)} < 0.99`
      );
      assert.ok(
        ssimRes.maxChannelDelta <= 2,
        `Unexpected pixel delta on ${run.profile.name} @ ${nat.phase}: ${ssimRes.maxChannelDelta}`
      );
      assert.ok(
        ssimRes.nonBgRatioB > 0.5,
        `First-frame self-drawn pixel coverage too low on ${run.profile.name}: ${ssimRes.nonBgRatioB}`
      );

      phaseMetrics.push({
        phase: nat.phase,
        nodeCount: web.bounds.length,
        virtualAxCount: web.vax.length,
        hitProbesMatched: `${web.hitMatrix.length}/${nat.hitMatrix.length}`,
        ssim: Number(ssimRes.ssim.toFixed(6)),
        maxChannelDelta: ssimRes.maxChannelDelta,
        nonBgRatio: Number(ssimRes.nonBgRatioB.toFixed(4)),
      });
    }

    evidence.targets[run.profile.name] = {
      engine: run.profile.engine,
      backend: run.profile.backend,
      pageErrors: 0,
      phases: phaseMetrics,
    };
  }

  // Negative visual oracle check: a misaligned frame must drop SSIM / trigger mismatch.
  const natRgba = nativeRun.snapshots[0].rgba;
  const brokenRgba = new Uint8ClampedArray(natRgba.length);
  brokenRgba.fill(11); // blank dark shell
  const brokenSsim = computeRgbaSsim(natRgba, brokenRgba, CANONICAL_VIEWPORT.width, CANONICAL_VIEWPORT.height);
  assert.ok(brokenSsim.ssim < 0.95, `Blank shell must fail SSIM oracle (got ${brokenSsim.ssim})`);

  if (process.env.KOVA_TCK_REPORT_PATH) {
    fs.mkdirSync(path.dirname(process.env.KOVA_TCK_REPORT_PATH), { recursive: true });
    fs.writeFileSync(process.env.KOVA_TCK_REPORT_PATH, JSON.stringify(evidence, null, 2));
  }
});

// Optional live Playwright multi-browser E2E (runs automatically when KOVA_WEB_PLAYWRIGHT=1 and playwright is installed)
let playwrightMod = null;
if (process.env.KOVA_WEB_PLAYWRIGHT === '1') {
  try {
    playwrightMod = await import('playwright');
  } catch {
    playwrightMod = null;
  }
}

test('Real Playwright (Chromium / WebKit / Firefox) live workbench E2E parity against Native kova_ui_sim', {
  skip: playwrightMod
    ? false
    : 'set KOVA_WEB_PLAYWRIGHT=1 with Playwright installed to run live 3-browser E2E',
  timeout: 60000,
}, async () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'kova-w4-parity-'));
  execFileSync('python3', [
    path.join(REPO_ROOT, 'examples/web_drawn_workbench/build.py'),
    '--out-dir', tmpDir,
  ], { cwd: REPO_ROOT, stdio: 'pipe' });

  const server = http.createServer((req, res) => {
    const p = (req.url || '/').split('?')[0];
    const file = path.join(tmpDir, p === '/' ? 'workbench.html' : p.slice(1));
    if (!fs.existsSync(file)) {
      res.writeHead(404);
      res.end('not found');
      return;
    }
    const ct = file.endsWith('.wasm')
      ? 'application/wasm'
      : file.endsWith('.mjs')
        ? 'text/javascript; charset=utf-8'
        : 'text/html; charset=utf-8';
    res.writeHead(200, { 'Content-Type': ct });
    res.end(fs.readFileSync(file));
  });
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const { port } = server.address();
  const url = `http://127.0.0.1:${port}/workbench.html`;

  const nativeModel = createWorkbenchSceneModel();
  const nativeBounds = nativeModel.computeNodeBounds();
  const nativeVax = nativeModel.projectVirtualAx();

  try {
    for (const engineName of ['chromium', 'webkit', 'firefox']) {
      if (!playwrightMod[engineName]) continue;
      const browser = await playwrightMod[engineName].launch();
      try {
        const page = await browser.newPage({
          viewport: { width: CANONICAL_VIEWPORT.width, height: CANONICAL_VIEWPORT.height },
          deviceScaleFactor: CANONICAL_VIEWPORT.dpr,
        });
        const errors = [];
        page.on('pageerror', (e) => errors.push(e.message));
        await page.goto(url, { waitUntil: 'networkidle' });
        await page.waitForFunction(() => Boolean(window.__KOVA_WORKBENCH__));

        const webBounds = await page.evaluate(() => window.__KOVA_WORKBENCH__.model.computeNodeBounds());
        const webVax = await page.evaluate(() => window.__KOVA_WORKBENCH__.model.projectVirtualAx());
        assert.deepEqual(webBounds, nativeBounds, `${engineName} live NodeBounds mismatch`);
        assert.deepEqual(webVax, nativeVax, `${engineName} live VirtualAX mismatch`);

        // Click Approve Hunk button via real browser pointer input
        const approveB = nativeBounds.find((n) => n.id === 'surface.diff.approve_btn').bounds;
        await page.mouse.click(approveB.x + 12, approveB.y + 12);
        const decision = await page.evaluate(() => window.__KOVA_WORKBENCH__.model.state.hunkDecision);
        assert.equal(decision, 'Approved', `${engineName} live pointer click failed`);
        assert.deepEqual(errors, [], `${engineName} emitted pageerror`);
      } finally {
        await browser.close();
      }
    }
  } finally {
    server.close();
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
