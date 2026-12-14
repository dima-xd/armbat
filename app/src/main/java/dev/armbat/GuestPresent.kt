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

    /** Sharpens the frame the current context has just finished. */
    @JvmStatic
    fun present() {
        nativePresent()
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
        return true
    }

    /** `EGL14.eglSwapBuffers`, which is static already. See the EGL10 variant. */
    @JvmStatic
    fun eglSwapBuffers(display: android.opengl.EGLDisplay, surface: android.opengl.EGLSurface): Boolean {
        present()
        return true
    }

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
            target.onDrawFrame(gl)
            // The renderer has drawn and the framework has not swapped yet, which
            // is the one moment in a Java-owned EGL the frame is complete.
            present()
        }
    }
}
