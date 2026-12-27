package dev.armbat

import android.content.Context
import android.content.pm.PackageManager
import java.io.File
import java.util.zip.ZipFile

/**
 * How the finished picture is treated on its way to the panel.
 *
 * A guest draws at the size the container laid it out for and the compositor
 * stretches that buffer to the panel with plain bilinear filtering, which is
 * where the detail it actually drew is lost, and where an edge rasterised
 * without multisampling turns into a visible staircase. One pass between the
 * guest's last draw and the swap acts on the finished frame:
 *
 *  * sharpening keeps an edge from turning into a two-pixel ramp through the
 *    stretch;
 *  * SMAA finds the edges and blends across them, which is the only way to
 *    smooth geometry the guest drew without multisampling;
 *  * xBRZ rounds the corners of a diagonal edge, the blend that makes an
 *    enlarged pixel look like a smooth step instead of a staircase.
 *
 * All of them run at the guest's own resolution and do not add pixels.
 *
 * The global mode is the default; an archive may override it, like the rest
 * of the container's choices. The effect is a property of the container's
 * output path, not of one application, so the pass itself is the same for
 * every archive. The game menu switches it at the next frame.
 */
object GuestImage {
    private const val PREFS = "armbat.image"
    private const val KEY_MODE = "mode"
    private const val KEY_SHARPEN = "sharpen"
    private const val KEY_ARCHIVE = "glApi"
    private const val KEY_STAMP = "glStamp"

    /** Leave the frame exactly as the guest drew it. */
    const val MODE_OFF = 0

    /** AMD FidelityFX CAS, one pass. */
    const val MODE_SHARPEN = 1

    /** SMAA 1x, three passes. */
    const val MODE_SMAA = 2

    /** xBRZ freescale corner blend, one pass. */
    const val MODE_XBRZ = 3

    private const val MODE_LAST = MODE_XBRZ

    private const val GL_ES_1 = 0x00010000
    private const val GL_ES_2 = 0x00020000
    private const val GL_ES_3 = 0x00030000

    /**
     * What a guest draws with.
     *
     * The pass needs OpenGL ES 2.0: a 1.x context has no shaders and no
     * framebuffer objects in core, and calling a 2.0 entry point in one jumps
     * through an empty dispatch slot instead of returning an error.
     */
    enum class Api {
        /** Nothing is known yet: no run, and the archive does not say. */
        UNKNOWN,

        /** Only 1.x; the setting does nothing here. */
        ES1,

        /** 2.0 or later; the setting applies. */
        ES2,

        /** The archive asks for 3.0, which the container hands out as 2.0. */
        ES3,

        /** Both 1.x and 2.0 exist; whether the pass applies depends on the frame. */
        MIXED,
    }

    /** An answer and where it came from. */
    data class Detection(val api: Api, val fromArchive: Boolean)

    fun mode(context: Context, packageName: String? = null): Int {
        val prefs = prefs(context)
        if (packageName != null) {
            val key = "$KEY_MODE.$packageName"
            if (prefs.contains(key)) {
                val override = prefs.getInt(key, -1)
                if (override in MODE_OFF..MODE_LAST) return override
            }
        }
        val stored = prefs.getInt(KEY_MODE, -1)
        if (stored in MODE_OFF..MODE_LAST) return stored
        // A choice made while the setting was a single switch: it was either
        // on, which meant sharpening, or off.
        return if (prefs.getBoolean(KEY_SHARPEN, false)) MODE_SHARPEN else MODE_OFF
    }

    fun modeOverride(context: Context, packageName: String): Int? {
        val value = prefs(context).getInt("$KEY_MODE.$packageName", -1)
        return if (value in MODE_OFF..MODE_LAST) value else null
    }

    fun setMode(context: Context, mode: Int) {
        prefs(context).edit().putInt(KEY_MODE, mode).commit()
    }

    fun setModeOverride(context: Context, packageName: String, mode: Int?) {
        val key = "$KEY_MODE.$packageName"
        val editor = prefs(context).edit()
        if (mode == null) editor.remove(key) else editor.putInt(key, mode)
        editor.commit()
    }

    /**
     * Where the run reports the API it saw. App-private on purpose: it is an
     * answer about the guest, not a file the guest may read or edit.
     */
    fun record(context: Context, packageName: String): String {
        val dir = File(context.codeCacheDir, "gl-api")
        dir.mkdirs()
        return File(dir, packageName).absolutePath
    }

