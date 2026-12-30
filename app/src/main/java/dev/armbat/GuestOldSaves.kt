package dev.armbat

import java.io.DataInputStream
import java.io.File
import java.util.zip.ZipFile

/**
 * Hands a game the data it saved before 0.3.0.
 *
 * Until then the games shared the container's own preferences and databases, and
 * 0.2.2 had one `files` folder for a game's internal and external files. The old
 * files are still there, but nobody reads them. They are copied, never moved:
 * most names do not tell which game a file belongs to, so another one may need
 * it as well.
 *
 * [preferences] and [databases] are the container's own folders, [home] is the
 * game's private one and [data] its folder on the shared storage.
 */
internal class GuestOldSaves(
    private val packageName: String,
    private val preferences: File,
    private val databases: File,
    private val home: File,
    private val data: File,
) {
    /** The answer for this game, and below it the preferences already taken over. */
    private val state = File(home, "old-saves")

    /** Null when the game does not use its old saves. */
    private val taken: MutableSet<String>? by lazy {
        val lines = runCatching { state.readLines() }.getOrDefault(emptyList())
        if (lines.firstOrNull() == USE) lines.drop(1).toMutableSet() else null
    }

    private val internal = File(data, "files")

    enum class Found { NOTHING, OLD, BOTH }

    val isDecided: Boolean get() = state.isFile

    /** What there is to take over. Has to be asked before the game runs. */
    fun look(): Found {
        val old = oldPreferences() + oldDatabases()
        val last = old.maxOfOrNull { it.lastModified() } ?: return Found.NOTHING
        if (old.none { isOwn(it.name) } && !ranBefore(last)) {
            return Found.NOTHING
        }
        // A current file can be the older one: after a return to an old version.
        val both = oldPreferences().any { isNewer(currentPreferences(it), it) } ||
            oldDatabases().any { isNewerDatabase(it) }
        return if (both) Found.BOTH else Found.OLD
    }

    fun decide(use: Boolean) {
        home.mkdirs()
        state.writeText(if (use) "$USE\n" else "$KEEP\n")
    }

    /**
     * Copies the old preferences [name] to where the game reads them now, at the
     * first time it asks for them: only the game knows all its names. True when
     * [isForeign] entries may have come along.
     */
    @Synchronized
    fun takePreferences(name: String): Boolean {
        val taken = taken ?: return false
        if (name in taken) {
            return false
        }
        val file = File(preferences, "$name.xml")
        // The platform's copy from before a write that did not end.
        val old = backup(file).takeIf { it.isFile } ?: file
        if (!isGuestFile(file.name) || !old.isFile) {
            return false
        }
        // Noted first: a second try would take the place of what the game wrote since.
        taken.add(name)
        if (runCatching { state.appendText("$name\n") }.isFailure) {
            return false
        }
        val current = currentPreferences(file)
        return copy(old, current) { keep(backup(current)) }
    }

    /**
     * Whether a preference points into another game's folder. Two Gameloft games
     * kept theirs under one name, and Asphalt 8 crashed on the other's path.
     */
    fun isForeign(value: Any?): Boolean {
        val path = (value as? String)?.lowercase() ?: return false
        if (!path.startsWith("/") && !path.startsWith("file:/")) {
            return false
        }
        val own = packageName.lowercase()
        return GAME_FOLDER.findAll(path).any { it.groupValues[1] != own }
    }

    /**
     * Copies the databases only this game can have written. One that several
     * archives name is an advertising or statistics library's: it holds no save,
     * and a newer version of it ends the game ("Can't downgrade database").
     * [replace] tells whether they also take the place of newer ones.
     */
    fun takeDatabases(archive: File, replace: Boolean, others: () -> Sequence<File>) {
        val names = oldDatabases().map { it.name }.toSet()
        val own = names.filter { isOwn(it) }.toSet()
        var shared = named(archive, names - own)
        if (shared.isNotEmpty()) {
            for (other in others()) {
                shared = shared - named(other, shared)
                if (shared.isEmpty()) {
                    break
                }
            }
        }
        for (name in own + shared) {
            val old = File(databases, name)
            val current = currentDatabase(name)
            if (!replace && isNewerDatabase(old)) {
                continue
            }
            // A journal of the replaced one would be played into the old one.
            if (!copy(old, current) { SIDE_FILES.forEach { keep(File(current.path + it)) } }) {
                continue
            }
            for (side in SIDE_FILES.map { File(old.path + it) }.filter { it.isFile }) {
                copy(side, File(current.parentFile, side.name))
            }
        }
    }

    /**
     * Whether the game's data pack is only among its internal files, where older
     * versions put external ones. It is too big to copy, so the game then gets
     * one folder for both, and this adds the external files to it. Of two files
     * the later one wins, or with [replace] the old one.
     */
    fun takePack(external: File, replace: Boolean): Boolean {
        val files = File(external, "files")
        // A pack that only the external folder has, or has more of, is the one to use.
        if (hasPack(internal, files) || !hasPack(files, internal)) {
            return false
        }
        for (path in paths(files)) {
            val file = File(files, path)
            val old = File(internal, path)
            // A stopped download must not replace a big part of the pack.
            val isSmall = maxOf(file.length(), old.length()) <= MAX_FILE
            if (isSmall && (!old.isFile || !replace && isNewer(file, old))) {
                copy(file, old)
            }
        }
        correctPaths(external)
        return true
    }

    /** Games note the path of their data: N.O.V.A. 3 looks for its pack nowhere else. */
    private fun correctPaths(external: File) {
        val before = "${external.path}/"
        val current = preferences.listFiles { file ->
            file.name.startsWith(guestPreferenceName(packageName, ""))
        }
        for (file in current.orEmpty()) {
            val part = File(file.path + ".part")
            runCatching {
                val text = file.readText()
                if (before in text) {
                    part.writeText(text.replace(before, "${data.path}/"))
                    part.setLastModified(file.lastModified())
                    check(part.renameTo(file)) { "cannot write $file" }
                }
            }.onFailure {
                part.delete()
                ArmbatLog.w("Armbat", "old saves: ${file.name}: $it")
            }
        }
    }

    /** Copies the external files, but no pack. [replace] as for the databases. */
    fun takeExternalFiles(external: File, replace: Boolean) {
        val files = File(external, "files")
        val small = missing(internal, files).filter { File(internal, it).length() <= MAX_FILE }
        val fits = small.sumOf { File(internal, it).length() } <= MAX_COPY
        val skipped = if (fits) emptySet() else small.toSet()
        if (!hasPack(internal, files)) {
            ArmbatLog.i("Armbat", "old saves: both folders have a data pack, files/ keeps its own")
        }
        for (path in paths(internal) - skipped) {
            val old = File(internal, path)
            val file = File(files, path)
            // An older one is no copy of it: until 0.2.1 there were two folders.
            if (old.length() <= MAX_FILE && (!file.isFile || replace && isNewer(file, old))) {
                copy(old, file)
            }
        }
    }

    /** Whether [to] has all of [from], but for what is small enough to copy. */
    private fun hasPack(from: File, to: File): Boolean {
        val sizes = missing(from, to).map { File(from, it).length() }
        return sizes.none { it > MAX_FILE } && sizes.sum() <= MAX_COPY
    }

    /** The files of [from] that [to] lacks. A big one that is shorter was not finished. */
    private fun missing(from: File, to: File): List<String> = paths(from).filter {
        val length = File(from, it).length()
        val there = File(to, it)
        !there.isFile || length > MAX_FILE && there.length() < length
    }

    private fun paths(folder: File): List<String> =
        folder.walkTopDown().filter { it.isFile }.map { it.relativeTo(folder).path }.toList()

    private fun currentPreferences(old: File): File =
        File(preferences, guestPreferenceName(packageName, old.name))

    private fun currentDatabase(name: String): File = File(data, "databases/$name")

    private fun isNewer(current: File, old: File): Boolean =
        current.isFile && current.lastModified() > old.lastModified() && !sameContent(current, old)

    /** The last writes can still be in the log next to the database. */
    private fun isNewerDatabase(old: File): Boolean {
        val current = currentDatabase(old.name)
        val log = File(current.path + "-wal")
        val last = maxOf(old.lastModified(), File(old.path + "-wal").lastModified())
        return isNewer(current, old) || (log.length() > 0 && log.lastModified() > last)
    }

    /** The file the platform has next to preferences while it writes them. */
    private fun backup(file: File): File = File(file.path + ".bak")

    /** Moves [file] to [REPLACED], next to what is there. */
    private fun keep(file: File) {
        if (!file.isFile) {
            return
        }
        val place = if (file.startsWith(data)) {
            file.relativeTo(data).invariantSeparatorsPath
        } else {
            "shared_prefs/${file.name}"
        }
        // The shared storage takes fewer names than the private one.
        val kept = File(data, "$REPLACED/${place.replace(NOT_IN_NAMES, "_")}")
        val free = generateSequence(1) { it + 1 }.map { File("${kept.path}.$it") }
        val target = if (kept.exists()) free.first { !it.exists() } else kept
        target.parentFile?.mkdirs()
        if (!file.renameTo(target)) {
            file.copyTo(target)
            check(file.delete()) { "cannot move $file" }
        }
    }

    /**
     * Copies [from], which stays. What is in its place goes to [REPLACED], and
     * so does what [clear] keeps, but only once the copy is there.
     */
    private fun copy(from: File, to: File, clear: () -> Unit = {}): Boolean {
        val part = File(to.path + ".part")
        return runCatching {
            if (to.isFile && sameContent(from, to)) {
                clear()
                return@runCatching
            }
            from.copyTo(part, overwrite = true)
            part.setLastModified(from.lastModified())
            clear()
            keep(to)
            check(part.renameTo(to)) { "cannot write $to" }
        }.onFailure {
            part.delete()
            ArmbatLog.w("Armbat", "old saves: ${from.name}: $it")
        }.isSuccess
    }

    private fun oldPreferences(): List<File> =
        preferences.listFiles { file -> file.extension == "xml" && isGuestFile(file.name) }
            .orEmpty().toList()

    private fun oldDatabases(): List<File> =
        databases.listFiles { file -> SIDE_FILES.none { file.name.endsWith(it) } }
            .orEmpty().toList()

    /** Not one of the container's own, nor one that is a game's already. */
    private fun isGuestFile(name: String): Boolean = HOST_FILES.none { name.startsWith(it) }

    /** Named after this game, and not after one whose name only begins the same. */
    private fun isOwn(name: String): Boolean {
        val at = name.indexOf(packageName)
        val next = name.getOrNull(at + packageName.length)
        return at >= 0 && (next == null || !next.isLetterOrDigit())
    }

    /** Whether the game has a file from the time the old ones were still written. */
    private fun ranBefore(last: Long): Boolean =
        File(home, "files").let { it.isDirectory && it.lastModified() <= last } ||
            data.walkTopDown().any { it.isFile && it.lastModified() <= last }

    private fun named(archive: File, names: Set<String>): Set<String> {
        if (names.isEmpty()) {
            return names
        }
        return runCatching {
            ZipFile(archive).use { zip ->
                val dex = zip.entries().asSequence()
                    .filter { it.name.startsWith("classes") && it.name.endsWith(".dex") }
                    .map { entry -> zip.getInputStream(entry).use { it.readBytes() } }
                val found = mutableSetOf<String>()
                for (bytes in dex) {
                    // The whole string: "save_button" does not name "save".
                    names.filterTo(found) {
                        it !in found && GuestDexScan.containsAny(bytes, listOf(it), whole = true)
                    }
                }
                found
            }
        }.getOrDefault(names)
    }

    private fun sameContent(first: File, second: File): Boolean {
        var left = first.length()
        if (left != second.length()) {
            return false
        }
        val one = ByteArray(BLOCK)
        val two = ByteArray(BLOCK)
        DataInputStream(first.inputStream()).use { a ->
            DataInputStream(second.inputStream()).use { b ->
                while (left > 0) {
                    val size = minOf(left, BLOCK.toLong()).toInt()
                    a.readFully(one, 0, size)
                    b.readFully(two, 0, size)
                    if (!one.contentEquals(two)) {
                        return false
                    }
                    left -= size
                }
            }
        }
        return true
    }

    companion object {
        /** The current saves that old ones took the place of, in the game's data folder. */
        const val REPLACED = "replaced-saves"

        private const val USE = "use"
        private const val KEEP = "keep"

        private const val BLOCK = 64 * 1024
        private const val MAX_FILE = 8L * 1024 * 1024
        private const val MAX_COPY = 64L * 1024 * 1024

        private val SIDE_FILES = listOf("-journal", "-wal", "-shm")

        /** The container's own, a game's since 0.3.0, microG's, and the web view's. */
        private val HOST_FILES = listOf("armbat", "guest.", "microg.", "WebView", "AwOrigin")

        private val NOT_IN_NAMES = Regex("[:*?\"<>|\\\\]")

        private val GAME_FOLDER = Regex("/(?:android/(?:data|obb)|data/data|data/user/0)/([a-z0-9_.]+)")
    }
}
