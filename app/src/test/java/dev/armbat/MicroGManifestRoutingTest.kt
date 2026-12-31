package dev.armbat

import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ApplicationInfo
import android.content.pm.PackageInfo
import android.content.pm.PackageItemInfo
import android.content.pm.PackageManager
import android.content.pm.PackageManager.NameNotFoundException
import android.content.pm.PermissionInfo
import android.content.pm.ResolveInfo
import android.content.pm.ServiceInfo
import java.util.function.Supplier
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34])
class MicroGManifestRoutingTest {

    private lateinit var context: Context
    private lateinit var base: PackageManager
    private val archivePackage = "com.example.archive"
    private val serviceName = "com.example.SyncService"

    @Before
    fun setUp() {
        context = RuntimeEnvironment.getApplication()
        base = context.packageManager
    }

    @After
    fun tearDown() {
        MicroGComponents.setEnabled(context, true)
    }

    @Test
    fun implicitServiceMatchesManifestActionAndDefaultCategory() {
        val components = archive(service(serviceName))
        val noDefaultComponents = archive(service(serviceName, defaultCategory = false))

        val withDefault = Intent("com.example.SYNC")
            .addCategory(Intent.CATEGORY_DEFAULT)
        val withoutDefault = Intent("com.example.SYNC")
        val wrongAction = Intent("com.example.OTHER")
            .addCategory(Intent.CATEGORY_DEFAULT)

        assertTrue(components.matches(MicroGPackages.Kind.SERVICE, withDefault, 0))
        assertTrue(
            components.matches(
                MicroGPackages.Kind.SERVICE,
                withDefault,
                PackageManager.MATCH_DEFAULT_ONLY,
            ),
        )
        assertTrue(
            noDefaultComponents.matches(MicroGPackages.Kind.SERVICE, withoutDefault, 0),
        )
        assertFalse(
            noDefaultComponents.matches(
                MicroGPackages.Kind.SERVICE,
                withoutDefault,
                PackageManager.MATCH_DEFAULT_ONLY,
            ),
        )
        assertFalse(components.matches(MicroGPackages.Kind.SERVICE, wrongAction, 0))
    }

    @Test
    fun queryRanksMatchingServicesAndKeepsManifestFilterData() {
        val low = service("com.example.Low", priority = 5)
        val high = service("com.example.High", priority = 10)
        val components = archive(low, high)

        val intent = Intent("com.example.SYNC").addCategory(Intent.CATEGORY_DEFAULT)
        val resolved = components.query(
            components.services,
            intent,
            PackageManager.GET_RESOLVED_FILTER,
        )

        assertEquals(2, resolved.size)
        assertEquals("com.example.High", resolved[0].serviceInfo.name)
        assertEquals(10, resolved[0].filter!!.priority)
        assertTrue(resolved[0].filter!!.hasCategory(Intent.CATEGORY_DEFAULT))
        assertEquals("com.example.Low", resolved[1].serviceInfo.name)
        assertEquals(5, resolved[1].filter!!.priority)
    }

    @Test
    fun selectorParticipatesInMatchingAndOuterIntentIsPreserved() {
        val components = archive(service(serviceName, mimeType = "text/plain"))
        val selector = Intent("com.example.SYNC").addCategory(Intent.CATEGORY_DEFAULT)
        val outer = Intent("com.example.OUTER")
            .setType("text/plain")
            .putExtra("key", "value")
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        outer.setSelector(selector)

        assertEquals(selector, ArchiveComponents.matched(outer))
        assertTrue(components.matches(MicroGPackages.Kind.SERVICE, outer, 0))

        val component = ComponentName(archivePackage, serviceName)
        val resolved = resolvedServiceIntent(outer, component)
        assertEquals(component, resolved.component)
        assertEquals("com.example.OUTER", resolved.action)
        assertEquals("text/plain", resolved.type)
        assertEquals("value", resolved.getStringExtra("key"))
        assertTrue(resolved.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION != 0)
        val resolvedSelector = resolved.selector
        assertNotNull(resolvedSelector)
        assertEquals("com.example.SYNC", resolvedSelector!!.action)
        assertTrue(resolvedSelector.hasCategory(Intent.CATEGORY_DEFAULT))
    }

