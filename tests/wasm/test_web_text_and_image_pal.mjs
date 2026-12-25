import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import {
  ComplexScriptPolicy,
  DETERMINISTIC_SUBSET_MAX_BYTES,
  FontConsistencyTier,
  FontLoadState,
  GlyphAtlasFormat,
  ImageDecodeState,
  PAL_CLUSTER_CELL_BYTES,
  PAL_GLYPH_UV_BYTES,
  PAL_IMAGE_META_BYTES,
  PAL_INLINE_BOX_SPEC_BYTES,
  PAL_LINE_METRICS_BYTES,
  PAL_RECT_BYTES,
  computeFontInstanceKey,
  createDualGlyphAtlas,
  createFontInstanceRegistry,
  createHostCanvasSurface,
  createWebImageBridge,
  createWebTextAndImagePal,
  segmentGraphemes,
  shapeParagraphHost,
} from '../../web/runtime/kova-ui-text-pal.mjs'
import {
  FONT_GRID_METRICS_BYTES,
  WEB_PAL_ERR_EXCEEDS_LIMIT,
  WEB_PAL_ERR_INVALID_ARG,
  WEB_PAL_ERR_OUT_OF_BOUNDS,
  WEB_PAL_ERR_STALE_HANDLE,
  WEB_PAL_OK,
  WEB_PAL_PENDING,
  createWasmMemoryBridge,
} from '../../web/runtime/kova-ui-wasm-mem.mjs'

function makeMockCanvasEnv({ withOffscreen = true, customAscent = null, customDescent = null } = {}) {
  let fillTextCalls = 0
  let measureTextCalls = 0

  function makeCtx() {
    let font = '14px system-ui'
    const parsePx = () => {
      const m = /(\d+(?:\.\d+)?)px/.exec(font)
      return m ? Number(m[1]) : 14
    }
    return {
      get font() {
        return font
      },
      set font(v) {
        font = String(v)
      },
      textBaseline: 'alphabetic',
      fillStyle: '#fff',
      clearRect() {},
      fillText() {
        fillTextCalls += 1
      },
      measureText(str) {
        measureTextCalls += 1
        const px = parsePx()
        let width = 0
        for (const seg of segmentGraphemes(String(str ?? ''))) {
          if (seg.firstCodePoint === 10 || seg.firstCodePoint === 13) continue
          if (seg.isEmoji) width += px * 1.25
          else if (seg.isWide) width += px * 1.0
          else if (seg.isComplex) width += px * 0.7
          else if (seg.firstCodePoint === 32) width += px * 0.35
          else width += px * 0.6
        }
        return {
          width,
          actualBoundingBoxAscent: customAscent !== null ? customAscent : px * 0.8,
          actualBoundingBoxDescent: customDescent !== null ? customDescent : px * 0.2,
        }
      },
      getImageData(_x, _y, w, h) {
        const data = new Uint8ClampedArray(w * h * 4)
        for (let i = 0; i < data.length; i += 4) {
          data[i] = 200
          data[i + 1] = 120
          data[i + 2] = 60
          data[i + 3] = 240
        }
        return { width: w, height: h, data }
      },
    }
  }

  class MockOffscreenCanvas {
    constructor(w, h) {
      this.width = w
      this.height = h
      this._ctx = makeCtx()
    }
    getContext(kind) {
      return kind === '2d' ? this._ctx : null
    }
  }

  const addedFonts = []
  const pendingFontResolvers = []

  class MockFontFace {
    constructor(family, source, descriptors) {
      this.family = family
      this.source = source
      this.descriptors = descriptors
      this.status = 'unloaded'
      this.byteLength = 18432 // 18 KiB < 32 KiB
    }
    load() {
      return new Promise((resolve, reject) => {
        pendingFontResolvers.push({ face: this, resolve, reject })
      })
    }
  }

  const env = {
    OffscreenCanvas: withOffscreen ? MockOffscreenCanvas : undefined,
    document: {
      createElement(tag) {
        assert.equal(tag, 'canvas')
        return {
          width: 0,
          height: 0,
          style: {},
          getContext(kind) {
            return kind === '2d' ? makeCtx() : null
          },
        }
      },
      fonts: {
        add(face) {
          addedFonts.push(face)
        },
      },
    },
    FontFace: MockFontFace,
    Blob: globalThis.Blob,
    get fillTextCalls() {
      return fillTextCalls
    },
    get measureTextCalls() {
      return measureTextCalls
    },
    addedFonts,
    pendingFontResolvers,
  }
  return env
}

test('OffscreenCanvas primary + hidden <canvas> fallback surface creation', () => {
  const offEnv = makeMockCanvasEnv({ withOffscreen: true })
  const s1 = createHostCanvasSurface(offEnv)
  assert.equal(s1.kind, 'offscreen')

  const domEnv = makeMockCanvasEnv({ withOffscreen: false })
  const s2 = createHostCanvasSurface(domEnv)
  assert.equal(s2.kind, 'hidden_canvas')
  assert.equal(s2.canvas.style.visibility, 'hidden')
})

test('Mixed CJK + Latin + ZWJ Emoji + NFD combining marks + InlineBoxSpec atomic chip CaretHit & selection alignment', () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const surface = createHostCanvasSurface(env)
  // "Hi中👨‍👩‍👧‍👦e\u0301!"
  // UTF-8 byte lengths: 'H'(1) 'i'(1) '中'(3) '👨‍👩‍👧‍👦'(25) 'e\u0301'(3) '!'(1)
  const text = 'Hi中👨‍👩‍👧‍👦e\u0301!'
  const enc = new TextEncoder()
  const chipByteOffset = enc.encode('Hi中').length // right after '中', before ZWJ family emoji

  const shaped = shapeParagraphHost({
    text,
    boxes: [{ byte_offset: chipByteOffset, width: 28, ascent: 14, descent: 4 }],
    maxWidth: 400,
    sizePx: 16,
    strut: { enabled: true, minAscent: 14, minDescent: 4 },
    surface,
    complexPolicy: ComplexScriptPolicy.HostNativeDylibFallback,
  })

  // Fast path only: zero complex-script slow path invocations for ASCII+CJK+Emoji+NFD
  assert.equal(shaped.complexSlowPathCalls, 0)
  assert.equal(shaped.lines.length, 1)
  // Clusters: 'H', 'i', '中', [InlineBox], '👨‍👩‍👧‍👦', 'e\u0301', '!' -> 7 cells
  assert.equal(shaped.cells.length, 7)

  // Verify inline box atomic chip coordinates
  assert.equal(shaped.boxRects.length, 1)
  const chipCell = shaped.cells[3]
  assert.equal(chipCell.utf16_start, chipCell.utf16_end) // zero-width UTF-16 anchor
  assert.equal(chipCell.utf16_start, 3)
  assert.equal(shaped.boxRects[0].x, chipCell.leading_x)
  assert.equal(shaped.boxRects[0].w, 28)

  // Verify ZWJ compound emoji '👨‍👩‍👧‍👦' is a single indivisible cluster cell (UTF-16 len = 11)
  const emojiCell = shaped.cells[4]
  assert.equal(emojiCell.utf16_start, 3)
  assert.equal(emojiCell.utf16_end, 14)

  // Verify NFD 'e\u0301' is a single indivisible cluster cell (UTF-16 len = 2)
  const nfdCell = shaped.cells[5]
  assert.equal(nfdCell.utf16_start, 14)
  assert.equal(nfdCell.utf16_end, 16)

  // Hit-testing inside the left vs right half of ZWJ Emoji snaps cleanly to cluster boundaries (never mid-ZWJ!)
  const emojiLeftHit = shaped.hitTest(emojiCell.leading_x + 1, 8)
  assert.equal(emojiLeftHit.utf16_offset, 3)
  const emojiRightHit = shaped.hitTest(emojiCell.trailing_x - 1, 8)
  assert.equal(emojiRightHit.utf16_offset, 14)

  // Hit-testing inside NFD 'e\u0301' snaps cleanly to 14 or 16 (never 15!)
  const nfdRightHit = shaped.hitTest(nfdCell.trailing_x - 0.5, 8)
  assert.equal(nfdRightHit.utf16_offset, 16)

  // Selection rects across ZWJ Emoji + NFD span [3, 16) align exactly with [emojiCell.leading_x, nfdCell.trailing_x]
  const sel = shaped.selectionRects(3, 16)
  assert.equal(sel.length, 1)
  assert.ok(Math.abs(sel[0].x - emojiCell.leading_x) < 0.01)
  assert.ok(Math.abs(sel[0].x + sel[0].w - nfdCell.trailing_x) < 0.01)

  // CaretMetrics for mid-cluster offset snaps to cluster edge
  const cm = shaped.caretMetrics(14, false)
  assert.ok(Math.abs(cm.rect.x - nfdCell.leading_x) < 0.01)

  // Complex script (Arabic + Thai) routes via ComplexScriptPolicy.HostNativeDylibFallback
  let hookCalls = 0
  const complexShaped = shapeParagraphHost({
    text: 'Hello مرحبا ไทย',
    maxWidth: 400,
    sizePx: 16,
    surface,
    complexPolicy: ComplexScriptPolicy.HostNativeDylibFallback,
    onComplexSpan: (txt, _css, px) => {
      hookCalls += 1
      return { width: txt.length * px * 0.65, ascent: px * 0.8, descent: px * 0.2 }
    },
  })
  assert.ok(complexShaped.complexSlowPathCalls > 0)
  assert.equal(hookCalls, complexShaped.complexSlowPathCalls)
})

