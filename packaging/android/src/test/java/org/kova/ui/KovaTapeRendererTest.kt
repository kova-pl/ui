package org.kova.ui

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Pure JVM unit tests for KRT1/KAI1 wire decoding (zero emulator / Robolectric required).
 */
class KovaTapeRendererTest {
    @Test
    fun goldenKrt1MatchesExact155ByteWireSpec() {
        val bytes = KovaTapeDecoder.buildGoldenKrt1()
        assertEquals(155, bytes.size)

        // Magic "KRT1" = 4B 52 54 31, version=1, flags=0x05, op_count=6, payload_bytes=123
        assertEquals(0x4B.toByte(), bytes[0])
        assertEquals(0x52.toByte(), bytes[1])
        assertEquals(0x54.toByte(), bytes[2])
        assertEquals(0x31.toByte(), bytes[3])
        assertEquals(0x01.toByte(), bytes[4])
        assertEquals(0x00.toByte(), bytes[5])
        assertEquals(0x05.toByte(), bytes[6])
        assertEquals(0x00.toByte(), bytes[7])
        assertEquals(0x06.toByte(), bytes[8])
        assertEquals(123.toByte(), bytes[12])

        // Check exact UTF-8 bytes of "你好 Kova" at tail before RESTORE (4B)
        val expectedUtf8 = byteArrayOf(
            0xE4.toByte(), 0xBD.toByte(), 0xA0.toByte(),
            0xE5.toByte(), 0xA5.toByte(), 0xBD.toByte(),
            0x20, 0x4B, 0x6F, 0x76, 0x61,
        )
        val utf8Start = bytes.size - 4 - expectedUtf8.size
        assertArrayEquals(expectedUtf8, bytes.copyOfRange(utf8Start, utf8Start + expectedUtf8.size))

        val frame = KovaTapeDecoder.decode(ByteBuffer.wrap(bytes))
        assertEquals(1, frame.header.version)
        assertEquals(
            KovaWireConstants.KRT_FLAG_DARK_MODE or KovaWireConstants.KRT_FLAG_EDGE_TO_EDGE,
            frame.header.flags,
        )
        assertEquals(6, frame.header.opCount)
        assertEquals(123, frame.header.payloadBytes)
        assertEquals(412.0f, frame.header.viewportWDp, 0f)
        assertEquals(915.0f, frame.header.viewportHDp, 0f)
        assertEquals(3.0f, frame.header.density, 0f)
        assertEquals(0x09090BFF, frame.header.clearRgba)
        assertEquals(6, frame.commands.size)

        val rrect = frame.commands[0] as KrtCommand.DrawRRect
        assertEquals(16f, rrect.x, 0f)
        assertEquals(60f, rrect.y, 0f)
        assertEquals(380f, rrect.w, 0f)
        assertEquals(120f, rrect.h, 0f)
        assertEquals(12f, rrect.radius, 0f)
        assertEquals(0x18181BFF, rrect.rgba)
        assertFalse(rrect.stroke)

        val blur = frame.commands[1] as KrtCommand.BackdropBlur
        assertEquals(16f, blur.x, 0f)
        assertEquals(200f, blur.y, 0f)
        assertEquals(380f, blur.w, 0f)
        assertEquals(64f, blur.h, 0f)
        assertEquals(16f, blur.radius, 0f)
        assertEquals(12.0f, blur.blurSigma, 0f)
        assertEquals(0x141418CC, blur.tintRgba)

        assertEquals(KrtCommand.Save, frame.commands[2])
        assertEquals(KrtCommand.Translate(24f, 96f), frame.commands[3])

        val text = frame.commands[4] as KrtCommand.DrawText
        assertEquals(0f, text.x, 0f)
        assertEquals(0f, text.y, 0f)
        assertEquals(340f, text.maxW, 0f)
        assertEquals(16.0f, text.fontSize, 0f)
        assertEquals(0xFAFAFAFF.toInt(), text.rgba)
        assertEquals(600, text.weight)
        assertEquals("你好 Kova", text.text)
        assertFalse(text.topLeftY)

        assertEquals(KrtCommand.Restore, frame.commands[5])
    }

    @Test
    fun rgbaToArgbConvertsStraightColorCorrectly() {
        assertEquals(0xFF09090B.toInt(), KovaWireConstants.rgbaToArgb(0x09090BFF))
        assertEquals(0xCC141418.toInt(), KovaWireConstants.rgbaToArgb(0x141418CC))
        assertEquals(0x00000000, KovaWireConstants.rgbaToArgb(0x00000000))
        assertEquals(0x80FF3366.toInt(), KovaWireConstants.rgbaToArgb(0xFF336680.toInt()))
    }

    @Test(expected = IllegalArgumentException::class)
    fun rejectsTruncatedHeader() {
        KovaTapeDecoder.decode(ByteArray(16))
    }

