// /usr/bin/terser web/runtime/kova-ui-text-pal.src.mjs --module --compress --mangle -o web/runtime/kova-ui-text-pal.mjs
// 0KB Browser Host Text Measurement/Shaping, Dual LRU Glyph Atlas (R8 + RGBA8),
// Dual-Tier Font Consistency (HostSystemFont vs DeterministicSubsetFont), and
// createImageBitmap Async Media Bridge for kova:web_pal v1 (KOV-1615).

import {
  FONT_GRID_METRICS_BYTES,
  SHAPED_CELL_BYTES,
  WEB_PAL_ERR_EXCEEDS_LIMIT,
  WEB_PAL_ERR_INVALID_ARG,
  WEB_PAL_ERR_OUT_OF_BOUNDS,
  WEB_PAL_ERR_STALE_HANDLE,
  WEB_PAL_ERR_UNSUPPORTED,
  WEB_PAL_OK,
  WEB_PAL_PENDING,
  createWasmMemoryBridge,
} from './kova-ui-wasm-mem.mjs'

export const FontConsistencyTier = Object.freeze({
  HostSystemFont: 0,
  DeterministicSubsetFont: 1,
})

export const FontLoadState = Object.freeze({
  Idle: 0,
  Pending: 1,
  Ready: 2,
  Failed: 3,
})

export const GlyphAtlasFormat = Object.freeze({
  R8: 0,
  Rgba8: 1,
})

export const ComplexScriptPolicy = Object.freeze({
  CoreFastPathOnly: 0,
  HostNativeDylibFallback: 1,
  ExternalExtensionShaper: 2,
})

export const ImageDecodeState = Object.freeze({
  Pending: 0,
  Ready: 1,
  Failed: 2,
  Destroyed: 3,
})

export const DEFAULT_SYSTEM_FONT_STACK =
  'system-ui, -apple-system, "PingFang SC", "Microsoft YaHei", "Noto Sans CJK SC", "Segoe UI", "Apple Color Emoji", "Segoe UI Emoji", "Noto Color Emoji", sans-serif'

export const DEFAULT_MONO_FONT_STACK =
  'ui-monospace, "SF Mono", "JetBrains Mono", "Cascadia Mono", "Consolas", "PingFang SC", "Microsoft YaHei", "Noto Sans CJK SC", monospace'

export const PAL_LINE_METRICS_BYTES = 24
export const PAL_CLUSTER_CELL_BYTES = 28
export const PAL_INLINE_BOX_SPEC_BYTES = 16
export const PAL_RECT_BYTES = 16
export const PAL_GLYPH_UV_BYTES = 24
export const PAL_IMAGE_META_BYTES = 12
export const DETERMINISTIC_SUBSET_MAX_BYTES = 32767

const UTF8_ENC = new TextEncoder()
const UTF8_DEC_FATAL = new TextDecoder('utf-8', { fatal: true })
const FNV_OFFSET = 14695981039346656037n
const FNV_PRIME = 1099511628211n
const U64_MASK = 0xffffffffffffffffn

function fnv1aUpdate(h, byteVal) {
  return ((h ^ BigInt(byteVal & 0xff)) * FNV_PRIME) & U64_MASK
}

function fnv1aString(h, str) {
  const bytes = UTF8_ENC.encode(str || '')
  for (let i = 0; i < bytes.length; i++) h = fnv1aUpdate(h, bytes[i])
  return h
}

/**
 * 7-axis instance-scoped FNV-1a font cache key mirroring x/infra/text/text_pal.kova
 * `compute_pal_font_instance_key` (KOV-1579).
 */
export function computeFontInstanceKey(spec = {}) {
  const primary = String(spec.primaryFamily ?? spec.primary_family ?? DEFAULT_SYSTEM_FONT_STACK)
  const fallbacks = Array.isArray(spec.fallbacks) ? spec.fallbacks : []
  const sizePx = Number(spec.sizePx ?? spec.sizePt ?? spec.size_pt ?? 14)
  const dpiScale = Number(spec.dpiScale ?? spec.dpi_scale ?? 1)
  const weight = Number(spec.weight ?? 400) | 0
  const italic = Boolean(spec.italic)
  const features = String(spec.features ?? '')
  const policyGen = BigInt(spec.policyGeneration ?? spec.policy_generation ?? 0)

  let h = fnv1aString(FNV_OFFSET, primary)
  h = ((h ^ 0xffn) * FNV_PRIME) & U64_MASK
  for (let i = 0; i < fallbacks.length; i++) {
    h = fnv1aString(h, String(fallbacks[i]))
    h = ((h ^ BigInt(i + 1)) * FNV_PRIME) & U64_MASK
  }
  const qSize = BigInt(Math.max(0, Math.floor(sizePx * 64 + 0.5)))
  const qScale = BigInt(Math.max(0, Math.floor(dpiScale * 1024 + 0.5)))
  const styleWord = (BigInt(weight & 0xffff) << 1n) | (italic ? 1n : 0n)
  h = ((h ^ qSize) * FNV_PRIME) & U64_MASK
  h = ((h ^ qScale) * FNV_PRIME) & U64_MASK
  h = ((h ^ styleWord) * FNV_PRIME) & U64_MASK
  h = fnv1aString(h, features)
  h = ((h ^ policyGen) * FNV_PRIME) & U64_MASK
  return h === 0n ? 1n : h
}

export function buildCssFontString(spec = {}) {
  const italic = spec.italic ? 'italic ' : ''
  const weight = Number(spec.weight ?? 400) | 0
  const sizePx = Math.max(1, Number(spec.sizePx ?? spec.sizePt ?? 14))
  const family = spec.primaryFamily || (spec.monospace ? DEFAULT_MONO_FONT_STACK : DEFAULT_SYSTEM_FONT_STACK)
  const fallbacks = Array.isArray(spec.fallbacks) && spec.fallbacks.length > 0
    ? ', ' + spec.fallbacks.join(', ')
    : ''
  return `${italic}${weight} ${sizePx}px ${family}${fallbacks}`
}

/**
 * Mirror of x/ui/text_shaper.kova `requires_complex_or_bidi_shaping` (KOV-1611).
 */
export function requiresComplexOrBidiShaping(cp) {
  if (cp < 0x0590) return false
  if (cp >= 0x0590 && cp <= 0x08ff) return true // Hebrew, Arabic, Syriac, etc.
  if (cp >= 0x0900 && cp <= 0x109f) return true // Indic, Thai, Lao, Tibetan, Myanmar
  if ((cp >= 0x1700 && cp <= 0x17ff) || (cp >= 0x1900 && cp <= 0x1aaf)) return true
  if (cp === 0x061c || cp === 0x200f || (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069)) return true
  if ((cp >= 0xfb1d && cp <= 0xfdff) || (cp >= 0xfe70 && cp <= 0xfeff)) return true
  if ((cp >= 0x10800 && cp <= 0x10fff) || (cp >= 0x1e800 && cp <= 0x1eeff)) return true
  return false
}

export function isEastAsianWide(cp) {
  if (cp < 0x1100) return false
  if ((cp >= 0x1100 && cp <= 0x115f) || (cp >= 0x2e80 && cp <= 0xa4cf)) return true
  if ((cp >= 0xac00 && cp <= 0xd7a3) || (cp >= 0xf900 && cp <= 0xfaff)) return true
  if ((cp >= 0xfe10 && cp <= 0xfe6f) || (cp >= 0xff01 && cp <= 0xff60) || (cp >= 0xffe0 && cp <= 0xffe6)) return true
  if (cp >= 0x20000 && cp <= 0x3fffd) return true
  return false
}

export function isColorEmojiCluster(cluster) {
  if (!cluster) return false
  if (cluster.includes('\u200d') || cluster.includes('\ufe0f') || cluster.includes('\u20e3')) {
    for (const ch of cluster) {
      const cp = ch.codePointAt(0)
      if ((cp >= 0x1f000 && cp <= 0x1faff) || (cp >= 0x2600 && cp <= 0x27bf) || (cp >= 0x1f1e6 && cp <= 0x1f1ff)) {
        return true
      }
    }
  }
  const first = cluster.codePointAt(0)
  if ((first >= 0x1f300 && first <= 0x1faff) || (first >= 0x1f1e6 && first <= 0x1f1ff)) return true
  if (first >= 0x2600 && first <= 0x27bf && !cluster.includes('\ufe0e')) return true
  return false
}

function isGraphemeExtenderCp(cp, prevWasZwj) {
  if (prevWasZwj) return true
  if (cp === 0x200d || (cp >= 0xfe00 && cp <= 0xfe0f) || cp === 0x20e3) return true
  if ((cp >= 0x0300 && cp <= 0x036f) || (cp >= 0x1ab0 && cp <= 0x1aff) || (cp >= 0x1dc0 && cp <= 0x1dff)) return true
  if ((cp >= 0x20d0 && cp <= 0x20ff) || (cp >= 0xfe20 && cp <= 0xfe2f)) return true
  if (cp >= 0x1f3fb && cp <= 0x1f3ff) return true
  return false
}

const SHARED_SEGMENTER =
  typeof Intl !== 'undefined' && typeof Intl.Segmenter === 'function'
    ? new Intl.Segmenter(undefined, { granularity: 'grapheme' })
    : null

/**
 * UAX #29 grapheme cluster segmentation with UTF-8 and UTF-16 offsets,
 * preserving ZWJ compound Emoji, NFD combining marks, and CJK wide flags.
 */
