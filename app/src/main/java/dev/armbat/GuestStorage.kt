package dev.armbat

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Environment
import android.provider.Settings
import java.io.File
import java.nio.file.Files
import java.nio.file.StandardCopyOption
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
 *     armbat/android/data/<package>/external/{files,cache}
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
        if (hasOwnExternalDir(packageName)) {
            ownExternalDir(packageName)
        } else {
            File(dataDir(packageName), "external")
        }

    /**
     * Where the external tree is instead for a game that builds its path itself
     * from Environment.getExternalStorageDirectory(): the package has to come
     * last, because only the "Android/data" before it is a constant the
     * container can redirect. See [placeExternal].
     */
    private fun ownExternalDir(packageName: String): File =
        File(root(), "android/external/$packageName")

    fun hasOwnExternalDir(packageName: String): Boolean =
        packageName.isNotEmpty() && ownExternalDir(packageName).isDirectory

    /**
     * The external files directory of a guest: the `files` folder inside the
     * tree its own /sdcard/Android/data/<package> names.
     */
    fun externalFilesDir(packageName: String): File = File(externalDir(packageName), "files")

    fun externalCacheDir(packageName: String): File = File(externalDir(packageName), "cache")

    /** The guest's expansion files, the stand-in for Android/obb. */
    fun obbDir(packageName: String): File = File(root(), "android/obb/$packageName")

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
     * Whether [placeExternal] has nothing to do for this game. A folder of its
     * own can also turn up later, from a backup for one, next to the old tree.
     */
    fun isPlaced(packageName: String): Boolean =
        isPlaced(dataDir(packageName), ownExternalDir(packageName))

    internal fun isPlaced(data: File, own: File): Boolean =
        File(data, PLACED).exists() && !(own.isDirectory && File(data, "external").isDirectory)

    /**
     * Notes that the first files of a game come from an import. Its archive is
     * not in the library yet, so [placeExternal] has to move them later.
     */
    fun markImport(packageName: String) = markImport(dataDir(packageName))

    internal fun markImport(data: File) {
        if (data.walkTopDown().none { it.isFile }) {
            data.mkdirs()
            runCatching { File(data, IMPORTED).createNewFile() }
        }
    }

    /**
     * Decides once per game where its external tree is, before its first start.
     * [composes] tells whether the archive builds the path itself.
     */
    internal fun placeExternal(packageName: String, composes: () -> Boolean) {
        if (packageName.isEmpty() || !isAvailable()) {
            return
        }
        if (isPlaced(packageName)) {
            return
        }
        val data = dataDir(packageName)
        val own = ownExternalDir(packageName)
        val placed = placeExternal(data, own, composes)
        if (own.isDirectory) {
            ArmbatLog.i("Armbat", "external files: $own")
            val left = File(data, "external").walkTopDown().count { it.isFile }
            if (left != 0) {
                ArmbatLog.w("Armbat", "$left files stay in $data/external, moved all: $placed")
            }
        } else if (!placed) {
            ArmbatLog.w("Armbat", "external files could not move to $own, tried again next time")
        }
        ensure(packageName)
    }

    /** Whether the decision stands. Without it the next start tries again. */
    internal fun placeExternal(data: File, own: File, composes: () -> Boolean): Boolean {
        data.mkdirs()
        if (own.isDirectory) {
            if (!mergeExternal(data, own)) {
                return false
            }
        } else if (needsMove(data, composes) && !moveExternal(data, own)) {
            // What gets into the old tree until then must not rule the move out.
            runCatching { File(data, IMPORTED).createNewFile() }
            return false
        }
        runCatching { File(data, PLACED).createNewFile() }
        File(data, IMPORTED).delete()
        return true
    }

    /**
     * Moves the files of the old tree into an [own] that is already there, where
     * the game would not find them. An import replaces a file of the same name,
     * as it does in a placed game; any other file never does and stays behind.
     */
    private fun mergeExternal(data: File, own: File): Boolean {
        val external = File(data, "external")
        val imported = File(data, IMPORTED).exists()
        var complete = true
        for (file in external.walkTopDown().filter { it.isFile }.toList()) {
            val target = File(own, file.relativeTo(external).path)
            if (target.exists() && !imported) {
                continue
            }
            runCatching {
                target.parentFile?.mkdirs()
                Files.move(file.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }.onFailure { complete = false }
        }
        // Only the emptied folders go: delete() refuses the others.
        external.walkBottomUp().filter { it.isDirectory }.forEach { it.delete() }
        return complete
    }

    /**
     * Whether a game builds the path itself and has nothing that ties it to the
     * old tree.
     *
     * A game that has files in the old tree keeps it: it may have saved the
     * absolute path, and N.O.V.A. 3 asks for its download again when that path
     * is gone. Files from [markImport] have no such history and move along. A
     * game with a whole data pack in its private files finds it there today and
     * is left alone.
     */
    private fun needsMove(data: File, composes: () -> Boolean): Boolean {
        val external = File(data, "external")
        if (!File(data, IMPORTED).exists() && external.walkTopDown().any { it.isFile }) {
            return false
        }
        val files = File(data, "files")
        return files.walkTopDown().filter { it.isFile }.sumOf { it.length() } <= MAX_COPY &&
            composes()
    }

    /**
     * Makes [own] the external tree. False when that failed, and [own] is not
     * there then.
     *
     * The composed path reached the private files until now, and nothing tells
     * which of the two trees a file there was meant for, so they are copied.
     */
    private fun moveExternal(data: File, own: File): Boolean {
        val files = File(data, "files")
        val external = File(data, "external")
        val imported = File(data, IMPORTED).exists()
        // Imported files can be large: their folder itself becomes the new one.
        val part = if (imported) external else File("${own.path}.part")
        if (!imported) {
            part.deleteRecursively()
        }
        val moved = runCatching {
            own.parentFile?.mkdirs()
            File(part, "files").mkdirs()
            if (files.isDirectory) {
                files.copyRecursively(File(part, "files"), overwrite = true)
            }
        }.isSuccess && part.renameTo(own)
        if (!moved && !imported) {
            part.deleteRecursively()
        }
        return moved
    }

    private const val PLACED = ".external-placed"
    private const val IMPORTED = ".imported"

    private const val MAX_COPY = 32L * 1024 * 1024

    /**
     * [relative], a path [GuestData.shared] answers, for a game whose external
     * tree has a folder of its own. [decide] gets the game's package first.
     */
    fun place(relative: String, decide: (String) -> Unit): String {
        val parts = relative.split('/')
        if (parts.size > 3 && parts[1] == "data") {
            decide(parts[2])
        }
        if (parts.size < 5 || parts[1] != "data" || parts[3] != "external" ||
            !hasOwnExternalDir(parts[2])
        ) {
            return relative
        }
        return (listOf("android", "external", parts[2]) + parts.drop(4)).joinToString("/")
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
