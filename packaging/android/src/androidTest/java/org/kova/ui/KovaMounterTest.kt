package org.kova.ui

import android.app.Activity
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.hardware.HardwareBuffer
import android.os.Build
import android.os.SystemClock
import android.text.Editable
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.inputmethod.BaseInputConnection
import android.widget.EditText
import android.widget.FrameLayout
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import org.junit.Assert.*
import org.junit.Test
import org.junit.runner.RunWith
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

class KovaTestActivity : Activity()

@RunWith(AndroidJUnit4::class)
class KovaMounterTest {
    private val instrumentation = InstrumentationRegistry.getInstrumentation()

    @Test
    fun nativeBatchMountsAndDefersComposingText() {
        lateinit var view: KovaView
        instrumentation.runOnMainSync { view = KovaView(instrumentation.targetContext) }
        view.mountBatch(batch(0 to 1, 0 to 2, 6 to 2, 0 to 3, 6 to 3, text = "初😀\u0000 value"))
        instrumentation.waitForIdleSync()
        lateinit var input: EditText
        instrumentation.runOnMainSync {
            assertEquals("初😀\u0000 value", view.hatch(2, KovaLabel::class.java)?.contentDescription)
            input = checkNotNull(view.hatch(3, EditText::class.java))
            assertEquals("tnum", input.fontFeatureSettings)
            assertEquals("初😀\u0000 value", input.text.toString())
            input.text.setSpan(Any(), 0, 1, Editable.SPAN_EXCLUSIVE_EXCLUSIVE)
            BaseInputConnection.setComposingSpans(input.text)
            view.flushDeferredText()
            assertTrue(view.hasMarkedText())
            assertTrue(view.isHumanEditing())
        }

        view.mountBatch(batch(6 to 3, text = "first"))
        view.mountBatch(batch(6 to 3, text = "latest"))
        instrumentation.waitForIdleSync()
        instrumentation.runOnMainSync {
            assertEquals("初😀\u0000 value", input.text.toString())
            BaseInputConnection.removeComposingSpans(input.text)
            view.flushDeferredText()
            assertFalse(view.hasMarkedText())
            assertEquals("latest", input.text.toString())
        }

        // Full-frame rejection precedes mutation, even after a valid removal.
        assertThrows(IllegalArgumentException::class.java) {
            view.mountBatch(batch(1 to 2, 6 to 99, text = "unknown node"))
        }
        instrumentation.runOnMainSync { assertNotNull(view.hatch(2, KovaLabel::class.java)) }
        view.mountBatch(batch(1 to 1))
        instrumentation.waitForIdleSync()
        instrumentation.runOnMainSync {
            assertNull(view.hatch(2, KovaLabel::class.java))
            assertNull(view.hatch(3, EditText::class.java))
        }
    }

    @Test
    fun nativeTextPreparationCachesAStaticLayoutPerWidthAndFeature() {
        val prepared = KovaTextMeasure.prepare("123456 123456", Int.MIN_VALUE, 20f, 75f)
        assertSame(prepared, KovaTextMeasure.prepare("123456 123456", Int.MIN_VALUE, 20f, 75f))
        assertEquals("tnum", prepared.layout.paint.fontFeatureSettings)
        assertTrue(prepared.layout.lineCount > 1)
        val wide = KovaTextMeasure.prepare("123456 123456", 0, 20f, 300f)
        assertEquals(1, wide.layout.lineCount)
        assertNull(wide.layout.paint.fontFeatureSettings)
    }

