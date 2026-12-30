package dev.armbat

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Environment
import android.provider.Settings
import java.io.File
import androidx.core.net.toUri

/**
 * The shared tree the container keeps its guests in.
 *
 * Everything a guest owns lives under one folder on the shared storage instead
 * of the container's private directory: the archives themselves, a game's
 * internal data and its expansion files. The user can then put an APK or a
 * downloaded obb there with a file manager or adb, and back a save up by
 * copying it out. The layout mirrors what an installed application has, one
 * level below the container's own folder:
 *
 *     armbat/<name>.apk
 *     armbat/android/data/<package>/{files,cache,databases,shared_prefs}
 *     armbat/android/obb/<package>
 *
 * The shared storage is only reachable with "all files access": since Android
 * 11 an application cannot read an arbitrary folder on /sdcard without it.
 * While it is missing the tree is unusable, so the launcher asks for it before
 * anything else and the library stays empty until the answer is yes.
 */
object GuestStorage {

    /** The folder under the shared storage root. */
    private const val FOLDER = "armbat"

    /** Shared storage root, e.g. /storage/emulated/0. */
    /**
     * Set in a single-game build: the app's own storage
     * (Android/data/<this app>/files). It needs no permission, is not a folder
     * the player has to know about, and is removed with the app.
     */
    @Volatile
    private var appRoot: File? = null

    fun init(context: Context) {
        if (GameBundle.present(context)) {
            // Internal app storage, not Android/data: shared storage goes through
            // the FUSE layer on modern Android, and the game seeks inside its
            // packs constantly while streaming the city (the stutter on turns).
            appRoot = File(context.filesDir, "storage").also { it.mkdirs() }
        }
    }

    /** Where builds before 18 kept the bundled game's tree (Android/data/<app>/files). */
    fun legacyRoot(context: Context): File? = context.getExternalFilesDir(null)

    /**
     * Moves a tree left in the old shared-storage root into the internal one,
     * file by file (each original is deleted once copied, so the peak extra
     * space is one file). Saves, packs and unpacked data all come along.
     */
    fun migrateLegacy(context: Context, progress: (Int) -> Unit) {
        val legacy = legacyRoot(context) ?: return
        val target = appRoot ?: return
        if (legacy.absolutePath == target.absolutePath) return
        val files = legacy.walkTopDown().filter { it.isFile }.toList()
        if (files.isEmpty()) return
        val total = files.sumOf { it.length() }.coerceAtLeast(1)
        var done = 0L
        for (file in files) {
            val relative = file.relativeTo(legacy).path
            val to = File(target, relative)
            // Never overwrite something already in the new tree.
            if (!to.exists()) {
                to.parentFile?.mkdirs()
                val partial = File(to.path + ".moving")
                file.inputStream().use { input ->
                    partial.outputStream().use { output -> input.copyTo(output, 1 shl 20) }
                }
                if (!partial.renameTo(to)) {
                    partial.delete()
                    error("Could not move ${file.name}")
                }
                to.setLastModified(file.lastModified())
            }
            done += file.length()
            file.delete()
            progress(((done * 100) / total).toInt())
        }
        legacy.walkBottomUp().filter { it.isDirectory && it != legacy }.forEach { it.delete() }
        ArmbatLog.i("GameBundle", "moved ${files.size} files to internal storage")
    }

    @Suppress("DEPRECATION")
    fun root(): File = appRoot ?: File(Environment.getExternalStorageDirectory(), FOLDER)

    fun isAvailable(): Boolean = appRoot != null || (android.os.Build.VERSION.SDK_INT >= 30 && Environment.isExternalStorageManager())

    /** The guest's data tree, the stand-in for Android/data on the shared storage. */
    fun dataDir(packageName: String): File = File(root(), "android/data/$packageName")

    /**
     * The external files directory of a guest: the `files` folder inside the
     * tree its own /sdcard/Android/data/<package> names. It is the same
     * directory the internal one answers with, and that is the point: the
     * container resolves both spellings of a guest's data to one folder, so a
     * resource pack the user drops into `android/data/<package>/files` is the
     * pack the game finds through getExternalFilesDir. A second, invisible tree
     * beside it only hid what was put in the mirrored folder.
     */
    fun externalFilesDir(packageName: String): File = File(dataDir(packageName), "files")

    fun externalCacheDir(packageName: String): File = File(dataDir(packageName), "cache")

    /** The guest's expansion files, the stand-in for Android/obb. */
    fun obbDir(packageName: String): File = File(root(), "android/obb/$packageName")

    private val DATA_FOLDERS = listOf("files", "cache", "databases", "shared_prefs")

    /**
     * Creates the directories an application expects to exist before it writes
     * into them, so a user can drop an obb or a save in place before the game
     * has ever been started.
     */
    fun ensure(packageName: String) {
        if (packageName.isEmpty()) {
            return
        }
        val data = dataDir(packageName)
        mergeLegacyExternal(data)
        for (name in DATA_FOLDERS) {
            File(data, name).mkdirs()
        }
        obbDir(packageName).mkdirs()
    }

    /**
     * An older build kept the guest's external tree in `external/`, a folder the
     * guest's own /sdcard/Android/data/<package> never named, so what a game
     * wrote there was invisible to it. Whatever such a build left is moved into
     * the folder the guest reads now, once, before the next launch; files are
     * never overwritten, and a folder that still holds something is kept.
     */
    private fun mergeLegacyExternal(data: File) {
        val legacy = File(data, "external")
        if (!legacy.isDirectory) {
            return
        }
        for (name in listOf("files", "cache")) {
            val from = File(legacy, name)
            if (!from.isDirectory) {
                continue
            }
            val to = File(data, name)
            to.mkdirs()
            from.listFiles()?.forEach { child ->
                val target = File(to, child.name)
                if (!target.exists()) {
                    child.renameTo(target)
                }
            }
            if (from.listFiles().isNullOrEmpty()) {
                from.delete()
            }
        }
        if (legacy.listFiles().isNullOrEmpty()) {
            legacy.delete()
        }
    }

    /**
     * The system screen that grants the shared storage. The per-application
     * one is the only way to ask; the general list is the fallback for a
     * platform that does not answer the first intent.
     */
    fun request(context: Context) {
        val perApp = Intent(
            Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
            "package:${context.packageName}".toUri(),
        )
        runCatching { context.startActivity(perApp) }.onFailure {
            runCatching {
                context.startActivity(Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION))
            }
        }
    }
}
