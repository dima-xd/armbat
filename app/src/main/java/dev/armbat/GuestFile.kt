package dev.armbat

import java.io.File
import java.io.FileDescriptor
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.FileReader
import java.io.FileWriter
import java.io.RandomAccessFile
import java.net.URI
import java.nio.charset.Charset

/**
 * The java.io.File an archive allocates.
 *
 * `/data/data/<package>` is the application's own folder on a device, but no
 * such folder exists for a guest. [GuestDex] rewrites the constants that name
 * it; an archive that puts the path together at run time, for example from
 * getPackageName(), is only seen here. See [GuestPaths.map] for which paths
 * change.
 *
 * [GuestDexFiles] points the archive's `new File(...)` at this subclass, so it
 * declares the constructors of the platform class. The classes below do the
 * same for the ones that open a file by its name.
 */
open class GuestFile : File {

    constructor(path: String?) : super(GuestPaths.current(path))

    constructor(parent: String?, child: String?) :
        super(GuestPaths.current(File(parent, child).path))

    constructor(parent: File?, child: String?) :
        super(GuestPaths.current(File(parent, child).path))

    constructor(uri: URI?) : super(GuestPaths.current(File(uri).path))

    /** Serialized as a plain File, which a reader outside the container knows. */
    private fun writeReplace(): Any = File(path)

    companion object {
        private const val serialVersionUID = 1L
    }
}

open class GuestFileInputStream : FileInputStream {
    constructor(name: String?) : super(GuestPaths.current(name))
    constructor(file: File?) : super(file)
    constructor(descriptor: FileDescriptor?) : super(descriptor)
}

open class GuestFileOutputStream : FileOutputStream {
    constructor(name: String?) : super(GuestPaths.current(name))
    constructor(name: String?, append: Boolean) : super(GuestPaths.current(name), append)
    constructor(file: File?) : super(file)
    constructor(file: File?, append: Boolean) : super(file, append)
    constructor(descriptor: FileDescriptor?) : super(descriptor)
}

open class GuestRandomAccessFile : RandomAccessFile {
    constructor(name: String?, mode: String?) : super(GuestPaths.current(name), mode)
    constructor(file: File?, mode: String?) : super(file, mode)
}

open class GuestFileReader : FileReader {
    constructor(name: String?) : super(GuestPaths.current(name))
    constructor(file: File?) : super(file)
    constructor(descriptor: FileDescriptor?) : super(descriptor)
    constructor(name: String?, charset: Charset?) : super(GuestPaths.current(name), charset)
    constructor(file: File?, charset: Charset?) : super(file, charset)
}

open class GuestFileWriter : FileWriter {
    constructor(name: String?) : super(GuestPaths.current(name))
    constructor(name: String?, append: Boolean) : super(GuestPaths.current(name), append)
    constructor(file: File?) : super(file)
    constructor(file: File?, append: Boolean) : super(file, append)
    constructor(descriptor: FileDescriptor?) : super(descriptor)
    constructor(name: String?, charset: Charset?) : super(GuestPaths.current(name), charset)
    constructor(name: String?, charset: Charset?, append: Boolean) :
        super(GuestPaths.current(name), charset, append)
    constructor(file: File?, charset: Charset?) : super(file, charset)
    constructor(file: File?, charset: Charset?, append: Boolean) : super(file, charset, append)
}
