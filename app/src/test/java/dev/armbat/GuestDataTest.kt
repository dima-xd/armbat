package dev.armbat

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestDataTest {

    @Test
    fun recognizesZipNamesAndMimeTypes() {
        assertTrue(GuestData.isZipName("cache.zip"))
        assertTrue(GuestData.isZipName("CACHE.ZIP"))
        assertFalse(GuestData.isZipName("cache.7z"))
        assertFalse(GuestData.isZipName(null))
        assertTrue(GuestData.isZipMime("application/zip"))
        assertTrue(GuestData.isZipMime("application/x-zip-compressed"))
        assertTrue(GuestData.isZipMime("application/x-zip"))
        assertTrue(GuestData.isZipMime(" APPLICATION/ZIP ; charset=binary"))
        assertFalse(GuestData.isZipMime("application/vnd.android.package-archive"))
        assertFalse(GuestData.isZipMime(null))
    }

    @Test
    fun readsExpansionName() {
        val expansion = GuestData.expansion("main.42.com.example.game.obb")
        assertNotNull(expansion)
        assertEquals("main", expansion!!.kind)
        assertEquals("42", expansion.version)
        assertEquals("com.example.game", expansion.packageName)
    }

    @Test
    fun readsPatchWithUppercaseExtension() {
        val expansion = GuestData.expansion("patch.7.com.example.obb")
        assertNotNull(expansion)
        assertEquals("patch", expansion!!.kind)
        assertEquals("com.example", expansion.packageName)
    }

    @Test
    fun ignoresNamesThatAreNotExpansionFiles() {
        assertNull(GuestData.expansion("main.42.com.example.game.obb.bak"))
        assertNull(GuestData.expansion("com.example.game.obb"))
        assertNull(GuestData.expansion("main.42.game.obb"))
        assertNull(GuestData.expansion("main..com.example.obb"))
        assertNull(GuestData.expansion("main.42.com.example.zip"))
        assertNull(GuestData.expansion("xmain.42.com.example.obb"))
    }

    @Test
    fun keepsPlainRelativeZipNames() {
        assertEquals("a.txt", GuestData.safePath("a.txt"))
        assertEquals("Android/obb/com.example/main.1.com.example.obb", GuestData.safePath(
            "Android/obb/com.example/main.1.com.example.obb",
        ))
        assertEquals("a b/c.d", GuestData.safePath("a b/c.d"))
    }

    @Test
    fun dropsTheFolderAnArchiveWasPackedIn() {
        assertEquals(
            "android/obb/com.example/main.1.com.example.obb",
            GuestData.shared("Minecraft/Android/obb/com.example/main.1.com.example.obb"),
        )
        assertEquals(
            "android/data/com.example/external/files/save.dat",
            GuestData.shared("com.example/Android/data/com.example/files/save.dat"),
        )
    }

    @Test
    fun spellsTheSharedPrefixTheWayTheContainerCreatesIt() {
        assertEquals(
            "android/obb/com.example/main.1.com.example.obb",
            GuestData.shared("Android/obb/com.example/main.1.com.example.obb"),
        )
        assertEquals(
            "android/obb/com.example/main.1.com.example.obb",
            GuestData.shared("armbat/android/obb/com.example/main.1.com.example.obb"),
        )
    }

    @Test
    fun placesAnExpansionFileThatCameWithoutItsPrefix() {
        assertEquals(
            "android/obb/com.example/main.1.com.example.obb",
            GuestData.shared("repack/main.1.com.example.obb"),
        )
        assertEquals(
            "android/obb/com.example/patch.2.com.example.obb",
            GuestData.shared("patch.2.com.example.obb"),
        )
        assertEquals(
            "android/obb/com.example/main.1.com.example.obb",
            GuestData.shared("Android/obb/main.1.com.example.obb"),
        )
    }

    @Test
    fun putsExpansionFilesWithoutAPrefixIntoTheObbTree() {
        assertEquals(
            "android/obb/com.example/game.obb",
            GuestData.shared("com.example/game.obb"),
        )
        assertEquals("android/obb/game.obb", GuestData.shared("game.obb"))
    }

    @Test
    fun mapsAndroidDataIntoTheExternalTree() {
        assertEquals(
            "android/data/com.example/external/files/save.dat",
            GuestData.shared("Android/data/com.example/files/save.dat"),
        )
        assertEquals(
            "android/data/com.example/external/cache/icon.dat",
            GuestData.shared("Android/data/com.example/cache/icon.dat"),
        )
        assertEquals(
            "android/data/com.example/external/files/save.dat",
            GuestData.shared("Android/data/com.example/external/files/save.dat"),
        )
    }

    @Test
    fun putsEverythingElseUnderSharedData() {
        assertEquals("android/data/game/save.dat", GuestData.shared("game/save.dat"))
        assertEquals(
            "android/data/com.example/files/save.dat",
            GuestData.shared("com.example/files/save.dat"),
        )
        assertEquals(
            "android/data/main.1.com.example.obb.bak",
            GuestData.shared("main.1.com.example.obb.bak"),
        )
    }

    @Test
    fun refusesPathsThatLeaveTheRoot() {
        assertNull(GuestData.safePath("../escape.txt"))
        assertNull(GuestData.safePath("a/../../escape.txt"))
        assertNull(GuestData.safePath("/absolute.txt"))
        assertNull(GuestData.safePath("./relative.txt"))
        assertNull(GuestData.safePath("a//b.txt"))
        assertNull(GuestData.safePath("windows\\path.txt"))
        assertNull(GuestData.safePath("C:/drive.txt"))
        assertNull(GuestData.safePath(""))
    }

    @Test
    fun extractsFilesAndDropsTraversalEntries() {
        val root = Files.createTempDirectory("guestdata").toFile()
        try {
            val archive = ByteArrayOutputStream()
            ZipOutputStream(archive).use { zip ->
                zip.putNextEntry(ZipEntry("game/save.dat"))
                zip.write(byteArrayOf(1, 2, 3))
                zip.closeEntry()
                zip.putNextEntry(ZipEntry("readme.txt"))
                zip.write("hello".toByteArray())
                zip.closeEntry()
                zip.putNextEntry(ZipEntry("../escape.txt"))
                zip.write(byteArrayOf(9))
                zip.closeEntry()
                zip.putNextEntry(ZipEntry("__MACOSX/junk"))
                zip.write(byteArrayOf(9))
                zip.closeEntry()
            }

            val result = GuestData.extract(
                ByteArrayInputStream(archive.toByteArray()),
                root,
                expected = archive.size().toLong(),
            )

            assertEquals(2, result.files)
            assertEquals(5L + 3L, result.bytes)
            assertEquals(2, result.skipped)
            assertEquals(3, File(root, "game/save.dat").readBytes().size)
            assertEquals("hello", File(root, "readme.txt").readText())
            assertFalse(File(root.parentFile, "escape.txt").exists())
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun unpacksAWrappedArchiveIntoTheSharedTree() {
        val root = Files.createTempDirectory("guestdata").toFile()
        try {
            val archive = ByteArrayOutputStream()
            ZipOutputStream(archive).use { zip ->
                zip.putNextEntry(ZipEntry("Minecraft/Android/obb/com.example/main.1.com.example.obb"))
                zip.write(byteArrayOf(7, 7, 7, 7))
                zip.closeEntry()
                zip.putNextEntry(ZipEntry("Minecraft/Android/data/com.example/files/save.dat"))
                zip.write(byteArrayOf(1, 2))
                zip.closeEntry()
            }

            val result = GuestData.extract(
                ByteArrayInputStream(archive.toByteArray()),
                root,
                expected = archive.size().toLong(),
                place = GuestData::shared,
            )

            assertEquals(2, result.files)
            assertEquals(4, File(root, "android/obb/com.example/main.1.com.example.obb")
                .readBytes().size)
            assertEquals(2, File(root, "android/data/com.example/external/files/save.dat")
                .readBytes().size)
            assertFalse(File(root, "Minecraft").exists())
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun splitsAnArchiveWithoutAndroidPrefixesByEntryKind() {
        val root = Files.createTempDirectory("guestdata").toFile()
        try {
            val archive = ByteArrayOutputStream()
            ZipOutputStream(archive).use { zip ->
                zip.putNextEntry(ZipEntry("save.dat"))
                zip.write(byteArrayOf(1, 2))
                zip.closeEntry()
                zip.putNextEntry(ZipEntry("game.obb"))
                zip.write(byteArrayOf(3, 4, 5))
                zip.closeEntry()
            }

            GuestData.extract(
                ByteArrayInputStream(archive.toByteArray()),
                root,
                expected = archive.size().toLong(),
                place = GuestData::shared,
            )

            assertEquals(2, File(root, "android/data/save.dat").readBytes().size)
            assertEquals(3, File(root, "android/obb/game.obb").readBytes().size)
        } finally {
            root.deleteRecursively()
        }
    }

    @Test
    fun stopsWhenCancelled() {
        val root = Files.createTempDirectory("guestdata").toFile()
        try {
            val archive = ByteArrayOutputStream()
            ZipOutputStream(archive).use { zip ->
                zip.putNextEntry(ZipEntry("one.txt"))
                zip.write(ByteArray(1024))
                zip.closeEntry()
                zip.putNextEntry(ZipEntry("two.txt"))
                zip.write(ByteArray(1024))
                zip.closeEntry()
            }

            val result = GuestData.extract(
                ByteArrayInputStream(archive.toByteArray()),
                root,
                expected = 0,
                cancelled = { true },
            )

            assertEquals(0, result.files)
            assertFalse(File(root, "one.txt").exists())
        } finally {
            root.deleteRecursively()
        }
    }
}