export function segmentGraphemes(text) {
  if (!text) return []
  const rawSegments = []
  if (SHARED_SEGMENTER) {
    for (const seg of SHARED_SEGMENTER.segment(text)) {
      rawSegments.push({ text: seg.segment, utf16Start: seg.index, utf16End: seg.index + seg.segment.length })
    }
  } else {
    let i = 0
    while (i < text.length) {
      const start = i
      let cp = text.codePointAt(i)
      i += cp > 0xffff ? 2 : 1
      if (cp === 0x0d && i < text.length && text.charCodeAt(i) === 0x0a) {
        i += 1
      } else {
        let prevZwj = cp === 0x200d
        while (i < text.length) {
          const nextCp = text.codePointAt(i)
          if (!isGraphemeExtenderCp(nextCp, prevZwj)) break
          i += nextCp > 0xffff ? 2 : 1
          prevZwj = nextCp === 0x200d
        }
      }
      rawSegments.push({ text: text.slice(start, i), utf16Start: start, utf16End: i })
    }
  }

  let utf8Cursor = 0
  const out = new Array(rawSegments.length)
  for (let idx = 0; idx < rawSegments.length; idx++) {
    const seg = rawSegments[idx]
    const byteLen = UTF8_ENC.encode(seg.text).length
    const firstCp = seg.text.codePointAt(0) ?? 0
    let isComplex = false
    for (const ch of seg.text) {
      if (requiresComplexOrBidiShaping(ch.codePointAt(0))) {
        isComplex = true
        break
      }
    }
    const isEmoji = isColorEmojiCluster(seg.text)
    const isWide = isEmoji || isEastAsianWide(firstCp)
    out[idx] = {
      text: seg.text,
      utf8Start: utf8Cursor,
      utf8End: utf8Cursor + byteLen,
      utf16Start: seg.utf16Start,
      utf16End: seg.utf16End,
      firstCodePoint: firstCp,
      isEmoji,
      isWide,
      isComplex,
    }
    utf8Cursor += byteLen
  }
  return out
}

/**
 * UAX #14 simplified line-break opportunity matching x/infra/text/unicode_font_fallback.kova.
 */
export function allowsUax14BreakBetween(prevCp, nextCp) {
  if (prevCp === 10 || prevCp === 32 || prevCp === 9 || prevCp === 45) return true
  if (
    nextCp === 0x3001 ||
    nextCp === 0x3002 ||
    nextCp === 0xff0c ||
    nextCp === 0xff09 ||
    nextCp === 0x300b ||
    nextCp === 0xff1b ||
    nextCp === 0xff1a
  ) {
    return false
  }
  return isEastAsianWide(prevCp) || isEastAsianWide(nextCp)
}

/**
 * Create an OffscreenCanvas 2D measurement/raster surface, falling back to a hidden
 * HTMLCanvasElement if OffscreenCanvas is unavailable, or a deterministic headless fallback.
 */
export function createHostCanvasSurface(env = globalThis, width = 256, height = 256) {
  if (typeof env?.OffscreenCanvas === 'function') {
    const canvas = new env.OffscreenCanvas(width, height)
    const ctx = canvas.getContext('2d')
    if (ctx) return { kind: 'offscreen', canvas, ctx }
  }
  if (typeof env?.document?.createElement === 'function') {
    const canvas = env.document.createElement('canvas')
    canvas.width = width
    canvas.height = height
    if (canvas.style) {
      canvas.style.position = 'fixed'
      canvas.style.left = '-99999px'
      canvas.style.top = '-99999px'
      canvas.style.visibility = 'hidden'
      canvas.style.pointerEvents = 'none'
    }
    const ctx = canvas.getContext?.('2d')
    if (ctx) return { kind: 'hidden_canvas', canvas, ctx }
  }
  // Headless deterministic fallback (Node test / SSR without DOM canvas)
  let currentFont = `14px ${DEFAULT_SYSTEM_FONT_STACK}`
  const parsePx = () => {
    const m = /(\d+(?:\.\d+)?)px/.exec(currentFont)
    return m ? Number(m[1]) : 14
  }
  const fallbackCtx = {
    get font() {
      return currentFont
    },
    set font(v) {
      currentFont = String(v)
    },
    textBaseline: 'alphabetic',
    fillStyle: '#000',
    setTransform() {},
    clearRect() {},
    fillText() {},
    measureText(str) {
      const px = parsePx()
      let w = 0
      const segs = segmentGraphemes(String(str ?? ''))
      for (let i = 0; i < segs.length; i++) {
        const s = segs[i]
        if (s.firstCodePoint === 10 || s.firstCodePoint === 13) continue
        if (s.isEmoji) w += px * 1.15
        else if (s.isWide) w += px * 1.0
        else if (s.isComplex) w += px * 0.65
        else if (s.firstCodePoint === 32) w += px * 0.33
        else w += px * 0.56
      }
      return {
        width: w,
        actualBoundingBoxAscent: px * 0.82,
        actualBoundingBoxDescent: px * 0.22,
      }
    },
    getImageData(_x, _y, w, h) {
      const data = new Uint8ClampedArray(Math.max(1, w) * Math.max(1, h) * 4)
      for (let i = 3; i < data.length; i += 4) data[i] = 255
      return { width: w, height: h, data }
    },
  }
  return { kind: 'headless_fallback', canvas: { width, height }, ctx: fallbackCtx }
}

/**
 * Measure a text run via host Canvas2D/OffscreenCanvas `measureText`.
 */
export function measureTextWithHost(surface, text, fontCss, sizePx = 14) {
  const ctx = surface.ctx
  ctx.font = fontCss
  const m = ctx.measureText(text)
  const width = Number.isFinite(m.width) ? m.width : 0
  const ascent =
    Number.isFinite(m.actualBoundingBoxAscent) && m.actualBoundingBoxAscent > 0
      ? m.actualBoundingBoxAscent
      : sizePx * 0.8
  const descent =
    Number.isFinite(m.actualBoundingBoxDescent) && m.actualBoundingBoxDescent >= 0
      ? m.actualBoundingBoxDescent
      : sizePx * 0.2
  return { width, ascent, descent }
}

/**
 * Shelf-packed LRU Glyph Atlas supporting dual formats:
 * - R8 grayscale (Latin/CJK/monochrome glyphs)
 * - RGBA8 color Emoji (ZWJ sequences, pictographs, flags)
 */