    @Test
    fun explicitComponentBypassesFilterMatchingButHonorsEnabledState() {
        val disabled = service(serviceName, enabled = false)
        val states = ComponentStates()
        val components = archive(disabled, states = states)
        val explicit = Intent("com.example.UNRELATED").setComponent(
            ComponentName(archivePackage, serviceName),
        )

        assertFalse(components.matches(MicroGPackages.Kind.SERVICE, explicit, 0))
        assertTrue(
            components.matches(
                MicroGPackages.Kind.SERVICE,
                explicit,
                PackageManager.MATCH_DISABLED_COMPONENTS,
            ),
        )

        states.set(
            ComponentName(archivePackage, serviceName),
            PackageManager.COMPONENT_ENABLED_STATE_ENABLED,
        )
        assertTrue(components.matches(MicroGPackages.Kind.SERVICE, explicit, 0))

        states.set(
            ComponentName(archivePackage, serviceName),
            PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
        )
        assertFalse(components.matches(MicroGPackages.Kind.SERVICE, explicit, 0))
    }

    @Test
    fun applicationStateDisablesAndEnablesArchiveComponents() {
        val states = ComponentStates()
        val components = archive(service(serviceName), states = states)
        val explicit = Intent("com.example.UNRELATED").setComponent(
            ComponentName(archivePackage, serviceName),
        )

        states.setApplication(archivePackage, PackageManager.COMPONENT_ENABLED_STATE_DISABLED)
        assertFalse(components.matches(MicroGPackages.Kind.SERVICE, explicit, 0))
        assertTrue(
            components.matches(
                MicroGPackages.Kind.SERVICE,
                explicit,
                PackageManager.MATCH_DISABLED_COMPONENTS,
            ),
        )

        states.setApplication(archivePackage, PackageManager.COMPONENT_ENABLED_STATE_ENABLED)
        assertTrue(components.matches(MicroGPackages.Kind.SERVICE, explicit, 0))
        assertEquals(
            PackageManager.COMPONENT_ENABLED_STATE_ENABLED,
            states.getApplication(archivePackage),
        )
    }

    @Test
    fun archiveApplicationStateAndPermissionGroupsAreVisible() {
        val path = "/tmp/guest-archive.apk"
        val permissionName = "$archivePackage.permission.SYNC"
        val groupName = "$archivePackage.permission-group.SYNC"
        Shadows.shadowOf(base).setPackageArchiveInfo(
            path,
            PackageInfo().apply {
                packageName = archivePackage
                permissions = arrayOf(
                    PermissionInfo().apply {
                        name = permissionName
                        group = groupName
                        packageName = archivePackage
                        protectionLevel = PermissionInfo.PROTECTION_NORMAL
                    },
                )
            },
        )
        val archiveInfo = ApplicationInfo().apply { packageName = archivePackage }
        val manager = guestPackageManager(null, archiveInfo, path)

        assertEquals(
            PackageManager.COMPONENT_ENABLED_STATE_DEFAULT,
            manager.getApplicationEnabledSetting(archivePackage),
        )
        manager.setApplicationEnabledSetting(
            archivePackage,
            PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
            0,
        )
        assertEquals(
            PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
            manager.getApplicationEnabledSetting(archivePackage),
        )
        manager.setApplicationEnabledSetting(
            archivePackage,
            PackageManager.COMPONENT_ENABLED_STATE_ENABLED,
            0,
        )
        assertEquals(
            PackageManager.COMPONENT_ENABLED_STATE_ENABLED,
            manager.getApplicationEnabledSetting(archivePackage),
        )

        val group = manager.getPermissionGroupInfo(groupName, 0)
        assertEquals(groupName, group.name)
        assertEquals(archivePackage, group.packageName)
        assertTrue(
            manager.getAllPermissionGroups(0).any {
                it.name == groupName && it.packageName == archivePackage
            },
        )
        assertTrue(
            manager.queryPermissionsByGroup(groupName, 0).any { it.name == permissionName },
        )
    }

