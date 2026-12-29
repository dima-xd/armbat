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
    @Suppress("DEPRECATION")
    fun root(): File = File(Environment.getExternalStorageDirectory(), FOLDER)

    fun isAvailable(): Boolean = Environment.isExternalStorageManager()

    /** The guest's data tree, the stand-in for Android/data on the shared storage. */
    fun dataDir(packageName: String): File = File(root(), "android/data/$packageName")

    /**
     * The stand-in for the guest's /storage/emulated/0/Android/data/<package>.
     *
     * The platform keeps this tree apart from the application's private
     * /data/data/<package>, and applications rely on the distinction: a game
     * keeps its settings in getFilesDir() and looks for its expansion data in
     * getExternalFilesDir(), both named `files`. While the two were one folder,
     * internal files showed up in the external directory; Asphalt 8 took that
     * non-empty folder for its data path and opened it where no OBB existed.
     * The guest's Java, dex and native path mappings all land here for
     * Android/data/<package>, so every half agrees on the folder.
     */
    fun externalDir(packageName: String): File =
        if (hasOneFolder(packageName)) dataDir(packageName) else File(dataDir(packageName), "external")

    /**
     * Whether internal and external files are one folder for this game, as they
     * were for all in 0.2.2: its data pack is there and too big to copy. See
     * [GuestOldSaves.takePack].
     */
    fun hasOneFolder(packageName: String): Boolean =
        File(dataDir(packageName), ONE_FOLDER).isFile

    fun keepOneFolder(packageName: String) {
        File(dataDir(packageName), ONE_FOLDER).writeText("")
    }

    /** [relative] below the game's data folder, for a file that comes from an import. */
    fun inData(packageName: String, relative: String): String =
        if (hasOneFolder(packageName)) relative.removePrefix("external/") else relative

    /** [relative], a path of [GuestData.shared] below [root], in the same way. */
    fun inRoot(relative: String): String {
        val parts = relative.split('/', limit = 4)
        if (parts.size < 4 || parts[0] != "android" || parts[1] != "data") {
            return relative
        }
        return "android/data/${parts[2]}/${inData(parts[2], parts[3])}"
    }

    /**
     * The external files directory of a guest: the `files` folder inside the
     * tree its own /sdcard/Android/data/<package> names.
     */
    fun externalFilesDir(packageName: String): File = File(externalDir(packageName), "files")

    fun externalCacheDir(packageName: String): File = File(externalDir(packageName), "cache")

    /** The guest's expansion files, the stand-in for Android/obb. */
    fun obbDir(packageName: String): File = File(root(), "android/obb/$packageName")

    private const val ONE_FOLDER = ".one-folder"

    private val DATA_FOLDERS = listOf("files", "cache", "databases", "shared_prefs")

    /**
     * Marks the whole tree as non-media so cached game images stay out of the
     * gallery, matching what a real Android/data directory does.
     */
    fun silence() {
        val root = root()
        root.mkdirs()
        val marker = File(root, ".nomedia")
        if (!marker.exists()) {
            runCatching { marker.writeText("") }
        }
    }

    /**
     * Creates the directories an application expects to exist before it writes
     * into them, so a user can drop an obb or a save in place before the game
     * has ever been started.
     */
    fun ensure(packageName: String) {
        silence()
        if (packageName.isEmpty()) {
            return
        }
        val data = dataDir(packageName)
        for (name in DATA_FOLDERS) {
            File(data, name).mkdirs()
        }
        val external = externalDir(packageName)
        for (name in listOf("files", "cache")) {
            File(external, name).mkdirs()
        }
        obbDir(packageName).mkdirs()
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
