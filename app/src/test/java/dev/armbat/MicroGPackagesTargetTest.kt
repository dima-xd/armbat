package dev.armbat

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class MicroGPackagesTargetTest {
    private val archives = setOf("com.google.android.gms", "com.android.vending")
    private val hasArchive = { name: String? -> name in archives }

    @Test
    fun explicitComponentTargetWinsOverPackageOnTheSameIntent() {
        assertTrue(MicroGPackages.explicitTarget("com.google.android.gms", null, hasArchive)!!)
        assertTrue(MicroGPackages.explicitTarget(null, "com.android.vending", hasArchive)!!)
        assertTrue(
            MicroGPackages.explicitTarget(
                "com.google.android.gms",
                "com.android.vending",
                hasArchive,
            )!!,
        )
        assertFalse(
            MicroGPackages.explicitTarget(
                "com.example.game",
                "com.google.android.gms",
                hasArchive,
            )!!,
        )
        assertTrue(
            MicroGPackages.explicitTarget(
                "com.google.android.gms",
                "com.example.game",
                hasArchive,
            )!!,
        )
        assertFalse(MicroGPackages.explicitTarget("com.example.game", null, hasArchive)!!)
        assertFalse(MicroGPackages.explicitTarget(null, "com.example.game", hasArchive)!!)
        assertNull(MicroGPackages.explicitTarget(null, null, hasArchive))
    }

    @Test
    fun canonicalProcessMapsArchivePackageAndItsSubprocessesWithoutPrefixCollisions() {
        assertEquals(
            "com.google.android.gms",
            MicroGPackages.canonicalProcess(
                "raw.microg.gms",
                "raw.microg.gms",
                "com.google.android.gms",
            ),
        )
        assertEquals(
            "com.google.android.gms:push:worker",
            MicroGPackages.canonicalProcess(
                "raw.microg.gms:push:worker",
                "raw.microg.gms",
                "com.google.android.gms",
            ),
        )
        assertEquals(
            "raw.microg.gms.extra",
            MicroGPackages.canonicalProcess(
                "raw.microg.gms.extra",
                "raw.microg.gms",
                "com.google.android.gms",
            ),
        )
        assertEquals(
            "com.example.other",
            MicroGPackages.canonicalProcess(
                "com.example.other",
                "raw.microg.gms",
                "com.google.android.gms",
            ),
        )
        assertNull(MicroGPackages.canonicalProcess(null, "raw.microg.gms", "com.google.android.gms"))
    }

    @Test
    fun selectorIsUsedOnlyWhenTheOuterIntentNamesNoComponent() {
        assertFalse(ArchiveComponents.useSelector(true, true))
        assertFalse(ArchiveComponents.useSelector(true, false))
        assertTrue(ArchiveComponents.useSelector(false, true))
        assertFalse(ArchiveComponents.useSelector(false, false))
    }

    @Test
    fun actionCandidatesUseTheIndexOnlyWhenAnActionIsPresent() {
        val list = listOf("a", "b", "c")
        val index = mapOf("ACTION" to listOf("b"), "EMPTY" to emptyList())

        assertEquals(list, ArchiveComponents.actionCandidates(list, index, null))
        assertEquals(listOf("b"), ArchiveComponents.actionCandidates(list, index, "ACTION"))
        assertTrue(ArchiveComponents.actionCandidates(list, index, "EMPTY").isEmpty())
        assertTrue(ArchiveComponents.actionCandidates(list, index, "MISSING").isEmpty())
    }

    @Test
    fun resolutionRankingAppliesEveryTieBreakerInOrder() {
        val baseline = resolveRank(0, 0, false, 0, false, "com.example")

        assertTrue(resolveRank(1, -1, false, 0, false, "z") < baseline.copy())
        assertTrue(resolveRank(0, 1, false, 0, false, "z") < baseline.copy())
        assertTrue(resolveRank(0, 0, true, 0, false, "z") < baseline.copy())
        assertTrue(resolveRank(0, 0, false, 1, false, "z") < baseline.copy())
        assertTrue(resolveRank(0, 0, false, 0, true, "z") < baseline.copy())
        assertTrue(resolveRank(0, 0, false, 0, false, "a") < baseline.copy())

        val sorted = listOf(
            resolveRank(0, 0, false, 0, false, "com.b"),
            resolveRank(0, 0, false, 0, true, "com.z"),
            resolveRank(0, 0, false, 1, false, "com.z"),
            resolveRank(0, 0, true, 0, false, "com.z"),
            resolveRank(0, 1, false, 0, false, "com.z"),
            resolveRank(1, -1, false, 0, false, "com.z"),
            resolveRank(0, 0, false, 0, false, "com.a"),
        ).sorted()
        assertEquals(
            listOf(
                resolveRank(1, -1, false, 0, false, "com.z"),
                resolveRank(0, 1, false, 0, false, "com.z"),
                resolveRank(0, 0, true, 0, false, "com.z"),
                resolveRank(0, 0, false, 1, false, "com.z"),
                resolveRank(0, 0, false, 0, true, "com.z"),
                resolveRank(0, 0, false, 0, false, "com.a"),
                resolveRank(0, 0, false, 0, false, "com.b"),
            ),
            sorted,
        )
        assertEquals(0, baseline.compareTo(resolveRank(0, 0, false, 0, false, "com.example")))
    }

    @Test
    fun componentEnabledStateDefaultsToManifestAndOverridesItOtherwise() {
        assertTrue(componentEnabledByState(0, true))
        assertFalse(componentEnabledByState(0, false))
        assertTrue(componentEnabledByState(1, false))
        assertFalse(componentEnabledByState(2, true))
        assertFalse(componentEnabledByState(3, true))
        assertFalse(componentEnabledByState(4, true))
        assertFalse(componentEnabledByState(5, true))
    }

    @Test
    fun permissionMatchingAcceptsAnyPermissionAndStopsAtTheFirstMatch() {
        val permissions = arrayOf("READ", "WRITE", "CAMERA")
        val checked = mutableListOf<String>()

        assertTrue(
            GuestPackageManager.holdsAnyPermission(permissions) {
                checked += it
                it == "WRITE"
            },
        )
        assertEquals(listOf("READ", "WRITE"), checked)
        assertFalse(GuestPackageManager.holdsAnyPermission(permissions) { it == "LOCATION" })
        assertFalse(GuestPackageManager.holdsAnyPermission(emptyArray()) { true })
        assertFalse(GuestPackageManager.holdsAnyPermission(null) { true })
    }
}
