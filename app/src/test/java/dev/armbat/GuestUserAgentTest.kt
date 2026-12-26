package dev.armbat

import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import java.lang.reflect.Modifier
import java.util.concurrent.CompletableFuture
import java.util.concurrent.CountDownLatch
import java.util.concurrent.ExecutionException
import java.util.concurrent.FutureTask
import java.util.concurrent.atomic.AtomicInteger
import kotlin.concurrent.thread
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestUserAgentTest {
    private val idle = Thread()

    /** Runs [body] as the helper does and waits for it with a short limit. */
    private fun await(
        main: Thread,
        lock: Any = Any(),
        limitMs: Long = 300,
        body: () -> String,
    ): String? {
        val call = FutureTask(body)
        val helper = thread(isDaemon = true) { call.run() }
        return awaitUnlessStuck(call, helper, main, lock, limitMs)
    }

    /** A main thread that is at [lock] once this returns. */
    private fun blockedAt(lock: Any): Thread {
        val main = thread(isDaemon = true) { synchronized(lock) { } }
        while (main.state != Thread.State.BLOCKED) {
            Thread.sleep(1)
        }
        return main
    }

    /** Work that keeps the thread running, as the load of the web view does. */
    private fun spin(ms: Long) {
        val end = System.nanoTime() + ms * 1_000_000
        while (System.nanoTime() < end) {
            Thread.onSpinWait()
        }
    }

    @Test(timeout = 10_000)
    fun givesUpWhenTheMainThreadWaitsForTheCallersLock() {
        val lock = Any()
        synchronized(lock) {
            assertNull(await(blockedAt(lock)) { CountDownLatch(1).await(); "agent" })
        }
    }

    @Test(timeout = 10_000)
    fun givesUpWhenTheHelperWaitsForTheCallersLock() {
        val lock = Any()
        synchronized(lock) {
            assertNull(await(idle, lock) { synchronized(lock) { "agent" } })
        }
    }

    @Test(timeout = 10_000)
    fun givesUpWhenBothWaitForTheCallersLock() {
        val lock = Any()
        synchronized(lock) {
            assertNull(await(blockedAt(lock)) { synchronized(lock) { "agent" } })
        }
    }

    /** Another worker loads the web view, or a library that takes its time. */
    @Test(timeout = 10_000)
    fun waitsForAHelperBehindAnotherThread() {
        val lock = Any()
        val held = CountDownLatch(1)
        thread(isDaemon = true) {
            synchronized(lock) { held.countDown(); Thread.sleep(900) }
        }
        held.await()
        assertEquals("agent", await(idle, lock) { synchronized(lock) { "agent" } })
    }

    @Test(timeout = 10_000)
    fun waitsForAHelperThatIsStillAtWork() {
        val lock = Any()
        synchronized(lock) {
            assertEquals("agent", await(blockedAt(lock)) { spin(900); "agent" })
        }
    }

    @Test(timeout = 10_000)
    fun waitsForAThreadThatIsOnlyBusy() {
        val busy = thread(isDaemon = true) { Thread.sleep(5_000) }
        assertEquals("agent", await(busy) { Thread.sleep(900); "agent" })
    }

    @Test(timeout = 10_000)
    fun countsOnlyTheTimeOfOneStop() {
        val main = thread(isDaemon = true) {
            repeat(8) {
                val lock = Any()
                val held = CountDownLatch(1)
                thread(isDaemon = true) {
                    synchronized(lock) { held.countDown(); Thread.sleep(100) }
                }
                held.await()
                synchronized(lock) { }
                Thread.sleep(200)
            }
        }
        assertEquals("agent", await(main, limitMs = 600) { Thread.sleep(2_400); "agent" })
    }

    @Test(timeout = 10_000)
    fun anInterruptedCallerGetsTheAnswerAndStaysInterrupted() {
        Thread.currentThread().interrupt()
        val before = await(idle) { Thread.sleep(200); "agent" }
        assertTrue(Thread.interrupted())
        assertEquals("agent", before)

        val caller = Thread.currentThread()
        val during = await(idle) {
            Thread.sleep(100)
            caller.interrupt()
            Thread.sleep(200)
            "agent"
        }
        assertTrue(Thread.interrupted())
        assertEquals("agent", during)
    }

    @Test(timeout = 10_000)
    fun passesTheErrorOn() {
        assertThrows(IllegalStateException::class.java) {
            await(idle) { throw IllegalStateException("no web view") }
        }
    }

    @Test(timeout = 10_000)
    fun callersShareTheCallThatRuns() {
        val shared = SharedCall<String>("test")
        val calls = AtomicInteger()
        val go = CountDownLatch(1)
        val body = { calls.incrementAndGet(); go.await(); "agent" }
        val first = shared.join(body)
        val answers = List(4) { CompletableFuture.supplyAsync { shared.join(body) } }
        answers.forEach { assertSame(first, it.get()) }
        go.countDown()
        assertEquals("agent", first.call.get())
        assertEquals(1, calls.get())
    }

    @Test(timeout = 10_000)
    fun aFailedCallIsMadeAgain() {
        val shared = SharedCall<String>("test")
        val failed = shared.join { throw IllegalStateException("no web view") }
        assertThrows(ExecutionException::class.java) { failed.call.get() }
        assertEquals("agent", shared.join { "agent" }.call.get())
    }

    @Test
    fun redirectsTheCall() {
        val settings = "Landroid/webkit/WebSettings;"
        fun call(name: String, parameters: List<String>) = ImmutableInstruction35c(
            Opcode.INVOKE_STATIC, parameters.size, 0, 1, 2, 3, 4,
            ImmutableMethodReference(settings, name, parameters, "Ljava/lang/String;"),
        )
        val redirected =
            GuestDex.redirect(call("getDefaultUserAgent", listOf("Landroid/content/Context;")), false)
                as ReferenceInstruction
        assertEquals(
            "Ldev/armbat/GuestUserAgent;->getDefaultUserAgent(Landroid/content/Context;)" +
                "Ljava/lang/String;",
            redirected.reference.toString(),
        )
        assertNull(GuestDex.redirect(call("getUserAgentString", emptyList()), false))

        val target = GuestUserAgent::class.java
            .getMethod("getDefaultUserAgent", android.content.Context::class.java)
        assertTrue(Modifier.isStatic(target.modifiers))
        assertEquals(String::class.java, target.returnType)
    }
}
