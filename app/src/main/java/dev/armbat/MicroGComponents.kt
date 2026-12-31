package dev.armbat

import android.content.Context
import android.content.SharedPreferences
import android.content.pm.PackageInfo
import android.content.pm.PackageManager
import android.os.Build
import androidx.work.BackoffPolicy
import androidx.work.Constraints
import androidx.work.Data
import androidx.work.ExistingWorkPolicy
import androidx.work.NetworkType
import androidx.work.OneTimeWorkRequestBuilder
import androidx.work.WorkInfo
import androidx.work.WorkManager
import java.io.File
import java.io.IOException
import java.util.UUID
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import org.json.JSONObject

/** Pinned optional microG downloads and their private storage. */
object MicroGComponents {

    const val VERSION = "v0.3.19.252432"
    const val RELEASE_URL = "https://github.com/microg/GmsCore/releases/tag/$VERSION"
    const val DOWNLOAD_BASE =
        "https://github.com/microg/GmsCore/releases/download/$VERSION/"
    const val LICENSE_NAME = "Apache License 2.0"
    const val LICENSE_URL = "https://www.apache.org/licenses/LICENSE-2.0"

    private const val PREFS = "microg.download"
    private const val PREFS_ENABLED = "microg.enabled"
    private const val KEY_ENABLED = "enabled"
    private const val KEY_VERSION = "version"
    private const val KEY_STATUS = "status"
    private const val KEY_PROGRESS = "progress"
    private const val KEY_ERROR = "error"
    internal const val KEY_GENERATION = "generation"
    internal const val WORK_NAME = "microg-download"
    private const val STATUS_RUNNING = "running"
    private const val STATUS_READY = "ready"
    private const val STATUS_FAILED = "failed"

    private val stateLock = Any()
    private var lastWorkCheckAt = 0L

    data class Asset(
        val key: String,
        val packageName: String,
        val assetName: String,
        val size: Long,
        val sha256: String,
    ) {
        val url: String get() = DOWNLOAD_BASE + assetName
    }

    val GMS = Asset(
        key = "gms",
        packageName = "com.google.android.gms",
        assetName = "com.google.android.gms-252432038.apk",
        size = 108_649_515L,
        sha256 = "9538d04e2a9dec0d4bc6bf1fdc6f10fa1d538633b5c2bef828f4225ab3fe2390",
    )

    val VENDING = Asset(
        key = "vending",
        packageName = "com.android.vending",
        assetName = "com.android.vending-85222538.apk",
        size = 4_219_114L,
        sha256 = "8d4cd000ea32321e6a26f5aa81781d38f9a245420a46061122564b7d284fc82e",
    )

    val assets: List<Asset> = listOf(GMS, VENDING)
    val totalBytes: Long = assets.sumOf { it.size }

    enum class Source { PRIVATE, DEVICE }

    data class Installed(
        val version: String,
        val gms: File,
        val vending: File?,
        val installedAt: Long,
        val source: Source = Source.PRIVATE,
        val gmsVersion: String = version,
        val vendingVersion: String? = null,
        val hostPackages: Set<String> = setOf(GMS.packageName, VENDING.packageName),
    ) {
        val bytes: Long get() = gms.length() + (vending?.length() ?: 0L)
        val recommended: Boolean get() = matchesRecommended(version)
    }

    data class Progress(
        val asset: Asset,
        val assetIndex: Int,
        val assetDone: Long,
        val overallDone: Long,
        val overallTotal: Long,
    ) {
        val percent: Int
            get() = ((overallDone * 100L) / overallTotal).toInt().coerceIn(0, 100)
    }

    sealed interface DownloadState {
        data object Idle : DownloadState
        data class Running(val percent: Int) : DownloadState
        data class Failed(val message: String) : DownloadState
        data class Ready(val installed: Installed) : DownloadState
    }

    /** Root for all microG versions and temporary files. */
    fun root(context: Context): File = File(context.filesDir, "microg")

    private fun versionDir(context: Context): File = File(root(context), VERSION)

    private fun storedFile(context: Context, asset: Asset): File =
        File(versionDir(context), if (asset === GMS) "gms.apk" else "vending.apk")

    /** Whether guests may see and use microG. */
    fun isEnabled(context: Context): Boolean =
        context.getSharedPreferences(PREFS_ENABLED, Context.MODE_PRIVATE)
            .getBoolean(KEY_ENABLED, true)