export function createDualGlyphAtlas(options = {}) {
  const width = options.width ?? 512
  const height = options.height ?? 512
  const gutterPx = options.gutterPx ?? 1
  const maxEntriesPerFormat = options.maxEntriesPerFormat ?? 256
  const surface = options.surface ?? createHostCanvasSurface(options.env ?? globalThis, 128, 128)
  const gpuQueue = options.gpuQueue ?? options.gpuDevice?.queue ?? null
  const gpuTextures = options.gpuTextures ?? null
  const createGpuTexture =
    typeof options.createGpuTexture === 'function'
      ? options.createGpuTexture
      : options.gpuDevice && typeof options.gpuDevice.createTexture === 'function'
        ? (format, w, h, pageGeneration) =>
            options.gpuDevice.createTexture({
              label: `kova-glyph-atlas-${format === GlyphAtlasFormat.Rgba8 ? 'rgba8' : 'r8'}-p${pageGeneration}`,
              size: { width: w, height: h },
              format: format === GlyphAtlasFormat.Rgba8 ? 'rgba8unorm' : 'r8unorm',
              usage: 0x04 | 0x02 | 0x10,
            })
        : null
  const canCopyToGpu = Boolean(gpuQueue && typeof gpuQueue.copyExternalImageToTexture === 'function')

  function allocateInitialGpuTexture(format) {
    if (!canCopyToGpu) return { texture: null, owned: false }
    if (gpuTextures?.[format]) return { texture: gpuTextures[format], owned: false }
    if (createGpuTexture) {
      const tex = createGpuTexture(format, width, height, 1)
      return { texture: tex ?? null, owned: Boolean(tex) }
    }
    return { texture: null, owned: false }
  }

  function makePage(format, pageGeneration, gpuTexture = null, ownsGpuTexture = false) {
    return {
      format,
      pageGeneration,
      width,
      height,
      gutterPx,
      cursorX: gutterPx,
      cursorY: gutterPx,
      shelfHeight: 0,
      gpuTexture: gpuTexture ?? null,
      ownsGpuTexture: Boolean(gpuTexture && ownsGpuTexture),
      pixels: gpuTexture ? null : new Uint8Array(width * height * (format === GlyphAtlasFormat.Rgba8 ? 4 : 1)),
      retired: false,
    }
  }

  function makePlane(format) {
    const { texture: initialTex, owned: initialOwned } = allocateInitialGpuTexture(format)
    const initialPage = makePage(format, 1, initialTex, initialOwned)
    const pages = new Map([[1, initialPage]])
    const plane = {
      format,
      width,
      height,
      gutterPx,
      pageGeneration: 1,
      uploadEpoch: 0,
      hits: 0,
      misses: 0,
      evictions: 0,
      rasterizations: 0,
      rolloverRefusals: 0,
      pendingRollover: false,
      activePage: initialPage,
      pages,
      // Tracks pageGenerations whose UVs were returned during the active frame.
      inFramePages: new Set(),
      // Map preserves insertion order; delete+set implements O(1) LRU promotion.
      lru: new Map(),
      get cursorX() {
        return this.activePage.cursorX
      },
      set cursorX(v) {
        this.activePage.cursorX = v
      },
      get cursorY() {
        return this.activePage.cursorY
      },
      set cursorY(v) {
        this.activePage.cursorY = v
      },
      get shelfHeight() {
        return this.activePage.shelfHeight
      },
      set shelfHeight(v) {
        this.activePage.shelfHeight = v
      },
      get pixels() {
        return this.activePage.pixels
      },
      get gpuTexture() {
        return this.activePage.gpuTexture
      },
    }
    return plane
  }

  const planes = {
    [GlyphAtlasFormat.R8]: makePlane(GlyphAtlasFormat.R8),
    [GlyphAtlasFormat.Rgba8]: makePlane(GlyphAtlasFormat.Rgba8),
  }

  function releasePage(plane, page) {
    plane.pages.delete(page.pageGeneration)
    if (
      page.ownsGpuTexture &&
      page.gpuTexture &&
      page.gpuTexture !== plane.activePage?.gpuTexture &&
      typeof page.gpuTexture.destroy === 'function'
    ) {
      page.gpuTexture.destroy()
    }
  }

  function flushRetiredPages(plane) {
    for (const [gen, page] of plane.pages.entries()) {
      if (gen !== plane.pageGeneration) {
        releasePage(plane, page)
      }
    }
  }

  function endFrame() {
    for (const fmt of [GlyphAtlasFormat.R8, GlyphAtlasFormat.Rgba8]) {
      const plane = planes[fmt]
      plane.inFramePages.clear()
      flushRetiredPages(plane)
      if (plane.pendingRollover) {
        plane.pendingRollover = false
        rolloverPlanePage(plane)
      }
    }
  }

  function beginFrame() {
    endFrame()
  }

  function rolloverPlanePage(plane) {
    const prevPage = plane.activePage
    const hasActiveInFrameUv = plane.inFramePages.has(prevPage.pageGeneration)
    const nextGen = plane.pageGeneration + 1
    const usingGpu = Boolean(canCopyToGpu && prevPage.gpuTexture)

    let nextPage
    if (usingGpu) {
      if (createGpuTexture) {
        const nextTex = createGpuTexture(plane.format, plane.width, plane.height, nextGen)
        if (!nextTex) {
          plane.rolloverRefusals += 1
          return false
        }
        nextPage = makePage(plane.format, nextGen, nextTex, true)
      } else {
        // Fixed single GPU texture: refuse in-place reset while current frame still holds active UVs.
        if (hasActiveInFrameUv) {
          plane.pendingRollover = true
          plane.rolloverRefusals += 1
          return false
        }
        nextPage = makePage(plane.format, nextGen, prevPage.gpuTexture, false)
      }
    } else {
      // CPU fallback mirrors GPU page rollover: allocate a fresh backing buffer so
      // previous-page UVs remain intact until the frame completes.
      nextPage = makePage(plane.format, nextGen, null, false)
    }

    if (plane.lru.size > 0) {
      plane.evictions += plane.lru.size
      plane.lru.clear()
    }

    plane.pageGeneration = nextGen
    plane.activePage = nextPage
    plane.pages.set(nextGen, nextPage)

    prevPage.retired = true
    if (!hasActiveInFrameUv) {
      releasePage(plane, prevPage)
    }
    return true
  }

  function evictOldest(plane) {
    const oldestKey = plane.lru.keys().next().value
    if (oldestKey === undefined) return false
    plane.lru.delete(oldestKey)
    plane.evictions += 1
    return true
  }

  function makeEntryKey(fontCacheKey, cluster, sizeQ6, dprQ6) {
    return `${String(fontCacheKey)}|${sizeQ6}|${dprQ6}|${cluster}`
  }

  function rasterizeAndPack(fontCacheKey, cluster, fontCss, sizePx, dpr = 1, forceFormat = null) {
    const format =
      forceFormat !== null && forceFormat !== undefined
        ? forceFormat
        : isColorEmojiCluster(cluster)
          ? GlyphAtlasFormat.Rgba8
          : GlyphAtlasFormat.R8
    const plane = planes[format]
    const safeDpr = Number.isFinite(dpr) && dpr > 0 ? dpr : 1
    const safeSizePx = Number.isFinite(sizePx) && sizePx > 0 ? sizePx : 14
    const sizeQ6 = Math.max(1, Math.floor(safeSizePx * 64 + 0.5))
    const dprQ6 = Math.max(1, Math.floor(safeDpr * 64 + 0.5))
    const key = makeEntryKey(fontCacheKey, cluster, sizeQ6, dprQ6)

    const existing = plane.lru.get(key)
    if (existing) {
      if (existing.atlasPage === plane.pageGeneration) {
        plane.lru.delete(key)
        plane.lru.set(key, existing)
        plane.hits += 1
        plane.inFramePages.add(existing.atlasPage)
        return { ...existing, cacheHit: true }
      }
      plane.lru.delete(key)
    }

    const metrics = measureTextWithHost(surface, cluster, fontCss, safeSizePx)
    const padLogical = 1
    const logicalW = Math.max(1, Math.ceil(metrics.width) + padLogical * 2)
    const logicalH = Math.max(1, Math.ceil(metrics.ascent + metrics.descent) + padLogical * 2)
    const logicalBaselineY = Math.ceil(metrics.ascent) + padLogical
    const glyphW = Math.max(1, Math.min(plane.width - plane.gutterPx * 2, Math.ceil(logicalW * safeDpr)))
    const glyphH = Math.max(1, Math.min(plane.height - plane.gutterPx * 2, Math.ceil(logicalH * safeDpr)))

    const paddedW = glyphW + plane.gutterPx
    const paddedH = glyphH + plane.gutterPx

    // Compute shelf placement before mutating any state so a refused rollover
    // leaves cursors, LRU entries, and active-frame texture contents untouched.
    let targetPage = plane.activePage
    let packX = targetPage.cursorX
    let packY = targetPage.cursorY
    let nextShelfHeight = targetPage.shelfHeight
    if (packX + paddedW > plane.width) {
      packY += nextShelfHeight
      packX = plane.gutterPx
      nextShelfHeight = 0
    }
    const needsRollover = packY + paddedH > plane.height
    if (needsRollover) {
      if (!rolloverPlanePage(plane)) return null
      targetPage = plane.activePage
      packX = targetPage.cursorX
      packY = targetPage.cursorY
      nextShelfHeight = targetPage.shelfHeight
    } else {
      // Enforce LRU entry cap without reclaiming shelf coordinates.
      while (plane.lru.size >= maxEntriesPerFormat) {
        evictOldest(plane)
      }
    }

    // Ensure scratch canvas covers glyph dimensions before fillText / GPU copy
    const canvas = surface.canvas
    if (canvas) {
      if (!(canvas.width >= glyphW)) canvas.width = glyphW
      if (!(canvas.height >= glyphH)) canvas.height = glyphH
    }

    // On-demand rasterization onto scratch OffscreenCanvas / hidden <canvas>;
    // clear in physical pixels, then apply DPR transform so font size, tile
    // dimensions, and baseline coordinates share the same logical coordinate space.
    const ctx = surface.ctx
    const hasSetTransform = typeof ctx.setTransform === 'function'
    if (hasSetTransform) ctx.setTransform(1, 0, 0, 1, 0, 0)
    ctx.clearRect(0, 0, glyphW, glyphH)
    if (hasSetTransform) ctx.setTransform(safeDpr, 0, 0, safeDpr, 0, 0)
    ctx.font = fontCss
    ctx.textBaseline = 'alphabetic'
    ctx.fillStyle = '#ffffff'
    ctx.fillText(cluster, padLogical, logicalBaselineY)
    if (hasSetTransform) ctx.setTransform(1, 0, 0, 1, 0, 0)

    const x = packX
    const y = packY
    targetPage.cursorX = packX + paddedW
    targetPage.cursorY = packY
    targetPage.shelfHeight = paddedH > nextShelfHeight ? paddedH : nextShelfHeight
    plane.misses += 1
    plane.rasterizations += 1
    plane.uploadEpoch += 1
    plane.inFramePages.add(targetPage.pageGeneration)

    if (canCopyToGpu && targetPage.gpuTexture) {
      gpuQueue.copyExternalImageToTexture(
        { source: surface.canvas, origin: { x: 0, y: 0 } },
        { texture: targetPage.gpuTexture, origin: { x, y } },
        { width: glyphW, height: glyphH },
      )
    } else if (targetPage.pixels && typeof ctx.getImageData === 'function') {
      const img = ctx.getImageData(0, 0, glyphW, glyphH)
      if (format === GlyphAtlasFormat.R8) {
        for (let row = 0; row < glyphH; row++) {
          for (let col = 0; col < glyphW; col++) {
            const alpha = img.data[(row * glyphW + col) * 4 + 3]
            targetPage.pixels[(y + row) * plane.width + (x + col)] = alpha
          }
        }
      } else {
        for (let row = 0; row < glyphH; row++) {
          const srcOff = row * glyphW * 4
          const dstOff = ((y + row) * plane.width + x) * 4
          targetPage.pixels.set(img.data.subarray(srcOff, srcOff + glyphW * 4), dstOff)
        }
      }
    }

    const entry = {
      fontCacheKey: String(fontCacheKey),
      cluster,
      format,
      atlasPage: targetPage.pageGeneration,
      gpuTexture: targetPage.gpuTexture,
      x,
      y,
      w: glyphW,
      h: glyphH,
      dpr: safeDpr,
      logicalW: glyphW / safeDpr,
      logicalH: glyphH / safeDpr,
      baselineY: logicalBaselineY,
      baselinePx: logicalBaselineY * safeDpr,
      advance: metrics.width,
      ascent: metrics.ascent,
      descent: metrics.descent,
    }
    plane.lru.set(key, entry)
    return { ...entry, cacheHit: false }
  }

  /**
   * Instance-scoped invalidation: evicts ONLY entries belonging to `fontCacheKey`
   * without touching sibling FontInstance entries.
   */
  function invalidateFontKey(fontCacheKey) {
    const target = String(fontCacheKey)
    let removed = 0
    for (const fmt of [GlyphAtlasFormat.R8, GlyphAtlasFormat.Rgba8]) {
      const plane = planes[fmt]
      for (const [k, entry] of plane.lru.entries()) {
        if (entry.fontCacheKey === target) {
          plane.lru.delete(k)
          removed += 1
        }
      }
      if (removed > 0) plane.uploadEpoch += 1
    }
    return removed
  }

  function getPage(format, pageGeneration = null) {
    const plane = planes[format]
    if (!plane) return null
    const gen = pageGeneration === null || pageGeneration === undefined ? plane.pageGeneration : pageGeneration
    return plane.pages.get(gen) ?? null
  }

  function getPageTexture(format, pageGeneration = null) {
    return getPage(format, pageGeneration)?.gpuTexture ?? null
  }

  function stats() {
    const r8 = planes[GlyphAtlasFormat.R8]
    const rgba8 = planes[GlyphAtlasFormat.Rgba8]
    return {
      r8: {
        entries: r8.lru.size,
        hits: r8.hits,
        misses: r8.misses,
        evictions: r8.evictions,
        rasterizations: r8.rasterizations,
        pageGeneration: r8.pageGeneration,
        uploadEpoch: r8.uploadEpoch,
        livePages: r8.pages.size,
        retiredPages: Math.max(0, r8.pages.size - 1),
        rolloverRefusals: r8.rolloverRefusals,
      },
      rgba8: {
        entries: rgba8.lru.size,
        hits: rgba8.hits,
        misses: rgba8.misses,
        evictions: rgba8.evictions,
        rasterizations: rgba8.rasterizations,
        pageGeneration: rgba8.pageGeneration,
        uploadEpoch: rgba8.uploadEpoch,
        livePages: rgba8.pages.size,
        retiredPages: Math.max(0, rgba8.pages.size - 1),
        rolloverRefusals: rgba8.rolloverRefusals,
      },
    }
  }

  return {
    rasterizeAndPack,
    invalidateFontKey,
    beginFrame,
    endFrame,
    getPage,
    getPageTexture,
    stats,
    planes,
  }
}

