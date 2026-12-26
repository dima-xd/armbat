package dev.armbat

import java.io.File

/**
 * Where the folders of one archive are in the container.
 *
 * On a device the archive [packageName] has a private folder, `/data/data/<package>`,
 * and external files in `Android/data/<package>` on the shared storage. Here the
 * private folder is [data], the external one is [external] inside it, a few
 * private files are in [unshared], and the shared storage is [shared].
 */
internal class GuestPaths(
    private val packageName: String,
    private val data: String,
    private val external: String,
    unshared: List<String>,
    private val shared: String,
) {
    /** Each folder of the container the archive is given, and its place on a device. */
    private val places = listOf(external to "$SHARED_ROOT/$SHARED_DATA/$packageName") +
        (listOf(data) + unshared).map { it to PRIVATE_ROOTS[0] + packageName }

    /**
     * [path], moved into the container when it is the private folder of the
     * archive or lies in it.
     *
     * A `..` counts first, so a path that leaves the folder is not moved. One
     * that starts in a folder of the container and leaves it leads where it
     * leads on a device, not to what lies next to that folder here.
     */
    fun map(path: String): String {
        if (!path.startsWith('/') || packageName !in path) {
            return path
        }
        val plain = "/." !in path && "//" !in path
        val clean = if (plain) path else resolve(path)
        for (root in PRIVATE_ROOTS) {
            inside(clean, root + packageName)?.let { return data + it }
        }
        if (plain) {
            return path
        }
        val spelled = path.split('/').filter { it.isNotEmpty() && it != "." }
            .joinToString("/", prefix = "/")
        for ((folder, place) in places) {
            val below = inside(spelled, folder) ?: continue
            return if (inside(clean, folder) != null) path else host(resolve(place + below))
        }
        return path
    }

    /** The folder of the container a [path] of a device means. */
    private fun host(path: String): String {
        for (root in PRIVATE_ROOTS) {
            inside(path, root + packageName)?.let { return data + it }
        }
        val rest = inside(path, SHARED_ROOT) ?: return path
        return inside(rest, "/$SHARED_DATA/$packageName")?.let { external + it } ?: (shared + rest)
    }

    companion object {
        private val PRIVATE_ROOTS = listOf("/data/data/", "/data/user/0/")
        private const val SHARED_ROOT = "/storage/emulated/0"
        private const val SHARED_DATA = "Android/data"

        @Volatile
        private var bound: GuestPaths? = null

        /**
         * Names the archive this process runs, before any of its code does.
         * [private] is its folder in the container's own storage.
         */
        fun bind(packageName: String, private: File) {
            val path = private.absolutePath
            // The platform has two spellings for the storage of an application.
            val name = PRIVATE_ROOTS.firstOrNull { path.startsWith(it) }?.let(path::removePrefix)
            bound = GuestPaths(
                packageName,
                GuestStorage.dataDir(packageName).absolutePath,
                GuestStorage.externalDir(packageName).absolutePath,
                if (name == null) listOf(path) else PRIVATE_ROOTS.map { it + name },
                GuestStorage.root().absolutePath,
            )
        }

        /** For a test, which has no shared storage to ask for. */
        fun bind(paths: GuestPaths?) {
            bound = paths
        }

        fun current(path: String?): String? =
            if (path == null) null else bound?.map(path) ?: path

        /** What follows [folder] in [path], "" for the folder itself, null for a path outside it. */
        private fun inside(path: String, folder: String): String? =
            path.removePrefix(folder).takeIf {
                path.startsWith(folder) && (it.isEmpty() || it.startsWith('/'))
            }

        /** [path] without `.`, `..` and empty names. */
        private fun resolve(path: String): String {
            val parts = ArrayDeque<String>()
            for (part in path.split('/')) {
                when (part) {
                    "", "." -> Unit
                    ".." -> parts.removeLastOrNull()
                    else -> parts.addLast(part)
                }
            }
            return parts.joinToString("/", prefix = "/")
        }
    }
}
