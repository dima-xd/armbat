package dev.armbat

import android.content.Context
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.UserManager
import android.widget.Toast
import java.util.WeakHashMap

/**
 * Framework calls that name the archive's package to a system service.
 *
 * The service checks that name against the caller's uid, and this process is
 * the container's. [GuestDex] redirects the archive's calls here.
 */
object GuestPackageCalls {

    /** The container's toast for each of the archive's, used on the main thread only. */
    private val containerToasts = WeakHashMap<Toast, Toast>()
    private val mainThread = Handler(Looper.getMainLooper())

    /**
     * The replacement for `Toast.show()`.
     *
     * A toast with its own view is a window of this process, which the framework
     * labels with the package of the toast's context. The window manager refuses
     * that with "Package X not in UID", uncaught on the main thread, so a toast
     * of the container shows the view instead. The system draws a text toast, so
     * that one has no window here.
     */
    @JvmStatic
    @Suppress("DEPRECATION")
    fun show(toast: Toast) {
        val container = GuestPendingIntents.host
        if (toast.view == null || container == null) {
            toast.show()
            return
        }
        onMainThread { containerToast(toast, container).show() }
    }

    /** The replacement for `Toast.cancel()`. */
    @JvmStatic
    fun cancel(toast: Toast) = onMainThread { (containerToasts[toast] ?: toast).cancel() }

    @Suppress("DEPRECATION")
    private fun containerToast(toast: Toast, container: Context): Toast =
        containerToasts.getOrPut(toast) { Toast(container) }.apply {
            view = toast.view
            duration = toast.duration
            setGravity(toast.gravity, toast.xOffset, toast.yOffset)
            setMargin(toast.horizontalMargin, toast.verticalMargin)
        }

    // A toast needs a Looper where it is made, and may be shown from a thread
    // that has none.
    private fun onMainThread(action: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) action() else mainThread.post(action)
    }

    /**
     * The replacement for `UserManager.getApplicationRestrictions(String)`.
     *
     * An application may ask about its own package only, and gets an empty
     * Bundle when nothing restricts it. The Play services client library asks
     * when Play services is missing, and does not catch the refusal.
     */
    @JvmStatic
    fun getApplicationRestrictions(manager: UserManager, packageName: String?): Bundle? =
        if (packageName == GuestActivityThread.currentApplication()?.packageName) {
            Bundle()
        } else {
            manager.getApplicationRestrictions(packageName)
        }
}
