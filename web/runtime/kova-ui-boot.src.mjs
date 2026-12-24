/**
 * @fileoverview Zero-waterfall streaming boot shell & non-blocking lazy extension
 * loader for Kova UI Web Self-Drawn (`--target=web-drawn`, KOV-1618).
 *
 * Architectural contract (`docs/web-self-drawn.md` §5):
 * - Instant-paint `< 8 KiB` inline HTML/CSS skeleton (`< 200 ms` blank-screen elimination)
 * - Three-way parallel launch at T+0:
 *     1. `WebAssembly.instantiateStreaming` for fingerprinted `app.<hash>.wasm`
 *        (with safe `ArrayBuffer` fallback + console warning when static server
 *        omits `Content-Type: application/wasm`)
 *     2. Parallel initial application data `fetch` (`> 80%` overlap with `.wasm`)
 *     3. Parallel WebGPU device/pipeline prewarm (`createRenderPipelineAsync`)
 * - Zero default font downloads (`0 B` `HostSystemFont` first paint)
 * - Non-blocking async lazy loader for heavy optional extensions (`KOV-1611`
 *   complex script/BiDi shaper, syntax highlighting, `< 32 KiB` deterministic
 *   subset `.woff2`, custom WGSL shader, VirtualAX, WebMCP agent, KVT1 transfer).
 */

export const WEB_DRAWN_BUDGET_LIMITS = Object.freeze({
  totalCompressedBytes: 563_200, // 550 KiB hard CI ratchet
  wasmBrotliBytes: 460_800, // 450 KiB hard cap for app.<hash>.wasm.br
  htmlShellBytes: 8_192, // < 8 KiB raw inline skeleton HTML
  htmlPlusJsGlueBytes: 35_840, // 35 KiB combined compressed HTML + first-paint JS glue
  defaultFontBytes: 0, // 0 B default HostSystemFont first paint
  deterministicSubsetFontMaxBytes: 32_767, // strictly < 32 KiB opt-in .woff2
  slow4gFirstFrameMs: 5_000, // < 5000 ms Slow 4G cold first paint
  minParallelOverlapRatio: 0.8, // > 80% network overlap between .wasm and data fetch
});

export const WEB_DRAWN_CORE_MODULES = Object.freeze([
  'kova-ui-boot.mjs',
  'kova-ui-wasm-mem.mjs',
  'kova-ui-surface.mjs',
  'kova-ui-shader.mjs',
]);

export const WEB_DRAWN_LAZY_EXTENSIONS = Object.freeze({
  textPal: Object.freeze({
    id: 'textPal',
    kind: 'esm',
    defaultSpec: './kova-ui-text-pal.mjs',
    firstPaintBlocking: false,
  }),
  ime: Object.freeze({
    id: 'ime',
    kind: 'esm',
    defaultSpec: './kova-ui-ime.mjs',
    firstPaintBlocking: false,
  }),
  shader: Object.freeze({
    id: 'shader',
    kind: 'esm',
    defaultSpec: './kova-ui-shader.mjs',
    firstPaintBlocking: false,
  }),
  a11y: Object.freeze({
    id: 'a11y',
    kind: 'esm',
    defaultSpec: './kova-ui-a11y.mjs',
    firstPaintBlocking: false,
  }),
  agent: Object.freeze({
    id: 'agent',
    kind: 'esm',
    defaultSpec: './kova-ui-agent.mjs',
    firstPaintBlocking: false,
  }),
  transfer: Object.freeze({
    id: 'transfer',
    kind: 'esm',
    defaultSpec: './web_transfer.mjs',
    firstPaintBlocking: false,
  }),
  complexScriptBidi: Object.freeze({
    id: 'complexScriptBidi',
    kind: 'esm',
    defaultSpec: './ext/kova-ui-bidi-shaper.mjs',
    firstPaintBlocking: false,
  }),
  syntaxHighlight: Object.freeze({
    id: 'syntaxHighlight',
    kind: 'asset',
    defaultSpec: './ext/kova-ui-syntax-grammars.json',
    firstPaintBlocking: false,
  }),
  deterministicSubsetFont: Object.freeze({
    id: 'deterministicSubsetFont',
    kind: 'font',
    defaultSpec: './fonts/mono-ascii-subset.woff2',
    family: 'KovaMonoSubset',
    maxBytes: WEB_DRAWN_BUDGET_LIMITS.deterministicSubsetFontMaxBytes,
    firstPaintBlocking: false,
  }),
});