test('Dual-tier font consistency: HostSystemFont (0 KB + StrutMetrics floor) vs DeterministicSubsetFont (non-blocking paint -> FontInstance.reconfigure)', async () => {
  // Simulate an OS font reporting tiny ascent/descent (4px / 1px) so StrutMetrics floor must protect against clipping
  const env = makeMockCanvasEnv({ withOffscreen: true, customAscent: 4, customDescent: 1 })
  const registry = createFontInstanceRegistry({ env })

  // 1. Default HostSystemFont tier: 0 bytes downloaded + StrutMetrics floor enforced
  const hostInst = registry.createInstance({
    tier: FontConsistencyTier.HostSystemFont,
    sizePt: 16,
    strut: { enabled: true, minAscent: 13.5, minDescent: 4.5 },
  })
  assert.equal(hostInst.loadState, FontLoadState.Ready)
  assert.equal(registry.getDownloadedFontBytes(), 0)
  const hostPara = registry.shapeForInstance(hostInst.id, '跨平台行高对齐 Test')
  assert.equal(hostPara.lines[0].ascent, 13.5)
  assert.equal(hostPara.lines[0].descent, 4.5)
  assert.equal(hostPara.boundsH, 18)
  assert.equal(registry.getDownloadedFontBytes(), 0)

  // 2. DeterministicSubsetFont tier: non-blocking first paint with HostSystemFont while pending,
  // then auto FontInstance.reconfigure upon async FontFace load completion
  const codeInst = registry.createInstance({
    tier: FontConsistencyTier.DeterministicSubsetFont,
    monospace: true,
    sizePt: 14,
  })
  const reflowEvents = []
  registry.onReflow(codeInst.id, (inv) => reflowEvents.push(inv))

  const ticketRec = registry.streamSubsetFont(
    'KovaMonoSubset',
    '/fonts/mono-ascii-subset.woff2',
    0,
    codeInst.id,
  )
  assert.equal(registry.pollStreamTicket(ticketRec.ticket), WEB_PAL_PENDING)
  assert.equal(codeInst.loadState, FontLoadState.Pending)

  // First paint does NOT block: renders immediately with HostSystemFont while FontFace is still pending
  const firstPaint = registry.shapeForInstance(codeInst.id, 'const x = 42;')
  assert.equal(firstPaint.lines.length, 1)
  assert.equal(codeInst.reflowCount, 0)
  assert.equal(codeInst.instanceGeneration, 1)

  // Complete async FontFace load
  assert.equal(env.pendingFontResolvers.length, 1)
  const pending = env.pendingFontResolvers.shift()
  pending.face.status = 'loaded'
  pending.resolve(pending.face)
  await ticketRec.promise

  assert.equal(registry.pollStreamTicket(ticketRec.ticket), WEB_PAL_OK)
  assert.equal(codeInst.loadState, FontLoadState.Ready)
  assert.equal(codeInst.activeFamily, 'KovaMonoSubset')
  assert.equal(codeInst.instanceGeneration, 2)
  assert.equal(codeInst.reflowCount, 1)
  assert.equal(reflowEvents.length, 1)
  assert.equal(env.addedFonts.length, 1)
  assert.ok(registry.getDownloadedFontBytes() > 0 && registry.getDownloadedFontBytes() <= DETERMINISTIC_SUBSET_MAX_BYTES)

  // 3. Oversized (> 32 KiB) tag_id=0 deterministic subset fails closed with WEB_PAL_ERR_EXCEEDS_LIMIT
  const bigRec = registry.streamSubsetFont('TooBigMono', '/fonts/huge.woff2', 0, null)
  const bigPending = env.pendingFontResolvers.shift()
  bigPending.face.byteLength = DETERMINISTIC_SUBSET_MAX_BYTES + 1
  bigPending.resolve(bigPending.face)
  await bigRec.promise
  assert.equal(registry.pollStreamTicket(bigRec.ticket), WEB_PAL_ERR_EXCEEDS_LIMIT)
})

test('Instance-scoped FontInstance.reconfigure (14pt -> 16pt and async .woff2): ONLY target reflows, sibling cache untouched', async () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const atlas = createDualGlyphAtlas({ env, width: 256, height: 256 })
  const registry = createFontInstanceRegistry({ env, atlas })

  const target = registry.createInstance({ primaryFamily: 'Inter', sizePt: 14 })
  const sibling = registry.createInstance({ primaryFamily: 'Inter', sizePt: 14, policyGeneration: 99 })

  // Warm paragraph cache & glyph atlas for both target and sibling
  assert.equal(registry.shapeForInstance(target.id, 'Editor line 1').cacheHit, false)
  assert.equal(registry.shapeForInstance(target.id, 'Editor line 1').cacheHit, true)
  assert.equal(registry.shapeForInstance(sibling.id, 'Sidebar label').cacheHit, false)
  assert.equal(registry.shapeForInstance(sibling.id, 'Sidebar label').cacheHit, true)

  atlas.rasterizeAndPack(target.cacheKey, 'A', '14px Inter', 14, 1)
  atlas.rasterizeAndPack(sibling.cacheKey, 'A', '14px Inter', 14, 1)
  assert.equal(atlas.rasterizeAndPack(sibling.cacheKey, 'A', '14px Inter', 14, 1).cacheHit, true)

  // Dynamic font size switch 14pt -> 16pt on target ONLY
  const inv = registry.reconfigure(target.id, { sizePt: 16 })
  assert.equal(inv.instanceId, target.id)
  assert.notEqual(inv.previousKey, inv.newKey)
  assert.equal(inv.newInstanceGeneration, 2)
  assert.equal(inv.evictedAtlasEntries, 1)

  // Target must miss and re-shape; sibling MUST hit its untouched paragraph cache & atlas!
  assert.equal(target.reflowCount, 1)
  assert.equal(sibling.reflowCount, 0)
  assert.equal(sibling.instanceGeneration, 1)
  assert.equal(registry.shapeForInstance(target.id, 'Editor line 1').cacheHit, false)
  assert.equal(registry.shapeForInstance(sibling.id, 'Sidebar label').cacheHit, true)
  assert.equal(atlas.rasterizeAndPack(sibling.cacheKey, 'A', '14px Inter', 14, 1).cacheHit, true)

  // Async .woff2 load on target ONLY also leaves sibling untouched
  const rec = registry.streamSubsetFont('JetBrainsSubset', '/fonts/jb.woff2', 0, target.id)
  const pending = env.pendingFontResolvers.shift()
  pending.resolve(pending.face)
  await rec.promise

  assert.equal(target.reflowCount, 2)
  assert.equal(target.instanceGeneration, 3)
  assert.equal(sibling.reflowCount, 0)
  assert.equal(sibling.instanceGeneration, 1)
  assert.equal(registry.shapeForInstance(sibling.id, 'Sidebar label').cacheHit, true)
})

test('Dual LRU Glyph Atlas (R8 grayscale vs RGBA8 color Emoji) caching & eviction avoids per-frame fillText', () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const atlas = createDualGlyphAtlas({ env, width: 128, height: 128, maxEntriesPerFormat: 3 })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 14 })

  // Latin + CJK -> R8 grayscale; ZWJ Emoji -> RGBA8 color Emoji
  const g1 = atlas.rasterizeAndPack(fk, 'A', '14px system-ui', 14, 1)
  const g2 = atlas.rasterizeAndPack(fk, '汉', '14px system-ui', 14, 1)
  const e1 = atlas.rasterizeAndPack(fk, '👨‍👩‍👧‍👦', '14px system-ui', 14, 1)
  const e2 = atlas.rasterizeAndPack(fk, '🚀', '14px system-ui', 14, 1)

  assert.equal(g1.format, GlyphAtlasFormat.R8)
  assert.equal(g2.format, GlyphAtlasFormat.R8)
  assert.equal(e1.format, GlyphAtlasFormat.Rgba8)
  assert.equal(e2.format, GlyphAtlasFormat.Rgba8)
  assert.equal(g1.cacheHit, false)
  assert.equal(e1.cacheHit, false)

  const fillsAfterWarmup = env.fillTextCalls
  // Re-querying cached clusters across multiple frames performs ZERO fillText calls
  for (let frame = 0; frame < 5; frame++) {
    assert.equal(atlas.rasterizeAndPack(fk, 'A', '14px system-ui', 14, 1).cacheHit, true)
    assert.equal(atlas.rasterizeAndPack(fk, '👨‍👩‍👧‍👦', '14px system-ui', 14, 1).cacheHit, true)
  }
  assert.equal(env.fillTextCalls, fillsAfterWarmup)

  // Trigger LRU eviction on R8 plane (maxEntriesPerFormat = 3; 'A' was recently touched so '汉' evicts first)
  atlas.rasterizeAndPack(fk, 'B', '14px system-ui', 14, 1)
  atlas.rasterizeAndPack(fk, 'C', '14px system-ui', 14, 1)
  const st = atlas.stats()
  assert.equal(st.r8.entries, 3)
  assert.ok(st.r8.evictions >= 1)
  assert.equal(st.rgba8.entries, 2)
  assert.equal(st.rgba8.evictions, 0)
})

test('fetch + createImageBitmap async decode bridge (PNG/JPEG/WebP/AVIF, zero bulk RGBA copy into Wasm linear memory)', async () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 8 })
  const closedBitmaps = []
  const decodeResolvers = []

  const env = {
    ...makeMockCanvasEnv({ withOffscreen: true }),
    fetch: async (url) => ({
      ok: true,
      blob: async () => ({ url, type: url.endsWith('.webp') ? 'image/webp' : 'image/png' }),
    }),
    createImageBitmap: (blob) =>
      new Promise((resolve) => {
        decodeResolvers.push({ blob, resolve })
      }),
  }

  const pal = createWebTextAndImagePal(() => memory, { env })

  // 1. PNG via URL (is_url = 1)
  const pngUrl = pal.mem.writeUtf8(64, 128, 'https://cdn.example.test/hero.png')
  const tPng = pal.imports.web_pal_image_decode_async(64, pngUrl.written, 1)
  assert.ok(tPng > 0)
  assert.equal(pal.imports.web_pal_image_poll(tPng, 512, 16), WEB_PAL_PENDING)

  // 2. JPEG via raw bytes (is_url = 0)
  const jpegHeader = new Uint8Array([0xff, 0xd8, 0xff, 0xe0, 0, 16, 0x4a, 0x46, 0x49, 0x46, 0, 1])
  pal.mem.writeBytes(256, jpegHeader, 32)
  const tJpeg = pal.imports.web_pal_image_decode_async(256, jpegHeader.length, 0)

  // 3. WebP via URL (is_url = 1)
  const webpUrl = pal.mem.writeUtf8(320, 128, 'https://cdn.example.test/sprite.webp')
  const tWebp = pal.imports.web_pal_image_decode_async(320, webpUrl.written, 1)

  // 4. AVIF via raw bytes (is_url = 0)
  const avifHeader = new Uint8Array([0, 0, 0, 28, 0x66, 0x74, 0x79, 0x70, 0x61, 0x76, 0x69, 0x66])
  pal.mem.writeBytes(460, avifHeader, 32)
  const tAvif = pal.imports.web_pal_image_decode_async(460, avifHeader.length, 0)

  // Let microtasks queue fetch -> blob -> createImageBitmap
  await new Promise((r) => setTimeout(r, 0))
  assert.equal(decodeResolvers.length, 4)

  const dimsByMime = {
    'image/png': [640, 480],
    'image/jpeg': [320, 240],
    'image/webp': [128, 128],
    'image/avif': [1920, 1080],
  }
  const dims = [
    dimsByMime['image/png'],
    dimsByMime['image/jpeg'],
    dimsByMime['image/webp'],
    dimsByMime['image/avif'],
  ]
  for (const item of decodeResolvers) {
    const [w, h] = dimsByMime[item.blob.type]
    item.resolve({
      width: w,
      height: h,
      close() {
        closedBitmaps.push([w, h])
      },
    })
  }
  await Promise.all([
    pal.images.getTicketPromise(tPng),
    pal.images.getTicketPromise(tJpeg),
    pal.images.getTicketPromise(tWebp),
    pal.images.getTicketPromise(tAvif),
  ])

  const tickets = [tPng, tJpeg, tWebp, tAvif]
  const imageIds = []
  for (let i = 0; i < tickets.length; i++) {
    const metaPtr = 1024 + i * 32
    assert.equal(pal.imports.web_pal_image_poll(tickets[i], metaPtr, 16), WEB_PAL_OK)
    const dv = new DataView(memory.buffer, metaPtr, 16)
    assert.equal(dv.getUint32(0, true), dims[i][0])
    assert.equal(dv.getUint32(4, true), dims[i][1])
    const imgId = dv.getUint32(8, true)
    const gen = dv.getUint32(12, true)
    assert.ok(imgId > 0)
    assert.ok(gen > 0)
    imageIds.push(imgId)
    const handle = pal.images.getHandle(imgId)
    assert.equal(handle.width, dims[i][0])
    assert.equal(handle.height, dims[i][1])
  }

  // Zero bulk RGBA pixel bytes copied into Wasm linear memory
  assert.equal(pal.images.rgbaLinearMemoryCopyBytes, 0)
  assert.equal(pal.images.activeHandleCount, 4)

  // Destroy image handle -> calls ImageBitmap.close() and stale polls fail closed
  assert.equal(pal.imports.web_pal_image_destroy(imageIds[0]), WEB_PAL_OK)
  assert.equal(closedBitmaps.length, 1)
  assert.equal(pal.images.getHandle(imageIds[0]), null)
  assert.equal(pal.imports.web_pal_image_poll(tPng, 1024, PAL_IMAGE_META_BYTES), WEB_PAL_ERR_STALE_HANDLE)
  assert.equal(pal.imports.web_pal_image_destroy(imageIds[0]), WEB_PAL_ERR_STALE_HANDLE)
})

