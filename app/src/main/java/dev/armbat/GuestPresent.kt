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
 * The calls arrive because [GuestDex] rewrites the archive's EGL lifecycle calls, swaps and
 * `GLSurfaceView.setRenderer` to point here. The prototypes are the framework's
 * own, so a call site needs no other change and the answer is what the framework
 * would have returned.
 */
object GuestPresent {

    private const val EGL_OPENGL_ES_BIT = 0x0001
    private const val EGL_OPENGL_ES3_BIT = 0x0040

    /**
     * True on a thread that is inside a renderer the container wrapped. Set
     * only there, because a swap seen outside it has no framework swap behind
     * it and has to be performed.
     */
    private val insideFrame = ThreadLocal.withInitial { false }

    /** Sharpens the frame the current context has just finished. */
    @JvmStatic
    fun present() {
        nativePresent()
    }

    /** The native half; called once per presentation, never on its own. */
    private external fun nativePresent()

    /** Tells the native half that the current context is a new one. */
    private external fun nativeContextCreated()

    // Tells the native half that a Java EGL call changed context lifetime.
    private external fun nativeContextChanged()

    @JvmStatic
    fun eglCreateContext(
        egl: EGL10,
        display: EGLDisplay,
        config: EGLConfig,
        shareContext: javax.microedition.khronos.egl.EGLContext?,
        attribList: IntArray?,
    ): javax.microedition.khronos.egl.EGLContext? {
        val context = egl.eglCreateContext(display, config, shareContext, attribList)
        if (context != null) {
            nativeContextChanged()
        }
        return context
    }

    @JvmStatic
    fun eglDestroyContext(
        egl: EGL10,
        display: EGLDisplay,
        context: javax.microedition.khronos.egl.EGLContext,
    ): Boolean {
        val destroyed = egl.eglDestroyContext(display, context)
        if (destroyed) {
            nativeContextChanged()
        }
        return destroyed
    }

    @JvmStatic
    fun eglTerminate(egl: EGL10, display: EGLDisplay): Boolean {
        val terminated = egl.eglTerminate(display)
        if (terminated) {
            nativeContextChanged()
        }
        return terminated
    }

    @JvmStatic
    fun eglCreateContext(
        display: android.opengl.EGLDisplay,
        config: android.opengl.EGLConfig,
        shareContext: android.opengl.EGLContext?,
        attribList: IntArray?,
        offset: Int,
    ): android.opengl.EGLContext? {
        val context = EGL14.eglCreateContext(display, config, shareContext, attribList, offset)
        if (context != null) {
            nativeContextChanged()
        }
        return context
    }

    @JvmStatic
    fun eglDestroyContext(
        display: android.opengl.EGLDisplay,
        context: android.opengl.EGLContext,
    ): Boolean {
        val destroyed = EGL14.eglDestroyContext(display, context)
        if (destroyed) {
            nativeContextChanged()
        }
        return destroyed
    }

    @JvmStatic
    fun eglTerminate(display: android.opengl.EGLDisplay): Boolean {
        val terminated = EGL14.eglTerminate(display)
        if (terminated) {
            nativeContextChanged()
        }
        return terminated
    }

    /**
     * `EGL10.eglSwapBuffers` and `EGL11.eglSwapBuffers`, as a static call.
     *
     * A swap inside a renderer the container wrapped is redundant: the
     * framework swaps once more right after `onDrawFrame` returns, and that
     * second swap presents the frame whole. Every other swap is the archive's
     * only presentation -- an archive that ships its own copy of the surface
     * view, and Marmalade's loader, never get a framework swap -- so it has to
     * reach the panel, or the engine renders forever into a buffer nobody
     * composites.
     */
    @JvmStatic
    fun eglSwapBuffers(egl: EGL10, display: EGLDisplay, surface: EGLSurface): Boolean {
        if (insideFrame.get() == true) {
            return true
        }
        present()
        return egl.eglSwapBuffers(display, surface)
    }

    /** `EGL14.eglSwapBuffers`, which is static already. See the EGL10 variant. */
    @JvmStatic
    fun eglSwapBuffers(display: android.opengl.EGLDisplay, surface: android.opengl.EGLSurface): Boolean {
        if (insideFrame.get() == true) {
            return true
        }
        present()
        return EGL14.eglSwapBuffers(display, surface)
    }

    /**
     * `GLSurfaceView.setRenderer`, with the renderer wrapped so that the frame it
     * draws is sharpened before the framework's own swap.
     */
    @JvmStatic
    fun setRenderer(view: GLSurfaceView, renderer: GLSurfaceView.Renderer) {
        // Keep the archive's EGL objects alive while another activity covers it.
        view.setPreserveEGLContextOnPause(true)
        // A second call with the same renderer must not wrap what is already a
        // wrapper: the frame would be sharpened twice.
        if (renderer is Presenting) {
            view.setRenderer(renderer)
            return
        }
        view.setRenderer(Presenting(renderer))
    }

