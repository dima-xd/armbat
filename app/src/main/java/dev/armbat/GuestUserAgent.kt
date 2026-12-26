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
 * id first and comes late; a guest without microG is told at once that there
 * are none.
 *
 * Android does not tell who holds a lock, so this is a guess from the states of
 * both threads. A main thread that waits in another way, for a Future or a
 * ReentrantLock, looks like an idle one and is waited for, as on a device.
 */
object GuestUserAgent {

    /** The platform's answer; a new web view package ends the process. */
    @Volatile
    private var agent: String? = null

    private val shared = SharedCall<String>("guest-user-agent")

    @JvmStatic
    fun getDefaultUserAgent(context: Context?): String {
        agent?.let { return it }
        val main = Looper.getMainLooper().thread
        if (Thread.currentThread() === main) {
            return WebSettings.getDefaultUserAgent(context).also { agent = it }
        }
        val running = shared.join {
            agent ?: WebSettings.getDefaultUserAgent(context).also { agent = it }
        }
        return awaitUnlessStuck(running.call, running.helper, main) ?: run {
            ArmbatLog.w("Armbat", "user agent: a thread is stuck at a lock, using http.agent")
            System.getProperty("http.agent").orEmpty()
        }
    }
}

/** One call at a time on a helper thread: who asks while it runs waits for the same one. */
internal class SharedCall<T>(private val name: String) {

    class Running<T>(val call: FutureTask<T>, val helper: Thread)

    private var last: Running<T>? = null

    /** The call that runs, or a new one with [body]. A failed call is not kept. */
    @Synchronized
    fun join(body: () -> T): Running<T> {
        last?.takeUnless { it.call.isDone }?.let { return it }
        val call = FutureTask(body)
        val helper = Thread(call, name).apply { start() }
        return Running(call, helper).also { last = it }
    }
}

/**
 * The result of [call], which [helper] runs, or null once it looks stuck for
 * [limitMs], long for a lock and well before the system reports a hang:
 *
 * [main] is at a lock, and [helper] waits, for [main] or at a lock itself. A
 * [helper] that still loads the web view is at work, and [main] may well be at
 * the lock of that load.
 *
 * [helper] is at a lock, and the caller holds [lock], which the load needs:
 * System.loadLibrary() takes it, and a guest's JNI_OnLoad runs inside. Without
 * it a [helper] at a lock is only behind another load, which can take seconds.
 *
 * An interrupt does not end the wait, as on the platform; the flag is restored.
 */
internal fun <T> awaitUnlessStuck(
    call: FutureTask<T>,
    helper: Thread,
    main: Thread,
    lock: Any = Runtime.getRuntime(),
    limitMs: Long = 1_000,
): T? {
    val step = 50L
    val holdsLock = Thread.holdsLock(lock)
    var stuck = 0L
    var interrupted = false
    try {
        while (true) {
            try {
                return call.get(step, TimeUnit.MILLISECONDS)
            } catch (_: InterruptedException) {
                interrupted = true
            } catch (_: TimeoutException) {
                val isStuck = when (helper.state) {
                    Thread.State.BLOCKED -> holdsLock || main.state == Thread.State.BLOCKED
                    Thread.State.WAITING, Thread.State.TIMED_WAITING ->
                        main.state == Thread.State.BLOCKED
                    else -> false
                }
                stuck = if (isStuck) stuck + step else 0
                if (stuck >= limitMs) {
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
