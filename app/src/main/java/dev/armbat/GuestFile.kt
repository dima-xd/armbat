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

/** [path], moved into [data] when it is the private folder of [packageName] or lies in it. */
internal fun mapPrivatePath(path: String, packageName: String, data: String): String {
    for (root in PRIVATE_ROOTS) {
        if (!path.startsWith(root) || !path.startsWith(packageName, root.length)) {
            continue
        }
        val end = root.length + packageName.length
        if (path.length == end || path[end] == '/') {
            return data + path.substring(end)
        }
    }
    return path
}

private val PRIVATE_ROOTS = listOf("/data/data/", "/data/user/0/")
