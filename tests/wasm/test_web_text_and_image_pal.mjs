import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import {
  ComplexScriptPolicy,
  DETERMINISTIC_SUBSET_MAX_BYTES,
  FontConsistencyTier,
  FontLoadState,
  GlyphAtlasFormat,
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
  createWebTextAndImagePal,
  segmentGraphemes,
  shapeParagraphHost,
} from '../../web/runtime/kova-ui-text-pal.mjs'
import {
  FONT_GRID_METRICS_BYTES,
  WEB_PAL_ERR_EXCEEDS_LIMIT,
  WEB_PAL_ERR_STALE_HANDLE,
  WEB_PAL_OK,
  WEB_PAL_PENDING,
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
