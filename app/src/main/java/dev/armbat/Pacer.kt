package dev.armbat

/**
 * When a picture may leave, for a game that is held at a rate (30, 45, 60).
 *
 * Up to 1.0.3 this was a clock of our own beside the screen's: a picture could be handed over just before the screen's beat one time and just after it the next, and one that was 5 ms late cost a whole
 * beat ("even with 30 fps lock game stutters", issue 10, 31 Dec). Now it counts the screen's own beats. A picture is handed over on a beat and shown one beat later, so one that comes late still
 * arrives in time, and the next one makes up for it. files/rio_pace 0 = as before. No Android in here, so that PacerTest can run it.
 */
internal class Pacer {
    /** When this picture has to be handed over, and when the screen may show it (0 = at once). */
    var due = 0L; private set
    var show = 0L; private set

    /** The whole number of beats a picture stays, 0 = the rate does not fit the screen. */
    fun beats(period: Long, beat: Long): Int {
        if (beat <= 0L || period <= 0L) return 0
        val n = Math.round(period.toDouble() / beat).toInt()
        return if (n >= 1 && Math.abs(period - n * beat) < beat / 25 * n) n else 0
    }

    fun reset() { due = 0L; show = 0L }

    /** now: the picture is ready. phase: a moment at which the screen had a beat. */
    fun next(now: Long, period: Long, beat: Long, phase: Long) {
        val n = beats(period, beat)
        // A 60 Hz callback can coexist with faster swaps (e.g. after a
        // refresh switch). Keep a software deadline even at one beat.
        if (n <= 1) {
            due = if (due == 0L) now else maxOf(due + period, now)
            show = 0L
            return
        }
        val lead = beat / 8                                                      // just after a beat, never on it
        fun grid(t: Long) = phase + lead + Math.floorDiv(t - phase - lead, beat) * beat
        var at = if (due == 0L) grid(now) + beat else grid(due + n * beat + beat / 2)
        if (at < now - beat + beat / 4) at = grid(now) + (if (due == 0L) 0 else beat)       // too late for its beat: start again from here
        due = at; show = at - lead + beat + beat / 2                             // the beat after the next one; half a beat before it, so that it is not missed by a hair
    }
}
