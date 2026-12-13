package org.kova.ui

import android.content.Context
import android.graphics.Rect
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.util.AttributeSet
import android.view.View
import android.view.accessibility.AccessibilityEvent
import android.view.accessibility.AccessibilityManager
import android.view.accessibility.AccessibilityNodeInfo
import android.view.accessibility.AccessibilityNodeProvider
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
    var onVirtualAxActivate: ((nodeId: Int, stableKey: String) -> Boolean)? = null

    /** Replays a sealed, direct KMB1 buffer through the same native encoder used by C++ engines. */
    fun mountBatch(batch: ByteBuffer) {
        require(batch.isDirect) { "MountBatch requires a direct ByteBuffer" }
        nativeMountBatch(batch.slice())
    }

    /**
     * Installs an on-demand Android `AccessibilityNodeProvider` on a mounted self-drawn surface
     * (`Canvas` / `VirtualList` / `MonoCodeSurface`). Queries native `VirtualAX` strictly when
     * Android `AccessibilityManager` (TalkBack / Switch Access / UIAutomator) is active.
     */
    fun bindVirtualAccessibility(nodeId: Int, nativeHostPtr: Long) {
        checkUiThread()
        val target = mounter.view(nodeId) ?: return
        target.importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_YES
        target.accessibilityDelegate = object : View.AccessibilityDelegate() {
            private val provider = KovaVirtualAxNodeProvider(this@KovaView, target, nodeId, nativeHostPtr)
            override fun getAccessibilityNodeProvider(host: View): AccessibilityNodeProvider = provider
        }
    }

    internal fun readVirtualAxItemsOnDemand(nativeHostPtr: Long, nodeId: Int): List<VirtualAxEntry> {
        if (nativeHostPtr == 0L) return emptyList()
        val am = context.getSystemService(Context.ACCESSIBILITY_SERVICE) as? AccessibilityManager
        if (am == null || !am.isEnabled) return emptyList()
        val raw = nativeVirtualAxSubtree(nativeHostPtr, nodeId)?.toString(Charsets.UTF_8) ?: return emptyList()
        if (raw.isEmpty()) return emptyList()
        val out = ArrayList<VirtualAxEntry>()
        for (line in raw.split('\n')) {
            if (line.isEmpty()) continue
            val parts = line.split('\t')
            if (parts.size < 9) continue
            out.add(
                VirtualAxEntry(
                    stableKey = parts[0],
                    roleCode = parts[1].toIntOrNull() ?: 0,
                    label = parts[2],
                    value = parts[3],
                    x = parts[4].toIntOrNull() ?: 0,
                    y = parts[5].toIntOrNull() ?: 0,
                    w = parts[6].toIntOrNull() ?: 0,
                    h = parts[7].toIntOrNull() ?: 0,
                    headingLevel = parts[8].toIntOrNull() ?: 0,
                )
            )
        }
        return out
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
    private external fun nativeVirtualAxSubtree(hostPtr: Long, nodeId: Int): ByteArray?

    companion object {
        init { System.loadLibrary("kova_android") }
    }
}

internal data class VirtualAxEntry(
    val stableKey: String,
    val roleCode: Int,
    val label: String,
    val value: String,
    val x: Int,
    val y: Int,
    val w: Int,
    val h: Int,
    val headingLevel: Int,
)

internal class KovaVirtualAxNodeProvider(
    private val root: KovaView,
    private val hostView: View,
    private val nodeId: Int,
    private val nativeHostPtr: Long,
) : AccessibilityNodeProvider() {
    private var focusedVirtualId: Int = HOST_VIEW_ID

    override fun createAccessibilityNodeInfo(virtualViewId: Int): AccessibilityNodeInfo? {
        val entries = root.readVirtualAxItemsOnDemand(nativeHostPtr, nodeId)
        if (virtualViewId == HOST_VIEW_ID) {
            val info = AccessibilityNodeInfo.obtain(hostView)
            hostView.onInitializeAccessibilityNodeInfo(info)
            for (i in entries.indices) {
                info.addChild(hostView, i + 1)
            }
            return info
        }
        val idx = virtualViewId - 1
        if (idx < 0 || idx >= entries.size) return null
        val item = entries[idx]
        val info = AccessibilityNodeInfo.obtain(hostView, virtualViewId)
        info.packageName = hostView.context.packageName
        info.className = when (item.roleCode) {
            1 -> "android.widget.Button"
            5 -> "android.widget.EditText"
            else -> "android.view.View"
        }
        info.contentDescription = if (item.value.isNotEmpty()) "${item.label}, ${item.value}" else item.label
        info.text = item.label
        info.isEnabled = !item.value.contains("disabled")
        info.isSelected = item.value.contains("selected")
        info.isFocusable = true
        info.isClickable = true
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            info.isHeading = item.headingLevel > 0
        }
        val axFocused = focusedVirtualId == virtualViewId
        info.isAccessibilityFocused = axFocused
        info.addAction(
            if (axFocused) AccessibilityNodeInfo.AccessibilityAction.ACTION_CLEAR_ACCESSIBILITY_FOCUS
            else AccessibilityNodeInfo.AccessibilityAction.ACTION_ACCESSIBILITY_FOCUS
        )
        info.addAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_CLICK)

        val loc = IntArray(2)
        hostView.getLocationOnScreen(loc)
        val screenRect = Rect(
            loc[0] + item.x,
            loc[1] + item.y,
            loc[0] + item.x + item.w.coerceAtLeast(1),
            loc[1] + item.y + item.h.coerceAtLeast(1),
        )
        info.setBoundsInScreen(screenRect)
        return info
    }

    override fun performAction(virtualViewId: Int, action: Int, arguments: Bundle?): Boolean {
        if (virtualViewId == HOST_VIEW_ID) {
            return hostView.performAccessibilityAction(action, arguments)
        }
        val entries = root.readVirtualAxItemsOnDemand(nativeHostPtr, nodeId)
        val idx = virtualViewId - 1
        if (idx < 0 || idx >= entries.size) return false
        return when (action) {
            AccessibilityNodeInfo.ACTION_ACCESSIBILITY_FOCUS -> {
                if (focusedVirtualId == virtualViewId) return false
                focusedVirtualId = virtualViewId
                hostView.invalidate()
                sendVirtualEvent(virtualViewId, AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUSED, entries[idx].label)
                true
            }
            AccessibilityNodeInfo.ACTION_CLEAR_ACCESSIBILITY_FOCUS -> {
                if (focusedVirtualId != virtualViewId) return false
                focusedVirtualId = HOST_VIEW_ID
                hostView.invalidate()
                sendVirtualEvent(virtualViewId, AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUS_CLEARED, entries[idx].label)
                true
            }
            AccessibilityNodeInfo.ACTION_CLICK -> {
                val handled = root.onVirtualAxActivate?.invoke(nodeId, entries[idx].stableKey) ?: false
                sendVirtualEvent(virtualViewId, AccessibilityEvent.TYPE_VIEW_CLICKED, entries[idx].label)
                handled || true
            }
            else -> false
        }
    }

    private fun sendVirtualEvent(virtualViewId: Int, eventType: Int, text: String) {
        val am = hostView.context.getSystemService(Context.ACCESSIBILITY_SERVICE) as? AccessibilityManager ?: return
        if (!am.isEnabled) return
        val ev = AccessibilityEvent.obtain(eventType)
        ev.packageName = hostView.context.packageName
        ev.className = "android.view.View"
        ev.text.add(text)
        ev.setSource(hostView, virtualViewId)
        hostView.parent?.requestSendAccessibilityEvent(hostView, ev)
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
