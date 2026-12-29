package dev.armbat

import android.content.Context
import android.os.StatFs
import java.io.File
import java.util.zip.ZipFile

/**
 * A game shipped inside this APK.
 *
 * A single-game build carries the archive under `assets/bundle/game.apk` and
 * its expansion files under `assets/bundle/obb/`. On first start they are
 * copied out once: the archive into the library, the expansion files into the
 * game's obb folder with their original names (a game opens the exact file
 * name it was built for, so they are not renamed). The shell then starts the
 * game straight away instead of showing the library.
 *
 * The entries are read with ZipFile from the APK itself rather than through
 * AssetManager: an expansion file can be past 2 GB, which AssetManager's
 * int-sized lengths do not survive.
 */
object GameBundle {
    private const val PREFIX = "assets/bundle/"
    private const val GAME = PREFIX + "game.apk"
    private const val OBB = PREFIX + "obb/"
    private const val PREFS = "game_bundle"
    private const val LIGHT = PREFIX + "light/"      // shadow pictures for every hour, see RioLight in guest_gles.cpp
    private const val OBB_LIST = PREFIX + "obb.list"

    /** Whether this build carries a game at all. Cheap: one central-directory lookup. */
    fun present(context: Context): Boolean = runCatching {
        ZipFile(context.applicationInfo.sourceDir).use { it.getEntry(GAME) != null }
    }.getOrDefault(false)

    /**
     * Small changes to the game's menu files, written into the expansion files in place: `assets/bundle/menus.fix`, lines
     * `main|patch name place old new` (hex). A line is only written where the old or the new bytes stand. The file
     * `files/rio_menus_old` puts the old bytes back.
     */
    fun menus(context: Context, pkg: String) {
        runCatching {
            val lines = ZipFile(context.applicationInfo.sourceDir).use { zip ->
                val e = zip.getEntry(PREFIX + "menus.fix") ?: return
                zip.getInputStream(e).bufferedReader().readLines().map { it.trim().split(' ') }.filter { it.size == 5 }
            }
            // Menu files that grew (the page with our settings): `assets/bundle/menus/main|patch/name`, "/" in the name written as "!". They are put behind the end of the expansion file and its table points there;
            // where the old one stands is remembered, so rio_menus_old brings it back. The bytes go first, the table last: a stop in between leaves the old menu.
            val whole = ZipFile(context.applicationInfo.sourceDir).use { zip ->
                zip.entries().asSequence().filter { it.name.startsWith(PREFIX + "menus/") && !it.isDirectory }.map { e ->
                    val (kind, name) = e.name.removePrefix(PREFIX + "menus/").split('/', limit = 2); Triple(kind, name.replace('!', '/'), zip.getInputStream(e).use { it.readBytes() })
                }.toList()
            }
            val keep = context.getSharedPreferences(PREFS + "_menus", Context.MODE_PRIVATE)
            val old = File(context.filesDir, "rio_menus_old").exists()
            fun bytes(hex: String) = ByteArray(hex.length / 2) { hex.substring(2 * it, 2 * it + 2).toInt(16).toByte() }
            for ((kind, group) in lines.groupBy { it[0] }) {
                val obb = GuestStorage.obbDir(pkg).listFiles { f -> f.name.startsWith("$kind.") && f.name.endsWith(".obb") }?.firstOrNull() ?: continue
                java.io.RandomAccessFile(obb, "rw").use { f ->
                    // The archive: four big-endian words (second: where the data starts, third: where the names start, fourth: how many), then 16 bytes for each file.
                    f.readInt(); val data = f.readInt(); val names = f.readInt(); val count = f.readInt()
                    val table = ByteArray(16 * count).also { f.readFully(it) }
                    val text = ByteArray(data - names).also { f.seek(names.toLong()); f.readFully(it) }
                    val at = java.nio.ByteBuffer.wrap(table)
                    val place = HashMap<String, Long>()
                    for (i in 0 until count) {
                        val n = at.getInt(16 * i + 8); var e = n; while (text[e] != 0.toByte()) e++
                        val name = String(text, n, e - n, Charsets.ISO_8859_1)
                        val fresh = whole.firstOrNull { it.first == kind && it.second == name }
                        if (fresh == null && group.none { it[1] == name }) continue
                        val key = "$kind/$name"; val offset = at.getInt(16 * i).toLong() and 0xffffffffL; val size = at.getInt(16 * i + 4)
                        val first = keep.getString(key, null)?.split(' ')?.map { it.toLong() }
                        if (fresh == null) { place[name] = first?.get(0) ?: offset; continue }
                        // a freshly copied expansion file has its own table again: then what stands in it is the old place
                        val known = first ?: listOf(offset, size.toLong(), f.length()).also { check(keep.edit().putString(key, it.joinToString(" ")).commit()) }
                        place[name] = known[0]
                        val end = known[2] + whole.takeWhile { it !== fresh }.filter { it.first == kind }.sumOf { (it.third.size + 15L) / 16 * 16 }
                        val goal = if (old) known[0] to known[1] else end to fresh.third.size.toLong()
                        if (!old) {
                            val now = ByteArray(fresh.third.size); val there = f.length() >= end + now.size && run { f.seek(end); f.readFully(now); now.contentEquals(fresh.third) }
                            if (!there) { f.seek(end); f.write(fresh.third); f.fd.sync() }
                        }
                        if (offset != goal.first || size.toLong() != goal.second) {
                            f.seek(16L + 16 * i); f.writeInt(goal.first.toInt()); f.writeInt(goal.second.toInt()); f.fd.sync()
                            ArmbatLog.i("RioMenus", "$name: now ${goal.second} bytes at ${goal.first}")
                        }
                    }
                    var wrote = 0; var strange = 0
                    for (l in group) {
                        val from = bytes(l[3]); val to = bytes(l[4])
                        val here = (place[l[1]] ?: continue) + l[2].toLong()
                        val now = ByteArray(from.size); f.seek(here); f.readFully(now)
                        val want = if (old) from else to
                        if (now.contentEquals(want)) continue
                        if (!now.contentEquals(from) && !now.contentEquals(to)) { strange++; continue }
                        f.seek(here); f.write(want); wrote++
                    }
                    ArmbatLog.i("RioMenus", "$kind: $wrote places written, $strange unknown, old=$old")
                }
            }
        }.onFailure { ArmbatLog.w("RioMenus", "$it") }
    }