    @Test
    fun scrollRetainsPhysicalPixelsAcrossLayoutAndAcceptsExplicitResync() {
        lateinit var view: KovaView
        instrumentation.runOnMainSync { view = KovaView(instrumentation.targetContext) }
        view.mountBatch(batch(0 to 1, 0 to 4, 5 to 1, 5 to 4, 3 to 1,
            rootKind = 3, scrollY = 53.6f))
        instrumentation.waitForIdleSync()

        lateinit var scroll: PixelScroll
        fun layout() {
            view.measure(exact(100), exact(100))
            view.layout(0, 0, 100, 100)
        }
        instrumentation.runOnMainSync {
            scroll = checkNotNull(view.hatch(1, PixelScroll::class.java))
            layout()
            assertEquals(54, scroll.scrollY)
            scroll.scrollTo(0, 81)
        }

        view.mountBatch(batch(3 to 1, scrollY = 53.6f))
        instrumentation.waitForIdleSync()
        instrumentation.runOnMainSync { assertEquals(81, scroll.scrollY) }

        view.mountBatch(batch(5 to 4, childHeight = 100f))
        instrumentation.waitForIdleSync()
        instrumentation.runOnMainSync {
            layout()
            assertEquals(0, scroll.scrollY)
        }
        view.mountBatch(batch(5 to 4))
        instrumentation.waitForIdleSync()
        instrumentation.runOnMainSync {
            layout()
            assertEquals(81, scroll.scrollY)
        }

        // The engine's explicit Scroll operation can resync the same target
        // value after a user scroll. This enters through JNI's frame receiver.
        extension(view, 8, 9) { putFloat(0f).putFloat(53.6f).put(1) }
        instrumentation.runOnMainSync { assertEquals(54, scroll.scrollY) }
    }

    @Test
    fun dialogsReparentContentAndGpuSurfaceAcceptsAHardwareBuffer() {
        val screen = instrumentation.startActivitySync(
            Intent(instrumentation.targetContext, KovaTestActivity::class.java)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
        try {
            lateinit var view: KovaView
            instrumentation.runOnMainSync {
                view = KovaView(screen)
                screen.setContentView(view)
            }
            view.mountBatch(batch(0 to 1, 0 to 2, 5 to 1, 5 to 2, 6 to 2, text = "Native content"))
            instrumentation.waitForIdleSync()

            lateinit var label: KovaLabel
            instrumentation.runOnMainSync {
                label = checkNotNull(view.hatch(2, KovaLabel::class.java))
                assertSame(screen.window.decorView, label.rootView)
            }
            for (mode in listOf(1, 2)) {
                extension(view, 9, 10) { put(mode.toByte()).putInt(5).put("Title".toByteArray()) }
                instrumentation.runOnMainSync {
                    assertSame(label, view.hatch(2, KovaLabel::class.java))
                    assertNotSame(screen.window.decorView, label.rootView)
                }
                extension(view, 9, 5) { put(0).putInt(0) }
                instrumentation.runOnMainSync { assertSame(screen.window.decorView, label.rootView) }
            }

            extension(view, 10, 1) { put(1) }
            lateinit var gpu: KovaGpuView
            val ready = CountDownLatch(1)
            instrumentation.runOnMainSync {
                gpu = checkNotNull(view.gpuView(1))
                gpu.holder.addCallback(object : SurfaceHolder.Callback {
                    override fun surfaceCreated(holder: SurfaceHolder) {}
                    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                        ready.countDown()
                    }
                    override fun surfaceDestroyed(holder: SurfaceHolder) {}
                })
                if (gpu.holder.surface.isValid) ready.countDown()
            }
            assertTrue("GPU surface created", ready.await(5, TimeUnit.SECONDS))
            if (Build.VERSION.SDK_INT >= 29) {
                HardwareBuffer.create(100, 100, HardwareBuffer.RGBA_8888, 1,
                    HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or HardwareBuffer.USAGE_COMPOSER_OVERLAY).use {
                    val firstReleased = CountDownLatch(1)
                    assertTrue("native SurfaceControl accepted first HardwareBuffer",
                        gpu.present(it, -1, Runnable { firstReleased.countDown() }))
                    HardwareBuffer.create(100, 100, HardwareBuffer.RGBA_8888, 1,
                        HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or
                            HardwareBuffer.USAGE_COMPOSER_OVERLAY).use { next ->
                        val lastReleased = CountDownLatch(1)
                        assertTrue("native SurfaceControl accepted next HardwareBuffer",
                            gpu.present(next, -1, Runnable { lastReleased.countDown() }))
                        assertTrue("replaced GPU buffer released",
                            firstReleased.await(10, TimeUnit.SECONDS))
                        extension(view, 10, 1) { put(0) }
                        assertTrue("final GPU buffer released at teardown",
                            lastReleased.await(10, TimeUnit.SECONDS))
                    }
                }
            } else {
                extension(view, 10, 1) { put(0) }
            }
            instrumentation.runOnMainSync { assertNull(view.gpuView(1)) }
        } finally {
            instrumentation.runOnMainSync { screen.finish() }
        }
    }

