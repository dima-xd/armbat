package dev.armbat

import android.content.Context
import android.content.ContextWrapper
import android.os.Bundle
import android.os.UserManager
import android.widget.Toast
import java.lang.reflect.Field

/**
 * Framework calls that name the archive's package to a system service.
 *
 * The service checks that name against the caller's uid, and this process is
 * the container's. [GuestDex] redirects the archive's calls here.
 */
object GuestPackageCalls {

    /**
     * The replacement for `Toast.show()`.
     *
     * A toast with its own view is a window of this process, which the framework
     * labels with the package of the toast's context. The window manager refuses
     * that with "Package X not in UID", uncaught on the main thread. The system
     * draws a text toast, so that one has no window here.
     */
    @JvmStatic
    @Suppress("DEPRECATION")
    fun show(toast: Toast) {
        if (toast.view != null) {
            runCatching { nameContainer(toast) }
                .onFailure { ArmbatLog.w("Armbat", "toast owner: $it") }
        }
        toast.show()
    }

    /** Has the toast's ToastPresenter label its window with the container's package. */
    private fun nameContainer(toast: Toast) {
        val handler = field(Toast::class.java, "mTN").get(toast)!!
        val presenter = field(handler.javaClass, "mPresenter").get(handler)!!
        // Since 14 it keeps the name, before that it asks the context.
        val name = runCatching { field(presenter.javaClass, "mContextPackageName") }.getOrNull()
        if (name != null) {
            name.set(presenter, BuildConfig.APPLICATION_ID)
            return
        }
        val context = field(presenter.javaClass, "mContext")
        context.set(
            presenter,
            object : ContextWrapper(context.get(presenter) as Context) {
                override fun getPackageName(): String = BuildConfig.APPLICATION_ID
            },
        )
    }

    private fun field(owner: Class<*>, name: String): Field =
        owner.getDeclaredField(name).apply { isAccessible = true }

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