/**
 * Paragraph shaper & hit-testing mirroring x/ui/paragraph_shaper.kova (`PalLineMetricsC`,
 * `PalClusterCellC`, `InlineBoxSpec`, `StrutMetrics`, `CaretHit`, `selection_rects`).
 */
export function shapeParagraphHost(options) {
  const text = String(options.text ?? '')
  const maxWidth =
    Number.isFinite(options.maxWidth) && options.maxWidth > 0 ? options.maxWidth : Number.POSITIVE_INFINITY
  const boxes = Array.isArray(options.boxes) ? [...options.boxes].sort((a, b) => a.byte_offset - b.byte_offset) : []
  const strut = options.strut ?? { enabled: false, minAscent: 0, minDescent: 0 }
  const sizePx = Math.max(1, Number(options.sizePx ?? 14))
  const fontCss = options.fontCss ?? buildCssFontString({ sizePx })
  const surface = options.surface ?? createHostCanvasSurface(options.env ?? globalThis)
  const complexPolicy = options.complexPolicy ?? ComplexScriptPolicy.HostNativeDylibFallback
  const onComplexSpan = options.onComplexSpan ?? null

  const graphemes = segmentGraphemes(text)
  const items = []
  let boxIdx = 0
  let utf8Total = UTF8_ENC.encode(text).length
  let complexSlowPathCalls = 0

  for (let gi = 0; gi < graphemes.length; gi++) {
    const g = graphemes[gi]
    while (boxIdx < boxes.length && boxes[boxIdx].byte_offset <= g.utf8Start) {
      items.push({
        kind: 'box',
        boxIndex: boxIdx,
        utf16Start: g.utf16Start,
        utf16End: g.utf16Start,
        width: boxes[boxIdx].width,
        ascent: boxes[boxIdx].ascent,
        descent: boxes[boxIdx].descent,
      })
      boxIdx += 1
    }
    const isNewline = g.text === '\n' || g.text === '\r\n' || g.text === '\r'
    if (isNewline) {
      items.push({
        kind: 'newline',
        utf16Start: g.utf16Start,
        utf16End: g.utf16End,
        width: 0,
        ascent: sizePx * 0.8,
        descent: sizePx * 0.2,
        firstCodePoint: g.firstCodePoint,
      })
      continue
    }
    let m
    if (g.isComplex && complexPolicy === ComplexScriptPolicy.HostNativeDylibFallback) {
      complexSlowPathCalls += 1
      m = onComplexSpan ? onComplexSpan(g.text, fontCss, sizePx) : measureTextWithHost(surface, g.text, fontCss, sizePx)
    } else {
      m = measureTextWithHost(surface, g.text, fontCss, sizePx)
    }
    items.push({
      kind: 'cluster',
      text: g.text,
      utf16Start: g.utf16Start,
      utf16End: g.utf16End,
      width: m.width,
      ascent: m.ascent,
      descent: m.descent,
      firstCodePoint: g.firstCodePoint,
      isEmoji: g.isEmoji,
      isWide: g.isWide,
      isComplex: g.isComplex,
    })
  }
  while (boxIdx < boxes.length) {
    items.push({
      kind: 'box',
      boxIndex: boxIdx,
      utf16Start: text.length,
      utf16End: text.length,
      width: boxes[boxIdx].width,
      ascent: boxes[boxIdx].ascent,
      descent: boxes[boxIdx].descent,
    })
    boxIdx += 1
  }

  // Greedy UAX #14 line wrapping keeping inline boxes & grapheme clusters atomic
  const rawLines = []
  let curLine = []
  let curLineStartUtf16 = 0
  let curWidth = 0
  let lastBreakIdx = -1
  let endedWithNewline = false

  for (let i = 0; i < items.length; i++) {
    const it = items[i]
    if (it.kind === 'newline') {
      rawLines.push({ items: curLine, utf16Start: curLineStartUtf16 })
      curLine = []
      curLineStartUtf16 = it.utf16End
      curWidth = 0
      lastBreakIdx = -1
      endedWithNewline = true
      continue
    }
    if (curLine.length > 0 && curWidth + it.width > maxWidth) {
      if (lastBreakIdx > 0) {
        rawLines.push({ items: curLine.slice(0, lastBreakIdx), utf16Start: curLineStartUtf16 })
        const tail = curLine.slice(lastBreakIdx)
        curLine = tail
        curLineStartUtf16 = tail.length > 0 ? tail[0].utf16Start : it.utf16Start
        curWidth = tail.reduce((acc, x) => acc + x.width, 0)
        lastBreakIdx = -1
      } else {
        rawLines.push({ items: curLine, utf16Start: curLineStartUtf16 })
        curLine = []
        curLineStartUtf16 = it.utf16Start
        curWidth = 0
        lastBreakIdx = -1
      }
    }
    curLine.push(it)
    endedWithNewline = false
    curWidth += it.width
    const next = items[i + 1]
    if (next && next.kind !== 'newline') {
      const canBreak =
        it.kind === 'box' ||
        next.kind === 'box' ||
        allowsUax14BreakBetween(it.firstCodePoint ?? 0, next.firstCodePoint ?? 0)
      if (canBreak) lastBreakIdx = curLine.length
    }
  }
  if (curLine.length > 0 || rawLines.length === 0 || endedWithNewline) {
    rawLines.push({ items: curLine, utf16Start: curLineStartUtf16 })
  }

  const lines = []
  const cells = []
  const boxRects = new Array(boxes.length)
  let yCursor = 0
  let boundsW = 0

  for (let li = 0; li < rawLines.length; li++) {
    const rawLine = rawLines[li]
    const lineItems = rawLine.items
    let lineAsc = sizePx * 0.8
    let lineDesc = sizePx * 0.2
    let xCursor = 0
    let u16Start = lineItems.length > 0 ? lineItems[0].utf16Start : rawLine.utf16Start
    let u16End = lineItems.length > 0 ? lineItems[lineItems.length - 1].utf16End : rawLine.utf16Start

    for (let j = 0; j < lineItems.length; j++) {
      const it = lineItems[j]
      if (it.ascent > lineAsc) lineAsc = it.ascent
      if (it.descent > lineDesc) lineDesc = it.descent
    }
    if (strut.enabled) {
      if (strut.minAscent > lineAsc) lineAsc = strut.minAscent
      if (strut.minDescent > lineDesc) lineDesc = strut.minDescent
    }
    const baseline = yCursor + lineAsc
    yCursor = baseline + lineDesc

    for (let j = 0; j < lineItems.length; j++) {
      const it = lineItems[j]
      const leadX = xCursor
      const trailX = xCursor + it.width
      cells.push({
        utf16_start: it.utf16Start,
        utf16_end: it.utf16End,
        line_index: li,
        leading_x: leadX,
        trailing_x: trailX,
        ascent: it.ascent,
        descent: it.descent,
      })
      if (it.kind === 'box') {
        boxRects[it.boxIndex] = {
          x: leadX,
          y: baseline - it.ascent,
          w: it.width,
          h: it.ascent + it.descent,
        }
      }
      xCursor = trailX
    }
    if (xCursor > boundsW) boundsW = xCursor
    lines.push({
      utf16_start: u16Start,
      utf16_end: u16End,
      baseline,
      ascent: lineAsc,
      descent: lineDesc,
      width: xCursor,
    })
  }

  function hitTest(x, y) {
    let lineIdx = lines.length - 1
    for (let i = 0; i < lines.length; i++) {
      if (y < lines[i].baseline + lines[i].descent) {
        lineIdx = i
        break
      }
    }
    if (lineIdx < 0) lineIdx = 0
    const ln0 = lines[lineIdx]
    let hit = { utf16_offset: ln0.utf16_start, trailing_affinity: false, line_index: lineIdx, cell_index: 0xffffffff }
    let bestDist = Infinity
    let insideHit = false
    for (let ci = 0; ci < cells.length; ci++) {
      const c = cells[ci]
      if (c.line_index !== lineIdx) continue
      const dTrail = Math.abs(x - c.trailing_x)
      const dLead = Math.abs(x - c.leading_x)
      const trailing = dTrail < dLead
      const curDist = trailing ? dTrail : dLead
      const lo = Math.min(c.leading_x, c.trailing_x)
      const hi = Math.max(c.leading_x, c.trailing_x)
      const inside = x > lo && x < hi
      if (curDist < bestDist || (curDist === bestDist && inside && !insideHit)) {
        bestDist = curDist
        insideHit = inside
        const aff = c.utf16_start === c.utf16_end ? !trailing : trailing
        hit = {
          utf16_offset: trailing ? c.utf16_end : c.utf16_start,
          trailing_affinity: aff,
          line_index: lineIdx,
          cell_index: ci,
        }
      }
    }
    return hit
  }

  function caretMetrics(utf16Offset, trailingAffinity = false, lineIndex = 0xffffffff) {
    const off = Math.min(Math.max(0, utf16Offset), text.length)
    for (let ci = 0; ci < cells.length; ci++) {
      const c = cells[ci]
      if (lineIndex !== 0xffffffff && c.line_index !== lineIndex) continue
      if (c.utf16_start < off && off < c.utf16_end) {
        const ln = lines[c.line_index]
        const x = trailingAffinity ? c.trailing_x : c.leading_x
        return { rect: { x, y: ln.baseline - ln.ascent, w: 1, h: ln.ascent + ln.descent }, baseline: ln.baseline, ascent: ln.ascent, descent: ln.descent }
      }
      if (c.utf16_start === off && !trailingAffinity) {
        const ln = lines[c.line_index]
        return { rect: { x: c.leading_x, y: ln.baseline - ln.ascent, w: 1, h: ln.ascent + ln.descent }, baseline: ln.baseline, ascent: ln.ascent, descent: ln.descent }
      }
      if (c.utf16_end === off && trailingAffinity) {
        const ln = lines[c.line_index]
        return { rect: { x: c.trailing_x, y: ln.baseline - ln.ascent, w: 1, h: ln.ascent + ln.descent }, baseline: ln.baseline, ascent: ln.ascent, descent: ln.descent }
      }
    }
    let fallbackLi = lines.length - 1
    if (lineIndex !== 0xffffffff && lineIndex < lines.length) {
      fallbackLi = lineIndex
    } else {
      for (let i = 0; i < lines.length; i++) {
        if (lines[i].utf16_end >= off) {
          fallbackLi = i
          break
        }
      }
    }
    const ln = lines[fallbackLi]
    return { rect: { x: ln.width, y: ln.baseline - ln.ascent, w: 1, h: ln.ascent + ln.descent }, baseline: ln.baseline, ascent: ln.ascent, descent: ln.descent }
  }

  function selectionRects(utf16Start, utf16End) {
    if (utf16Start >= utf16End) return []
    const perLine = new Map()
    for (let ci = 0; ci < cells.length; ci++) {
      const c = cells[ci]
      if (c.utf16_end > utf16Start && c.utf16_start < utf16End) {
        const w = Math.abs(c.trailing_x - c.leading_x)
        if (w <= 0) continue
        const ln = lines[c.line_index]
        const list = perLine.get(c.line_index) ?? []
        list.push({
          x: Math.min(c.leading_x, c.trailing_x),
          y: ln.baseline - c.ascent,
          w,
          h: c.ascent + c.descent,
        })
        perLine.set(c.line_index, list)
      }
    }
    const out = []
    for (const rects of perLine.values()) {
      rects.sort((a, b) => a.x - b.x)
      for (const r of rects) {
        const prev = out[out.length - 1]
        if (prev && Math.abs(prev.y - r.y) < 0.001 && Math.abs(prev.h - r.h) < 0.001 && r.x <= prev.x + prev.w + 0.001) {
          prev.w = Math.max(prev.w, r.x + r.w - prev.x)
        } else {
          out.push({ ...r })
        }
      }
    }
    return out
  }

  return {
    utf8Length: utf8Total,
    utf16Length: text.length,
    boundsW,
    boundsH: yCursor,
    lines,
    cells,
    boxRects,
    complexSlowPathCalls,
    hitTest,
    caretMetrics,
    selectionRects,
  }
}

