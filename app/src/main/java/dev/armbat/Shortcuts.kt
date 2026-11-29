package dev.armbat

import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import androidx.core.content.pm.ShortcutInfoCompat
import androidx.core.content.pm.ShortcutManagerCompat
import androidx.core.graphics.drawable.IconCompat

/**
 * The icon of one archive on the phone's own home screen.
 *
 * That screen belongs to the system launcher, so the container cannot draw on
 * it: it asks the launcher to pin a shortcut and the platform shows its own
 * confirmation. The shortcut carries an explicit start of [MainActivity] with
 * the package in [MainActivity.EXTRA_LAUNCH] -- the same request the adb hook
 * makes -- so a tap on the home screen runs the archive and nothing else.
 */
object Shortcuts {

    /** Whether the launcher on this device can pin a shortcut at all. */
    fun supported(context: Context): Boolean =
        ShortcutManagerCompat.isRequestPinShortcutSupported(context)

    /**
     * Asks the launcher to put [app] on the home screen. False means the
     * launcher has no such request; a request the user then cancels still
     * returns true, because the launcher was asked.
     */
    fun pin(context: Context, app: ApkInfo): Boolean {
        if (!supported(context)) {
            return false
        }
        val shortcut = ShortcutInfoCompat.Builder(context, "app-" + app.packageName)
            .setShortLabel(app.label)
            .setLongLabel(app.label)
            .setIcon(icon(context, app.iconPath))
            .setIntent(
                Intent(context, MainActivity::class.java)
                    .setAction(Intent.ACTION_MAIN)
                    .putExtra(MainActivity.EXTRA_LAUNCH, app.packageName),
            )
            .build()
        return ShortcutManagerCompat.requestPinShortcut(context, shortcut, null)
    }

    /**
     * The archive's own icon, scaled to what one home screen icon needs: the
     * launcher keeps every shortcut icon in memory for as long as the screen is
     * shown, and an APK icon can be far larger than that.
     */
    private fun icon(context: Context, path: String?): IconCompat {
        val bitmap = path
            ?.let { file -> runCatching { BitmapFactory.decodeFile(file) }.getOrNull() }
            ?: return IconCompat.createWithResource(context, R.mipmap.ic_launcher)
        if (bitmap.width <= LIMIT && bitmap.height <= LIMIT) {
            return IconCompat.createWithBitmap(bitmap)
        }
        return IconCompat.createWithBitmap(
            Bitmap.createScaledBitmap(bitmap, LIMIT, LIMIT, true),
        )
    }

    /** Twice the largest launcher icon density, with room for a mask. */
    private const val LIMIT = 288
}
