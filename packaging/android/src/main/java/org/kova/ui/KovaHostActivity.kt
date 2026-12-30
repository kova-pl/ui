package org.kova.ui

import android.content.ComponentCallbacks2
import android.content.res.Configuration
import android.os.Bundle
import android.os.SystemClock
import androidx.activity.BackEventCompat
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat

/**
 * Edge-to-edge host Activity bridging Android platform signals into KAI1 packets:
 * - WindowInsetsCompat (systemBars + displayCutout + IME visibility/height)
 * - Android 14+ predictive back gesture (OnBackPressedCallback)
 * - Lifecycle & dark/light theme changes
 */
open class KovaHostActivity : ComponentActivity() {
    protected lateinit var surfaceView: KovaSurfaceView
        private set

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        WindowCompat.setDecorFitsSystemWindows(window, false)

        surfaceView = KovaSurfaceView(this)
        setContentView(surfaceView)

        val density = resources.displayMetrics.density.coerceAtLeast(1f)
        ViewCompat.setOnApplyWindowInsetsListener(surfaceView) { _, insets ->
            val safe = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout(),
            )
            val ts = SystemClock.uptimeMillis()
            surfaceView.dispatchInputPacket(
                KaiPacket(
                    kind = KovaWireConstants.KAI_KIND_INSETS,
                    timestampMs = ts,
                    a = safe.top / density,
                    b = safe.bottom / density,
                    c = safe.left / density,
                    d = safe.right / density,
                ),
            )

            val imeVisible = insets.isVisible(WindowInsetsCompat.Type.ime())
            val imeHeight = insets.getInsets(WindowInsetsCompat.Type.ime()).bottom / density
            surfaceView.dispatchInputPacket(
                KaiPacket(
                    kind = KovaWireConstants.KAI_KIND_IME_STATE,
                    arg0 = if (imeVisible) 1 else 0,
                    timestampMs = ts,
                    b = imeHeight,
                ),
            )
            insets
        }

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackStarted(backEvent: BackEventCompat) {
                emitBack(KovaWireConstants.KAI_BACK_START, backEvent)
            }

            override fun handleOnBackProgressed(backEvent: BackEventCompat) {
                emitBack(KovaWireConstants.KAI_BACK_PROGRESS, backEvent)
            }

            override fun handleOnBackPressed() {
                surfaceView.dispatchInputPacket(
                    KaiPacket(
                        kind = KovaWireConstants.KAI_KIND_BACK_GESTURE,
                        arg0 = KovaWireConstants.KAI_BACK_COMMIT,
                        arg1 = KovaWireConstants.KAI_BACK_EDGE_LEFT,
                        timestampMs = SystemClock.uptimeMillis(),
                        a = 1f,
                    ),
                )
            }

            override fun handleOnBackCancelled() {
                surfaceView.dispatchInputPacket(
                    KaiPacket(
                        kind = KovaWireConstants.KAI_KIND_BACK_GESTURE,
                        arg0 = KovaWireConstants.KAI_BACK_CANCEL,
                        arg1 = KovaWireConstants.KAI_BACK_EDGE_LEFT,
                        timestampMs = SystemClock.uptimeMillis(),
                        a = 0f,
                    ),
                )
            }
        })
    }

    private fun emitBack(phase: Int, event: BackEventCompat) {
        val edge = if (event.swipeEdge == BackEventCompat.EDGE_RIGHT) {
            KovaWireConstants.KAI_BACK_EDGE_RIGHT
        } else {
            KovaWireConstants.KAI_BACK_EDGE_LEFT
        }
        surfaceView.dispatchInputPacket(
            KaiPacket(
                kind = KovaWireConstants.KAI_KIND_BACK_GESTURE,
                arg0 = phase,
                arg1 = edge,
                timestampMs = SystemClock.uptimeMillis(),
                a = event.progress,
            ),
        )
    }

    override fun onResume() {
        super.onResume()
        surfaceView.notifyLifecycle(KovaWireConstants.KAI_LIFECYCLE_RESUME)
    }

    override fun onPause() {
        surfaceView.notifyLifecycle(KovaWireConstants.KAI_LIFECYCLE_PAUSE)
        super.onPause()
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        if (level >= ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN) {
            surfaceView.notifyLifecycle(KovaWireConstants.KAI_LIFECYCLE_LOW_MEM)
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        val nightMode = newConfig.uiMode and Configuration.UI_MODE_NIGHT_MASK
        val state = if (nightMode == Configuration.UI_MODE_NIGHT_YES) {
            KovaWireConstants.KAI_LIFECYCLE_DARK_MODE
        } else {
            KovaWireConstants.KAI_LIFECYCLE_LIGHT_MODE
        }
        surfaceView.notifyLifecycle(state)
    }
}
