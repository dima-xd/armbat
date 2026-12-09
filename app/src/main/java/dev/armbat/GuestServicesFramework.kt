package dev.armbat

import android.content.Context

/**
 * Whether one archive is shown the phone's Google Services Framework.
 *
 * The container reports Google's packages as not installed (see
 * GuestPackageManager.ABSENT_PACKAGES). An archive built on the old GCM client
 * cannot start that way: GCMRegistrar.checkDevice throws when
 * com.google.android.gsf is missing, as on a device without Google services,
 * and Call of Duty: Strike Team dies after its intro. For such an archive the
 * user lets the framework through, and queries for it answer from the phone.
 *
 * Off by default, and only the framework: Play services and the Play Store stay
 * hidden. The registration the check guards is still refused with every other
 * service call, so no push ever arrives.
 */
object GuestServicesFramework {
    private const val PREFS = "armbat.gsf"
    private const val KEY = "shown"

    /** The package name of the framework. */
    const val PACKAGE = "com.google.android.gsf"

    fun shown(context: Context, packageName: String): Boolean =
        prefs(context).getBoolean("$KEY.$packageName", false)

    fun setShown(context: Context, packageName: String, shown: Boolean) {
        prefs(context).edit().putBoolean("$KEY.$packageName", shown).apply()
    }

    private fun prefs(context: Context) =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
}