    /**
     * What this archive draws with, without launching it.
     *
     * A run is the only witness that cannot be wrong, so its record wins. When
     * there is none, the archive itself is read: what its own code was linked
     * against is a harder fact than the manifest's wish, and the manifest is the
     * fallback for an application whose GL calls all sit in its dex. The answer
     * is kept per archive and re-read when the file changes, because reading a
     * 30 MB library is not something to do on every screen.
     */
    fun detect(context: Context, app: ApkInfo): Detection {
        recorded(context, app.packageName)?.let { return Detection(it, fromArchive = false) }
        val stamp = "${app.sizeBytes}:${app.modifiedMs}"
        val prefs = prefs(context)
        if (prefs.getString(KEY_STAMP + "." + app.packageName, null) == stamp) {
            val cached = prefs.getInt(KEY_ARCHIVE + "." + app.packageName, -1)
            if (cached >= 0 && cached < Api.entries.size) return Detection(Api.entries[cached], true)
        }
        val api = archiveApi(context, app.path)
        prefs.edit()
            .putInt(KEY_ARCHIVE + "." + app.packageName, api.ordinal)
            .putString(KEY_STAMP + "." + app.packageName, stamp)
            .apply()
        return Detection(api, fromArchive = true)
    }

    /** What the last run of this archive asked EGL for, or null if it never got that far. */
    private fun recorded(context: Context, packageName: String): Api? {
        val file = File(File(context.codeCacheDir, "gl-api"), packageName)
        val mask = runCatching { file.readText().trim().toIntOrNull() }.getOrNull() ?: return null
        return when {
            mask and 2 != 0 && mask and 1 != 0 -> Api.MIXED
            mask and 2 != 0 -> Api.ES2
            mask and 1 != 0 -> Api.ES1
            else -> null
        }
    }

    private fun archiveApi(context: Context, path: String): Api {
        val linked = linkedApi(path)
        if (linked != Api.UNKNOWN) return linked
        return declaredApi(context, path)
    }

    /**
     * What the 32-bit libraries were linked against. A renderer written for
     * 1.x needs libGLESv1_CM.so and one for 2.0 needs libGLESv2.so; the names
     * sit in each library's dynamic string table, and the loader refuses to
     * start a library whose dependency is missing. The arm64 half is skipped on
     * purpose: the container cannot load it.
     */
    private fun linkedApi(path: String): Api {
        var es1 = false
        var es2 = false
        runCatching {
            ZipFile(path).use { zip ->
                for (entry in zip.entries()) {
                    if (!entry.name.startsWith("lib/") || !entry.name.endsWith(".so")) continue
                    val abi = entry.name.split('/').getOrNull(1)
                    if (abi != "armeabi-v7a" && abi != "armeabi") continue
                    val bytes = zip.getInputStream(entry).use { it.readBytes() }
                    es1 = es1 || bytes.containsAscii(GL_ES_1_SO)
                    es2 = es2 || bytes.containsAscii(GL_ES_2_SO)
                    if (es1 && es2) break
                }
            }
        }
        return when {
            es1 && es2 -> Api.MIXED
            es2 -> Api.ES2
            es1 -> Api.ES1
            else -> Api.UNKNOWN
        }
    }

    /** What the manifest promises, for code that draws from its dex and links no GL of its own. */
    private fun declaredApi(context: Context, path: String): Api {
        val archive = runCatching {
            context.packageManager.getPackageArchiveInfo(path, PackageManager.GET_CONFIGURATIONS)
        }.getOrNull() ?: return Api.UNKNOWN
        // The platform hands the declaration back already formatted, e.g.
        // "0x00020000" -- `FeatureInfo.glEsVersion` is a String since API 36,
        // where it used to be the raw int.
        var version = 0
        val features = archive.reqFeatures
        if (features != null) {
            for (feature in features) {
                val text = feature.glEsVersion ?: continue
                val value = text.removePrefix("0x").toIntOrNull(16) ?: continue
                if (value > version) {
                    version = value
                }
            }
        }
        return when {
            version >= GL_ES_3 -> Api.ES3
            version >= GL_ES_2 -> Api.ES2
            version >= GL_ES_1 -> Api.ES1
            else -> Api.UNKNOWN
        }
    }

    private fun ByteArray.containsAscii(pattern: ByteArray): Boolean {
        if (pattern.isEmpty() || pattern.size > size) return false
        val last = size - pattern.size
        for (start in 0..last) {
            if (this[start] != pattern[0]) continue
            var i = 1
            while (i < pattern.size && this[start + i] == pattern[i]) ++i
            if (i == pattern.size) return true
        }
        return false
    }

    private fun prefs(context: Context) =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    private val GL_ES_1_SO = "libGLESv1_CM.so".toByteArray()
    private val GL_ES_2_SO = "libGLESv2.so".toByteArray()
}
