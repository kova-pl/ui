package org.kova.ui

import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets

/**
 * Pure Kotlin/JVM codec and bounds-checked decoder for Kova Android wire protocols:
 * - KRT1 (RenderTape v1): 32-byte header + framed draw/layer commands.
 * - KAI1 (Android Input v1): 40-byte fixed header + optional UTF-8 tail (0..256 bytes).
 *
 * Intentionally has ZERO `android.*` imports so it executes on a plain JVM test runner.
 */
object KovaWireConstants {
    const val KRT1_MAGIC: Int = 0x3154524B // "KRT1" little-endian
    const val KRT1_VERSION: Int = 1
    const val KRT1_HEADER_BYTES: Int = 32
    const val KRT1_CMD_HEADER_BYTES: Int = 4

    const val KRT_FLAG_DARK_MODE: Int = 1 shl 0
    const val KRT_FLAG_DIRTY_RECT: Int = 1 shl 1
    const val KRT_FLAG_EDGE_TO_EDGE: Int = 1 shl 2

    const val KRT_OP_SAVE: Int = 0x01
    const val KRT_OP_RESTORE: Int = 0x02
    const val KRT_OP_TRANSLATE: Int = 0x03
    const val KRT_OP_SCALE: Int = 0x04
    const val KRT_OP_ROTATE: Int = 0x05
    const val KRT_OP_CLIP_RECT: Int = 0x06
    const val KRT_OP_CLIP_RRECT: Int = 0x07
    const val KRT_OP_DRAW_RECT: Int = 0x08
    const val KRT_OP_DRAW_RRECT: Int = 0x09
    const val KRT_OP_DRAW_CIRCLE: Int = 0x0A
    const val KRT_OP_DRAW_LINE: Int = 0x0B
    const val KRT_OP_DRAW_SHADOW: Int = 0x0C
    const val KRT_OP_DRAW_GRADIENT_RRECT: Int = 0x0D
    const val KRT_OP_DRAW_TEXT: Int = 0x0E
    const val KRT_OP_DRAW_IMAGE: Int = 0x0F
    const val KRT_OP_BACKDROP_BLUR: Int = 0x10
    const val KRT_OP_DRAW_PATH: Int = 0x11
    const val KRT_OP_PUSH_ALPHA: Int = 0x12
    const val KRT_OP_POP_ALPHA: Int = 0x13

    const val KRT_DRAW_FLAG_STROKE: Int = 1 shl 0
    const val KRT_DRAW_FLAG_EVEN_ODD: Int = 1 shl 1
    const val KRT_GRADIENT_FLAG_RADIAL: Int = 1 shl 0

    const val KRT_TEXT_FLAG_ITALIC: Int = 1 shl 0
    const val KRT_TEXT_FLAG_MONO: Int = 1 shl 1
    const val KRT_TEXT_FLAG_TNUM: Int = 1 shl 2
    const val KRT_TEXT_FLAG_ELLIPSIZE: Int = 1 shl 3
    const val KRT_TEXT_FLAG_TOP_LEFT_Y: Int = 1 shl 4

    const val KRT_IMAGE_FIT_COVER: Int = 0
    const val KRT_IMAGE_FIT_CONTAIN: Int = 1
    const val KRT_IMAGE_FIT_FILL: Int = 2

    const val KRT_PATH_VERB_MOVE: Int = 0
    const val KRT_PATH_VERB_LINE: Int = 1
    const val KRT_PATH_VERB_QUAD: Int = 2
    const val KRT_PATH_VERB_CUBIC: Int = 3
    const val KRT_PATH_VERB_CLOSE: Int = 4

    const val KAI1_MAGIC: Int = 0x3149414B // "KAI1" little-endian
    const val KAI1_HEADER_BYTES: Int = 40
    const val KAI1_MAX_UTF8_BYTES: Int = 256

