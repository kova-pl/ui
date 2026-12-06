package org.kova.ui

import android.graphics.Typeface
import android.text.Layout
import android.text.StaticLayout
import android.text.TextPaint
import android.util.LruCache
import kotlin.math.ceil
import kotlin.math.floor

internal object KovaTextMeasure {
    private const val TABULAR_NUMS = Int.MIN_VALUE
    private data class Key(val text: String, val token: Int, val size: Float, val width: Int)
    internal data class Prepared(val layout: StaticLayout, val width: Float) {
        fun metrics() = floatArrayOf(width, layout.height.toFloat(), layout.lineCount.toFloat())
    }

    // Retained views hold their prepared layout even after it leaves this cache.
    private val cache = object : LruCache<Key, Prepared>(256 * 1024) {
        override fun sizeOf(key: Key, value: Prepared): Int = key.text.length.coerceAtLeast(1)
    }

    fun typeface(token: Int): Typeface = when (token and Int.MAX_VALUE) {
        2, 3 -> Typeface.create("sans-serif-medium", Typeface.NORMAL)
        4 -> Typeface.MONOSPACE
        else -> Typeface.DEFAULT
    }

    fun fontFeatures(token: Int): String? = if (token and TABULAR_NUMS != 0) "tnum" else null

    @Synchronized
    fun prepare(text: String, token: Int, size: Float, width: Float): Prepared {
        val pixelWidth = if (width.isFinite()) floor(width).toInt().coerceAtLeast(1) else -1
        val key = Key(text, token, size.coerceAtLeast(1f), pixelWidth)
        cache.get(key)?.let { return it }
        val paint = TextPaint(TextPaint.ANTI_ALIAS_FLAG).apply {
            textSize = key.size
            typeface = typeface(token)
            fontFeatureSettings = fontFeatures(token)
        }
        val layoutWidth = if (pixelWidth < 0) {
            ceil(Layout.getDesiredWidth(text, paint)).toInt().coerceAtLeast(1)
        } else pixelWidth
        val layout = StaticLayout.Builder.obtain(text, 0, text.length, paint, layoutWidth)
            .setIncludePad(false)
            .build()
        val widthUsed = (0 until layout.lineCount).maxOfOrNull { layout.getLineWidth(it) } ?: 0f
        return Prepared(layout, widthUsed.coerceAtMost(layoutWidth.toFloat())).also { cache.put(key, it) }
    }

    @JvmStatic
    fun measure(text: ByteArray, token: Int, size: Float, width: Float): FloatArray =
        prepare(text.toString(Charsets.UTF_8), token, size, width).metrics()
}