    @Test
    fun platformQueryDerivesDefaultFlagAndClearsFiltersUnlessRequested() {
        val filter = IntentFilter().apply {
            addAction("com.example.HOST")
            addCategory(Intent.CATEGORY_DEFAULT)
        }
        val resolved = ResolveInfo().apply { this.filter = filter }
        val manager = guestPackageManager(null)

        val withoutFilter = manager.platformResults(
            { _, flags ->
                assertTrue(flags and PackageManager.GET_RESOLVED_FILTER != 0)
                listOf(resolved)
            },
            Intent("com.example.HOST"),
            0,
        )
        assertTrue(withoutFilter!!.single().isDefault)
        assertNull(withoutFilter.single().filter)

        val withFilter = manager.platformResults(
            { _, _ -> listOf(ResolveInfo().apply { this.filter = filter }) },
            Intent("com.example.HOST"),
            PackageManager.GET_RESOLVED_FILTER,
        )
        assertTrue(withFilter!!.single().isDefault)
        assertNotNull(withFilter.single().filter)
    }

    @Test
    fun disabledMicroGStillHidesInstalledHostPackage() {
        val packageName = "org.microg.gms"
        val packageInfo = PackageInfo().apply {
            this.packageName = packageName
            versionName = "0.3.19"
            applicationInfo = ApplicationInfo().apply {
                this.packageName = packageName
                sourceDir = "/data/app/org.microg.gms/base.apk"
                enabled = true
            }
        }
        Shadows.shadowOf(base).installPackage(packageInfo)
        MicroGComponents.setEnabled(context, false)

        val holder = MicroGPackages.create(context, base, context.packageName)
        assertNotNull(holder)
        assertTrue(holder!!.ownsPackage(packageName))
        assertTrue(holder.packageNames.isEmpty())

        val manager = guestPackageManager(holder)
        assertTrue(manager.isAbsentPackage(packageName))
        assertFalse(
            manager.getInstalledPackages(0).any { it.packageName == packageName },
        )
        assertThrows(NameNotFoundException::class.java) {
            manager.getPackageInfo(packageName, 0)
        }
    }

    @Test
    fun hiddenAndAbsentPackageIconsDoNotFallBackToHostReflection() {
        val packageName = "org.microg.gms"
        val hostIcon = android.graphics.drawable.ColorDrawable(android.graphics.Color.RED)
        val shadow = Shadows.shadowOf(base)
        shadow.installPackage(
            PackageInfo().apply {
                this.packageName = packageName
                applicationInfo = ApplicationInfo().apply {
                    this.packageName = packageName
                    sourceDir = "/data/app/org.microg.gms/base.apk"
                }
            },
        )
        shadow.addDrawableResolution(packageName, 0x7f010001, hostIcon)
        MicroGComponents.setEnabled(context, false)
        val disabled = guestPackageManager(
            MicroGPackages.create(context, base, context.packageName),
        )
        val hiddenItem = PackageItemInfo().apply {
            this.packageName = packageName
            icon = 0x7f010001
        }
        val hiddenIcon = disabled.loadItemIcon(
            hiddenItem,
            ApplicationInfo().apply { this.packageName = packageName },
        )
        org.junit.Assert.assertNotSame(hostIcon, hiddenIcon)
        assertDefaultActivityIcon(hiddenIcon)

        val absentPackage = "com.google.android.gms"
        val absentHostIcon =
            android.graphics.drawable.ColorDrawable(android.graphics.Color.BLUE)
        shadow.addDrawableResolution(absentPackage, 0x7f010002, absentHostIcon)
        val absent = guestPackageManager(null)
        val absentItem = PackageItemInfo().apply {
            this.packageName = absentPackage
            icon = 0x7f010002
        }
        val absentIcon = absent.loadItemIcon(
            absentItem,
            ApplicationInfo().apply { this.packageName = absentPackage },
        )
        org.junit.Assert.assertNotSame(absentHostIcon, absentIcon)
        assertDefaultActivityIcon(absentIcon)
    }