    const val KAI_KIND_TOUCH_DOWN: Int = 1
    const val KAI_KIND_TOUCH_MOVE: Int = 2
    const val KAI_KIND_TOUCH_UP: Int = 3
    const val KAI_KIND_TOUCH_CANCEL: Int = 4
    const val KAI_KIND_RESIZE: Int = 5
    const val KAI_KIND_INSETS: Int = 6
    const val KAI_KIND_IME_COMMIT: Int = 7
    const val KAI_KIND_IME_PREEDIT: Int = 8
    const val KAI_KIND_IME_STATE: Int = 9
    const val KAI_KIND_BACK_GESTURE: Int = 10
    const val KAI_KIND_LIFECYCLE: Int = 11
    const val KAI_KIND_KEY: Int = 12

    const val KAI_BACK_START: Int = 0
    const val KAI_BACK_PROGRESS: Int = 1
    const val KAI_BACK_COMMIT: Int = 2
    const val KAI_BACK_CANCEL: Int = 3

    const val KAI_BACK_EDGE_LEFT: Int = 0
    const val KAI_BACK_EDGE_RIGHT: Int = 1

    const val KAI_LIFECYCLE_RESUME: Int = 0
    const val KAI_LIFECYCLE_PAUSE: Int = 1
    const val KAI_LIFECYCLE_LOW_MEM: Int = 2
    const val KAI_LIFECYCLE_SURFACE_LOST: Int = 3
    const val KAI_LIFECYCLE_DARK_MODE: Int = 4
    const val KAI_LIFECYCLE_LIGHT_MODE: Int = 5

    /** Converts packed straight 0xRRGGBBAA to Android ARGB (0xAARRGGBB). */
    @JvmStatic
    fun rgbaToArgb(rgba: Int): Int = ((rgba and 0xFF) shl 24) or (rgba ushr 8)

    /** Returns the number of float coordinates consumed by a KRT_OP_DRAW_PATH verb. */
    @JvmStatic
    fun pathVerbFloatCount(verb: Int): Int = when (verb) {
        KRT_PATH_VERB_MOVE, KRT_PATH_VERB_LINE -> 2
        KRT_PATH_VERB_QUAD -> 4
        KRT_PATH_VERB_CUBIC -> 6
        KRT_PATH_VERB_CLOSE -> 0
        else -> throw IllegalArgumentException("Unknown KRT1 path verb: $verb")
    }
}

data class KrtFrameHeader(
    val version: Int,
    val flags: Int,
    val opCount: Int,
    val payloadBytes: Int,
    val viewportWDp: Float,
    val viewportHDp: Float,
    val density: Float,
    val clearRgba: Int,
)

sealed interface KrtCommand {
    data object Save : KrtCommand
    data object Restore : KrtCommand
    data class Translate(val dx: Float, val dy: Float) : KrtCommand
    data class Scale(val sx: Float, val sy: Float) : KrtCommand
    data class Rotate(val radians: Float) : KrtCommand
    data class ClipRect(val x: Float, val y: Float, val w: Float, val h: Float) : KrtCommand
    data class ClipRRect(
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val radius: Float,
    ) : KrtCommand

    data class DrawRect(
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val rgba: Int,
        val strokeWidth: Float,
        val stroke: Boolean,
    ) : KrtCommand

    data class DrawRRect(
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val radius: Float,
        val rgba: Int,
        val strokeWidth: Float,
        val stroke: Boolean,
    ) : KrtCommand

    data class DrawCircle(
        val cx: Float,
        val cy: Float,
        val r: Float,
        val rgba: Int,
        val strokeWidth: Float,
        val stroke: Boolean,
    ) : KrtCommand

    data class DrawLine(
        val x0: Float,
        val y0: Float,
        val x1: Float,
        val y1: Float,
        val rgba: Int,
        val strokeWidth: Float,
    ) : KrtCommand

    data class DrawShadow(
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val radius: Float,
        val dx: Float,
        val dy: Float,
        val blurSigma: Float,
        val rgba: Int,
    ) : KrtCommand

