package dev.armbat

import java.io.File
import java.io.RandomAccessFile
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestStorageTest {

    private val root: File = Files.createTempDirectory("armbat-storage").toFile()
    private val data = File(root, "data")
    private val own = File(root, "external/com.example")

    @After
    fun cleanUp() {
        root.deleteRecursively()
    }

    private fun write(name: String, size: Long) =
        File(data, name).apply {
            parentFile?.mkdirs()
            RandomAccessFile(this, "rw").use { it.setLength(size) }
        }

    @Test
    fun copiesThePrivateFiles() {
        val save = write("files/saves/slot1.dat", 10)
        File(data, "external/files").mkdirs()

        assertTrue(GuestStorage.placeExternal(data, own) { true })

        assertEquals(10, File(own, "files/saves/slot1.dat").length())
        assertTrue(save.exists())
        assertFalse(File("${own.path}.part").exists())
    }

    @Test
    fun startsEmptyWithoutPrivateFiles() {
        assertTrue(GuestStorage.placeExternal(data, own) { true })
        assertTrue(File(own, "files").isDirectory)
    }

    @Test
    fun leavesOtherGamesAlone() {
        assertTrue(GuestStorage.placeExternal(data, own) { false })
        assertFalse(own.exists())
        assertTrue(placed())
    }

    @Test
    fun leavesAGameWithExternalFilesAlone() {
        write("external/files/pack.bin", 10)
        assertTrue(GuestStorage.placeExternal(data, own) { true })
        assertFalse(own.exists())
    }

    @Test
    fun movesFilesImportedBeforeTheArchive() {
        GuestStorage.markImport(data)
        write("external/files/pack.bin", 33L * 1024 * 1024)
        write("files/slot1.dat", 10)
        GuestStorage.markImport(data)

        assertTrue(GuestStorage.placeExternal(data, own) { true })

        assertEquals(33L * 1024 * 1024, File(own, "files/pack.bin").length())
        assertEquals(10, File(own, "files/slot1.dat").length())
        assertFalse(File(data, "external").exists())
    }

    @Test
    fun leavesImportedFilesOfOtherGamesAlone() {
        GuestStorage.markImport(data)
        val pack = write("external/files/pack.bin", 10)
        assertTrue(GuestStorage.placeExternal(data, own) { false })
        assertTrue(pack.exists())
        assertFalse(own.exists())
    }

    @Test
    fun anImportIntoAGameWithFilesIsNotMarked() {
        write("external/files/pack.bin", 10)
        GuestStorage.markImport(data)
        assertTrue(GuestStorage.placeExternal(data, own) { true })
        assertFalse(own.exists())
    }

    private fun existing(name: String, size: Int) =
        File(own, name).apply {
            parentFile?.mkdirs()
            writeBytes(ByteArray(size))
        }

    private fun placed() = File(data, ".external-placed").exists()

    private fun waiting() = File(data, ".imported").exists()

    @Test
    fun anImportJoinsAFolderThatIsAlreadyThere() {
        val kept = existing("files/save.dat", 3)
        val replaced = existing("files/pack.bin", 3)
        GuestStorage.markImport(data)
        write("external/files/pack.bin", 10)
        write("external/files/levels/1.bin", 10)

        assertTrue(GuestStorage.placeExternal(data, own) { true })

        assertEquals(3, kept.length())
        assertEquals(10, replaced.length())
        assertEquals(10, File(own, "files/levels/1.bin").length())
        assertFalse(File(data, "external").exists())
        assertTrue(placed())
        assertFalse(waiting())
    }

    @Test
    fun otherFilesJoinItWithoutReplacingAny() {
        val kept = existing("files/save.dat", 3)
        val old = write("external/files/save.dat", 10)
        write("external/files/pack.bin", 10)

        assertTrue(GuestStorage.placeExternal(data, own) { true })

        assertEquals(3, kept.length())
        assertTrue(old.exists())
        // Looked at again at the next start, which costs little.
        assertFalse(GuestStorage.isPlaced(data, own))
        assertEquals(10, File(own, "files/pack.bin").length())
        assertTrue(placed())
    }

    @Test
    fun aFolderThatTurnsUpLaterIsJoinedToo() {
        write("external/files/pack.bin", 10)
        assertTrue(GuestStorage.placeExternal(data, own) { false })
        assertTrue(GuestStorage.isPlaced(data, own))

        existing("files/save.dat", 3)
        assertFalse(GuestStorage.isPlaced(data, own))
        assertTrue(GuestStorage.placeExternal(data, own) { false })

        assertEquals(10, File(own, "files/pack.bin").length())
        assertTrue(GuestStorage.isPlaced(data, own))
    }

    @Test
    fun anImportThatCannotJoinIsTriedAgain() {
        // A folder with a file in it has the name of the imported file.
        val inTheWay = existing("files/pack/old.bin", 3)
        GuestStorage.markImport(data)
        val pack = write("external/files/pack", 10)
        write("external/files/other.bin", 10)

        assertFalse(GuestStorage.placeExternal(data, own) { true })

        assertTrue(pack.exists())
        assertTrue(File(own, "files/other.bin").exists())
        assertFalse(placed())
        assertTrue(waiting())

        inTheWay.parentFile!!.deleteRecursively()
        assertTrue(GuestStorage.placeExternal(data, own) { true })
        assertEquals(10, File(own, "files/pack").length())
        assertTrue(placed())
        assertFalse(waiting())
    }

    @Test
    fun aMoveThatFailsIsTriedAgain() {
        val save = write("files/save.dat", 10)
        val inTheWay = own.parentFile!!.apply { writeBytes(ByteArray(1)) }

        assertFalse(GuestStorage.placeExternal(data, own) { true })

        assertTrue(save.exists())
        assertFalse(GuestStorage.isPlaced(data, own))

        // The game ran, or an import came, before the next try.
        write("external/files/pack.bin", 10)
        inTheWay.delete()
        assertTrue(GuestStorage.placeExternal(data, own) { true })

        assertEquals(10, File(own, "files/save.dat").length())
        assertEquals(10, File(own, "files/pack.bin").length())
        assertTrue(placed())
        assertFalse(waiting())
    }

    @Test
    fun aFailedMoveOfANewGameIsRemembered() {
        val inTheWay = own.parentFile!!.apply { writeBytes(ByteArray(1)) }
        assertFalse(GuestStorage.placeExternal(data, own) { true })
        write("external/files/pack.bin", 10)
        inTheWay.delete()
        assertTrue(GuestStorage.placeExternal(data, own) { true })
        assertEquals(10, File(own, "files/pack.bin").length())
    }

    @Test
    fun anImportThatCannotMoveIsTriedAgain() {
        GuestStorage.markImport(data)
        val pack = write("external/files/pack.bin", 10)
        val inTheWay = own.parentFile!!.apply { writeBytes(ByteArray(1)) }

        assertFalse(GuestStorage.placeExternal(data, own) { true })

        assertTrue(pack.exists())
        assertFalse(placed())
        assertTrue(waiting())

        inTheWay.delete()
        assertTrue(GuestStorage.placeExternal(data, own) { true })
        assertEquals(10, File(own, "files/pack.bin").length())
        assertTrue(placed())
        assertFalse(waiting())
    }

    @Test
    fun anImportIsPlacedWithoutAFolderToJoin() {
        GuestStorage.markImport(data)
        write("external/files/pack.bin", 10)

        assertTrue(GuestStorage.placeExternal(data, own) { true })

        assertEquals(10, File(own, "files/pack.bin").length())
        assertTrue(placed())
        assertFalse(waiting())
    }

    @Test
    fun anImportAfterTheArchiveWasRemovedIsMovedToo() {
        assertTrue(GuestStorage.placeExternal(data, own) { false })
        write("files/save.dat", 10)
        write("shared_prefs/settings.xml", 10)
        assertTrue(GuestStorage.isPlaced(data, own))

        // The archive is out of the library now, and one that builds the path comes back.
        GuestStorage.markImport(data)
        write("external/files/pack.bin", 10)
        assertFalse(GuestStorage.isPlaced(data, own))
        assertTrue(GuestStorage.placeExternal(data, own) { true })

        assertEquals(10, File(own, "files/pack.bin").length())
        assertEquals(10, File(own, "files/save.dat").length())
        assertTrue(GuestStorage.isPlaced(data, own))
        assertFalse(waiting())
    }

    @Test
    fun anImportDoesNotUndoTheChoiceOfAGameWithExternalFiles() {
        write("external/files/save.dat", 10)
        assertTrue(GuestStorage.placeExternal(data, own) { true })

        GuestStorage.markImport(data)

        assertTrue(GuestStorage.isPlaced(data, own))
        assertFalse(waiting())
    }

    @Test
    fun anImportedFileWinsOverAPrivateOneOfTheSameName() {
        val private = write("files/save.dat", 3)
        GuestStorage.markImport(data)
        write("external/files/save.dat", 10)

        assertTrue(GuestStorage.placeExternal(data, own) { true })

        assertEquals(10, File(own, "files/save.dat").length())
        assertEquals(3, private.length())
    }

    @Test
    fun leavesAGameWithADataPackAlone() {
        write("files/pack.bin", 33L * 1024 * 1024)
        assertTrue(GuestStorage.placeExternal(data, own) { true })
        assertFalse(own.exists())
    }
}
