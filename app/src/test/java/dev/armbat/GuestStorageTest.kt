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

        assertTrue(GuestStorage.moveExternal(data, own) { true })

        assertEquals(10, File(own, "files/saves/slot1.dat").length())
        assertTrue(save.exists())
        assertFalse(File("${own.path}.part").exists())
    }

    @Test
    fun startsEmptyWithoutPrivateFiles() {
        assertTrue(GuestStorage.moveExternal(data, own) { true })
        assertTrue(File(own, "files").isDirectory)
    }

    @Test
    fun leavesOtherGamesAlone() {
        assertFalse(GuestStorage.moveExternal(data, own) { false })
        assertFalse(own.exists())
    }

    @Test
    fun leavesAGameWithExternalFilesAlone() {
        write("external/files/pack.bin", 10)
        assertFalse(GuestStorage.moveExternal(data, own) { true })
        assertFalse(own.exists())
    }

    @Test
    fun movesFilesImportedBeforeTheArchive() {
        GuestStorage.markImport(data)
        write("external/files/pack.bin", 33L * 1024 * 1024)
        write("files/slot1.dat", 10)
        GuestStorage.markImport(data)

        assertTrue(GuestStorage.moveExternal(data, own) { true })

        assertEquals(33L * 1024 * 1024, File(own, "files/pack.bin").length())
        assertEquals(10, File(own, "files/slot1.dat").length())
        assertFalse(File(data, "external").exists())
    }

    @Test
    fun leavesImportedFilesOfOtherGamesAlone() {
        GuestStorage.markImport(data)
        val pack = write("external/files/pack.bin", 10)
        assertFalse(GuestStorage.moveExternal(data, own) { false })
        assertTrue(pack.exists())
    }

    @Test
    fun anImportIntoAGameWithFilesIsNotMarked() {
        write("external/files/pack.bin", 10)
        GuestStorage.markImport(data)
        assertFalse(GuestStorage.moveExternal(data, own) { true })
    }

    @Test
    fun leavesAGameWithADataPackAlone() {
        write("files/pack.bin", 33L * 1024 * 1024)
        assertFalse(GuestStorage.moveExternal(data, own) { true })
        assertFalse(own.exists())
    }
}
