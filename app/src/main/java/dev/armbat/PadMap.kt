package dev.armbat

import kotlin.math.abs
import kotlin.math.pow
import kotlin.math.sign
import kotlin.math.sqrt

/**
 * What can be chosen about the controller: which button does what, how fast the camera turns, dead zones, and so on.
 * Kept in files/rio_pad.txt, "name value" a line; what is not in there is as made. Nothing of Android in here, so it is
 * tested on a PC (tools/padmap in the private repo).
 */
class PadMap(text: String = "") {

    /** Something the game can be told. `made` = the buttons it has at first, `sends` = what the game library understands (tools/pad/pad.c). */
    class Action(val id: String, val name: String, val made: Int, val sends: Int)

    /** Numbers and switches. `made` = as delivered, `steps` = what the menu offers. */
    class Option(val id: String, val name: String, val made: Float, val steps: List<Pair<String, Float>>)

    companion object {
        const val A = 1; const val B = 2; const val X = 4; const val Y = 8
        const val LB = 16; const val RB = 32; const val L3 = 64; const val R3 = 128
        const val UP = 256; const val DOWN = 512; const val LEFT = 1024; const val RIGHT = 2048
        const val SELECT = 4096
        const val START = 1 shl 16; const val L2 = 1 shl 17; const val R2 = 1 shl 18
        const val DPAD = UP or DOWN or LEFT or RIGHT
        // Not buttons of the game's own list: they are analog, or done by the app
        const val GAS = 1 shl 20; const val BRAKE = 1 shl 21; const val AIM = 1 shl 22

        val FOOT = listOf(
            Action("shoot", "Shoot, hit", R2, GAS), Action("aim", "Aim, lock on", L2, AIM), Action("sprint", "Sprint", A or L3, A),
            Action("cover", "Take cover, get up", B, B), Action("use", "Reload, pick up, door", X, X), Action("enter", "Get in a vehicle", Y, Y),
            Action("grenade", "Grenade", RB, RB), Action("next", "Next weapon", LB or RIGHT, LB), Action("last", "Last weapon", LEFT, LEFT), Action("map", "Map", SELECT, SELECT),
        )
        val CAR = listOf(
            Action("gas", "Gas", R2 or A, GAS), Action("brake", "Brake, reverse", L2 or B, BRAKE), Action("fire", "Shoot", RB, RB), Action("nitro", "Nitro", X, X),
            Action("leave", "Get out", Y, Y), Action("throw", "Grenade", R3, R3), Action("gun", "Next weapon", LB or RIGHT, LB), Action("gunback", "Last weapon", LEFT, LEFT),
            Action("radio", "Radio", UP or L3, UP), Action("carmap", "Map", SELECT, SELECT),
        )
        private fun percent(vararg v: Int) = v.map { "$it %" to it / 100f }
        val CAMX = Option("camx", "Camera left and right", 1f, percent(30, 50, 70, 85, 100, 115, 130, 150, 175, 200, 250, 300))
        val CAMY = Option("camy", "Camera up and down", 1f, percent(30, 50, 70, 85, 100, 115, 130, 150, 175, 200, 250, 300))
        val INVERT = Option("invert", "Invert up and down", 0f, listOf("OFF" to 0f, "ON" to 1f))
        val CURVE = Option("curve", "Camera feel", 1f, listOf("Even" to 0f, "Normal" to 1f, "Fine in the middle" to 2f))
        val STEER = Option("steer", "Steering", 1f, listOf("Very soft" to 0.5f, "Soft" to 0.75f, "Normal" to 1f, "Direct" to 1.4f, "Very direct" to 2f))
        val DEADL = Option("deadl", "Left stick dead zone", 0.16f, percent(2, 5, 8, 12, 16, 20, 25, 30, 40))
        val DEADR = Option("deadr", "Right stick dead zone", 0.16f, percent(2, 5, 8, 12, 16, 20, 25, 30, 40))
        val TRIGGER = Option("trigger", "Triggers react", 0.06f, listOf("At once" to 0.02f, "Normal" to 0.06f, "Later" to 0.2f, "Late" to 0.4f))
        val LAYOUT = Option("layout", "Nintendo A/B, X/Y", 0f, listOf("OFF" to 0f, "ON" to 1f))
        val SWAP = Option("swap", "Swap the sticks", 0f, listOf("OFF" to 0f, "ON" to 1f))
        val DMOVE = Option("dmove", "D-pad as the stick", 0f, listOf("Auto" to 0f, "Always" to 1f, "Never" to 2f))
        val STAY = Option("stay", "Touch buttons come back", 0f, listOf("When touched" to 0f, "Never" to 1f))
        val RUMBLE = Option("rumble", "Vibration in crashes", 1f, listOf("OFF" to 0f, "Light" to 0.5f, "Normal" to 1f, "Strong" to 1.6f))
        val POINTER = Option("pointer", "Pointer in menus", 1f, percent(50, 75, 100, 125, 150, 200))
        val HOLD = Option("hold", "Hold Select: mod menu", 1f, listOf("OFF" to 0f, "ON" to 1f))
        val OPTIONS = listOf(HOLD, CAMX, CAMY, INVERT, CURVE, STEER, DEADL, DEADR, TRIGGER, LAYOUT, SWAP, DMOVE, STAY, RUMBLE, POINTER)

        /** In the order a list shows them. */
        val BUTTONS = listOf(A, B, X, Y, LB, RB, L2, R2, L3, R3, UP, DOWN, LEFT, RIGHT, SELECT)
        fun buttonName(bit: Int, nintendo: Boolean = false): String = when (bit) {
            A -> if (nintendo) "B" else "A / ✕"; B -> if (nintendo) "A" else "B / ○"; X -> if (nintendo) "Y" else "X / □"; Y -> if (nintendo) "X" else "Y / △"
            LB -> "L1"; RB -> "R1"; L2 -> "L2"; R2 -> "R2"; L3 -> "Left stick in"; R3 -> "Right stick in"
            UP -> "D-pad up"; DOWN -> "D-pad down"; LEFT -> "D-pad left"; RIGHT -> "D-pad right"; SELECT -> "Select"; START -> "Start"; else -> "?"
        }
    }

