package dev.armbat

import android.content.Context
import androidx.work.CoroutineWorker
import androidx.work.ForegroundInfo
import androidx.work.WorkerParameters
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch

/** Runs the pinned microG bundle download in WorkManager. */
class MicroGDownloadWorker(
    appContext: Context,
    params: WorkerParameters,
) : CoroutineWorker(appContext, params) {
    override suspend fun doWork(): Result {
        val generation = inputData.getString(MicroGComponents.KEY_GENERATION)
            ?: return Result.failure()
        val context = applicationContext
        if (!MicroGComponents.isRunning(context, generation)) return Result.success()
        val progress = AtomicInteger(0)
        setForegroundSafely(DownloadNotifications.microg(context, 0))
        return coroutineScope {
            val monitor = launch {
                var last = 0
                while (isActive) {
                    val percent = progress.get()
                    if (percent != last) {
                        last = percent
                        DownloadNotifications.microgProgress(context, percent)
                    }
                    delay(300)
                }
            }
            try {
                val outcome = MicroGComponents.runDownload(
                    context = context,
                    generation = generation,
                    allowRetry = runAttemptCount < 2,
                ) { percent -> progress.set(percent) }
                when (outcome) {
                    DownloadOutcome.DONE, DownloadOutcome.IGNORED -> Result.success()
                    DownloadOutcome.RETRY -> Result.retry()
                    DownloadOutcome.FAILED -> Result.failure()
                }
            } finally {
                monitor.cancel()
            }
        }
    }

    private suspend fun setForegroundSafely(info: ForegroundInfo) {
        try {
            setForeground(info)
        } catch (cancelled: CancellationException) {
            throw cancelled
        } catch (_: IllegalStateException) {
        } catch (_: SecurityException) {
        }
    }
}

/** Runs the APK update download in WorkManager. */
class UpdateDownloadWorker(
    appContext: Context,
    params: WorkerParameters,
) : CoroutineWorker(appContext, params) {
    override suspend fun doWork(): Result {
        val context = applicationContext
        val generation = inputData.getString(Updates.KEY_GENERATION)
            ?: return Result.failure()
        val version = inputData.getString(Updates.KEY_VERSION) ?: return Result.failure()
        val assetName = inputData.getString(Updates.KEY_ASSET_NAME) ?: return Result.failure()
        val url = inputData.getString(Updates.KEY_URL) ?: return Result.failure()
        val size = inputData.getLong(Updates.KEY_SIZE, 0L)
        val digest = inputData.getString(Updates.KEY_DIGEST)?.takeIf { it.isNotEmpty() }
        val update = Updates.Update(version, assetName, url, size, digest)
        if (!Updates.isRunning(context, generation, update)) return Result.success()
        val progress = AtomicInteger(0)
        setForegroundSafely(DownloadNotifications.update(context, 0))
        return coroutineScope {
            val monitor = launch {
                var last = 0
                while (isActive) {
                    val percent = progress.get()
                    if (percent != last) {
                        last = percent
                        DownloadNotifications.updateProgress(context, percent)
                    }
                    delay(300)
                }
            }
            try {
                val outcome = Updates.runDownload(
                    context = context,
                    generation = generation,
                    update = update,
                    allowRetry = runAttemptCount < 2,
                ) { percent -> progress.set(percent) }
                when (outcome) {
                    DownloadOutcome.DONE, DownloadOutcome.IGNORED -> Result.success()
                    DownloadOutcome.RETRY -> Result.retry()
                    DownloadOutcome.FAILED -> Result.failure()
                }
            } finally {
                monitor.cancel()
            }
        }
    }

    private suspend fun setForegroundSafely(info: ForegroundInfo) {
        try {
            setForeground(info)
        } catch (cancelled: CancellationException) {
            throw cancelled
        } catch (_: IllegalStateException) {
        } catch (_: SecurityException) {
        }
    }
}
