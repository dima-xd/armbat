package dev.armbat

import android.content.Context
import android.os.Looper
import android.webkit.WebSettings
import java.util.concurrent.ExecutionException
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException

/**
 * WebSettings.getDefaultUserAgent() that does not wait for a main thread that
 * sits at a lock.
 *
 * The first call starts the web view on the main thread and waits for it. The
 * MoPub SDK makes it on a worker inside a lock that its loadAd() takes on the
 * main thread. On a device the worker asks Play services for the advertising
 * id first and comes late; a guest is told at once that there are none.
 *
 * Android does not tell who holds a lock, so this is a guess from the states of
 * both threads. A main thread that waits in another way, for a Future or a
 * ReentrantLock, looks like an idle one and is waited for, as on a device.
 */
object GuestUserAgent {

    /** The platform's answer; a new web view package ends the process. */
    @Volatile
    private var agent: String? = null

    @JvmStatic
    fun getDefaultUserAgent(context: Context?): String {
        agent?.let { return it }
        val main = Looper.getMainLooper().thread
        if (Thread.currentThread() === main) {
            return WebSettings.getDefaultUserAgent(context).also { agent = it }
        }
        val call = FutureTask { WebSettings.getDefaultUserAgent(context).also { agent = it } }
        val helper = Thread(call, "guest-user-agent").apply { start() }
        return awaitUnlessStuck(call, helper, main) ?: run {
            ArmbatLog.w("Armbat", "user agent: a thread is stuck at a lock, using http.agent")
            System.getProperty("http.agent").orEmpty()
        }
    }
}

/**
 * The result of [call], which [helper] runs, or null once it looks stuck:
 *
 * [mainMs]: [helper] waits for [main], and [main] is at a lock all the time. A
 * [helper] that still loads the web view is at work, and [main] may well be at
 * the lock of that load.
 *
 * [helperMs]: [helper] itself is at a lock. The caller may hold it, the one of
 * System.loadLibrary() for example; the time is for a load on [main].
 *
 * As on the platform, an interrupt does not end the wait and is kept.
 */
internal fun <T> awaitUnlessStuck(
    call: FutureTask<T>,
    helper: Thread,
    main: Thread,
    mainMs: Long = 1_000,
    helperMs: Long = 4_000,
): T? {
    val step = 50L
    var mainStuck = 0L
    var helperStuck = 0L
    var interrupted = false
    try {
        while (true) {
            try {
                return call.get(step, TimeUnit.MILLISECONDS)
            } catch (_: InterruptedException) {
                interrupted = true
            } catch (_: TimeoutException) {
                val state = helper.state
                val waits = state == Thread.State.WAITING || state == Thread.State.TIMED_WAITING
                mainStuck =
                    if (waits && main.state == Thread.State.BLOCKED) mainStuck + step else 0
                helperStuck = if (state == Thread.State.BLOCKED) helperStuck + step else 0
                if (mainStuck >= mainMs || helperStuck >= helperMs) {
                    return null
                }
            } catch (error: ExecutionException) {
                throw error.cause ?: error
            }
        }
    } finally {
        if (interrupted) {
            Thread.currentThread().interrupt()
        }
    }
}