    data class DrawGradientRRect(
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val radius: Float,
        val x0: Float,
        val y0: Float,
        val x1: Float,
        val y1: Float,
        val rgba0: Int,
        val rgba1: Int,
        val radial: Boolean,
    ) : KrtCommand

    data class DrawText(
        val x: Float,
        val y: Float,
        val maxW: Float,
        val fontSize: Float,
        val rgba: Int,
        val weight: Int,
        val text: String,
        val italic: Boolean,
        val mono: Boolean,
        val tabularNums: Boolean,
        val ellipsize: Boolean,
        val topLeftY: Boolean,
    ) : KrtCommand

    data class DrawImage(
        val imageId: Long,
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val radius: Float,
        val opacity: Float,
        val fitMode: Int,
    ) : KrtCommand

    data class BackdropBlur(
        val x: Float,
        val y: Float,
        val w: Float,
        val h: Float,
        val radius: Float,
        val blurSigma: Float,
        val tintRgba: Int,
    ) : KrtCommand

    class DrawPath(
        val rgba: Int,
        val strokeWidth: Float,
        val verbs: ByteArray,
        val coords: FloatArray,
        val stroke: Boolean,
        val evenOdd: Boolean,
    ) : KrtCommand {
        override fun equals(other: Any?): Boolean {
            if (this === other) return true
            if (other !is DrawPath) return false
            return rgba == other.rgba &&
                strokeWidth == other.strokeWidth &&
                stroke == other.stroke &&
                evenOdd == other.evenOdd &&
                verbs.contentEquals(other.verbs) &&
                coords.contentEquals(other.coords)
        }

        override fun hashCode(): Int {
            var result = rgba
            result = 31 * result + strokeWidth.hashCode()
            result = 31 * result + stroke.hashCode()
            result = 31 * result + evenOdd.hashCode()
            result = 31 * result + verbs.contentHashCode()
            result = 31 * result + coords.contentHashCode()
            return result
        }
    }

    data class PushAlpha(val alpha: Float) : KrtCommand
    data object PopAlpha : KrtCommand
}

data class KrtFrame(
    val header: KrtFrameHeader,
    val commands: List<KrtCommand>,
)

object KovaTapeDecoder {
    @JvmStatic
    fun decode(bytes: ByteArray): KrtFrame = decode(ByteBuffer.wrap(bytes))

    @JvmStatic
    fun decode(buffer: ByteBuffer): KrtFrame {
        val input = buffer.slice().order(ByteOrder.LITTLE_ENDIAN)
        val total = input.remaining()
        require(total >= KovaWireConstants.KRT1_HEADER_BYTES) {
            "Truncated KRT1 header: $total bytes"
        }

        val magic = input.int
        require(magic == KovaWireConstants.KRT1_MAGIC) {
            "Invalid KRT1 magic: 0x${magic.toUInt().toString(16)}"
        }
        val version = input.u16()
        require(version == KovaWireConstants.KRT1_VERSION) {
            "Unsupported KRT1 version: $version"
        }
        val flags = input.u16()
        val opCountU32 = input.u32()
        val payloadBytesU32 = input.u32()
        val viewportWDp = input.finite("viewport_w_dp")
        val viewportHDp = input.finite("viewport_h_dp")
        val density = input.finite("density")
        val clearRgba = input.int

        require(viewportWDp >= 0f && viewportHDp >= 0f) {
            "Negative KRT1 viewport: ${viewportWDp}x${viewportHDp}"
        }
        require(density > 0f) { "Invalid KRT1 density: $density" }
        require(KovaWireConstants.KRT1_HEADER_BYTES.toLong() + payloadBytesU32 == total.toLong()) {
            "KRT1 payload size mismatch: header=$payloadBytesU32 actual=${total - KovaWireConstants.KRT1_HEADER_BYTES}"
        }
        require(opCountU32 <= payloadBytesU32 / KovaWireConstants.KRT1_CMD_HEADER_BYTES.toLong()) {
            "KRT1 op_count $opCountU32 exceeds buffer capacity for $payloadBytesU32 payload bytes"
        }

        val opCount = opCountU32.toInt()
        val payloadBytes = payloadBytesU32.toInt()
        val commands = ArrayList<KrtCommand>(opCount)
        repeat(opCount) { index ->
            require(input.remaining() >= KovaWireConstants.KRT1_CMD_HEADER_BYTES) {
                "Truncated KRT1 command header at op $index"
            }
            val op = input.u8()
            val cmdFlags = input.u8()
            val payloadLen = input.u16()
            require(payloadLen <= input.remaining()) {
                "Truncated KRT1 command payload at op $index (op=0x${op.toString(16)}, len=$payloadLen, rem=${input.remaining()})"
            }
            val endPos = input.position() + payloadLen
            val cmd = decodeCommand(input, op, cmdFlags, payloadLen)
            require(input.position() == endPos) {
                "KRT1 command length mismatch at op $index (op=0x${op.toString(16)})"
            }
            commands.add(cmd)
        }
        require(!input.hasRemaining()) {
            "Trailing KRT1 bytes: ${input.remaining()}"
        }

        return KrtFrame(
            header = KrtFrameHeader(
                version = version,
                flags = flags,
                opCount = opCount,
                payloadBytes = payloadBytes,
                viewportWDp = viewportWDp,
                viewportHDp = viewportHDp,
                density = density,
                clearRgba = clearRgba,
            ),
            commands = commands,
        )
    }

