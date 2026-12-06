package org.kova.ui

import android.content.Context
import android.hardware.HardwareBuffer
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView

/** Surface owned by a mounted GPU node. A renderer can use [holder] on API 28. */
class KovaGpuView internal constructor(context: Context) : SurfaceView(context), SurfaceHolder.Callback {
    private var control = 0L
    private var bufferWidth = 0
    private var bufferHeight = 0

    init {
        setZOrderMediaOverlay(true)
        holder.addCallback(this)
    }

    @Synchronized
    override fun surfaceCreated(holder: SurfaceHolder) {
        control = nativeCreateControl(holder.surface)
    }

    @Synchronized
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        bufferWidth = width
        bufferHeight = height
    }

    @Synchronized
    override fun surfaceDestroyed(holder: SurfaceHolder) {
        if (control != 0L) nativeDestroyControl(control)
        control = 0
        bufferWidth = 0
        bufferHeight = 0
    }

    /**
     * Presents the producer's buffer on API 29+. The producer owns its buffer
     * reference. [onReleased] runs on an arbitrary thread once the framework
     * has released this submission, including the final buffer at teardown.
     */
    @JvmOverloads
    @Synchronized
    fun present(buffer: HardwareBuffer, acquireFenceFd: Int = -1, onReleased: Runnable? = null): Boolean =
        control != 0L && !buffer.isClosed && bufferWidth > 0 && bufferHeight > 0 &&
            nativePresent(control, buffer, acquireFenceFd, bufferWidth, bufferHeight, onReleased)

    private external fun nativeCreateControl(surface: Surface): Long
    private external fun nativeDestroyControl(control: Long)
    private external fun nativePresent(control: Long, buffer: HardwareBuffer, fence: Int,
                                       width: Int, height: Int, onReleased: Runnable?): Boolean
}