    @Test
    fun initialDialogStateSurvivesUntilAttachedAndCloseArrives() {
        val screen = instrumentation.startActivitySync(
            Intent(instrumentation.targetContext, KovaTestActivity::class.java)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
        try {
            lateinit var view: KovaView
            instrumentation.runOnMainSync { view = KovaView(screen) }
            view.mountBatch(batch(0 to 1, 0 to 2, 5 to 1, 5 to 2, 6 to 2, text = "Native content"))
            extension(view, 9, 10) { put(1).putInt(5).put("Title".toByteArray()) }

            lateinit var label: KovaLabel
            instrumentation.runOnMainSync {
                label = checkNotNull(view.hatch(2, KovaLabel::class.java))
                assertSame(view, label.rootView)
                screen.setContentView(view)
            }
            instrumentation.waitForIdleSync()
            instrumentation.runOnMainSync {
                assertNotSame(screen.window.decorView, label.rootView)
                screen.setContentView(FrameLayout(screen))
            }
            instrumentation.waitForIdleSync()
            instrumentation.runOnMainSync { screen.setContentView(view) }
            instrumentation.waitForIdleSync()
            instrumentation.runOnMainSync {
                assertNotSame(screen.window.decorView, label.rootView)
                screen.setContentView(FrameLayout(screen))
            }
            instrumentation.waitForIdleSync()
            extension(view, 9, 5) { put(0).putInt(0) }
            instrumentation.runOnMainSync { screen.setContentView(view) }
            instrumentation.waitForIdleSync()
            instrumentation.runOnMainSync { assertSame(screen.window.decorView, label.rootView) }
        } finally {
            instrumentation.runOnMainSync { screen.finish() }
        }
    }

    @Test
    fun pureShearRendersAndHitTestsThroughTheLegacyAffinePath() {
        val context = instrumentation.targetContext
        lateinit var layout: PixelLayout
        lateinit var holder: AffineFrameLayout
        var touches = 0
        instrumentation.runOnMainSync {
            layout = PixelLayout(context)
            holder = AffineFrameLayout(context).apply {
                setBackgroundColor(Color.RED)
                setOnTouchListener { _, _ -> ++touches; true }
            }
            layout.addView(holder, PixelLayout.Box(0, 0, 100, 100))
            holder.setAffineMatrix(floatArrayOf(1f, 0.75f, 0f, 0f, 1f, 0f, 0f, 0f, 1f))
            layout.measure(exact(200), exact(200))
            layout.layout(0, 0, 200, 200)
        }

        val bitmap = Bitmap.createBitmap(200, 200, Bitmap.Config.ARGB_8888)
        instrumentation.runOnMainSync { layout.draw(Canvas(bitmap)) }
        assertEquals(Color.RED, bitmap.getPixel(125, 50))
        assertNotEquals(Color.RED, bitmap.getPixel(10, 150))

        val downTime = SystemClock.uptimeMillis()
        val hitDown = MotionEvent.obtain(downTime, downTime, MotionEvent.ACTION_DOWN, 125f, 50f, 0)
        val hitUp = MotionEvent.obtain(downTime, downTime + 1, MotionEvent.ACTION_UP, 125f, 50f, 0)
        val untransformedOnlyDown =
            MotionEvent.obtain(downTime, downTime + 2, MotionEvent.ACTION_DOWN, 10f, 50f, 0)
        val untransformedOnlyUp =
            MotionEvent.obtain(downTime, downTime + 3, MotionEvent.ACTION_UP, 10f, 50f, 0)
        instrumentation.runOnMainSync {
            assertTrue(layout.dispatchTouchEvent(hitDown))
            assertTrue(layout.dispatchTouchEvent(hitUp))
            assertFalse(layout.dispatchTouchEvent(untransformedOnlyDown))
            assertFalse(layout.dispatchTouchEvent(untransformedOnlyUp))
        }
        hitDown.recycle()
        hitUp.recycle()
        untransformedOnlyDown.recycle()
        untransformedOnlyUp.recycle()
        assertEquals(2, touches)
        bitmap.recycle()
    }

    @Test
    fun renderedAffineSelectsTransformedAndOrdinarySiblingsInZOrder() {
        val context = instrumentation.targetContext
        lateinit var layout: PixelLayout
        lateinit var transformed: AffineFrameLayout
        lateinit var ordinary: FrameLayout
        var transformedTouches = 0
        var ordinaryTouches = 0
        instrumentation.runOnMainSync {
            layout = PixelLayout(context)
            transformed = AffineFrameLayout(context).apply {
                setBackgroundColor(Color.RED)
                setOnTouchListener { _, event ->
                    if (event.actionMasked == MotionEvent.ACTION_DOWN) ++transformedTouches
                    true
                }
            }
            ordinary = FrameLayout(context).apply {
                setBackgroundColor(Color.BLUE)
                setOnTouchListener { _, event ->
                    if (event.actionMasked == MotionEvent.ACTION_DOWN) ++ordinaryTouches
                    true
                }
            }
            layout.addView(transformed, PixelLayout.Box(0, 0, 100, 100))
            layout.addView(ordinary, PixelLayout.Box(0, 0, 100, 100))
            transformed.applyAffine(floatArrayOf(1f, 0f, 70f, 0f, 1f, 0f, 0f, 0f, 1f))
            layout.measure(exact(200), exact(200))
            layout.layout(0, 0, 200, 200)
        }
        if (Build.VERSION.SDK_INT >= 29) assertNotNull(transformed.animationMatrix)

        fun tap(x: Float) {
            val downTime = SystemClock.uptimeMillis()
            val down = MotionEvent.obtain(downTime, downTime, MotionEvent.ACTION_DOWN, x, 50f, 0)
            val up = MotionEvent.obtain(downTime, downTime + 1, MotionEvent.ACTION_UP, x, 50f, 0)
            instrumentation.runOnMainSync {
                assertTrue(layout.dispatchTouchEvent(down))
                assertTrue(layout.dispatchTouchEvent(up))
            }
            down.recycle()
            up.recycle()
        }

        tap(20f)
        tap(80f)
        tap(120f)
        assertEquals(2, ordinaryTouches)
        assertEquals(1, transformedTouches)
    }

    @Test
    fun gpuSurfaceHandlesBurstPresentNullAndThrowingCallbacksAndDestroy() {
        val screen = instrumentation.startActivitySync(
            Intent(instrumentation.targetContext, KovaTestActivity::class.java)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        )
        try {
            lateinit var view: KovaView
            instrumentation.runOnMainSync {
                view = KovaView(screen)
                screen.setContentView(view)
            }
            view.mountBatch(batch(0 to 1, 5 to 1))
            instrumentation.waitForIdleSync()

            fun mountGpu(): KovaGpuView {
                extension(view, 10, 1) { put(1) }
                lateinit var gpu: KovaGpuView
                val ready = CountDownLatch(1)
                instrumentation.runOnMainSync {
                    gpu = checkNotNull(view.gpuView(1))
                    gpu.holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceCreated(holder: SurfaceHolder) {}
                        override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                            ready.countDown()
                        }
                        override fun surfaceDestroyed(holder: SurfaceHolder) {}
                    })
                    if (gpu.holder.surface.isValid) ready.countDown()
                }
                assertTrue("GPU surface created", ready.await(5, TimeUnit.SECONDS))
                return gpu
            }

