package dev.armbat

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import androidx.core.app.NotificationCompat
import androidx.work.ForegroundInfo

/** Foreground notifications for active WorkManager downloads. */
internal object DownloadNotifications {
    private const val CHANNEL_ID = "armbat.downloads"
    private const val MICROG_NOTIFICATION_ID = 4101
    private const val UPDATE_NOTIFICATION_ID = 4100

    fun microg(context: Context, percent: Int): ForegroundInfo = foregroundInfo(
        context = context,
        notificationId = MICROG_NOTIFICATION_ID,
        title = context.getString(R.string.microg_title),
        text = context.getString(R.string.microg_downloading, percent.coerceIn(0, 100)),
        percent = percent,
    )

    fun update(context: Context, percent: Int): ForegroundInfo = foregroundInfo(
        context = context,
        notificationId = UPDATE_NOTIFICATION_ID,
        title = context.getString(R.string.update_title),
        text = context.getString(R.string.update_downloading, percent.coerceIn(0, 100)),
        percent = percent,
    )

    fun microgProgress(context: Context, percent: Int) = notifyProgress(
        context = context,
        notificationId = MICROG_NOTIFICATION_ID,
        title = context.getString(R.string.microg_title),
        text = context.getString(R.string.microg_downloading, percent.coerceIn(0, 100)),
        percent = percent,
    )

    fun updateProgress(context: Context, percent: Int) = notifyProgress(
        context = context,
        notificationId = UPDATE_NOTIFICATION_ID,
        title = context.getString(R.string.update_title),
        text = context.getString(R.string.update_downloading, percent.coerceIn(0, 100)),
        percent = percent,
    )

    private fun foregroundInfo(
        context: Context,
        notificationId: Int,
        title: String,
        text: String,
        percent: Int,
    ): ForegroundInfo {
        ensureChannel(context)
        return ForegroundInfo(
            notificationId,
            buildNotification(context, notificationId, title, text, percent),
            ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC,
        )
    }

    private fun notifyProgress(
        context: Context,
        notificationId: Int,
        title: String,
        text: String,
        percent: Int,
    ) {
        ensureChannel(context)
        val manager = context.getSystemService(NotificationManager::class.java) ?: return
        runCatching {
            val notification = buildNotification(context, notificationId, title, text, percent)
            manager.notify(notificationId, notification)
        }
    }

    private fun buildNotification(
        context: Context,
        notificationId: Int,
        title: String,
        text: String,
        percent: Int,
    ): Notification {
        val intent = Intent(context, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        val pendingIntent = PendingIntent.getActivity(
            context,
            notificationId,
            intent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        return NotificationCompat.Builder(context, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_launcher_monochrome)
            .setContentTitle(title)
            .setContentText(text)
            .setContentIntent(pendingIntent)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setSilent(true)
            .setCategory(NotificationCompat.CATEGORY_PROGRESS)
            .setProgress(100, percent.coerceIn(0, 100), false)
            .build()
    }

    private fun ensureChannel(context: Context) {
        val manager = context.getSystemService(NotificationManager::class.java) ?: return
        if (manager.getNotificationChannel(CHANNEL_ID) != null) return
        manager.createNotificationChannel(
            NotificationChannel(
                CHANNEL_ID,
                context.getString(R.string.download_channel_name),
                NotificationManager.IMPORTANCE_LOW,
            ).apply { setShowBadge(false) },
        )
    }
}
