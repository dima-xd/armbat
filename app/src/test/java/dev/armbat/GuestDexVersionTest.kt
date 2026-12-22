package dev.armbat

import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestDexVersionTest {

    @Test
    fun upgradesHistorical036Magic() {
        val file = tempDex("dex\n036\u0000")
        try {
            assertTrue(GuestDex.normalizeVersion(file))
            assertEquals("dex\n035\u0000", magic(file))
            assertFalse(GuestDex.normalizeVersion(file))
        } finally {
            file.delete()
        }
    }

    @Test
    fun leavesOtherVersionsAlone() {
        val file = tempDex("dex\n037\u0000")
        try {
            assertFalse(GuestDex.normalizeVersion(file))
            assertEquals("dex\n037\u0000", magic(file))
        } finally {
            file.delete()
        }
    }

    private fun tempDex(magic: String): File {
        val file = File.createTempFile("dex-version-", ".dex")
        val bytes = ByteArray(0x70)
        magic.toByteArray(Charsets.US_ASCII).copyInto(bytes)
        file.writeBytes(bytes)
        return file
    }

    private fun magic(file: File): String = String(file.readBytes(), 0, 8, Charsets.US_ASCII)
}