    fun setEnabled(context: Context, enabled: Boolean) {
        context.getSharedPreferences(PREFS_ENABLED, Context.MODE_PRIVATE)
            .edit().putBoolean(KEY_ENABLED, enabled).apply()
    }

    /** Best available microG: private download, then the package installed on Android. */
    fun installed(context: Context): Installed? =
        privateActive(context) ?: fromDevice(context)

    /** Host package names of microG on this device, even while disabled. */
    internal fun hostPackages(context: Context): Set<String> {
        val installed = installed(context) ?: return emptySet()
        if (installed.source == Source.DEVICE) return installed.hostPackages
        val packages = installed.hostPackages.toMutableSet()
        fromDevice(context)?.hostPackages?.let { packages.addAll(it) }
        return packages
    }

    /** Installed microG when the user has not switched it off. */
    fun active(context: Context): Installed? =
        if (isEnabled(context)) installed(context) else null

    /** Only the complete verified private download, or null when absent or tampered. */
    private fun privateActive(context: Context): Installed? {
        val dir = versionDir(context)
        val metadataFile = File(dir, "metadata.json")
        if (!metadataFile.isFile) return null
        return try {
            val metadata = JSONObject(metadataFile.readText())
            if (metadata.optString("version") != VERSION) return null
            val files = metadata.optJSONObject("files") ?: return null
            for (asset in assets) {
                val entry = files.optJSONObject(asset.key) ?: return null
                if (entry.optLong("size") != asset.size) return null
                if (!asset.sha256.equals(entry.optString("sha256"), ignoreCase = true)) return null
                val file = storedFile(context, asset)
                if (!file.isFile || file.length() != asset.size) return null
            }
            Installed(
                version = VERSION,
                gms = storedFile(context, GMS),
                vending = storedFile(context, VENDING),
                installedAt = metadata.optLong("installedAt"),
                source = Source.PRIVATE,
            )
        } catch (_: RuntimeException) {
            null
        }
    }

    fun matchesRecommended(version: String): Boolean =
        normalizeVersion(version) == normalizeVersion(VERSION)

    private fun normalizeVersion(version: String): String =
        version.trim().removePrefix("v").removePrefix("V")

    private fun fromDevice(context: Context): Installed? {
        val manager = context.packageManager
        val flags = PackageManager.GET_ACTIVITIES or PackageManager.GET_SERVICES or
            PackageManager.GET_RECEIVERS or PackageManager.GET_PROVIDERS
        val candidates = listOf(
            "org.microg.gms",
            "app.revanced.android.gms",
            "com.microg.gms",
            "app.microg.gms",
            GMS.packageName,
        )
        val gmsPackage = candidates.firstNotNullOfOrNull { name ->
            runCatching { manager.getPackageInfo(name, flags) }.getOrNull()
                ?.takeIf { isMicroGPackage(it, name) }
        } ?: return null
        val gmsPath = gmsPackage.applicationInfo?.sourceDir ?: return null
        val vendingInfo = runCatching {
            manager.getPackageInfo(VENDING.packageName, flags)
        }.getOrNull()?.takeIf(::isFakeStorePackage)
        val vendingPath = vendingInfo?.applicationInfo?.sourceDir
        val gmsVersion = versionOf(gmsPackage)
        return Installed(
            version = gmsVersion,
            gms = File(gmsPath),
            vending = vendingPath?.let(::File),
            installedAt = gmsPackage.lastUpdateTime,
            source = Source.DEVICE,
            gmsVersion = gmsVersion,
            vendingVersion = vendingInfo?.let(::versionOf),
            hostPackages = setOfNotNull(
                gmsPackage.packageName,
                vendingInfo?.packageName,
            ),
        )
    }

    private fun PackageInfo.componentNames(): List<String> = buildList {
        activities?.forEach { add(it.name.orEmpty()) }
        services?.forEach { add(it.name.orEmpty()) }
        receivers?.forEach { add(it.name.orEmpty()) }
        providers?.forEach { add(it.name.orEmpty()) }
    }

    private fun PackageInfo.hasMicroGMarker(): Boolean {
        val appClass = applicationInfo?.className.orEmpty()
        return appClass.startsWith("org.microg.") ||
            componentNames().any { it.startsWith("org.microg.") } ||
            providers?.any { it.authority?.contains("microg", ignoreCase = true) == true } == true
    }

    private fun PackageInfo.isMicroGVersion(): Boolean =
        versionName?.trim()?.startsWith("0.") == true