/**
 * Dual-tier FontInstance registry (HostSystemFont vs DeterministicSubsetFont)
 * with non-blocking FontFace streaming and instance-scoped FontInstance.reconfigure (KOV-1579).
 */
export function createFontInstanceRegistry(options = {}) {
  const env = options.env ?? globalThis
  const atlas = options.atlas ?? createDualGlyphAtlas({ env })
  const surface = options.surface ?? createHostCanvasSurface(env)
  const maxParagraphCacheEntries =
    Number.isInteger(options.maxParagraphCacheEntries) && options.maxParagraphCacheEntries > 0
      ? options.maxParagraphCacheEntries
      : 256
  const maxStreamTickets =
    Number.isInteger(options.maxStreamTickets) && options.maxStreamTickets > 0
      ? options.maxStreamTickets
      : 256
  const instances = new Map()
  const streamTickets = new Map()
  let nextInstanceId = 1
  let nextFontTicket = 1
  let totalDownloadedFontBytes = 0

  function pruneStreamTickets(limit = maxStreamTickets, keepTicket = null) {
    if (streamTickets.size <= limit) return
    for (const [k, rec] of streamTickets.entries()) {
      if (streamTickets.size <= limit) break
      if (k === keepTicket || rec.state === FontLoadState.Pending) continue
      streamTickets.delete(k)
    }
  }

  function createInstance(spec = {}) {
    const id = nextInstanceId++
    const tier = spec.tier ?? FontConsistencyTier.HostSystemFont
    const sizePt = Number(spec.sizePt ?? spec.sizePx ?? 14)
    const dpiScale = Number(spec.dpiScale ?? 1)
    const primaryFamily =
      spec.primaryFamily ??
      (spec.monospace ? DEFAULT_MONO_FONT_STACK : DEFAULT_SYSTEM_FONT_STACK)
    const normalizedSpec = {
      primaryFamily,
      fallbacks: Array.isArray(spec.fallbacks) ? [...spec.fallbacks] : [],
      sizePt,
      sizePx: sizePt,
      dpiScale,
      weight: Number(spec.weight ?? 400),
      italic: Boolean(spec.italic),
      features: String(spec.features ?? ''),
      policyGeneration: Number(spec.policyGeneration ?? 0),
      monospace: Boolean(spec.monospace),
    }
    const strut = spec.strut ?? {
      enabled: true,
      minAscent: sizePt * 0.85,
      minDescent: sizePt * 0.25,
    }
    const cacheKey = computeFontInstanceKey(normalizedSpec)
    const inst = {
      id,
      tier,
      loadState: tier === FontConsistencyTier.HostSystemFont ? FontLoadState.Ready : FontLoadState.Idle,
      spec: normalizedSpec,
      activeFamily: primaryFamily,
      targetSubsetFamily: spec.subsetFamily ?? null,
      subsetUrl: spec.subsetUrl ?? null,
      strut,
      cacheKey,
      instanceGeneration: 1,
      maxParagraphCacheEntries:
        Number.isInteger(spec.maxParagraphCacheEntries) && spec.maxParagraphCacheEntries > 0
          ? spec.maxParagraphCacheEntries
          : maxParagraphCacheEntries,
      paragraphCache: new Map(),
      cacheHits: 0,
      cacheMisses: 0,
      reflowCount: 0,
      downloadedBytes: 0,
      listeners: new Set(),
    }
    instances.set(id, inst)
    return inst
  }

  function getInstance(id) {
    return instances.get(id) ?? null
  }

  function onReflow(id, fn) {
    const inst = instances.get(id)
    if (!inst) return () => {}
    inst.listeners.add(fn)
    return () => inst.listeners.delete(fn)
  }

  /**
   * Instance-scoped `FontInstance.reconfigure`: updates ONLY `id`, invalidates its
   * paragraph cache and Glyph Atlas entries, bumps `instanceGeneration`, and never
   * touches sibling FontInstance caches.
   */
  function reconfigure(id, patch = {}) {
    const inst = instances.get(id)
    if (!inst) return null
    const prevKey = inst.cacheKey
    const retiredParagraphs = inst.paragraphCache.size
    inst.spec = {
      ...inst.spec,
      ...patch,
      sizePx: patch.sizePx ?? patch.sizePt ?? inst.spec.sizePx,
      sizePt: patch.sizePt ?? patch.sizePx ?? inst.spec.sizePt,
    }
    if (patch.primaryFamily) inst.activeFamily = patch.primaryFamily
    if (patch.strut) inst.strut = { ...inst.strut, ...patch.strut }
    inst.cacheKey = computeFontInstanceKey(inst.spec)
    inst.instanceGeneration += 1
    inst.paragraphCache.clear()
    const evictedAtlasEntries = atlas.invalidateFontKey(prevKey)
    inst.reflowCount += 1

    const invalidation = {
      instanceId: id,
      previousKey: prevKey,
      newKey: inst.cacheKey,
      newInstanceGeneration: inst.instanceGeneration,
      retiredCacheEntries: retiredParagraphs + evictedAtlasEntries,
      evictedAtlasEntries,
    }
    for (const fn of inst.listeners) fn(invalidation, inst)
    return invalidation
  }

  function shapeForInstance(id, text, opts = {}) {
    const inst = instances.get(id)
    if (!inst) throw new Error(`unknown FontInstance ${id}`)
    const maxW = opts.maxWidth ?? Number.POSITIVE_INFINITY
    const boxSig = JSON.stringify(opts.boxes ?? [])
    const cacheKey = `${inst.cacheKey}|${inst.instanceGeneration}|${maxW}|${boxSig}|${text}`
    const hit = inst.paragraphCache.get(cacheKey)
    if (hit) {
      inst.paragraphCache.delete(cacheKey)
      inst.paragraphCache.set(cacheKey, hit)
      inst.cacheHits += 1
      return { ...hit, cacheHit: true }
    }
    inst.cacheMisses += 1
    const fontCss = buildCssFontString({ ...inst.spec, primaryFamily: inst.activeFamily })
    const shaped = shapeParagraphHost({
      text,
      boxes: opts.boxes,
      maxWidth: maxW,
      strut: opts.strut ?? inst.strut,
      sizePx: inst.spec.sizePx,
      fontCss,
      surface,
      complexPolicy: opts.complexPolicy ?? ComplexScriptPolicy.HostNativeDylibFallback,
      onComplexSpan: opts.onComplexSpan,
    })
    while (inst.paragraphCache.size >= inst.maxParagraphCacheEntries) {
      const oldestKey = inst.paragraphCache.keys().next().value
      if (oldestKey === undefined) break
      inst.paragraphCache.delete(oldestKey)
    }
    inst.paragraphCache.set(cacheKey, shaped)
    return { ...shaped, cacheHit: false }
  }

  /**
   * Non-blocking `.woff2` subset load via FontFace API for `DeterministicSubsetFont`.
   * Renders immediately with HostSystemFont while pending; once loaded, invokes
   * instance-scoped `reconfigure(instanceId, ...)` automatically.
   */
  function streamSubsetFont(family, url, shardTagId = 0, targetInstanceId = null) {
    const ticket = nextFontTicket++
    const rec = {
      ticket,
      family,
      url,
      shardTagId,
      targetInstanceId,
      state: FontLoadState.Pending,
      errorCode: WEB_PAL_PENDING,
      downloadedBytes: 0,
      promise: null,
    }
    pruneStreamTickets(maxStreamTickets - 1)
    streamTickets.set(ticket, rec)
    const targetInst = targetInstanceId !== null ? instances.get(targetInstanceId) : null
    if (targetInst) {
      targetInst.tier = FontConsistencyTier.DeterministicSubsetFont
      targetInst.targetSubsetFamily = family
      targetInst.subsetUrl = url
      targetInst.loadState = FontLoadState.Pending
    }

    const FontFaceCtor = env?.FontFace
    if (typeof FontFaceCtor !== 'function') {
      rec.state = FontLoadState.Failed
      rec.errorCode = WEB_PAL_ERR_UNSUPPORTED
      if (targetInst) targetInst.loadState = FontLoadState.Failed
      pruneStreamTickets(maxStreamTickets, ticket)
      return rec
    }

    const src = url.startsWith('url(') ? url : `url(${url}) format("woff2")`
    const face = new FontFaceCtor(family, src, { display: 'swap' })
    rec.promise = Promise.resolve(face.load())
      .then((loadedFace) => {
        const bytes = Number(loadedFace?.byteLength ?? loadedFace?.size ?? 0)
        if (shardTagId === 0 && bytes > DETERMINISTIC_SUBSET_MAX_BYTES) {
          rec.state = FontLoadState.Failed
          rec.errorCode = WEB_PAL_ERR_EXCEEDS_LIMIT
          if (targetInst) targetInst.loadState = FontLoadState.Failed
          pruneStreamTickets(maxStreamTickets, ticket)
          return rec
        }
        if (env?.document?.fonts?.add) env.document.fonts.add(loadedFace)
        rec.downloadedBytes = bytes
        totalDownloadedFontBytes += bytes
        rec.state = FontLoadState.Ready
        rec.errorCode = WEB_PAL_OK
        if (targetInst) {
          targetInst.downloadedBytes += bytes
          targetInst.loadState = FontLoadState.Ready
          reconfigure(targetInst.id, {
            primaryFamily: family,
            policyGeneration: targetInst.spec.policyGeneration + 1,
          })
        }
        pruneStreamTickets(maxStreamTickets, ticket)
        return rec
      })
      .catch(() => {
        rec.state = FontLoadState.Failed
        rec.errorCode = WEB_PAL_ERR_INVALID_ARG
        if (targetInst) targetInst.loadState = FontLoadState.Failed
        pruneStreamTickets(maxStreamTickets, ticket)
        return rec
      })
    return rec
  }

  function pollStreamTicket(ticket) {
    const rec = streamTickets.get(ticket)
    if (!rec) return WEB_PAL_ERR_STALE_HANDLE
    return rec.errorCode
  }

  function getDownloadedFontBytes() {
    return totalDownloadedFontBytes
  }

  return {
    createInstance,
    getInstance,
    onReflow,
    reconfigure,
    shapeForInstance,
    streamSubsetFont,
    pollStreamTicket,
    getDownloadedFontBytes,
    get streamTicketCount() {
      return streamTickets.size
    },
    atlas,
    surface,
  }
}

