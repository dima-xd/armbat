package dev.armbat

import android.opengl.EGL14
import android.opengl.GLSurfaceView
import javax.microedition.khronos.egl.EGL10
import javax.microedition.khronos.egl.EGLConfig
import javax.microedition.khronos.egl.EGLDisplay
import javax.microedition.khronos.egl.EGLSurface
import javax.microedition.khronos.opengles.GL10

/**
 * The presentation of an application whose EGL lives in Java.
 *
 * The container sees an engine only when the engine itself calls EGL: a native
 * engine creates its window surface through the guest's `libEGL`, that call is
 * ours, and the frame is sharpened between the last draw and the swap. Engines
 * that let the framework present -- Marmalade's loader, every GLSurfaceView,
 * anything using `EGL10` or `EGL14` from Java -- go around the container, so the
 * finished frame is caught here instead, on the thread that presents, with its
 * context current and one swap away from the panel.
 *
 * The calls arrive because [GuestDex] rewrites the archive's `eglSwapBuffers` and
 * `GLSurfaceView.setRenderer` to point here. The prototypes are the framework's
 * own, so a call site needs no other change and the answer is what the framework
 * would have returned.
 */
object GuestPresent {

    /** Counted up with every picture; read by the menu's fps line. Only the drawing thread writes it. */
    @Volatile var pictures = 0
        private set

    /** Sharpens the frame the current context has just finished. */
    @JvmStatic
    fun present() {
        nativePresent()
        pictures++
        GuestNatives.rioBudget(maxOf(paceNanos, panelNanos) / 1e6f)
        FrameStats.frame(pace())
    }

    /**
     * Time between frames while saving power, 0 = as fast as the panel. Asking
     * for a 60 Hz panel does not slow the game down by itself. Set by
     * GuestActivity, which lives in the same process.
     */
    @JvmField
    @Volatile
    var paceNanos = 0L

    /** Time one picture stays on the panel; set by GuestActivity. */
    @JvmField
    @Volatile
    var panelNanos = 11_111_111L

    private val pacer = Pacer()

    /** The screen's beat as it really is (a mode that was asked for may not have been given): when, and how long. Written by the interface's thread, once a second. */
    @Volatile private var beatAt = 0L
    @Volatile private var beat = 0L
    @Volatile private var beatAsked = 0L
    private val main = android.os.Handler(android.os.Looper.getMainLooper())
    private val listen = Runnable {
        android.view.Choreographer.getInstance().postFrameCallback { first ->
            android.view.Choreographer.getInstance().postFrameCallback { second ->
                val long = second - first
                if (long in 4_000_000L..40_000_000L) {
                    val was = beat                                               // a missed callback makes two beats of one: only a second one alike is believed
                    if (was == 0L || Math.abs(long - was) < was / 20) { beat = if (was == 0L) long else (was * 7 + long) / 8; beatAt = second; odd = 0L }
                    else if (Math.abs(long - odd) < long / 20) { beat = long; beatAt = second; odd = 0L } else odd = long
                }
            }
        }
    }
    private var odd = 0L
    @Volatile private var paceOn = true

    private val files by lazy { (Class.forName("android.app.ActivityThread").getMethod("currentApplication").invoke(null) as android.content.Context).filesDir }

    /** Waits for the frame's own moment and answers how long it waited. */
    private fun pace(): Long {
        val period = paceNanos
        if (period <= 0L) {
            pacer.reset()
            return 0L
        }
        val start = System.nanoTime()
        if (start - beatAsked > 1_000_000_000L) {
            beatAsked = start; main.post(listen)
            paceOn = runCatching { java.io.File(files, "rio_pace").readText().trim() != "0" }.getOrDefault(true)
        }
        pacer.next(start, period, if (paceOn) beat else 0L, beatAt)
        val deadline = pacer.due
        if (pacer.show > 0L) runCatching {
            android.opengl.EGLExt.eglPresentationTimeANDROID(EGL14.eglGetCurrentDisplay(), EGL14.eglGetCurrentSurface(EGL14.EGL_DRAW), pacer.show)
        }
        while (true) {
            val left = deadline - System.nanoTime()
            if (left <= 0L || Thread.currentThread().isInterrupted) {
                break
            }
            java.util.concurrent.locks.LockSupport.parkNanos(left)
        }
        return System.nanoTime() - start
    }

    /**
     * Revival diagnostics: once every 5 s, frames per second, the average and
     * worst frame time, and how many frames took longer than 33 ms and 50 ms
     * (visible stutters). Lets a log show exactly when and how hard it hitches.
     */
    private object FrameStats {
        private var windowStart = 0L
        @Volatile private var last = 0L
        @Volatile private var sampledFor = 0L
        private var sampledCount = 0
        private var hitchLogs = 0

