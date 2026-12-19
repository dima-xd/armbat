package dev.armbat

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Test

class GuestPreferenceNameTest {

    @Test
    fun separatesPreferenceFilesOfDifferentArchives() {
        val first = guestPreferenceName("com.gameloft.android.GAND.GloftTTSS", "GamePrefs")
        val second = guestPreferenceName("com.gameloft.android.HEP.GloftA8HP", "GamePrefs")
        assertNotEquals(first, second)
    }

    @Test
    fun keepsArchiveAndCallerNameInTheFile() {
        assertEquals(
            "guest.com.example.game.GamePrefs",
            guestPreferenceName("com.example.game", "GamePrefs"),
        )
    }

    @Test
    fun doesNotCollideWithTheContainersOwnPreferences() {
        val guest = guestPreferenceName("com.example.game", "Settings")
        assertNotEquals("Settings", guest)
        assertNotEquals("com.example.game.Settings", guest)
    }
}