    private fun decodeCommand(
        input: ByteBuffer,
        op: Int,
        flags: Int,
        payloadLen: Int,
    ): KrtCommand = when (op) {
        KovaWireConstants.KRT_OP_SAVE -> {
            requireLen(op, payloadLen, 0)
            KrtCommand.Save
        }
        KovaWireConstants.KRT_OP_RESTORE -> {
            requireLen(op, payloadLen, 0)
            KrtCommand.Restore
        }
        KovaWireConstants.KRT_OP_TRANSLATE -> {
            requireLen(op, payloadLen, 8)
            KrtCommand.Translate(input.finite("dx"), input.finite("dy"))
        }
        KovaWireConstants.KRT_OP_SCALE -> {
            requireLen(op, payloadLen, 8)
            KrtCommand.Scale(input.finite("sx"), input.finite("sy"))
        }
        KovaWireConstants.KRT_OP_ROTATE -> {
            requireLen(op, payloadLen, 4)
            KrtCommand.Rotate(input.finite("radians"))
        }
        KovaWireConstants.KRT_OP_CLIP_RECT -> {
            requireLen(op, payloadLen, 16)
            KrtCommand.ClipRect(
                input.finite("x"), input.finite("y"),
                input.finite("w"), input.finite("h"),
            )
        }
        KovaWireConstants.KRT_OP_CLIP_RRECT -> {
            requireLen(op, payloadLen, 20)
            KrtCommand.ClipRRect(
                input.finite("x"), input.finite("y"),
                input.finite("w"), input.finite("h"),
                input.finite("radius"),
            )
        }
        KovaWireConstants.KRT_OP_DRAW_RECT -> {
            requireLen(op, payloadLen, 24)
            KrtCommand.DrawRect(
                x = input.finite("x"),
                y = input.finite("y"),
                w = input.finite("w"),
                h = input.finite("h"),
                rgba = input.int,
                strokeWidth = input.finite("stroke_w"),
                stroke = (flags and KovaWireConstants.KRT_DRAW_FLAG_STROKE) != 0,
            )
        }
        KovaWireConstants.KRT_OP_DRAW_RRECT -> {
            requireLen(op, payloadLen, 28)
            KrtCommand.DrawRRect(
                x = input.finite("x"),
                y = input.finite("y"),
                w = input.finite("w"),
                h = input.finite("h"),
                radius = input.finite("radius"),
                rgba = input.int,
                strokeWidth = input.finite("stroke_w"),
                stroke = (flags and KovaWireConstants.KRT_DRAW_FLAG_STROKE) != 0,
            )
        }
        KovaWireConstants.KRT_OP_DRAW_CIRCLE -> {
            requireLen(op, payloadLen, 20)
            KrtCommand.DrawCircle(
                cx = input.finite("cx"),
                cy = input.finite("cy"),
                r = input.finite("r"),
                rgba = input.int,
                strokeWidth = input.finite("stroke_w"),
                stroke = (flags and KovaWireConstants.KRT_DRAW_FLAG_STROKE) != 0,
            )
        }
        KovaWireConstants.KRT_OP_DRAW_LINE -> {
            requireLen(op, payloadLen, 24)
            KrtCommand.DrawLine(
                x0 = input.finite("x0"),
                y0 = input.finite("y0"),
                x1 = input.finite("x1"),
                y1 = input.finite("y1"),
                rgba = input.int,
                strokeWidth = input.finite("stroke_w"),
            )
        }
        KovaWireConstants.KRT_OP_DRAW_SHADOW -> {
            requireLen(op, payloadLen, 36)
            KrtCommand.DrawShadow(
                x = input.finite("x"),
                y = input.finite("y"),
                w = input.finite("w"),
                h = input.finite("h"),
                radius = input.finite("radius"),
                dx = input.finite("dx"),
                dy = input.finite("dy"),
                blurSigma = input.finite("blur_sigma"),
                rgba = input.int,
            )
        }
        KovaWireConstants.KRT_OP_DRAW_GRADIENT_RRECT -> {
            requireLen(op, payloadLen, 44)
            KrtCommand.DrawGradientRRect(
                x = input.finite("x"),
                y = input.finite("y"),
                w = input.finite("w"),
                h = input.finite("h"),
                radius = input.finite("radius"),
                x0 = input.finite("x0"),
                y0 = input.finite("y0"),
                x1 = input.finite("x1"),
                y1 = input.finite("y1"),
                rgba0 = input.int,
                rgba1 = input.int,
                radial = (flags and KovaWireConstants.KRT_GRADIENT_FLAG_RADIAL) != 0,
            )
        }
        KovaWireConstants.KRT_OP_DRAW_TEXT -> {
            require(payloadLen >= 24) {
                "KRT_OP_DRAW_TEXT payload too short: $payloadLen"
            }
            val x = input.finite("x")
            val y = input.finite("y")
            val maxW = input.finite("max_w")
            val fontSize = input.finite("font_size")
            val rgba = input.int
            val weight = input.u16()
            val utf8Len = input.u16()
            require(24 + utf8Len == payloadLen) {
                "KRT_OP_DRAW_TEXT length mismatch: 24+$utf8Len != $payloadLen"
            }
            val utf8 = ByteArray(utf8Len)
            input.get(utf8)
            KrtCommand.DrawText(
                x = x,
                y = y,
                maxW = maxW,
                fontSize = fontSize,
                rgba = rgba,
                weight = weight,
                text = String(utf8, StandardCharsets.UTF_8),
                italic = (flags and KovaWireConstants.KRT_TEXT_FLAG_ITALIC) != 0,
                mono = (flags and KovaWireConstants.KRT_TEXT_FLAG_MONO) != 0,
                tabularNums = (flags and KovaWireConstants.KRT_TEXT_FLAG_TNUM) != 0,
                ellipsize = (flags and KovaWireConstants.KRT_TEXT_FLAG_ELLIPSIZE) != 0,
                topLeftY = (flags and KovaWireConstants.KRT_TEXT_FLAG_TOP_LEFT_Y) != 0,
            )
        }
        KovaWireConstants.KRT_OP_DRAW_IMAGE -> {
            requireLen(op, payloadLen, 32)
            val imageId = input.long
            val x = input.finite("x")
            val y = input.finite("y")
            val w = input.finite("w")
            val h = input.finite("h")
            val radius = input.finite("radius")
            val opacity = input.finite("opacity")
            val fitMode = flags and 0x03
            require(fitMode <= KovaWireConstants.KRT_IMAGE_FIT_FILL) {
                "Invalid KRT_OP_DRAW_IMAGE fit mode: $fitMode"
            }
            KrtCommand.DrawImage(imageId, x, y, w, h, radius, opacity, fitMode)
        }
        KovaWireConstants.KRT_OP_BACKDROP_BLUR -> {
            requireLen(op, payloadLen, 28)
            KrtCommand.BackdropBlur(
                x = input.finite("x"),
                y = input.finite("y"),
                w = input.finite("w"),
                h = input.finite("h"),
                radius = input.finite("radius"),
                blurSigma = input.finite("blur_sigma"),
                tintRgba = input.int,
            )
        }
        KovaWireConstants.KRT_OP_DRAW_PATH -> {
            require(payloadLen >= 12) {
                "KRT_OP_DRAW_PATH payload too short: $payloadLen"
            }
            val rgba = input.int
            val strokeWidth = input.finite("stroke_w")
            val nv = input.u16()
            val nf = input.u16()
            val expected = 12L + nv.toLong() + nf.toLong() * 4L
            require(expected == payloadLen.toLong()) {
                "KRT_OP_DRAW_PATH length mismatch: $expected != $payloadLen"
            }
            val verbs = ByteArray(nv)
            input.get(verbs)
            var neededFloats = 0L
            for (v in verbs) {
                neededFloats += KovaWireConstants.pathVerbFloatCount(v.toInt() and 0xFF)
            }
            require(neededFloats == nf.toLong()) {
                "KRT_OP_DRAW_PATH verb float count mismatch: expected=$neededFloats actual=$nf"
            }
            val coords = FloatArray(nf) { input.finite("path_coord") }
            KrtCommand.DrawPath(
                rgba = rgba,
                strokeWidth = strokeWidth,
                verbs = verbs,
                coords = coords,
                stroke = (flags and KovaWireConstants.KRT_DRAW_FLAG_STROKE) != 0,
                evenOdd = (flags and KovaWireConstants.KRT_DRAW_FLAG_EVEN_ODD) != 0,
            )
        }
        KovaWireConstants.KRT_OP_PUSH_ALPHA -> {
            requireLen(op, payloadLen, 4)
            KrtCommand.PushAlpha(input.finite("alpha"))
        }
        KovaWireConstants.KRT_OP_POP_ALPHA -> {
            requireLen(op, payloadLen, 0)
            KrtCommand.PopAlpha
        }
        else -> throw IllegalArgumentException("Unknown KRT1 opcode: 0x${op.toString(16)}")
    }