test('memory.grow safety across 8 consecutive grows + kova_pal_shape_paragraph / kova_pal_measure_canvas_text + zero C decoder audit', () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 16 })
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const pal = createWebTextAndImagePal(() => memory, { env })

  for (let round = 1; round <= 8; round++) {
    const prevBuf = memory.buffer
    const oldPages = memory.grow(1)
    assert.equal(prevBuf.byteLength, 0) // confirmed detached

    const base = oldPages * 65536
    const famPtr = base + 64
    const metricsPtr = base + 128
    const utf8Ptr = base + 256
    const endsPtr = base + 512
    const advPtr = base + 640
    const cellsPtr = base + 1024
    const uvPtr = base + 2048
    const outWPtr = base + 2100
    const outAscPtr = base + 2104
    const outDescPtr = base + 2108
    const spansPtr = base + 2200
    const boxesPtr = base + 2300
    const linesPtr = base + 2400
    const paraCellsPtr = base + 2800
    const paraBoxesPtr = base + 3600
    const outShapedPtr = base + 3800

    const fam = pal.mem.writeUtf8(famPtr, 64, 'PingFang SC')
    const fk = BigInt(1000 + round)
    assert.equal(
      pal.imports.web_pal_font_query_grid_metrics(fk, famPtr, fam.written, 15, 2, 400, metricsPtr, FONT_GRID_METRICS_BYTES),
      WEB_PAL_OK,
    )

    const sample = 'A汉🚀'
    const txt = pal.mem.writeUtf8(utf8Ptr, 64, sample)
    const ends = new Uint32Array([1, 4, 8])
    const dvEnds = new DataView(memory.buffer, endsPtr, 12)
    for (let i = 0; i < 3; i++) dvEnds.setUint32(i * 4, ends[i], true)
    assert.equal(pal.imports.web_pal_font_measure_clusters(fk, utf8Ptr, txt.written, endsPtr, 3, advPtr, 3), 3)
    const advs = pal.mem.readF32ArrayCopy(advPtr, 3)
    assert.equal(advs.ok, true)
    assert.ok(advs.values[0] > 0 && advs.values[1] > advs.values[0] && advs.values[2] > advs.values[0])

    assert.equal(pal.imports.web_pal_font_shape_complex_span(fk, utf8Ptr, txt.written, 0, cellsPtr, 8), 3)
    assert.equal(
      pal.imports.web_pal_font_raster_glyph_atlas(1n, fk, utf8Ptr, txt.written, 15, 2, uvPtr, PAL_GLYPH_UV_BYTES),
      WEB_PAL_OK,
    )

    assert.equal(
      pal.kova_pal_measure_canvas_text(utf8Ptr, txt.written, famPtr, fam.written, 15, 0, outWPtr, outAscPtr, outDescPtr),
      true,
    )

    // Write 1 span (24B) + 1 inline box (16B) and invoke kova_pal_shape_paragraph
    const sv = new DataView(memory.buffer, spansPtr, 24)
    sv.setUint32(0, 0, true)
    sv.setUint32(4, txt.written, true)
    sv.setUint32(8, 0, true)
    sv.setFloat32(12, 15, true)
    sv.setUint32(16, 400, true)
    sv.setUint32(20, 0, true)

    const bv = new DataView(memory.buffer, boxesPtr, PAL_INLINE_BOX_SPEC_BYTES)
    bv.setUint32(0, 1, true)
    bv.setFloat32(4, 20, true)
    bv.setFloat32(8, 12, true)
    bv.setFloat32(12, 3, true)

    const okPara = pal.kova_pal_shape_paragraph(
      utf8Ptr,
      txt.written,
      spansPtr,
      1,
      boxesPtr,
      1,
      300,
      0,
      outShapedPtr,
      { linesPtr, cellsPtr: paraCellsPtr, boxesPtr: paraBoxesPtr },
    )
    assert.equal(okPara, true)
    const ov = new DataView(memory.buffer, outShapedPtr, 40)
    assert.equal(ov.getUint32(8, true), 1) // 1 line
    assert.equal(ov.getUint32(12, true), 4) // 3 clusters + 1 inline box
    assert.equal(ov.getUint32(16, true), 1) // 1 box rect
    const lv = new DataView(memory.buffer, linesPtr, PAL_LINE_METRICS_BYTES)
    assert.ok(lv.getFloat32(20, true) > 20)
    const cv = new DataView(memory.buffer, paraCellsPtr, 4 * PAL_CLUSTER_CELL_BYTES)
    assert.equal(cv.getUint32(PAL_CLUSTER_CELL_BYTES, true), cv.getUint32(PAL_CLUSTER_CELL_BYTES + 4, true))
    const rv = new DataView(memory.buffer, paraBoxesPtr, PAL_RECT_BYTES)
    assert.equal(rv.getFloat32(8, true), 20)
  }

  // Symbol audit: zero third-party C font/image decoder libraries
  const srcFiles = [
    'web/runtime/kova-ui-text-pal.src.mjs',
    'web/runtime/kova-ui-text-pal.mjs',
    'x/infra/text/web_text_pal.kova',
  ]
  const forbidden = /\b(libpng|libwebp|libjpeg|freetype|harfbuzz|canvaskit|icu4c)\b/i
  for (const rel of srcFiles) {
    const body = readFileSync(rel, 'utf-8')
    // Strip single-line comments before scanning so doc notes don't false-positive
    const codeOnly = body.replace(/\/\*[\s\S]*?\*\//g, '').replace(/\/\/[^\n]*/g, '')
    assert.equal(forbidden.test(codeOnly), false, `forbidden C decoder reference found in ${rel}`)
  }
})

test('kova_pal_shape_paragraph bounds output capacities, rejects negative counts, and validates all slices before writing', () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 })
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const pal = createWebTextAndImagePal(() => memory, { env })

  const utf8Ptr = 64
  const spansPtr = 128
  const boxesPtr = 256
  const linesPtr = 512
  const cellsPtr = 1024
  const boxesOutPtr = 2048
  const outShapedPtr = 3072

  const txt = pal.mem.writeUtf8(utf8Ptr, 64, 'A汉🚀')
  const sv = new DataView(memory.buffer, spansPtr, 24)
  sv.setUint32(0, 0, true)
  sv.setUint32(4, txt.written, true)
  sv.setUint32(8, 0, true)
  sv.setFloat32(12, 15, true)
  sv.setUint32(16, 400, true)
  sv.setUint32(20, 0, true)

  const bv = new DataView(memory.buffer, boxesPtr, PAL_INLINE_BOX_SPEC_BYTES)
  bv.setUint32(0, 1, true)
  bv.setFloat32(4, 20, true)
  bv.setFloat32(8, 12, true)
  bv.setFloat32(12, 3, true)

  // Negative spanCount or boxCount fails immediately
  assert.equal(
    pal.kova_pal_shape_paragraph(utf8Ptr, txt.written, spansPtr, -1, boxesPtr, 1, 300, 0, outShapedPtr, {
      linesPtr,
      linesCap: 4,
      cellsPtr,
      cellsCap: 8,
      boxesPtr: boxesOutPtr,
      boxesCap: 2,
    }),
    false,
  )
  assert.equal(
    pal.kova_pal_shape_paragraph(utf8Ptr, txt.written, spansPtr, 1, boxesPtr, -1, 300, 0, outShapedPtr, {
      linesPtr,
      linesCap: 4,
      cellsPtr,
      cellsCap: 8,
      boxesPtr: boxesOutPtr,
      boxesCap: 2,
    }),
    false,
  )

  // Fill output regions with sentinel bytes to verify zero partial writes on validation failure
  const u8 = new Uint8Array(memory.buffer)
  const fillSentinels = () => {
    u8.fill(0xa5, linesPtr, linesPtr + PAL_LINE_METRICS_BYTES * 2)
    u8.fill(0xb6, cellsPtr, cellsPtr + PAL_CLUSTER_CELL_BYTES * 4)
    u8.fill(0xc7, boxesOutPtr, boxesOutPtr + PAL_RECT_BYTES * 2)
    u8.fill(0xd8, outShapedPtr, outShapedPtr + 40)
  }
  const assertSentinelsIntact = () => {
    assert.equal(u8[linesPtr], 0xa5)
    assert.equal(u8[cellsPtr], 0xb6)
    assert.equal(u8[boxesOutPtr], 0xc7)
    assert.equal(u8[outShapedPtr], 0xd8)
  }

  // Insufficient linesCap / cellsCap / boxesCap or non-integer cap fails without partial writes
  for (const badBufs of [
    { linesPtr, linesCap: 0, cellsPtr, cellsCap: 8, boxesPtr: boxesOutPtr, boxesCap: 2 },
    { linesPtr, linesCap: 2, cellsPtr, cellsCap: 3, boxesPtr: boxesOutPtr, boxesCap: 2 },
    { linesPtr, linesCap: 2, cellsPtr, cellsCap: 8, boxesPtr: boxesOutPtr, boxesCap: 0 },
    { linesPtr, linesCap: 1.5, cellsPtr, cellsCap: 8, boxesPtr: boxesOutPtr, boxesCap: 2 },
    { linesPtr, linesCap: -1, cellsPtr, cellsCap: 8, boxesPtr: boxesOutPtr, boxesCap: 2 },
  ]) {
    fillSentinels()
    assert.equal(
      pal.kova_pal_shape_paragraph(utf8Ptr, txt.written, spansPtr, 1, boxesPtr, 1, 300, 0, outShapedPtr, badBufs),
      false,
    )
    assertSentinelsIntact()
  }

  // Out-of-bounds outShapedPtr fails BEFORE writing lines/cells/boxes
  fillSentinels()
  assert.equal(
    pal.kova_pal_shape_paragraph(
      utf8Ptr,
      txt.written,
      spansPtr,
      1,
      boxesPtr,
      1,
      300,
      0,
      memory.buffer.byteLength - 16,
      { linesPtr, linesCap: 2, cellsPtr, cellsCap: 8, boxesPtr: boxesOutPtr, boxesCap: 2 },
    ),
    false,
  )
  assertSentinelsIntact()

  // Out-of-bounds boxesOutPtr fails BEFORE writing lines or cells
  fillSentinels()
  assert.equal(
    pal.kova_pal_shape_paragraph(utf8Ptr, txt.written, spansPtr, 1, boxesPtr, 1, 300, 0, outShapedPtr, {
      linesPtr,
      linesCap: 2,
      cellsPtr,
      cellsCap: 8,
      boxesPtr: memory.buffer.byteLength - 4,
      boxesCap: 1,
    }),
    false,
  )
  assertSentinelsIntact()

  // Exact sufficient capacities succeed with unchanged layout
  assert.equal(
    pal.kova_pal_shape_paragraph(utf8Ptr, txt.written, spansPtr, 1, boxesPtr, 1, 300, 0, outShapedPtr, {
      linesPtr,
      linesCap: 1,
      cellsPtr,
      cellsCap: 4,
      boxesPtr: boxesOutPtr,
      boxesCap: 1,
    }),
    true,
  )
  const ov = new DataView(memory.buffer, outShapedPtr, 40)
  assert.equal(ov.getUint32(8, true), 1)
  assert.equal(ov.getUint32(12, true), 4)
  assert.equal(ov.getUint32(16, true), 1)
})

