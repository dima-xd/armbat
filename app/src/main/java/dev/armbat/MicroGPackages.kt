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
) {

    private class Archive(
        private val base: PackageManager,
        val packageName: String,
        val apkPath: String,
        val resources: Resources?,
        private val hostIdentity: ApplicationInfo,
    ) {
        val application: (Int) -> ApplicationInfo = { flags ->
            val archived = runCatching {
                base.getPackageArchiveInfo(apkPath, PackageManager.GET_META_DATA)?.applicationInfo
            }.getOrNull()
            GuestApplicationInfo.present(
                archived,
                hostIdentity,
                apkPath,
                null,
                hostIdentity.dataDir,
                (flags and PackageManager.GET_META_DATA) != 0,
            )
        }
        val components: ArchiveComponents by lazy {
            ArchiveComponents(base, apkPath, resources, packageName, application)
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
            parsed?.permissions.orEmpty().associateBy { it.name }
        }

        fun requests(permission: String): Boolean = permission in requested
        fun permission(name: String): PermissionInfo? = declared[name]

        fun providerInfos(): Array<ProviderInfo>? {
            return runCatching {
                base.getPackageArchiveInfo(apkPath, PackageManager.GET_PROVIDERS)
                    ?.providers
            }.getOrNull()
        }
    }

    val packageNames: Set<String> get() = archives.keys

    fun has(packageName: String?): Boolean = packageName != null && archives.containsKey(packageName)

    fun apkPath(packageName: String): String = requireArchive(packageName).apkPath

    fun resources(packageName: String): Resources? = requireArchive(packageName).resources

    fun signatures(packageName: String): Array<Signature>? = requireArchive(packageName).signatures

    fun requestsPermission(packageName: String, permission: String): Boolean =
        requireArchive(packageName).requests(permission)

    fun applicationInfo(packageName: String, flags: Int): ApplicationInfo =
        requireArchive(packageName).application(flags)

    @Suppress("DEPRECATION")
    fun packageInfo(packageName: String, flags: Int): PackageInfo {
        val archive = requireArchive(packageName)
        val archived = runCatching {
            base.getPackageArchiveInfo(archive.apkPath, flags)
        }.getOrNull()
        val info = archived ?: PackageInfo()
        info.packageName = packageName
        val application = applicationInfo(packageName, flags)
        info.applicationInfo = application
        for (components in listOf(info.activities, info.receivers, info.services, info.providers)) {
            components?.forEach { it.applicationInfo = application }
        }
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
        archivesForIntent(intent).flatMap { it.components.query(it.components.activities, intent, flags) }

    fun queryServices(intent: Intent, flags: Int): List<ResolveInfo> =
        archivesForIntent(intent).flatMap { it.components.query(it.components.services, intent, flags) }

    fun queryReceivers(intent: Intent, flags: Int): List<ResolveInfo> =
        archivesForIntent(intent).flatMap { it.components.query(it.components.receivers, intent, flags) }

    fun queryProviders(intent: Intent, flags: Int): List<ResolveInfo> =
        archivesForIntent(intent).flatMap { it.components.query(it.components.providers, intent, flags) }

    fun queryContentProviders(processName: String?, flags: Int): List<ProviderInfo> =
        archives.values.flatMap { it.components.providers(processName, flags) }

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

    fun targets(intent: Intent): Boolean {
        val componentPackage = intent.component?.packageName
        if (has(componentPackage)) return true
        if (has(intent.`package`)) return true
        val action = intent.action ?: return false
        // A prefix does not claim an action when its archive package is absent.
        return has(actionPackage(action))
    }

    /** The explicit component bindService/startService should use, or null. */
    fun resolveService(packageName: String, intent: Intent, flags: Int): Intent? {
        val archive = archives[packageName] ?: return null
        val component = intent.component
        if (component != null) {
            if (component.packageName != packageName) return null
            return Intent(intent)
        }
        if (intent.`package` != null && intent.`package` != packageName) return null
        val found = archive.components.query(archive.components.services, intent, flags)
        val service = found.firstOrNull()?.serviceInfo ?: return null
        return Intent(intent).setComponent(ComponentName(packageName, service.name))
    }

    private fun archivesForIntent(intent: Intent): List<Archive> {
        val componentPackage = intent.component?.packageName
        if (componentPackage != null) {
            return listOfNotNull(archives[componentPackage])
        }
        val targetPackage = intent.`package`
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
        internal fun actionPackage(action: String): String? = when {
            action.startsWith("com.google.android.gms.") ||
                action.startsWith("com.google.android.gsf.") -> MicroGComponents.GMS.packageName
            action.startsWith("com.android.vending.") -> MicroGComponents.VENDING.packageName
            else -> null
        }

        fun create(context: Context, base: PackageManager, hostPackage: String): MicroGPackages? {
            val installed = MicroGComponents.active(context) ?: return null
            val hostIdentity = runCatching {
                base.getApplicationInfo(hostPackage, 0)
            }.getOrNull() ?: return null
            val map = LinkedHashMap<String, Archive>()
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
                )
            }
            return MicroGPackages(hostPackage, base, hostIdentity, map)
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