    /** Encodes the frozen cross-language 155-byte GOLDEN_KRT1_V1 verification vector. */
    @JvmStatic
    fun buildGoldenKrt1(): ByteArray {
        val textBytes = "你好 Kova".toByteArray(StandardCharsets.UTF_8)
        require(textBytes.size == 11)
        val payloadBytes = 32 + 32 + 4 + 12 + (4 + 24 + textBytes.size) + 4
        require(payloadBytes == 123)
        val buf = ByteBuffer.allocate(KovaWireConstants.KRT1_HEADER_BYTES + payloadBytes)
            .order(ByteOrder.LITTLE_ENDIAN)

        // Header (32B)
        buf.putInt(KovaWireConstants.KRT1_MAGIC)
        buf.putShort(KovaWireConstants.KRT1_VERSION.toShort())
        buf.putShort((KovaWireConstants.KRT_FLAG_DARK_MODE or KovaWireConstants.KRT_FLAG_EDGE_TO_EDGE).toShort())
        buf.putInt(6)
        buf.putInt(payloadBytes)
        buf.putFloat(412.0f)
        buf.putFloat(915.0f)
        buf.putFloat(3.0f)
        buf.putInt(0x09090BFF)

        // 1. DRAW_RRECT(16, 60, 380, 120, 12, 0x18181BFF, 0, flags=0)
        buf.putCmdHeader(KovaWireConstants.KRT_OP_DRAW_RRECT, 0, 28)
        buf.putFloat(16.0f).putFloat(60.0f).putFloat(380.0f).putFloat(120.0f)
        buf.putFloat(12.0f).putInt(0x18181BFF).putFloat(0.0f)

        // 2. BACKDROP_BLUR(16, 200, 380, 64, 16, 12.0, 0x141418CC)
        buf.putCmdHeader(KovaWireConstants.KRT_OP_BACKDROP_BLUR, 0, 28)
        buf.putFloat(16.0f).putFloat(200.0f).putFloat(380.0f).putFloat(64.0f)
        buf.putFloat(16.0f).putFloat(12.0f).putInt(0x141418CC)

        // 3. SAVE()
        buf.putCmdHeader(KovaWireConstants.KRT_OP_SAVE, 0, 0)

        // 4. TRANSLATE(24, 96)
        buf.putCmdHeader(KovaWireConstants.KRT_OP_TRANSLATE, 0, 8)
        buf.putFloat(24.0f).putFloat(96.0f)

        // 5. DRAW_TEXT(0, 0, 340, 16.0, 0xFAFAFAFF, weight=600, utf8="你好 Kova", flags=0)
        buf.putCmdHeader(KovaWireConstants.KRT_OP_DRAW_TEXT, 0, 24 + textBytes.size)
        buf.putFloat(0.0f).putFloat(0.0f).putFloat(340.0f).putFloat(16.0f)
        buf.putInt(0xFAFAFAFF.toInt()).putShort(600).putShort(textBytes.size.toShort())
        buf.put(textBytes)

        // 6. RESTORE()
        buf.putCmdHeader(KovaWireConstants.KRT_OP_RESTORE, 0, 0)

        return buf.array()
    }

