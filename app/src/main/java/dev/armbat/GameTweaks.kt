package dev.armbat

import android.view.MotionEvent

/**
 * Per-game tuning that lives in the container, so the game's own code stays
 * untouched.
 *
 * A profile is chosen by package name. A game with no profile runs exactly as
 * before: no touch is rewritten and the JIT keeps its accurate floating point.
 */
object GameTweaks {
    data class Profile(
        /** Where the look-around area starts, as a fraction of the guest's width. */
        val lookZoneStart: Float,
        /** How much further the camera turns for the same finger movement. */
        val lookGain: Float,
        /** 0 = raw movement, closer to 1 = smoother but slightly laggier. */
        val lookSmoothing: Float,
        /** Trade exact NaN/rounding behaviour for faster floating point in the JIT. */
        val fastFloat: Boolean,
        /** GPU name the game is told (picks its quality profile), or null for the real one. */
        val glRenderer: String? = null,
        val glVendor: String? = null,
        /** Anisotropic filtering level forced on mipmapped textures (0 = off). */
        val anisotropy: Int = 0,
        /** Answer glGetError without a driver round trip (threaded-driver stalls). */
        val skipGlError: Boolean = false,
        /** Run the JIT without cycle counting (faster; no diagnostic samples). */
        val noCycleCounting: Boolean = false,
        /**
         * Floating stick: a touch anywhere in the lower-left movement zone is
         * moved so it lands on the game's stick centre (fractions of the guest
         * size), and its drag is kept relative to where the finger went down.
         */
        val stickCentreX: Float = -1f,
        /** Smooth/amplify drags in the look area. Off = the game gets the finger as-is. */
        val lookTuning: Boolean = true,
        val stickCentreY: Float = -1f,
        /** Top of the movement zone, as a fraction of height. */
        val stickZoneTop: Float = 0f,
        /** Top-left corner left alone (the minimap): width and height fractions. */
        val stickExcludeW: Float = 0.13f,
        val stickExcludeH: Float = 0.20f,
    )

    private val profiles = mapOf(
        // Gangstar Rio: City of Saints. Left half is the movement stick; a drag
        // on the right half turns the camera, and the buttons there are taps,
        // which the look tuner leaves where they are.
        "com.gameloft.android.ANMP.GloftG4HM" to Profile(
            lookZoneStart = 0.44f,
            lookGain = 1.6f,
            // Lower than before: the old 0.35 added visible lag to every turn.
            lookSmoothing = 0.12f,
            fastFloat = true,
            // The game's top tablet tier (A_TabletAUltra) is matched by this GPU.
            glRenderer = "PowerVR SGX 544MP3",
            glVendor = "Imagination Technologies",
            anisotropy = 16,
            skipGlError = true,
            noCycleCounting = true,
            // Raw camera: the amplified finger hit the screen edge and the
            // camera stopped dead when turning right.
            lookTuning = false,
            // Floating stick drawn by the wrapper (instant, stays where the
            // finger lands). Only while the game's own stick is active, i.e. on
            // foot: the game bumps a heartbeat that OnFoot watches, so vehicle
            // controls on the left get their touches untouched.
            stickCentreX = 0.13f,
            stickCentreY = 0.80f,
            stickZoneTop = 0.12f,
        ),
    )

    fun forPackage(packageName: String?): Profile? = packageName?.let { profiles[it] }
}

/**
 * Rewrites drags that start in the look-around area: each movement is smoothed
 * and multiplied before the game sees it. A pointer that goes down and up
 * without moving keeps its exact position, so on-screen buttons still work.
 *
 * Works in the guest's own pixels, on an event already mapped into them.
 */
class LookTuner(private val profile: GameTweaks.Profile) {
    private class Track(var lastX: Float, var lastY: Float, var outX: Float, var outY: Float) {
        var velX = 0f
        var velY = 0f
    }

    private val tracks = HashMap<Int, Track>()

    /** Floating-stick pointers: the offset that moves each onto the stick centre. */
    private val sticks = HashMap<Int, FloatArray>()

    /** Where each stick finger first landed, in guest pixels (the overlay's ring). */
    private val stickBase = HashMap<Int, FloatArray>()
    private var downLogs = 0