test('Glyph atlas page recycle clears all stale LRU entries and prevents stale page hits', () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  // Small 40x40 atlas page so a handful of glyphs force a page recycle
  const atlas = createDualGlyphAtlas({ env, width: 40, height: 40, gutterPx: 1, maxEntriesPerFormat: 64 })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })

  const page1Glyphs = []
  let recycledGlyph = null
  for (let i = 0; i < 20; i++) {
    const ch = String.fromCharCode(65 + i)
    const packed = atlas.rasterizeAndPack(fk, ch, '16px system-ui', 16, 1)
    if (packed.atlasPage === 1) {
      page1Glyphs.push(ch)
    } else {
      recycledGlyph = { ch, packed }
      break
    }
  }
  assert.ok(page1Glyphs.length >= 2, 'expected at least 2 glyphs packed on page 1 before recycle')
  assert.ok(recycledGlyph !== null, 'expected atlas page recycle to occur')
  assert.equal(recycledGlyph.packed.atlasPage, 2)
  assert.equal(atlas.stats().r8.pageGeneration, 2)
  assert.equal(atlas.stats().r8.entries, 1)
  assert.equal(atlas.stats().r8.evictions, page1Glyphs.length)

  // Even the most recently added page-1 glyph must NOT return as a cache hit on page 2
  const lastPage1Glyph = page1Glyphs[page1Glyphs.length - 1]
  const recheck = atlas.rasterizeAndPack(fk, lastPage1Glyph, '16px system-ui', 16, 1)
  assert.equal(recheck.cacheHit, false)
  assert.equal(recheck.atlasPage, 2)
})

test('Oversized glyph grows scratch canvas before fillText & GPU copy and restores 2D context state', () => {
  let fillSnapshot = null
  let gpuCopySnapshot = null

  class ResettingMockOffscreenCanvas {
    constructor(w, h) {
      this._w = w
      this._h = h
      this._ctx = {
        font: '10px sans-serif',
        textBaseline: 'top',
        fillStyle: '#000000',
        clearRect() {},
        measureText(str) {
          const m = /(\d+(?:\.\d+)?)px/.exec(this.font)
          const px = m ? Number(m[1]) : 14
          return {
            width: Math.max(1, String(str).length) * px * 1.1,
            actualBoundingBoxAscent: px * 0.85,
            actualBoundingBoxDescent: px * 0.25,
          }
        },
        fillText: () => {
          fillSnapshot = {
            canvasW: this._w,
            canvasH: this._h,
            font: this._ctx.font,
            textBaseline: this._ctx.textBaseline,
            fillStyle: this._ctx.fillStyle,
          }
        },
      }
    }
    get width() {
      return this._w
    }
    set width(v) {
      this._w = v
      // Mirror real Canvas2D behavior: resizing resets 2D context state
      this._ctx.font = '10px sans-serif'
      this._ctx.textBaseline = 'top'
      this._ctx.fillStyle = '#000000'
    }
    get height() {
      return this._h
    }
    set height(v) {
      this._h = v
      this._ctx.font = '10px sans-serif'
      this._ctx.textBaseline = 'top'
      this._ctx.fillStyle = '#000000'
    }
    getContext(kind) {
      return kind === '2d' ? this._ctx : null
    }
  }

  const surface = createHostCanvasSurface({ OffscreenCanvas: ResettingMockOffscreenCanvas }, 32, 32)
  const gpuQueue = {
    copyExternalImageToTexture(src, _dst, size) {
      gpuCopySnapshot = {
        sourceW: src.source.width,
        sourceH: src.source.height,
        copyW: size.width,
        copyH: size.height,
      }
    },
  }
  const atlas = createDualGlyphAtlas({
    width: 512,
    height: 512,
    surface,
    gpuQueue,
    gpuTextures: { [GlyphAtlasFormat.R8]: { id: 'r8-tex' }, [GlyphAtlasFormat.Rgba8]: { id: 'rgba8-tex' } },
  })
  const fk = computeFontInstanceKey({ primaryFamily: 'Inter', sizePx: 140 })
  const packed = atlas.rasterizeAndPack(fk, 'W', '140px Inter', 140, 1.5)

  assert.ok(packed.w > 128 && packed.h > 128)
  assert.ok(fillSnapshot !== null)
  assert.ok(fillSnapshot.canvasW >= packed.w && fillSnapshot.canvasH >= packed.h)
  assert.equal(fillSnapshot.font, '140px Inter')
  assert.equal(fillSnapshot.textBaseline, 'alphabetic')
  assert.equal(fillSnapshot.fillStyle, '#ffffff')

  assert.ok(gpuCopySnapshot !== null)
  assert.ok(gpuCopySnapshot.sourceW >= gpuCopySnapshot.copyW)
  assert.ok(gpuCopySnapshot.sourceH >= gpuCopySnapshot.copyH)
})

test('FontInstanceRegistry bounds paragraphCache (LRU) and streamTickets while preserving pending tickets', async () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const registry = createFontInstanceRegistry({
    env,
    maxParagraphCacheEntries: 2,
    maxStreamTickets: 2,
  })
  const inst = registry.createInstance({ primaryFamily: 'Inter', sizePt: 14 })

  // paragraphCache LRU cap = 2
  assert.equal(registry.shapeForInstance(inst.id, 'p1').cacheHit, false)
  assert.equal(registry.shapeForInstance(inst.id, 'p2').cacheHit, false)
  assert.equal(inst.paragraphCache.size, 2)
  // Promote p1 to MRU so p2 is evicted next
  assert.equal(registry.shapeForInstance(inst.id, 'p1').cacheHit, true)
  assert.equal(registry.shapeForInstance(inst.id, 'p3').cacheHit, false)
  assert.equal(inst.paragraphCache.size, 2)
  assert.equal(registry.shapeForInstance(inst.id, 'p1').cacheHit, true)
  assert.equal(registry.shapeForInstance(inst.id, 'p2').cacheHit, false)
  assert.equal(inst.paragraphCache.size, 2)

  // streamTickets cap = 2, but pending tickets are never evicted
  const t1 = registry.streamSubsetFont('Font1', '/fonts/f1.woff2', 0, null)
  const t2 = registry.streamSubsetFont('Font2', '/fonts/f2.woff2', 0, null)
  const t3 = registry.streamSubsetFont('Font3', '/fonts/f3.woff2', 0, null)
  assert.equal(registry.streamTicketCount, 3)
  assert.equal(registry.pollStreamTicket(t1.ticket), WEB_PAL_PENDING)
  assert.equal(registry.pollStreamTicket(t2.ticket), WEB_PAL_PENDING)
  assert.equal(registry.pollStreamTicket(t3.ticket), WEB_PAL_PENDING)

  // Settle t1 -> t1 stays pollable until evicted; t2 and t3 remain pending
  const p1 = env.pendingFontResolvers.shift()
  p1.resolve(p1.face)
  await t1.promise
  assert.equal(registry.pollStreamTicket(t1.ticket), WEB_PAL_OK)

  // Starting t4 evicts settled t1 while preserving pending t2 and t3
  const t4 = registry.streamSubsetFont('Font4', '/fonts/f4.woff2', 0, null)
  assert.equal(registry.pollStreamTicket(t1.ticket), WEB_PAL_ERR_STALE_HANDLE)
  assert.equal(registry.pollStreamTicket(t2.ticket), WEB_PAL_PENDING)
  assert.equal(registry.pollStreamTicket(t3.ticket), WEB_PAL_PENDING)
  assert.equal(registry.pollStreamTicket(t4.ticket), WEB_PAL_PENDING)

  // Resolve remaining pending tickets -> settled map shrinks back to cap (2)
  while (env.pendingFontResolvers.length > 0) {
    const item = env.pendingFontResolvers.shift()
    item.resolve(item.face)
  }
  await Promise.all([t2.promise, t3.promise, t4.promise])
  assert.equal(registry.streamTicketCount, 2)
  assert.equal(registry.pollStreamTicket(t4.ticket), WEB_PAL_OK)
})

test('Image bridge reverse index reclaims tickets in O(1) on destroy', async () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 })
  const env = {
    ...makeMockCanvasEnv({ withOffscreen: true }),
    createImageBitmap: async () => ({ width: 64, height: 64, close() {} }),
  }
  const pal = createWebTextAndImagePal(() => memory, { env })

  const pngHeader = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 13])
  pal.mem.writeBytes(64, pngHeader, 32)
  const t1 = pal.imports.web_pal_image_decode_async(64, pngHeader.length, 0)
  const t2 = pal.imports.web_pal_image_decode_async(64, pngHeader.length, 0)
  await Promise.all([pal.images.getTicketPromise(t1), pal.images.getTicketPromise(t2)])

  assert.equal(pal.images.activeHandleCount, 2)
  assert.equal(pal.images.activeTicketCount, 2)
  assert.equal(pal.imports.web_pal_image_poll(t1, 256, 16), WEB_PAL_OK)
  assert.equal(pal.imports.web_pal_image_poll(t2, 288, 16), WEB_PAL_OK)
  const id1 = new DataView(memory.buffer, 256, 16).getUint32(8, true)
  const id2 = new DataView(memory.buffer, 288, 16).getUint32(8, true)

  assert.equal(pal.imports.web_pal_image_destroy(id1), WEB_PAL_OK)
  assert.equal(pal.images.activeHandleCount, 1)
  assert.equal(pal.images.activeTicketCount, 1)
  assert.equal(pal.images.getTicketPromise(t1), null)
  assert.equal(pal.imports.web_pal_image_poll(t1, 256, PAL_IMAGE_META_BYTES), WEB_PAL_ERR_STALE_HANDLE)
  // Sibling ticket remains intact
  assert.equal(pal.imports.web_pal_image_poll(t2, 288, 16), WEB_PAL_OK)

  assert.equal(pal.imports.web_pal_image_destroy(id2), WEB_PAL_OK)
  assert.equal(pal.images.activeHandleCount, 0)
  assert.equal(pal.images.activeTicketCount, 0)
})