function defaultNow() {
  if (typeof globalThis.performance?.now === 'function') {
    return globalThis.performance.now();
  }
  return Date.now();
}

/**
 * Compute temporal overlap ratio in `[0, 1]` between two network spans
 * `{ startMs, endMs }`, normalized by the shorter span duration so concurrent
 * launches where one request finishes inside the other report `1.0`.
 *
 * @param {{ startMs: number, endMs: number } | null} spanA
 * @param {{ startMs: number, endMs: number } | null} spanB
 * @returns {number}
 */
export function computeParallelOverlapRatio(spanA, spanB) {
  if (!spanA || !spanB) return 0;
  const aStart = Number(spanA.startMs);
  const aEnd = Number(spanA.endMs);
  const bStart = Number(spanB.startMs);
  const bEnd = Number(spanB.endMs);
  if (
    !Number.isFinite(aStart) ||
    !Number.isFinite(aEnd) ||
    !Number.isFinite(bStart) ||
    !Number.isFinite(bEnd)
  ) {
    return 0;
  }
  const durA = Math.max(0, aEnd - aStart);
  const durB = Math.max(0, bEnd - bStart);
  const overlap = Math.max(0, Math.min(aEnd, bEnd) - Math.max(aStart, bStart));
  const minDur = Math.min(durA, durB);
  if (minDur <= 0) {
    return aStart === bStart ? 1 : 0;
  }
  return Math.max(0, Math.min(1, overlap / minDur));
}

function getResponseContentType(response) {
  if (!response?.headers) return '';
  if (typeof response.headers.get === 'function') {
    return String(response.headers.get('content-type') || '');
  }
  const raw = response.headers['content-type'] || response.headers['Content-Type'] || '';
  return String(raw);
}

/**
 * Stream-compile and instantiate a `.wasm` module with `WebAssembly.instantiateStreaming`,
 * falling back safely with a console warning to `ArrayBuffer` instantiation when
 * a static host does not serve `Content-Type: application/wasm`.
 *
 * @param {string} wasmUrl
 * @param {WebAssembly.Imports} [importObject]
 * @param {object} [options]
 */
export async function instantiateWasmStreaming(wasmUrl, importObject = {}, options = {}) {
  const fetchFn = options.fetch ?? globalThis.fetch;
  const wasmApi = options.WebAssembly ?? globalThis.WebAssembly;
  const warn = options.warn ?? ((msg) => globalThis.console?.warn?.(msg));
  const now = options.now ?? defaultNow;

  if (typeof fetchFn !== 'function') {
    throw new TypeError('kova-ui-boot: fetch API is required to load WebAssembly module');
  }
  if (!wasmApi || typeof wasmApi.instantiate !== 'function') {
    throw new TypeError('kova-ui-boot: WebAssembly API is unavailable');
  }

  const fetchStartMs = now();
  const responsePromise = Promise.resolve(
    fetchFn(wasmUrl, { credentials: options.credentials ?? 'same-origin' })
  );

  const response = await responsePromise;
  const fetchEndMs = now();

  if (response && response.ok === false) {
    throw new Error(
      `kova-ui-boot: failed to fetch ${wasmUrl} (HTTP ${response.status ?? 'unknown'})`
    );
  }

  const contentType = getResponseContentType(response).toLowerCase();
  const hasWasmMime = contentType.includes('application/wasm');
  const canStream = typeof wasmApi.instantiateStreaming === 'function' && hasWasmMime;

  let usedStreaming = false;
  let fallbackReason = null;
  let result;

  if (canStream) {
    try {
      result = await wasmApi.instantiateStreaming(Promise.resolve(response), importObject);
      usedStreaming = true;
    } catch (err) {
      fallbackReason = `instantiateStreaming_failed:${err?.message ?? String(err)}`;
      warn(
        `[kova-ui-boot] WebAssembly.instantiateStreaming failed for "${wasmUrl}" (${fallbackReason}); falling back to ArrayBuffer instantiation.`
      );
      const fallbackRes = response?.bodyUsed
        ? await fetchFn(wasmUrl, { credentials: options.credentials ?? 'same-origin' })
        : response;
      if (!fallbackRes || fallbackRes.ok === false) {
        throw new Error(
          `kova-ui-boot: failed to fetch ${wasmUrl} (HTTP ${fallbackRes?.status ?? 'unknown'})`
        );
      }
      const bytes = await fallbackRes.arrayBuffer();
      result = await wasmApi.instantiate(bytes, importObject);
    }
  } else {
    fallbackReason =
      typeof wasmApi.instantiateStreaming !== 'function'
        ? 'instantiateStreaming_unavailable'
        : `invalid_wasm_mime:${contentType || 'missing'}`;
    warn(
      `[kova-ui-boot] "${wasmUrl}" served with Content-Type "${contentType || '(none)'}" instead of "application/wasm" (${fallbackReason}); falling back to ArrayBuffer. Configure static server MIME type for streaming compilation.`
    );
    const bytes = await response.arrayBuffer();
    result = await wasmApi.instantiate(bytes, importObject);
  }

  const instantiateEndMs = now();
  return {
    instance: result.instance,
    module: result.module,
    usedStreaming,
    fallbackReason,
    contentType,
    timing: {
      fetchStartMs,
      fetchEndMs,
      instantiateEndMs,
    },
  };
}

