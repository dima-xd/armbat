package dev.armbat

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class MicroGPackagesTargetTest {
    @Test
    fun mapsGoogleActionsToArchivePackages() {
        assertEquals(
            "com.google.android.gms",
            MicroGPackages.actionPackage("com.google.android.gms.analytics.service.START"),
        )
        assertEquals(
            "com.google.android.gms",
            MicroGPackages.actionPackage("com.google.android.gsf.foo"),
        )
        assertEquals(
            "com.android.vending",
            MicroGPackages.actionPackage("com.android.vending.licensing.ILicensingService"),
        )
    }

    @Test
    fun ignoresActionsOfOtherPackages() {
        assertNull(MicroGPackages.actionPackage("com.bda.controller.IControllerService"))
        assertNull(MicroGPackages.actionPackage("com.google.android.c2dm.intent.REGISTER"))
        assertNull(MicroGPackages.actionPackage("com.google.android.gms"))
    }
}