    @Test(expected = IllegalArgumentException::class)
    fun rejectsBadMagic() {
        val bytes = KovaTapeDecoder.buildGoldenKrt1()
        bytes[0] = 'X'.code.toByte()
        KovaTapeDecoder.decode(bytes)
    }

    @Test(expected = IllegalArgumentException::class)
    fun rejectsTruncatedCommandPayload() {
        val bytes = KovaTapeDecoder.buildGoldenKrt1()
        KovaTapeDecoder.decode(bytes.copyOf(bytes.size - 10))
    }

    @Test(expected = IllegalArgumentException::class)
    fun rejectsUnknownOpcode() {
        val buf = ByteBuffer.allocate(36).order(ByteOrder.LITTLE_ENDIAN)
        buf.putInt(KovaWireConstants.KRT1_MAGIC)
        buf.putShort(1)
        buf.putShort(0)
        buf.putInt(1)
        buf.putInt(4)
        buf.putFloat(412f)
        buf.putFloat(915f)
        buf.putFloat(3f)
        buf.putInt(0)
        buf.put(0x7F.toByte()) // invalid opcode
        buf.put(0)
        buf.putShort(0)
        KovaTapeDecoder.decode(buf.array())
    }

    @Test
    fun decodesPathCommandWithMixedVerbs() {
        val verbs = byteArrayOf(
            KovaWireConstants.KRT_PATH_VERB_MOVE.toByte(),
            KovaWireConstants.KRT_PATH_VERB_LINE.toByte(),
            KovaWireConstants.KRT_PATH_VERB_QUAD.toByte(),
            KovaWireConstants.KRT_PATH_VERB_CUBIC.toByte(),
            KovaWireConstants.KRT_PATH_VERB_CLOSE.toByte(),
        )
        val coords = floatArrayOf(
            0f, 0f,
            10f, 20f,
            15f, 25f, 30f, 40f,
            35f, 45f, 50f, 55f, 60f, 65f,
        )
        val payloadLen = 12 + verbs.size + coords.size * 4
        val buf = ByteBuffer.allocate(32 + 4 + payloadLen).order(ByteOrder.LITTLE_ENDIAN)
        buf.putInt(KovaWireConstants.KRT1_MAGIC).putShort(1).putShort(0)
            .putInt(1).putInt(4 + payloadLen)
            .putFloat(412f).putFloat(915f).putFloat(3f).putInt(0)
        buf.put(KovaWireConstants.KRT_OP_DRAW_PATH.toByte())
            .put((KovaWireConstants.KRT_DRAW_FLAG_STROKE or KovaWireConstants.KRT_DRAW_FLAG_EVEN_ODD).toByte())
            .putShort(payloadLen.toShort())
        buf.putInt(0x38BDF8FF).putFloat(2.5f)
            .putShort(verbs.size.toShort()).putShort(coords.size.toShort())
            .put(verbs)
        coords.forEach { buf.putFloat(it) }

        val frame = KovaTapeDecoder.decode(buf.array())
        val path = frame.commands.single() as KrtCommand.DrawPath
        assertTrue(path.stroke)
        assertTrue(path.evenOdd)
        assertEquals(2.5f, path.strokeWidth, 0f)
        assertArrayEquals(verbs, path.verbs)
        assertArrayEquals(coords, path.coords, 0f)
    }

    @Test
    fun kai1RoundTripWithUtf8AndTouch() {
        val touch = KaiPacket(
            kind = KovaWireConstants.KAI_KIND_TOUCH_MOVE,
            arg0 = 2,
            arg1 = 3,
            timestampMs = 123456789L,
            a = 120.5f,
            b = 450.25f,
            c = 0.8f,
            d = 14.0f,
        )
        val touchBytes = KaiPacketCodec.encode(touch)
        assertEquals(40, touchBytes.size)
        assertEquals(touch, KaiPacketCodec.decode(touchBytes))

        val ime = KaiPacket(
            kind = KovaWireConstants.KAI_KIND_IME_COMMIT,
            arg0 = 5,
            timestampMs = 99L,
            utf8Text = "你好 Android 15 🚀",
        )
        val imeBytes = KaiPacketCodec.encode(ime)
        assertEquals(40 + ime.utf8Text.toByteArray(Charsets.UTF_8).size, imeBytes.size)
        assertEquals(ime, KaiPacketCodec.decode(imeBytes))
    }

    @Test
    fun truncateUtf8NeverSplitsMultiByteCodePoints() {
        val sample = "你好世界" // 12 bytes
        assertEquals("你", KaiPacketCodec.truncateUtf8ToCodePoint(sample, 4))
        assertEquals("你好", KaiPacketCodec.truncateUtf8ToCodePoint(sample, 6))
        assertEquals(sample, KaiPacketCodec.truncateUtf8ToCodePoint(sample, 256))
    }
}