/**
 * Create a non-blocking lazy extension loader for heavy optional capabilities
 * (KOV-1611 complex script/BiDi, syntax highlighting, opt-in `< 32 KiB` subset
 * `.woff2` font, custom WGSL shader, VirtualAX, WebMCP agent, KVT1 transfer).
 *
 * Extensions are NEVER fetched before first paint unless explicitly invoked.
 *
 * @param {object} [options]
 */
export function createLazyExtensionLoader(options = {}) {
  const baseUrl = options.baseUrl ?? '';
  const importModule = options.importModule ?? ((spec) => import(spec));
  const fetchFn = options.fetch ?? globalThis.fetch;
  const FontFaceCtor = options.FontFace ?? globalThis.FontFace;
  const documentFonts = options.fonts ?? globalThis.document?.fonts ?? null;
  const onFontReady = typeof options.onFontReady === 'function' ? options.onFontReady : null;
  const now = options.now ?? defaultNow;

  const registry = new Map();
  for (const [key, def] of Object.entries(WEB_DRAWN_LAZY_EXTENSIONS)) {
    registry.set(key, { ...def });
  }
  if (options.extensions && typeof options.extensions === 'object') {
    for (const [key, def] of Object.entries(options.extensions)) {
      registry.set(key, {
        id: key,
        kind: def.kind ?? 'esm',
        defaultSpec: def.url ?? def.defaultSpec ?? '',
        family: def.family,
        maxBytes: def.maxBytes,
        firstPaintBlocking: false,
      });
    }
  }

  const inflight = new Map();
  const loaded = new Map();
  const loadMetrics = new Map();

  function resolveUrl(spec) {
    if (!baseUrl || !spec || /^https?:\/\//i.test(spec) || spec.startsWith('/')) {
      return spec;
    }
    const cleanBase = baseUrl.endsWith('/') ? baseUrl : `${baseUrl}/`;
    const cleanSpec = spec.startsWith('./') ? spec.slice(2) : spec;
    return `${cleanBase}${cleanSpec}`;
  }

  async function load(name, overrides = {}) {
    if (loaded.has(name)) {
      return loaded.get(name);
    }
    if (inflight.has(name)) {
      return inflight.get(name);
    }
    const def = registry.get(name);
    if (!def) {
      throw new Error(`kova-ui-boot: unknown lazy extension "${name}"`);
    }
    const spec = resolveUrl(overrides.url ?? def.defaultSpec);
    const startMs = now();

    const task = (async () => {
      let value;
      if (def.kind === 'esm') {
        value = await importModule(spec);
      } else if (def.kind === 'font') {
        if (typeof fetchFn !== 'function') {
          throw new TypeError('kova-ui-boot: fetch API required to stream subset font');
        }
        const res = await fetchFn(spec, { credentials: 'same-origin' });
        if (res && res.ok === false) {
          throw new Error(`kova-ui-boot: font fetch failed for ${spec} (HTTP ${res.status})`);
        }
        const buf = await res.arrayBuffer();
        if (def.maxBytes && buf.byteLength > def.maxBytes) {
          throw new Error(
            `kova-ui-boot: subset font "${spec}" (${buf.byteLength} B) exceeds cap (${def.maxBytes} B)`
          );
        }
        const family = overrides.family ?? def.family ?? 'KovaMonoSubset';
        let face = null;
        if (typeof FontFaceCtor === 'function') {
          face = new FontFaceCtor(family, buf, overrides.descriptors ?? { display: 'swap' });
          if (typeof face.load === 'function') {
            await face.load();
          }
          documentFonts?.add?.(face);
        }
        value = { family, bytes: buf.byteLength, face, url: spec };
        if (onFontReady) {
          onFontReady(value);
        }
      } else {
        if (typeof fetchFn !== 'function') {
          throw new TypeError('kova-ui-boot: fetch API required to load lazy asset');
        }
        const res = await fetchFn(spec, { credentials: 'same-origin' });
        if (res && res.ok === false) {
          throw new Error(`kova-ui-boot: asset fetch failed for ${spec} (HTTP ${res.status})`);
        }
        value =
          typeof res.json === 'function' && spec.endsWith('.json')
            ? await res.json()
            : await res.arrayBuffer();
      }
      loaded.set(name, value);
      loadMetrics.set(name, {
        id: name,
        url: spec,
        kind: def.kind,
        startMs,
        endMs: now(),
        firstPaintBlocking: false,
      });
      return value;
    })();

    inflight.set(name, task);
    try {
      return await task;
    } finally {
      inflight.delete(name);
    }
  }

  return {
    load,
    isLoaded: (name) => loaded.has(name),
    listRegistered: () => Array.from(registry.keys()),
    getMetrics: () => Object.fromEntries(loadMetrics.entries()),
  };
}