/**
 * Browser Native Async Image Hardware-Decode Bridge (`fetch` + `createImageBitmap`).
 * Zero libpng/libwebp C deps in Wasm and zero bulk RGBA linear-memory roundtrip copies.
 */
export function createWebImageBridge(memBridge, options = {}) {
  const env = options.env ?? globalThis
  const gpuQueue = options.gpuQueue ?? null
  const createGpuTexture = options.createGpuTexture ?? null
  const maxFailedTickets =
    Number.isInteger(options.maxFailedTickets) && options.maxFailedTickets > 0
      ? options.maxFailedTickets
      : 64
  const tickets = new Map()
  const handles = new Map()
  const ticketByImageId = new Map()
  let nextTicketId = 1
  let nextImageId = 1
  let generationCounter = 1
  let rgbaLinearMemoryCopyBytes = 0

  function pruneFailedTickets() {
    let failed = 0
    for (const rec of tickets.values()) {
      if (rec.state === ImageDecodeState.Failed) failed++
    }
    if (failed <= maxFailedTickets) return
    for (const [k, rec] of tickets.entries()) {
      if (failed <= maxFailedTickets) break
      if (rec.state === ImageDecodeState.Failed) {
        tickets.delete(k)
        failed--
      }
    }
  }

  function sniffMime(bytes, urlHint = '') {
    if (bytes && bytes.length >= 12) {
      if (bytes[0] === 0x89 && bytes[1] === 0x50 && bytes[2] === 0x4e && bytes[3] === 0x47) return 'image/png'
      if (bytes[0] === 0xff && bytes[1] === 0xd8 && bytes[2] === 0xff) return 'image/jpeg'
      if (
        bytes[0] === 0x52 && bytes[1] === 0x49 && bytes[2] === 0x46 && bytes[3] === 0x46 &&
        bytes[8] === 0x57 && bytes[9] === 0x45 && bytes[10] === 0x42 && bytes[11] === 0x50
      ) return 'image/webp'
      if (bytes[4] === 0x66 && bytes[5] === 0x74 && bytes[6] === 0x79 && bytes[7] === 0x70) return 'image/avif'
    }
    const lower = String(urlHint).toLowerCase()
    if (lower.endsWith('.png')) return 'image/png'
    if (lower.endsWith('.jpg') || lower.endsWith('.jpeg')) return 'image/jpeg'
    if (lower.endsWith('.webp')) return 'image/webp'
    if (lower.endsWith('.avif')) return 'image/avif'
    return 'application/octet-stream'
  }

  function decodeAsync(srcPtr, srcLen, isUrl) {
    if (typeof env?.createImageBitmap !== 'function') return WEB_PAL_ERR_UNSUPPORTED
    let url = null
    let rawBytes = null
    if (isUrl) {
      const r = memBridge.readUtf8(srcPtr, srcLen)
      if (!r.ok) return r.code
      if (!r.text) return WEB_PAL_ERR_INVALID_ARG
      url = r.text
    } else {
      const r = memBridge.readBytesCopy(srcPtr, srcLen)
      if (!r.ok) return r.code
      if (!r.bytes || r.bytes.byteLength === 0) return WEB_PAL_ERR_INVALID_ARG
      rawBytes = r.bytes
    }

    const ticket = nextTicketId++
    const rec = {
      ticket,
      state: ImageDecodeState.Pending,
      errorCode: WEB_PAL_PENDING,
      imageId: 0,
      generation: 0,
      width: 0,
      height: 0,
      mimeType: sniffMime(rawBytes, url || ''),
      promise: null,
    }
    tickets.set(ticket, rec)

    const BlobCtor = env.Blob ?? globalThis.Blob
    const startDecode = isUrl
      ? Promise.resolve().then(() => {
          if (typeof env.fetch !== 'function') throw new Error('fetch unsupported')
          return env.fetch(url)
        }).then((resp) => {
          if (!resp || resp.ok === false) throw new Error('fetch failed')
          return resp.blob()
        })
      : Promise.resolve(new BlobCtor([rawBytes], { type: rec.mimeType }))

    rec.promise = startDecode
      .then((blob) => env.createImageBitmap(blob))
      .then((bitmap) => {
        if (rec.state === ImageDecodeState.Destroyed) {
          bitmap?.close?.()
          return rec
        }
        const imageId = nextImageId++
        const generation = generationCounter++
        const w = (bitmap.width >>> 0) || 1
        const h = (bitmap.height >>> 0) || 1
        let gpuTexture = null
        try {
          if (gpuQueue && createGpuTexture && typeof gpuQueue.copyExternalImageToTexture === 'function') {
            gpuTexture = createGpuTexture(w, h)
            gpuQueue.copyExternalImageToTexture({ source: bitmap }, { texture: gpuTexture }, { width: w, height: h })
          }
        } catch (err) {
          try { gpuTexture?.destroy?.() } catch {}
          try { bitmap?.close?.() } catch {}
          throw err
        }
        const handle = {
          imageId,
          generation,
          width: w,
          height: h,
          mimeType: rec.mimeType,
          bitmap,
          gpuTexture,
          state: ImageDecodeState.Ready,
        }
        handles.set(imageId, handle)
        ticketByImageId.set(imageId, ticket)
        rec.imageId = imageId
        rec.generation = generation
        rec.width = w
        rec.height = h
        rec.state = ImageDecodeState.Ready
        rec.errorCode = WEB_PAL_OK
        return rec
      })
      .catch(() => {
        if (rec.state === ImageDecodeState.Destroyed) return rec
        rec.state = ImageDecodeState.Failed
        rec.errorCode = WEB_PAL_ERR_INVALID_ARG
        pruneFailedTickets()
        return rec
      })

    return ticket
  }

  function poll(imageTicket, outMetaPtr, outMetaCap) {
    const rec = tickets.get(imageTicket)
    if (!rec || rec.state === ImageDecodeState.Destroyed) return WEB_PAL_ERR_STALE_HANDLE
    if (rec.state === ImageDecodeState.Pending) return WEB_PAL_PENDING
    if (rec.state !== ImageDecodeState.Ready) {
      const code = rec.errorCode
      tickets.delete(imageTicket)
      return code
    }
    if (!Number.isInteger(outMetaCap) || outMetaCap < PAL_IMAGE_META_BYTES) return WEB_PAL_ERR_OUT_OF_BOUNDS
    const writeLen = outMetaCap >= 16 ? 16 : PAL_IMAGE_META_BYTES
    const slice = memBridge.validateSlice(outMetaPtr, writeLen)
    if (!slice.ok) return slice.code
    // Fresh DataView over current wasmMemory.buffer (memory.grow-safe)
    const view = new DataView(slice.buffer, slice.offset, writeLen)
    view.setUint32(0, rec.width >>> 0, true)
    view.setUint32(4, rec.height >>> 0, true)
    view.setUint32(8, rec.imageId >>> 0, true)
    if (writeLen >= 16) view.setUint32(12, rec.generation >>> 0, true)
    return WEB_PAL_OK
  }

  function destroy(imageId) {
    const h = handles.get(imageId)
    if (!h) return WEB_PAL_ERR_STALE_HANDLE
    h.state = ImageDecodeState.Destroyed
    h.bitmap?.close?.()
    h.gpuTexture?.destroy?.()
    handles.delete(imageId)
    const ticket = ticketByImageId.get(imageId)
    if (ticket !== undefined) {
      const rec = tickets.get(ticket)
      if (rec) rec.state = ImageDecodeState.Destroyed
      tickets.delete(ticket)
      ticketByImageId.delete(imageId)
    }
    return WEB_PAL_OK
  }

  function getHandle(imageId) {
    const h = handles.get(imageId)
    return h && h.state === ImageDecodeState.Ready ? h : null
  }

  function cancelTicket(ticket) {
    const rec = tickets.get(ticket)
    if (!rec) return WEB_PAL_ERR_STALE_HANDLE
    if (rec.state === ImageDecodeState.Ready) return destroy(rec.imageId)
    rec.state = ImageDecodeState.Destroyed
    tickets.delete(ticket)
    return WEB_PAL_OK
  }

  function getTicketPromise(ticket) {
    return tickets.get(ticket)?.promise ?? null
  }

  return {
    decodeAsync,
    poll,
    destroy,
    cancelTicket,
    getHandle,
    getTicketPromise,
    get rgbaLinearMemoryCopyBytes() {
      return rgbaLinearMemoryCopyBytes
    },
    get activeHandleCount() {
      return handles.size
    },
    get activeTicketCount() {
      return tickets.size
    },
  }
}

