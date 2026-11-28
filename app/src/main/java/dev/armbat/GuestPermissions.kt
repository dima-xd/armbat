package dev.armbat

import android.content.Context
import android.content.pm.PackageManager
import android.content.pm.PermissionInfo
import androidx.core.content.ContextCompat

/**
 * The runtime permissions an archive declares and the container does not hold.
 *
 * The guest cannot ask for these itself: the dialog belongs to a real activity
 * and its answer is delivered to a real ActivityThread, so a guest waiting for
 * one waits forever. Whichever activity hosts the guest asks first, so the
 * answer is already there when the archive reads it.
 *
 * Only dangerous permissions are asked for: an old archive also lists normal
 * ones (vibration, network state), and a dialog for those is never shown by the
 * platform, which would leave the launch waiting for an answer that cannot
 * come.
 */
internal object GuestPermissions {
    fun missing(context: Context, guest: GuestLauncher, apkPath: String): Array<String> =
        guest.requestablePermissions(apkPath)
            .filter { name ->
                runCatching {
                    context.packageManager.getPermissionInfo(name, 0)
                        .protectionLevel and PermissionInfo.PROTECTION_DANGEROUS != 0
                }.getOrDefault(false)
            }
            .filter {
                ContextCompat.checkSelfPermission(context, it) !=
                    PackageManager.PERMISSION_GRANTED
            }
            .toTypedArray()
}
