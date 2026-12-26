package dev.armbat

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.ObjectInputStream
import java.io.ObjectOutputStream
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assume.assumeTrue
import org.junit.Before
import org.junit.Test

class GuestFileTest {

    private val game = "com.example.game"
    private val data = Files.createTempDirectory("armbat-file").toFile()

    @Before
    fun bind() = GuestPaths.bind(
        GuestPaths(game, data.path, "${data.path}/external", emptyList(), "/shared"),
    )

    @After
    fun unbind() {
        GuestPaths.bind(null)
        data.deleteRecursively()
    }

    @Test
    fun findsTheFolderInAPath() {
        assertEquals(File(data, "files/a"), GuestFile("/data/data/$game/files/a"))
    }

    /** File joins with the separator of the machine that runs the test. */
    @Test
    fun findsTheFolderInAJoinedPath() {
        assumeTrue(File.separatorChar == '/')
        val wanted = File(data, "files/a")
        assertEquals(wanted, GuestFile("/data/data/$game/", "files/a"))
        assertEquals(wanted, GuestFile("/data/data", "$game/files/a"))
        assertEquals(wanted, GuestFile(File("/data/data/$game"), "files/a"))
    }

    @Test
    fun noConstructorLeadsOutOfTheFolder() {
        assumeTrue(File.separatorChar == '/')
        val outside = File("/data/files/secret").canonicalPath
        for (file in listOf(
            GuestFile("/data/data/$game/../../files/secret"),
            GuestFile("/data/data/$game", "../../files/secret"),
            GuestFile(File("/data/data/$game"), "../../files/secret"),
            GuestFile(java.net.URI("file:///data/data/$game/../../files/secret")),
        )) {
            assertEquals(outside, file.canonicalPath)
        }
    }

    @Test
    fun opensAFileByItsPath() {
        val name = "/data/data/$game/a"
        GuestFileOutputStream(name).use { it.write("ab".toByteArray()) }
        GuestFileOutputStream(name, true).use { it.write("c".toByteArray()) }
        assertEquals("abc", File(data, "a").readText())
        assertEquals("abc", GuestFileInputStream(name).use { it.readBytes().decodeToString() })
        GuestRandomAccessFile(name, "rw").use { it.setLength(1) }
        assertEquals("a", GuestFileReader(name).use { it.readText() })
        GuestFileWriter(name).use { it.write("d") }
        GuestFileWriter(name, true).use { it.write("e") }
        assertEquals("de", File(data, "a").readText())
        GuestFileWriter(name, Charsets.UTF_16BE).use { it.write("f") }
        GuestFileWriter(name, Charsets.UTF_16BE, true).use { it.write("g") }
        assertEquals("fg", GuestFileReader(name, Charsets.UTF_16BE).use { it.readText() })
    }

    @Test
    fun answersLikeThePlatformClassOtherwise() {
        assertEquals(File("/a", "b"), GuestFile("/a", "b"))
        assertEquals(File(null as String?, "b"), GuestFile(null as String?, "b"))
        assertEquals(File("", "b"), GuestFile("", "b"))
        assertEquals(File("/a").hashCode(), GuestFile("/a").hashCode())
    }

    @Test
    fun serializesAsThePlatformClass() {
        val bytes = ByteArrayOutputStream()
        ObjectOutputStream(bytes).use { it.writeObject(GuestFile("/a/b")) }
        val read = ObjectInputStream(ByteArrayInputStream(bytes.toByteArray())).readObject()
        assertEquals(File::class.java, read.javaClass)
        assertEquals(File("/a/b"), read)
    }
}