/**
 * Seamlessly swap out the inline CSS skeleton once Wasm draws its first frame.
 *
 * @param {Document | HTMLElement | null} rootOrDocument
 * @param {object} [options]
 * @returns {boolean} True if a skeleton element was found and dismissed.
 */
export function mountSkeletonSwap(rootOrDocument, options = {}) {
  const doc = rootOrDocument ?? globalThis.document ?? null;
  if (!doc || typeof doc.querySelector !== 'function') {
    return false;
  }
  const skeleton =
    doc.querySelector(options.skeletonSelector ?? '#kova-skeleton,[data-kova-skeleton]') ?? null;
  const canvas = doc.querySelector(options.canvasSelector ?? '#kova-canvas') ?? null;

  if (canvas) {
    canvas.setAttribute?.('data-kova-ready', 'true');
    if (canvas.style) {
      canvas.style.opacity = '1';
    }
  }
  if (!skeleton) {
    return false;
  }
  skeleton.setAttribute?.('aria-hidden', 'true');
  if (typeof skeleton.remove === 'function') {
    skeleton.remove();
  } else if (skeleton.style) {
    skeleton.style.display = 'none';
  }
  return true;
}

/**
 * Zero-waterfall three-way parallel boot entry for `kova ui build --target=web-drawn`.
 *
 * Launches `.wasm` streaming compilation, initial application data `fetch`, and
 * optional WebGPU pipeline prewarm concurrently at `T+0`, swaps the inline
 * skeleton seamlessly upon first frame, and returns a non-blocking lazy loader
 * for deferred extensions.
 *
 * @param {object} config
 */