    private fun isMicroGPackage(info: PackageInfo, packageName: String): Boolean {
        if (packageName == "org.microg.gms" || packageName == "app.revanced.android.gms") {
            return true
        }
        if (packageName == GMS.packageName) {
            if (info.hasMicroGMarker()) return true
            val appClass = info.applicationInfo?.className.orEmpty()
            return !appClass.startsWith("com.google.") && info.isMicroGVersion()
        }
        return packageName.contains("microg", ignoreCase = true) &&
            (info.isMicroGVersion() || info.hasMicroGMarker())
    }

    private fun isFakeStorePackage(info: PackageInfo): Boolean {
        val appClass = info.applicationInfo?.className.orEmpty()
        if (appClass.startsWith("com.google.")) return false
        if (info.hasMicroGMarker() || appClass.contains("fakestore", ignoreCase = true)) {
            return true
        }
        return info.isMicroGVersion()
    }

    private fun versionOf(info: PackageInfo): String {
        val name = info.versionName?.takeIf { it.isNotBlank() }
        if (name != null) return name
        return if (Build.VERSION.SDK_INT >= 28) {
            info.longVersionCode.toString()
        } else {
            @Suppress("DEPRECATION")
            info.versionCode.toString()
        }
    }

    /** Whether a download is currently recorded as running for this release. */
    fun hasPending(context: Context): Boolean = synchronized(stateLock) {
        val generation = downloadPrefs(context).getString(KEY_GENERATION, null)
        !generation.isNullOrEmpty() && isRunningLocked(context, generation)
    }

    internal fun isRunning(context: Context, generation: String): Boolean =
        synchronized(stateLock) { isRunningLocked(context, generation) }

    private fun isRunningLocked(context: Context, generation: String): Boolean {
        val prefs = downloadPrefs(context)
        return prefs.getString(KEY_VERSION, null) == VERSION &&
            prefs.getString(KEY_STATUS, null) == STATUS_RUNNING &&
            prefs.getString(KEY_GENERATION, null) == generation
    }

    /** Enqueues both pinned APKs in WorkManager. */
    suspend fun startDownload(context: Context) = withContext(Dispatchers.IO) {
        synchronized(stateLock) {
            removePendingLocked(context)
            val generation = UUID.randomUUID().toString()
            val saved = downloadPrefs(context).edit().clear()
                .putString(KEY_VERSION, VERSION)
                .putString(KEY_GENERATION, generation)
                .putString(KEY_STATUS, STATUS_RUNNING)
                .putInt(KEY_PROGRESS, 0)
                .commit()
            if (!saved) throw IOException("Cannot save download state")
            val request = OneTimeWorkRequestBuilder<MicroGDownloadWorker>()
                .setInputData(
                    Data.Builder()
                        .putString(KEY_GENERATION, generation)
                        .putString(KEY_VERSION, VERSION)
                        .build()
                )
                .setBackoffCriteria(BackoffPolicy.EXPONENTIAL, 10, TimeUnit.SECONDS)
                .setConstraints(
                    Constraints.Builder()
                        .setRequiredNetworkType(NetworkType.CONNECTED)
                        .build()
                )
                .addTag(workTag(generation))
                .build()
            try {
                WorkManager.getInstance(context)
                    .enqueueUniqueWork(WORK_NAME, ExistingWorkPolicy.REPLACE, request)
            } catch (error: Exception) {
                removePendingLocked(context)
                throw error
            }
        }
    }

    /** Reads the current persisted download state without blocking on the network. */
    suspend fun pollDownload(context: Context): DownloadState = withContext(Dispatchers.IO) {
        synchronized(stateLock) {
            val prefs = downloadPrefs(context)
            if (prefs.all.isEmpty()) return@synchronized DownloadState.Idle
            if (prefs.getString(KEY_VERSION, null) != VERSION) {
                removePendingLocked(context)
                return@synchronized DownloadState.Idle
            }
            val status = prefs.getString(KEY_STATUS, null)
            val generation = prefs.getString(KEY_GENERATION, null)
            if (status == null || generation.isNullOrEmpty()) {
                removePendingLocked(context)
                return@synchronized DownloadState.Failed("Download state is incomplete")
            }
            when (status) {
                STATUS_RUNNING -> {
                    if (workFinishedLocked(context, generation)) {
                        removePendingLocked(context)
                        DownloadState.Failed("Download was interrupted")
                    } else {
                        val progress = prefs.getInt(KEY_PROGRESS, 0).coerceIn(0, 100)
                        DownloadState.Running(progress)
                    }
                }
                STATUS_READY -> {
                    val installed = privateActive(context)
                    removePendingLocked(context)
                    if (installed != null) {
                        DownloadState.Ready(installed)
                    } else {
                        DownloadState.Failed("Installed files failed verification")
                    }
                }
                STATUS_FAILED -> {
                    val message = prefs.getString(KEY_ERROR, null) ?: "Download failed"
                    removePendingLocked(context)
                    DownloadState.Failed(message)
                }
                else -> {
                    removePendingLocked(context)
                    DownloadState.Failed("Download state is incomplete")
                }
            }
        }
    }