    @Test
    fun archiveIconFallbackReturnsDefaultWhenArchiveResourcesAreMissing() {
        val archiveInfo = ApplicationInfo().apply { packageName = archivePackage }
        val hostIcon = android.graphics.drawable.ColorDrawable(android.graphics.Color.RED)
        Shadows.shadowOf(base).addDrawableResolution(archivePackage, 0x7f010001, hostIcon)
        val manager = guestPackageManager(null, archiveInfo)
        val archiveItem = PackageItemInfo().apply {
            this.packageName = archivePackage
            icon = 0x7f010001
        }

        val icon = manager.loadItemIcon(archiveItem, archiveInfo)
        org.junit.Assert.assertNotSame(hostIcon, icon)
        assertDefaultActivityIcon(icon)
    }

    @Test
    fun holdsAnyPermissionUsesAnySemanticsOfAosp() {
        assertFalse(GuestPackageManager.holdsAnyPermission(null) { true })
        assertFalse(GuestPackageManager.holdsAnyPermission(emptyArray()) { true })
        assertTrue(
            GuestPackageManager.holdsAnyPermission(arrayOf("a", "b")) { it == "b" },
        )
        assertFalse(
            GuestPackageManager.holdsAnyPermission(arrayOf("a", "b")) { it == "c" },
        )
    }

    private data class ServiceSpec(
        val info: ServiceInfo,
        val filters: List<ApkManifest.Filter>,
    )

    private fun archive(
        vararg services: ServiceSpec,
        states: ComponentStates = ComponentStates(),
    ): ArchiveComponents {
        val info = PackageInfo().apply {
            packageName = archivePackage
            this.services = services.map { it.info }.toTypedArray()
        }
        val filters = services.associate { spec ->
            spec.info.name to spec.filters.map { it.toDeclaredFilter() }
        }
        return ArchiveComponents(
            base = base,
            path = null,
            resources = null,
            packageName = archivePackage,
            application = {
                ApplicationInfo().apply { packageName = archivePackage }
            },
            states = states,
            archivedInfo = info,
            archivedFilters = mapOf(ApkManifest.Kind.SERVICE to filters),
        )
    }

    private fun service(
        name: String,
        enabled: Boolean = true,
        priority: Int = 0,
        defaultCategory: Boolean = true,
        mimeType: String? = null,
    ): ServiceSpec = ServiceSpec(
        ServiceInfo().apply {
            packageName = archivePackage
            this.name = name
            this.enabled = enabled
            applicationInfo = ApplicationInfo().apply {
                packageName = archivePackage
            }
        },
        listOf(filter("com.example.SYNC", priority, defaultCategory, mimeType)),
    )

    private fun filter(
        action: String,
        priority: Int = 0,
        defaultCategory: Boolean = true,
        mimeType: String? = null,
    ): ApkManifest.Filter = ApkManifest.Filter(priority).apply {
        actions += action
        if (defaultCategory) {
            categories += Intent.CATEGORY_DEFAULT
        }
        if (mimeType != null) {
            data += mapOf("mimeType" to mimeType)
        }
    }

    private fun assertDefaultActivityIcon(drawable: android.graphics.drawable.Drawable) {
        val defaultIcon = base.getDefaultActivityIcon()
        assertEquals(defaultIcon.javaClass, drawable.javaClass)
        assertEquals(defaultIcon.intrinsicWidth, drawable.intrinsicWidth)
        assertEquals(defaultIcon.intrinsicHeight, drawable.intrinsicHeight)
    }

    private fun guestPackageManager(
        microG: MicroGPackages?,
        archiveInfo: ApplicationInfo? = null,
        archivePath: String? = null,
    ): GuestPackageManager = GuestPackageManager(
        base,
        archiveInfo,
        archivePath,
        null,
        "",
        Supplier { context.filesDir.absolutePath },
        context.packageName,
        microG,
    )
}
