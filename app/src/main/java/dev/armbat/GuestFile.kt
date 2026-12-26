package dev.armbat

import java.io.File

/**
 * The java.io.File an archive allocates.
 *
 * `/data/data/<package>` is the application's own folder on a device, but no
 * such folder exists for a guest. [GuestDex] rewrites the constants that name
 * it; an archive that puts the path together at run time, for example from
 * getPackageName(), is only seen here. Every other path stays as it is.
 *
 * [GuestDexFiles] points the archive's `new File(...)` at this subclass, so it
 * declares the constructors of the platform class.
 */
open class GuestFile : File {

    constructor(path: String?) : super(map(path))

    constructor(parent: String?, child: String?) : super(map(File(parent, child).path))

    constructor(parent: File?, child: String?) : super(map(File(parent, child).path))

    constructor(uri: java.net.URI?) : super(map(File(uri).path))

    /** Serialized as a plain File, which a reader outside the container knows. */
    private fun writeReplace(): Any = File(path)

    companion object {
        private const val serialVersionUID = 1L

        @Volatile
        private var guestPackage = ""

        @Volatile
        private var guestData = ""

        /** Names the archive this process runs, before any of its code does. */
        fun bind(packageName: String, data: File) {
            guestPackage = packageName
            guestData = data.absolutePath
        }

        private fun map(path: String?): String? =
            if (path == null || guestPackage.isEmpty()) path
            else mapPrivatePath(path, guestPackage, guestData)
    }
}

/**
 * [path], moved into [data] when it is the private folder of [packageName] or
 * lies in it. A `..` counts first: a path that leaves the folder is not moved.
 */
internal fun mapPrivatePath(path: String, packageName: String, data: String): String {
    if (!path.startsWith('/') || packageName !in path) {
        return path
    }
    val clean = withoutDots(path)
    for (root in PRIVATE_ROOTS) {
        inside(clean, root + packageName)?.let { return data + it }
    }
    // A child of a folder that was moved before can leave it as well, and then
    // goes where it goes on a device. From the external files, which are not in
    // the private folder there, `..` is a usual way up to the shared storage.
    val below = inside(path, data)
    if (below != null && inside(below, "/external") == null && inside(clean, data) == null) {
        return withoutDots(PRIVATE_ROOTS[0] + packageName + below)
    }
    return path
}

/** What follows [folder] in [path], "" for the folder itself, null for a path outside it. */
private fun inside(path: String, folder: String): String? =
    path.removePrefix(folder).takeIf {
        path.startsWith(folder) && (it.isEmpty() || it.startsWith('/'))
    }

private fun withoutDots(path: String): String {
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

private val PRIVATE_ROOTS = listOf("/data/data/", "/data/user/0/")
