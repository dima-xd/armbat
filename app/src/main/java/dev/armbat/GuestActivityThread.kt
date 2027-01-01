package dev.armbat

import android.app.Application
import android.content.pm.PackageManager

/**
 * The guest's Application, for code that asks the framework for it directly.
 *
 * On a device `ActivityThread.currentApplication()` answers the process's
 * Application, so an archive can reach its own AssetManager, package and
 * resources through it without holding a Context. The guest runs inside the
 * container's process: the platform's ActivityThread belongs to the container
 * and keeps the container's Application, whose assets are the launcher's
 * (Asphalt 8 opens `update.zip` from its own APK through this call and died
 * with FileNotFoundException when it received the launcher's AssetManager).
 *
 * [GuestDex] redirects the guest's `currentApplication()` calls here, and
 * [GuestLauncher] publishes the guest Application before its onCreate so the
 * answer matches the platform's timing.
 */
object GuestActivityThread {

    @Volatile
    private var application: Application? = null

    @Volatile
    private var packageManager: PackageManager? = null

    /** The replacement for `ActivityThread.currentApplication()`. */
    @JvmStatic
    fun currentApplication(): Application? = application

    /** The package manager native code reaches through the process context. */
    @JvmStatic
    fun packageManager(): PackageManager? = packageManager

    /** Publishes the guest process's Application before its onCreate. */
    fun bind(guest: Application) {
        application = guest
    }

    /** Publishes the archive-aware package manager before native init queries it. */
    fun bindPackageManager(manager: PackageManager) {
        packageManager = manager
    }

    /** Forgets the guest once its session is torn down. */
    fun unbind() {
        application = null
        packageManager = null
    }
}
