package dev.armbat

import org.junit.Assert.assertEquals
import org.junit.Test

class GuestLicensingTest {
    @Test
    fun responseDataMatchesLegacyResultFormat() {
        assertEquals(
            "0|-559038737|com.example.game|42|armbat|0",
            GuestLicensing.responseData(0xdeadbeefL, "com.example.game", "42"),
        )
        assertEquals(
            "0|0|com.example.game||armbat|0",
            GuestLicensing.responseData(0L, "com.example.game", ""),
        )
    }

    @Test
    fun handlesOnlyLicensingActionForVendingOrNoPackage() {
        val action = "com.android.vending.licensing.ILicensingService"
        assertEquals(true, GuestLicensing.targets(action, null, null))
        assertEquals(true, GuestLicensing.targets(action, null, "com.android.vending"))
        assertEquals(true, GuestLicensing.targets(action, "com.android.vending", null))
        assertEquals(false, GuestLicensing.targets(action, "com.example.game", null))
        assertEquals(false, GuestLicensing.targets(action, null, "com.example.game"))
        assertEquals(false, GuestLicensing.targets("com.example.ACTION", null, null))
        assertEquals(false, GuestLicensing.targets(null, null, null))
    }
}
