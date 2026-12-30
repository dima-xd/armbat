package dev.armbat

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.wifi.WifiManager
import android.os.Binder
import android.os.Build
import android.os.IBinder

/**
 * Keeps the process in the foreground for as long as a guest runs.
 *
 * A guest is a whole application with its own threads, its own window surface
 * and its own GL context, but to the platform it is just one process that
 * belongs to this activity. The moment the activity is covered -- the player
 * switches to another app for a second, the launcher comes up, the screen is
 * locked -- the process becomes a cached one, and a cached process that holds
 * several hundred megabytes is the first thing both the platform and the OEM's
 * memory manager kill. A game must not be destroyed because its window is
 * behind another one, so the work is announced as foreground work.
 *
 * Nothing here talks to the guest: the service exists only to give the process
 * the importance a running application has.
 */
open class GuestService : Service() {
    override fun onBind(intent: Intent?): IBinder = Binder()

    /**
     * The host that bound to this service is gone.
     *
     * A guest world ends with its process, and in the embedded mode that is a
     * different process from this one: without the binding the notification and
     * the multicast lock would outlive the game they describe. The service is
     * started as well as bound, so it has to end itself here.
     */
    override fun onUnbind(intent: Intent?): Boolean {
        stopSelf()
        return false
    }

    override fun onCreate() {
        super.onCreate()
        val manager = getSystemService(NotificationManager::class.java)
        val channel = NotificationChannel(
            CHANNEL,
            getString(R.string.guest_channel_name),
            NotificationManager.IMPORTANCE_LOW,
        )
        channel.setShowBadge(false)
        channel.lockscreenVisibility = Notification.VISIBILITY_SECRET
        manager.createNotificationChannel(channel)
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val notification = Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_guest)
            .setContentTitle("Armbat")
            .setContentText(getString(R.string.guest_notification_text))
            .setOngoing(true)
            .setShowWhen(false)
            .addAction(closeAction(intent?.getStringExtra(EXTRA_HOST)))
            .build()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            startForeground(ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
        } else {
            startForeground(ID, notification)
        }
        // A network game finds its peers through group-addressed frames, and the
        // Wi-Fi chipset drops those while no multicast lock is held: the guest
        // binds its port and broadcasts, and nothing ever comes back. The lock
        // follows the guest's lifetime, not the activity's.
        if (multicast == null) {
            val wifi = applicationContext.getSystemService(WifiManager::class.java)
            multicast = wifi?.createMulticastLock("armbat-lan")?.apply {
                setReferenceCounted(false)
                acquire()
            }
        }
        val ready = foregroundCallback
        foregroundCallback = null
        ready?.invoke()
        // A guest cannot be resumed after the process is gone: restarting the
        // service alone would leave a notification for an application that is
        // no longer running.
        return START_NOT_STICKY
    }

    /**
     * The action that closes the running application from the shade.
     *
     * A guest has no window of its own that the platform could put a button on,
     * and its process cannot outlive the guest world inside it, so the request
     * is handed to the activity that hosts the guest -- the launcher in the
     * embedded mode, the standalone guest activity otherwise. The task comes
     * forward, the session is torn down there, and the shell is reopened in a
     * fresh process (see [MainActivity.closeGuest]). The action carries no
     * icon: current system UI does not draw one and the label is all a player
     * sees.
     */
    private fun closeAction(host: String?): Notification.Action {
        // The host is named by the process that started the service: this
        // process, so the class is always there. A name that no longer resolves
        // falls back to the launcher, which closes whatever session is left.
        val target = host?.let { runCatching { Class.forName(it) }.getOrNull() }
            ?: MainActivity::class.java
        val intent = Intent(this, target)
            .setAction(MainActivity.ACTION_CLOSE)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        val pending = PendingIntent.getActivity(
            this,
            CLOSE_REQUEST,
            intent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        return Notification.Action.Builder(
            null,
            getString(R.string.guest_notification_close),
            pending,
        ).build()
    }

    override fun onDestroy() {
        multicast?.let { lock ->
            if (lock.isHeld) {
                lock.release()
            }
        }
        multicast = null
        super.onDestroy()
    }

    private var multicast: WifiManager.MulticastLock? = null

    companion object {
        private const val CHANNEL = "guest"
        private const val ID = 1
        private const val CLOSE_REQUEST = 1
        private const val EXTRA_HOST = "host"

        private var foregroundCallback: (() -> Unit)? = null

        fun start(
            context: Context,
            host: Class<*>,
            service: Class<out Service>,
            onForeground: (() -> Unit)? = null,
        ): Boolean {
            val intent = Intent(context, service)
                .putExtra(EXTRA_HOST, host.name)
            foregroundCallback = onForeground
            return try {
                context.startForegroundService(intent)
                true
            } catch (error: IllegalStateException) {
                // Starting a foreground service from the background is refused;
                // the guest runs anyway, it just loses the protection.
                foregroundCallback = null
                ArmbatLog.w("Armbat", "guest service not started: ${error.message}")
                false
            } catch (error: Throwable) {
                foregroundCallback = null
                throw error
            }
        }

        fun stop(context: Context, service: Class<out Service>) {
            foregroundCallback = null
            context.stopService(Intent(context, service))
        }
    }
}

/**
 * The same foreground service in the guest's own process.
 *
 * Process importance is not shared, and the standalone world lives in `:guest`
 * (see the manifest): the world needs its own copy there. It ends together with
 * the process that holds the world, which is exactly the lifetime the
 * notification describes.
 */
class GuestServiceGuest : GuestService()