    /** Overload for calls verified through an interface the view implements. */
    @JvmStatic
    fun setRenderer(view: Any, renderer: GLSurfaceView.Renderer) {
        setRenderer(view as GLSurfaceView, renderer)
    }

    /** Keeps the archive's color choice but adds depth when the driver offers it. */
    @JvmStatic
    fun setEGLConfigChooser(view: Any, chooser: GLSurfaceView.EGLConfigChooser) {
        (view as GLSurfaceView).setEGLConfigChooser(DepthConfigChooser(chooser))
    }

    private class DepthConfigChooser(
        private val target: GLSurfaceView.EGLConfigChooser,
    ) : GLSurfaceView.EGLConfigChooser {
        override fun chooseConfig(egl: EGL10, display: EGLDisplay): EGLConfig? {
            val chosen = target.chooseConfig(egl, display) ?: return null
            if (attribute(egl, display, chosen, EGL10.EGL_DEPTH_SIZE) >= 16) {
                return chosen
            }
            return depthConfig(egl, display, chosen) ?: chosen
        }
    }

    private fun attribute(
        egl: EGL10,
        display: EGLDisplay,
        config: EGLConfig,
        name: Int,
    ): Int {
        val value = IntArray(1)
        return if (egl.eglGetConfigAttrib(display, config, name, value)) value[0] else -1
    }

    private fun depthConfig(
        egl: EGL10,
        display: EGLDisplay,
        original: EGLConfig,
    ): EGLConfig? {
        val count = IntArray(1)
        if (!egl.eglGetConfigs(display, null, 0, count) || count[0] <= 0) {
            return null
        }
        val configs = arrayOfNulls<EGLConfig>(count[0])
        if (!egl.eglGetConfigs(display, configs, count[0], count)) {
            return null
        }
        val red = attribute(egl, display, original, EGL10.EGL_RED_SIZE)
        val green = attribute(egl, display, original, EGL10.EGL_GREEN_SIZE)
        val blue = attribute(egl, display, original, EGL10.EGL_BLUE_SIZE)
        val alpha = attribute(egl, display, original, EGL10.EGL_ALPHA_SIZE)
        val samples = attribute(egl, display, original, EGL10.EGL_SAMPLES)
        val sampleBuffers = attribute(egl, display, original, EGL10.EGL_SAMPLE_BUFFERS)
        val renderable = attribute(egl, display, original, EGL10.EGL_RENDERABLE_TYPE)
        val esBits = EGL_OPENGL_ES_BIT or EGL14.EGL_OPENGL_ES2_BIT or EGL_OPENGL_ES3_BIT
        val required = renderable and esBits
        var shallow: EGLConfig? = null
        for (config in configs) {
            if (config == null) continue
            if (attribute(egl, display, config, EGL10.EGL_SURFACE_TYPE) and
                EGL10.EGL_WINDOW_BIT == 0
            ) continue
            if (attribute(egl, display, config, EGL10.EGL_RED_SIZE) != red ||
                attribute(egl, display, config, EGL10.EGL_GREEN_SIZE) != green ||
                attribute(egl, display, config, EGL10.EGL_BLUE_SIZE) != blue ||
                attribute(egl, display, config, EGL10.EGL_ALPHA_SIZE) != alpha ||
                attribute(egl, display, config, EGL10.EGL_SAMPLES) != samples ||
                attribute(egl, display, config, EGL10.EGL_SAMPLE_BUFFERS) != sampleBuffers ||
                attribute(egl, display, config, EGL10.EGL_RENDERABLE_TYPE) and required != required
            ) continue
            val depth = attribute(egl, display, config, EGL10.EGL_DEPTH_SIZE)
            if (depth < 16) continue
            val stencil = attribute(egl, display, config, EGL10.EGL_STENCIL_SIZE)
            if (stencil >= 8) return config
            if (shallow == null || depth > attribute(egl, display, shallow, EGL10.EGL_DEPTH_SIZE)) {
                shallow = config
            }
        }
        return shallow
    }

    /** The archive's renderer, with the presentation appended to each frame. */
    private class Presenting(
        private val target: GLSurfaceView.Renderer,
    ) : GLSurfaceView.Renderer {

        override fun onSurfaceCreated(gl: GL10?, config: EGLConfig?) {
            nativeContextCreated()
            target.onSurfaceCreated(gl, config)
        }

        override fun onSurfaceChanged(gl: GL10?, width: Int, height: Int) {
            target.onSurfaceChanged(gl, width, height)
        }

        override fun onDrawFrame(gl: GL10?) {
            val previous = insideFrame.get()
            insideFrame.set(true)
            try {
                target.onDrawFrame(gl)
            } finally {
                insideFrame.set(previous)
            }
            // The renderer has drawn and the framework has not swapped yet, which
            // is the one moment in a Java-owned EGL the frame is complete.
            present()
        }
    }
}