            if (Build.VERSION.SDK_INT >= 29) {
                val gpu = mountGpu()
                val usage = HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or HardwareBuffer.USAGE_COMPOSER_OVERLAY
                val buffers = List(5) {
                    HardwareBuffer.create(64, 64, HardwareBuffer.RGBA_8888, 1, usage)
                }
                try {
                    val burstCount = AtomicInteger(0)
                    val burstLatch = CountDownLatch(2)
                    val throwingRuns = AtomicInteger(0)
                    val throwingLatch = CountDownLatch(1)
                    val finalCount = AtomicInteger(0)
                    val finalLatch = CountDownLatch(1)

                    assertTrue(gpu.present(buffers[0], -1, Runnable {
                        burstCount.incrementAndGet()
                        burstLatch.countDown()
                    }))
                    assertTrue(gpu.present(buffers[1], -1, Runnable {
                        burstCount.incrementAndGet()
                        burstLatch.countDown()
                    }))
                    assertTrue(gpu.present(buffers[2], -1, null))
                    assertTrue(gpu.present(buffers[3], -1, Runnable {
                        throwingRuns.incrementAndGet()
                        throwingLatch.countDown()
                        throw RuntimeException("simulated release callback failure")
                    }))
                    assertTrue(gpu.present(buffers[4], -1, Runnable {
                        finalCount.incrementAndGet()
                        finalLatch.countDown()
                    }))

                    assertTrue("consecutive callbacks released", burstLatch.await(10, TimeUnit.SECONDS))
                    assertTrue("throwing callback invoked", throwingLatch.await(10, TimeUnit.SECONDS))

                    extension(view, 10, 1) { put(0) }
                    assertTrue("final callback released at destroy", finalLatch.await(10, TimeUnit.SECONDS))
                    assertEquals(2, burstCount.get())
                    assertEquals(1, throwingRuns.get())
                    assertEquals(1, finalCount.get())

                    val rejected = AtomicInteger(0)
                    assertFalse(gpu.present(buffers[0], -1, Runnable { rejected.incrementAndGet() }))
                    assertEquals(0, rejected.get())
                    instrumentation.runOnMainSync { assertNull(view.gpuView(1)) }

                    val secondGpu = mountGpu()
                    assertTrue(secondGpu.present(buffers[0], -1, null))
                    extension(view, 10, 1) { put(0) }
                    instrumentation.runOnMainSync { assertNull(view.gpuView(1)) }
                } finally {
                    buffers.forEach { it.close() }
                }
            }
        } finally {
            instrumentation.runOnMainSync { screen.finish() }
        }
    }

    private fun extension(view: KovaView, opcode: Int, payloadSize: Int, payload: ByteBuffer.() -> Unit) {
        val size = 21 + payloadSize
        val frame = ByteBuffer.allocateDirect(size).order(ByteOrder.LITTLE_ENDIAN)
        frame.putInt(0x314d414b).putInt(size).putInt(1).putInt(0).put(opcode.toByte()).putInt(1)
        frame.payload()
        frame.flip()
        val receiver = KovaView::class.java.getDeclaredMethod("submitKovaFrame", ByteBuffer::class.java)
        receiver.isAccessible = true
        receiver.invoke(view, frame)
        instrumentation.waitForIdleSync()
    }

    private fun batch(vararg commands: Pair<Int, Int>, text: String = "", rootKind: Int = 0,
                      scrollY: Float = 0f, childHeight: Float = 300f): ByteBuffer {
        val utf8 = text.toByteArray()
        val size = 16 + 44 * commands.size + utf8.size
        val buffer = ByteBuffer.allocateDirect(size).order(ByteOrder.LITTLE_ENDIAN)
        buffer.putInt(0x31424d4b).putShort(1).putShort(0).putInt(size).putInt(commands.size)
        for ((opcode, id) in commands) {
            val start = buffer.position()
            buffer.putInt(opcode).putInt(id)
            when (opcode) {
                0 -> buffer.putInt(if (id == 1) 0 else 1).putInt(0).putInt(id)
                    .put(when (id) { 1 -> rootKind; 2 -> 1; 3 -> 5; else -> 0 }.toByte())
                3 -> buffer.putFloat(1f).putFloat(0f).putFloat(0f).putFloat(1f).putFloat(0f).putFloat(0f)
                    .putFloat(1f).putFloat(0f).putFloat(scrollY)
                5 -> buffer.putFloat(0f).putFloat(0f).putFloat(100f)
                    .putFloat(if (id == 1) 100f else childHeight).putFloat(0f)
                6 -> buffer.putInt(utf8.size).putInt(utf8.size).putInt(Int.MIN_VALUE).putFloat(16f)
            }
            buffer.position(start + 44)
        }
        buffer.put(utf8).flip()
        return buffer
    }
}
