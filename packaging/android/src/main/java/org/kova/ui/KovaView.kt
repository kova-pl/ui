package org.kova.ui

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.util.AttributeSet
import android.view.View
import android.widget.FrameLayout
import androidx.appcompat.view.ContextThemeWrapper
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.nio.ByteBuffer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

/** Embeddable Android mount root. Construct and access native views on the UI thread. */
class KovaView @JvmOverloads constructor(context: Context, attributes: AttributeSet? = null) :
    FrameLayout(context, attributes) {
    private val main = Handler(Looper.getMainLooper())
    private val mounter = KovaMounter(this)
    private var confirmation: KovaConfirmation? = null
    private var confirmationDialog: android.app.Dialog? = null
    @Volatile private var localEditing = false

    var onInput: ((nodeId: Int, value: String) -> Unit)? = null
    var onPress: ((nodeId: Int) -> Unit)? = null

    /** Replays a sealed, direct KMB1 buffer through the same native encoder used by C++ engines. */
    fun mountBatch(batch: ByteBuffer) {
        require(batch.isDirect) { "MountBatch requires a direct ByteBuffer" }
        nativeMountBatch(batch.slice())
    }

    fun <V : View> hatch(nodeId: Int, type: Class<V>): V? {
        val view = nativeViewOf(nodeId)
        return if (type.isInstance(view)) type.cast(view) else null
    }

    fun gpuView(nodeId: Int): KovaGpuView? {
        checkUiThread()
        return mounter.gpu(nodeId)
    }

    fun setHumanEditing(editing: Boolean) {
        checkUiThread()
        localEditing = editing
        mounter.localGuard = editing
    }

    fun isHumanEditing(): Boolean = localEditing || mounter.focused || mounter.marked
    fun hasMarkedText(): Boolean = mounter.marked

    fun flushDeferredText() {
        checkUiThread()
        mounter.editingChanged()
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        mounter.restoreDialogs()
    }

    override fun onDetachedFromWindow() {
        confirmation?.complete(0)
        confirmationDialog?.dismiss()
        mounter.closeDialogs()
        super.onDetachedFromWindow()
    }

    @Suppress("unused") // Called by JNI.
    private fun submitKovaFrame(buffer: ByteBuffer) = mounter.submit(buffer)

    @Suppress("unused")
    private fun nativeViewOf(nodeId: Int): View? {
        checkUiThread()
        return mounter.view(nodeId)
    }

    @Suppress("unused")
    private fun beginConfirmation(prompt: ByteArray): KovaConfirmation {
        val ticket = KovaConfirmation { expired ->
            main.post {
                if (confirmation === expired) confirmationDialog?.dismiss()
            }
        }
        // The native caller waits for the response. It must be an engine thread.
        if (Looper.myLooper() === Looper.getMainLooper()) {
            ticket.complete(0)
            return ticket
        }
        if (!main.post {
            if (ticket.done || confirmation != null || !isAttachedToWindow ||
                !hasWindowFocus() || isHumanEditing()) {
                ticket.complete(0)
                return@post
            }
            val themed = ContextThemeWrapper(context, R.style.KovaMaterial3)
            val shown = MaterialAlertDialogBuilder(themed)
                .setMessage(prompt.toString(Charsets.UTF_8))
                .setPositiveButton(android.R.string.ok) { _, _ -> ticket.complete(1) }
                .setNegativeButton(android.R.string.cancel) { _, _ -> ticket.complete(0) }
                .setOnCancelListener { ticket.complete(0) }
                .create()
            confirmation = ticket
            confirmationDialog = shown
            shown.setOnDismissListener {
                ticket.complete(0)
                if (confirmation === ticket) {
                    confirmation = null
                    confirmationDialog = null
                }
            }
            try {
                shown.show()
            } catch (_: android.view.WindowManager.BadTokenException) {
                confirmation = null
                confirmationDialog = null
                ticket.complete(0)
            }
        }) ticket.complete(0)
        return ticket
    }

    private fun checkUiThread() = check(Looper.myLooper() === Looper.getMainLooper()) {
        "Access the Kova native View tree on the UI thread"
    }

    @Suppress("unused") // Called by JNI.
    private fun runOnUiThreadAndWait(block: Long) {
        if (Looper.myLooper() === Looper.getMainLooper()) {
            nativeRunDispatch(block)
            return
        }
        val finished = CountDownLatch(1)
        check(main.post {
            try {
                nativeRunDispatch(block)
            } finally {
                finished.countDown()
            }
        }) { "Android UI looper has stopped" }
        finished.await()
    }

    private external fun nativeMountBatch(batch: ByteBuffer)
    private external fun nativeRunDispatch(block: Long)

    companion object {
        init { System.loadLibrary("kova_android") }
    }
}

internal class KovaConfirmation(private val expired: (KovaConfirmation) -> Unit) {
    private val result = AtomicInteger(-1)
    private val ready = CountDownLatch(1)
    val done: Boolean get() = result.get() != -1

    fun complete(decision: Int) {
        if (result.compareAndSet(-1, decision)) ready.countDown()
    }

    fun await(milliseconds: Long): Int {
        ready.await(milliseconds, TimeUnit.MILLISECONDS)
        return result.get()
    }

    fun cancel() {
        complete(0)
        expired(this)
    }
}