export async function bootWebDrawn(config = {}) {
  const {
    wasmUrl,
    dataUrl = null,
    fetchInitialData = null,
    importObject = {},
    surfaceManager = null,
    prewarmGpu = null,
    onFirstFrame = null,
    document: doc = globalThis.document ?? null,
    fetch: fetchFn = globalThis.fetch,
    WebAssembly: wasmApi = globalThis.WebAssembly,
    warn,
    now = defaultNow,
    lazyOptions = {},
  } = config;

  if (!wasmUrl) {
    throw new TypeError('kova-ui-boot: config.wasmUrl is required');
  }

  const bootStartMs = now();
  const lazy = createLazyExtensionLoader({ fetch: fetchFn, now, ...lazyOptions });

  const wasmImportObject = surfaceManager?.wasmImportObject
    ? { ...importObject, ...surfaceManager.wasmImportObject }
    : importObject;

  // 1. Launch Wasm streaming download + compilation at T+0.
  const wasmPromise = instantiateWasmStreaming(wasmUrl, wasmImportObject, {
    fetch: fetchFn,
    WebAssembly: wasmApi,
    warn,
    now,
  });

  // 2. Launch initial business data fetch 100% in parallel at T+0.
  let dataSpan = null;
  const dataPromise = (async () => {
    if (typeof fetchInitialData === 'function') {
      const startMs = now();
      const payload = await fetchInitialData();
      dataSpan = { startMs, endMs: now() };
      return payload;
    }
    if (dataUrl && typeof fetchFn === 'function') {
      const startMs = now();
      const res = await fetchFn(dataUrl, { credentials: 'same-origin' });
      if (res && res.ok === false) {
        throw new Error(`kova-ui-boot: data fetch failed for ${dataUrl} (HTTP ${res.status})`);
      }
      const payload = typeof res.json === 'function' ? await res.json() : await res.text();
      dataSpan = { startMs, endMs: now() };
      return payload;
    }
    return null;
  })();

  // 3. Launch WebGPU device/pipeline prewarm 100% in parallel at T+0.
  const gpuPromise =
    typeof prewarmGpu === 'function'
      ? Promise.resolve()
          .then(() => prewarmGpu())
          .catch(() => null)
      : Promise.resolve(null);

  const [wasmRes, initialData, gpu] = await Promise.all([wasmPromise, dataPromise, gpuPromise]);

  const canvas = doc?.querySelector?.('#kova-canvas') ?? null;
  if (typeof onFirstFrame === 'function') {
    await onFirstFrame({
      instance: wasmRes.instance,
      module: wasmRes.module,
      initialData,
      gpu,
      canvas,
      lazy,
    });
  }

  const skeletonRemoved = mountSkeletonSwap(doc);
  const firstFrameMs = now() - bootStartMs;
  const wasmSpan = {
    startMs: wasmRes.timing.fetchStartMs,
    endMs: wasmRes.timing.fetchEndMs,
  };
  const parallelOverlapRatio = dataSpan ? computeParallelOverlapRatio(wasmSpan, dataSpan) : 1;

  return {
    instance: wasmRes.instance,
    module: wasmRes.module,
    initialData,
    gpu,
    lazy,
    metrics: {
      bootStartMs,
      firstFrameMs,
      usedStreaming: wasmRes.usedStreaming,
      fallbackReason: wasmRes.fallbackReason,
      wasmFetchStartMs: wasmRes.timing.fetchStartMs,
      wasmFetchEndMs: wasmRes.timing.fetchEndMs,
      wasmInstantiateEndMs: wasmRes.timing.instantiateEndMs,
      dataFetchStartMs: dataSpan?.startMs ?? null,
      dataFetchEndMs: dataSpan?.endMs ?? null,
      parallelOverlapRatio,
      skeletonRemoved,
      defaultFontRequests: 0,
    },
  };
}

function escapeHtmlText(value) {
  return String(value ?? '')
    .replaceAll('&', '&amp;')
    .replaceAll('<', '&lt;')
    .replaceAll('>', '&gt;');
}

function escapeHtmlAttr(value) {
  return String(value ?? '')
    .replaceAll('&', '&amp;')
    .replaceAll('"', '&quot;')
    .replaceAll("'", '&#39;')
    .replaceAll('<', '&lt;')
    .replaceAll('>', '&gt;');
}

function quoteJsInlineString(value) {
  return JSON.stringify(String(value ?? ''))
    .replaceAll('<', '\\u003c')
    .replaceAll('>', '\\u003e')
    .replaceAll('\u2028', '\\u2028')
    .replaceAll('\u2029', '\\u2029');
}

/**
 * Render the `< 8 KiB` zero-framework inline skeleton HTML shell for
 * `kova ui build --target=web-drawn`.
 *
 * @param {object} options
 * @returns {string}
 */
