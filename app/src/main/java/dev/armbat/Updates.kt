package dev.armbat

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.Settings
import androidx.core.content.FileProvider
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
import java.net.HttpURLConnection
import java.net.URL
import java.util.UUID
import java.util.concurrent.TimeUnit
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import org.json.JSONObject

/**
 * Where a newer build of the container comes from.
 *
 * The two channels are published from the same repository but are not
 * interchangeable: a release follows the newest version tag, a nightly follows
 * the `nightly` pre-release, whose asset is overwritten on every push. The
 * channel is a setting, and the one the APK was built for is only its default,
 * so a phone that deliberately runs nightlies keeps following them until
 * someone chooses otherwise.
 *
 * The check runs on the launcher's own network stack, not through the guest: it
 * is the container asking about itself, and a guest must never see this traffic.
 */
object Updates {

    const val RELEASE = "release"
    const val NIGHTLY = "nightly"

    private const val REPO = "dima-xd/armbat"
    private const val API = "https://api.github.com/repos/$REPO/releases"
    private const val NIGHTLY_TAG = "nightly"
    private const val TIMEOUT_MS = 15_000

    private const val PREFS = "armbat.updates"
    private const val KEY_CHANNEL = "channel"
    private const val KEY_PENDING = "pending_download"
    internal const val KEY_GENERATION = "generation"
    internal const val KEY_VERSION = "version"
    internal const val KEY_ASSET_NAME = "assetName"
    internal const val KEY_URL = "url"
    internal const val KEY_SIZE = "size"
    internal const val KEY_DIGEST = "digest"
    private const val WORK_NAME = "update-download"
    private const val STATUS_RUNNING = "running"
    private const val STATUS_READY = "ready"
    private const val STATUS_FAILED = "failed"

    private val stateLock = Any()
    private var lastWorkCheckAt = 0L

    /** How long an answer is reused before GitHub is asked again. */
    private const val FRESH_MS = 10 * 60 * 1000L

    /**
     * The channel the user chose, or the one this APK was built for when nothing
     * has been chosen yet.
     *
     * A stored value that names no channel is ignored rather than trusted: the
     * updater must still work after a build that wrote something else there.
     */
    fun channel(context: Context): String {
        val chosen = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getString(KEY_CHANNEL, null)
        return if (chosen == NIGHTLY || chosen == RELEASE) chosen else BuildConfig.CHANNEL
    }

