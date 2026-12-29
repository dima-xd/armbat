package dev.armbat

import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class GuestOldSavesTest {

    @get:Rule
    val folder = TemporaryFolder()

    private val preferences by lazy { folder.newFolder("shared_prefs") }
    private val databases by lazy { folder.newFolder("databases") }
    private val home by lazy { folder.newFolder("home") }
    private val data by lazy { folder.newFolder("data") }
    private val external get() = File(data, "external")

    private fun saves() = GuestOldSaves(GAME, preferences, databases, home, data)

    private fun write(directory: File, name: String, text: String, time: Long = OLD): File =
        File(directory, name).apply {
            parentFile?.mkdirs()
            writeText(text)
            setLastModified(time)
        }

    /** What a start does. True for one folder. */
    private fun takeExternal(replace: Boolean): Boolean {
        val saves = saves()
        val hasOneFolder = saves.takePack(external, replace)
        if (!hasOneFolder) {
            saves.takeExternalFiles(external, replace)
        }
        return hasOneFolder
    }

    private fun current(name: String) = File(preferences, "guest.$GAME.$name.xml")

    @Test
    fun findsNothingInANewInstall() {
        write(preferences, "armbat.screen.xml", "own")
        write(preferences, "WebViewChromiumPrefs.xml", "own")
        write(preferences, "guest.$GAME.Save.xml", "current")
        write(data, "files/save", "current")
        assertEquals(GuestOldSaves.Found.NOTHING, saves().look())
    }

    @Test
    fun aNewGameGetsNothingOfTheOthers() {
        write(preferences, "GamePrefs.xml", "another game's")
        write(preferences, "${GAME}2.xml", "another game's")
        write(data, "files/first", "new", time = NEW)
        assertEquals(GuestOldSaves.Found.NOTHING, saves().look())
    }

    @Test
    fun takesPreferencesOnceAndLeavesTheOldFile() {
        val old = write(preferences, "GamePrefs.xml", "level 7")
        write(data, "files/settings", "x")
        assertEquals(GuestOldSaves.Found.OLD, saves().look())
        assertFalse("not decided yet", saves().takePreferences("GamePrefs"))
        saves().decide(true)
        assertTrue(saves().takePreferences("GamePrefs"))
        assertEquals("level 7", current("GamePrefs").readText())
        assertTrue(old.isFile)
        // The game goes on, or deletes its file: neither brings the old one back.
        current("GamePrefs").writeText("level 8")
        assertFalse(saves().takePreferences("GamePrefs"))
        assertEquals("level 8", current("GamePrefs").readText())
        assertFalse(saves().takePreferences("armbat.screen"))
    }

    @Test
    fun asksWhenTheGameWasPlayedSince() {
        write(preferences, "$GAME.xml", "level 7")
        write(preferences, "guest.$GAME.$GAME.xml", "level 1", time = NEW)
        assertEquals(GuestOldSaves.Found.BOTH, saves().look())
        saves().decide(false)
        assertFalse(saves().takePreferences(GAME))
        assertEquals("level 1", current(GAME).readText())
        saves().decide(true)
        assertTrue(saves().takePreferences(GAME))
        assertEquals("level 7", current(GAME).readText())
        assertEquals(
            "level 1",
            File(data, "${GuestOldSaves.REPLACED}/shared_prefs/guest.$GAME.$GAME.xml").readText(),
        )
    }

    @Test
    fun aFailedCopyLeavesTheCurrentFileAndIsNotTriedAgain() {
        write(preferences, "Save.xml", "level 7")
        write(preferences, "guest.$GAME.Save.xml", "level 1", time = NEW)
        saves().decide(true)
        val blocked = write(preferences, "guest.$GAME.Save.xml.part/file", "in the way")
        assertFalse(saves().takePreferences("Save"))
        assertEquals("level 1", current("Save").readText())
        blocked.parentFile!!.deleteRecursively()
        assertFalse(saves().takePreferences("Save"))
        assertEquals("level 1", current("Save").readText())
    }

    @Test
    fun aBackupStandsForPreferencesThatWereNotWrittenToTheEnd() {
        write(preferences, "Save.xml", "lev")
        write(preferences, "Save.xml.bak", "level 7")
        write(preferences, "guest.$GAME.Save.xml.bak", "level 1", time = NEW)
        saves().decide(true)
        assertTrue(saves().takePreferences("Save"))
        assertEquals("level 7", current("Save").readText())
        assertFalse(File(preferences, "guest.$GAME.Save.xml.bak").exists())
    }

    @Test
    fun keepsEverythingItReplaces() {
        write(databases, "save.db", "old")
        val current = write(data, "databases/save.db", "level 1", time = NEW)
        val archive = archive("game.apk", "save.db")
        saves().takeDatabases(archive, true) { emptySequence() }
        current.writeText("level 2")
        saves().takeDatabases(archive, true) { emptySequence() }
        val kept = File(data, "${GuestOldSaves.REPLACED}/databases")
        assertEquals("level 1", File(kept, "save.db").readText())
        assertEquals("level 2", File(kept, "save.db.1").readText())
    }

    @Test
    fun theLastPlayedWinsAfterAReturnToAnOldVersion() {
        write(preferences, "$GAME.xml", "level 9", time = NEW)
        write(preferences, "guest.$GAME.$GAME.xml", "level 1")
        assertEquals(GuestOldSaves.Found.OLD, saves().look())
    }

    @Test
    fun onlyAPathOfAnotherGameIsForeign() {
        val saves = saves()
        assertTrue(saves.isForeign("/storage/emulated/0/armbat/android/data/com.other/files"))
        assertTrue(saves.isForeign("file:///data/data/com.other/files/a"))
        assertFalse(saves.isForeign("/storage/emulated/0/armbat/Android/data/$GAME/files"))
        assertFalse(saves.isForeign("{\"level\":7,\"from\":\"/data/data/com.other/files\"}"))
        assertFalse(saves.isForeign("/sdcard/gameloft/games"))
        assertFalse(saves.isForeign(7))
    }

    @Test
    fun takesOnlyDatabasesNoOtherArchiveNames() {
        write(databases, "save.db", "save")
        write(databases, "save.db-journal", "journal")
        write(databases, "analytics.db", "newer version")
        write(databases, "$GAME.db", "own")
        write(databases, "unknown.db", "of a game that is gone")
        val archive = archive("game.apk", "save.db", "analytics.db", "$GAME.db")
        val other = archive("other.apk", "analytics.db", "$GAME.db", "save.db.name")
        saves().takeDatabases(archive, false) { sequenceOf(other) }
        assertEquals(
            listOf("$GAME.db", "save.db", "save.db-journal"),
            File(data, "databases").list().orEmpty().sorted(),
        )
    }

    @Test
    fun aReplacedDatabaseLeavesNoJournal() {
        write(databases, "save.db", "old")
        write(data, "files/settings", "x")
        write(data, "databases/save.db", "new", time = NEW)
        write(data, "databases/save.db-wal", "of the new one", time = NEW)
        val archive = archive("game.apk", "save.db")
        assertEquals(GuestOldSaves.Found.BOTH, saves().look())
        saves().takeDatabases(archive, false) { emptySequence() }
        assertEquals("new", File(data, "databases/save.db").readText())
        saves().takeDatabases(archive, true) { emptySequence() }
        assertEquals(listOf("save.db"), File(data, "databases").list().orEmpty().toList())
        assertEquals("old", File(data, "databases/save.db").readText())
        assertEquals(
            listOf("save.db", "save.db-wal"),
            File(data, "${GuestOldSaves.REPLACED}/databases").list().orEmpty().sorted(),
        )
    }

    @Test
    fun aDatabaseWithANewerLogIsNewer() {
        write(databases, "save.db", "same")
        write(data, "files/settings", "x")
        write(data, "databases/save.db", "same")
        write(data, "databases/save.db-wal", "level 9", time = NEW)
        assertEquals(GuestOldSaves.Found.BOTH, saves().look())
        saves().takeDatabases(archive("game.apk", "save.db"), false) { emptySequence() }
        assertEquals("level 9", File(data, "databases/save.db-wal").readText())
    }

    @Test
    fun copiesSmallExternalFilesAndKeepsNewerOnes() {
        write(data, "files/save/slot1", "level 7")
        write(data, "files/slot2", "level 7")
        write(external, "files/slot2", "level 9", time = NEW)
        assertFalse(takeExternal(false))
        assertEquals("level 7", File(external, "files/save/slot1").readText())
        assertEquals("level 9", File(external, "files/slot2").readText())
        assertEquals("level 7", File(data, "files/slot2").readText())
        assertFalse(takeExternal(true))
        assertEquals("level 7", File(external, "files/slot2").readText())
    }

    @Test
    fun anExternalFileOfTheTwoFoldersOf021Stays() {
        write(data, "files/config", "internal", time = NEW)
        write(external, "files/config", "external")
        assertFalse(takeExternal(false))
        assertFalse(takeExternal(true))
        assertEquals("external", File(external, "files/config").readText())
    }

    private fun writePack(directory: File, name: String, size: Long = 9L shl 20) {
        java.io.RandomAccessFile(write(directory, name, ""), "rw").use { it.setLength(size) }
    }

    @Test
    fun aDataPackStaysInItsFolder() {
        writePack(data, "files/pack")
        write(data, "files/slot", "level 7")
        write(data, "files/progress", "level 7")
        // The game started once without its pack.
        write(external, "cache/tmp", "x", time = NEW)
        write(external, "files/log", "no pack", time = NEW)
        write(external, "files/slot", "level 9", time = NEW)
        writePack(external, "files/pack", 8L shl 10)
        assertTrue(takeExternal(false))
        assertEquals(9L shl 20, File(data, "files/pack").length())
        assertEquals("no pack", File(data, "files/log").readText())
        assertEquals("level 9", File(data, "files/slot").readText())
        assertEquals("level 7", File(data, "files/progress").readText())
    }

    @Test
    fun theOlderFilesStayInTheOneFolderWhenAskedFor() {
        writePack(data, "files/pack")
        write(data, "files/slot", "level 7")
        write(external, "files/slot", "level 1", time = NEW)
        assertTrue(takeExternal(true))
        assertEquals("level 7", File(data, "files/slot").readText())
    }

    @Test
    fun aDataPackThatIsThereAgainIsUsed() {
        for (place in listOf("files", "external/files")) {
            writePack(data, "$place/pack")
        }
        write(data, "files/slot", "level 7")
        assertFalse(takeExternal(false))
        assertEquals("level 7", File(external, "files/slot").readText())
    }

    @Test
    fun aNotedPathFollowsToTheOneFolder() {
        writePack(data, "files/pack")
        val noted = "${external.path}/files"
        write(preferences, "guest.$GAME.Paths.xml", "<string>$noted/pack</string>", time = NEW)
        assertTrue(takeExternal(false))
        assertEquals("<string>${data.path}/files/pack</string>", current("Paths").readText())
        assertEquals(NEW, current("Paths").lastModified())
    }

    @Test
    fun anUnfinishedOldPackIsNotUsed() {
        writePack(data, "files/pack")
        writePack(external, "files/pack", 20L shl 20)
        assertFalse(takeExternal(true))
        writePack(data, "files/other")
        assertFalse(takeExternal(true))
        assertFalse(takeExternal(false))
        assertEquals(20L shl 20, File(external, "files/pack").length())
    }

    @Test
    fun takesTheOldSaveFromAPackOfManySmallFiles() {
        for (place in listOf("files", "external/files")) {
            repeat(9) { writePack(data, "$place/part$it", 8L shl 20) }
        }
        write(data, "files/slot", "level 17")
        write(data, "files/config", "old")
        write(external, "files/slot", "level 1", time = NEW)
        write(external, "files/log", "new", time = NEW)
        assertFalse(takeExternal(true))
        assertEquals("level 17", File(external, "files/slot").readText())
        assertEquals("old", File(external, "files/config").readText())
    }

    @Test
    fun aPackOfManySmallFilesStaysInItsFolder() {
        repeat(9) { writePack(data, "files/part$it", 8L shl 20) }
        write(external, "files/log", "new", time = NEW)
        assertTrue(takeExternal(false))
        assertEquals("new", File(data, "files/log").readText())
    }

    @Test
    fun aSecondStartAfterAnUnfinishedOneDoesNotAsk() {
        write(databases, "save.db", "old")
        write(databases, "save.db-wal", "log", time = NEW)
        write(data, "files/settings", "x")
        val archive = archive("game.apk", "save.db")
        saves().takeDatabases(archive, false) { emptySequence() }
        assertEquals("log", File(data, "databases/save.db-wal").readText())
        assertEquals(GuestOldSaves.Found.OLD, saves().look())
    }

    @Test
    fun aStoppedDownloadDoesNotHoldBackTheSaves() {
        writePack(data, "files/pack")
        write(data, "files/slot", "level 7")
        writePack(external, "files/pack.tmp")
        for (replace in listOf(false, true)) {
            assertFalse(takeExternal(replace))
            assertEquals("level 7", File(external, "files/slot").readText())
            assertFalse(File(external, "files/pack").exists())
            File(external, "files/slot").delete()
        }
    }

    @Test
    fun aPackOnlyTheExternalFolderHasStaysThere() {
        writePack(data, "files/internal")
        writePack(external, "files/external")
        assertFalse(takeExternal(false))
        assertFalse(File(data, "files/external").exists())
    }

    /** An archive with a dex that has [strings] in its table and nothing else. */
    private fun archive(name: String, vararg strings: String): File {
        val table = 0x70
        var at = table + strings.size * 4
        val bytes = java.io.ByteArrayOutputStream()
        val offsets = strings.map { text -> at.also { at += text.length + 2 } }
        strings.forEach { bytes.write(it.length); bytes.write(it.toByteArray()); bytes.write(0) }
        val dex = java.nio.ByteBuffer.allocate(at).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        dex.put("dex\n035\u0000".toByteArray())
        dex.putInt(0x38, strings.size).putInt(0x3C, table)
        dex.position(table)
        offsets.forEach { dex.putInt(it) }
        dex.put(bytes.toByteArray())
        val file = File(folder.root, name)
        ZipOutputStream(file.outputStream()).use { zip ->
            zip.putNextEntry(ZipEntry("classes.dex"))
            zip.write(dex.array())
        }
        return file
    }

    private companion object {
        const val GAME = "com.example.game"
        const val OLD = 1_700_000_000_000L
        const val NEW = 1_800_000_000_000L
    }
}