    suspend fun cancelDownload(context: Context) = withContext(Dispatchers.IO) {
        synchronized(stateLock) { removePendingLocked(context) }
    }

    internal suspend fun runDownload(
        context: Context,
        generation: String,
        allowRetry: Boolean,
        onProgress: (Int) -> Unit,
    ): DownloadOutcome = withContext(Dispatchers.IO) {
        if (!isRunning(context, generation)) return@withContext DownloadOutcome.IGNORED
        val root = root(context)
        val staging = File(root, ".staging-$VERSION-$generation")
        val lastPercent = AtomicInteger(-1)
        try {
            if (!root.exists() && !root.mkdirs()) {
                throw IOException("Cannot create ${root.absolutePath}")
            }
            if (!staging.exists() && !staging.mkdirs()) {
                throw IOException("Cannot create ${staging.absolutePath}")
            }
            var overallDone = 0L
            for (asset in assets) {
                currentCoroutineContext().ensureActive()
                val target = File(staging, "${asset.key}.apk")
                if (target.isFile) {
                    val valid = try {
                        RangeDownloader.verify(target, asset.size, asset.sha256)
                        true
                    } catch (cancelled: CancellationException) {
                        throw cancelled
                    } catch (_: Exception) {
                        false
                    }
                    if (valid) {
                        overallDone += asset.size
                        reportPercent(context, generation, lastPercent, overallDone, onProgress)
                        continue
                    }
                    if (!target.delete()) throw IOException("Cannot replace ${target.name}")
                }
                val part = File(staging, "${asset.key}.apk.part")
                val stateFile = RangeDownloader.stateFile(part)
                RangeDownloader.download(asset.url, part, asset.size, asset.sha256) { done, _ ->
                    val totalDone = (overallDone + done.coerceIn(0L, asset.size))
                        .coerceAtMost(totalBytes)
                    reportPercent(context, generation, lastPercent, totalDone, onProgress)
                }
                if (target.exists() && !target.delete()) {
                    throw IOException("Cannot replace ${target.name}")
                }
                if (!part.renameTo(target)) {
                    throw IOException("Cannot finish ${asset.assetName}")
                }
                stateFile.delete()
                overallDone += asset.size
                reportPercent(context, generation, lastPercent, overallDone, onProgress)
            }
            staging.listFiles().orEmpty()
                .filter { it.name.contains(".part") }
                .forEach { it.delete() }

            val installedAt = System.currentTimeMillis()
            val metadata = JSONObject()
                .put("version", VERSION)
                .put("source", RELEASE_URL)
                .put("license", LICENSE_NAME)
                .put("installedAt", installedAt)
            val files = JSONObject()
            for (asset in assets) {
                files.put(
                    asset.key,
                    JSONObject()
                        .put("file", "${asset.key}.apk")
                        .put("package", asset.packageName)
                        .put("asset", asset.assetName)
                        .put("size", asset.size)
                        .put("sha256", asset.sha256),
                )
            }
            metadata.put("files", files)
            File(staging, "metadata.json").writeText(metadata.toString())
            File(staging, "NOTICE.txt").writeText(
                "microG GmsCore and FakeStore $VERSION\n" +
                    "Source: $RELEASE_URL\n" +
                    "License: $LICENSE_NAME ($LICENSE_URL)\n"
            )

            val installed = synchronized(stateLock) {
                if (!isRunningLocked(context, generation)) {
                    return@synchronized null
                }
                val finalDir = versionDir(context)
                val backupDir = File(root, ".backup-$VERSION-${System.nanoTime()}")
                var movedOld = false
                var published = false
                try {
                    if (finalDir.exists()) {
                        if (!finalDir.renameTo(backupDir)) {
                            throw IOException("Cannot replace ${finalDir.absolutePath}")
                        }
                        movedOld = true
                    }
                    if (!staging.renameTo(finalDir)) {
                        throw IOException("Cannot publish ${finalDir.absolutePath}")
                    }
                    published = true
                    val active = privateActive(context)
                        ?: throw IOException("Installed files failed verification")
                    val saved = downloadPrefs(context).edit()
                        .putString(KEY_STATUS, STATUS_READY)
                        .putInt(KEY_PROGRESS, 100)
                        .remove(KEY_ERROR)
                        .commit()
                    if (!saved) throw IOException("Cannot save download state")
                    backupDir.deleteRecursively()
                    active
                } catch (error: Throwable) {
                    if (published) finalDir.deleteRecursively()
                    if (movedOld && backupDir.exists()) backupDir.renameTo(finalDir)
                    throw error
                }
            }
            if (installed == null) {
                staging.deleteRecursively()
                return@withContext DownloadOutcome.IGNORED
            }
            onProgress(100)
            DownloadOutcome.DONE
        } catch (cancelled: CancellationException) {
            if (!isRunning(context, generation)) staging.deleteRecursively()
            throw cancelled
        } catch (error: Exception) {
            if (!isRunning(context, generation)) {
                staging.deleteRecursively()
                return@withContext DownloadOutcome.IGNORED
            }
            val retryable = error !is DownloadVerificationException && allowRetry
            if (retryable) return@withContext DownloadOutcome.RETRY
            staging.deleteRecursively()
            synchronized(stateLock) {
                if (isRunningLocked(context, generation)) {
                    downloadPrefs(context).edit()
                        .putString(KEY_STATUS, STATUS_FAILED)
                        .putString(KEY_ERROR, error.message ?: error.javaClass.simpleName)
                        .putInt(KEY_PROGRESS, 0)
                        .commit()
                }
            }
            DownloadOutcome.FAILED
        }
    }

