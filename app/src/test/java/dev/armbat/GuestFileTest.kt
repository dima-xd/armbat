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

    private val guest = "/storage/armbat/android/data/com.example.game"

    private fun map(path: String) = mapPrivatePath(path, game, guest)

    @Test
    fun movesThePrivateFolderAndWhatLiesInIt() {
        assertEquals(guest, map("/data/data/com.example.game"))
        assertEquals(guest, map("/data/data/com.example.game/"))
        assertEquals("$guest/files/a", map("/data/data/com.example.game/files/a"))
        assertEquals("$guest/files/a", map("/data/user/0/com.example.game/files/a"))
        assertEquals("$guest/files/..a", map("/data/data/com.example.game/files/..a"))
    }

    @Test
    fun movesAPathThatStaysInTheFolder() {
        for (path in listOf(
            "/data/data/com.example.game/files/../shared_prefs/a",
            "/data/data/com.example.game/./files//../shared_prefs/a",
            "/data/data/com.example.game/../com.example.game/shared_prefs/a",
            "/data/data/com.example.other/../com.example.game/shared_prefs/a",
            "//data/./data/com.example.game/shared_prefs/a",
            "/../data/data/com.example.game/shared_prefs/a",
        )) {
            assertEquals(path, "$guest/shared_prefs/a", map(path))
        }
        assertEquals(guest, map("/data/data/com.example.game/files/.."))
    }

    @Test
    fun keepsAPathThatLeavesTheFolder() {
        for (root in listOf("/data/data", "/data/user/0")) {
            for (path in listOf(
                "$root/com.example.game/..",
                "$root/com.example.game/../",
                "$root/com.example.game/../../files/secret",
                "$root/com.example.game/files/../../secret",
                "$root/com.example.game/./.././secret",
                "$root/com.example.game//..//secret",
                "$root/com.example.game/../com.example.game2/files/a",
                "$root/com.example.game/../dev.armbat/files/a",
                "$root/com.example.game/../../../../../../secret",
            )) {
                assertEquals(path, map(path))
            }
        }
    }

    /** Two steps to the same place: the folder first, then a child that leaves it. */
    @Test
    fun aChildCannotLeaveTheMovedFolder() {
        assertEquals("/data/files/secret", map("$guest/../../files/secret"))
        assertEquals("/data/data/secret", map("$guest/files/../../secret"))
        assertEquals("/data/data", map("$guest/.."))
        assertEquals("/", map("$guest/../../../../../.."))
        assertEquals("$guest/files/../shared_prefs/a", map("$guest/files/../shared_prefs/a"))
        assertEquals("$guest/../com.example.game/files/a", map("$guest/../com.example.game/files/a"))
    }

    @Test
    fun theExternalFilesStillLeadToTheSharedStorage() {
        val path = "$guest/external/files/../../../../../../Download/a"
        assertEquals(path, map(path))
        assertEquals("/data/secret", map("$guest/externals/../../../secret"))
    }

    @Test
    fun keepsEveryOtherPath() {
        for (path in listOf(
            "", "files/a", "/", "/data/data", "/data/data/com.example.game2/a",
            "/data/data/com.example.gam", "/data/data/dev.armbat/files",
            "/sdcard/data/data/com.example.game", "$guest/files/a", "${guest}2/../a",
            "data/data/com.example.game/files/a", "../data/data/com.example.game/a",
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
    fun noConstructorLeadsOutOfTheFolder() {
        assumeTrue(File.separatorChar == '/')
        val folder = GuestFile("/data/data/$game")
        val outside = "/data/files/secret"
        assertEquals(outside, GuestFile("/data/data/$game/../../files/secret").canonicalPath)
        assertEquals(outside, GuestFile("/data/data/$game", "../../files/secret").canonicalPath)
        assertEquals(outside, GuestFile(File("/data/data/$game"), "../../files/secret").canonicalPath)
        assertEquals(outside, GuestFile(folder, "../../files/secret").canonicalPath)
        assertEquals(outside, GuestFile(folder.path, "../../files/secret").canonicalPath)
        assertEquals(
            outside,
            GuestFile(java.net.URI("file:///data/data/$game/../../files/secret")).canonicalPath,
        )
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
