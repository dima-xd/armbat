package dev.armbat

import org.junit.Assert.assertTrue
import org.junit.Test

/** A screen of 60 beats a second and pictures that take 20 ms, now and then more. How long does each stay on the screen? */
class PacerTest {
    private val beat = 16_666_667L

    /** Answers how often a picture stayed on the screen for another number of beats than the one before. */
    fun uneven(period: Long, new: Boolean, late: Long, work: (Int) -> Long, screen: Long = beat): Int {
        val pacer = Pacer(); var now = 3_000_000L; var last = -1L; var stay = -1L; var changes = 0; val random = java.util.Random(1)
        for (i in 0 until 3000) {
            now += work(i) + (if (i % 100 == 99) late else 0L)
            pacer.next(now, period, if (new) screen else 0L, 0L)
            now = maxOf(now, pacer.due + 60_000L + random.nextInt(900_000))      // the system wakes us a little late
            val ready = maxOf(now + 5_000_000L, pacer.show)                      // the graphics chip needs 5 ms more
            val shown = maxOf(-Math.floorDiv(-ready, screen), last + 1)
            if (i > 50 && last >= 0) { if (stay >= 0 && shown - last != stay) changes++; stay = shown - last }
            last = shown
        }
        return changes
    }

    @Test fun thirty() {
        val steady = { i: Int -> 18_000_000L + i % 7 * 500_000L }
        assertTrue(uneven(33_333_333L, true, 0L, steady) == 0)
        assertTrue("late by 20 ms", uneven(33_333_333L, true, 20_000_000L, steady) == 0)
        assertTrue("late by 50 ms only itself", uneven(33_333_333L, true, 50_000_000L, steady) <= 90)
        assertTrue(uneven(33_333_333L, false, 20_000_000L, steady) > 30)
    }

    @Test fun fastSwapsWithStaleRefresh() {
        val p = Pacer()
        val period = 16_666_666L
        var now = 1_000_000_000L
        for (screen in listOf(beat, 8_333_333L, beat)) {
            val start = now
            repeat(120) {
                p.next(now + 11_200_000L, period, screen, 0L)
                now = maxOf(now + 11_200_000L, p.due)
            }
            assertTrue("60 fps with beat $screen", now - start in 119 * period..121 * period)
        }
        now += 500_000_000L
        p.next(now, period, beat, 0L)
        assertTrue(p.due == now)
        p.next(now + 1L, period, beat, 0L)
        assertTrue(p.due == now + period)
    }

    @Test fun others() {
        val p = Pacer()
        assertTrue(p.beats(33_333_333L, beat) == 2); assertTrue(p.beats(16_666_666L, beat) == 1); assertTrue(p.beats(22_222_222L, beat) == 0)
        assertTrue(p.beats(16_666_666L, 8_333_333L) == 2); assertTrue(p.beats(22_222_222L, 11_111_111L) == 2); assertTrue(p.beats(16_666_666L, 11_111_111L) == 0)
        assertTrue(uneven(16_666_666L, true, 0L, { 6_000_000L }, 8_333_333L) == 0)
    }
}