        /**
         * Hitch profiler: while a frame is overdue (45 ms, 100 ms, 200 ms),
         * asks the native side where the render thread is, so the log names
         * what each stutter waited on.
         */
        private val watchdog = Thread({
            while (true) {
                try {
                    Thread.sleep(3)
                } catch (_: InterruptedException) {
                    return@Thread
                }
                val start = last
                if (start == 0L || hitchLogs >= 6000) continue
                val overdue = (System.nanoTime() - start) / 1_000_000L
                if (sampledFor != start) {
                    sampledFor = start
                    sampledCount = 0
                }
                val due = when (sampledCount) { 0 -> 20L; 1 -> 27L; 2 -> 34L; 3 -> 45L; 4 -> 60L; 5 -> 80L; 6 -> 100L; 7 -> 200L; else -> Long.MAX_VALUE }
                if (overdue >= due && overdue < 5000L) {
                    sampledCount++
                    hitchLogs++
                    try {
                        GuestNatives.sampleRenderThread(overdue.toInt())
                    } catch (_: Throwable) {
                        hitchLogs = 6000
                    }
                }
            }
        }, "RioHitch").apply { isDaemon = true }

        @Volatile private var started = false
        private var frames = 0
        private var worst = 0L
        private var over33 = 0
        private var over50 = 0
        private var translatedBefore = 0L
        private var translatedWindow = 0L
        private var slow = 0
        private var slowTranslating = 0
        private var slowTranslated = 0L
        private var cpuBefore = 0L
        private var longLogs = 0

        // Tell the system this is the game's frame thread. On the tablet the
        // spikes were whole frames that ran slow with every other thread idle:
        // the scheduler parks the thread on a slower core or clock between
        // bursts. A performance-hint session with an 11 ms target keeps the
        // clocks up for it, and a display priority keeps it off the back of the
        // run queue.
        private var hint: android.os.PerformanceHintManager.Session? = null

        // Live switch: files/rio_hint holds the target in microseconds, 0 = off.
        // Read every 5 s window so it can be A/B tested without a restart.
        private var hintTarget = 0L
        private var hintFileStamp = -1L

        private fun readHintTarget(): Long = runCatching {
            val ctx = Class.forName("android.app.ActivityThread")
                .getMethod("currentApplication").invoke(null) as android.content.Context
            val f = java.io.File(ctx.filesDir, "rio_hint")
            hintFileStamp = if (f.exists()) f.lastModified() else 0L
            if (!f.exists()) 11_100_000L else f.readText().trim().toLong() * 1000L
        }.getOrDefault(11_100_000L)

        private fun recheckHint() {
            val stamp = runCatching {
                val ctx = Class.forName("android.app.ActivityThread")
                    .getMethod("currentApplication").invoke(null) as android.content.Context
                val f = java.io.File(ctx.filesDir, "rio_hint")
                if (f.exists()) f.lastModified() else 0L
            }.getOrDefault(hintFileStamp)
            if (stamp == hintFileStamp) return
            val target = readHintTarget()
            if (target == hintTarget) return
            hintTarget = target
            runCatching { hint?.close() }
            hint = null
            if (android.os.Build.VERSION.SDK_INT >= 31 && target > 0L) {
                runCatching {
                    val ctx = Class.forName("android.app.ActivityThread")
                        .getMethod("currentApplication").invoke(null) as android.content.Context
                    hint = ctx.getSystemService(android.os.PerformanceHintManager::class.java)
                        ?.createHintSession(intArrayOf(android.os.Process.myTid()), target)
                }
            }
            ArmbatLog.i("RioFrames", "hint target=" + target / 1000 + "us session=" + (hint != null))
        }