test('web_pal_font_measure_clusters rejects invalid UTF-8, non-monotonic, mid-codepoint, and out-of-bounds ends without writing advances', () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 })
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const pal = createWebTextAndImagePal(() => memory, { env })
  const fk = 42n

  const utf8Ptr = 64
  const endsPtr = 128
  const advPtr = 256

  const writeSentinels = () => {
    const dv = new DataView(memory.buffer, advPtr, 12)
    dv.setFloat32(0, 123.5, true)
    dv.setFloat32(4, 456.5, true)
    dv.setFloat32(8, 789.5, true)
  }
  const assertSentinelsUnchanged = () => {
    const dv = new DataView(memory.buffer, advPtr, 12)
    assert.equal(dv.getFloat32(0, true), 123.5)
    assert.equal(dv.getFloat32(4, true), 456.5)
    assert.equal(dv.getFloat32(8, true), 789.5)
  }
  const writeEnds = (arr) => {
    const dv = new DataView(memory.buffer, endsPtr, arr.length * 4)
    for (let i = 0; i < arr.length; i++) dv.setUint32(i * 4, arr[i], true)
  }

  // 1. Invalid UTF-8 bytes in source text
  const badUtf8 = new Uint8Array([0xff, 0xfe, 0x41])
  pal.mem.writeBytes(utf8Ptr, badUtf8, 16)
  writeEnds([1, 2, 3])
  writeSentinels()
  assert.equal(
    pal.imports.web_pal_font_measure_clusters(fk, utf8Ptr, badUtf8.length, endsPtr, 3, advPtr, 3),
    WEB_PAL_ERR_INVALID_ARG,
  )
  assertSentinelsUnchanged()

  // Valid UTF-8 text: 'A汉🚀' (1 + 3 + 4 = 8 bytes)
  const txt = pal.mem.writeUtf8(utf8Ptr, 32, 'A汉🚀')
  assert.equal(txt.written, 8)

  // 2. Non-monotonic (decreasing), duplicate, zero-length, mid-UTF-8-codepoint, and out-of-bounds ends
  for (const badEnds of [
    [4, 1, 8], // decreasing
    [1, 1, 8], // non-increasing duplicate
    [0, 1, 4], // zero first end
    [1, 2, 4], // splits 3-byte '汉' mid-codepoint (fatal UTF-8 decode failure)
    [1, 4, 9], // exceeds utf8 byte length (8)
  ]) {
    writeEnds(badEnds)
    writeSentinels()
    assert.equal(
      pal.imports.web_pal_font_measure_clusters(fk, utf8Ptr, txt.written, endsPtr, badEnds.length, advPtr, 3),
      WEB_PAL_ERR_INVALID_ARG,
    )
    assertSentinelsUnchanged()
  }

  // 3. Insufficient outAdvancesCount fails closed without writing
  writeEnds([1, 4, 8])
  writeSentinels()
  assert.equal(
    pal.imports.web_pal_font_measure_clusters(fk, utf8Ptr, txt.written, endsPtr, 3, advPtr, 2),
    WEB_PAL_ERR_OUT_OF_BOUNDS,
  )
  assertSentinelsUnchanged()

  // 4. Valid monotonic UTF-8 cluster ends succeed
  writeEnds([1, 4, 8])
  assert.equal(pal.imports.web_pal_font_measure_clusters(fk, utf8Ptr, txt.written, endsPtr, 3, advPtr, 3), 3)
  const advs = pal.mem.readF32ArrayCopy(advPtr, 3)
  assert.equal(advs.ok, true)
  assert.ok(advs.values[0] > 0 && advs.values[1] > advs.values[0] && advs.values[2] > advs.values[1])
})

test('Glyph atlas same-frame rollover preserves old glyph pixels (CPU fallback) and allocates new GPU texture until endFrame', () => {
  // 1. CPU fallback: each glyph writes its own distinct alpha byte so any clobbering is immediately detected
  let lastFilledCluster = ''
  class TaggedMockOffscreenCanvas {
    constructor(w, h) {
      this.width = w
      this.height = h
      this._ctx = {
        font: '16px system-ui',
        textBaseline: 'alphabetic',
        fillStyle: '#ffffff',
        setTransform() {},
        clearRect() {},
        measureText() {
          return { width: 9.6, actualBoundingBoxAscent: 12.8, actualBoundingBoxDescent: 3.2 }
        },
        fillText(str) {
          lastFilledCluster = String(str)
        },
        getImageData(_x, _y, w, h) {
          const tag = lastFilledCluster.charCodeAt(0) & 0xff
          const data = new Uint8ClampedArray(w * h * 4)
          for (let i = 3; i < data.length; i += 4) data[i] = tag
          return { width: w, height: h, data }
        },
      }
    }
    getContext(kind) {
      return kind === '2d' ? this._ctx : null
    }
  }

  const cpuSurface = createHostCanvasSurface({ OffscreenCanvas: TaggedMockOffscreenCanvas }, 64, 64)
  const cpuAtlas = createDualGlyphAtlas({
    surface: cpuSurface,
    width: 40,
    height: 40,
    gutterPx: 1,
    maxEntriesPerFormat: 64,
  })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })

  const page1Entries = []
  let page2Entry = null
  for (let i = 0; i < 20; i++) {
    const ch = String.fromCharCode(65 + i)
    const packed = cpuAtlas.rasterizeAndPack(fk, ch, '16px system-ui', 16, 1)
    assert.ok(packed !== null)
    if (packed.atlasPage === 1) {
      page1Entries.push(packed)
    } else {
      page2Entry = packed
      break
    }
  }

  assert.ok(page1Entries.length >= 2)
  assert.ok(page2Entry !== null)
  assert.equal(page2Entry.atlasPage, 2)

  const page1 = cpuAtlas.getPage(GlyphAtlasFormat.R8, 1)
  const page2 = cpuAtlas.getPage(GlyphAtlasFormat.R8, 2)
  assert.ok(page1 !== null && page2 !== null)
  assert.notEqual(page1.pixels, page2.pixels)
  assert.equal(cpuAtlas.stats().r8.livePages, 2)
  assert.equal(cpuAtlas.stats().r8.retiredPages, 1)

  // Every page-1 glyph's pixels must remain completely un-overwritten during the same frame
  for (const oldGlyph of page1Entries) {
    const expectedAlpha = oldGlyph.cluster.charCodeAt(0) & 0xff
    for (let row = 0; row < oldGlyph.h; row++) {
      for (let col = 0; col < oldGlyph.w; col++) {
        assert.equal(page1.pixels[(oldGlyph.y + row) * 40 + (oldGlyph.x + col)], expectedAlpha)
      }
    }
  }
  // And the new page-2 glyph's pixels live on page 2's fresh buffer
  const newAlpha = page2Entry.cluster.charCodeAt(0) & 0xff
  assert.equal(page2.pixels[page2Entry.y * 40 + page2Entry.x], newAlpha)

  // Completing the frame releases retired page 1 while keeping active page 2 live
  cpuAtlas.endFrame()
  assert.equal(cpuAtlas.getPage(GlyphAtlasFormat.R8, 1), null)
  assert.equal(cpuAtlas.getPage(GlyphAtlasFormat.R8, 2), page2)
  assert.equal(cpuAtlas.stats().r8.livePages, 1)
  assert.equal(cpuAtlas.stats().r8.retiredPages, 0)

  // 2. GPU path with createGpuTexture: rollover allocates a new texture & preserves page-1 texture until endFrame
  const allocatedTextures = []
  const gpuCopies = []
  const gpuAtlas = createDualGlyphAtlas({
    surface: createHostCanvasSurface({ OffscreenCanvas: TaggedMockOffscreenCanvas }, 64, 64),
    width: 40,
    height: 40,
    gutterPx: 1,
    maxEntriesPerFormat: 64,
    gpuQueue: {
      copyExternalImageToTexture(_src, dst, size) {
        gpuCopies.push({ texture: dst.texture, x: dst.origin.x, y: dst.origin.y, w: size.width, h: size.height })
      },
    },
    createGpuTexture(format, w, h, pageGeneration) {
      const tex = {
        id: `tex-${format}-p${pageGeneration}`,
        format,
        w,
        h,
        pageGeneration,
        destroyed: false,
        destroy() {
          this.destroyed = true
        },
      }
      allocatedTextures.push(tex)
      return tex
    },
  })

  const gpuPage1Entries = []
  let gpuPage2Entry = null
  for (let i = 0; i < 20; i++) {
    const ch = String.fromCharCode(65 + i)
    const packed = gpuAtlas.rasterizeAndPack(fk, ch, '16px system-ui', 16, 1)
    assert.ok(packed !== null)
    if (packed.atlasPage === 1) {
      gpuPage1Entries.push(packed)
    } else {
      gpuPage2Entry = packed
      break
    }
  }

  assert.ok(gpuPage1Entries.length >= 2)
  assert.ok(gpuPage2Entry !== null)
  const tex1 = gpuAtlas.getPageTexture(GlyphAtlasFormat.R8, 1)
  const tex2 = gpuAtlas.getPageTexture(GlyphAtlasFormat.R8, 2)
  assert.ok(tex1 !== null && tex2 !== null)
  assert.notEqual(tex1, tex2)
  assert.equal(gpuPage1Entries[0].gpuTexture, tex1)
  assert.equal(gpuPage2Entry.gpuTexture, tex2)
  assert.equal(tex1.destroyed, false)
  assert.equal(tex2.destroyed, false)
  // Last copy targeted tex2, never overwriting tex1 after rollover
  assert.equal(gpuCopies[gpuCopies.length - 1].texture, tex2)

  gpuAtlas.endFrame()
  assert.equal(tex1.destroyed, true)
  assert.equal(tex2.destroyed, false)
  assert.equal(gpuAtlas.getPageTexture(GlyphAtlasFormat.R8, 1), null)
  assert.equal(gpuAtlas.getPageTexture(GlyphAtlasFormat.R8, 2), tex2)
})

