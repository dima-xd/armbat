package dev.armbat

import android.opengl.EGLConfig
import android.opengl.EGLContext
import android.opengl.EGLDisplay
import org.junit.Test

class GuestPresentTest {
    // Compile the exact call that GuestDex redirects, without invoking EGL on the JVM.
    @Test
    fun egl14CreateContextAcceptsTheAttributeOffset() {
        val create: (EGLDisplay, EGLConfig, EGLContext?, IntArray?, Int) -> EGLContext? =
            GuestPresent::eglCreateContext
        org.junit.Assert.assertNotNull(create)
    }
}