        private fun boostThread() {
            runCatching {
                android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY)
            }.onFailure {
                runCatching { android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DISPLAY) }
            }
            hintTarget = readHintTarget()
            if (android.os.Build.VERSION.SDK_INT >= 31 && hintTarget > 0L) {
                runCatching {
                    val ctx = Class.forName("android.app.ActivityThread")
                        .getMethod("currentApplication").invoke(null) as? android.content.Context
                        ?: return@runCatching
                    val mgr = ctx.getSystemService(android.os.PerformanceHintManager::class.java)
                    hint = mgr?.createHintSession(intArrayOf(android.os.Process.myTid()), hintTarget)
                }
            }
            ArmbatLog.i("RioFrames", "frame thread boost prio=" +
                android.os.Process.getThreadPriority(android.os.Process.myTid()) + " hint=" + (hint != null))
        }

        /** [waited] is the part of this frame spent waiting on purpose (see [pace]). */
        fun frame(waited: Long) {
            val now = System.nanoTime()
            if (!started) {
                started = true
                watchdog.start()
                boostThread()
            }
            hint?.let { h ->
                if (last != 0L) runCatching { h.reportActualWorkDuration(maxOf(now - last - waited, 1L)) }
            }
            if (last != 0L) {
                val dt = now - last
                if (dt > worst) worst = dt
                val translated = GuestNatives.rioTranslated()
                val fresh = translated - translatedBefore
                translatedBefore = translated
                translatedWindow += fresh
                if (dt > 22_000_000L) {
                    slow++
                    if (fresh > 0) slowTranslating++
                    slowTranslated += fresh
                    if (longLogs++ < 4000) {
                        ArmbatLog.i("RioLong", "%dms translated=%d".format(dt / 1_000_000L, fresh))
                    }
                }
                if (dt > 33_000_000L) over33++
                if (dt > 50_000_000L) over50++
            } else {
                windowStart = now
            }
            last = now
            frames++
            val span = now - windowStart
            if (span >= 5_000_000_000L) {
                val fps = frames * 1e9 / span
                // What a frame costs this thread, whatever the refresh rate caps it to.
                val cpu = android.os.Debug.threadCpuTimeNanos()
                ArmbatLog.i(
                    "RioFrames",
                    String.format(
                        java.util.Locale.US,
                        "fps=%.1f avg=%.1fms worst=%.1fms stutters>33ms=%d >50ms=%d slow>22ms=%d translating=%d (%d of %d instr) cpu=%.2fms",
                        fps, span / 1e6 / frames, worst / 1e6, over33, over50,
                        slow, slowTranslating, slowTranslated, translatedWindow,
                        (cpu - cpuBefore) / 1e6 / frames,
                    ),
                )
                windowStart = now
                cpuBefore = cpu
                recheckHint()
                frames = 0
                worst = 0L
                over33 = 0
                over50 = 0
                slow = 0
                slowTranslating = 0
                slowTranslated = 0L
                translatedWindow = 0L
            }
        }
    }

    /** The native half; called once per presentation, never on its own. */
    private external fun nativePresent()

    /**
     * `EGL10.eglSwapBuffers` and `EGL11.eglSwapBuffers`, as a static call.
     *
     * The swap itself is not performed. An engine that renders as a
     * `GLSurfaceView.Renderer` is presented by the framework, which swaps once
     * after `onDrawFrame` returns; an engine that also swaps from Java inside
     * its own frame splits that frame in two. Everything it draws after the
     * inner swap lands in a buffer the next frame clears before any swap can
     * show it, so those elements (a menu's buttons, a level's first character)
     * never reach the panel. The call still answers success, and the framework's
     * own swap then presents the frame whole.
     */
    @JvmStatic
    fun eglSwapBuffers(egl: EGL10, display: EGLDisplay, surface: EGLSurface): Boolean {
        present()
        // Inside the framework GLSurfaceView's onDrawFrame the framework swaps
        // once afterwards, so the inner swap is dropped (see above). Anything
        // else -- an engine with its own copy of GLSurfaceView (Gameloft's
        // Gangstar Rio), or a plain Java render loop -- owns the swap: dropping
        // it means no frame ever reaches the panel.
        if (inFrameworkFrame.get() == true) {
            return true
        }
        return egl.eglSwapBuffers(display, surface)
    }

    /** `EGL14.eglSwapBuffers`, which is static already. See the EGL10 variant. */
    @JvmStatic
    fun eglSwapBuffers(display: android.opengl.EGLDisplay, surface: android.opengl.EGLSurface): Boolean {
        present()
        if (inFrameworkFrame.get() == true) {
            return true
        }
        return EGL14.eglSwapBuffers(display, surface)
    }

    /** True while the framework GLSurfaceView's onDrawFrame runs on this thread. */
    private val inFrameworkFrame = ThreadLocal<Boolean>()

    /**
     * `GLSurfaceView.setRenderer`, with the renderer wrapped so that the frame it
     * draws is sharpened before the framework's own swap.
     */
    @JvmStatic
    fun setRenderer(view: GLSurfaceView, renderer: GLSurfaceView.Renderer) {
        // A second call with the same renderer must not wrap what is already a
        // wrapper: the frame would be sharpened twice.
        if (renderer is Presenting) {
            view.setRenderer(renderer)
            return
        }
        view.setRenderer(Presenting(renderer))
    }

    /** The archive's renderer, with the presentation appended to each frame. */
    private class Presenting(
        private val target: GLSurfaceView.Renderer,
    ) : GLSurfaceView.Renderer {

        override fun onSurfaceCreated(gl: GL10?, config: EGLConfig?) {
            target.onSurfaceCreated(gl, config)
        }

        override fun onSurfaceChanged(gl: GL10?, width: Int, height: Int) {
            target.onSurfaceChanged(gl, width, height)
        }

        override fun onDrawFrame(gl: GL10?) {
            inFrameworkFrame.set(true)
            try {
                target.onDrawFrame(gl)
            } finally {
                inFrameworkFrame.set(false)
            }
            // The renderer has drawn and the framework has not swapped yet, which
            // is the one moment in a Java-owned EGL the frame is complete.
            present()
        }
    }
}