    /**
     * Copies whatever is missing or stale and returns the package to start.
     * [progress] gets 0..100. Throws with a readable message on failure.
     */
    fun install(context: Context, progress: (Int) -> Unit): String {
        GuestStorage.migrateLegacy(context, progress)
        val source = File(context.applicationInfo.sourceDir)
        val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        // The APK's own timestamp changes with every install or update, so a
        // new build re-checks its files once and an unchanged one skips the work.
        val stamp = "${source.length()}:${source.lastModified()}"
        ZipFile(source).use { zip ->
            val gameEntry = zip.getEntry(GAME) ?: error("No bundled game")
            val packageName = prefs.getString("package", null)
                ?.takeIf { prefs.getString("stamp", null) == stamp }
            if (packageName != null && File(prefs.getString("apk", "")!!).isFile) {
                return packageName
            }

            val root = GuestStorage.root()
            if (!root.isDirectory && !root.mkdirs()) error("Cannot create ${root.path}")

            val obbEntries = zip.entries().asSequence()
                .filter { it.name.startsWith(OBB) && !it.isDirectory && it.name.endsWith(".obb") }
                .toList()
            val lightEntries = zip.entries().asSequence().filter { it.name.startsWith(LIGHT) && !it.isDirectory }.toList()
            val total = (gameEntry.size + obbEntries.sumOf { it.size } + lightEntries.sumOf { it.size }).coerceAtLeast(1)
            var done = 0L

            // A file is current only if it was written from this exact entry:
            // the zip's CRC and size are kept per target, so an edited OBB or
            // game of the same size is still copied out again.
            val files = context.getSharedPreferences(PREFS + "_files", Context.MODE_PRIVATE)
            fun copy(entry: java.util.zip.ZipEntry, target: File) {
                val sig = "${entry.crc}:${entry.size}"
                if (target.isFile && target.length() == entry.size && files.getString(target.absolutePath, null) == sig) {
                    done += entry.size
                    progress((done * 100 / total).toInt())
                    return
                }
                target.parentFile?.mkdirs()
                val free = StatFs(target.parentFile!!.absolutePath).availableBytes
                if (free < entry.size + 64L * 1024 * 1024) {
                    error("Not enough free space. Free at least ${(entry.size shr 20) + 64} MB and open the game again.")
                }
                val part = File(target.parentFile, target.name + ".part")
                part.delete()
                zip.getInputStream(entry).use { input ->
                    part.outputStream().use { output ->
                        val buffer = ByteArray(1 shl 20)
                        var last = -1
                        while (true) {
                            val n = input.read(buffer)
                            if (n < 0) break
                            output.write(buffer, 0, n)
                            done += n
                            val pct = (done * 100 / total).toInt()
                            if (pct != last) { last = pct; progress(pct) }
                        }
                        output.fd.sync()
                    }
                }
                if (part.length() != entry.size) {
                    part.delete()
                    error("Game data copy was incomplete. Open the game again.")
                }
                target.delete()
                if (!part.renameTo(target)) error("Cannot write ${target.name}")
                files.edit().putString(target.absolutePath, sig).commit()
            }

            // The archive goes to a private staging name first, so its package
            // can be read before it gets its library name.
            val staged = File(root, ".bundle-game.apk")
            copy(gameEntry, staged)
            @Suppress("DEPRECATION")
            val info = context.packageManager.getPackageArchiveInfo(staged.absolutePath, 0)
                ?: error("Bundled game is unreadable")
            val pkg = info.packageName
            val name = "$pkg-${info.versionName ?: "app"}".replace(Regex("[^A-Za-z0-9._-]"), "_") + ".apk"
            val apk = File(root, name)
            // Always take the freshly unpacked archive: an edited game can keep
            // the same size, and only a new file makes the dex cache rebuild.
            apk.delete()
            if (!staged.renameTo(apk)) {
                staged.copyTo(apk, overwrite = true)
                staged.delete()
            }
            // Other builds of the same game would show up as a second tile.
            root.listFiles { f -> f.isFile && f.name.startsWith("$pkg-") && f.name.endsWith(".apk") && f != apk }
                ?.forEach { it.delete() }

            GuestStorage.ensure(pkg)
            val obbDir = GuestStorage.obbDir(pkg)
            for (entry in obbEntries) {
                copy(entry, File(obbDir, entry.name.substringAfterLast('/')))
            }
            if (lightEntries.isNotEmpty()) {
                val lights = File(context.filesDir, "rio_light").apply { mkdirs() }
                for (entry in lightEntries) copy(entry, File(lights, entry.name.substringAfterLast('/')))
                File(lights, "ready").createNewFile()
            }
            zip.getEntry(PREFIX + "rio_wheels.bin")?.let { copy(it, File(context.filesDir, "rio_wheels.bin")) }   // wheels with real spokes (guest_gles.cpp, rio_vehicles)
            zip.getEntry(PREFIX + "rio_cars.bin")?.let { copy(it, File(context.filesDir, "rio_cars.bin")) }   // the cars' pictures at four times the size (rio_sheets.h)
            zip.getEntry(PREFIX + "rio_parts.bin")?.let { copy(it, File(context.filesDir, "rio_parts.bin")) }   // lamps and grilles (rio_parts.h)
            zip.getEntry(PREFIX + "rio_walls.bin")?.let { copy(it, File(context.filesDir, "rio_walls.bin")) }   // the city's big walls (rio_walls.h)
            zip.getEntry(PREFIX + "rain.bank")?.let { copy(it, File(context.filesDir, "rain.bank")) }   // rain, wind and thunder (rio_weather.inc)
            // A small build lists the expansion files the game needs instead of
            // carrying them; they are found on the phone's storage by name and size.
            val required = zip.getEntry(OBB_LIST)?.let { e ->
                zip.getInputStream(e).bufferedReader().readLines()
                    .mapNotNull { line -> line.trim().split(' ').takeIf { it.size == 2 } }
                    .map { (n, size) -> n to size.toLong() }
            }.orEmpty()
            ObbFinder.ensure(obbDir, required, progress)
            progress(100)
            prefs.edit()
                .putString("package", pkg)
                .putString("apk", apk.absolutePath)
                .putString("stamp", stamp)
                .apply()
            return pkg
        }
    }
}