test('Fixed single GPU texture refuses same-frame in-place reset, preserves active UVs, and rolls over after endFrame', () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 })
  const copyLog = []
  const fixedR8Tex = { id: 'fixed-r8' }
  const fixedRgba8Tex = { id: 'fixed-rgba8' }

  const pal = createWebTextAndImagePal(() => memory, {
    env,
    atlasOptions: {
      width: 40,
      height: 40,
      gutterPx: 1,
      maxEntriesPerFormat: 64,
      gpuQueue: {
        copyExternalImageToTexture(_src, dst, size) {
          copyLog.push({ texture: dst.texture, x: dst.origin.x, y: dst.origin.y, w: size.width, h: size.height })
        },
      },
      gpuTextures: {
        [GlyphAtlasFormat.R8]: fixedR8Tex,
        [GlyphAtlasFormat.Rgba8]: fixedRgba8Tex,
      },
    },
  })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })

  // Pack until page 1 is full within Frame 1
  const packedPage1 = []
  let overflowChar = null
  for (let i = 0; i < 20; i++) {
    const ch = String.fromCharCode(65 + i)
    const res = pal.atlas.rasterizeAndPack(fk, ch, '16px system-ui', 16, 1)
    if (res === null) {
      overflowChar = ch
      break
    }
    assert.equal(res.atlasPage, 1)
    assert.equal(res.gpuTexture, fixedR8Tex)
    packedPage1.push(res)
  }

  assert.ok(packedPage1.length >= 2)
  assert.ok(overflowChar !== null, 'expected fixed single GPU texture to refuse same-frame rollover')
  assert.equal(pal.atlas.stats().r8.pageGeneration, 1)
  assert.equal(pal.atlas.stats().r8.rolloverRefusals, 1)
  const copiesBeforeRefusal = copyLog.length

  // Wasm PAL import fails closed with WEB_PAL_ERR_EXCEEDS_LIMIT without overwriting outUvPtr
  const utf8Ptr = 64
  const uvPtr = 128
  const txt = pal.mem.writeUtf8(utf8Ptr, 16, overflowChar)
  const u8 = new Uint8Array(memory.buffer)
  u8.fill(0xaa, uvPtr, uvPtr + PAL_GLYPH_UV_BYTES)
  assert.equal(
    pal.imports.web_pal_font_raster_glyph_atlas(1n, fk, utf8Ptr, txt.written, 16, 1, uvPtr, PAL_GLYPH_UV_BYTES),
    WEB_PAL_ERR_EXCEEDS_LIMIT,
  )
  assert.equal(u8[uvPtr], 0xaa)
  assert.equal(copyLog.length, copiesBeforeRefusal)

  // Existing page-1 glyph still hits cache cleanly
  const hit = pal.atlas.rasterizeAndPack(fk, packedPage1[0].cluster, '16px system-ui', 16, 1)
  assert.ok(hit !== null)
  assert.equal(hit.cacheHit, true)
  assert.equal(hit.atlasPage, 1)

  // After endFrame(), pendingRollover proactively rolls to clean page 2; consecutive beginFrame() is idempotent
  pal.atlas.endFrame()
  assert.equal(pal.atlas.stats().r8.pageGeneration, 2)
  pal.atlas.beginFrame()
  assert.equal(pal.atlas.stats().r8.pageGeneration, 2)

  // Frame 2 sequential UI render: request previously cached 'A' first, then previously refused overflowChar
  const frame2First = pal.atlas.rasterizeAndPack(fk, packedPage1[0].cluster, '16px system-ui', 16, 1)
  const frame2Overflow = pal.atlas.rasterizeAndPack(fk, overflowChar, '16px system-ui', 16, 1)
  assert.ok(frame2First !== null)
  assert.ok(frame2Overflow !== null)
  assert.equal(frame2First.atlasPage, 2)
  assert.equal(frame2Overflow.atlasPage, 2)
  assert.equal(frame2First.gpuTexture, fixedR8Tex)
  assert.equal(frame2Overflow.gpuTexture, fixedR8Tex)
  assert.equal(pal.atlas.getPage(GlyphAtlasFormat.R8, 1), null)
  assert.equal(pal.atlas.getPageTexture(GlyphAtlasFormat.R8, 2), fixedR8Tex)
})

test('Glyph atlas LRU eviction never reclaims shelf coordinates and still rolls over cleanly', () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const atlas = createDualGlyphAtlas({ env, width: 40, height: 40, gutterPx: 1, maxEntriesPerFormat: 2 })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })

  const gA = atlas.rasterizeAndPack(fk, 'A', '16px system-ui', 16, 1)
  const gB = atlas.rasterizeAndPack(fk, 'B', '16px system-ui', 16, 1)
  // Packing 'C' evicts 'A' from LRU (cap=2), but must NOT reuse 'A's shelf rect (gA.x, gA.y)
  const gC = atlas.rasterizeAndPack(fk, 'C', '16px system-ui', 16, 1)
  assert.equal(gA.atlasPage, 1)
  assert.equal(gB.atlasPage, 1)
  assert.equal(gC.atlasPage, 1)
  assert.ok(gC.x !== gA.x || gC.y !== gA.y, 'LRU eviction must not reclaim shelf space')
  assert.equal(atlas.stats().r8.entries, 2)

  // Continuing to pack still fills shelf and rolls over to page 2 even though lru.size <= 2
  let rolledOver = null
  for (let i = 3; i < 20; i++) {
    const packed = atlas.rasterizeAndPack(fk, String.fromCharCode(65 + i), '16px system-ui', 16, 1)
    if (packed.atlasPage === 2) {
      rolledOver = packed
      break
    }
  }
  assert.ok(rolledOver !== null, 'expected shelf exhaustion to trigger page 2 rollover despite LRU cap')
  assert.equal(atlas.stats().r8.livePages, 2)
})

test('Glyph atlas DPR=1 vs DPR=2 uses setTransform(dpr,0,0,dpr,0,0) with consistent logical dimensions and baseline', () => {
  const drawEvents = []
  let activeTransform = [1, 0, 0, 1, 0, 0]

  class TransformTrackingCanvas {
    constructor(w, h) {
      this._w = w
      this._h = h
      this._ctx = {
        font: '16px system-ui',
        textBaseline: 'alphabetic',
        fillStyle: '#ffffff',
        setTransform(a, b, c, d, e, f) {
          activeTransform = [a, b, c, d, e, f]
        },
        clearRect(x, y, cw, ch) {
          drawEvents.push({ op: 'clearRect', x, y, w: cw, h: ch, transform: [...activeTransform] })
        },
        measureText() {
          return { width: 9.6, actualBoundingBoxAscent: 12.8, actualBoundingBoxDescent: 3.2 }
        },
        fillText(str, x, y) {
          drawEvents.push({
            op: 'fillText',
            str,
            x,
            y,
            font: this.font,
            textBaseline: this.textBaseline,
            transform: [...activeTransform],
          })
        },
        getImageData(_x, _y, gw, gh) {
          return { width: gw, height: gh, data: new Uint8ClampedArray(gw * gh * 4) }
        },
      }
    }
    get width() {
      return this._w
    }
    set width(v) {
      this._w = v
      activeTransform = [1, 0, 0, 1, 0, 0]
    }
    get height() {
      return this._h
    }
    set height(v) {
      this._h = v
      activeTransform = [1, 0, 0, 1, 0, 0]
    }
    getContext(kind) {
      return kind === '2d' ? this._ctx : null
    }
  }

  const surface = createHostCanvasSurface({ OffscreenCanvas: TransformTrackingCanvas }, 64, 64)
  const atlas = createDualGlyphAtlas({ surface, width: 256, height: 256, gutterPx: 1 })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })

  const g1 = atlas.rasterizeAndPack(fk, 'A', '16px system-ui', 16, 1)
  const g2 = atlas.rasterizeAndPack(fk, 'A', '16px system-ui', 16, 2)

  // Physical tile dimensions scale 2x at dpr=2 while logical dimensions and logical baseline match exactly
  assert.equal(g2.w, g1.w * 2)
  assert.equal(g2.h, g1.h * 2)
  assert.equal(g2.logicalW, g1.logicalW)
  assert.equal(g2.logicalH, g1.logicalH)
  assert.equal(g2.baselineY, g1.baselineY)
  assert.equal(g2.baselinePx, g1.baselinePx * 2)

  const fills = drawEvents.filter((e) => e.op === 'fillText')
  const clears = drawEvents.filter((e) => e.op === 'clearRect')
  assert.equal(fills.length, 2)
  assert.equal(clears.length, 2)

  // clearRect runs under identity transform in physical pixel dimensions
  assert.deepEqual(clears[1].transform, [1, 0, 0, 1, 0, 0])
  assert.equal(clears[1].w, g2.w)
  assert.equal(clears[1].h, g2.h)

  // fillText at dpr=2 runs under setTransform(2, 0, 0, 2, 0, 0) with the same logical origin & baseline as dpr=1
  assert.deepEqual(fills[0].transform, [1, 0, 0, 1, 0, 0])
  assert.deepEqual(fills[1].transform, [2, 0, 0, 2, 0, 0])
  assert.equal(fills[1].font, '16px system-ui')
  assert.equal(fills[1].x, fills[0].x)
  assert.equal(fills[1].y, fills[0].y)
  assert.equal(fills[1].y * fills[1].transform[3], fills[0].y * 2)

  // Context transform is restored to identity after rasterization
  assert.deepEqual(activeTransform, [1, 0, 0, 1, 0, 0])
})

test('External gpuTextures are never destroyed on rollover/endFrame while owned createGpuTexture pages are destroyed', () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const externalR8 = {
    id: 'external-r8',
    destroyed: false,
    destroy() {
      this.destroyed = true
    },
  }
  const externalRgba8 = {
    id: 'external-rgba8',
    destroyed: false,
    destroy() {
      this.destroyed = true
    },
  }
  const ownedCreated = []
  const copies = []

  const atlas = createDualGlyphAtlas({
    env,
    width: 40,
    height: 40,
    gutterPx: 1,
    maxEntriesPerFormat: 64,
    gpuQueue: {
      copyExternalImageToTexture(_src, dst, size) {
        copies.push({ texture: dst.texture, x: dst.origin.x, y: dst.origin.y, w: size.width, h: size.height })
      },
    },
    gpuTextures: {
      [GlyphAtlasFormat.R8]: externalR8,
      [GlyphAtlasFormat.Rgba8]: externalRgba8,
    },
    createGpuTexture(format, w, h, pageGeneration) {
      const tex = {
        id: `owned-${format}-p${pageGeneration}`,
        w,
        h,
        destroyed: false,
        destroy() {
          this.destroyed = true
        },
      }
      ownedCreated.push(tex)
      return tex
    },
  })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })

  // Roll over page 1 (external) -> page 2 (owned)
  let page2Entry = null
  for (let i = 0; i < 30; i++) {
    const res = atlas.rasterizeAndPack(fk, String.fromCharCode(65 + i), '16px system-ui', 16, 1)
    if (res.atlasPage === 2) {
      page2Entry = res
      break
    }
  }
  assert.ok(page2Entry !== null)
  const ownedPage2Tex = atlas.getPageTexture(GlyphAtlasFormat.R8, 2)
  assert.ok(ownedPage2Tex !== null && ownedPage2Tex !== externalR8)
  assert.equal(externalR8.destroyed, false)

  atlas.endFrame()
  // External initial texture must NOT be destroyed when page 1 is retired
  assert.equal(externalR8.destroyed, false)
  assert.equal(ownedPage2Tex.destroyed, false)

  // Roll over page 2 (owned) -> page 3 (owned)
  let page3Entry = null
  for (let i = 0; i < 30; i++) {
    const res = atlas.rasterizeAndPack(fk, String.fromCharCode(97 + i), '16px system-ui', 16, 1)
    if (res.atlasPage === 3) {
      page3Entry = res
      break
    }
  }
  assert.ok(page3Entry !== null)
  const ownedPage3Tex = atlas.getPageTexture(GlyphAtlasFormat.R8, 3)
  assert.ok(ownedPage3Tex !== null && ownedPage3Tex !== ownedPage2Tex)
  assert.equal(ownedPage2Tex.destroyed, false)

  atlas.endFrame()
  assert.equal(externalR8.destroyed, false)
  assert.equal(ownedPage2Tex.destroyed, true)
  assert.equal(ownedPage3Tex.destroyed, false)
  assert.ok(copies.length >= 4)
})

