package dev.armbat

import android.app.Activity
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.hardware.input.InputManager
import android.os.SystemClock
import android.view.Choreographer
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import java.io.File
import kotlin.math.abs
import kotlin.math.sqrt

/**
 * Controllers for Gangstar Rio: Xbox, PlayStation, Switch and plain Bluetooth or
 * USB pads, and handhelds with a pad built in.
 *
 * In play the sticks, triggers and buttons go straight into the game (see
 * tools/pad): analog walking, steering, gas and camera. The touch buttons are
 * hidden from the moment a pad is connected or used until the screen is touched.
 * In menus the left stick or the d-pad moves a pointer, A taps, B goes back and
 * the right stick scrolls.
 *
 * Select held for half a second (30 Dec, his wish), both sticks pressed together, or Start while Select is held, open the mod menu, which the pad then steers; its page
 * "Controller" has the speeds, dead zones and which button does what (PadMap, files/rio_pad.txt).
 *
 * Switched off by a file named rio_pad_off in the app's files folder.
 */
class GamepadBridge(
    private val activity: Activity,
    private val mods: () -> ModMenu?,
    private val back: () -> Boolean,
) {

    private companion object {
        const val A = PadMap.A; const val B = PadMap.B; const val X = PadMap.X; const val Y = PadMap.Y
        const val LB = PadMap.LB; const val RB = PadMap.RB; const val L3 = PadMap.L3; const val R3 = PadMap.R3
        const val UP = PadMap.UP; const val DOWN = PadMap.DOWN; const val LEFT = PadMap.LEFT; const val RIGHT = PadMap.RIGHT
        const val SELECT = PadMap.SELECT; const val START = PadMap.START; const val L2 = PadMap.L2; const val R2 = PadMap.R2
        const val DPAD = PadMap.DPAD
        const val TURN = 200f      // degrees a second at full stick, sideways
        const val TILT = 105f      // and up and down
    }

    private val offFile = File(activity.filesDir, "rio_pad_off")
    private val mapFile = File(activity.filesDir, "rio_pad.txt")
    private var off = offFile.exists()
    val map = PadMap(runCatching { mapFile.readText() }.getOrDefault(""))
    private var on = false
    /** A pad is in use: everything for fingers is hidden. */
    val active get() = on
    /** The next button goes here instead of into the game (mod menu > Controller); null = it was called off. */
    var listen: ((Int?) -> Unit)? = null
    /** The pad that spoke last, for its name and its motors. */
    private var pad: InputDevice? = null
    private var sticks = true
    private var play = 0
    private var keys = 0
    private var hat = 0
    private var lx = 0f; private var ly = 0f; private var rx = 0f; private var ry = 0f
    private var lt = 0f; private var rt = 0f
    private var ticking = false
    private var lastTick = 0L
    private var nextStep = 0L

    private val codes = mapOf(
        KeyEvent.KEYCODE_BUTTON_A to A, KeyEvent.KEYCODE_BUTTON_B to B,
        KeyEvent.KEYCODE_BUTTON_X to X, KeyEvent.KEYCODE_BUTTON_Y to Y,
        KeyEvent.KEYCODE_BUTTON_L1 to LB, KeyEvent.KEYCODE_BUTTON_R1 to RB,
        KeyEvent.KEYCODE_BUTTON_L2 to L2, KeyEvent.KEYCODE_BUTTON_R2 to R2,
        KeyEvent.KEYCODE_BUTTON_THUMBL to L3, KeyEvent.KEYCODE_BUTTON_THUMBR to R3,
        KeyEvent.KEYCODE_BUTTON_SELECT to SELECT, KeyEvent.KEYCODE_BUTTON_START to START,
        KeyEvent.KEYCODE_BUTTON_MODE to START, KeyEvent.KEYCODE_MENU to START,
        KeyEvent.KEYCODE_DPAD_UP to UP, KeyEvent.KEYCODE_DPAD_DOWN to DOWN,
        KeyEvent.KEYCODE_DPAD_LEFT to LEFT, KeyEvent.KEYCODE_DPAD_RIGHT to RIGHT,
        KeyEvent.KEYCODE_DPAD_CENTER to A, KeyEvent.KEYCODE_BACK to B,
        // Pads Android has no layout for number their buttons in the DirectInput order.
        KeyEvent.KEYCODE_BUTTON_1 to X, KeyEvent.KEYCODE_BUTTON_2 to A,
        KeyEvent.KEYCODE_BUTTON_3 to B, KeyEvent.KEYCODE_BUTTON_4 to Y,
        KeyEvent.KEYCODE_BUTTON_5 to LB, KeyEvent.KEYCODE_BUTTON_6 to RB,
        KeyEvent.KEYCODE_BUTTON_7 to L2, KeyEvent.KEYCODE_BUTTON_8 to R2,
        KeyEvent.KEYCODE_BUTTON_9 to SELECT, KeyEvent.KEYCODE_BUTTON_10 to START,
        KeyEvent.KEYCODE_BUTTON_11 to L3, KeyEvent.KEYCODE_BUTTON_12 to R3,
        // The third button of a row on six button pads
        KeyEvent.KEYCODE_BUTTON_C to R3, KeyEvent.KEYCODE_BUTTON_Z to L3,
    )

    /** Linux button numbers that Android gives no name on some devices (the d-pad of simple handhelds is 544 to 547; seen on the tablet, 30 Dec). */
    private val scans = mapOf(
        544 to UP, 545 to DOWN, 546 to LEFT, 547 to RIGHT, 304 to A, 305 to B, 307 to X, 308 to Y, 310 to LB, 311 to RB, 312 to L2, 313 to R2, 314 to SELECT, 315 to START, 316 to START, 317 to L3, 318 to R3,
    )

    private fun isPad(device: InputDevice?): Boolean = device != null && !device.isVirtual &&
        (device.supportsSource(InputDevice.SOURCE_GAMEPAD) || device.supportsSource(InputDevice.SOURCE_JOYSTICK))

    /** A whole pad that is part of the device (handhelds). Some phones report a fingerprint reader or a headset as one: those lack the four buttons. */
    private fun isHandheld(device: InputDevice?): Boolean = isPad(device) && !device!!.isExternal &&
        device.hasKeys(KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_Y).all { it } &&
        (device.getMotionRange(MotionEvent.AXIS_X) != null || device.getMotionRange(MotionEvent.AXIS_HAT_X) != null || device.hasKeys(KeyEvent.KEYCODE_DPAD_UP)[0])

    private fun know(device: InputDevice?) {
        if (device == null || device.id == pad?.id) return
        pad = device
        sticks = device.getMotionRange(MotionEvent.AXIS_X) != null && device.getMotionRange(MotionEvent.AXIS_Y) != null
        ArmbatLog.i("RioPad", "in use: ${device.name} (${device.vendorId}:${device.productId}) external=${device.isExternal} sticks=$sticks axes=" +
            device.motionRanges.joinToString(",") { "${MotionEvent.axisToString(it.axis).removePrefix("AXIS_")}(${it.min}..${it.max})" })
    }
    /** What the menu says is connected. */
    fun name(): String = InputDevice.getDeviceIds().map { InputDevice.getDevice(it) }.filter { isPad(it) }.let { all -> (all.firstOrNull { it?.id == pad?.id } ?: all.firstOrNull { it!!.isExternal || isHandheld(it) })?.name ?: "None" }

    fun save() { runCatching { mapFile.writeText(map.text()) }.onFailure { ArmbatLog.w("RioPad", "save: $it") } }
    val enabled get() = !off
    fun enable(yes: Boolean) {
        if (yes) { offFile.delete(); off = false; InputDevice.getDeviceIds().forEach { devices.onInputDeviceAdded(it) } }
        else { leave(); off = true; runCatching { offFile.writeText("1") } }
    }

    // ---- coming and going ----

    private val devices = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(id: Int) {
            val device = InputDevice.getDevice(id)
            if (off || !(isPad(device) && device!!.isExternal || isHandheld(device))) return
            know(device)
            if (started) android.widget.Toast.makeText(activity, "Controller connected" + (if (map[PadMap.HOLD] == 1f) ". Hold Select for the mod menu" else ""), android.widget.Toast.LENGTH_LONG).show()
            use()
        }
        override fun onInputDeviceChanged(id: Int) = Unit
        override fun onInputDeviceRemoved(id: Int) {
            if (on && InputDevice.getDeviceIds().none { isPad(InputDevice.getDevice(it)) }) {
                ArmbatLog.i("RioPad", "disconnected")
                leave()
            }
        }
    }

    fun start() {
        activity.getSystemService(InputManager::class.java)?.registerInputDeviceListener(devices, null)
        InputDevice.getDeviceIds().forEach { devices.onInputDeviceAdded(it) }
        started = true
    }
    private var started = false
    private val strange = HashSet<Int>()

    private fun use() {
        if (off) return
        on = true; StickOverlay.pad = true; pointerEnd = SystemClock.uptimeMillis() + 4000
        push()
        schedule()
    }

    /** The touch buttons come back. */
    private fun leave() {
        release()
        on = false; StickOverlay.pad = false
        push()
        hidePointer()
    }

    /** The activity goes away. */
    fun end() {
        runCatching { activity.getSystemService(InputManager::class.java)?.unregisterInputDeviceListener(devices) }
        hidePointer(); on = false; StickOverlay.pad = false
    }

    /** Lets go of everything, for when the game leaves the screen. */
    fun release() {
        keys = 0; hat = 0; pulse = 0; hold = false; mute = 0; combo = false
        lx = 0f; ly = 0f; rx = 0f; ry = 0f; lt = 0f; rt = 0f
        lift()
        if (on) push()
    }

    /** A touch by a real finger. */
    fun onTouch() {
        if (on && !sending && map[PadMap.STAY] == 0f) leave()
    }

    // ---- what the pad does ----

    fun onMotion(ev: MotionEvent): Boolean {
        if (off || !ev.isFromSource(InputDevice.SOURCE_CLASS_JOYSTICK) || ev.actionMasked != MotionEvent.ACTION_MOVE) return false
        val device = ev.device
        know(device)
        fun range(axis: Int) = device?.getMotionRange(axis, ev.source) ?: device?.getMotionRange(axis)
        fun has(axis: Int) = range(axis) != null
        // A trigger that rests at -1 says 0 until it has been touched once.
        fun pull(axis: Int): Float { val v = ev.getAxisValue(axis); return if ((range(axis)?.min ?: 0f) > -0.5f) v else if (v == 0f) 0f else (v + 1f) / 2f }
        val swap = map[PadMap.SWAP] == 1f
        val rxy = !has(MotionEvent.AXIS_Z) && has(MotionEvent.AXIS_RX)          // the right stick is on RX and RY
        val x1 = ev.getAxisValue(MotionEvent.AXIS_X); val y1 = ev.getAxisValue(MotionEvent.AXIS_Y)
        val x2 = ev.getAxisValue(if (rxy) MotionEvent.AXIS_RX else MotionEvent.AXIS_Z); val y2 = ev.getAxisValue(if (rxy) MotionEvent.AXIS_RY else MotionEvent.AXIS_RZ)
        map.move(if (swap) x2 else x1, if (swap) y2 else y1).let { lx = it[0]; ly = it[1] }
        map.look(if (swap) x1 else x2, if (swap) y1 else y2).let { rx = it[0]; ry = it[1] }
        var left = maxOf(pull(MotionEvent.AXIS_LTRIGGER), pull(MotionEvent.AXIS_BRAKE))
        var right = maxOf(pull(MotionEvent.AXIS_RTRIGGER), pull(MotionEvent.AXIS_GAS))
        // Some pads have their triggers on RX and RY.
        if (!rxy && has(MotionEvent.AXIS_RX) && has(MotionEvent.AXIS_RY) && !has(MotionEvent.AXIS_LTRIGGER) && !has(MotionEvent.AXIS_BRAKE) && !has(MotionEvent.AXIS_GAS)) {
            left = pull(MotionEvent.AXIS_RX); right = pull(MotionEvent.AXIS_RY)
        }
        lt = map.pull(left); rt = map.pull(right)
        val hx = ev.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hy = ev.getAxisValue(MotionEvent.AXIS_HAT_Y)
        val before = all()
        hat = (if (hx < -0.5f) LEFT else if (hx > 0.5f) RIGHT else 0) or (if (hy < -0.5f) UP else if (hy > 0.5f) DOWN else 0)
        if (!on && (lx != 0f || ly != 0f || rx != 0f || ry != 0f || lt > 0.2f || rt > 0.2f || hat != 0)) use()
        changed(before)
        return true
    }

    fun onKey(event: KeyEvent): Boolean {
        if (off || !isPad(event.device)) return false
        // Volume and power keys of a handheld share the pad's device on some models.
        val bit = map.placed(codes[event.keyCode] ?: scans[event.scanCode].takeIf { event.keyCode == KeyEvent.KEYCODE_UNKNOWN } ?: run {
            if (event.action == KeyEvent.ACTION_DOWN && strange.add(event.scanCode)) ArmbatLog.i("RioPad", "unknown button: ${KeyEvent.keyCodeToString(event.keyCode)} scan ${event.scanCode} on ${event.device?.name}")
            return false
        })
        if (event.keyCode == KeyEvent.KEYCODE_BACK && !event.isFromSource(InputDevice.SOURCE_GAMEPAD)) return false
        if (event.repeatCount != 0) return true
        know(event.device)
        if (!on) use()
        val before = all()
        keys = if (event.action == KeyEvent.ACTION_DOWN) keys or bit else keys and bit.inv()
        changed(before)
        return true
    }

    /** Buttons that are down, the triggers counted as buttons too. */
    private fun all(): Int = keys or hat or (if (lt > 0.4f) L2 else 0) or (if (rt > 0.4f) R2 else 0)

    /** Start and Select do their own thing when they are let go, so that both together can mean the mod menu. */
    private var combo = false
    /** Pressed for a menu: the game does not get them until they are let go (B closed the menu and he took cover, 30 Dec). */
    private var mute = 0
    private var pulse = 0; private var pulseEnd = 0L
    /** Select stays down: at `holdEnd` the mod menu opens. Let go before, it is the map. */
    private var hold = false; private var holdEnd = 0L
    private val seat get() = play and 6 != 0
    /** What the game is told: buttons through the choices of the menu. */
    private fun told(down: Int) = map.sends((down and (SELECT or START or mute).inv()) or (if (SystemClock.uptimeMillis() < pulseEnd) pulse else 0), seat)

    private fun changed(before: Int) {
        val now = all()
        val pressed = now and before.inv()
        val released = before and now.inv()
        val menu = mods()
        if (now and SELECT == 0 || pressed and SELECT.inv() != 0) hold = false                      // held alone, not on the way to something else
        else if (pressed == SELECT && now == SELECT && menu != null && listen == null && !menu.isOpen && !menu.inCamera && !menu.flying && map[PadMap.HOLD] == 1f) { hold = true; holdEnd = SystemClock.uptimeMillis() + 450 }
        mute = if (listen != null || play and 1 == 0 || menu != null && (menu.isOpen || menu.inCamera)) now else mute and now
        listen?.let { catch ->
            if (pressed and START != 0) { listen = null; combo = true; catch(null) }
            else PadMap.BUTTONS.firstOrNull { pressed and it != 0 }?.let { listen = null; if (it == SELECT) combo = true; catch(it) }
            push(); schedule()
            return
        }
        val both = pressed and (L3 or R3) != 0 && now and L3 != 0 && now and R3 != 0
        val chord = pressed and (START or SELECT) != 0 && now and START != 0 && now and SELECT != 0
        if (chord) combo = true
        if (menu != null && (both || chord)) {
            lift(); menu.toggleOpen(); push(); schedule()
            return
        }
        val alone = !combo
        if (now and (START or SELECT) == 0) combo = false
        if (menu != null && (menu.isOpen || menu.inCamera || menu.flying) && pressed and (START or SELECT) != 0) combo = true      // it was meant for the menu
        if (menu != null && menu.isOpen) {
            if (pressed and (B or START) != 0) menu.back() else menu.pad(
                (if (pressed and DOWN != 0) 1 else 0) - (if (pressed and UP != 0) 1 else 0),
                (if (pressed and (RB or RIGHT) != 0) 1 else 0) - (if (pressed and (LB or LEFT) != 0) 1 else 0),
                pressed and A != 0, pressed and X != 0,
            )
            push(); schedule()
            return
        }
        if (menu != null && menu.inCamera) {
            if (pressed and (B or START) != 0) menu.back()
            push(); schedule()
            return
        }
        if (menu != null && menu.flying) {
            if (pressed and B != 0) menu.back()
            push(); schedule()
            return
        }
        if (released and START != 0 && alone) back()
        if (released and SELECT != 0 && alone && play and 1 != 0) {
            // The map is the first page of the pause menu; the game's own button for it (15) does nothing (seen 30 Dec)
            if (map.sends(SELECT, seat) and SELECT != 0) back() else { pulse = SELECT; pulseEnd = SystemClock.uptimeMillis() + 90 }
        }
        val was = told(before); val tells = told(now)
        if (play and 1 != 0 && tells and was.inv() and SELECT != 0) back()                          // the map on another button
        if (play and 1 == 0) {
            if (pressed and B != 0) back()
            if (pressed and A != 0) touch(px, py)
            if (released and A != 0) lift()
        } else if (play and 6 == 0) {
            // Aim: a short tap on what is in the middle of the picture locks on or lets go.
            if (tells and was.inv() and PadMap.AIM != 0) touch(0.5f, 0.44f)
            if (was and tells.inv() and PadMap.AIM != 0) lift()
            // A door is open to him: the button for things opens it
            if (tells and was.inv() and X != 0) menu?.enterDoor()
        }
        push()
        schedule()
    }

    private fun push() {
        // Digital triggers count in full.
        val gas = if (keys and R2 != 0 && rt == 0f) 1f else rt
        val brake = if (keys and L2 != 0 && lt == 0f) 1f else lt
        // The d-pad as a stick: on pads without one, or where he asks for it
        val steps = map[PadMap.DMOVE] == 1f || map[PadMap.DMOVE] == 0f && !sticks
        val held = keys or hat
        var mx = lx; var my = ly
        if (steps && held and DPAD != 0 && lx == 0f && ly == 0f) {
            mx = (if (held and RIGHT != 0) 1f else 0f) - (if (held and LEFT != 0) 1f else 0f); my = (if (held and DOWN != 0) 1f else 0f) - (if (held and UP != 0) 1f else 0f)
            if (mx != 0f && my != 0f) { mx *= 0.7071f; my *= 0.7071f }
        }
        val menu = mods()
        val busy = menu != null && (menu.isOpen || menu.inCamera)      // the pad steers the menu or its camera, not the player
        if (busy && menu!!.inCamera) menu.fly(lx, ly, rx, ry, brake, gas)
        val quiet = listen != null
        val down = all() and (if (steps) DPAD.inv() else -1) and mute.inv()
        val flying = !busy && on && menu?.flying == true
        if (flying) menu!!.flyMe(lx, ly, brake, gas)
        play = runCatching {
            if (busy || quiet) GuestNatives.rioPad(on, 0f, 0f, 0f, 0f, 0f, 0f, 0)
            else if (flying) GuestNatives.rioPad(on, 0f, 0f, rx * TURN, ry * TILT, 0f, 0f, 0)
            else GuestNatives.rioPad(on, if (seat) map.steer(mx) else mx, my, rx * TURN, ry * TILT,
                if (seat) map.level(PadMap.BRAKE, down, true, if (mute and L2 != 0) 0f else lt, if (mute and R2 != 0) 0f else rt) else 0f,
                map.level(PadMap.GAS, down, seat, if (mute and L2 != 0) 0f else lt, if (mute and R2 != 0) 0f else rt), told(down) and 0xfff)
        }.getOrDefault(play)
    }

    // ---- the pointer in menus ----

    private var px = 0.5f
    private var py = 0.5f
    private var pointer: PointerView? = null
    private var scrolling = false
    private var pointerEnd = 0L

    /** In a window of its own: the game's picture lies over everything that is put into the activity's (nobody saw the pointer up to 30 Dec). */
    private class PointerView(context: Context) : View(context) {
        var x01 = 0.5f; var y01 = 0.5f
        private val r = 9f * resources.displayMetrics.density
        private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = 0xE0FFD000.toInt() }
        private val rim = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.BLACK; style = Paint.Style.STROKE; strokeWidth = 2f * resources.displayMetrics.density
        }
        override fun onDraw(canvas: Canvas) {
            canvas.drawCircle(x01 * width, y01 * height, r, fill)
            canvas.drawCircle(x01 * width, y01 * height, r, rim)
        }
    }

    private var pointerWindow: android.widget.PopupWindow? = null

    private fun showPointer() {
        val view = pointer ?: PointerView(activity).also { fresh ->
            runCatching {
                pointerWindow = android.widget.PopupWindow(fresh, ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT, false).apply {
                    isTouchable = false; isClippingEnabled = false
                    showAtLocation(activity.window.decorView, android.view.Gravity.TOP or android.view.Gravity.START, 0, 0)
                }
                pointer = fresh
            }.onFailure { return }                                          // the window is not there yet: the next picture tries again
        }
        if (view.x01 != px || view.y01 != py) { view.x01 = px; view.y01 = py; view.invalidate() }
    }

    private fun hidePointer() { runCatching { pointerWindow?.dismiss() }; pointerWindow = null; pointer = null }

    private fun schedule() {
        if (ticking || !on) return
        ticking = true
        lastTick = 0L
        Choreographer.getInstance().postFrameCallback(frame)
    }

    private val frame = object : Choreographer.FrameCallback {
        override fun doFrame(now: Long) {
            if (!on) { ticking = false; return }
            val dt = if (lastTick == 0L) 0f else ((now - lastTick) / 1e9f).coerceAtMost(0.05f)
            lastTick = now
            val was = play
            push()
            shake(now)
            val root = activity.window?.decorView
            val menu = mods()
            if (hold && menu != null && !menu.isOpen && SystemClock.uptimeMillis() >= holdEnd) {
                hold = false; combo = true                                            // letting it go is not the map any more
                lift(); menu.toggleOpen(); push()
            }
            if (menu != null && menu.isOpen) {
                hidePointer()
                val held = keys or hat
                val way = if (ly > 0.5f || held and DOWN != 0) 1 else if (ly < -0.5f || held and UP != 0) -1 else 0
                if (way == 0) nextStep = 0L else if (now >= nextStep) {
                    val first = nextStep == 0L
                    nextStep = now + (if (first) 350_000_000L else 130_000_000L)
                    if (!first || abs(ly) > 0.5f) menu.pad(way, 0, false, false)          // the d-pad's first step came with the press
                }
            } else if (root != null && root.width > 0) {
                if (play and 1 == 0) {
                    if (was and 1 != 0) { lift(); pointerEnd = SystemClock.uptimeMillis() + 4000 }
                    menu(root, dt)
                } else {
                    if (was and 1 == 0) { lift(); scrolling = false }
                    hidePointer()
                }
            }
            // Runs while a pad is in use: it is also how a menu opening is noticed.
            Choreographer.getInstance().postFrameCallback(this)
        }
    }

    // ---- the motors: a crash is what takes the speed away at once ----

    private val told = IntArray(12)
    private var fast = 0f; private var fastAt = 0L
    private fun shake(now: Long) {
        val much = map[PadMap.RUMBLE]
        if (much == 0f || now - fastAt < 50_000_000L) return
        val gone = now - fastAt > 250_000_000L; fastAt = now
        runCatching { GuestNatives.rioMenuInfo(told) }
        val speed = if (play and 2 != 0 && told[0] != 0) Float.fromBits(told[6]) else 0f
        val lost = fast - speed; fast = speed
        if (gone || lost < 3.5f || play and 2 == 0) return
        val strong = ((70 + lost * 12) * much).toInt().coerceIn(30, 255); val length = (90 + lost * 12).toLong().coerceAtMost(350)
        runCatching {
            if (android.os.Build.VERSION.SDK_INT < 31) {
                @Suppress("DEPRECATION")
                pad?.vibrator?.takeIf { it.hasVibrator() }?.vibrate(android.os.VibrationEffect.createOneShot(length, strong))
                return
            }
            val motors = pad?.vibratorManager ?: return
            if (motors.vibratorIds.isEmpty()) return
            motors.vibrate(android.os.CombinedVibration.createParallel(android.os.VibrationEffect.createOneShot(length, strong)))
        }
    }

    private fun menu(root: View, dt: Float) {
        val held = keys or hat
        var dx = lx * sqrt(abs(lx)) ; var dy = ly * sqrt(abs(ly))
        if (held and DPAD != 0) {
            if (held and LEFT != 0) dx = -0.45f
            if (held and RIGHT != 0) dx = 0.45f
            if (held and UP != 0) dy = -0.45f
            if (held and DOWN != 0) dy = 0.45f
        }
        if (dx != 0f || dy != 0f) {
            val fly = 0.75f * map[PadMap.POINTER]
            px = (px + dx * dt * fly).coerceIn(0.01f, 0.99f)
            py = (py + dy * dt * fly * root.width / root.height).coerceIn(0.01f, 0.99f)
            if (finger != null && !scrolling) move(px, py)
        }
        if (dx != 0f || dy != 0f || held != 0) pointerEnd = SystemClock.uptimeMillis() + 4000       // not in the picture all through a film scene
        if (SystemClock.uptimeMillis() < pointerEnd) showPointer() else hidePointer()
        if (rx != 0f || ry != 0f) {
            val f = finger
            if (f == null) { scrolling = true; touch(px, py) } else if (scrolling) {
                val x = f[0] - rx * dt * 0.9f
                val y = f[1] - ry * dt * 0.9f * root.width / root.height
                if (x < 0.02f || x > 0.98f || y < 0.02f || y > 0.98f) lift() else move(x, y)
            }
        } else if (scrolling) { scrolling = false; lift() }
    }

    // ---- one finger, sent through the window like a real touch ----

    private var finger: FloatArray? = null
    private var downTime = 0L
    private var sending = false

    private fun touch(x: Float, y: Float) {
        if (finger != null) lift()
        finger = floatArrayOf(x, y)
        downTime = SystemClock.uptimeMillis()
        send(MotionEvent.ACTION_DOWN)
    }

    private fun move(x: Float, y: Float) {
        finger?.let { it[0] = x; it[1] = y; send(MotionEvent.ACTION_MOVE) }
    }

    private fun lift() {
        if (finger == null) return
        send(MotionEvent.ACTION_UP)
        finger = null
    }

    private fun send(action: Int) {
        val f = finger ?: return
        val root = activity.window?.decorView ?: return
        val ev = MotionEvent.obtain(downTime, SystemClock.uptimeMillis(), action, f[0] * root.width, f[1] * root.height, 0)
        ev.source = InputDevice.SOURCE_TOUCHSCREEN
        sending = true
        runCatching { root.dispatchTouchEvent(ev) }
        sending = false
        ev.recycle()
    }
}
