package dev.armbat

import android.app.Activity

/**
 * Routes guest task requests through the activity that hosts the guest.
 *
 * Guest bytecode is rewritten to call these helpers instead of the framework
 * methods. The call site names the archive's own activity subclass, not
 * [Activity], and shares the host's real task token, so calling the framework
 * directly would move the whole container task to the back or refuse the
 * call for an embedded activity. The host knows which guest activity is on
 * screen and which starts are still queued, and answers with the guest task
 * model instead.
 */
object GuestTasks {

    /**
     * The replacement for `Activity.moveTaskToBack(Z)Z`.
     *
     * The first parameter is Object so the rewritten static call verifies for
     * any class that declares the same signature; the concrete activity is
     * checked here. A non-guest receiver keeps the framework behaviour.
     */
    @JvmStatic
    fun moveTaskToBack(activity: Any?, nonRoot: Boolean): Boolean {
        val guest = activity as? Activity ?: return false
        return when (val parent = guest.parent) {
            is GuestActivity -> parent.moveGuestTaskToBack(guest, nonRoot)
            is MainActivity -> parent.moveGuestTaskToBack(guest, nonRoot)
            else -> guest.moveTaskToBack(nonRoot)
        }
    }

    /**
     * The replacement for `Activity.finishAffinity()V`.
     *
     * A guest activity is embedded in the host activity, where the framework
     * rejects finishAffinity(); the launcher ends the caller and the guest
     * activities below it while keeping any activity already started above.
     * A receiver outside the guest task keeps the framework behaviour.
     */
    @JvmStatic
    fun finishAffinity(activity: Any?) {
        val guest = activity as? Activity ?: return
        val handled = when (val parent = guest.parent) {
            is GuestActivity -> parent.finishGuestAffinity(guest)
            is MainActivity -> parent.finishGuestAffinity(guest)
            else -> false
        }
        if (!handled) {
            guest.finishAffinity()
        }
    }
}
