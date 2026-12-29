package dev.armbat

import android.content.Context

/**
 * Whether one archive may reach the network.
 *
 * The container answers the guest's own sockets, so a single application can be
 * kept offline while the device stays connected: the platform's resolver and
 * every public peer fail as if the interface had no route, while loopback keeps
 * working. The choice belongs to the archive because only it knows whether its
 * first run needs the network to finish, and an application that checks for a
 * connection on start reads the answer the container gives it.
 */
object GuestNetwork {
    private const val PREFS = "armbat.network"
    private const val KEY = "enabled"

    /**
     * The switch of the archive this process is hosting.
     *
     * The guest's own code asks the framework whether there is a network; that
     * answer belongs to the archive, not to the phone, so the launch records
     * the choice here and [GuestConnectivity] answers from it. Only one archive
     * runs at a time, so the process holds one value.
     */
    @Volatile
    var blocked: Boolean = false
        internal set

    /** True unless this package was told to stay offline. */
    fun enabled(context: Context, packageName: String): Boolean =
        prefs(context).getBoolean("$KEY.$packageName", true)

    /** Reads the switch for [packageName] and makes it this process's answer. */
    fun bind(context: Context, packageName: String): Boolean {
        val enabled = enabled(context, packageName)
        blocked = !enabled
        return enabled
    }

    fun setEnabled(context: Context, packageName: String, enabled: Boolean) {
        prefs(context).edit().putBoolean("$KEY.$packageName", enabled).apply()
    }

    private fun prefs(context: Context) =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
}
