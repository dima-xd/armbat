package dev.armbat

import android.content.Context
import android.os.Looper
import android.webkit.WebSettings
import java.util.concurrent.ExecutionException
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException

/**
 * WebSettings.getDefaultUserAgent() that cannot deadlock with the main thread.
 *
 * The first call starts the web view on the main thread and waits for it. The
 * MoPub SDK makes it on a worker inside a lock that its loadAd() takes on the
 * main thread. On a device the worker asks Play services for the advertising
 * id first and comes late; a guest is told at once that there are none.
 */
object GuestUserAgent {

    /** How long the main thread has to sit at a lock to count as stuck. */
    private const val STUCK_MS = 500L

    @JvmStatic
    fun getDefaultUserAgent(context: Context?): String {
        val main = Looper.getMainLooper().thread
        if (Thread.currentThread() === main) {
            return WebSettings.getDefaultUserAgent(context)
        }
        val call = FutureTask { WebSettings.getDefaultUserAgent(context) }
        Thread(call, "guest-user-agent").start()
        return awaitUnlessStuck(call, main, STUCK_MS) ?: run {
            ArmbatLog.w("Armbat", "user agent: the main thread waits for the caller, using http.agent")
            System.getProperty("http.agent").orEmpty()
        }
    }
}

/** The result of [call], or null once [thread] has been blocked at a lock for [stuckMs]. */
internal fun <T> awaitUnlessStuck(call: FutureTask<T>, thread: Thread, stuckMs: Long): T? {
    val step = 50L
    var blocked = 0L
    while (true) {
        try {
            return call.get(step, TimeUnit.MILLISECONDS)
        } catch (_: TimeoutException) {
            blocked = if (thread.state == Thread.State.BLOCKED) blocked + step else 0
            if (blocked >= stuckMs) {
                return null
            }
        } catch (error: ExecutionException) {
            throw error.cause ?: error
        }
    }
}