    private val values = HashMap<String, Float>()
    private val buttons = HashMap<String, Int>()

    init {
        for (line in text.lines()) {
            val p = line.trim().split(' '); if (p.size != 2) continue
            val o = OPTIONS.firstOrNull { it.id == p[0] }
            if (o != null) { p[1].toFloatOrNull()?.takeIf { it.isFinite() && it >= 0f && it <= 5f }?.let { values[o.id] = it }; continue }
            if ((FOOT + CAR).any { it.id == p[0] }) p[1].toIntOrNull()?.let { buttons[p[0]] = it and BUTTONS.sum() }
        }
    }

    fun text(): String = (values.map { "${it.key} ${it.value}" } + buttons.map { "${it.key} ${it.value}" }).sorted().joinToString("\n", postfix = "\n")

    operator fun get(o: Option): Float = values[o.id] ?: o.made
    operator fun set(o: Option, v: Float) { if (v == o.made) values.remove(o.id) else values[o.id] = v }
    /** Which step the menu shows; the nearest one for a number from somewhere else. */
    fun step(o: Option): Int = o.steps.indices.minByOrNull { abs(o.steps[it].second - this[o]) } ?: 0
    fun turn(o: Option, by: Int = 1) { set(o, o.steps[(step(o) + by + o.steps.size) % o.steps.size].second) }

    fun held(a: Action): Int = buttons[a.id] ?: a.made
    fun name(a: Action): String { val n = this[LAYOUT] == 1f; return BUTTONS.filter { held(a) and it != 0 }.joinToString(" or ") { buttonName(it, n) }.ifEmpty { "None" } }

    /** The button goes to this action. Whoever had it as the only one gets the button this action had, so nothing is ever left without one. */
    fun assign(list: List<Action>, a: Action, button: Int) {
        val had = held(a)
        for (other in list) {
            if (other === a) continue
            val h = held(other); if (h and button == 0) continue
            val rest = h and button.inv()
            val spare = BUTTONS.firstOrNull { had and it != 0 && it != button } ?: 0
            store(other, if (rest != 0) rest else spare)
        }
        store(a, button)
    }
    private fun store(a: Action, v: Int) { if (v == a.made) buttons.remove(a.id) else buttons[a.id] = v }
    fun buttonsAsMade() = buttons.clear()
    fun allAsMade() { buttons.clear(); values.clear() }

    /** Buttons that are down -> what the game is told. D-pad directions nobody uses go through as they are. */
    fun sends(down: Int, seat: Boolean): Int {
        val list = if (seat) CAR else FOOT
        var out = 0; var used = 0
        for (a in list) { val h = held(a); used = used or h; if (down and h != 0) out = out or a.sends }
        return out or (down and DPAD and used.inv())
    }
    /** How far gas, brake or trigger is pressed: the analog trigger if it has that job, a button in full. */
    fun level(sends: Int, down: Int, seat: Boolean, lt: Float, rt: Float): Float {
        var v = 0f
        for (a in if (seat) CAR else FOOT) {
            if (a.sends != sends) continue
            val h = held(a)
            if (h and L2 != 0) v = maxOf(v, if (lt > 0f) lt else if (down and L2 != 0) 1f else 0f)
            if (h and R2 != 0) v = maxOf(v, if (rt > 0f) rt else if (down and R2 != 0) 1f else 0f)
            if (down and h and (L2 or R2).inv() != 0) v = 1f
        }
        return v
    }

    /** Nintendo pads and many handhelds have A at the right and B below. Where Android reports the letters, they change places, so that what lies below does what A does elsewhere. */
    fun placed(bit: Int): Int = if (this[LAYOUT] != 1f) bit else when (bit) { A -> B; B -> A; X -> Y; Y -> X; else -> bit }

    /** Dead zone in the middle, full from 96 % on. */
    private fun zone(x: Float, y: Float, dead: Float): FloatArray {
        val m = sqrt(x * x + y * y)
        if (m <= dead || m == 0f) return floatArrayOf(0f, 0f)
        val k = ((m - dead) / (0.96f - dead)).coerceIn(0f, 1f) / m
        return floatArrayOf(x * k, y * k)
    }
    fun move(x: Float, y: Float) = zone(x, y, this[DEADL])
    /** Right stick -> -1..1 times the speeds; the caller multiplies by degrees a second. */
    fun look(x: Float, y: Float): FloatArray {
        val v = zone(x, y, this[DEADR]); val m = sqrt(v[0] * v[0] + v[1] * v[1])
        val k = when (this[CURVE]) { 0f -> 1f; 2f -> 0.12f + 0.88f * m * m; else -> 0.35f + 0.65f * m }
        return floatArrayOf(v[0] * k * this[CAMX], v[1] * k * this[CAMY] * (if (this[INVERT] == 1f) -1f else 1f))
    }
    /** Full lock stays full lock; what changes is how much half a stick does. */
    fun steer(x: Float): Float = sign(x) * abs(x).coerceAtMost(1f).pow(1f / this[STEER])
    fun pull(v: Float): Float { val t = this[TRIGGER]; return if (v <= t) 0f else ((v - t) / (1f - t)).coerceIn(0f, 1f) }
}