    private fun requireLen(op: Int, actual: Int, expected: Int) {
        require(actual == expected) {
            "KRT1 op 0x${op.toString(16)} payload_len mismatch: actual=$actual expected=$expected"
        }
    }

    private fun ByteBuffer.putCmdHeader(op: Int, flags: Int, payloadLen: Int): ByteBuffer {
        put(op.toByte())
        put(flags.toByte())
        putShort(payloadLen.toShort())
        return this
    }

    private fun ByteBuffer.u8(): Int = get().toInt() and 0xFF
    private fun ByteBuffer.u16(): Int = short.toInt() and 0xFFFF
    private fun ByteBuffer.u32(): Long = int.toLong() and 0xFFFFFFFFL
    private fun ByteBuffer.finite(name: String): Float =
        float.also { require(it.isFinite()) { "Non-finite KRT1 float '$name': $it" } }
}

data class KaiPacket(
    val kind: Int,
    val arg0: Int = 0,
    val arg1: Int = 0,
    val timestampMs: Long = 0L,
    val a: Float = 0f,
    val b: Float = 0f,
    val c: Float = 0f,
    val d: Float = 0f,
    val utf8Text: String = "",
)

object KaiPacketCodec {
    @JvmStatic
    fun encode(packet: KaiPacket): ByteArray {
        val utf8 = if (packet.utf8Text.isEmpty()) ByteArray(0)
        else packet.utf8Text.toByteArray(StandardCharsets.UTF_8)
        require(packet.kind in KovaWireConstants.KAI_KIND_TOUCH_DOWN..KovaWireConstants.KAI_KIND_KEY) {
            "Invalid KAI1 kind: ${packet.kind}"
        }
        require(utf8.size <= KovaWireConstants.KAI1_MAX_UTF8_BYTES) {
            "KAI1 UTF-8 tail exceeds ${KovaWireConstants.KAI1_MAX_UTF8_BYTES} bytes: ${utf8.size}"
        }
        require(packet.a.isFinite() && packet.b.isFinite() && packet.c.isFinite() && packet.d.isFinite()) {
            "Non-finite KAI1 float payload"
        }
        val buf = ByteBuffer.allocate(KovaWireConstants.KAI1_HEADER_BYTES + utf8.size)
            .order(ByteOrder.LITTLE_ENDIAN)
        buf.putInt(KovaWireConstants.KAI1_MAGIC)
        buf.putShort(packet.kind.toShort())
        buf.putShort(utf8.size.toShort())
        buf.putInt(packet.arg0)
        buf.putInt(packet.arg1)
        buf.putLong(packet.timestampMs)
        buf.putFloat(packet.a)
        buf.putFloat(packet.b)
        buf.putFloat(packet.c)
        buf.putFloat(packet.d)
        if (utf8.isNotEmpty()) buf.put(utf8)
        return buf.array()
    }

