package dev.armbat

import android.content.Context
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class GuestScreenDensityTest {
    private val context: Context
        get() = RuntimeEnvironment.getApplication()

    @Test
    fun defaultsToAutomaticDensity() {
        assertEquals(GuestScreen.AUTO_DENSITY, GuestScreen.density(context))
        assertNull(GuestScreen.densityOverride(context, "com.example.game"))
    }

    @Test
    fun packageInheritsGlobalDensityUntilOverridden() {
        GuestScreen.setDensity(context, null, 480)
        assertEquals(480, GuestScreen.density(context, "com.example.game"))
        assertEquals(480, GuestScreen.density(context, null))

        GuestScreen.setDensity(context, "com.example.game", 240)
        assertEquals(240, GuestScreen.density(context, "com.example.game"))
        assertEquals(480, GuestScreen.density(context, null))

        GuestScreen.setDensity(context, "com.example.game", null)
        assertNull(GuestScreen.densityOverride(context, "com.example.game"))
        assertEquals(480, GuestScreen.density(context, "com.example.game"))
    }

    @Test
    fun explicitAutomaticPackageChoiceOverridesGlobal() {
        GuestScreen.setDensity(context, null, 640)
        GuestScreen.setDensity(context, "com.example.game", GuestScreen.AUTO_DENSITY)

        assertEquals(
            GuestScreen.AUTO_DENSITY,
            GuestScreen.densityOverride(context, "com.example.game"),
        )
        assertEquals(GuestScreen.AUTO_DENSITY, GuestScreen.density(context, "com.example.game"))
    }

    @Test
    fun clearingGlobalDensityRestoresAutomatic() {
        GuestScreen.setDensity(context, null, 320)
        GuestScreen.setDensity(context, null, null)

        assertEquals(GuestScreen.AUTO_DENSITY, GuestScreen.density(context))
        assertNull(GuestScreen.densityOverride(context, "com.example.game"))
    }

    @Test
    fun choicesContainAutomaticOfferedAndStoredCustomDensity() {
        assertEquals(
            listOf(0, 120, 160, 240, 320, 480, 640),
            GuestScreen.densityChoices(),
        )
        assertEquals(
            listOf(0, 120, 160, 240, 320, 420, 480, 640),
            GuestScreen.densityChoices(420),
        )
        assertEquals(
            listOf(0, 120, 160, 240, 320, 480, 640),
            GuestScreen.densityChoices(480),
        )
    }

    @Test
    fun resolveDensityPrefersOverrideOverNativeAndAutomatic() {
        assertEquals(
            240,
            GuestScreen.resolveDensity(
                GuestScreen.Resolution.NATIVE,
                720,
                override = 240,
                nativeDensity = 560,
            ),
        )
        assertEquals(
            560,
            GuestScreen.resolveDensity(
                GuestScreen.Resolution.NATIVE,
                720,
                override = GuestScreen.AUTO_DENSITY,
                nativeDensity = 560,
            ),
        )
    }

    @Test
    fun resolveDensityPicksNearestBucketFromShortSide() {
        assertEquals(
            320,
            GuestScreen.resolveDensity(
                GuestScreen.Resolution.P720,
                720,
                override = GuestScreen.AUTO_DENSITY,
                nativeDensity = 560,
            ),
        )
        assertEquals(
            480,
            GuestScreen.resolveDensity(
                GuestScreen.Resolution.P1080,
                1080,
                override = GuestScreen.AUTO_DENSITY,
                nativeDensity = 560,
            ),
        )
        assertEquals(
            240,
            GuestScreen.resolveDensity(
                GuestScreen.Resolution.P720,
                480,
                override = GuestScreen.AUTO_DENSITY,
                nativeDensity = 560,
            ),
        )
        assertEquals(
            640,
            GuestScreen.resolveDensity(
                GuestScreen.Resolution.P1440,
                1440,
                override = GuestScreen.AUTO_DENSITY,
                nativeDensity = 560,
            ),
        )
        assertEquals(
            640,
            GuestScreen.resolveDensity(
                GuestScreen.Resolution.P2160,
                2160,
                override = GuestScreen.AUTO_DENSITY,
                nativeDensity = 560,
            ),
        )
    }

    @Test
    fun resetOverridesIncludesDensity() {
        val packageName = "com.example.game"
        GuestScreen.setDensity(context, null, 480)
        GuestScreen.setDensity(context, packageName, 240)
        assertEquals(1, AppSettings.overrideCount(context, packageName))

        AppSettings.resetOverrides(context, packageName)

        assertNull(GuestScreen.densityOverride(context, packageName))
        assertEquals(0, AppSettings.overrideCount(context, packageName))
        assertEquals(480, GuestScreen.density(context, packageName))
    }
}