    /**
     * Moves the updater to [channel].
     *
     * The cached answer and the turned-down offer belong to the channel that was
     * asked, so both are dropped: keeping them would have the settings row
     * report a nightly as up to date while a release is being asked for.
     */
    fun setChannel(context: Context, channel: String) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_CHANNEL, channel)
            .apply()
        cached = null
        cachedAt = 0L
        dismissed = null
    }

    /**
     * Whether this package can update itself at all. The debug build installs
     * beside the release one under another package name, and F-Droid signs and
     * updates its build with its own key; an offer to replace `dev.armbat`
     * from either would only end in a signature error, so it is not made.
     */
    val enabled: Boolean
        get() = BuildConfig.APPLICATION_ID == "dev.armbat" && !BuildConfig.FDROID_BUILD

    data class Update(
        /** The version to show: a release's tag, or a nightly's commit. */
        val version: String,
        val assetName: String,
        val url: String,
        val size: Long,
        /** `sha256:...` when the API reports the asset hash. */
        val digest: String?,
    )

    private data class Pending(
        val update: Update,
        val generation: String,
        val channel: String,
        val status: String,
        val progress: Int,
        val error: String?,
    )

    sealed interface Status {
        data object Idle : Status
        data object Checking : Status
        data object UpToDate : Status
        data class Available(val update: Update) : Status
        data class Failed(val reason: String) : Status
    }

    private var cachedAt = 0L
    private var cached: Status? = null
    private var dismissed: String? = null

    /**
     * One question at a time: two checks launched together would both miss the
     * cache and spend two of the hour's requests on the same answer.
     */
    private val asking = Mutex()

    /**
     * Asks GitHub for the newest build of this channel.
     *
     * A result younger than [FRESH_MS] is returned without a request: the
     * launcher recomposes on every return from a guest, and a check on each of
     * those would spend the unauthenticated rate limit for nothing.
     */
    suspend fun check(context: Context, fresh: Boolean): Status = asking.withLock {
        val last = cached
        if (!fresh && last != null && System.currentTimeMillis() - cachedAt < FRESH_MS) {
            return@withLock last
        }
        val channel = channel(context)
        val result = withContext(Dispatchers.IO) {
            runCatching { query(channel) }.getOrElse { error ->
                ArmbatLog.w("Armbat", "update check failed: ${error.message}")
                Status.Failed(error.message ?: error.javaClass.simpleName)
            }
        }
        ArmbatLog.i("Armbat", "update check: $channel -> $result")
        // A check that outlived the channel it was started for must not answer
        // the next channel's question.
        if (channel(context) == channel) {
            cached = result
            cachedAt = System.currentTimeMillis()
        }
        result
    }

    /** Whether an offer of [update] has not been turned down in this process yet. */
    fun shouldAnnounce(update: Update): Boolean = update.version != dismissed

    fun dismiss(update: Update) {
        dismissed = update.version
    }

    /** Returns the update whose persisted download survived process recreation. */
    fun pendingUpdate(context: Context): Update? = synchronized(stateLock) {
        val pending = readPendingLocked(context) ?: return@synchronized null
        if (pending.channel != channel(context)) {
            cleanupPendingLocked(context)
            return@synchronized null
        }
        pending.update
    }

    /** Downloads through WorkManager and verifies size and hash before install. */
    suspend fun download(
        context: Context,
        update: Update,
        onProgress: (Int) -> Unit,
    ): File = withContext(Dispatchers.IO) {
        val directory = File(context.cacheDir, "updates")
        if (!directory.exists() && !directory.mkdirs()) {
            throw IOException("Cannot create ${directory.absolutePath}")
        }
        val target = File(directory, update.assetName)
        if (target.isFile) {
            val valid = try {
                RangeDownloader.verify(target, update.size, digestOf(update))
                true
            } catch (cancelled: CancellationException) {
                throw cancelled
            } catch (_: Exception) {
                false
            }
            if (valid) {
                synchronized(stateLock) { cleanupPendingLocked(context) }
                cleanCacheFiles(directory, target, keepGeneration = null)
                onProgress(100)
                return@withContext target
            }
            if (!target.delete()) throw IOException("Cannot replace ${update.assetName}")
        }
        val generation = synchronized(stateLock) {
            var pending = readPendingLocked(context)
            if (pending != null && pending.status == STATUS_FAILED) {
                val message = pending.error ?: "Download failed"
                cleanupPendingLocked(context)
                throw IOException(message)
            }
            if (pending != null && (
                    pending.channel != channel(context) ||
                        pending.update != update ||
                        pending.status == STATUS_READY
                    )
            ) {
                cleanupPendingLocked(context)
                pending = null
            }
            if (pending == null) {
                cleanCacheFiles(directory, target, keepGeneration = null)
                val newGeneration = UUID.randomUUID().toString()
                val newPending = Pending(
                    update = update,
                    generation = newGeneration,
                    channel = channel(context),
                    status = STATUS_RUNNING,
                    progress = 0,
                    error = null,
                )
                if (!pendingPrefs(context).edit()
                        .putString(KEY_PENDING, newPending.toJson())
                        .commit()
                ) {
                    throw IOException("Cannot save download state")
                }
                val request = OneTimeWorkRequestBuilder<UpdateDownloadWorker>()
                    .setInputData(
                        Data.Builder()
                            .putString(KEY_GENERATION, newGeneration)
                            .putString(KEY_VERSION, update.version)
                            .putString(KEY_ASSET_NAME, update.assetName)
                            .putString(KEY_URL, update.url)
                            .putLong(KEY_SIZE, update.size)
                            .putString(KEY_DIGEST, update.digest.orEmpty())
                            .build()
                    )
                    .setBackoffCriteria(BackoffPolicy.EXPONENTIAL, 10, TimeUnit.SECONDS)
                    .setConstraints(
                        Constraints.Builder()
                            .setRequiredNetworkType(NetworkType.CONNECTED)
                            .build()
                    )
                    .addTag(workTag(newGeneration))
                    .build()
                try {
                    WorkManager.getInstance(context)
                        .enqueueUniqueWork(WORK_NAME, ExistingWorkPolicy.REPLACE, request)
                } catch (error: Exception) {
                    cleanupPendingLocked(context)
                    throw error
                }
                newGeneration
            } else {
                cleanCacheFiles(directory, target, keepGeneration = pending.generation)
                pending.generation
            }
        }

        var lastPercent = -1
        while (true) {
            currentCoroutineContext().ensureActive()
            val pending = synchronized(stateLock) {
                readPendingLocked(context)?.takeIf { it.generation == generation }
                    ?: throw IOException("Download state changed")
            }
            when (pending.status) {
                STATUS_RUNNING -> {
                    val interrupted = synchronized(stateLock) {
                        val current = readPendingLocked(context)
                        if (current == null ||
                            current.generation != generation ||
                            current.status != STATUS_RUNNING
                        ) {
                            false
                        } else {
                            workFinishedLocked(context, generation)
                        }
                    }
                    if (interrupted) {
                        synchronized(stateLock) { cleanupPendingLocked(context) }
                        throw IOException("Download was interrupted")
                    }
                    if (pending.progress != lastPercent) {
                        lastPercent = pending.progress
                        onProgress(lastPercent)
                    }
                    delay(300)
                }
                STATUS_READY -> {
                    try {
                        RangeDownloader.verify(target, update.size, digestOf(update))
                    } catch (cancelled: CancellationException) {
                        throw cancelled
                    } catch (error: Exception) {
                        synchronized(stateLock) { cleanupPendingLocked(context) }
                        target.delete()
                        throw IOException(error.message ?: error.javaClass.simpleName)
                    }
                    synchronized(stateLock) { cleanupPendingLocked(context) }
                    cleanCacheFiles(directory, target, keepGeneration = null)
                    onProgress(100)
                    return@withContext target
                }
                STATUS_FAILED -> {
                    val message = pending.error ?: "Download failed"
                    synchronized(stateLock) { cleanupPendingLocked(context) }
                    throw IOException(message)
                }
                else -> {
                    synchronized(stateLock) { cleanupPendingLocked(context) }
                    throw IOException("Download state is invalid")
                }
            }
        }
        throw IllegalStateException("Download loop ended unexpectedly")
    }

    internal fun isRunning(context: Context, generation: String, update: Update): Boolean =
        synchronized(stateLock) { isRunningLocked(context, generation, update) }

    private fun isRunningLocked(context: Context, generation: String, update: Update): Boolean {
        val pending = readPendingLocked(context) ?: return false
        return pending.channel == channel(context) &&
            pending.generation == generation &&
            pending.status == STATUS_RUNNING &&
            pending.update == update
    }

    internal suspend fun runDownload(
        context: Context,
        generation: String,
        update: Update,
        allowRetry: Boolean,
        onProgress: (Int) -> Unit,
    ): DownloadOutcome = withContext(Dispatchers.IO) {
        if (!isRunning(context, generation, update)) {
            return@withContext DownloadOutcome.IGNORED
        }
        val directory = File(context.cacheDir, "updates")
        val target = File(directory, update.assetName)
        val part = File(directory, "${update.assetName}.$generation.part")
        val stateFile = RangeDownloader.stateFile(part)
        var lastPercent = -1
        try {
            if (!directory.exists() && !directory.mkdirs()) {
                throw IOException("Cannot create ${directory.absolutePath}")
            }
            RangeDownloader.download(
                update.url,
                part,
                update.size,
                digestOf(update),
            ) { done, total ->
                val effectiveTotal = when {
                    update.size > 0L -> update.size
                    total > 0L -> total
                    else -> 0L
                }
                val percent = if (effectiveTotal > 0L) {
                    ((done.coerceAtMost(effectiveTotal) * 100L) / effectiveTotal)
                        .toInt().coerceIn(0, 100)
                } else {
                    0
                }
                val accepted = synchronized(stateLock) {
                    if (!isRunningLocked(context, generation, update)) {
                        false
                    } else {
                        val pending = readPendingLocked(context)
                            ?: return@synchronized false
                        if (percent <= lastPercent) {
                            return@synchronized false
                        }
                        lastPercent = percent
                        val updated = pending.copy(progress = percent)
                        pendingPrefs(context).edit()
                            .putString(KEY_PENDING, updated.toJson())
                            .apply()
                        true
                    }
                }
                if (accepted) onProgress(percent)
            }
            val published = synchronized(stateLock) {
                if (!isRunningLocked(context, generation, update)) {
                    part.delete()
                    stateFile.delete()
                    return@synchronized false
                }
                if (target.exists() && !target.delete()) {
                    throw IOException("Cannot replace ${update.assetName}")
                }
                if (!part.renameTo(target)) {
                    throw IOException("Cannot finish ${update.assetName}")
                }
                val pending = readPendingLocked(context)
                val ready = (pending ?: return@synchronized false).copy(
                    status = STATUS_READY,
                    progress = 100,
                    error = null,
                )
                if (!pendingPrefs(context).edit()
                        .putString(KEY_PENDING, ready.toJson())
                        .commit()
                ) {
                    throw IOException("Cannot save download state")
                }
                stateFile.delete()
                true
            }
            if (!published) return@withContext DownloadOutcome.IGNORED
            onProgress(100)
            DownloadOutcome.DONE
        } catch (cancelled: CancellationException) {
            if (!isRunning(context, generation, update)) {
                part.delete()
                stateFile.delete()
            }
            throw cancelled
        } catch (error: Exception) {
            if (!isRunning(context, generation, update)) {
                part.delete()
                stateFile.delete()
                return@withContext DownloadOutcome.IGNORED
            }
            val retryable = error !is DownloadVerificationException && allowRetry
            if (retryable) return@withContext DownloadOutcome.RETRY
            part.delete()
            stateFile.delete()
            synchronized(stateLock) {
                if (isRunningLocked(context, generation, update)) {
                    val pending = readPendingLocked(context)
                    if (pending != null) {
                        val failed = pending.copy(
                            status = STATUS_FAILED,
                            progress = 0,
                            error = error.message ?: error.javaClass.simpleName,
                        )
                        pendingPrefs(context).edit()
                            .putString(KEY_PENDING, failed.toJson())
                            .commit()
                    }
                }
            }
            DownloadOutcome.FAILED
        }
    }

    private fun pendingPrefs(context: Context) =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    private fun digestOf(update: Update): String =
        update.digest?.substringAfter(':')?.takeIf { it.isNotEmpty() }.orEmpty()

    private fun readPendingLocked(context: Context): Pending? {
        val raw = pendingPrefs(context).getString(KEY_PENDING, null) ?: return null
        return try {
            val json = JSONObject(raw)
            val pending = Pending(
                update = Update(
                    version = json.getString("version"),
                    assetName = json.getString("assetName"),
                    url = json.getString("url"),
                    size = json.getLong("size"),
                    digest = if (json.isNull("digest")) null else json.getString("digest"),
                ),
                generation = json.getString("generation"),
                channel = json.getString("channel"),
                status = json.getString("status"),
                progress = json.optInt("progress", 0).coerceIn(0, 100),
                error = if (json.isNull("error")) {
                    null
                } else {
                    json.optString("error").takeIf { it.isNotEmpty() }
                },
            )
            if (pending.generation.isEmpty() ||
                pending.update.assetName.isEmpty() ||
                !pending.update.url.startsWith("https://", ignoreCase = true)
            ) {
                throw IOException("Invalid download state")
            }
            pending
        } catch (_: Exception) {
            cleanupPendingLocked(context)
            null
        }
    }

    private fun Pending.toJson(): String = JSONObject()
        .put("version", update.version)
        .put("assetName", update.assetName)
        .put("url", update.url)
        .put("size", update.size)
        .put("digest", update.digest ?: JSONObject.NULL)
        .put("generation", generation)
        .put("channel", channel)
        .put("status", status)
        .put("progress", progress)
        .put("error", error ?: JSONObject.NULL)
        .toString()

    private fun cleanupPendingLocked(context: Context) {
        WorkManager.getInstance(context).cancelUniqueWork(WORK_NAME)
        val directory = File(context.cacheDir, "updates")
        directory.listFiles().orEmpty()
            .filter { it.name.contains(".part") }
            .forEach { it.delete() }
        pendingPrefs(context).edit().remove(KEY_PENDING).commit()
    }

    private fun cleanCacheFiles(directory: File, target: File, keepGeneration: String?) {
        val prefix = keepGeneration?.let { "${target.name}.$it." }
        directory.listFiles().orEmpty().forEach { file ->
            if (file == target) return@forEach
            if (prefix != null && file.name.startsWith(prefix)) return@forEach
            file.delete()
        }
    }

    private fun workTag(generation: String): String = "armbat-update-$generation"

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

    /**
     * Hands the downloaded archive to the platform installer. Returns false when
     * the platform has not been told to allow installs from this application;
     * the caller sends the user to that switch and offers the same file again.
     */
    fun install(context: Context, file: File): Boolean {
        if (!canInstall(context)) {
            return false
        }
        val uri = FileProvider.getUriForFile(
            context,
            "${BuildConfig.APPLICATION_ID}.internal.fileprovider",
            file,
        )
        val intent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, "application/vnd.android.package-archive")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        context.startActivity(intent)
        return true
    }

    /** Whether the platform lets this application open its installer at all. */
    fun canInstall(context: Context): Boolean =
        context.packageManager.canRequestPackageInstalls()

    /** Opens the system switch that lets this application install packages. */
    fun requestInstallPermission(context: Context) {
        val intent = Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES)
            .setData(Uri.parse("package:${BuildConfig.APPLICATION_ID}"))
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        runCatching { context.startActivity(intent) }.onFailure {
            ArmbatLog.w("Armbat", "no unknown-sources screen: ${it.message}")
        }
    }

    private fun query(channel: String): Status {
        val release = fetch(if (channel == NIGHTLY) "tags/$NIGHTLY_TAG" else "latest")
        val asset = release.assets.firstOrNull { it.name.endsWith(".apk") }
            ?: return Status.Failed("no apk asset in ${release.tag}")
        return if (channel == NIGHTLY) nightly(release, asset) else stable(channel, release, asset)
    }

    private fun stable(channel: String, release: Release, asset: Asset): Status {
        val version = release.tag.removePrefix("v")
        val newer = UpdateRules.replaces(
            version = version,
            code = UpdateRules.versionCode(asset.name),
            localCode = BuildConfig.VERSION_CODE,
            localVersion = BuildConfig.VERSION_NAME,
            sameChannel = channel == BuildConfig.CHANNEL,
        )
        if (!newer) return Status.UpToDate
        return Status.Available(
            Update(
                version = version,
                assetName = asset.name,
                url = asset.url,
                size = asset.size,
                digest = asset.digest,
            ),
        )
    }

    /**
     * A nightly has no version of its own, and its asset name is the same
     * forever, so the commit in the notes is what makes one build different from
     * the next.
     *
     * A nightly published before the notes carried that line is offered all the
     * same: it is newer than anything this check could have been built from, and
     * the one copy it costs the user carries the marker.
     */
    private fun nightly(release: Release, asset: Asset): Status {
        val remote = UpdateRules.buildId(release.notes)
        if (remote != null && UpdateRules.sameBuild(BuildConfig.BUILD_ID, remote)) {
            return Status.UpToDate
        }
        return Status.Available(
            Update(
                version = remote?.take(7) ?: release.tag,
                assetName = asset.name,
                url = asset.url,
                size = asset.size,
                digest = asset.digest,
            ),
        )
    }

    private class Asset(
        val name: String,
        val url: String,
        val size: Long,
        val digest: String?,
    )

    private class Release(val tag: String, val notes: String, val assets: List<Asset>)

    private fun fetch(path: String): Release {
        val connection = open("$API/$path")
        try {
            if (connection.responseCode != HttpURLConnection.HTTP_OK) {
                throw IOException("HTTP ${connection.responseCode}")
            }
            val body = connection.inputStream.bufferedReader().use { it.readText() }
            val json = JSONObject(body)
            val assets = json.optJSONArray("assets").let { array ->
                if (array == null) {
                    emptyList()
                } else {
                    (0 until array.length()).mapNotNull { index ->
                        val asset = array.optJSONObject(index) ?: return@mapNotNull null
                        Asset(
                            name = asset.optString("name"),
                            url = asset.optString("browser_download_url"),
                            size = asset.optLong("size"),
                            // Older responses carry no digest; the download is
                            // then checked by size alone.
                            digest = asset.optString("digest")
                                .takeIf { it.startsWith("sha256:") },
                        )
                    }
                }
            }
            return Release(
                tag = json.optString("tag_name"),
                notes = json.optString("body"),
                assets = assets,
            )
        } finally {
            connection.disconnect()
        }
    }

    private fun open(url: String, api: Boolean = true): HttpURLConnection =
        (URL(url).openConnection() as HttpURLConnection).apply {
            connectTimeout = TIMEOUT_MS
            readTimeout = TIMEOUT_MS
            instanceFollowRedirects = true
            // GitHub answers a request without a user agent with 403.
            setRequestProperty("User-Agent", "Armbat/${BuildConfig.VERSION_NAME}")
            if (api) {
                setRequestProperty("Accept", "application/vnd.github+json")
            }
        }
}
