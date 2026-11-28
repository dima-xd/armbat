package dev.armbat

import android.content.Context

/**
 * Where the archive's window lives.
 *
 * Embedded is the original arrangement: the guest is a view inside the
 * launcher's own activity, so the library stays in the task underneath and
 * closing the guest puts it back on screen. Standalone gives the guest an
 * activity of its own (see [GuestActivity]): it becomes the root of its own
 * task, shows up in recents as the running application, and the launcher is not
 * part of its window in any way.
 *
 * The choice belongs to the container and is read before a launch: the host
 * activity is settled before the guest's world exists.
 *
 * Standalone is the default because the guest world lives in a process of its
 * own (see the manifest): a game that exits or crashes takes that process with
 * it, and the library is still there when its process ends. Embedded keeps the
 * game inside the launcher, and with it the older rule that ended the whole
 * process when a world was mapped.
 */
object LaunchMode {
    private const val PREFS = "armbat.launch"
    private const val KEY_STANDALONE = "standalone"

    fun standalone(context: Context): Boolean =
        prefs(context).getBoolean(KEY_STANDALONE, true)

    fun setStandalone(context: Context, on: Boolean) {
        prefs(context).edit().putBoolean(KEY_STANDALONE, on).apply()
    }

    private fun prefs(context: Context) =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
}
