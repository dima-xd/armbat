package dev.armbat

import android.os.SystemClock
import org.json.JSONArray
import java.io.File
import java.util.zip.ZipFile

/**
 * The external files a rebuilt archive ships inside its own assets.
 *
 * A clone made by App Cloner carries the initial contents of the application's
 * external directory in `assets/bundle_file_*.bin`, with a manifest that names
 * the absolute path every blob belongs to on the device the clone was made on:
 *
 *     {"assetName":"bundle_file_000.bin",
 *      "lastModified":1712917095000,
 *      "path":"/storage/emulated/0/Android/data/<pkg>/files/data/bmptest/logo.bmp"}
 *
 * On a device the clone's own content provider unpacks them at process start.
 * The container never installs the archive, so that provider is not part of the
 * process bootstrap, and the files never appear. A game that reads them at
 * startup (a resource tree, a cache) then behaves as if its data were lost.
 *
 * The restore is done here instead of running the clone's bootstrap: the
 * container already owns the guest tree, it only has to map the recorded path
 * onto it. The prefix up to and including `/Android/data/<package>/` is the
 * device's storage root, which is exactly what the container relocated, so the
 * remainder is joined onto [GuestStorage.externalDir]. Anything recorded outside
 * that tree is left alone; a file already present is never overwritten, which
 * keeps a save or a patched asset the user put there.
 *
 * It is keyed on the archive's format, not on the package, and is a no-op for
 * an archive that does not carry the manifest.
 */
object GuestBundles {

    private const val TAG = "Armbat"

    private const val MANIFEST = "assets/bundle_file_list.json"

    private const val ANDROID_DATA = "/Android/data/"

    private const val BUFFER = 1 shl 16

    /**
     * Unpacks every bundle asset that has no file at its path yet. Called once
     * per launch, before the guest's code runs; a second call costs one zip
     * entry lookup per file.
     */
    fun restore(apkPath: String, packageName: String) {
        if (packageName.isEmpty() || !GuestStorage.isAvailable()) {
            return
        }
        val root = GuestStorage.externalDir(packageName)
        val started = SystemClock.elapsedRealtime()
        var restored = 0
        var present = 0
        var skipped = 0
        try {
            ZipFile(apkPath).use { zip ->
                val manifest = zip.getEntry(MANIFEST) ?: return
                val text = zip.getInputStream(manifest).use {
                    it.readBytes().toString(Charsets.UTF_8)
                }
                val list = JSONArray(text)
                for (index in 0 until list.length()) {
                    val item = list.optJSONObject(index) ?: continue
                    val asset = item.optString("assetName")
                    val target = map(item.optString("path"), packageName, root)
                    if (asset.isEmpty() || target == null) {
                        skipped++
                        continue
                    }
                    if (target.exists()) {
                        present++
                        continue
                    }
                    // The manifest and the assets come from the same zip, but a
                    // blob it names may be gone after a repack; that is one
                    // missing resource, not a reason to abandon the rest.
                    val source = zip.getEntry("assets/$asset")
                    if (source == null) {
                        skipped++
                        continue
                    }
                    target.parentFile?.mkdirs()
                    zip.getInputStream(source).use { input ->
                        target.outputStream().use { output -> input.copyTo(output, BUFFER) }
                    }
                    item.optLong("lastModified", 0L).takeIf { it > 0 }?.let {
                        target.setLastModified(it)
                    }
                    restored++
                }
            }
        } catch (error: Exception) {
            ArmbatLog.w(TAG, "bundles not restored: ${error.message}")
        }
        // One line per launch, after the work: this is not a per-file trace.
        ArmbatLog.i(
            TAG,
            "bundles: $restored restored, $present present, $skipped skipped in " +
                "${SystemClock.elapsedRealtime() - started} ms",
        )
    }

    /**
     * The container's path for a path recorded on the device the clone was made
     * on. Null when the path names something outside the guest's own tree, or
     * tries to climb out of it.
     */
    private fun map(path: String, packageName: String, root: File): File? {
        val marker = ANDROID_DATA + packageName + "/"
        val at = path.indexOf(marker)
        if (at < 0) {
            return null
        }
        val relative = path.substring(at + marker.length)
        if (relative.isEmpty() || relative.split('/').any { it == ".." }) {
            return null
        }
        return File(root, relative)
    }
}
