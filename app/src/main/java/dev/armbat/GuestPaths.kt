package dev.armbat

import java.io.File

/**
 * Where the folders of one archive are in the container.
 *
 * On a device the archive [packageName] has a private folder, `/data/data/<package>`,
 * and external files in `Android/data/<package>` on the shared storage. Here the
 * private folder is [data], the external one is [external], the expansion files
 * are in [obb], a few private files are in [unshared], and the shared storage is
 * [shared]. [container] is the container's own private folder.
 */
internal class GuestPaths(
    private val packageName: String,
    private val data: String,
    private val external: String,
    private val obb: String,
    unshared: List<String>,
    private val shared: String,
    private val container: List<String>,
) {
    /** Each folder of the container the archive is given, and its place on a device. */
    private val places = listOf(
        external to "$SHARED_ROOT/$SHARED_DATA/$packageName",
        obb to "$SHARED_ROOT/$SHARED_OBB/$packageName",
    ) + (listOf(data) + unshared).map { it to PRIVATE_ROOTS[0] + packageName }

    /**
     * [path], moved into the container when it is a folder the archive has on a
     * device or lies in one.
     *
     * A `..` counts first, so a path that leaves the folder is not moved. One
     * that starts in a folder of the container and leaves it leads where it
     * leads on a device, not to what lies next to that folder here: there the
     * folders of the other archives are.
     */
    fun map(path: String): String {
        if (!path.startsWith('/') || packageName !in path) {
            return path
        }
        val plain = "/." !in path && "//" !in path
        val clean = if (plain) path else resolve(path)
        own(clean)?.let { return it }
        if (plain) {
            return path
        }
        val spelled = path.split('/').filter { it.isNotEmpty() && it != "." }
            .joinToString("/", prefix = "/")
        for ((folder, place) in places) {
            val below = inside(spelled, folder) ?: continue
            return if (inside(clean, folder) != null) path else host(resolve(place + below)) ?: path
        }
        return path
    }

    /** The place of a [path] of a device in the container, null outside the archive's folders. */
    private fun own(path: String): String? {
        for (root in PRIVATE_ROOTS) {
            inside(path, root + packageName)?.let { return data + it }
        }
        val rest = inside(path, SHARED_ROOT) ?: return null
        return inside(rest, "/$SHARED_DATA/$packageName", ignoreCase = true)?.let { external + it }
            ?: inside(rest, "/$SHARED_OBB/$packageName", ignoreCase = true)?.let { obb + it }
    }

    /**
     * What a [path] of a device means here, or null for the container's own
     * private folder, which no device has.
     */
    private fun host(path: String): String? {
        own(path)?.let { return it }
        if (container.any { inside(path, it) != null }) {
            return null
        }
        val rest = inside(path, SHARED_ROOT) ?: return path
        // The shared storage ignores case: below [shared], "Android" is the
        // folder with the data of every archive. So it stays the device's.
        return if (inside(rest, "/Android", ignoreCase = true) != null) path else shared + rest
    }

    companion object {
        private val PRIVATE_ROOTS = listOf("/data/data/", "/data/user/0/")
        private const val SHARED_ROOT = "/storage/emulated/0"
        private const val SHARED_DATA = "Android/data"
        private const val SHARED_OBB = "Android/obb"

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
                GuestStorage.obbDir(packageName).absolutePath,
                if (name == null) listOf(path) else PRIVATE_ROOTS.map { it + name },
                GuestStorage.root().absolutePath,
                name?.substringBefore('/').let { own ->
                    if (own == null) emptyList() else PRIVATE_ROOTS.map { it + own }
                },
            )
        }

        /** For a test, which has no shared storage to ask for. */
        fun bind(paths: GuestPaths?) {
            bound = paths
        }

        fun current(path: String?): String? =
            if (path == null) null else bound?.map(path) ?: path

        /** What follows [folder] in [path], "" for the folder itself, null for a path outside it. */
        private fun inside(path: String, folder: String, ignoreCase: Boolean = false): String? =
            path.drop(folder.length).takeIf {
                path.startsWith(folder, ignoreCase) && (it.isEmpty() || it.startsWith('/'))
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
