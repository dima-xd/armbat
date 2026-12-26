package dev.armbat

import org.junit.Assert.assertEquals
import org.junit.Test

class GuestPathsTest {

    private val game = "com.example.game"
    private val shared = "/storage/emulated/0/armbat"
    private val guest = "$shared/android/data/$game"
    private val external = "$guest/external"
    private val unshared = "/data/user/0/dev.armbat/files/guest/$game"
    private val alias = "/data/data/dev.armbat/files/guest/$game"

    private val paths = GuestPaths(game, guest, external, listOf(unshared, alias), shared)

    private fun map(path: String) = paths.map(path)

    private fun keeps(vararg all: String) {
        for (path in all) {
            assertEquals(path, map(path))
        }
    }

    @Test
    fun movesThePrivateFolderAndWhatLiesInIt() {
        assertEquals(guest, map("/data/data/$game"))
        assertEquals("$guest/files/a", map("/data/data/$game/files/a"))
        assertEquals("$guest/files/a", map("/data/user/0/$game/files/a"))
        assertEquals("$guest/files/..a", map("/data/data/$game/files/..a"))
    }

    @Test
    fun movesAPathThatStaysInTheFolder() {
        for (path in listOf(
            "/data/data/$game/files/../shared_prefs/a",
            "/data/data/$game/./files//../shared_prefs/a",
            "/data/data/$game/../$game/shared_prefs/a",
            "/data/data/com.example.other/../$game/shared_prefs/a",
            "//data/./data/$game/shared_prefs/a",
            "/../data/data/$game/shared_prefs/a",
        )) {
            assertEquals(path, "$guest/shared_prefs/a", map(path))
        }
        assertEquals(guest, map("/data/data/$game/files/.."))
    }

    @Test
    fun keepsAPathThatLeavesTheFolder() {
        for (root in listOf("/data/data", "/data/user/0")) {
            keeps(
                "$root/$game/..",
                "$root/$game/../",
                "$root/$game/../../files/secret",
                "$root/$game/files/../../secret",
                "$root/$game/./.././secret",
                "$root/$game//..//secret",
                "$root/$game/../com.example.game2/files/a",
                "$root/$game/../dev.armbat/files/a",
                "$root/$game/../../../../../../secret",
            )
        }
    }

    @Test
    fun keepsEveryOtherPath() = keeps(
        "", "files/a", "/", "/data/data", "/data/data/com.example.game2/a",
        "/data/data/com.example.gam", "/data/data/dev.armbat/files",
        "/sdcard/data/data/$game", "$guest/files/a", "${guest}2/../a", "$external/files//a",
        "$unshared/code_cache/a", "$shared/$game/../a",
        "data/data/$game/files/a", "../data/data/$game/a",
    )

    /** Two steps to the same place: the folder first, then a child that leaves it. */
    @Test
    fun aChildLeavesAFolderToWhereItDoesOnADevice() {
        for (folder in listOf(guest, unshared, alias)) {
            assertEquals("/data/files/secret", map("$folder/../../files/secret"))
            assertEquals("/data/data/secret", map("$folder/files/../../secret"))
            assertEquals("/data/data", map("$folder/.."))
            assertEquals("/", map("$folder/../../../../../.."))
            assertEquals("/data/files/secret", map("$folder/external2/../../../files/secret"))
            keeps("$folder/files/../shared_prefs/a", "$folder/../$game/files/a")
        }
        assertEquals("$guest/files/a", map("$unshared/../../data/$game/files/a"))
    }

    @Test
    fun aDoubledSlashDoesNotHideAFolder() {
        assertEquals("/data/files/secret", map("/$guest/../../files/secret"))
        assertEquals("/data/files/secret", map("/.$guest/../../files/secret"))
        assertEquals("/data/files/secret", map("/data//user/./0/dev.armbat/files/guest/$game/../../files/secret"))
        assertEquals("$shared/a", map("/$external/files/../../../../a"))
    }

    /** From the external files, `..` is a usual way up to the shared storage. */
    @Test
    fun theExternalFilesLeadToTheSharedStorage() {
        assertEquals("$shared/Download/a", map("$external/files/../../../../Download/a"))
        assertEquals(shared, map("$external/../../.."))
        assertEquals("$shared/Android/obb/$game/a", map("$external/files/../../../obb/$game/a"))
        assertEquals("$external/files/a", map("$external/../../data/$game/files/a"))
        assertEquals("$shared/Android/data/files/a", map("$external/../files/a"))
        keeps("$external/files/../cache/a")
    }

    @Test
    fun aPathCanLeaveTheSharedStorage() {
        assertEquals("/storage/emulated/secret", map("$external/../../../../secret"))
        assertEquals("/data/data/secret", map("$external/../../../../../../data/data/secret"))
        assertEquals("$guest/files/a", map("$external/../../../../../../data/data/$game/files/a"))
    }
}