test('Passing only gpuDevice wires device.queue and createTexture for full GPU rollover lifecycle', () => {
  const env = makeMockCanvasEnv({ withOffscreen: true })
  const createdTextures = []
  const copies = []
  const gpuDevice = {
    queue: {
      copyExternalImageToTexture(_src, dst, size) {
        copies.push({ texture: dst.texture, x: dst.origin.x, y: dst.origin.y, w: size.width, h: size.height })
      },
    },
    createTexture(desc) {
      const tex = {
        ...desc,
        destroyed: false,
        destroy() {
          this.destroyed = true
        },
      }
      createdTextures.push(tex)
      return tex
    },
  }

  const atlas = createDualGlyphAtlas({
    env,
    width: 40,
    height: 40,
    gutterPx: 1,
    maxEntriesPerFormat: 64,
    gpuDevice,
  })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })

  let page1Tex = atlas.getPageTexture(GlyphAtlasFormat.R8, 1)
  assert.ok(page1Tex !== null, 'expected initial GPU texture allocated via gpuDevice.createTexture')
  assert.equal(atlas.getPage(GlyphAtlasFormat.R8, 1).pixels, null)

  let page2Entry = null
  for (let i = 0; i < 30; i++) {
    const res = atlas.rasterizeAndPack(fk, String.fromCharCode(65 + i), '16px system-ui', 16, 1)
    if (res.atlasPage === 2) {
      page2Entry = res
      break
    }
  }
  assert.ok(page2Entry !== null)
  const page2Tex = atlas.getPageTexture(GlyphAtlasFormat.R8, 2)
  assert.ok(page2Tex !== null && page2Tex !== page1Tex)
  assert.equal(page1Tex.destroyed, false)
  assert.equal(copies[copies.length - 1].texture, page2Tex)

  atlas.endFrame()
  assert.equal(page1Tex.destroyed, true)
  assert.equal(page2Tex.destroyed, false)
  assert.ok(createdTextures.length >= 3)
})

test('web_pal_font_raster_glyph_atlas validates outUvPtr/cap/sizePx/dpr before mutating atlas and rasterizeAndPack guards NaN sizePx on whitespace', () => {
  const env = makeMockCanvasEnv({ withOffscreen: true, customAscent: 0, customDescent: 0 })
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 })
  const pal = createWebTextAndImagePal(() => memory, {
    env,
    atlasOptions: { width: 128, height: 128, gutterPx: 1 },
  })
  const fk = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })

  const utf8Ptr = 64
  const uvPtr = 128
  const txt = pal.mem.writeUtf8(utf8Ptr, 16, 'A')

  const before = pal.atlas.stats().r8
  assert.equal(before.rasterizations, 0)
  assert.equal(before.entries, 0)

  // Null outUvPtr must fail closed BEFORE mutating atlas state
  assert.notEqual(
    pal.imports.web_pal_font_raster_glyph_atlas(1n, fk, utf8Ptr, txt.written, 16, 1, 0, PAL_GLYPH_UV_BYTES),
    WEB_PAL_OK,
  )
  // Out-of-bounds outUvPtr must fail closed BEFORE mutating atlas state
  assert.equal(
    pal.imports.web_pal_font_raster_glyph_atlas(1n, fk, utf8Ptr, txt.written, 16, 1, 65536, PAL_GLYPH_UV_BYTES),
    WEB_PAL_ERR_OUT_OF_BOUNDS,
  )
  // Non-integer or too-small outUvCap must fail closed
  assert.equal(
    pal.imports.web_pal_font_raster_glyph_atlas(1n, fk, utf8Ptr, txt.written, 16, 1, uvPtr, Number.NaN),
    WEB_PAL_ERR_OUT_OF_BOUNDS,
  )
  assert.equal(
    pal.imports.web_pal_font_raster_glyph_atlas(1n, fk, utf8Ptr, txt.written, 16, 1, uvPtr, PAL_GLYPH_UV_BYTES - 1),
    WEB_PAL_ERR_OUT_OF_BOUNDS,
  )
  // Invalid sizePx or dpr must return WEB_PAL_ERR_INVALID_ARG without mutating atlas state
  for (const [badSize, badDpr] of [
    [Number.NaN, 1],
    [0, 1],
    [-16, 1],
    [Number.POSITIVE_INFINITY, 1],
    [16, Number.NaN],
    [16, 0],
    [16, -2],
  ]) {
    assert.equal(
      pal.imports.web_pal_font_raster_glyph_atlas(1n, fk, utf8Ptr, txt.written, badSize, badDpr, uvPtr, PAL_GLYPH_UV_BYTES),
      WEB_PAL_ERR_INVALID_ARG,
    )
  }

  const afterInvalid = pal.atlas.stats().r8
  assert.equal(afterInvalid.rasterizations, 0)
  assert.equal(afterInvalid.entries, 0)
  assert.equal(afterInvalid.uploadEpoch, 0)

  // Direct rasterizeAndPack with sizePx=NaN on whitespace (' ', where ascent/descent=0) must not throw or produce NaN
  const spacePacked = pal.atlas.rasterizeAndPack(fk, ' ', '16px system-ui', Number.NaN, 1)
  assert.ok(spacePacked !== null)
  assert.ok(Number.isFinite(spacePacked.w) && spacePacked.w >= 1)
  assert.ok(Number.isFinite(spacePacked.h) && spacePacked.h >= 1)
  assert.ok(Number.isFinite(spacePacked.baselineY) && spacePacked.baselineY >= 1)
})

test('text PAL finalizes the atlas at the host frame boundary', () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2 })
  const env = makeMockCanvasEnv()
  const createdTextures = []
  const pal = createWebTextAndImagePal(() => memory, {
    env,
    atlasOptions: {
      width: 40,
      height: 40,
      gutterPx: 1,
      gpuQueue: { copyExternalImageToTexture() {} },
      createGpuTexture(format, width, height, pageGeneration) {
        const texture = {
          format,
          width,
          height,
          pageGeneration,
          destroyed: false,
          destroy() {
            this.destroyed = true
          },
        }
        createdTextures.push(texture)
        return texture
      },
    },
  })

  assert.equal(typeof pal.beginFrame, 'function')
  assert.equal(typeof pal.endFrame, 'function')
  assert.equal(pal.frameOpen, false)

  const fontKey = computeFontInstanceKey({ primaryFamily: 'system-ui', sizePx: 16 })
  const utf8Ptr = 64
  const uvPtr = 128
  pal.beginFrame()
  assert.equal(pal.frameOpen, true)

  let page2Seen = false
  for (let i = 0; i < 40; i++) {
    const text = pal.mem.writeUtf8(utf8Ptr, 8, String.fromCharCode(65 + i))
    assert.equal(
      pal.imports.web_pal_font_raster_glyph_atlas(
        1n,
        fontKey,
        utf8Ptr,
        text.written,
        16,
        1,
        uvPtr,
        PAL_GLYPH_UV_BYTES,
      ),
      WEB_PAL_OK,
    )
    if (pal.atlas.stats().r8.pageGeneration === 2) {
      page2Seen = true
      break
    }
  }
  assert.equal(page2Seen, true)
  const page1Texture = createdTextures[0]
  assert.equal(page1Texture.destroyed, false)

  pal.endFrame()
  assert.equal(pal.frameOpen, false)
  assert.equal(page1Texture.destroyed, true)
  assert.equal(pal.atlas.getPage(GlyphAtlasFormat.R8, 1), null)
})

test('shapeParagraphHost preserves exact UTF-16 offsets for empty lines in both source and minified runtimes', async () => {
  const srcMod = await import('../../web/runtime/kova-ui-text-pal.src.mjs')
  const implementations = [
    ['minified', shapeParagraphHost],
    ['source', srcMod.shapeParagraphHost],
  ]

  for (const [label, shapeFn] of implementations) {
    const env = makeMockCanvasEnv({ withOffscreen: true })
    const surface = createHostCanvasSurface(env)

    // 1. "a\n\nb" -> line 0: [0, 1), line 1 (empty): [2, 2), line 2: [3, 4)
    const emptyMiddle = shapeFn({ text: 'a\n\nb', maxWidth: 400, sizePx: 16, surface })
    assert.equal(emptyMiddle.lines.length, 3, label)
    assert.equal(emptyMiddle.lines[0].utf16_start, 0, label)
    assert.equal(emptyMiddle.lines[0].utf16_end, 1, label)
    assert.equal(emptyMiddle.lines[1].utf16_start, 2, label)
    assert.equal(emptyMiddle.lines[1].utf16_end, 2, label)
    assert.equal(emptyMiddle.lines[2].utf16_start, 3, label)
    assert.equal(emptyMiddle.lines[2].utf16_end, 4, label)

    // Hit-testing the empty middle line resolves to UTF-16 offset 2
    const emptyLineY = emptyMiddle.lines[1].baseline
    const emptyHit = emptyMiddle.hitTest(0, emptyLineY)
    assert.equal(emptyHit.line_index, 1, label)
    assert.equal(emptyHit.utf16_offset, 2, label)

    // 2. Leading empty line "\na" -> [0, 0), [1, 2)
    const leadingEmpty = shapeFn({ text: '\na', maxWidth: 400, sizePx: 16, surface })
    assert.equal(leadingEmpty.lines.length, 2, label)
    assert.equal(leadingEmpty.lines[0].utf16_start, 0, label)
    assert.equal(leadingEmpty.lines[0].utf16_end, 0, label)
    assert.equal(leadingEmpty.lines[1].utf16_start, 1, label)
    assert.equal(leadingEmpty.lines[1].utf16_end, 2, label)

    // 3. Consecutive empty lines "a\n\n\nb" -> [0, 1), [2, 2), [3, 3), [4, 5)
    const multiEmpty = shapeFn({ text: 'a\n\n\nb', maxWidth: 400, sizePx: 16, surface })
    assert.equal(multiEmpty.lines.length, 4, label)
    assert.deepEqual(
      multiEmpty.lines.map((ln) => [ln.utf16_start, ln.utf16_end]),
      [
        [0, 1],
        [2, 2],
        [3, 3],
        [4, 5],
      ],
      label,
    )

    // 4. CRLF empty line "a\r\n\r\nb" -> [0, 1), [3, 3), [5, 6)
    const crlfEmpty = shapeFn({ text: 'a\r\n\r\nb', maxWidth: 400, sizePx: 16, surface })
    assert.equal(crlfEmpty.lines.length, 3, label)
    assert.deepEqual(
      crlfEmpty.lines.map((ln) => [ln.utf16_start, ln.utf16_end]),
      [
        [0, 1],
        [3, 3],
        [5, 6],
      ],
      label,
    )

    // 5. Surrogate pair before empty line "🚀\n\nb" -> [0, 2), [3, 3), [4, 5)
    const emojiEmpty = shapeFn({ text: '🚀\n\nb', maxWidth: 400, sizePx: 16, surface })
    assert.equal(emojiEmpty.lines.length, 3, label)
    assert.deepEqual(
      emojiEmpty.lines.map((ln) => [ln.utf16_start, ln.utf16_end]),
      [
        [0, 2],
        [3, 3],
        [4, 5],
      ],
      label,
    )

    // 6. Empty string "" -> single line [0, 0)
    const emptyText = shapeFn({ text: '', maxWidth: 400, sizePx: 16, surface })
    assert.equal(emptyText.lines.length, 1, label)
    assert.equal(emptyText.lines[0].utf16_start, 0, label)
    assert.equal(emptyText.lines[0].utf16_end, 0, label)

    // 7. Trailing hard newlines preserve final empty lines
    const trailingSingle = shapeFn({ text: 'a\n', maxWidth: 400, sizePx: 16, surface })
    assert.deepEqual(
      trailingSingle.lines.map((ln) => [ln.utf16_start, ln.utf16_end]),
      [
        [0, 1],
        [2, 2],
      ],
      label,
    )

    const onlyNewline = shapeFn({ text: '\n', maxWidth: 400, sizePx: 16, surface })
    assert.deepEqual(
      onlyNewline.lines.map((ln) => [ln.utf16_start, ln.utf16_end]),
      [
        [0, 0],
        [1, 1],
      ],
      label,
    )

    const trailingCrlf = shapeFn({ text: 'a\r\n', maxWidth: 400, sizePx: 16, surface })
    assert.deepEqual(
      trailingCrlf.lines.map((ln) => [ln.utf16_start, ln.utf16_end]),
      [
        [0, 1],
        [3, 3],
      ],
      label,
    )

    const trailingDouble = shapeFn({ text: 'a\n\n', maxWidth: 400, sizePx: 16, surface })
    assert.deepEqual(
      trailingDouble.lines.map((ln) => [ln.utf16_start, ln.utf16_end]),
      [
        [0, 1],
        [2, 2],
        [3, 3],
      ],
      label,
    )

    // 8. caretMetrics locates empty lines & hard-newline ends on their actual line (not last line)
    const midCaret = emptyMiddle.caretMetrics(2)
    assert.equal(midCaret.rect.x, 0, label)
    assert.equal(midCaret.baseline, emptyMiddle.lines[1].baseline, label)
    assert.equal(midCaret.rect.y, emptyMiddle.lines[1].baseline - emptyMiddle.lines[1].ascent, label)

    const leadCaret = leadingEmpty.caretMetrics(0)
    assert.equal(leadCaret.rect.x, 0, label)
    assert.equal(leadCaret.baseline, leadingEmpty.lines[0].baseline, label)

    const trailCaret = trailingSingle.caretMetrics(2)
    assert.equal(trailCaret.rect.x, 0, label)
    assert.equal(trailCaret.baseline, trailingSingle.lines[1].baseline, label)

    const hardBreakEnd = shapeFn({ text: 'a\nb', maxWidth: 400, sizePx: 16, surface })
    const line0EndCaret = hardBreakEnd.caretMetrics(1, false)
    assert.equal(line0EndCaret.rect.x, hardBreakEnd.lines[0].width, label)
    assert.equal(line0EndCaret.baseline, hardBreakEnd.lines[0].baseline, label)
  }
})