    @JvmStatic
    fun encodeDirect(packet: KaiPacket): ByteBuffer {
        val bytes = encode(packet)
        return ByteBuffer.allocateDirect(bytes.size).order(ByteOrder.LITTLE_ENDIAN).apply {
            put(bytes)
            flip()
        }
    }

    @JvmStatic
    fun decode(bytes: ByteArray): KaiPacket = decode(ByteBuffer.wrap(bytes))

    @JvmStatic
    fun decode(buffer: ByteBuffer): KaiPacket {
        val input = buffer.slice().order(ByteOrder.LITTLE_ENDIAN)
        require(input.remaining() >= KovaWireConstants.KAI1_HEADER_BYTES) {
            "Truncated KAI1 packet: ${input.remaining()} bytes"
        }
        val magic = input.int
        require(magic == KovaWireConstants.KAI1_MAGIC) {
            "Invalid KAI1 magic: 0x${magic.toUInt().toString(16)}"
        }
        val kind = input.short.toInt() and 0xFFFF
        val utf8Len = input.short.toInt() and 0xFFFF
        require(kind in KovaWireConstants.KAI_KIND_TOUCH_DOWN..KovaWireConstants.KAI_KIND_KEY) {
            "Invalid KAI1 kind: $kind"
        }
        require(utf8Len <= KovaWireConstants.KAI1_MAX_UTF8_BYTES) {
            "KAI1 UTF-8 tail too large: $utf8Len"
        }
        require(KovaWireConstants.KAI1_HEADER_BYTES + utf8Len == input.capacity()) {
            "KAI1 size mismatch: expected=${KovaWireConstants.KAI1_HEADER_BYTES + utf8Len} actual=${input.capacity()}"
        }
        val arg0 = input.int
        val arg1 = input.int
        val timestampMs = input.long
        val a = input.float
        val b = input.float
        val c = input.float
        val d = input.float
        require(a.isFinite() && b.isFinite() && c.isFinite() && d.isFinite()) {
            "Non-finite KAI1 float payload"
        }
        val text = if (utf8Len == 0) "" else {
            val bytes = ByteArray(utf8Len)
            input.get(bytes)
            String(bytes, StandardCharsets.UTF_8)
        }
        return KaiPacket(
            kind = kind,
            arg0 = arg0,
            arg1 = arg1,
            timestampMs = timestampMs,
            a = a,
            b = b,
            c = c,
            d = d,
            utf8Text = text,
        )
    }

    /** Truncates text to at most maxBytes of UTF-8 without splitting multi-byte codepoints. */
    @JvmStatic
    fun truncateUtf8ToCodePoint(text: String, maxBytes: Int = KovaWireConstants.KAI1_MAX_UTF8_BYTES): String {
        val out = StringBuilder()
        var used = 0
        var i = 0
        while (i < text.length) {
            val cp = text.codePointAt(i)
            val charLen = Character.charCount(cp)
            val utf8Len = when {
                cp <= 0x7F -> 1
                cp <= 0x7FF -> 2
                cp <= 0xFFFF -> 3
                else -> 4
            }
            if (used + utf8Len > maxBytes) break
            out.append(text, i, i + charLen)
            used += utf8Len
            i += charLen
        }
        return out.toString()
    }
}
