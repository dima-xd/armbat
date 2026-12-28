package dev.armbat

/**
 * Gangstar Rio: whether the player is on foot, from a heartbeat the patched
 * game bumps every frame its own analog stick is active (AnalogStick::update).
 * The floating stick only takes left-side touches while this is true, so the
 * vehicle steering controls receive their touches untouched.
 */
object OnFoot {
    private const val LIBRARY = "libgl2jni.so"
    private const val HEARTBEAT = 0x1086f14
    private const val STICK_RADIUS = 0x1086f18

    /** The game stick's full-tilt radius in pixels, published by the patched game. */
    @Volatile
    var stickRadius = 0
        private set

    @Volatile
    var active = true
        private set

    private var thread: Thread? = null

    @Synchronized
    fun start() {
        if (thread != null) return
        thread = Thread({
            var lastHud = 0
            var hudIdle = 0
            var lastDrawn = 0
            var drawnIdle = 9
            var reads = 0
            var last = 0
            while (!Thread.currentThread().isInterrupted) {
                val hud = runCatching { GuestNatives.rioVehicleBeat() }.getOrDefault(0)
                val vehicle = runCatching { GuestNatives.rioVehicle() }.getOrDefault(0)
                val now = hud
                if (hud != lastHud) hudIdle = 0 else hudIdle++
                lastHud = hud
                // The game's HUD reports the player's vehicle every frame: the
                // floating stick is on only while that report says "on foot".
                // No fresh report (menus, cutscenes, loading) also means off,
                // except before the first report ever arrives.
                active = when {
                    hud == 0 -> true
                    hudIdle >= 4 -> false
                    else -> vehicle == 0
                }
                val drawn = runCatching { GuestNatives.rioOnFootBeat() }.getOrDefault(0)
                if (drawn != lastDrawn) drawnIdle = 0 else drawnIdle++
                lastDrawn = drawn
                StickOverlay.rest(drawn != 0 && drawnIdle < 4 && vehicle == 0)         // the game's own stick is on the screen
                if (++reads % 100 == 0) {
                    ArmbatLog.i("RioStick", "onfoot=$active vehicle=0x${Integer.toHexString(vehicle)} hud=$hud")
                }
                last = now
                try {
                    Thread.sleep(50)
                } catch (_: InterruptedException) {
                    break
                }
            }
        }, "rio-onfoot").apply { isDaemon = true; start() }
    }
}
