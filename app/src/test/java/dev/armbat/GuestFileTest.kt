package dev.armbat

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.ObjectInputStream
import java.io.ObjectOutputStream
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assume.assumeTrue
import org.junit.Before
import org.junit.Test

class GuestFileTest {

    private val game = "com.example.game"
    private val data = File("/storage/armbat/android/data/com.example.game").absoluteFile

    @Before
    fun bind() = GuestFile.bind(game, data)

    @After
    fun unbind() = GuestFile.bind("", File(""))

    private fun map(path: String) = mapPrivatePath(path, game, "/guest")

    @Test
    fun movesThePrivateFolderAndWhatLiesInIt() {
        assertEquals("/guest", map("/data/data/com.example.game"))
        assertEquals("/guest/files/a", map("/data/data/com.example.game/files/a"))
        assertEquals("/guest/files/a", map("/data/user/0/com.example.game/files/a"))
    }

    @Test
    fun keepsEveryOtherPath() {
        for (path in listOf(
            "", "files/a", "/", "/data/data", "/data/data/com.example.game2/a",
            "/data/data/com.example.gam", "/data/data/dev.armbat/files",
            "/sdcard/data/data/com.example.game", "/guest/files/a",
        )) {
            assertEquals(path, map(path))
        }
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