/**
 * Full `kova:web_pal` v1 font_text + image import surface backed by memory.grow-safe
 * DataView reads/writes, Dual LRU Glyph Atlas, Dual-Tier Font Registry, and ImageBitmap bridge.
 */
export function createWebTextAndImagePal(memorySrc, options = {}) {
  const env = options.env ?? globalThis
  const mem = createWasmMemoryBridge(memorySrc)
  const surface = options.surface ?? createHostCanvasSurface(env)
  const atlas = options.atlas ?? createDualGlyphAtlas({ env, surface, ...options.atlasOptions })
  const fonts = options.fonts ?? createFontInstanceRegistry({ env, atlas, surface })
  const images = createWebImageBridge(mem, { env, ...options.imageOptions })
  const fontCssByKey = new Map()
  let frameOpen = false

  // Hosts must call beginFrame before submitting raster work and endFrame after
  // the corresponding surface presentation. endFrame is the ownership boundary
  // that retires pages and destroys GPU textures owned by this PAL.
  function beginFrame() {
    atlas.beginFrame?.()
    frameOpen = true
  }

  function endFrame() {
    atlas.endFrame?.()
    frameOpen = false
  }

  function resolveCssForKey(fontCacheKey, fallbackSizePx = 14) {
    return fontCssByKey.get(String(fontCacheKey)) ?? buildCssFontString({ sizePx: fallbackSizePx })
  }

  const imports = {
    web_pal_font_query_grid_metrics(
      fontCacheKey,
      familyPtr,
      familyLen,
      sizePx,
      _dpr,
      weightAndFlags,
      outMetricsPtr,
      outMetricsCap,
    ) {
      if (outMetricsCap < FONT_GRID_METRICS_BYTES) return WEB_PAL_ERR_OUT_OF_BOUNDS
      const famRes = mem.readUtf8(familyPtr, familyLen)
      if (!famRes.ok) return famRes.code
      const weight = (weightAndFlags & 0xffff) || 400
      const italic = (weightAndFlags & 0x10000) !== 0
      const css = buildCssFontString({
        primaryFamily: famRes.text || DEFAULT_SYSTEM_FONT_STACK,
        sizePx,
        weight,
        italic,
      })
      fontCssByKey.set(String(fontCacheKey), css)
      const m = measureTextWithHost(surface, 'M', css, sizePx)
      const cellHeight = Math.max(sizePx * 1.2, m.ascent + m.descent)
      const wr = mem.writeFontGridMetrics(outMetricsPtr, outMetricsCap, {
        cellWidth: m.width,
        cellHeight,
        ascent: m.ascent,
        descent: m.descent,
        lineGap: Math.max(0, cellHeight - (m.ascent + m.descent)),
        underlineOffset: -Math.max(1, m.descent * 0.5),
      })
      return wr.ok ? WEB_PAL_OK : wr.code
    },

    web_pal_font_measure_clusters(
      fontCacheKey,
      utf8Ptr,
      utf8Len,
      clusterEndsPtr,
      clusterCount,
      outAdvancesPtr,
      outAdvancesCount,
    ) {
      if (
        !Number.isInteger(clusterCount) ||
        clusterCount < 0 ||
        !Number.isInteger(outAdvancesCount) ||
        outAdvancesCount < clusterCount
      ) {
        return WEB_PAL_ERR_OUT_OF_BOUNDS
      }
      const rawRes = mem.readBytesCopy(utf8Ptr, utf8Len)
      if (!rawRes.ok) return rawRes.code
      const fullBytes = rawRes.bytes
      try {
        UTF8_DEC_FATAL.decode(fullBytes)
      } catch {
        return WEB_PAL_ERR_INVALID_ARG
      }
      const endsRes = mem.readU32ArrayCopy(clusterEndsPtr, clusterCount)
      if (!endsRes.ok) return endsRes.code
      const ends = endsRes.values
      const clusters = new Array(clusterCount)
      let prevEnd = 0
      for (let i = 0; i < clusterCount; i++) {
        const end = ends[i] >>> 0
        if (end <= prevEnd || end > fullBytes.length) return WEB_PAL_ERR_INVALID_ARG
        try {
          clusters[i] = UTF8_DEC_FATAL.decode(fullBytes.subarray(prevEnd, end))
        } catch {
          return WEB_PAL_ERR_INVALID_ARG
        }
        prevEnd = end
      }
      const css = resolveCssForKey(fontCacheKey, 14)
      const advances = new Float32Array(clusterCount)
      for (let i = 0; i < clusterCount; i++) {
        advances[i] = measureTextWithHost(surface, clusters[i], css, 14).width
      }
      const wr = mem.writeF32Array(outAdvancesPtr, outAdvancesCount, advances)
      return wr.ok ? clusterCount : wr.code
    },

    web_pal_font_shape_complex_span(fontCacheKey, utf8Ptr, utf8Len, _direction, outCellsPtr, outCellsCap) {
      const textRes = mem.readUtf8(utf8Ptr, utf8Len)
      if (!textRes.ok) return textRes.code
      const css = resolveCssForKey(fontCacheKey, 14)
      const shaped = shapeParagraphHost({
        text: textRes.text,
        fontCss: css,
        surface,
        complexPolicy: ComplexScriptPolicy.HostNativeDylibFallback,
      })
      if (shaped.cells.length > outCellsCap) return WEB_PAL_ERR_OUT_OF_BOUNDS
      const needBytes = shaped.cells.length * SHAPED_CELL_BYTES
      const slice = mem.validateSlice(outCellsPtr, needBytes)
      if (!slice.ok) return slice.code
      const view = new DataView(slice.buffer, slice.offset, needBytes)
      for (let i = 0; i < shaped.cells.length; i++) {
        const b = i * PAL_CLUSTER_CELL_BYTES
        const c = shaped.cells[i]
        view.setUint32(b, c.utf16_start >>> 0, true)
        view.setUint32(b + 4, c.utf16_end >>> 0, true)
        view.setUint32(b + 8, c.line_index >>> 0, true)
        view.setFloat32(b + 12, c.leading_x, true)
        view.setFloat32(b + 16, c.trailing_x, true)
        view.setFloat32(b + 20, c.ascent, true)
        view.setFloat32(b + 24, c.descent, true)
      }
      return shaped.cells.length
    },

    web_pal_font_raster_glyph_atlas(
      _surfaceHandle,
      fontCacheKey,
      utf8Ptr,
      utf8Len,
      sizePx,
      dpr,
      outUvPtr,
      outUvCap,
    ) {
      if (!Number.isInteger(outUvCap) || outUvCap < PAL_GLYPH_UV_BYTES) return WEB_PAL_ERR_OUT_OF_BOUNDS
      if (!Number.isFinite(sizePx) || sizePx <= 0 || !Number.isFinite(dpr) || dpr <= 0) {
        return WEB_PAL_ERR_INVALID_ARG
      }
      const preSlice = mem.validateSlice(outUvPtr, PAL_GLYPH_UV_BYTES)
      if (!preSlice.ok) return preSlice.code
      const textRes = mem.readUtf8(utf8Ptr, utf8Len)
      if (!textRes.ok) return textRes.code
      const css = resolveCssForKey(fontCacheKey, sizePx)
      const packed = atlas.rasterizeAndPack(fontCacheKey, textRes.text, css, sizePx, dpr)
      if (!packed) return WEB_PAL_ERR_EXCEEDS_LIMIT
      const slice = mem.validateSlice(outUvPtr, PAL_GLYPH_UV_BYTES)
      if (!slice.ok) return slice.code
      const view = new DataView(slice.buffer, slice.offset, PAL_GLYPH_UV_BYTES)
      view.setUint32(0, packed.atlasPage >>> 0, true)
      view.setUint32(4, packed.format >>> 0, true)
      view.setUint32(8, packed.x >>> 0, true)
      view.setUint32(12, packed.y >>> 0, true)
      view.setUint32(16, packed.w >>> 0, true)
      view.setUint32(20, packed.h >>> 0, true)
      return WEB_PAL_OK
    },

    web_pal_font_stream_subset(familyPtr, familyLen, urlPtr, urlLen, shardTagId) {
      const fam = mem.readUtf8(familyPtr, familyLen)
      if (!fam.ok) return fam.code
      const url = mem.readUtf8(urlPtr, urlLen)
      if (!url.ok) return url.code
      if (!fam.text || !url.text) return WEB_PAL_ERR_INVALID_ARG
      const rec = fonts.streamSubsetFont(fam.text, url.text, shardTagId >>> 0, null)
      return rec.ticket
    },

    web_pal_font_stream_poll(fontTicket) {
      return fonts.pollStreamTicket(fontTicket)
    },

    web_pal_image_decode_async(srcPtr, srcLen, isUrl) {
      return images.decodeAsync(srcPtr, srcLen, isUrl)
    },

    web_pal_image_poll(imageTicket, outMetaPtr, outMetaCap) {
      return images.poll(imageTicket, outMetaPtr, outMetaCap)
    },

    web_pal_image_destroy(imageId) {
      return images.destroy(imageId)
    },
  }

  /**
   * Direct bridge for x/infra/text/text_pal.kova `kova_pal_measure_canvas_text`.
   */
  function kova_pal_measure_canvas_text(
    utf8Ptr,
    utf8Len,
    familyPtr,
    familyLen,
    fontSize,
    _tabularNums,
    outWPtr,
    outAscPtr,
    outDescPtr,
  ) {
    const t = mem.readUtf8(utf8Ptr, utf8Len)
    const f = mem.readUtf8(familyPtr, familyLen)
    if (!t.ok || !f.ok) return false
    const css = buildCssFontString({ primaryFamily: f.text || DEFAULT_SYSTEM_FONT_STACK, sizePx: fontSize })
    const m = measureTextWithHost(surface, t.text, css, fontSize)
    const w = mem.writeF32Array(outWPtr, 1, [m.width])
    const a = mem.writeF32Array(outAscPtr, 1, [m.ascent])
    const d = mem.writeF32Array(outDescPtr, 1, [m.descent])
    return w.ok && a.ok && d.ok
  }

  /**
   * Direct bridge for x/infra/text/text_pal.kova `kova_pal_shape_paragraph`.
   * Reads UTF-8, 24-byte TextSpan records, and 16-byte InlineBoxSpec records via fresh
   * DataView(memory.buffer), shapes via OffscreenCanvas/Canvas2D + UAX #14/#29, and writes
   * PalLineMetricsC (24B), PalClusterCellC (28B), PalRectC (16B), and PalShapedParagraphC (40B).
   */
  function kova_pal_shape_paragraph(
    utf8Ptr,
    utf8Len,
    spansPtr,
    spanCount,
    boxesPtr,
    boxCount,
    maxWidth,
    deterministic,
    outShapedPtr,
    outBuffers = {},
  ) {
    if (!Number.isInteger(spanCount) || spanCount < 0 || !Number.isInteger(boxCount) || boxCount < 0) {
      return false
    }
    const bufs = outBuffers && typeof outBuffers === 'object' ? outBuffers : {}
    const tRes = mem.readUtf8(utf8Ptr, utf8Len)
    if (!tRes.ok) return false

    let sizePx = 14
    let weight = 400
    let italic = false
    if (spanCount > 0) {
      const sSlice = mem.validateSlice(spansPtr, spanCount * 24)
      if (!sSlice.ok) return false
      const sv = new DataView(sSlice.buffer, sSlice.offset, sSlice.length)
      sizePx = sv.getFloat32(12, true) || 14
      weight = sv.getUint32(16, true) || 400
      italic = (sv.getUint32(20, true) & 1) !== 0
    }

    const boxes = []
    if (boxCount > 0) {
      const bSlice = mem.validateSlice(boxesPtr, boxCount * PAL_INLINE_BOX_SPEC_BYTES)
      if (!bSlice.ok) return false
      const bv = new DataView(bSlice.buffer, bSlice.offset, bSlice.length)
      for (let i = 0; i < boxCount; i++) {
        const off = i * PAL_INLINE_BOX_SPEC_BYTES
        boxes.push({
          byte_offset: bv.getUint32(off, true),
          width: bv.getFloat32(off + 4, true),
          ascent: bv.getFloat32(off + 8, true),
          descent: bv.getFloat32(off + 12, true),
        })
      }
    }

    const fontCss = buildCssFontString({
      primaryFamily: deterministic ? DEFAULT_MONO_FONT_STACK : DEFAULT_SYSTEM_FONT_STACK,
      sizePx,
      weight,
      italic,
    })
    const shaped = shapeParagraphHost({
      text: tRes.text,
      boxes,
      maxWidth,
      sizePx,
      fontCss,
      surface,
      strut: bufs.strut,
      complexPolicy: ComplexScriptPolicy.HostNativeDylibFallback,
    })

    const linesPtr = bufs.linesPtr ?? 0
    const cellsPtr = bufs.cellsPtr ?? 0
    const boxesOutPtr = bufs.boxesPtr ?? 0
    const linesCap = bufs.linesCap
    const cellsCap = bufs.cellsCap
    const boxesCap = bufs.boxesCap

    if (
      (linesCap !== undefined && (!Number.isInteger(linesCap) || linesCap < 0 || shaped.lines.length > linesCap)) ||
      (cellsCap !== undefined && (!Number.isInteger(cellsCap) || cellsCap < 0 || shaped.cells.length > cellsCap)) ||
      (boxesCap !== undefined && (!Number.isInteger(boxesCap) || boxesCap < 0 || shaped.boxRects.length > boxesCap))
    ) {
      return false
    }

    const linesNeedCount = linesCap !== undefined ? linesCap : shaped.lines.length
    const cellsNeedCount = cellsCap !== undefined ? cellsCap : shaped.cells.length
    const boxesNeedCount = boxesCap !== undefined ? boxesCap : shaped.boxRects.length

    let lSlice = null
    if (linesPtr && linesNeedCount > 0) {
      lSlice = mem.validateSlice(linesPtr, linesNeedCount * PAL_LINE_METRICS_BYTES)
      if (!lSlice.ok) return false
    }

    let cSlice = null
    if (cellsPtr && cellsNeedCount > 0) {
      cSlice = mem.validateSlice(cellsPtr, cellsNeedCount * PAL_CLUSTER_CELL_BYTES)
      if (!cSlice.ok) return false
    }

    let rSlice = null
    if (boxesOutPtr && boxesNeedCount > 0) {
      rSlice = mem.validateSlice(boxesOutPtr, boxesNeedCount * PAL_RECT_BYTES)
      if (!rSlice.ok) return false
    }

    const outSlice = mem.validateSlice(outShapedPtr, 40)
    if (!outSlice.ok) return false

    if (lSlice && shaped.lines.length > 0) {
      const lv = new DataView(lSlice.buffer, lSlice.offset, shaped.lines.length * PAL_LINE_METRICS_BYTES)
      for (let i = 0; i < shaped.lines.length; i++) {
        const off = i * PAL_LINE_METRICS_BYTES
        const ln = shaped.lines[i]
        lv.setUint32(off, ln.utf16_start >>> 0, true)
        lv.setUint32(off + 4, ln.utf16_end >>> 0, true)
        lv.setFloat32(off + 8, ln.baseline, true)
        lv.setFloat32(off + 12, ln.ascent, true)
        lv.setFloat32(off + 16, ln.descent, true)
        lv.setFloat32(off + 20, ln.width, true)
      }
    }

    if (cSlice && shaped.cells.length > 0) {
      const cv = new DataView(cSlice.buffer, cSlice.offset, shaped.cells.length * PAL_CLUSTER_CELL_BYTES)
      for (let i = 0; i < shaped.cells.length; i++) {
        const off = i * PAL_CLUSTER_CELL_BYTES
        const c = shaped.cells[i]
        cv.setUint32(off, c.utf16_start >>> 0, true)
        cv.setUint32(off + 4, c.utf16_end >>> 0, true)
        cv.setUint32(off + 8, c.line_index >>> 0, true)
        cv.setFloat32(off + 12, c.leading_x, true)
        cv.setFloat32(off + 16, c.trailing_x, true)
        cv.setFloat32(off + 20, c.ascent, true)
        cv.setFloat32(off + 24, c.descent, true)
      }
    }

    if (rSlice && shaped.boxRects.length > 0) {
      const rv = new DataView(rSlice.buffer, rSlice.offset, shaped.boxRects.length * PAL_RECT_BYTES)
      for (let i = 0; i < shaped.boxRects.length; i++) {
        const off = i * PAL_RECT_BYTES
        const r = shaped.boxRects[i]
        rv.setFloat32(off, r.x, true)
        rv.setFloat32(off + 4, r.y, true)
        rv.setFloat32(off + 8, r.w, true)
        rv.setFloat32(off + 12, r.h, true)
      }
    }

    const ov = new DataView(outSlice.buffer, outSlice.offset, 40)
    ov.setFloat32(0, shaped.boundsW, true)
    ov.setFloat32(4, shaped.boundsH, true)
    ov.setUint32(8, shaped.lines.length >>> 0, true)
    ov.setUint32(12, shaped.cells.length >>> 0, true)
    ov.setUint32(16, shaped.boxRects.length >>> 0, true)
    ov.setUint32(20, 0, true)
    ov.setUint32(24, linesPtr >>> 0, true)
    ov.setUint32(28, cellsPtr >>> 0, true)
    ov.setUint32(32, boxesOutPtr >>> 0, true)
    ov.setUint32(36, 0, true)
    return true
  }

  return {
    imports,
    kova_pal_measure_canvas_text,
    kova_pal_shape_paragraph,
    beginFrame,
    endFrame,
    get frameOpen() { return frameOpen },
    shapeParagraphHost: (opts) => shapeParagraphHost({ surface, ...opts }),
    mem,
    surface,
    atlas,
    fonts,
    images,
  }
}