export function renderWebDrawnHtml(options = {}) {
  const rawWasmFile = String(options.wasmFile ?? './app.wasm');
  const rawRuntimeFile = String(options.runtimeFile ?? './kova-ui-boot.mjs');
  const rawDataUrl = options.dataUrl ? String(options.dataUrl) : '';
  const title = escapeHtmlText(options.title ?? 'Kova UI');
  const wasmHref = escapeHtmlAttr(rawWasmFile);
  const runtimeHref = escapeHtmlAttr(rawRuntimeFile);
  const runtimeJs = quoteJsInlineString(rawRuntimeFile);
  const wasmJs = quoteJsInlineString(rawWasmFile);
  const theme = options.theme === 'light' ? 'light' : 'dark';
  const bg = theme === 'light' ? '#f8fafc' : '#0b0d10';
  const barBg = theme === 'light' ? '#e2e8f0' : '#141920';
  const fg = theme === 'light' ? '#0f172a' : '#e2e8f0';

  const bootCfg = rawDataUrl
    ? `{wasmUrl:${wasmJs},dataUrl:${quoteJsInlineString(rawDataUrl)}}`
    : `{wasmUrl:${wasmJs}}`;

  return [
    '<!DOCTYPE html>',
    `<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>${title}</title>`,
    `<link rel="preload" as="fetch" type="application/wasm" href="${wasmHref}" crossorigin>`,
    `<link rel="modulepreload" href="${runtimeHref}">`,
    `<style>html,body{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:${bg};color:${fg};font-family:system-ui,-apple-system,sans-serif}#kova-canvas{display:block;width:100%;height:100%;opacity:0;transition:opacity 80ms linear}#kova-skeleton{position:fixed;inset:0;display:flex;flex-direction:column;background:${bg};z-index:1}#kova-skel-bar{height:40px;background:${barBg};border-bottom:1px solid rgba(128,128,128,.16)}#kova-skel-body{flex:1;padding:16px}</style>`,
    `</head><body><div id="kova-skeleton" data-kova-skeleton="true" role="status" aria-label="Loading"><div id="kova-skel-bar"></div><div id="kova-skel-body"></div></div><canvas id="kova-canvas" tabindex="0"></canvas>`,
    `<script type="module">import{bootWebDrawn}from${runtimeJs};bootWebDrawn(${bootCfg});</script>`,
    '</body></html>\n',
  ].join('');
}

/**
 * Build the recommended CDN HTTP headers manifest for immutable fingerprinted
 * `web-drawn` static bundles.
 *
 * @param {Array<{ file: string, contentType?: string, contentEncoding?: string, immutable?: boolean }>} artifacts
 */
export function buildCdnHeadersManifest(artifacts = []) {
  const rules = [];
  for (const item of artifacts) {
    const file = String(item.file ?? '');
    if (!file) continue;
    const isHtml = file.endsWith('.html');
    const isWasm = file.endsWith('.wasm');
    const isWasmBr = file.endsWith('.wasm.br');
    const isWasmGz = file.endsWith('.wasm.gz');
    const isJs = file.endsWith('.mjs') || file.endsWith('.js');
    const isWoff2 = file.endsWith('.woff2');

    const headers = {
      'Cache-Control':
        item.immutable === false || isHtml
          ? 'no-cache'
          : 'public, max-age=31536000, immutable',
    };
    if (item.contentType) {
      headers['Content-Type'] = item.contentType;
    } else if (isWasm || isWasmBr || isWasmGz) {
      headers['Content-Type'] = 'application/wasm';
    } else if (isJs) {
      headers['Content-Type'] = 'text/javascript; charset=utf-8';
    } else if (isHtml) {
      headers['Content-Type'] = 'text/html; charset=utf-8';
    } else if (isWoff2) {
      headers['Content-Type'] = 'font/woff2';
    }
    if (item.contentEncoding) {
      headers['Content-Encoding'] = item.contentEncoding;
    } else if (isWasmBr) {
      headers['Content-Encoding'] = 'br';
    } else if (isWasmGz) {
      headers['Content-Encoding'] = 'gzip';
    }
    if (isWasm || isWasmBr || isWasmGz) {
      headers['Cross-Origin-Resource-Policy'] = 'cross-origin';
    }
    rules.push({ path: `/${file.replace(/^\/+/, '')}`, headers });
  }
  return {
    schema: 'kova.ui.web_drawn.cdn_headers.v1',
    immutableCacheControl: 'public, max-age=31536000, immutable',
    wasmContentType: 'application/wasm',
    rules,
  };
}
