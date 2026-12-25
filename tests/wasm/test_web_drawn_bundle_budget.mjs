import test from 'node:test';
import assert from 'node:assert/strict';
import http from 'node:http';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, '../..');
const RUNTIME_DIR = path.join(REPO_ROOT, 'web/runtime');
const BUDGET_SCRIPT = path.join(REPO_ROOT, 'scripts/check_web_drawn_budget.py');

const bootMin = await import(pathToFileURL(path.join(RUNTIME_DIR, 'kova-ui-boot.mjs')).href);
const bootSrc = await import(pathToFileURL(path.join(RUNTIME_DIR, 'kova-ui-boot.src.mjs')).href);

function createMockDocument() {
  const attrs = new Map();
  let removed = false;
  const skeleton = {
    style: {},
    setAttribute(k, v) { attrs.set(`skel:${k}`, v); },
    remove() { removed = true; },
  };
  const canvas = {
    style: { opacity: '0' },
    setAttribute(k, v) { attrs.set(`canvas:${k}`, v); },
  };
  return {
    attrs,
    isSkeletonRemoved: () => removed,
    querySelector(sel) {
      if (sel.includes('kova-skeleton')) return removed ? null : skeleton;
      if (sel.includes('kova-canvas')) return canvas;
      return null;
    },
  };
}

function runBudgetScript(args) {
  try {
    const stdout = execFileSync('python3', [BUDGET_SCRIPT, ...args], {
      cwd: REPO_ROOT,
      encoding: 'utf8',
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    return { code: 0, stdout, stderr: '' };
  } catch (err) {
    return {
      code: err.status ?? 1,
      stdout: String(err.stdout ?? ''),
      stderr: String(err.stderr ?? ''),
    };
  }
}

test('Python packager includes the surface shader dependency once', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'kova-web-drawn-python-deps-'));
  try {
    for (const requested of [[], ['kova-ui-shader.mjs', 'kova-ui-shader.mjs']]) {
      execFileSync('python3', ['-c',
        'from pathlib import Path; from scripts.check_web_drawn_budget import pack_web_drawn_bundle; import sys; pack_web_drawn_bundle(Path(sys.argv[1]), include_lazy=tuple(sys.argv[2:]))', dir, ...requested],
        { cwd: REPO_ROOT });
      const manifest = JSON.parse(fs.readFileSync(path.join(dir, 'web-drawn-manifest.json'), 'utf8'));
      assert.equal(manifest.core_modules.filter(name => name === 'kova-ui-shader.mjs').length, 1);
      assert.equal(manifest.lazy_modules.filter(name => name === 'kova-ui-offscreen.mjs').length, 1);
      const surface = await import(pathToFileURL(path.join(dir, 'kova-ui-surface.mjs')).href);
      assert.equal(typeof surface.createWebSurfaceManager, 'function');
    }
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('packed text PAL and IME load on demand and static imports count against the cap', async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'kova-web-drawn-lazy-'));
  try {
    const packed = runBudgetScript(['--pack-dir', dir, '--strict', '--json']);
    assert.equal(packed.code, 0, packed.stderr);
    const report = JSON.parse(packed.stdout);
    const manifest = JSON.parse(fs.readFileSync(path.join(dir, 'web-drawn-manifest.json'), 'utf8'));
    const boot = await import(pathToFileURL(path.join(dir, manifest.runtime)).href);
    const loader = boot.createLazyExtensionLoader();
    for (const [id, file, factory] of [
      ['textPal', 'kova-ui-text-pal.mjs', 'createWebTextAndImagePal'],
      ['ime', 'kova-ui-ime.mjs', 'createWebImeProxy'],
    ]) {
      assert.ok(manifest.lazy_modules.includes(file));
      assert.ok(!boot.WEB_DRAWN_CORE_MODULES.includes(file));
      assert.ok(report.breakdown.some(row => row.file === file && !row.first_paint));
      assert.equal(loader.isLoaded(id), false);
      assert.equal(typeof (await loader.load(id))[factory], 'function');
      assert.equal(loader.isLoaded(id), true);
    }

    fs.appendFileSync(path.join(dir, 'kova-ui-surface.mjs'), '\nimport "./kova-ui-text-pal.mjs";\n');
    const eager = runBudgetScript(['--bundle-dir', dir, '--strict', '--json']);
    assert.notEqual(eager.code, 0);
    const audited = JSON.parse(eager.stdout);
    assert.ok(audited.breakdown.some(row => row.file === 'kova-ui-text-pal.mjs' && row.first_paint));
    assert.ok(audited.totals.glue_gz_bytes > 35_840);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('Kova packaging fails when the offscreen decoder is missing', (t) => {
  const pal = path.join(REPO_ROOT, 'build/libkova_pal_sys.a');
  if (!fs.existsSync(pal)) return t.skip('requires the native kova_pal_sys build');

  // Run outside the checkout so find_runtime_asset cannot fall back to its decoder.
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'kova-web-drawn-missing-'));
  t.after(() => fs.rmSync(dir, { recursive: true, force: true }));
  const runtime = path.join(dir, 'web/runtime');
  fs.mkdirSync(runtime, { recursive: true });
  for (const name of fs.readdirSync(RUNTIME_DIR)) {
    if (name.endsWith('.mjs') && name !== 'kova-ui-offscreen.mjs') {
      fs.copyFileSync(path.join(RUNTIME_DIR, name), path.join(runtime, name));
    }
  }
  fs.writeFileSync(path.join(dir, 'fake-kova'), String.raw`#!/bin/sh
while [ "$#" -gt 1 ]; do shift; done
printf '\000asm\001\000\000\000' > "$1"
`, { mode: 0o755 });
  const source = path.join(REPO_ROOT, 'tests/wasm/missing_decoder_probe.kova');
  const probe = path.join(dir, 'probe');
  execFileSync('kova', ['build', source, `--link-lib=${pal}`, '-o', probe], { cwd: REPO_ROOT });
  execFileSync(probe, [], { cwd: dir });
  assert.ok(!fs.existsSync(path.join(dir, 'out/web-drawn-manifest.json')));
});