test('createWebImageBridge bounds failed tickets, consumes errors on poll, supports cancelTicket, and isolates destroy(imageId)', async () => {
  const memory = new WebAssembly.Memory({ initial: 1 })
  const mem = createWasmMemoryBridge(memory)
  new Uint8Array(memory.buffer, 16, 12).set([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0])

  // (a) 100 failed decodes without polling stay bounded at <= 64
  const failBridge = createWebImageBridge(mem, {
    env: {
      Blob: class MockBlob { constructor(parts) { this.parts = parts } },
      createImageBitmap: async () => { throw new Error('corrupt image') },
    },
  })
  const failedTickets = []
  for (let i = 0; i < 100; i++) {
    failedTickets.push(failBridge.decodeAsync(16, 12, 0))
  }
  await Promise.all(failedTickets.map((t) => failBridge.getTicketPromise(t)))
  assert.ok(failBridge.activeTicketCount <= 64, `expected <= 64, got ${failBridge.activeTicketCount}`)

  // (b) Failed ticket poll consumes error on first poll (-2), second poll returns -4, activeTicketCount reaches 0
  const lastTicket = failedTickets[failedTickets.length - 1]
  assert.equal(failBridge.poll(lastTicket, 64, 16), WEB_PAL_ERR_INVALID_ARG)
  assert.equal(failBridge.poll(lastTicket, 64, 16), WEB_PAL_ERR_STALE_HANDLE)
  for (const t of failedTickets) failBridge.poll(t, 64, 16)
  assert.equal(failBridge.activeTicketCount, 0)

  // (c) cancelTicket on Pending ticket closes late bitmap, keeps activeHandleCount === 0, poll returns -4
  let resolvePending
  const pendingPromise = new Promise((r) => { resolvePending = r })
  const cancelBridge = createWebImageBridge(mem, {
    env: {
      Blob: class MockBlob { constructor(parts) { this.parts = parts } },
      createImageBitmap: () => pendingPromise,
    },
  })
  const tPending = cancelBridge.decodeAsync(16, 12, 0)
  const pendingRef = cancelBridge.getTicketPromise(tPending)
  assert.equal(cancelBridge.cancelTicket(tPending), WEB_PAL_OK)
  assert.equal(cancelBridge.poll(tPending, 64, 16), WEB_PAL_ERR_STALE_HANDLE)
  const lateBmp = { width: 64, height: 32, closed: 0, close() { this.closed++ } }
  resolvePending(lateBmp)
  await pendingRef
  assert.equal(lateBmp.closed, 1)
  assert.equal(cancelBridge.activeHandleCount, 0)
  assert.equal(cancelBridge.poll(tPending, 64, 16), WEB_PAL_ERR_STALE_HANDLE)

  // (d) Duplicate destroy(imageId) strictly returns -4 and never kills another Pending ticket sharing numeric ID
  let resolveSecond
  const secondPromise = new Promise((r) => { resolveSecond = r })
  let callNum = 0
  const isoBridge = createWebImageBridge(mem, {
    env: {
      Blob: class MockBlob { constructor(parts) { this.parts = parts } },
      createImageBitmap: () => {
        if (callNum++ === 0) return Promise.resolve({ width: 16, height: 16, close() {} })
        return secondPromise
      },
    },
  })
  const t1 = isoBridge.decodeAsync(16, 12, 0)
  await isoBridge.getTicketPromise(t1)
  assert.equal(isoBridge.poll(t1, 64, 16), WEB_PAL_OK)
  const imageId1 = new DataView(memory.buffer, 64, 16).getUint32(8, true)
  const t2 = isoBridge.decodeAsync(16, 12, 0) // pending ticket 2
  assert.equal(isoBridge.destroy(imageId1), WEB_PAL_OK)
  assert.equal(isoBridge.destroy(imageId1), WEB_PAL_ERR_STALE_HANDLE)
  // Calling destroy(t2) (not a valid imageId yet) must return STALE_HANDLE and leave pending t2 alive
  assert.equal(isoBridge.destroy(t2), WEB_PAL_ERR_STALE_HANDLE)
  assert.equal(isoBridge.poll(t2, 64, 16), WEB_PAL_PENDING)
  resolveSecond({ width: 24, height: 24, close() {} })
  await isoBridge.getTicketPromise(t2)
  assert.equal(isoBridge.poll(t2, 64, 16), WEB_PAL_OK)
})

test('createWebImageBridge.decodeAsync releases bitmap and gpuTexture on GPU upload errors with zero active handles', async () => {
  const memory = new WebAssembly.Memory({ initial: 1 })
  const mem = createWasmMemoryBridge(memory)
  new Uint8Array(memory.buffer, 16, 12).set([0x89, 0x50, 0x4e, 0x47, 0, 0, 0, 0, 0, 0, 0, 0])

  // Case 1: createGpuTexture throws -> bitmap must be closed
  let bitmapClosed1 = false
  const bridge1 = createWebImageBridge(mem, {
    env: {
      Blob: class MockBlob { constructor(parts) { this.parts = parts } },
      createImageBitmap: async () => ({ width: 32, height: 32, close() { bitmapClosed1 = true } }),
    },
    createGpuTexture: () => { throw new Error('OOM allocating texture') },
    gpuQueue: { copyExternalImageToTexture() {} },
  })
  const t1 = bridge1.decodeAsync(16, 12, 0)
  const rec1 = await bridge1.getTicketPromise(t1)
  assert.equal(rec1.state, ImageDecodeState.Failed)
  assert.equal(bitmapClosed1, true)
  assert.equal(bridge1.activeHandleCount, 0)

  // Case 2: copyExternalImageToTexture throws -> both gpuTexture.destroy() and bitmap.close() must run
  let bitmapClosed2 = false
  let textureDestroyed2 = false
  const bridge2 = createWebImageBridge(mem, {
    env: {
      Blob: class MockBlob { constructor(parts) { this.parts = parts } },
      createImageBitmap: async () => ({ width: 64, height: 64, close() { bitmapClosed2 = true } }),
    },
    createGpuTexture: () => ({ destroy() { textureDestroyed2 = true } }),
    gpuQueue: { copyExternalImageToTexture() { throw new Error('GPUDevice lost') } },
  })
  const t2 = bridge2.decodeAsync(16, 12, 0)
  const rec2 = await bridge2.getTicketPromise(t2)
  assert.equal(rec2.state, ImageDecodeState.Failed)
  assert.equal(bitmapClosed2, true)
  assert.equal(textureDestroyed2, true)
  assert.equal(bridge2.activeHandleCount, 0)
})

test('streamSubsetFont validates DETERMINISTIC_SUBSET_MAX_BYTES before committing FontFace to document.fonts', async () => {
  const fonts = new Set()
  class MockFontFace {
    constructor(family, src, desc) {
      this.family = family
      this.src = src
      this.desc = desc
      this.byteLength = src.includes('oversized')
        ? DETERMINISTIC_SUBSET_MAX_BYTES + 1
        : DETERMINISTIC_SUBSET_MAX_BYTES
    }
    async load() { return this }
  }
  const env = {
    FontFace: MockFontFace,
    document: { fonts },
  }
  const reg = createFontInstanceRegistry({ env })

  // Oversized shard 0 must fail with WEB_PAL_ERR_EXCEEDS_LIMIT and leave document.fonts untouched
  const bad = reg.streamSubsetFont('TooBig', 'https://example.test/oversized.woff2', 0)
  await bad.promise
  assert.equal(reg.pollStreamTicket(bad.ticket), WEB_PAL_ERR_EXCEEDS_LIMIT)
  assert.equal(fonts.size, 0)

  // Compliant shard 0 must succeed and add exactly 1 FontFace to document.fonts
  const ok = reg.streamSubsetFont('JustRight', 'https://example.test/ok.woff2', 0)
  await ok.promise
  assert.equal(reg.pollStreamTicket(ok.ticket), WEB_PAL_OK)
  assert.equal(fonts.size, 1)
})