    /** Deletes downloaded APKs, runtime files and microG preferences. */
    suspend fun delete(context: Context) = withContext(Dispatchers.IO) {
        synchronized(stateLock) {
            removePendingLocked(context)
            root(context).deleteRecursively()
            File(context.filesDir, "microg-runtime").deleteRecursively()
            File(context.codeCacheDir, "microg").deleteRecursively()
            val prefs = File(context.applicationInfo.dataDir, "shared_prefs")
            prefs.listFiles().orEmpty()
                .filter { it.name.startsWith("microg.") && it.name.endsWith(".xml") }
                .forEach { it.delete() }
            context.getSharedPreferences(PREFS_ENABLED, Context.MODE_PRIVATE)
                .edit().clear().commit()
        }
    }

    private fun reportPercent(
        context: Context,
        generation: String,
        lastPercent: AtomicInteger,
        overallDone: Long,
        onProgress: (Int) -> Unit,
    ) {
        val percent = ((overallDone.coerceIn(0L, totalBytes) * 100L) / totalBytes)
            .toInt().coerceIn(0, 100)
        val changed = synchronized(stateLock) {
            val prefs = downloadPrefs(context)
            val previous = lastPercent.get()
            if (!isRunningLocked(context, generation) || percent <= previous) {
                false
            } else {
                lastPercent.set(percent)
                prefs.edit().putInt(KEY_PROGRESS, percent).apply()
                true
            }
        }
        if (changed) onProgress(percent)
    }

    private fun workTag(generation: String): String = "armbat-microg-$generation"

    private fun workFinishedLocked(context: Context, generation: String): Boolean {
        val now = System.currentTimeMillis()
        if (now - lastWorkCheckAt < 2000L) return false
        lastWorkCheckAt = now
        val tag = workTag(generation)
        val infos = runCatching {
            WorkManager.getInstance(context).getWorkInfosForUniqueWork(WORK_NAME).get()
        }.getOrNull() ?: return false
        val matching = infos.filter { it.tags.contains(tag) }
        if (matching.isEmpty()) return false
        return matching.none {
            it.state == WorkInfo.State.ENQUEUED ||
                it.state == WorkInfo.State.RUNNING ||
                it.state == WorkInfo.State.BLOCKED
        }
    }

    private fun removePendingLocked(context: Context) {
        WorkManager.getInstance(context).cancelUniqueWork(WORK_NAME)
        root(context).listFiles().orEmpty()
            .filter { it.isDirectory && it.name.startsWith(".staging-$VERSION-") }
            .forEach { it.deleteRecursively() }
        val prefs = downloadPrefs(context)
        if (prefs.all.isNotEmpty()) prefs.edit().clear().commit()
    }

    private fun downloadPrefs(context: Context): SharedPreferences =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
}
