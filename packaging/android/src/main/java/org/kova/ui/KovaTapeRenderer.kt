package org.kova.ui

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.ImageDecoder
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RadialGradient
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.RenderEffect
import android.graphics.RenderNode
import android.graphics.Shader
import android.graphics.Typeface
import android.os.Build
import android.text.Layout
import android.text.StaticLayout
import android.text.TextPaint
import android.text.TextUtils
import android.util.LruCache
import java.nio.ByteBuffer
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * Replays decoded KRT1 frames directly onto Android's hardware-accelerated system Skia Canvas.
 *
 * Design highlights:
 * - Zero bundled Skia binary (reuses Android platform Canvas, StaticLayout, ImageDecoder, RenderEffect).
 * - StaticLayout LRU cache for CJK / emoji / BiDi / multi-line text.
 * - ImageDecoder + Bitmap byte-budget LRU registry.
 * - API 31+ RenderEffect.createBlurEffect + RenderNode for BACKDROP_BLUR with clean API 28-30 scrim fallback.
 */
class KovaTapeRenderer(
    private val maxTextCacheEntries: Int = 128,
    maxImageCacheBytes: Int = 16 * 1024 * 1024,
) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val scrimPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val shadowPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val borderPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
    private val bitmapPaint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
    private val tempRect = RectF()
    private val srcRect = Rect()
    private val tempPath = Path()
    private val typefaceCache = HashMap<Int, Typeface>()

    private data class TextCacheKey(
        val text: String,
        val fontSizeBits: Int,
        val maxWidthPx: Int,
        val colorArgb: Int,
        val weight: Int,
        val flags: Int,
    )

    private val textCache = object : LruCache<TextCacheKey, StaticLayout>(maxTextCacheEntries) {}
    private val imageCache = object : LruCache<Long, Bitmap>(maxImageCacheBytes) {
        override fun sizeOf(key: Long, value: Bitmap): Int = value.allocationByteCount
    }

    private val blurRenderNode: RenderNode? =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) RenderNode("KovaBackdropBlur") else null

    /** Registers a pre-decoded bitmap under the KRT1 image_id handle. */
    fun registerImage(imageId: Long, bitmap: Bitmap) {
        imageCache.put(imageId, bitmap)
    }

    /** Decodes an image through platform ImageDecoder and stores it in the LRU registry. */
    fun decodeAndRegisterImage(imageId: Long, source: ImageDecoder.Source): Bitmap {
        val bitmap = ImageDecoder.decodeBitmap(source) { decoder, _, _ ->
            decoder.allocator = ImageDecoder.ALLOCATOR_HARDWARE
        }
        imageCache.put(imageId, bitmap)
        return bitmap
    }

    fun evictImage(imageId: Long) {
        imageCache.remove(imageId)
    }

    fun clearCaches() {
        textCache.evictAll()
        imageCache.evictAll()
        typefaceCache.clear()
    }

    /** Decodes and renders a raw KRT1 buffer onto the target Canvas. Returns decoded op count. */
    fun render(canvas: Canvas, krt1Buffer: ByteBuffer): Int {
        val frame = KovaTapeDecoder.decode(krt1Buffer)
        render(canvas, frame)
        return frame.commands.size
    }

    /** Replays a decoded KrtFrame onto the target hardware-accelerated Canvas. */
    fun render(canvas: Canvas, frame: KrtFrame) {
        val density = frame.header.density
        val rootSave = canvas.save()
        try {
            if (frame.header.clearRgba != 0) {
                canvas.drawColor(KovaWireConstants.rgbaToArgb(frame.header.clearRgba))
            }
            // Work in logical dp so vector/stroke math stays consistent across DPI buckets.
            canvas.scale(density, density)

            for (cmd in frame.commands) {
                when (cmd) {
                    KrtCommand.Save -> canvas.save()
                    KrtCommand.Restore -> {
                        if (canvas.saveCount > rootSave + 1) canvas.restore()
                    }
                    is KrtCommand.Translate -> canvas.translate(cmd.dx, cmd.dy)
                    is KrtCommand.Scale -> canvas.scale(cmd.sx, cmd.sy)
                    is KrtCommand.Rotate -> canvas.rotate(Math.toDegrees(cmd.radians.toDouble()).toFloat())
                    is KrtCommand.ClipRect -> canvas.clipRect(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h)
                    is KrtCommand.ClipRRect -> {
                        tempPath.reset()
                        tempRect.set(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h)
                        tempPath.addRoundRect(tempRect, cmd.radius, cmd.radius, Path.Direction.CW)
                        canvas.clipPath(tempPath)
                    }
                    is KrtCommand.DrawRect -> drawRect(canvas, cmd)
                    is KrtCommand.DrawRRect -> drawRRect(canvas, cmd)
                    is KrtCommand.DrawCircle -> drawCircle(canvas, cmd)
                    is KrtCommand.DrawLine -> drawLine(canvas, cmd)
                    is KrtCommand.DrawShadow -> drawShadow(canvas, cmd)
                    is KrtCommand.DrawGradientRRect -> drawGradientRRect(canvas, cmd)
                    is KrtCommand.DrawText -> drawText(canvas, cmd, density)
                    is KrtCommand.DrawImage -> drawImage(canvas, cmd)
                    is KrtCommand.BackdropBlur -> drawBackdropBlur(canvas, cmd, density)
                    is KrtCommand.DrawPath -> drawPath(canvas, cmd)
                    is KrtCommand.PushAlpha -> {
                        val alphaInt = (cmd.alpha.coerceIn(0f, 1f) * 255f).roundToInt()
                        canvas.saveLayerAlpha(null, alphaInt)
                    }
                    KrtCommand.PopAlpha -> {
                        if (canvas.saveCount > rootSave + 1) canvas.restore()
                    }
                }
            }
        } finally {
            canvas.restoreToCount(rootSave)
        }
    }

    private fun drawRect(canvas: Canvas, cmd: KrtCommand.DrawRect) {
        configureSolidPaint(cmd.rgba, cmd.stroke, cmd.strokeWidth)
        canvas.drawRect(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h, paint)
    }

    private fun drawRRect(canvas: Canvas, cmd: KrtCommand.DrawRRect) {
        configureSolidPaint(cmd.rgba, cmd.stroke, cmd.strokeWidth)
        tempRect.set(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h)
        canvas.drawRoundRect(tempRect, cmd.radius, cmd.radius, paint)
    }

    private fun drawCircle(canvas: Canvas, cmd: KrtCommand.DrawCircle) {
        configureSolidPaint(cmd.rgba, cmd.stroke, cmd.strokeWidth)
        canvas.drawCircle(cmd.cx, cmd.cy, cmd.r, paint)
    }

    private fun drawLine(canvas: Canvas, cmd: KrtCommand.DrawLine) {
        paint.shader = null
        paint.color = KovaWireConstants.rgbaToArgb(cmd.rgba)
        paint.style = Paint.Style.STROKE
        paint.strokeWidth = max(0f, cmd.strokeWidth)
        paint.strokeCap = Paint.Cap.ROUND
        canvas.drawLine(cmd.x0, cmd.y0, cmd.x1, cmd.y1, paint)
    }

    private fun drawShadow(canvas: Canvas, cmd: KrtCommand.DrawShadow) {
        val shadowArgb = KovaWireConstants.rgbaToArgb(cmd.rgba)
        shadowPaint.reset()
        shadowPaint.isAntiAlias = true
        shadowPaint.style = Paint.Style.FILL
        shadowPaint.color = shadowArgb
        shadowPaint.setShadowLayer(max(0.01f, cmd.blurSigma), cmd.dx, cmd.dy, shadowArgb)
        tempRect.set(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h)
        canvas.drawRoundRect(tempRect, cmd.radius, cmd.radius, shadowPaint)
    }

    private fun drawGradientRRect(canvas: Canvas, cmd: KrtCommand.DrawGradientRRect) {
        val c0 = KovaWireConstants.rgbaToArgb(cmd.rgba0)
        val c1 = KovaWireConstants.rgbaToArgb(cmd.rgba1)
        paint.reset()
        paint.isAntiAlias = true
        paint.style = Paint.Style.FILL
        paint.shader = if (cmd.radial) {
            RadialGradient(cmd.x0, cmd.y0, max(0.01f, cmd.x1), c0, c1, Shader.TileMode.CLAMP)
        } else {
            LinearGradient(cmd.x0, cmd.y0, cmd.x1, cmd.y1, c0, c1, Shader.TileMode.CLAMP)
        }
        tempRect.set(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h)
        canvas.drawRoundRect(tempRect, cmd.radius, cmd.radius, paint)
        paint.shader = null
    }

    private fun drawText(canvas: Canvas, cmd: KrtCommand.DrawText, density: Float) {
        if (cmd.text.isEmpty() || cmd.fontSize <= 0f) return
        val maxWPx = max(1, (if (cmd.maxW > 0f) cmd.maxW else 4096f).times(density).roundToInt())
        val flags =
            (if (cmd.italic) KovaWireConstants.KRT_TEXT_FLAG_ITALIC else 0) or
                (if (cmd.mono) KovaWireConstants.KRT_TEXT_FLAG_MONO else 0) or
                (if (cmd.tabularNums) KovaWireConstants.KRT_TEXT_FLAG_TNUM else 0) or
                (if (cmd.ellipsize) KovaWireConstants.KRT_TEXT_FLAG_ELLIPSIZE else 0)
        val colorArgb = KovaWireConstants.rgbaToArgb(cmd.rgba)
        val fontSizePx = cmd.fontSize * density
        val key = TextCacheKey(
            text = cmd.text,
            fontSizeBits = fontSizePx.toBits(),
            maxWidthPx = maxWPx,
            colorArgb = colorArgb,
            weight = cmd.weight,
            flags = flags,
        )
        val layout = textCache.get(key) ?: buildStaticLayout(cmd, fontSizePx, maxWPx, colorArgb).also {
            textCache.put(key, it)
        }

        // StaticLayout is shaped at physical pixel size for crisp hinting; render in pixel space.
        val save = canvas.save()
        canvas.translate(cmd.x, cmd.y)
        val inv = 1f / density
        canvas.scale(inv, inv)
        if (!cmd.topLeftY && layout.lineCount > 0) {
            canvas.translate(0f, -layout.getLineBaseline(0).toFloat())
        }
        layout.draw(canvas)
        canvas.restoreToCount(save)
    }

    private fun buildStaticLayout(
        cmd: KrtCommand.DrawText,
        fontSizePx: Float,
        maxWidthPx: Int,
        colorArgb: Int,
    ): StaticLayout {
        val textPaint = TextPaint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG)
        textPaint.textSize = fontSizePx
        textPaint.color = colorArgb
        textPaint.typeface = resolveTypeface(cmd.weight, cmd.italic, cmd.mono)
        if (cmd.tabularNums) {
            textPaint.fontFeatureSettings = "tnum"
        }
        val builder = StaticLayout.Builder.obtain(cmd.text, 0, cmd.text.length, textPaint, maxWidthPx)
            .setAlignment(Layout.Alignment.ALIGN_NORMAL)
            .setIncludePad(false)
            .setBreakStrategy(Layout.BREAK_STRATEGY_HIGH_QUALITY)
        if (cmd.ellipsize) {
            builder.setEllipsize(TextUtils.TruncateAt.END)
            builder.setMaxLines(1)
        }
        return builder.build()
    }

    private fun resolveTypeface(weight: Int, italic: Boolean, mono: Boolean): Typeface {
        val clampedWeight = weight.coerceIn(100, 900)
        val key = clampedWeight or (if (italic) 1 shl 16 else 0) or (if (mono) 1 shl 17 else 0)
        return typefaceCache.getOrPut(key) {
            val base = if (mono) Typeface.MONOSPACE else Typeface.SANS_SERIF
            Typeface.create(base, clampedWeight, italic)
        }
    }

    private fun drawImage(canvas: Canvas, cmd: KrtCommand.DrawImage) {
        val bmp = imageCache.get(cmd.imageId) ?: return
        if (cmd.w <= 0f || cmd.h <= 0f || cmd.opacity <= 0f) return
        val save = canvas.save()
        tempRect.set(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h)
        if (cmd.radius > 0f) {
            tempPath.reset()
            tempPath.addRoundRect(tempRect, cmd.radius, cmd.radius, Path.Direction.CW)
            canvas.clipPath(tempPath)
        } else {
            canvas.clipRect(tempRect)
        }

        val bw = bmp.width.toFloat()
        val bh = bmp.height.toFloat()
        val dst = RectF(tempRect)
        srcRect.set(0, 0, bmp.width, bmp.height)
        when (cmd.fitMode) {
            KovaWireConstants.KRT_IMAGE_FIT_COVER -> {
                val scale = max(cmd.w / bw, cmd.h / bh)
                val cropW = cmd.w / scale
                val cropH = cmd.h / scale
                val left = ((bw - cropW) * 0.5f).roundToInt().coerceIn(0, bmp.width)
                val top = ((bh - cropH) * 0.5f).roundToInt().coerceIn(0, bmp.height)
                srcRect.set(left, top, (left + cropW.roundToInt()).coerceAtMost(bmp.width),
                    (top + cropH.roundToInt()).coerceAtMost(bmp.height))
            }
            KovaWireConstants.KRT_IMAGE_FIT_CONTAIN -> {
                val scale = min(cmd.w / bw, cmd.h / bh)
                val dw = bw * scale
                val dh = bh * scale
                val dx = cmd.x + (cmd.w - dw) * 0.5f
                val dy = cmd.y + (cmd.h - dh) * 0.5f
                dst.set(dx, dy, dx + dw, dy + dh)
            }
            else -> Unit // Fill stretches srcRect into dst
        }
        bitmapPaint.alpha = (cmd.opacity.coerceIn(0f, 1f) * 255f).roundToInt()
        canvas.drawBitmap(bmp, srcRect, dst, bitmapPaint)
        canvas.restoreToCount(save)
    }

    private fun drawBackdropBlur(canvas: Canvas, cmd: KrtCommand.BackdropBlur, density: Float) {
        tempRect.set(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h)
        val tintArgb = KovaWireConstants.rgbaToArgb(cmd.tintRgba)
        val save = canvas.save()
        if (cmd.radius > 0f) {
            tempPath.reset()
            tempPath.addRoundRect(tempRect, cmd.radius, cmd.radius, Path.Direction.CW)
            canvas.clipPath(tempPath)
        } else {
            canvas.clipRect(tempRect)
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
            canvas.isHardwareAccelerated &&
            blurRenderNode != null &&
            cmd.blurSigma > 0.1f
        ) {
            val sigmaPx = cmd.blurSigma * density
            val wPx = max(1, (cmd.w * density).roundToInt())
            val hPx = max(1, (cmd.h * density).roundToInt())
            blurRenderNode.setPosition(0, 0, wPx, hPx)
            blurRenderNode.setRenderEffect(
                RenderEffect.createBlurEffect(sigmaPx, sigmaPx, Shader.TileMode.CLAMP),
            )
            val rec = blurRenderNode.beginRecording(wPx, hPx)
            try {
                rec.drawColor(tintArgb)
            } finally {
                blurRenderNode.endRecording()
            }
            val rnSave = canvas.save()
            canvas.translate(cmd.x, cmd.y)
            val inv = 1f / density
            canvas.scale(inv, inv)
            canvas.drawRenderNode(blurRenderNode)
            canvas.restoreToCount(rnSave)
        } else {
            // API 28-30 or software Canvas fallback: crisp translucent frosted scrim.
            scrimPaint.style = Paint.Style.FILL
            val baseAlpha = (tintArgb ushr 24) and 0xFF
            val boostedAlpha = min(235, max(baseAlpha, 196))
            scrimPaint.color = (boostedAlpha shl 24) or (tintArgb and 0x00FFFFFF)
            canvas.drawRoundRect(tempRect, cmd.radius, cmd.radius, scrimPaint)
        }

        // Subtle glass rim highlight for crisp card separation on dark/light surfaces.
        borderPaint.color = 0x26FFFFFF
        borderPaint.strokeWidth = 0.75f
        canvas.drawRoundRect(tempRect, cmd.radius, cmd.radius, borderPaint)
        canvas.restoreToCount(save)
    }

    private fun drawPath(canvas: Canvas, cmd: KrtCommand.DrawPath) {
        tempPath.reset()
        tempPath.fillType = if (cmd.evenOdd) Path.FillType.EVEN_ODD else Path.FillType.WINDING
        var ci = 0
        for (vb in cmd.verbs) {
            when (vb.toInt() and 0xFF) {
                KovaWireConstants.KRT_PATH_VERB_MOVE -> {
                    tempPath.moveTo(cmd.coords[ci], cmd.coords[ci + 1])
                    ci += 2
                }
                KovaWireConstants.KRT_PATH_VERB_LINE -> {
                    tempPath.lineTo(cmd.coords[ci], cmd.coords[ci + 1])
                    ci += 2
                }
                KovaWireConstants.KRT_PATH_VERB_QUAD -> {
                    tempPath.quadTo(
                        cmd.coords[ci], cmd.coords[ci + 1],
                        cmd.coords[ci + 2], cmd.coords[ci + 3],
                    )
                    ci += 4
                }
                KovaWireConstants.KRT_PATH_VERB_CUBIC -> {
                    tempPath.cubicTo(
                        cmd.coords[ci], cmd.coords[ci + 1],
                        cmd.coords[ci + 2], cmd.coords[ci + 3],
                        cmd.coords[ci + 4], cmd.coords[ci + 5],
                    )
                    ci += 6
                }
                KovaWireConstants.KRT_PATH_VERB_CLOSE -> tempPath.close()
            }
        }
        configureSolidPaint(cmd.rgba, cmd.stroke, cmd.strokeWidth)
        canvas.drawPath(tempPath, paint)
    }

    private fun configureSolidPaint(rgba: Int, stroke: Boolean, strokeWidth: Float) {
        paint.reset()
        paint.isAntiAlias = true
        paint.color = KovaWireConstants.rgbaToArgb(rgba)
        if (stroke) {
            paint.style = Paint.Style.STROKE
            paint.strokeWidth = max(0f, strokeWidth)
        } else {
            paint.style = Paint.Style.FILL
        }
    }
}
