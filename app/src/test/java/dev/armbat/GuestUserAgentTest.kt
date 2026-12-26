package dev.armbat

import java.util.concurrent.CountDownLatch
import java.util.concurrent.FutureTask
import kotlin.concurrent.thread
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Test

class GuestUserAgentTest {
    private fun start(call: FutureTask<String>) = call.also { thread(isDaemon = true) { it.run() } }

    @Test(timeout = 10_000)
    fun givesUpWhenTheThreadWaitsForTheCallersLock() {
        val lock = Any()
        val done = CountDownLatch(1)
        synchronized(lock) {
            val main = thread(isDaemon = true) { synchronized(lock) { done.countDown() } }
            val call = start(FutureTask { done.await(); "agent" })
            assertNull(awaitUnlessStuck(call, main, 200))
        }
        done.await()
    }

    @Test(timeout = 10_000)
    fun waitsForAThreadThatIsOnlyBusy() {
        val busy = thread(isDaemon = true) { Thread.sleep(5_000) }
        val call = start(FutureTask { Thread.sleep(600); "agent" })
        assertEquals("agent", awaitUnlessStuck(call, busy, 200))
    }

    @Test(timeout = 10_000)
    fun passesTheErrorOn() {
        val call = start(FutureTask { throw IllegalStateException("no web view") })
        assertThrows(IllegalStateException::class.java) { awaitUnlessStuck(call, Thread.currentThread(), 200) }
    }
}
