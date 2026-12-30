package org.kova.ui

import android.os.SystemClock
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection

/**
 * InputConnection forwarding IME commit/preedit/delete/action events as KAI1 packets.
 * Splits long UTF-8 payloads cleanly on Unicode codepoint boundaries at <= 256 bytes.
 */
class KovaImeInputConnection(
    targetView: View,
    private val dispatchPacket: (KaiPacket) -> Unit,
) : BaseInputConnection(targetView, true) {
    private var lastComposingLen: Int = 0

    override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
        val committed = text?.toString().orEmpty()
        dispatchChunkedUtf8(KovaWireConstants.KAI_KIND_IME_COMMIT, committed, newCursorPosition)
        lastComposingLen = 0
        return super.commitText(text, newCursorPosition)
    }

    override fun setComposingText(text: CharSequence?, newCursorPosition: Int): Boolean {
        val preedit = text?.toString().orEmpty()
        lastComposingLen = preedit.length
        val bounded = KaiPacketCodec.truncateUtf8ToCodePoint(preedit)
        dispatchPacket(
            KaiPacket(
                kind = KovaWireConstants.KAI_KIND_IME_PREEDIT,
                arg0 = newCursorPosition.coerceAtLeast(0),
                timestampMs = SystemClock.uptimeMillis(),
                utf8Text = bounded,
            ),
        )
        return super.setComposingText(text, newCursorPosition)
    }

    override fun finishComposingText(): Boolean {
        if (lastComposingLen > 0) {
            lastComposingLen = 0
            dispatchPacket(
                KaiPacket(
                    kind = KovaWireConstants.KAI_KIND_IME_PREEDIT,
                    arg0 = 0,
                    timestampMs = SystemClock.uptimeMillis(),
                    utf8Text = "",
                ),
            )
        }
        return super.finishComposingText()
    }

    override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
        val ts = SystemClock.uptimeMillis()
        repeat(beforeLength.coerceIn(0, 32)) {
            dispatchPacket(
                KaiPacket(
                    kind = KovaWireConstants.KAI_KIND_KEY,
                    arg0 = KeyEvent.KEYCODE_DEL,
                    timestampMs = ts,
                ),
            )
        }
        repeat(afterLength.coerceIn(0, 32)) {
            dispatchPacket(
                KaiPacket(
                    kind = KovaWireConstants.KAI_KIND_KEY,
                    arg0 = KeyEvent.KEYCODE_FORWARD_DEL,
                    timestampMs = ts,
                ),
            )
        }
        return super.deleteSurroundingText(beforeLength, afterLength)
    }

    override fun performEditorAction(editorAction: Int): Boolean {
        dispatchPacket(
            KaiPacket(
                kind = KovaWireConstants.KAI_KIND_IME_STATE,
                arg0 = 1,
                arg1 = editorAction,
                timestampMs = SystemClock.uptimeMillis(),
            ),
        )
        return true
    }

    private fun dispatchChunkedUtf8(kind: Int, text: String, cursorPos: Int) {
        if (text.isEmpty()) return
        val ts = SystemClock.uptimeMillis()
        var offset = 0
        while (offset < text.length) {
            val chunk = KaiPacketCodec.truncateUtf8ToCodePoint(text.substring(offset))
            if (chunk.isEmpty()) break
            dispatchPacket(
                KaiPacket(
                    kind = kind,
                    arg0 = cursorPos,
                    timestampMs = ts,
                    utf8Text = chunk,
                ),
            )
            offset += chunk.length
        }
    }
}
