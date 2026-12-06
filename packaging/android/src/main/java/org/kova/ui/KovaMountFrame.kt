package org.kova.ui

import java.nio.ByteBuffer
import java.nio.ByteOrder

internal sealed interface MountCommand {
    val id: Int

    data class Create(override val id: Int, val parent: Int, val before: Int, val kind: Int,
                      val role: Int, val flags: Int, val name: String) : MountCommand
    data class Remove(override val id: Int) : MountCommand
    data class Move(override val id: Int, val parent: Int, val before: Int) : MountCommand
    data class Composite(override val id: Int, val matrix: FloatArray, val opacity: Float,
                         val scrollX: Float, val scrollY: Float) : MountCommand
    data class Paint(override val id: Int, val background: Int, val color: Int, val border: Int,
                     val shadow: Int, val backdrop: Int, val radius: Float) : MountCommand
    data class Bounds(override val id: Int, val x: Float, val y: Float, val width: Float,
                      val height: Float, val border: Float) : MountCommand
    data class Text(override val id: Int, val token: Int, val size: Float, val text: String) : MountCommand
    data class Repaint(override val id: Int, val enabled: Boolean) : MountCommand
    data class Scroll(override val id: Int, val x: Float, val y: Float, val resync: Boolean) : MountCommand
    data class Dialog(override val id: Int, val mode: Int, val title: String) : MountCommand
    data class Gpu(override val id: Int, val attached: Boolean) : MountCommand
}

internal data class KovaMountFrame(val guard: Boolean, val commands: List<MountCommand>) {
    companion object {
        fun decode(buffer: ByteBuffer): KovaMountFrame {
            val input = buffer.slice().order(ByteOrder.LITTLE_ENDIAN)
            require(input.remaining() >= 16 && input.int == 0x314d414b) { "Invalid KAM1 header" }
            require(input.int == input.capacity()) { "Invalid KAM1 size" }
            val count = input.int
            val flags = input.int
            require(flags in 0..1 && count in 0..(input.remaining() / 5)) { "Invalid KAM1 flags or count" }
            val commands = List(count) {
                val opcode = input.u8()
                val id = input.int
                require(id != 0) { "Missing KAM1 node ID" }
                when (opcode) {
                    0 -> MountCommand.Create(id, input.int, input.int, input.u8(), input.u8(),
                        input.u8(), input.utf8()).also { require(it.kind <= 7 && it.role <= 12) }
                    1 -> MountCommand.Remove(id)
                    2 -> MountCommand.Move(id, input.int, input.int)
                    3 -> {
                        val a = input.finite()
                        val b = input.finite()
                        val c = input.finite()
                        val d = input.finite()
                        val x = input.finite()
                        val y = input.finite()
                        MountCommand.Composite(id, floatArrayOf(a, c, x, b, d, y, 0f, 0f, 1f),
                            input.finite(), input.finite(), input.finite())
                    }
                    4 -> MountCommand.Paint(id, input.int, input.int, input.int, input.int,
                        input.int, input.finite())
                    5 -> MountCommand.Bounds(id, input.finite(), input.finite(), input.finite(),
                        input.finite(), input.finite())
                    6 -> MountCommand.Text(id, input.int, input.finite(), input.utf8())
                    7 -> MountCommand.Repaint(id, input.flag())
                    8 -> MountCommand.Scroll(id, input.finite(), input.finite(), input.flag())
                    9 -> MountCommand.Dialog(id, input.u8(), input.utf8()).also { require(it.mode <= 2) }
                    10 -> MountCommand.Gpu(id, input.flag())
                    else -> throw IllegalArgumentException("Unknown KAM1 opcode $opcode")
                }
            }
            require(!input.hasRemaining()) { "Trailing KAM1 bytes" }
            return KovaMountFrame(flags != 0, commands)
        }

        private fun ByteBuffer.u8() = get().toInt() and 0xff
        private fun ByteBuffer.flag() = u8().also { require(it <= 1) } != 0
        private fun ByteBuffer.finite() = float.also { require(it.isFinite()) }
        private fun ByteBuffer.utf8(): String {
            val length = int
            require(length in 0..remaining()) { "Invalid KAM1 string length" }
            return String(ByteArray(length).also { get(it) }, Charsets.UTF_8)
        }
    }
}