test('offscreen decoder ships separately and rejects malformed RTP2 data', async () => {
  const src = fs.readFileSync(path.join(RUNTIME_DIR, 'kova-ui-surface.src.mjs'), 'utf8');
  assert.match(src, /import\('\.\/kova-ui-offscreen\.mjs'\)/);
  const decoder = await import(pathToFileURL(path.join(RUNTIME_DIR, 'kova-ui-offscreen.mjs')).href);
  assert.equal(decoder.decodeOffscreenRtp2(new Uint8Array([1, 2, 3])), null);
  assert.deepEqual(decoder.decodeOffscreenRtp2(new Uint8Array([0x32, 0x50, 0x54, 0x52, 0, 0, 0, 0])), []);
});

test('budget records transitive static imports and rejects missing dependencies', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'kova-web-drawn-graph-'));
  try {
    runBudgetScript(['--pack-dir', dir]);
    const surface = path.join(dir, 'kova-ui-surface.mjs');
    fs.appendFileSync(surface, '\nexport * from "./budget-extra.mjs";\n');
    fs.writeFileSync(path.join(dir, 'budget-extra.mjs'), 'export const extra = 1;\n');
    let report = JSON.parse(runBudgetScript(['--bundle-dir', dir, '--json']).stdout);
    assert.ok(report.breakdown.some(row => row.file === 'budget-extra.mjs' && row.first_paint));
    assert.ok(report.breakdown.some(row => row.file === 'kova-ui-shader.mjs' && row.first_paint));
    fs.unlinkSync(path.join(dir, 'budget-extra.mjs'));
    report = JSON.parse(runBudgetScript(['--bundle-dir', dir, '--json']).stdout);
    assert.ok(report.errors.some(error => error.includes('budget-extra.mjs')));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('web/runtime/package.json unifies all W0/W1/W2/W3 subpath exports and every module imports cleanly', async () => {
  const pkg = JSON.parse(fs.readFileSync(path.join(RUNTIME_DIR, 'package.json'), 'utf8'));
  assert.equal(pkg.name, '@kova-pl/ui-web-runtime');
  assert.equal(pkg.type, 'module');
  assert.equal(pkg.sideEffects, false);

  const requiredSubpaths = [
    './boot',
    './boot/src',
    './surface',
    './surface/src',
    './shader',
    './text-pal',
    './text-pal/src',
    './ime',
    './ime/src',
    './a11y',
    './agent',
    './agent/src',
    './transfer',
    './wasm-mem',
    './canvas',
    './input',
    './fonts/*',
  ];
  for (const sub of requiredSubpaths) {
    assert.ok(sub in pkg.exports, `Missing subpath export: ${sub}`);
  }

  // Verify live dynamic import + key symbol exports across W0, W1, W2, W3
  const expectedSymbols = {
    './boot': ['bootWebDrawn', 'instantiateWasmStreaming', 'createLazyExtensionLoader', 'renderWebDrawnHtml', 'buildCdnHeadersManifest'],
    './surface': ['createWebSurfaceManager', 'prewarmWebGpuSdfPipeline', 'SDF_UBER_SHADER_WGSL'],
    './shader': ['createCustomShaderLayer', 'getSharedGpuDevice'],
    './text-pal': ['createWebTextAndImagePal', 'createFontInstanceRegistry', 'createDualGlyphAtlas'],
    './ime': ['createWebImeProxy', 'createInputImeRouterMirror', 'computeScreenImeAnchor'],
    './a11y': ['createAccessibilityOverlay', 'createCanvasAgentAdapter'],
    './agent': ['createAgent', 'registerWebMcpTools'],
    './transfer': ['createWebTransfer', 'encodeTransfer', 'decodeTransfer'],
    './wasm-mem': ['createWasmMemoryBridge', 'detectBrowserCapabilities'],
  };

  for (const [sub, symbols] of Object.entries(expectedSymbols)) {
    const filePath = path.join(RUNTIME_DIR, pkg.exports[sub]);
    assert.ok(fs.existsSync(filePath), `Export target missing on disk: ${filePath}`);
    const mod = await import(pathToFileURL(filePath).href);
    for (const sym of symbols) {
      assert.ok(sym in mod, `Export ${sub} missing expected symbol ${sym}`);
    }
  }

  // Minified and source boot modules must expose identical symbol sets
  assert.deepEqual(Object.keys(bootMin).sort(), Object.keys(bootSrc).sort());
});

test('renderWebDrawnHtml emits < 8 KiB zero-framework inline skeleton with wasm preload and 0 default fonts', () => {
  const html = bootMin.renderWebDrawnHtml({
    title: 'Kova Workbench',
    wasmFile: './app.deadbeef1234.wasm',
    runtimeFile: './runtime.cafebabe5678.mjs',
    dataUrl: '/api/bootstrap.json',
  });
  const byteLen = Buffer.byteLength(html, 'utf8');
  assert.ok(byteLen < 8192, `HTML shell (${byteLen} B) must be < 8192 B`);
  assert.match(html, /<link rel="preload" as="fetch" type="application\/wasm" href="\.\/app\.deadbeef1234\.wasm" crossorigin>/);
  assert.match(html, /<link rel="modulepreload" href="\.\/runtime\.cafebabe5678\.mjs">/);
  assert.match(html, /id="kova-skeleton"/);
  assert.match(html, /id="kova-canvas"/);
  assert.doesNotMatch(html, /@font-face|\.woff2?|\.ttf|\.otf/i);
  assert.doesNotMatch(html, /react|vue|angular|svelte/i);

  const cdn = bootMin.buildCdnHeadersManifest([
    { file: 'index.html' },
    { file: 'app.deadbeef1234.wasm' },
    { file: 'app.deadbeef1234.wasm.br' },
    { file: 'app.deadbeef1234.wasm.gz' },
    { file: 'runtime.cafebabe5678.mjs' },
  ]);
  assert.equal(cdn.schema, 'kova.ui.web_drawn.cdn_headers.v1');
  const byPath = Object.fromEntries(cdn.rules.map((r) => [r.path, r.headers]));
  assert.equal(byPath['/index.html']['Cache-Control'], 'no-cache');
  assert.equal(byPath['/app.deadbeef1234.wasm']['Cache-Control'], 'public, max-age=31536000, immutable');
  assert.equal(byPath['/app.deadbeef1234.wasm']['Content-Type'], 'application/wasm');
  assert.equal(byPath['/app.deadbeef1234.wasm.br']['Content-Encoding'], 'br');
  assert.equal(byPath['/app.deadbeef1234.wasm.gz']['Content-Encoding'], 'gzip');
});

test('E2E static HTTP server: bootWebDrawn hits instantiateStreaming with >80% parallel data overlap and seamless skeleton swap', async () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'kova-web-drawn-http-'));
  try {
    const packRes = runBudgetScript([
      '--pack-dir', tmpDir,
      '--data-url', '/api/initial.json',
      '--json',
    ]);
    assert.equal(packRes.code, 0, `Pack failed: ${packRes.stderr}`);
    const report = JSON.parse(packRes.stdout);
    assert.equal(report.ok, true);

    const manifest = JSON.parse(fs.readFileSync(path.join(tmpDir, 'web-drawn-manifest.json'), 'utf8'));
    const cdnHeaders = JSON.parse(fs.readFileSync(path.join(tmpDir, 'cdn-headers.json'), 'utf8'));
    const headerMap = new Map(cdnHeaders.rules.map((r) => [r.path, r.headers]));

    const server = http.createServer((req, res) => {
      const urlPath = (req.url || '/').split('?')[0];
      if (urlPath === '/api/initial.json') {
        setTimeout(() => {
          res.writeHead(200, { 'Content-Type': 'application/json' });
          res.end(JSON.stringify({ status: 'ready', items: 42 }));
        }, 45);
        return;
      }
      if (urlPath === '/bad-mime.wasm') {
        const wasmBytes = fs.readFileSync(path.join(tmpDir, manifest.wasm));
        res.writeHead(200, { 'Content-Type': 'application/octet-stream' });
        res.end(wasmBytes);
        return;
      }
      const filePath = path.join(tmpDir, urlPath === '/' ? 'index.html' : urlPath.slice(1));
      if (!fs.existsSync(filePath)) {
        res.writeHead(404);
        res.end('not found');
        return;
      }
      const hdrs = headerMap.get(urlPath) ?? { 'Content-Type': 'application/octet-stream' };
      const body = fs.readFileSync(filePath);
      const delayMs = urlPath.endsWith('.wasm') ? 45 : 0;
      setTimeout(() => {
        res.writeHead(200, hdrs);
        res.end(body);
      }, delayMs);
    });

    await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
    const { port } = server.address();
    const base = `http://127.0.0.1:${port}`;

    try {
      // Verify static index.html served cleanly
      const htmlResp = await fetch(`${base}/index.html`);
      assert.equal(htmlResp.status, 200);
      assert.equal(htmlResp.headers.get('cache-control'), 'no-cache');

      // Primary path: WebAssembly.instantiateStreaming + parallel data fetch
      const mockDoc = createMockDocument();
      let firstFrameCalled = false;
      let gpuPrewarmed = false;
      const booted = await bootMin.bootWebDrawn({
        wasmUrl: `${base}/${manifest.wasm}`,
        dataUrl: `${base}/api/initial.json`,
        document: mockDoc,
        prewarmGpu: async () => {
          gpuPrewarmed = true;
          return { backend: 'webgpu-prewarmed' };
        },
        onFirstFrame: ({ instance, initialData, gpu }) => {
          firstFrameCalled = true;
          assert.equal(instance.exports.kova_web_frame_tick(1n), 0);
          assert.equal(initialData.status, 'ready');
          assert.equal(gpu.backend, 'webgpu-prewarmed');
        },
      });

      assert.equal(firstFrameCalled, true);
      assert.equal(gpuPrewarmed, true);
      assert.equal(booted.metrics.usedStreaming, true);
      assert.equal(booted.metrics.fallbackReason, null);
      assert.equal(booted.metrics.skeletonRemoved, true);
      assert.equal(mockDoc.isSkeletonRemoved(), true);
      assert.equal(mockDoc.attrs.get('canvas:data-kova-ready'), 'true');
      assert.equal(booted.metrics.defaultFontRequests, 0);
      assert.ok(
        booted.metrics.parallelOverlapRatio > 0.8,
        `Expected >80% parallel overlap, got ${(booted.metrics.parallelOverlapRatio * 100).toFixed(1)}%`
      );

      // Fallback path: static host missing application/wasm MIME -> warns & falls back to ArrayBuffer
      const warnings = [];
      const fallbackBoot = await bootMin.bootWebDrawn({
        wasmUrl: `${base}/bad-mime.wasm`,
        document: createMockDocument(),
        warn: (msg) => warnings.push(msg),
      });
      assert.equal(fallbackBoot.metrics.usedStreaming, false);
      assert.match(fallbackBoot.metrics.fallbackReason, /invalid_wasm_mime/);
      assert.equal(warnings.length, 1);
      assert.match(warnings[0], /application\/wasm/);
      assert.equal(fallbackBoot.instance.exports.kova_web_frame_tick(2n), 0);
    } finally {
      server.close();
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test('createLazyExtensionLoader defers heavy extensions without blocking first paint and enforces <32KiB subset font cap', async () => {
  let importCount = 0;
  let fontReadyInfo = null;
  const addedFaces = [];

  class FakeFontFace {
    constructor(family, source, desc) {
      this.family = family;
      this.source = source;
      this.desc = desc;
      this.loaded = false;
    }
    async load() {
      this.loaded = true;
      return this;
    }
  }

  const loader = bootMin.createLazyExtensionLoader({
    importModule: async (spec) => {
      importCount += 1;
      await new Promise((r) => setTimeout(r, 10));
      return { spec, ready: true };
    },
    fetch: async (url) => {
      if (url.includes('oversized.woff2')) {
        return { ok: true, status: 200, arrayBuffer: async () => new ArrayBuffer(33_000) };
      }
      if (url.includes('.woff2')) {
        return { ok: true, status: 200, arrayBuffer: async () => new ArrayBuffer(12_345) };
      }
      return { ok: true, status: 200, json: async () => ({ grammars: ['kova', 'js'] }) };
    },
    FontFace: FakeFontFace,
    fonts: { add: (face) => addedFaces.push(face) },
    onFontReady: (info) => { fontReadyInfo = info; },
  });

  // Zero extensions loaded before explicit demand
  assert.equal(loader.isLoaded('a11y'), false);
  assert.equal(loader.isLoaded('complexScriptBidi'), false);
  assert.equal(loader.isLoaded('deterministicSubsetFont'), false);

  // Deduplicate concurrent ESM loads
  const [m1, m2] = await Promise.all([loader.load('a11y'), loader.load('a11y')]);
  assert.equal(importCount, 1);
  assert.strictEqual(m1, m2);
  assert.equal(loader.isLoaded('a11y'), true);

  // Load syntaxHighlight asset lazily
  const syntax = await loader.load('syntaxHighlight');
  assert.deepEqual(syntax.grammars, ['kova', 'js']);

  // Load deterministic subset font lazily (< 32 KiB) and trigger FontInstance.reconfigure hook
  const fontRes = await loader.load('deterministicSubsetFont');
  assert.equal(fontRes.bytes, 12_345);
  assert.equal(addedFaces.length, 1);
  assert.equal(addedFaces[0].loaded, true);
  assert.equal(fontReadyInfo.family, 'KovaMonoSubset');

  // Reject oversized subset font (>= 32 KiB)
  const strictLoader = bootMin.createLazyExtensionLoader({
    fetch: async () => ({ ok: true, status: 200, arrayBuffer: async () => new ArrayBuffer(33_000) }),
    FontFace: FakeFontFace,
  });
  await assert.rejects(
    () => strictLoader.load('deterministicSubsetFont', { url: './fonts/oversized.woff2' }),
    /exceeds cap/
  );
});

test('check_web_drawn_budget.py hard-blocks oversized wasm.br, total >550KiB, default font requests, and >=8KiB HTML', () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'kova-web-drawn-ratchet-'));
  try {
    // Baseline pack passes
    const okRes = runBudgetScript(['--pack-dir', tmpDir, '--json']);
    assert.equal(okRes.code, 0, okRes.stderr);
    const okReport = JSON.parse(okRes.stdout);
    assert.equal(okReport.ok, true);
    assert.ok(okReport.totals.total_first_paint_br_bytes <= 563_200);
    assert.ok(okReport.totals.total_first_paint_gz_bytes <= 563_200);
    assert.ok(okReport.totals.glue_br_bytes <= 35_840);
    assert.ok(okReport.totals.glue_gz_bytes <= 35_840);
    assert.equal(okReport.totals.default_font_bytes, 0);
    assert.equal(okReport.totals.default_font_requests, 0);

    const manifest = JSON.parse(fs.readFileSync(path.join(tmpDir, 'web-drawn-manifest.json'), 'utf8'));

    // 1. Oversized wasm.br (> 450 KiB) -> hard block
    const origBr = fs.readFileSync(path.join(tmpDir, manifest.wasm_br));
    fs.writeFileSync(path.join(tmpDir, manifest.wasm_br), Buffer.alloc(460_801, 0xaa));
    const wasmFail = runBudgetScript(['--bundle-dir', tmpDir, '--json']);
    assert.equal(wasmFail.code, 1);
    assert.match(wasmFail.stdout, /wasm\.br.*exceeds cap/);
    fs.writeFileSync(path.join(tmpDir, manifest.wasm_br), origBr);

    // 2. Total budget tighter than actual bundle -> hard block
    const totalFail = runBudgetScript(['--bundle-dir', tmpDir, '--max-total-bytes', '1024', '--json']);
    assert.equal(totalFail.code, 1);
    assert.match(totalFail.stdout, /total first-paint.*exceeds cap/);

    // 3. Default font preload injected into index.html -> hard block
    const htmlPath = path.join(tmpDir, 'index.html');
    const origHtml = fs.readFileSync(htmlPath, 'utf8');
    fs.writeFileSync(
      htmlPath,
      origHtml.replace('</head>', '<link rel="preload" as="font" href="./cjk.woff2"></head>')
    );
    const fontFail = runBudgetScript(['--bundle-dir', tmpDir, '--json']);
    assert.equal(fontFail.code, 1);
    assert.match(fontFail.stdout, /0 font requests/);

    // 4. HTML >= 8 KiB -> hard block
    fs.writeFileSync(htmlPath, origHtml + '<!--' + 'x'.repeat(8192) + '-->');
    const htmlFail = runBudgetScript(['--bundle-dir', tmpDir, '--json']);
    assert.equal(htmlFail.code, 1);
    assert.match(htmlFail.stdout, /index\.html raw size/);
    fs.writeFileSync(htmlPath, origHtml);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test('Pure-Kova tooling wires --target=web-drawn across web_drawn_pack.kova, package.kova, and cmd/kova_ui/main.kova', () => {
  const packKova = fs.readFileSync(path.join(REPO_ROOT, 'x/tooling/web_drawn_pack.kova'), 'utf8');
  const mainKova = fs.readFileSync(path.join(REPO_ROOT, 'cmd/kova_ui/main.kova'), 'utf8');
  const pkgKova = fs.readFileSync(path.join(REPO_ROOT, 'x/tooling/package.kova'), 'utf8');

  assert.match(packKova, /package x\.tooling\.web_drawn_pack/);
  assert.match(packKova, /--gc-sections/);
  assert.match(packKova, /wasm-opt/);
  assert.match(packKova, /-Oz/);
  assert.match(packKova, /public, max-age=31536000, immutable/);
  assert.match(packKova, /application\/wasm/);
  assert.match(packKova, /bootWebDrawn/);

  assert.match(mainKova, /import x\.tooling\.web_drawn_pack/);
  assert.match(mainKova, /opts\.target == "web-drawn"/);
  assert.match(pkgKova, /name: "web-drawn"/);
});

function extractStaticRelativeImports(source) {
  const specs = new Set();
  const re = /\b(?:import|export)\s*(?:[^;'"]*?\bfrom\s*)?['"](\.[^'"]+)['"]/g;
  let match;
  while ((match = re.exec(source)) !== null) {
    specs.add(match[1]);
  }
  return Array.from(specs);
}

test('default web-drawn bundle packs kova-ui-shader.mjs as a core dependency without duplicating lazy/CDN entries', async () => {
  const packKova = fs.readFileSync(path.join(REPO_ROOT, 'x/tooling/web_drawn_pack.kova'), 'utf8');
  const mainKova = fs.readFileSync(path.join(REPO_ROOT, 'cmd/kova_ui/main.kova'), 'utf8');

  const coreMods = Array.from(packKova.matchAll(/core_mods\.push\("([^"]+)"\)/g), (m) => m[1]);
  const lazyMods = Array.from(packKova.matchAll(/lazy_mods\.push\("([^"]+)"\)/g), (m) => m[1]);

  assert.ok(coreMods.includes('kova-ui-surface.mjs'), 'core_mods must include kova-ui-surface.mjs');
  assert.ok(coreMods.includes('kova-ui-shader.mjs'), 'core_mods must include kova-ui-shader.mjs');
  assert.ok(coreMods.includes('kova-ui-offscreen.mjs'), 'the dynamic decoder must be packaged');
  assert.equal(new Set(coreMods).size, coreMods.length, 'core_mods must not contain duplicates');
  assert.equal(
    lazyMods.includes('kova-ui-shader.mjs'),
    false,
    'kova-ui-shader.mjs must not remain in lazy_mods (prevents duplicate copy and CDN header rules)'
  );
  for (const mod of coreMods) {
    assert.equal(
      lazyMods.includes(mod),
      false,
      `Module ${mod} must not appear in both core_mods and lazy_mods`
    );
  }

  // --include-shader remains accepted as a compatibility flag
  assert.match(packKova, /pub include_shader: bool/);
  assert.match(packKova, /include_shader: false/);
  assert.match(mainKova, /ex == "--include-shader"/);
  assert.match(mainKova, /include_shader: true/);

  // Materialize an isolated default web-drawn output directory using only core_mods + boot runtime
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'kova-web-drawn-default-deps-'));
  try {
    fs.copyFileSync(path.join(RUNTIME_DIR, 'kova-ui-boot.mjs'), path.join(tmpDir, 'runtime.test00000000.mjs'));
    for (const mod of coreMods) {
      const src = path.join(RUNTIME_DIR, mod);
      assert.ok(fs.existsSync(src), `Missing core module source on disk: ${src}`);
      fs.copyFileSync(src, path.join(tmpDir, mod));
    }

    assert.ok(fs.existsSync(path.join(tmpDir, 'kova-ui-surface.mjs')));
    assert.ok(fs.existsSync(path.join(tmpDir, 'kova-ui-shader.mjs')));

    // Every static relative ESM import from every core module must resolve inside the default output dir
    for (const mod of coreMods) {
      const modPath = path.join(tmpDir, mod);
      const src = fs.readFileSync(modPath, 'utf8');
      const relImports = extractStaticRelativeImports(src);
      for (const spec of relImports) {
        const resolved = path.resolve(path.dirname(modPath), spec);
        assert.ok(
          fs.existsSync(resolved),
          `Static import ${spec} from ${mod} failed to resolve in default web-drawn output`
        );
      }
    }

    // Confirm kova-ui-surface.mjs specifically imports ./kova-ui-shader.mjs and loads via Node ESM
    const surfaceSrc = fs.readFileSync(path.join(tmpDir, 'kova-ui-surface.mjs'), 'utf8');
    const surfaceImports = extractStaticRelativeImports(surfaceSrc);
    assert.ok(
      surfaceImports.includes('./kova-ui-shader.mjs'),
      'Expected kova-ui-surface.mjs to statically import ./kova-ui-shader.mjs'
    );

    const surfaceMod = await import(pathToFileURL(path.join(tmpDir, 'kova-ui-surface.mjs')).href);
    assert.equal(typeof surfaceMod.createWebSurfaceManager, 'function');
    assert.equal(typeof surfaceMod.prewarmWebGpuSdfPipeline, 'function');
    assert.equal(typeof surfaceMod.SDF_UBER_SHADER_WGSL, 'string');

    // CDN headers manifest built from default outputs must not duplicate any module path
    const cdn = bootMin.buildCdnHeadersManifest([
      { file: 'index.html' },
      { file: 'app.test00000000.wasm' },
      { file: 'app.test00000000.wasm.br' },
      { file: 'app.test00000000.wasm.gz' },
      { file: 'runtime.test00000000.mjs' },
      ...coreMods.map((file) => ({ file })),
    ]);
    const rulePaths = cdn.rules.map((r) => r.path);
    assert.equal(new Set(rulePaths).size, rulePaths.length, 'cdn-headers.json must not contain duplicate paths');
    assert.equal(rulePaths.filter((p) => p === '/kova-ui-shader.mjs').length, 1);
    assert.equal(rulePaths.filter((p) => p === '/kova-ui-surface.mjs').length, 1);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

const BOOT_VARIANTS = [
  ['source (kova-ui-boot.src.mjs)', bootSrc],
  ['minified (kova-ui-boot.mjs)', bootMin],
];

for (const [label, bootMod] of BOOT_VARIANTS) {
  test(`[${label}] instantiateWasmStreaming re-fetches consumed response without clone and falls back to ArrayBuffer`, async () => {
    const wasmUrl = 'https://cdn.example.test/app.wasm';
    const expectedBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]).buffer;
    const mockInstance = { exports: { ok: 1 } };
    const mockModule = { tag: 'mock-wasm-module' };
    const warnings = [];

    let fetchCalls = 0;
    let origArrayBufferCalls = 0;
    let fallbackArrayBufferCalls = 0;
    let instantiateCalls = 0;
    let instantiateArg = null;

    const firstRes = {
      ok: true,
      status: 200,
      bodyUsed: false,
      headers: { 'content-type': 'application/wasm' },
      async arrayBuffer() {
        origArrayBufferCalls += 1;
        throw new Error('consumed response body must not be read again');
      },
    };
    assert.equal('clone' in firstRes, false);

    const secondRes = {
      ok: true,
      status: 200,
      bodyUsed: false,
      headers: { 'content-type': 'application/wasm' },
      async arrayBuffer() {
        fallbackArrayBufferCalls += 1;
        return expectedBytes;
      },
    };

    const res = await bootMod.instantiateWasmStreaming(wasmUrl, {}, {
      fetch: async (url, init) => {
        fetchCalls += 1;
        assert.equal(url, wasmUrl);
        assert.equal(init.credentials, 'same-origin');
        return fetchCalls === 1 ? firstRes : secondRes;
      },
      WebAssembly: {
        async instantiateStreaming(respPromise) {
          const r = await respPromise;
          r.bodyUsed = true;
          throw new Error('stream decoder aborted');
        },
        async instantiate(bytes) {
          instantiateCalls += 1;
          instantiateArg = bytes;
          return { instance: mockInstance, module: mockModule };
        },
      },
      warn: (msg) => warnings.push(msg),
    });

    assert.equal(fetchCalls, 2);
    assert.equal(origArrayBufferCalls, 0);
    assert.equal(fallbackArrayBufferCalls, 1);
    assert.equal(instantiateCalls, 1);
    assert.strictEqual(instantiateArg, expectedBytes);
    assert.strictEqual(res.instance, mockInstance);
    assert.strictEqual(res.module, mockModule);
    assert.equal(res.usedStreaming, false);
    assert.equal(res.fallbackReason, 'instantiateStreaming_failed:stream decoder aborted');
    assert.equal(warnings.length, 1);
    assert.match(warnings[0], /WebAssembly\.instantiateStreaming failed/);
  });

  test(`[${label}] instantiateWasmStreaming rejects 404/502/missing fallback responses before arrayBuffer or WebAssembly.instantiate`, async () => {
    const wasmUrl = 'https://cdn.example.test/app.wasm';
    const failureCases = [
      { name: 'HTTP 404', fallback: { ok: false, status: 404 }, expectedStatus: '404' },
      { name: 'HTTP 502', fallback: { ok: false, status: 502 }, expectedStatus: '502' },
      { name: 'missing response', fallback: null, expectedStatus: 'unknown' },
    ];

    for (const tc of failureCases) {
      let fetchCalls = 0;
      let origArrayBufferCalls = 0;
      let fallbackArrayBufferCalls = 0;
      let instantiateCalls = 0;
      const warnings = [];

      const firstRes = {
        ok: true,
        status: 200,
        bodyUsed: false,
        headers: { 'content-type': 'application/wasm' },
        async arrayBuffer() {
          origArrayBufferCalls += 1;
          throw new Error('consumed response body must not be read again');
        },
      };

      const secondRes = tc.fallback
        ? {
            ...tc.fallback,
            async arrayBuffer() {
              fallbackArrayBufferCalls += 1;
              return new ArrayBuffer(8);
            },
          }
        : null;

      await assert.rejects(
        () =>
          bootMod.instantiateWasmStreaming(wasmUrl, {}, {
            fetch: async () => {
              fetchCalls += 1;
              return fetchCalls === 1 ? firstRes : secondRes;
            },
            WebAssembly: {
              async instantiateStreaming(respPromise) {
                const r = await respPromise;
                r.bodyUsed = true;
                throw new Error('streaming failed');
              },
              async instantiate() {
                instantiateCalls += 1;
                return { instance: {}, module: {} };
              },
            },
            warn: (msg) => warnings.push(msg),
          }),
        (err) => {
          assert.ok(err instanceof Error);
          assert.ok(
            err.message.includes(wasmUrl),
            `Expected error for ${tc.name} to include URL, got: ${err.message}`
          );
          assert.ok(
            err.message.includes(`HTTP ${tc.expectedStatus}`),
            `Expected error for ${tc.name} to include HTTP ${tc.expectedStatus}, got: ${err.message}`
          );
          return true;
        }
      );

      assert.equal(fetchCalls, 2, `${tc.name}: expected re-fetch after consumed response`);
      assert.equal(origArrayBufferCalls, 0, `${tc.name}: consumed response body must not be read`);
      assert.equal(fallbackArrayBufferCalls, 0, `${tc.name}: error response body must not be read`);
      assert.equal(instantiateCalls, 0, `${tc.name}: error response must not enter WebAssembly.instantiate`);
      assert.equal(warnings.length, 1);
    }
  });

  test(`[${label}] instantiateWasmStreaming reuses unconsumed response without extra fetch on normal ArrayBuffer fallback`, async () => {
    const wasmUrl = 'https://cdn.example.test/unconsumed.wasm';
    const expectedBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]).buffer;
    const mockInstance = { exports: { ok: 2 } };
    const mockModule = { tag: 'unconsumed-module' };
    const warnings = [];

    let fetchCalls = 0;
    let origArrayBufferCalls = 0;
    let instantiateCalls = 0;

    const firstRes = {
      ok: true,
      status: 200,
      bodyUsed: false,
      headers: { 'content-type': 'application/wasm' },
      async arrayBuffer() {
        origArrayBufferCalls += 1;
        return expectedBytes;
      },
    };

    const res = await bootMod.instantiateWasmStreaming(wasmUrl, {}, {
      fetch: async () => {
        fetchCalls += 1;
        return firstRes;
      },
      WebAssembly: {
        async instantiateStreaming() {
          throw new Error('streaming rejected before reading body');
        },
        async instantiate(bytes) {
          instantiateCalls += 1;
          assert.strictEqual(bytes, expectedBytes);
          return { instance: mockInstance, module: mockModule };
        },
      },
      warn: (msg) => warnings.push(msg),
    });

    assert.equal(fetchCalls, 1);
    assert.equal(origArrayBufferCalls, 1);
    assert.equal(instantiateCalls, 1);
    assert.strictEqual(res.instance, mockInstance);
    assert.strictEqual(res.module, mockModule);
    assert.equal(res.usedStreaming, false);
    assert.equal(res.fallbackReason, 'instantiateStreaming_failed:streaming rejected before reading body');
    assert.equal(warnings.length, 1);
  });
}

test('offscreen RTP2 decoder transforms PushClip and normalizes negative-scale FillRect/StrokeRect identically in source and minified builds', async () => {
  const bytes = [];
  const u32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, v >>> 0, true); bytes.push(...b); };
  const f32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setFloat32(0, v, true); bytes.push(...b); };
  // Header: RTP2 magic + 7 ops
  u32(0x52545032); u32(7);
  // 1. PushTransform(translateX=10, translateY=20, scaleX=-2, scaleY=-1.5)
  u32(8); f32(10); f32(20); f32(-2); f32(-1.5);
  // 2. PushClip(x=5, y=4, w=10, h=8, r=2) -> tx=-20, ty=2, tw=20, th=12, tr=3
  u32(1); f32(5); f32(4); f32(10); f32(8); f32(2);
  // 3. FillRect(x=1, y=2, w=4, h=6, rgba=0x112233ff, r=1) -> tx=0, ty=8, tw=8, th=9, tr=1.5
  u32(3); f32(1); f32(2); f32(4); f32(6); u32(0x112233ff); f32(1);
  // 4. StrokeRect(x=2, y=3, w=5, h=4, rgba=0xff0000ff, strokeWidth=2, r=0) -> tx=-4, ty=9.5, tw=10, th=6, sw=3
  u32(4); f32(2); f32(3); f32(5); f32(4); u32(0xff0000ff); f32(2); f32(0);
  // 5. PopClip
  u32(2);
  // 6. PopTransform
  u32(9);
  // 7. FillRect under identity transform(x=3, y=4, w=5, h=6, rgba=0x00ff00ff, r=0)
  u32(3); f32(3); f32(4); f32(5); f32(6); u32(0x00ff00ff); f32(0);

  const tape = new Uint8Array(bytes);
  for (const modName of ['kova-ui-offscreen.src.mjs', 'kova-ui-offscreen.mjs']) {
    const { decodeOffscreenRtp2 } = await import(pathToFileURL(path.join(RUNTIME_DIR, modName)).href);
    const ops = decodeOffscreenRtp2(tape);
    assert.ok(Array.isArray(ops), `${modName}: expected decoded ops`);
    // PushClip emits SAVE(10), BEGIN_PATH(0), ROUNDED_RECT(8), CLIP(23)
    assert.equal(ops[0].opcode, 10);
    assert.equal(ops[1].opcode, 0);
    assert.equal(ops[2].opcode, 8);
    assert.deepEqual(Array.from(ops[2].args), [-20, 2, 20, 12, 3], `${modName}: PushClip transformed & normalized`);
    assert.equal(ops[3].opcode, 23);
    // FillRect emits BEGIN_PATH(0), ROUNDED_RECT(8), FILL_COLOR(16), FILL(24)
    assert.equal(ops[5].opcode, 8);
    assert.deepEqual(Array.from(ops[5].args), [0, 8, 8, 9, 1.5], `${modName}: FillRect negative-scale normalized`);
    // StrokeRect emits BEGIN_PATH(0), RECT(7), STROKE_COLOR(17), STROKE_WIDTH(18), STROKE(25)
    assert.equal(ops[9].opcode, 7);
    assert.deepEqual(Array.from(ops[9].args), [-4, 9.5, 10, 6], `${modName}: StrokeRect negative-scale normalized`);
    assert.equal(ops[11].opcode, 18);
    assert.deepEqual(Array.from(ops[11].args), [3], `${modName}: StrokeRect strokeWidth scaled by min(|sx|,|sy|)`);
    // PopClip emits RESTORE(11)
    assert.equal(ops[13].opcode, 11);
    // Identity FillRect emits BEGIN_PATH(0), RECT(7), FILL_COLOR(16), FILL(24)
    assert.equal(ops[15].opcode, 7);
    assert.deepEqual(Array.from(ops[15].args), [3, 4, 5, 6], `${modName}: identity FillRect`);
  }
});