    /** Stick shown at (baseX, baseY) with the finger at (x, y), guest pixels. */
    var onStick: ((Float, Float, Float, Float) -> Unit)? = null

    /** Whether a left-side drag may become the stick right now (on foot). */
    var stickGate: () -> Boolean = { true }

    /** No stick finger left on the screen. */
    var onStickEnd: (() -> Unit)? = null

    private fun stickEnded() {
        if (sticks.isEmpty()) {
            stickBase.clear()
            onStickEnd?.invoke()
        }
    }

    /**
     * A short tap on the left: the game saw it on the stick, where it does nothing. It is
     * given again where the finger was, so a menu or a question on that side still answers.
     */
    private var tap: FloatArray? = null
    fun takeTap(): FloatArray? = tap.also { tap = null }

    private class Landing(val at: Long) { var moved = false }
    private val landings = HashMap<Int, Landing>()

    private fun lifted(id: Int, ev: MotionEvent) {
        val landing = landings.remove(id) ?: return
        val base = stickBase[id] ?: return
        if (ev.actionMasked == MotionEvent.ACTION_UP && !landing.moved && ev.eventTime - landing.at < 260) tap = floatArrayOf(base[0], base[1])
    }

    /**
     * Returns a new event with tuned positions, or null when nothing changed
     * (the caller then keeps using its own event). The caller recycles a
     * returned event.
     */
    fun apply(ev: MotionEvent, width: Int, height: Int): MotionEvent? {
        val action = ev.actionMasked
        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                if (action == MotionEvent.ACTION_DOWN) {
                    tracks.clear()
                    sticks.clear()
                    landings.clear()
                    stickBase.clear()
                }
                val index = ev.actionIndex
                val x = ev.getX(index)
                val y = ev.getY(index)
                if (x < width * profile.lookZoneStart && downLogs < 60) {
                    downLogs++
                    val why = when {
                        profile.stickCentreX < 0f -> "no-stick-profile"
                        !stickGate() -> "gated(not on foot)"
                        y < height * profile.stickZoneTop -> "above-zone"
                        x < width * profile.stickExcludeW && y < height * profile.stickExcludeH -> "excluded"
                        else -> "stick"
                    }
                    ArmbatLog.i("RioStick", String.format(java.util.Locale.US,
                        "down %.0f,%.0f of %dx%d -> %s (gameRadius=%d)", x, y, width, height, why, OnFoot.stickRadius))
                }
                if (x >= width * profile.lookZoneStart) {
                    if (profile.lookTuning) tracks[ev.getPointerId(index)] = Track(x, y, x, y)
                } else if (profile.stickCentreX >= 0f && stickGate() && y >= height * profile.stickZoneTop &&
                    !(x < width * profile.stickExcludeW && y < height * profile.stickExcludeH)
                ) {
                    // Anywhere on the left is the stick, from the first moment. Up to build 115 the game first got
                    // the finger where it landed and only after a short drag on the stick: it took the jump between
                    // the two as a drag of the camera (his live test of 28 Dec: "it moves my camera down").
                    val id = ev.getPointerId(index)
                    if (sticks.isEmpty()) {
                        sticks[id] = floatArrayOf(0f, 0f); stickBase[id] = floatArrayOf(x, y); landings[id] = Landing(ev.eventTime)
                    }
                }
            }
            MotionEvent.ACTION_CANCEL -> {
                tracks.clear()
                sticks.clear()
                landings.clear()
                stickEnded()
                return null
            }
        }
        if (tracks.isEmpty() && sticks.isEmpty()) {
            clearEnded(ev)
            return null
        }

        val count = ev.pointerCount
        val properties = Array(count) { MotionEvent.PointerProperties() }
        val coords = Array(count) { MotionEvent.PointerCoords() }
        for (i in 0 until count) ev.getPointerProperties(i, properties[i])

        // Historical samples first, in order, so a fast swipe is tuned step by
        // step rather than as one jump.
        var batched: MotionEvent? = null
        for (h in 0 until ev.historySize) {
            for (i in 0 until count) {
                ev.getHistoricalPointerCoords(i, h, coords[i])
                tune(properties[i].id, coords[i], width, height)
            }
            if (batched == null) {
                batched = MotionEvent.obtain(
                    ev.downTime, ev.getHistoricalEventTime(h), ev.action, count,
                    properties, coords, ev.metaState, ev.buttonState,
                    ev.xPrecision, ev.yPrecision, ev.deviceId, ev.edgeFlags,
                    ev.source, ev.flags,
                )
            } else {
                batched.addBatch(ev.getHistoricalEventTime(h), coords, ev.metaState)
            }
        }
        for (i in 0 until count) {
            ev.getPointerCoords(i, coords[i])
            tune(properties[i].id, coords[i], width, height)
        }
        val out = if (batched == null) {
            MotionEvent.obtain(
                ev.downTime, ev.eventTime, ev.action, count, properties, coords,
                ev.metaState, ev.buttonState, ev.xPrecision, ev.yPrecision,
                ev.deviceId, ev.edgeFlags, ev.source, ev.flags,
            )
        } else {
            batched.addBatch(ev.eventTime, coords, ev.metaState)
            batched
        }

        when (action) {
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> clearEnded(ev)
        }
        return out
    }

    private fun clearEnded(ev: MotionEvent) {
        when (ev.actionMasked) {
            MotionEvent.ACTION_UP -> {
                lifted(ev.getPointerId(ev.actionIndex), ev)
                tracks.clear()
                sticks.clear()
                landings.clear()
                stickEnded()
            }
            MotionEvent.ACTION_POINTER_UP -> {
                val id = ev.getPointerId(ev.actionIndex)
                tracks.remove(id)
                sticks.remove(id)
                landings.remove(id)
                stickBase.remove(id)
                stickEnded()
            }
        }
    }

    /**
     * The finger's travel from where it landed, scaled so the edge of the drawn
     * ring is the game stick's full tilt: the game clamps at its own (small)
     * radius, so without this the stick maxed out after a short drag and the
     * rest of the ring did nothing.
     */
    private fun mapStick(id: Int, c: MotionEvent.PointerCoords, width: Int, height: Int) {
        val base = stickBase[id]
        val cx = width * profile.stickCentreX
        val cy = height * profile.stickCentreY
        if (base == null) return
        var dx = c.x - base[0]
        var dy = c.y - base[1]
        val ring = minOf(width, height) * STICK_RING_FRACTION
        val game = OnFoot.stickRadius.toFloat()
        if (game > 4f && ring > 1f) {
            val gain = game / ring
            dx *= gain
            dy *= gain
            val len = kotlin.math.sqrt(dx * dx + dy * dy)
            val cap = game * 0.98f
            if (len > cap) {
                dx = dx / len * cap
                dy = dy / len * cap
            }
        }
        c.x = (cx + dx).coerceIn(0f, width - 1f)
        c.y = (cy + dy).coerceIn(0f, height - 1f)
    }

    private fun tune(id: Int, c: MotionEvent.PointerCoords, width: Int, height: Int) {
        val stick = sticks[id]
        if (stick != null) {
            stickBase[id]?.let { base ->
                val dx = c.x - base[0]; val dy = c.y - base[1]; val slop = width * 0.012f
                if (dx * dx + dy * dy > slop * slop) landings[id]?.moved = true
                onStick?.invoke(base[0], base[1], c.x, c.y)
            }
            mapStick(id, c, width, height)
            return
        }
        val t = tracks[id] ?: return
        val dx = c.x - t.lastX
        val dy = c.y - t.lastY
        t.lastX = c.x
        t.lastY = c.y
        // Exponential smoothing of each step: the total distance is kept, the
        // jitter of a finger on glass is not.
        val keep = profile.lookSmoothing
        t.velX = t.velX * keep + dx * (1f - keep)
        t.velY = t.velY * keep + dy * (1f - keep)
        t.outX = (t.outX + t.velX * profile.lookGain).coerceIn(0f, width - 1f)
        t.outY = (t.outY + t.velY * profile.lookGain).coerceIn(0f, height - 1f)
        c.x = t.outX
        c.y = t.outY
    }
}

/** Drawn stick ring radius as a share of the screen's short side (shared with StickOverlay). */
const val STICK_RING_FRACTION = 0.09f
