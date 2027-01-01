package dev.armbat

import android.content.Context

/**
 * Per-archive overrides over the container's global defaults.
 *
 * A setting with an override is stored under the archive's own package name;
 * clearing it puts the archive back on the global value, which it then follows
 * as that value changes. Settings that only exist for one archive (network
 * and the silence plan) keep their own stores and are not
 * counted here: the count is only the display and window choices that have a
 * global counterpart to return to.
 */
object AppSettings {
    fun overrideCount(context: Context, packageName: String): Int {
        var count = 0
        if (GuestScreen.widescreenOverride(context, packageName) != null) ++count
        if (GuestScreen.resolutionOverride(context, packageName) != null) ++count
        if (GuestScreen.densityOverride(context, packageName) != null) ++count
        if (GuestScreen.refreshOverride(context, packageName) != null) ++count
        if (GuestImage.modeOverride(context, packageName) != null) ++count
        if (LaunchMode.standaloneOverride(context, packageName) != null) ++count
        return count
    }

    fun resetOverrides(context: Context, packageName: String) {
        GuestScreen.setWidescreenOverride(context, packageName, null)
        GuestScreen.setResolution(context, packageName, null)
        GuestScreen.setDensity(context, packageName, null)
        GuestScreen.setRefreshRate(context, packageName, null)
        GuestImage.setModeOverride(context, packageName, null)
        LaunchMode.setStandaloneOverride(context, packageName, null)
    }
}
