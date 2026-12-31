package dev.armbat

import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.pm.ActivityInfo
import android.content.pm.ApplicationInfo
import android.content.pm.PackageInfo
import android.content.pm.PackageManager
import android.content.pm.PermissionInfo
import android.content.pm.ProviderInfo
import android.content.pm.ResolveInfo
import android.content.pm.ServiceInfo
import android.content.pm.Signature
import android.content.pm.SigningInfo
import android.content.res.Resources
import android.os.Build
import android.util.Base64
import java.io.ByteArrayInputStream
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate

/** The downloaded microG packages, presented as if installed; parsing stays on the host PackageManager and APKs. */
class MicroGPackages private constructor(
    private val hostPackage: String,
    private val base: PackageManager,
    private val hostIdentity: ApplicationInfo,
    private val archives: Map<String, Archive>,
    private val hostPackages: Set<String>,
    private val states: ComponentStates,
) {
    /** The component kind a query asks the manifest for. */
    enum class Kind { ACTIVITY, RECEIVER, SERVICE, PROVIDER }

    private class Archive(
        private val base: PackageManager,
        val packageName: String,
        val apkPath: String,
        val resources: Resources?,
        private val hostIdentity: ApplicationInfo,
        private val states: ComponentStates,
    ) {
        val application: (Int) -> ApplicationInfo = { flags ->
            val archived = runCatching {
                base.getPackageArchiveInfo(apkPath, PackageManager.GET_META_DATA)?.applicationInfo
            }.getOrNull()
            val rawPackage = archived?.packageName ?: packageName
            GuestApplicationInfo.present(
                archived,
                hostIdentity,
                apkPath,
                null,
                hostIdentity.dataDir,
                (flags and PackageManager.GET_META_DATA) != 0,
            ).also {
                it.packageName = packageName
                it.processName = canonicalProcess(it.processName, rawPackage, packageName)
            }
        }
        val components: ArchiveComponents by lazy {
            ArchiveComponents(base, apkPath, resources, packageName, application, states)
        }
        val signatures: Array<Signature> get() = officialSignatures().clone()
        val signingInfo: SigningInfo? get() = officialSigningInfo
        private val requested: Set<String> by lazy {
            @Suppress("DEPRECATION")
            runCatching {
                base.getPackageArchiveInfo(apkPath, PackageManager.GET_PERMISSIONS)
                    ?.requestedPermissions?.toSet()
            }.getOrNull().orEmpty()
        }
        private val declared: Map<String, PermissionInfo> by lazy {
            @Suppress("DEPRECATION")
            val parsed = runCatching {
                base.getPackageArchiveInfo(apkPath, PackageManager.GET_PERMISSIONS)
            }.getOrNull()
            parsed?.permissions.orEmpty().associate { permission ->
                val copy = PermissionInfo(permission)
                copy.packageName = packageName
                permission.name to copy
            }
        }

        fun requests(permission: String): Boolean = permission in requested
        fun permission(name: String): PermissionInfo? = declared[name]
        fun permissions(): Collection<PermissionInfo> = declared.values

        fun providerInfos(): Array<ProviderInfo>? {
            val parsed = runCatching {
                base.getPackageArchiveInfo(apkPath, PackageManager.GET_PROVIDERS)
                    ?.providers
            }.getOrNull() ?: return null
            return parsed.map { provider ->
                val rawPackage = provider.packageName
                ProviderInfo(provider).also {
                    it.packageName = packageName
                    it.processName = canonicalProcess(it.processName, rawPackage, packageName)
                }
            }.toTypedArray()
        }
    }

    val packageNames: Set<String> get() = archives.keys

    fun has(packageName: String?): Boolean = packageName != null && archives.containsKey(packageName)

    fun ownsPackage(packageName: String?): Boolean =
        packageName != null && (archives.containsKey(packageName) || packageName in hostPackages)

    fun apkPath(packageName: String): String = requireArchive(packageName).apkPath

    fun resources(packageName: String): Resources? = requireArchive(packageName).resources

    fun signatures(packageName: String): Array<Signature>? = requireArchive(packageName).signatures

    fun requestsPermission(packageName: String, permission: String): Boolean =
        requireArchive(packageName).requests(permission)

    fun componentState(component: ComponentName): Int = states.get(component)

    fun setComponentState(component: ComponentName, state: Int) {
        states.set(component, state)
    }

    fun applicationState(packageName: String): Int = states.getApplication(packageName)

    fun setApplicationState(packageName: String, state: Int) {
        states.setApplication(packageName, state)
    }

    fun applicationInfo(packageName: String, flags: Int): ApplicationInfo =
        requireArchive(packageName).application(flags)

    @Suppress("DEPRECATION")
    fun packageInfo(packageName: String, flags: Int): PackageInfo {
        val archive = requireArchive(packageName)
        val archived = runCatching {
            base.getPackageArchiveInfo(archive.apkPath, flags)
        }.getOrNull()
        val info = archived ?: PackageInfo()
        val rawPackage = info.packageName
        info.packageName = packageName
        val application = applicationInfo(packageName, flags)
        info.applicationInfo = application
        for (components in listOf(info.activities, info.receivers, info.services, info.providers)) {
            components?.forEach {
                it.packageName = packageName
                it.processName = canonicalProcess(it.processName, rawPackage, packageName)
                it.applicationInfo = application
            }
        }
        info.permissions?.forEach { it.packageName = packageName }
        if ((flags and PackageManager.GET_SIGNATURES) != 0) {
            info.signatures = archive.signatures
        }
        if ((flags and PackageManager.GET_SIGNING_CERTIFICATES) != 0) {
            info.signingInfo = archive.signingInfo
        } else {
            info.signingInfo = null
        }
        info.requestedPermissions?.let { permissions ->
            info.requestedPermissionsFlags = IntArray(permissions.size) {
                PackageInfo.REQUESTED_PERMISSION_GRANTED
            }
        }
        return info
    }

    fun rawProviders(packageName: String): Array<ProviderInfo>? =
        requireArchive(packageName).providerInfos()

    fun label(packageName: String): CharSequence {
        val info = applicationInfo(packageName, 0)
        info.nonLocalizedLabel?.let { return it }
        val resources = resources(packageName)
        if (resources != null && info.labelRes != 0) {
            runCatching { resources.getText(info.labelRes) }.getOrNull()?.let { return it }
        }
        return packageName
    }

    fun declaredPermission(name: String): PermissionInfo? {
        for (archive in archives.values) {
            archive.permission(name)?.let { return it }
        }
        return null
    }

    fun declaredPermissions(): List<PermissionInfo> =
        archives.values.flatMap { it.permissions() }

    fun findActivity(component: ComponentName?, flags: Int): ActivityInfo? =
        archiveOf(component)?.let { archive ->
            archive.components.find(archive.components.activities, component, flags)
        }

    fun findService(component: ComponentName?, flags: Int): ServiceInfo? =
        archiveOf(component)?.let { archive ->
            archive.components.find(archive.components.services, component, flags)
        }

    fun findProvider(component: ComponentName?, flags: Int): ProviderInfo? =
        archiveOf(component)?.let { archive ->
            archive.components.find(archive.components.providers, component, flags)
        }

    fun findReceiver(component: ComponentName?, flags: Int): ActivityInfo? =
        archiveOf(component)?.let { archive ->
            archive.components.find(archive.components.receivers, component, flags)
        }

    fun queryActivities(intent: Intent, flags: Int): List<ResolveInfo> =
        archivesForIntent(intent)
            .flatMap { it.components.query(it.components.activities, intent, flags) }
            .sortedWith(ArchiveComponents.ORDER)

    fun queryServices(intent: Intent, flags: Int): List<ResolveInfo> =
        archivesForIntent(intent)
            .flatMap { it.components.query(it.components.services, intent, flags) }
            .sortedWith(ArchiveComponents.ORDER)

    fun queryReceivers(intent: Intent, flags: Int): List<ResolveInfo> =
        archivesForIntent(intent)
            .flatMap { it.components.query(it.components.receivers, intent, flags) }
            .sortedWith(ArchiveComponents.ORDER)

    fun queryProviders(intent: Intent, flags: Int): List<ResolveInfo> =
        archivesForIntent(intent)
            .flatMap { it.components.query(it.components.providers, intent, flags) }
            .sortedWith(ArchiveComponents.ORDER)

    fun queryContentProviders(processName: String?, flags: Int): List<ProviderInfo> =
        archives.values
            .flatMap { it.components.providers(processName, flags) }
            .sortedWith(ArchiveComponents.INIT_ORDER)

    fun provider(authority: String?, flags: Int): ProviderInfo? {
        if (authority == null) return null
        for (archive in archives.values) {
            archive.components.provider(authority, flags)?.let { return it }
        }
        return null
    }

    fun authorityOwner(authority: String): String? {
        for (archive in archives.values) {
            if (archive.components.provider(authority, 0) != null) return archive.packageName
        }
        return null
    }

    fun ownsExplicit(intent: Intent): Boolean {
        val matched = ArchiveComponents.matched(intent)
        return explicitTarget(
            matched.component?.packageName,
            matched.`package`,
        ) { has(it) } == true
    }

    fun targets(intent: Intent, kind: Kind, flags: Int): Boolean {
        val matched = ArchiveComponents.matched(intent)
        if (explicitTarget(matched.component?.packageName, matched.`package`) { has(it) } == false) {
            return false
        }
        return archivesForIntent(intent).any { it.components.matches(kind, intent, flags) }
    }

    /** The best matching microG service as an explicit component intent, or null. */
    fun resolveService(intent: Intent, flags: Int): Intent? {
        val matched = ArchiveComponents.matched(intent)
        val component = matched.component
        if (component != null) {
            val archive = archives[component.packageName] ?: return null
            val info = archive.components.find(archive.components.services, component, flags)
                ?: return null
            return resolvedServiceIntent(intent, ComponentName(info.packageName, info.name))
        }
        val targets = if (matched.`package` != null) {
            listOfNotNull(archives[matched.`package`])
        } else {
            archives.values.toList()
        }
        val service = targets
            .flatMap { it.components.query(it.components.services, intent, flags) }
            .sortedWith(ArchiveComponents.ORDER)
            .firstOrNull()
            ?.serviceInfo
            ?: return null
        return resolvedServiceIntent(intent, ComponentName(service.packageName, service.name))
    }

    private fun archivesForIntent(intent: Intent): List<Archive> {
        val matched = ArchiveComponents.matched(intent)
        val componentPackage = matched.component?.packageName
        if (componentPackage != null) {
            return listOfNotNull(archives[componentPackage])
        }
        val targetPackage = matched.`package`
        if (targetPackage != null) {
            return listOfNotNull(archives[targetPackage])
        }
        return archives.values.toList()
    }

    private fun archiveOf(component: ComponentName?): Archive? =
        component?.let { archives[it.packageName] }

    private fun requireArchive(packageName: String): Archive =
        archives[packageName] ?: error("No microG archive for $packageName")

    companion object {
        internal fun canonicalProcess(
            processName: String?,
            archivePackage: String,
            packageName: String,
        ): String? {
            if (processName == null) return null
            if (processName == archivePackage) return packageName
            if (processName.startsWith("$archivePackage:")) {
                return packageName + processName.removePrefix(archivePackage)
            }
            return processName
        }

        /** True/false for an explicit component or package; null for an implicit intent. */
        internal fun explicitTarget(
            componentPackage: String?,
            targetPackage: String?,
            has: (String?) -> Boolean,
        ): Boolean? {
            val explicit = componentPackage ?: targetPackage ?: return null
            return has(explicit)
        }

        fun create(context: Context, base: PackageManager, hostPackage: String): MicroGPackages? {
            val hostPackages = MicroGComponents.hostPackages(context)
            val installed = MicroGComponents.active(context)
            if (installed == null && hostPackages.isEmpty()) return null
            val hostIdentity = runCatching {
                base.getApplicationInfo(hostPackage, 0)
            }.getOrNull() ?: return null
            val map = LinkedHashMap<String, Archive>()
            val states = ComponentStates()
            if (installed == null) {
                return MicroGPackages(
                    hostPackage,
                    base,
                    hostIdentity,
                    map,
                    hostPackages,
                    states,
                )
            }
            for ((asset, file) in listOf(
                MicroGComponents.GMS to installed.gms,
                MicroGComponents.VENDING to installed.vending,
            )) {
                if (file == null) continue
                val validSize = if (installed.source == MicroGComponents.Source.PRIVATE) {
                    file.length() == asset.size
                } else {
                    file.length() > 0
                }
                if (!file.isFile || !validSize) return null
                val resources = ApkResources.of(context, file.absolutePath, null)
                map[asset.packageName] = Archive(
                    base,
                    asset.packageName,
                    file.absolutePath,
                    resources,
                    hostIdentity,
                    states,
                )
            }
            return MicroGPackages(
                hostPackage,
                base,
                hostIdentity,
                map,
                hostPackages,
                states,
            )
        }

        private val officialCertificate: X509Certificate by lazy {
            val bytes = Base64.decode(GOOGLE_CERTIFICATE, Base64.DEFAULT)
            val factory = CertificateFactory.getInstance("X.509")
            factory.generateCertificate(ByteArrayInputStream(bytes)) as X509Certificate
        }

        private val officialSignature: Signature by lazy { Signature(officialCertificate.encoded) }

        private fun officialSignatures(): Array<Signature> = arrayOf(officialSignature)

        // microG relies on signature spoofing: guests verify Google's certificate for GMS and Store.
        private val officialSigningInfo: SigningInfo? by lazy { buildOfficialSigningInfo() }

        private fun buildOfficialSigningInfo(): SigningInfo? {
            return runCatching {
                if (Build.VERSION.SDK_INT >= 36) {
                    val signature = officialSignature
                    SigningInfo(
                        SigningInfo.VERSION_SIGNING_BLOCK_V2,
                        listOf(signature),
                        listOf(officialCertificate.publicKey),
                        listOf(signature),
                    )
                } else {
                    val detailsClass = Class.forName("android.content.pm.SigningDetails")
                    val arrayType = Array<Signature>::class.java
                    val details = detailsClass
                        .getConstructor(arrayType, Int::class.javaPrimitiveType)
                        .newInstance(arrayOf(officialSignature), 2)
                    SigningInfo::class.java.getConstructor(detailsClass).newInstance(details)
                }
            }.getOrNull()
        }

        private const val GOOGLE_CERTIFICATE =
            "MIIEQzCCAyugAwIBAgIJAMLgh0ZkSjCNMA0GCSqGSIb3DQEBBAUAMHQxCzAJBgNVBAYTAlVTMRMwEQYDVQQIEwpD" +
                "YWxpZm9ybmlhMRYwFAYDVQQHEw1Nb3VudGFpbiBWaWV3MRQwEgYDVQQKEwtHb29nbGUgSW5jLjEQMA4GA1UECxMH" +
                "QW5kcm9pZDEQMA4GA1UEAxMHQW5kcm9pZDAeFw0wODA4MjEyMzEzMzRaFw0zNjAxMDcyMzEzMzRaMHQxCzAJBgNV" +
                "BAYTAlVTMRMwEQYDVQQIEwpDYWxpZm9ybmlhMRYwFAYDVQQHEw1Nb3VudGFpbiBWaWV3MRQwEgYDVQQKEwtHb29n" +
                "bGUgSW5jLjEQMA4GA1UECxMHQW5kcm9pZDEQMA4GA1UEAxMHQW5kcm9pZDCCASAwDQYJKoZIhvcNAQEBBQADggEN" +
                "ADCCAQgCggEBAKtWLgDYO6IIrgqWbxJOKdoR8qtW0I9Y4sypEwPpt1TTcvZApxsdyxMJZ2JORland2qSGT2y5b+3" +
                "JKkedxiLDmpHpDsz2WCbdxgxRczfey5YZnTJ4VZbH0xqWVW/8lGmPav5xVwnIiJS6HXk+BVKZF+JcWjAsb/GEuq/" +
                "eFdpuzSqeYTcfi6idkyugwfYwXFU1+5fZKUaRKYCwkkFQVfcAs1fXA5V+++FGfvjJ/CxURaSxaBvGdGDhfXE28LW" +
                "uT9ozCl5xw4Yq5OGazvV24mZVSoOO0yZ31j7kYvtwYK6NeADwbSxDdJEqO4k//0zOHKrUiGYXtqw/A0LFFtqoZKF" +
                "jnkCAQOjgdkwgdYwHQYDVR0OBBYEFMd9jMIhF1Ylmn/Tgt9r45jk14alMIGmBgNVHSMEgZ4wgZuAFMd9jMIhF1Yl" +
                "mn/Tgt9r45jk14aloXikdjB0MQswCQYDVQQGEwJVUzETMBEGA1UECBMKQ2FsaWZvcm5pYTEWMBQGA1UEBxMNTW91" +
                "bnRhaW4gVmlldzEUMBIGA1UEChMLR29vZ2xlIEluYy4xEDAOBgNVBAsTB0FuZHJvaWQxEDAOBgNVBAMTB0FuZHJv" +
                "aWSCCQDC4IdGZEowjTAMBgNVHRMEBTADAQH/MA0GCSqGSIb3DQEBBAUAA4IBAQBt0lLO74UwLDYKqs6Tm8/yzKkE" +
                "u116FmH4rkaymUIE0P9KaMftGlMexFlaYjzmB2OxZyl6euNXEsQH8gjwyxCUKRJNexBiGcCEyj6z+a1fuHHvkiaa" +
                "i+KL8W1EyNmgjmyy8AW7P+LLlkR+ho5zEHatRbM/YAnqGcFh5iZBqpknHf1SKMXFh4dd239FJ1jWYfbMDMy3NS5C" +
                "TMQ2XFI1MvcyUTdZPErjQfTbQe3aDQsQcafEQPD+nqActifKZ0Np0IS9L9kR/wbNvyz6ENwPiTrjV2KRkEjH78ZM" +
                "cUQXg0L3BYHJ3lc69Vs5Ddf9uUGGMYldX3WfMBEmh/9iFBDAaTCK"
    }
}
