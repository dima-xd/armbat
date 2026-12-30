package dev.armbat

import kotlin.math.roundToInt
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.ColorMatrix
import android.graphics.ColorMatrixColorFilter
import android.graphics.Paint
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.LinearLayout
import android.widget.PopupWindow
import android.widget.ScrollView
import android.widget.TextView
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.util.Locale

/**
 * The mod menu of Gangstar Rio: one small black panel with a short list. The game runs on
 * behind it and keeps its own touch controls beside it (the window never takes the focus, so
 * the game does not open its pause menu either). What a line does happens inside the game
 * (tools/mod/mod.c): the menu only sends numbers. Every switch starts off after a launch.
 */
class ModMenu(private val activity: Activity, private val host: Host) {

    /** What the menu needs from the activity around it. */
    interface Host {
        fun toast(text: String)
        fun tune(line: String)
        fun restart()
        fun shareLog()
        fun screenTests()
        fun frameRate(rate: Int?)
    }

    private companion object {
        const val GOD = 1; const val AMMO = 2; const val CASH = 4; const val LOCKW = 8; const val NOCOPS = 16; const val TOUGH = 32
        const val NITRO = 64; const val STOP = 128; const val FREECAM = 256; const val NOHUD = 512; const val HIDDEN = 1024
        const val FROZEN = 2048; const val FPS = 4096; const val GUARDGOD = 8192
        const val NOCLIP = 1 shl 14; const val FIELD = 1 shl 15; const val AURA = 1 shl 16; const val TURBO = 1 shl 17
        const val EMPTY = 1 shl 18; const val BOMBS = 1 shl 19; const val TORNADO = 1 shl 20; const val STILL = 1 shl 21
        const val FIREWORKS = 1 shl 22; const val MAGNET = 1 shl 23
        // What a person is told to be (enum in mod.c).
        const val PLAIN = 0; const val FRIEND = 1; const val ENEMY = 2; const val SCARED = 3; const val ZOMBIE = 4; const val DOWN = 5
        const val FIRE = 6; const val DEAD = 7; const val RIOT = 20; const val CLEAR = 21
        val KEEP = setOf("Max bodyguards", "They are", "Armed with", "How many", "Fly speed", "Formation")
        const val GREEN = 0xFF22C51E.toInt(); const val PANEL = 0xE6000000.toInt(); const val DARK = 0xFF101010.toInt()
        const val DIM = 0xFF9A9A9A.toInt(); const val RED = 0xFFFF3B30.toInt()
        val LOOKS = listOf("Low", "Medium", "High", "Max", "Auto", "Vanilla HD", "Original 2011"); const val AUTO = 4; const val HD = 5
        /** ModMenu.atStart() as the running game found it; belongs to the process, not to the activity. */
        var startState: String? = null
    }

    /** One line. value: what stands at the right; null = an arrow (page) or nothing (does something). */
    private class Item(
        val icon: String, val name: String, val page: Page? = null, val value: (() -> String)? = null,
        val red: Boolean = false, val ask: Boolean = false, val head: Boolean = false, val run: () -> Unit = {},
    )
    /** A line of small capitals between groups; it cannot be chosen. */
    private fun head(name: String) = Item("", name, head = true)
    private class Page(val icon: String, val name: String, val items: () -> List<Item>) { var at = 0 }

    private val prefs = activity.getSharedPreferences("rio_menu", Context.MODE_PRIVATE)
    private val density = activity.resources.displayMetrics.density
    private val ui = Handler(Looper.getMainLooper())
    private fun dp(v: Int) = (v * density * prefs.getFloat("size2", 1f)).toInt()

    private var on = 0
    private var run = 1f; private var slow = 1f; private var clock = 1f
    private var move = floatArrayOf(0f, 0f, 0f); private var look = floatArrayOf(0f, 0f)
    private val picked = HashMap<String, Int>()
    private var guardLimit = 24
    private var mood = PLAIN.toFloat(); private var gun = 0; private var crowd = 1; private var flySpeed = 2500f
    private var savedOnce = false
    private var confirming: Item? = null
    private var confirmName = ""

    private var popup: PopupWindow? = null
    private var camera: PopupWindow? = null
    private val pages = ArrayList<Page>()
    private var rows: List<Pair<Item, LinearLayout>> = emptyList()
    private lateinit var list: LinearLayout
    private lateinit var scroll: ScrollView
    private lateinit var title: TextView
    private lateinit var titleIcon: TextView
    private lateinit var status: TextView
    private val info = IntArray(12)

    /** The controller, for its page and for what is hidden while one is in use. */
    var pad: GamepadBridge? = null
    val isOpen get() = popup != null
    val inCamera get() = camera != null
    private val here get() = pages.last()

    // ---- to and from the game ----

    private fun push() {
        runCatching {
            GuestNatives.rioMenuSet(on, floatArrayOf(run, slow, clock, move[0], move[1], move[2], look[0], look[1]))
        }.onFailure { ArmbatLog.w("RioMenu", "set: $it") }
    }

    private fun read(): Boolean {
        runCatching { GuestNatives.rioMenuInfo(info) }
        return info[0] != 0
    }

    private fun send(id: Int, a: Float = 0f, b: Float = 0f, c: Float = 0f, name: String? = null, done: String) {
        if (!read()) return host.toast("Continue your game first")
        saveFirst()
        val before = info[9]
        runCatching { GuestNatives.rioMenuCommand(id, a, b, c, name) }.onFailure { return host.toast("Did not work: $it") }
        // The game answers on one of its next pictures.
        var tries = 0
        val check = object : Runnable {
            override fun run() {
                read()
                if (info[9] != before) {
                    val text = when (info[1]) {
                        1 -> done
                        3 -> "Go outside first"
                        4 -> "Nothing found near you"
                        5 -> "Get out of your vehicle first"
                        6 -> "Get in a vehicle first"
                        7 -> "You have $guardLimit bodyguards" + if (guardLimit < 24) ", raise the limit for more" else ", that is the most the game can lead"
                        else -> "The game does not have this right now"
                    }
                    ArmbatLog.i("RioMenu", "command $id ${name ?: ""} -> ${info[1]}")
                    host.toast(text)
                } else if (++tries < 40) ui.postDelayed(this, 50) else host.toast("No answer from the game")
            }
        }
        ui.postDelayed(check, 50)
    }

    // ---- the save ----

    /**
     * Picture quality. files/rio_quality, "scale mip who", is read when the game starts; "hand" or "max" = chosen here, so the game does not
     * change it by itself, no file = automatic. detail (key 4096) is the distance factor for near models, smaller = further; pool (key 88) is
     * the room for them, 76 how far small things are drawn, 92 how far the city is looked at at all (60000 = 600 m), 4127 the trees (-1 = as in 2011), 212 and 228 how far away the near models are fetched (1/100 m). With 88 too small for that, trees and walls are missing (28 Dec). They live in files/rio_tune.txt. All of it stays until something else is picked.
     */
    private class Quality(val name: String, val file: String?, val tune: Map<String, String>, val streets: String? = null)
    private val normal = mapOf("4096" to "1.0", "88" to "30720", "76" to "81000000", "4127" to "0", "4120" to "0", "92" to "60000", "96" to "120000", "212" to "34000", "228" to "42000")
    /** Nothing changes by itself any more (28 Dec): each preset says how large, how far and how many. */
    private val qualities = listOf(
        Quality("Low", "0.6 1 hand", normal + mapOf("4096" to "1.5", "88" to "7680", "76" to "18000000", "4127" to "-1", "4120" to "0.5", "92" to "30000"), "100"),
        Quality("Medium", "0.8 0 hand", normal + mapOf("4120" to "0.5"), "75"), Quality("High", "1.0 0 hand", normal, "100"),
        Quality("Max", "1.0 0 max", normal + mapOf("4096" to "0.25", "88" to "30720", "212" to "50000", "228" to "58000", "92" to "160000", "96" to "320000"), "150"),   // GuestActivity brings older files up to this
    )
    private fun text(name: String) = runCatching { File(activity.filesDir, name).readText().trim() }.getOrNull()
    private fun put(name: String, text: String?) { val f = File(activity.filesDir, name); if (text == null) f.delete() else f.writeText(text + "\n") }
    private fun tuned(key: String): String = text("rio_tune.txt")?.lines()?.lastOrNull { it.trim().substringBefore(' ') == key }?.trim()?.substringAfter(' ') ?: normal[key] ?: "0"
    private fun tune(values: Map<String, String>) {
        val tune = File(activity.filesDir, "rio_tune.txt")
        val rest = if (tune.exists()) tune.readLines().filter { it.isNotBlank() && it.trim().substringBefore(' ') !in values } else emptyList()
        val part = File(activity.filesDir, "rio_tune.part")
        part.writeText((rest + values.map { "${it.key} ${it.value}" }).joinToString("\n", postfix = "\n"))
        check(part.renameTo(tune))
    }
    private fun same(a: String, b: String) = a == b || (a.toFloatOrNull() != null && a.toFloatOrNull() == b.toFloatOrNull())
    /** The preset all settings belong to, or null when something was changed by hand. */
    private fun quality(): Quality? = qualities.firstOrNull { q -> text("rio_quality") == q.file && q.tune.all { same(tuned(it.key), it.value) } && text("rio_budget") == q.streets }
    private fun quality(to: Quality) {
        val done = runCatching { tune(to.tune); put("rio_quality", to.file); put("rio_budget", to.streets); put("rio_models", if (to.name == "Low") "0" else null); put("rio_carpics", if (to.name == "Low" || to.name == "Medium") "0" else null); put("rio_parts", if (to.name == "Low" || to.name == "Medium") "0" else null); put("rio_posts", if (to.name == "Low") "0" else null); put("rio_grain", if (to.name == "Low" || to.name == "Medium") "0" else null) }.isSuccess
        if (!done) host.toast("Could not save the quality")
    }

    /** One graphics setting: every tap takes the next value. now = seen at once, else at the next start. */
    private fun setting(icon: String, name: String, key: String, now: Boolean, vararg options: Pair<String, String>) = Item(icon, name, value = { options.firstOrNull { same(it.second, tuned(key)) }?.first ?: tuned(key) }) {
        val next = options[(options.indexOfFirst { same(it.second, tuned(key)) } + 1) % options.size]
        val done = runCatching { tune(mapOf(key to next.second)) }.isSuccess
        host.toast(if (!done) "Could not save it" else if (now) "$name: ${next.first}" else "$name: ${next.first}, after a restart"); reopen()
    }
    /** Size of the picture and of the textures, "scale mip who" in files/rio_quality. */
    private fun picture(): List<String> = (text("rio_quality") ?: "1.0 0").split(' ').let { listOf(it.getOrElse(0) { "1.0" }, it.getOrElse(1) { "0" }, it.getOrElse(2) { "" }) }
    private fun picture(scale: String, mip: String) { runCatching { put("rio_quality", "$scale $mip " + if (picture()[2] == "max") "max" else "hand") }; host.toast("After a restart"); reopen() }
    /** Colours, polish, brightness, contrast, strength of colours, warmth, darkness of shadows: seven numbers in files/rio_look, seen within two seconds. */
    private val plainLook = listOf("1", "0", "1", "1", "1", "0", "1", "1")   // the paint of 2011 is the normal one (his wish, 30 Dec); Shiny and Showroom are a choice
    private fun looks(): List<String> { val now = (text("rio_look") ?: "").split(' ').filter { it.isNotBlank() }; return plainLook.mapIndexed { i, v -> now.getOrElse(i) { v } } }
    private fun looks(which: Int, value: String) { runCatching { put("rio_look", looks().mapIndexed { i, v -> if (i == which) value else v }.takeIf { it != plainLook }?.joinToString(" ")) } }
    private fun look(icon: String, name: String, which: Int, vararg options: Pair<String, String>) = Item(icon, name, value = { options.firstOrNull { same(it.second, looks()[which]) }?.first ?: looks()[which] }) {
        val next = options[(options.indexOfFirst { same(it.second, looks()[which]) } + 1) % options.size]
        looks(which, next.second); host.toast("$name: ${next.first}"); reopen()
    }

    // ---- original or new: every change of ours has its switch, and one for all ("Vanilla", his wish of 28 Dec) ----

    /** isNew = ours is on. later = seen after a restart. */
    private class Part(val icon: String, val name: String, val isNew: () -> Boolean, val later: Boolean = false, val set: (Boolean) -> Unit)
    /** Key 4113 holds the parts without a key of their own as bits: -(1000 + bits) = these are off (tools/off.h). */
    private fun bits(): Int { val v = tuned("4113").toFloatOrNull()?.toInt() ?: 0; return if (v <= -1000) -v - 1000 else if (v < 0) 1 shl -v else 0 }
    private fun bit(icon: String, name: String, n: Int) = Part(icon, name, { bits() shr n and 1 == 0 }) { new ->
        val b = if (new) bits() and (1 shl n).inv() else bits() or (1 shl n); tune(mapOf("4113" to if (b == 0) "0" else "-${1000 + b}"))
    }
    private fun key(icon: String, name: String, vararg keys: String, off: String = "-1") = Part(icon, name, { (tuned(keys[0]).toFloatOrNull() ?: 0f) >= 0f && !same(tuned(keys[0]), off) }) { new -> tune(keys.associateWith { if (new) "0" else off }) }
    private fun file(icon: String, name: String, file: String, off: String?, on: String?, later: Boolean = false) = Part(icon, name, { text(file) != off || off == null }, later) { new -> put(file, if (new) on else off) }
    private val parts: List<Pair<String, List<Part>>> by lazy { listOf(
        "Light and picture" to listOf(
            key("☀", "Light of the day and night", "4108", "4110"),
            file("⛅", "City shadows that move", "rio_light_off", "1", null),
            key("👤", "People and car shadows", "4120", off = "0.5"),
            file("💡", "Lamppost shadows", "rio_posts", "0", null),
            file("🛣", "Sharper streets up close", "rio_grain", "0", null),
            Part("🌈", "Richer colours", { !same(looks()[0], "0") }) { looks(0, if (it) "1" else "0") },
            Part("🚗", "Shiny paint", { !same(looks()[1], "0") }) { looks(1, if (it) "1" else "0") },
            file("🚗", "Rounder tyres and cars", "rio_models", "0", null),
            file("🚗", "Sharper car pictures", "rio_carpics", "0", null),
            file("🔆", "Lights and grilles in 3D", "rio_parts", "0", null),
            bit("🔦", "Headlights on the road", 14),
            file("🌧", "Weather", "rio_weather", "off", null),
            key("🌳", "Trees further away", "4127"),
        ),
        "Driving" to listOf(
            key("🚗", "Weight, brakes and jumps", "4099"),
            key("🔧", "Suspension", "4114"),
        ),
        "Angel" to listOf(
            key("🏃", "Walking, running, turning", "4098", "4124"),
            bit("🎯", "Aim and mark", 7),
            bit("🎥", "Camera stays where you look", 18),
            bit("🧗", "Climb while running", 19),
        ),
        "Streets" to listOf(
            file("👥", "Fuller streets", "rio_budget", "-1", "100"),
            key("🚦", "Cars, people appear", "4116"),
            bit("🚦", "Drivers choose their roads", 12),
            bit("🚦", "Cars go round what stands", 3),
            bit("🚦", "Lanes", 5),
            key("🚌", "Buses, planes, helicopters", "4115"),
            key("👥", "More variety", "4119"),
            bit("👥", "People who stand and lie", 10),
            bit("🚶", "People turn smoothly", 21),
            bit("💡", "Lampposts tip over", 20),
            key("👥", "Street scenes", "4117"),
            key("🚓", "Police rules", "4125"),
        ),
        "Sound and screen" to listOf(
            file("🔊", "Clearer sound", "rio_sound", "0", null),
            bit("🔊", "Sound of the streets", 13),
            bit("📐", "Larger map", 6),
            Part("📐", "New game menus", { !File(activity.filesDir, "rio_menus_old").exists() }, true) { put("rio_menus_old", if (it) null else "1") },
        ),
    ) }
    /** The menus stay new in every style: the old ones have no page to switch back on (29 Dec). */
    private val switched get() = parts.flatMap { it.second }.filter { it.name != "New game menus" && it.name != "Shiny paint" }   // the paint is a taste of its own: neither a preset nor Vanilla asks for it
    private val vanilla get() = switched.none { runCatching(it.isNew).getOrDefault(true) }
    private fun part(p: Part) = Item(p.icon, p.name, value = { if (p.isNew()) "New" else "Original" }) {
        val new = !p.isNew(); val done = runCatching { p.set(new) }.isSuccess
        host.toast(if (!done) "Could not change it" else "${p.name}: ${if (new) "new" else "original"}${if (p.later) ", after a restart" else ""}"); reopen()
    }
    private fun vanillaItem() = Item("🕹", "Vanilla", value = { if (vanilla) "ON" else "OFF" }) { val to = if (vanilla) prefs.getInt("look_new", AUTO) else HD; if (!vanilla) prefs.edit().putInt("look_new", prefs.getInt("look", AUTO).takeIf { it < HD } ?: AUTO).apply(); runCatching { look(to) }.onFailure { host.toast("Could not change it") }; reopen() }

    /** Clouds, rain, fog and wind, 0 to 1 (rio_weather.inc). Auto mixes them by itself. */
    private val weathers = listOf("Auto" to null, "Clear" to "0.12 0 0 0.2", "Sun and clouds" to "0.55 0 0 0.5", "Sun and showers" to "0.6 0.35 0 0.4", "Drizzle and mist" to "0.92 0.2 0.4 0.15",
        "Rain" to "1 0.6 0.2 0.4", "Storm" to "1 1 0.3 1", "Fog" to "0.6 0 1 0.05", "Fog and rain" to "1 0.4 0.8 0.2", "Original" to "off")
    private val rates = listOf("Full" to 0f, "60 on battery" to -60f, "60" to 60f, "45" to 45f, "30" to 30f)
    private fun graphics(): List<Item> = listOf(
        Item("🖥", "Graphics", value = { lookNames()[lookNow()] }) { runCatching { look((lookNow() + 1) % LOOKS.size) }.onFailure { host.toast("Could not save it") }; reopen() },
        head("Picture"),
        Item("🖥", "Resolution", value = { "${((picture()[0].toFloatOrNull() ?: 1f) * 100).roundToInt()} %" }) {
            val steps = listOf("0.4", "0.5", "0.6", "0.7", "0.8", "0.9", "1.0"); val (scale, mip) = picture(); picture(steps[(steps.indexOfFirst { same(it, scale) } + 1) % steps.size], mip)
        },
        Item("🖥", "Textures", value = { when (picture()[1]) { "0" -> "Full"; "1" -> "Half"; else -> "Quarter" } }) { val (scale, mip) = picture(); picture(scale, when (mip) { "0" -> "1"; "1" -> "2"; else -> "0" }) },
        cycle("📱", "Frame rate", rates, maxOf(0, rates.indexOfFirst { it.second == (text("rio_fps")?.toFloatOrNull() ?: 0f) })) { host.frameRate(if (it == 0f) null else it.toInt()) },
        head("Colours"),
        look("🌈", "Colours", 0, "Original" to "0", "Rich" to "1", "Vivid" to "1.8"),
        look("☀", "Brightness", 2, "70 %" to "0.7", "80 %" to "0.8", "90 %" to "0.9", "100 %" to "1", "110 %" to "1.1", "120 %" to "1.2", "130 %" to "1.3"),
        look("🌗", "Contrast", 3, "80 %" to "0.8", "90 %" to "0.9", "100 %" to "1", "110 %" to "1.1", "120 %" to "1.2", "130 %" to "1.3"),
        look("🎨", "Strength of colours", 4, "60 %" to "0.6", "80 %" to "0.8", "100 %" to "1", "120 %" to "1.2", "140 %" to "1.4"),
        look("🔥", "Warmth", 5, "Cold" to "-1", "Cool" to "-0.5", "Normal" to "0", "Warm" to "0.5", "Hot" to "1"),
        look("🚗", "Car paint", 1, "Original" to "0", "Shiny" to "1", "Showroom" to "2"),
        head("Shadows"),
        part(parts[0].second[1]),
        part(parts[0].second[2]),
        look("🌗", "Darkness of shadows", 6, "Light" to "0.6", "Normal" to "1", "Dark" to "1.35"),
        head("How far"),
        look("⛅", "Haze far away", 7, "Thick" to "0", "Light" to "0.5", "None" to "1"),
        Item("👁", "View distance", value = { "${(tuned("92").toFloatOrNull() ?: 60000f).toInt() / 100} m" }) {
            val steps = listOf(12000, 15000, 22000, 30000, 45000, 60000, 90000, 160000); val next = steps[(steps.indexOf(tuned("92").toFloatOrNull()?.toInt() ?: 60000) + 1) % steps.size]
            runCatching { tune(mapOf("92" to "$next", "96" to "${maxOf(120000, next * 2)}")) }; reopen()          // 96 = where the far picture ends: it has to lie behind the near one, or there is no sky
        },
        setting("👁", "Detail distance", "4096", true, "Very short" to "2.0", "Short" to "1.5", "Normal" to "1.0", "Far" to "0.75", "Very far" to "0.6", "Extreme" to "0.4", "Everything" to "0.25"),
        setting("🏠", "Room for detail", "88", false, "Normal" to "7680", "Double" to "15360", "Four times" to "30720"),
        Item("🏠", "Loaded around you", value = { "${(tuned("212").toFloatOrNull() ?: 34000f).toInt() / 100} m" }) {
            val steps = listOf(20000, 34000, 50000, 60000); val next = steps[(steps.indexOf(tuned("212").toFloatOrNull()?.toInt() ?: 34000) + 1) % steps.size]
            runCatching { tune(mapOf("212" to "$next", "228" to "${next + 8000}")) }; reopen()
        },
        setting("🌳", "Trees", "4127", true, "Near" to "-1", "Normal" to "0", "Far" to "1.5"),
        setting("👁", "Small things", "76", true, "Near" to "18000000", "Middle" to "45000000", "Normal" to "81000000"),
        head("Streets"),
        Item("🚗", "People and cars", value = { when (val v = text("rio_budget")) { "-1" -> "Original"; null -> "100 %"; else -> "$v %" } }) {
            val steps = listOf("25", "50", "75", "100", "125", "150", "-1"); runCatching { put("rio_budget", steps[(steps.indexOf(text("rio_budget") ?: "100") + 1) % steps.size]) }; reopen()
        },
        head("On the screen"),
        setting("🎥", "Camera speed", "4102", true, "50 %" to "0.5", "70 %" to "0.7", "80 %" to "0.8", "90 %" to "0.9", "100 %" to "0", "110 %" to "1.1", "120 %" to "1.2", "135 %" to "1.35", "150 %" to "1.5", "200 %" to "2"),
        Item("🎯", "Show fps", value = { if (prefs.getBoolean("meter_fps", false)) "ON" else "OFF" }) { flip("meter_fps") },
        Item("🔥", "Show heat", value = { if (prefs.getBoolean("meter_heat", false)) "ON" else "OFF" }) { flip("meter_heat") },
        Item("↻", "Colours and shadows as made") { runCatching { put("rio_look", null) }; host.toast("Back to normal"); reopen() },
        Item("↻", "Restart game", ask = true) { host.restart() },
    )

    // ---- the game's own Options menu, page GRAPHICS ----
    // Eight sections with 44 rows were far too many ("way too complicated ... if I click max it should do max for all the options", 29 Dec 15:18). Now one row decides everything,
    // and below it stands only what a preset cannot know. The single settings stay in the hidden mod menu.

    /** One row. set gets the place in the list. */
    private class Choice(val name: String, val list: () -> List<String>, val now: () -> Int, val set: (Int) -> Unit)

    /** Which preset suits this device: memory and the fastest core, looked at once when Auto is chosen. Nothing changes by itself afterwards. */
    private fun fitting(): Quality {
        val memory = android.app.ActivityManager.MemoryInfo().also { (activity.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager).getMemoryInfo(it) }.totalMem / 1e9
        val fastest = (0 until Runtime.getRuntime().availableProcessors()).maxOfOrNull { runCatching { File("/sys/devices/system/cpu/cpu$it/cpufreq/cpuinfo_max_freq").readText().trim().toInt() }.getOrDefault(0) } ?: 0
        val ghz = fastest / 1e6
        return qualities[when { memory < 4.5 || (fastest > 0 && ghz < 2.25) -> 0; memory < 6.5 || (fastest > 0 && ghz < 2.7) -> 1; memory < 11 || (fastest > 0 && ghz < 3.2) -> 2; else -> 3 }]
    }

    private val pictureKeys = listOf("4096", "88", "76", "4127", "92", "96", "212", "228")
    /**
     * Sets everything there is, so no choice before it shines through. 0-3 the presets with all that is new, 4 the one that suits the device, 5 the game of 2011 in full sharpness, 6 the game of 2011
     * with its own picture as well. Only the person's own weather, sound and camera speed are kept, and come back after a visit to 2011. The menus stay new: the old ones have no page to go back with.
     */
    private fun look(n: Int) {
        val old = vanilla || prefs.getInt("look", -1) >= HD || prefs.getInt("style", 0) > 0; val to = n >= HD
        if (to && !old) prefs.edit().putString("my_camera", tuned("4102")).putString("my_weather", text("rio_weather")).putString("my_sound", text("rio_sound")).apply()
        // what was changed by hand while in 2011 stays, the rest comes back as it was before
        val weather = if (old && text("rio_weather") == "off") prefs.getString("my_weather", null) else text("rio_weather")
        val quiet = prefs.getString("new_parts", null)?.split('|')?.contains("Clearer sound") == false                // up to b134 this was the note of what was on
        val sound = if (old && text("rio_sound") == "0") (if (prefs.contains("my_camera")) prefs.getString("my_sound", null) else if (quiet) "0" else null) else text("rio_sound")
        val camera = if (old && same(tuned("4102"), "0.72")) prefs.getString("my_camera", null) ?: prefs.getString("old_camera", null) ?: "0" else tuned("4102")
        put("rio_look", null)
        switched.forEach { it.set(!to) }
        if (to) {
            tune(qualities[3].tune.filterKeys { it in pictureKeys }); put("rio_quality", "1.0 0 max")
            if (n > HD) { tune(normal.filterKeys { it in pictureKeys }); put("rio_quality", "0.6 1 hand") }
            tune(mapOf("4127" to "-1", "4102" to "0.72"))                                                         // 100 of 139: the drag of 2011
        } else {
            quality(if (n == AUTO) fitting() else qualities[n])
            put("rio_weather", weather); put("rio_sound", sound); tune(mapOf("4102" to camera))
        }
        prefs.edit().putInt("look", n).putString("look_is", state()).remove("style").remove("old_quality").remove("old_tune").remove("old_camera").apply()
        host.toast("${LOOKS[n]} is on" + if (startState != null && startState != atStart()) ". Save your game, then restart it to see everything" else "")
    }
    /** What the list decides, as one text: as long as it is the same, the choice still holds. */
    private fun state() = (listOf(text("rio_quality"), text("rio_look")) + pictureKeys.map(::tuned) + parts[0].second.filter { it.name != "Weather" }.map { "${it.isNew()}" }).joinToString("|")
    private fun lookNow(): Int {
        if (lookNext >= 0) return lookNext
        val n = prefs.getInt("look", -1); if (n in LOOKS.indices && prefs.getString("look_is", null) == state()) return n
        val q = qualities.indexOf(quality()); return if (q >= 0 && !vanilla && switched.all { it.isNew() || it.name == "Weather" || it.name == "Clearer sound" }) q else LOOKS.size
    }
    /** "Custom" stands there only while single things were changed in the mod menu. */
    private fun lookNames() = if (lookNext < 0 && lookNow() == LOOKS.size) LOOKS + "Custom" else LOOKS
    /** Going through the list is free: the one that is left standing for a second is done. */
    private var lookNext = -1
    private val lookDone = Runnable { val n = lookNext; lookNext = -1; if (n >= 0) { ArmbatLog.i("RioMenu", "look: ${LOOKS[n]}"); runCatching { look(n) }.onFailure { ArmbatLog.w("RioMenu", "look: $it"); host.toast("Could not save it") } } }

    /** What the game reads only when it starts. */
    private fun atStart() = listOf("rio_quality", "rio_models", "rio_carpics", "rio_parts").joinToString("|") { text(it) ?: "" } + "|" + tuned("88")
    private val skies = listOf("Dynamic" to null, "Sunny" to "0.12 0 0 0.2", "Cloudy" to "0.55 0 0 0.5", "Rain" to "1 0.6 0.2 0.4", "Storm" to "1 1 0.3 1", "Fog" to "0.6 0 1 0.05", "Off" to "off")
    private val turns = listOf("50 %" to "0.5", "70 %" to "0.7", "80 %" to "0.8", "90 %" to "0.9", "100 %" to "0", "110 %" to "1.1", "120 %" to "1.2", "135 %" to "1.35", "150 %" to "1.5", "200 %" to "2")
    private fun of(name: String, now: () -> String, vararg all: Pair<String, String>, set: (String) -> Unit) = Choice(name, { all.map { it.first } }, { maxOf(0, all.indexOfFirst { same(it.second, now()) }) }) { set(all[it].second) }
    private fun named(name: String) = parts.flatMap { it.second }.first { it.name == name }
    private val page by lazy { listOf(
        Choice("Graphics", ::lookNames, ::lookNow) { n -> if (n in LOOKS.indices) { lookNext = n; ui.removeCallbacks(lookDone); ui.postDelayed(lookDone, 1000) } },
        Choice("Weather", { skies.map { it.first } }, { maxOf(0, skies.indexOfFirst { it.second == text("rio_weather") }) }) { put("rio_weather", skies[it].second) },
        Choice("Show fps", { listOf("Off", "On") }, { if (prefs.getBoolean("meter_fps", false)) 1 else 0 }) { prefs.edit().putBoolean("meter_fps", it == 1).apply(); meter() },
    ) }
    /** By hand, five rows and no more ("customize your graphics with render distance, shadows ... but simpler", 29 Dec 15:46). The row Graphics says Custom afterwards; choosing a preset there sets all of it again. */
    private val custom by lazy {
        val sun = named("City shadows that move"); val people = named("People and car shadows"); val posts = named("Lamppost shadows")
        listOf(
            of("Render distance", { tuned("92") }, "Short" to "30000", "Medium" to "60000", "Far" to "90000", "Max" to "160000") { tune(mapOf("92" to it, "96" to "${maxOf(120000, it.toInt() * 2)}")) },
            of("Detail", { tuned("4096") }, "Low" to "1.5", "Medium" to "1.0", "High" to "0.6", "Max" to "0.25") { v ->
                tune(mapOf("4096" to v, "76" to if (v == "1.5") "18000000" else "81000000") + if (v == "0.25" || v == "0.6") mapOf("88" to "30720", "212" to "50000", "228" to "58000") else mapOf("88" to if (v == "1.5") "7680" else "30720", "212" to "34000", "228" to "42000")) },
            Choice("Shadows", { listOf("Low", "Medium", "High") }, { if (!people.isNew()) 0 else if (!sun.isNew() || !posts.isNew()) 1 else 2 }) { n -> people.set(n > 0); sun.set(n > 1); posts.set(n > 1) },
            of("Sharpness", { picture()[0] }, "50 %" to "0.5", "60 %" to "0.6", "70 %" to "0.7", "80 %" to "0.8", "90 %" to "0.9", "100 %" to "1.0") { put("rio_quality", "$it ${picture()[1]} " + if (picture()[2] == "max") "max" else "hand") },
            of("Colours", { looks()[0] }, "Original" to "0", "Rich" to "1", "Vivid" to "1.8") { looks(0, it) },
        )
    }
    /** Only what is a matter of taste: how much is going on and how it feels. What we mended is not for choosing ("we don't care about that ... it's only for like traffic density, more npcs", 29 Dec 16:05). */
    private val crowds = listOf("None" to 1, "Low" to 40, "Normal" to 75, "High" to 100, "Max" to 150)
    /** files/rio_budget: people, then cars; one number = both; below 0 = as in 2011, about as many as Normal. */
    private fun streets(): List<Int> { val w = (text("rio_budget") ?: "100").split(' ').mapNotNull { it.toIntOrNull() }; val a = w.getOrElse(0) { 100 }; return listOf(a, w.getOrElse(1) { a }).map { if (it < 0) 75 else if (it == 0) 100 else it } }
    private fun crowd(name: String, which: Int) = Choice(name, { crowds.map { it.first } }, { val v = streets()[which]; crowds.indices.minByOrNull { kotlin.math.abs(crowds[it].second - v) } ?: 2 }) { n ->
        val v = streets().mapIndexed { i, old -> if (i == which) crowds[n].second else old }; put("rio_budget", if (v[0] == v[1]) "${v[0]}" else "${v[0]} ${v[1]}")
    }
    /** Far more than full streets (his wish, 30 Dec): times High. Vehicles need more copies of each model (key 4105), which the game makes when it starts. */
    private fun times(which: Int) = streets()[which].let { v -> if (v <= 150) 1 else (v / 100).coerceIn(2, 10) }
    private fun crazy(name: String, which: Int): List<Item> = (1..10).map { n ->
        Item(if (which == 0) "👥" else "🚗", if (n == 1) "Normal" else if (n == 10) "10x CRAZY" else "${n}x", value = { if (times(which) == n) "ON" else "" }) {
            val usual = qualities.firstOrNull { it.file == text("rio_quality") }?.streets?.toIntOrNull() ?: 100
            val v = streets().mapIndexed { i, old -> if (i != which) old else if (n == 1) usual else n * 100 }
            val done = runCatching {
                put("rio_budget", if (v[0] == v[1]) "${v[0]}" else "${v[0]} ${v[1]}")
                if (which == 1) tune(mapOf("4105" to if (n == 1) "0" else "${(n * 3 + 4) / 2}"))                 // 2x: 5 copies of each model, 10x: 17
            }.isSuccess
            host.toast(if (!done) "Could not save it" else if (which == 1) "$name ${if (n == 1) "normal" else "${n}x"}: restart the game for all of them" else "$name ${if (n == 1) "normal" else "${n}x"}"); reopen()
        }
    }
    private fun experimental(): List<Item> = listOf(
        head("Many more = slower, may crash"),
        open("👥", "People") { crazy("People", 0) },
        open("🚗", "Vehicles") { crazy("Vehicles", 1) + Item("↻", "Restart game", ask = true) { host.restart() } },
        Item("↻", "Restart game", ask = true) { host.restart() },
    )

    private val gameplay by lazy { val weight = named("Weight, brakes and jumps"); listOf(
        crowd("Traffic", 1),
        crowd("People", 0),
        Choice("Driving", { listOf("Arcade", "Realistic") }, { if (weight.isNew()) 1 else 0 }) { weight.set(it == 1) },
        Choice("Camera speed", { turns.map { it.first } }, { turns.indexOfFirst { same(it.second, tuned("4102")) }.let { if (it < 0) (if (same(tuned("4102"), "0.72")) 1 else 4) else it } }) { tune(mapOf("4102" to turns[it].second)) },
    ) }
    /** Stands there only when something waits for it. */
    private val again = Choice("Restart the game", { listOf("Press here") }, { 0 }) { host.restart() }
    /** What the page shows, section by section. */
    private fun sections(all: Boolean = false): List<Pair<String, List<Choice>>> {
        val wait = if (all || (lookNext < 0 && startState != null && startState != atStart())) listOf(again) else emptyList()
        return listOf("Graphics" to page + wait, "Custom graphics" to custom + wait, "Gameplay" to gameplay)
    }
    private var optionsSent = ""
    private val optionsBeat = object : Runnable { override fun run() { if (activity.isFinishing || activity.isDestroyed) return; options(); ui.postDelayed(this, 350) } }
    fun watch(on: Boolean) { ui.removeCallbacks(optionsBeat); if (on) ui.postDelayed(optionsBeat, 350) }
    /** Called about three times a second while the game is on the screen: does what was chosen in the game's menu and tells it how things are now. */
    fun options() {
        val table = runCatching {
            if (startState == null) startState = atStart()
            if (!prefs.contains("look")) {
                // The 44 rows left mixtures behind: Max with the light, traffic and aim of 2011 (his tablet, 29 Dec). Once, what was asked for last is made whole.
                val to = when { vanilla && prefs.getInt("style", 0) == 2 -> HD + 1; vanilla -> HD; text("rio_quality")?.endsWith("max") == true -> 3; else -> -1 }
                if (to >= 0) look(to) else prefs.edit().putInt("look", -1).apply()
            }
            while (true) { val said = GuestNatives.rioOptionsTake(); if (said < 0) break
                val one = sections(true).getOrNull(said shr 16)?.second?.getOrNull(said shr 8 and 255) ?: continue
                ArmbatLog.i("RioMenu", "options: ${one.name} -> ${one.list().getOrNull(said and 255)}"); runCatching { one.set(said and 255) }.onFailure { host.toast("Could not save it") } }
            sections().joinToString("") { (name, all) -> "P\t$name\n" + all.joinToString("") { "R\t${it.name}\t${it.now()}\t${it.list().joinToString("|")}\n" } }
        }.getOrElse { ArmbatLog.w("RioMenu", "options: $it"); return }
        if (table != optionsSent) { optionsSent = table; runCatching { GuestNatives.rioOptions(table) } }
    }

    private fun saves(): List<File> = activity.filesDir.walkTopDown().onEnter { it.name != "mod_backup" }
        .filter { it.isFile && it.name.endsWith(".sav") }.toList()

    private fun backup(folder: String): Int {
        val to = File(activity.filesDir, "mod_backup/$folder").apply { deleteRecursively(); mkdirs() }
        var n = 0
        val index = JSONArray()
        for (file in saves()) runCatching {
            if (file.length() == 0L) return@runCatching
            file.copyTo(File(to, "$n.sav"), true)
            index.put(file.relativeTo(activity.filesDir).path)
            n++
        }
        File(to, "index.json").writeText(index.toString())
        ArmbatLog.i("RioMenu", "save backup $folder: $n files")
        return n
    }

    /** Before the first cheat of a launch: the save as it was. */
    private fun saveFirst() {
        if (savedOnce) return
        savedOnce = true
        runCatching { backup("before") }.onFailure { ArmbatLog.w("RioMenu", "backup: $it") }
    }

    private fun restore(folder: String) {
        val from = File(activity.filesDir, "mod_backup/$folder")
        runCatching {
            val index = JSONArray(File(from, "index.json").readText())
            require(index.length() > 0) { "empty" }
            for (i in 0 until index.length()) File(from, "$i.sav").copyTo(File(activity.filesDir, index.getString(i)), true)
        }.onSuccess { host.toast("Save put back, restarting"); host.restart() }
            .onFailure { host.toast("No backup there yet") }
    }

    // ---- what a line can be ----

    private fun toggle(bit: Int, set: Boolean = on and bit == 0) {
        if (set && !read()) return host.toast("Continue your game first")
        saveFirst()
        on = if (set) on or bit else on and bit.inv()
        push()
        badge()
        if (bit == FREECAM) if (set) openCamera() else closeCamera()
        if (bit == NOCLIP) if (set) openFlight() else closeFlight()
    }

    private fun switch(icon: String, name: String, bit: Int) = Item(icon, name, value = { if (on and bit != 0) "ON" else "OFF" }) { toggle(bit) }

    /** Every tap goes to the next value. */
    private fun cycle(icon: String, name: String, options: List<Pair<String, Float>>, start: Int = 0, pick: (Float) -> Unit) =
        Item(icon, name, value = { options[picked[name] ?: start].first }) {
            val next = ((picked[name] ?: start) + 1) % options.size
            picked[name] = next
            pick(options[next].second)
            badge()
        }

    private fun open(icon: String, name: String, items: () -> List<Item>) = Item(icon, name, page = Page(icon, name, items))

    private fun allOff() {
        on = 0; run = 1f; slow = 1f; clock = 1f
        picked.keys.removeAll { it !in KEEP }
        closeCamera()
        closeFlight()
        push()
        badge()
        host.toast("Everything is off")
    }

    private fun drive(name: String, code: String) = Item("🚗", name) { send(11, name = code, done = "$name: you are in") }

    private fun group(icon: String, name: String, entries: List<Pair<String, String>>, make: (String, String) -> Item) =
        open(icon, name) { entries.map { make(it.first, it.second) } }

    private fun guard(name: String, code: String, times: Int = 1) = Item("👤", if (times > 1) "$name x$times" else name) {
        for (i in 0 until times) ui.postDelayed({ send(21, FRIEND.toFloat(), guardLimit.toFloat(), i.toFloat(), code, "$name is with you") }, i * 400L)
    }

    /** Somebody beside the player, the way the three lines above the list say. */
    private fun person(name: String, code: String, how: Int? = null, weapon: String? = null, times: Int? = null, icon: String = "👤") = Item(icon, name) {
        val what = how ?: mood.toInt()
        val armed = (weapon ?: ModMenuData.guns[gun].second).let { if (it.isEmpty()) code else "$code|$it" }
        for (i in 0 until (times ?: crowd)) ui.postDelayed({
            send(21, what.toFloat(), guardLimit.toFloat(), i.toFloat(), armed, if (how != null) "They are coming!" else name + when (what) {
                FRIEND -> " is with you"; ENEMY -> " is after you"; SCARED -> " runs"; else -> " is here"
            })
        }, i * 400L)
    }

    /** Several bodyguards of different kinds, the first one is the protector; a car for them if named. */
    private fun team(icon: String, name: String, who: List<String>, car: String? = null) = Item(icon, name) {
        if (car != null) send(11, name = car, done = "$name: get in, they come along")
        who.forEachIndexed { i, code -> ui.postDelayed({ send(21, FRIEND.toFloat(), maxOf(guardLimit, who.size).toFloat(), i.toFloat(), code, "$name is with you") }, (i + 1) * 400L) }
    }

    private fun everyone(icon: String, name: String, what: Int, done: String, red: Boolean = false) =
        Item(icon, name, red = red) { send(22, what.toFloat(), 15f, done = done) }

    private fun teleport(name: String, x: Float, y: Float, z: Float, door: String? = null) = Item(if (door != null) "🚪" else "📍", name) { send(31, x, y, z, door, done = name) }

    private fun myPlaces(): List<Item> {
        val all = JSONArray(prefs.getString("places", "[]"))
        fun keep() = prefs.edit().putString("places", all.toString()).apply()
        val items = arrayListOf(Item("➕", "Save this place") {
            if (!read()) return@Item host.toast("Continue your game first")
            all.put(JSONObject().put("n", "Place ${all.length() + 1}").put("x", number(2)).put("y", number(3)).put("z", number(4)))
            keep()
        })
        for (i in 0 until all.length()) {
            val p = all.getJSONObject(i)
            items += teleport(p.getString("n"), p.getDouble("x").toFloat(), p.getDouble("y").toFloat(), p.getDouble("z").toFloat() + 30f)
        }
        if (all.length() > 0) items += Item("🗑", "Delete the last one", red = true, ask = true) { all.remove(all.length() - 1); keep() }
        return items
    }

    // ---- what is in it ----

    private val main = Page("🔧", "MOD MENU") {
        listOf(
            vanillaItem(),
            open("🔁", "Original or new") { listOf(vanillaItem()) + parts.flatMap { (name, all) -> listOf(head(name)) + all.map(::part) } },
            open("🖥", "Graphics") { graphics() },
            head("Cheats"),
            open("👤", "Player") { listOf(
                switch("🛡", "God mode", GOD),
                Item("➕", "Heal") { send(1, done = "Full health and armour") },
                cycle("🏃", "Run speed", listOf("1x" to 1f, "1.5x" to 1.5f, "2x" to 2f, "3x" to 3f)) { run = it; push() },
                switch("👻", "Invisible", HIDDEN),
                Item("🚀", "Jetpack") { send(11, name = "Jetpack", done = "Fly!") },
                switch("💰", "Endless money", CASH),
                Item("💵", "Add R$ 1,000,000") { send(2, 1000000f, done = "R$ 1,000,000 added") },
                Item("⭐", "Level up") { send(3, 1f, done = "Level up") },
                Item("🎓", "Add 5 skill points") { send(4, 5f, done = "5 skill points added") },
                Item("👕", "All clothes") { send(5, done = "All clothes are in your wardrobe") },
            ) },
            open("🔫", "Weapons") { listOf(
                Item("🔫", "Give all weapons") { send(6, done = "All weapons are yours") },
                switch("∞", "Endless ammo", AMMO),
                Item("✋", "Put weapon away (on a bike too)") { send(9, done = "Hands empty") },
                Item("🗑", "Clear inventory and save", red = true, ask = true) { send(8, done = "All weapons gone, saved") },
                Item("🎲", "Surprise me") { ModMenuData.weapons.flatMap { it.second }.random().let { (n, code) -> send(7, name = code, done = "$n in your hands") } },
            ) + ModMenuData.weapons.map { (name, items) -> group("🔫", name, items) { n, code -> Item("🔫", n) { send(7, name = code, done = "$n in your hands") } } } },
            open("🚗", "Vehicles") { ModMenuData.vehicles.map { (name, items) -> group("🚗", name, items, ::drive) } + listOf(
                switch("🛡", "Unbreakable", TOUGH),
                switch("🔥", "Endless nitro", NITRO),
                Item("🔥", "Nitro") { send(14, done = "Nitro") },
                Item("»", "Speed boost") { send(16, 1.6f, done = "Whoosh") },
                Item("🔧", "Repair") { send(12, done = "Good as new") },
                Item("🎲", "Surprise me") { ModMenuData.vehicles[0].second.random().let { (n, code) -> send(11, name = code, done = "$n: you are in") } },
                Item("🚗", "Take the nearest car") { send(49, done = "It is yours") },
                Item("💫", "Spin") { send(50, 9f, done = "Wheee") },
                Item("✋", "Stop dead") { send(16, 0f, done = "Stopped") },
                Item("↻", "Flip upright") { send(15, done = "Upright again") },
            ) },
            open("🛡", "Bodyguards") { ModMenuData.guards.map { guard(it.first, it.second) } + listOf(
                team("🛡", "SWAT team, 5", List(5) { "SWAT" }),
                team("🛡", "Agents, 4", listOf("MIB1|Uzi", "MIB1|Uzi", "MIB1|M16", "MIB1|M16")),
                team("🛡", "President's guard, 9", listOf("MIB1|Uzi", "MIB1|M16", "MIB1|Uzi", "SWAT|M16", "SWAT|M16", "MIB1|Uzi", "MIB1|Uzi", "SWAT|M16", "SWAT|M16")),
                team("🚗", "Limousine and 4 agents", listOf("MIB1|Uzi", "MIB1|Uzi", "MIB1|M16", "MIB1|M16"), "Limo"),
                team("💥", "Heavy squad, 3", listOf("AssnBig00|Minigun", "SyndBig00|RPG", "SWAT|Sniper")),
                cycle("📐", "Formation", listOf("Auto" to 0f, "Circle" to 1f, "Wedge" to 2f, "Two rows" to 3f, "Line" to 4f, "Loose" to 5f)) { send(45, it, done = "Formation changed") },
                Item("✋", "Stay here") { send(46, 1f, done = "They hold this place") },
                Item("🏃", "Come with me") { send(46, 0f, done = "They are with you again") },
                Item("🎯", "Attack the nearest person") { send(51, done = "Target marked") },
                cycle("👥", "Max bodyguards", listOf("24" to 24f, "3" to 3f, "6" to 6f, "10" to 10f, "15" to 15f)) { guardLimit = it.toInt() },
                switch("🛡", "They never die", GUARDGOD),
                Item("🗑", "Clear all bodyguards", red = true) { send(26, done = "All gone") },
            ) },
            open("👥", "Spawn people") { listOf(
                cycle("😈", "They are", listOf("Normal" to 0f, "Friends" to 1f, "Enemies" to 2f, "Scared" to 3f, "Zombies" to 4f)) { mood = it },
                cycle("🔫", "Armed with", ModMenuData.guns.mapIndexed { i, g -> g.first to i.toFloat() }) { gun = it.toInt() },
                cycle("👥", "How many", listOf("1" to 1f, "3" to 3f, "5" to 5f, "10" to 10f)) { crowd = it.toInt() },
            ) + ModMenuData.people.map { (name, items) -> group("👤", name, items) { n, code -> person(n, code) } } + listOf(
                person("Ambush, 5 with AK-47", "AssnMid00", ENEMY, "AK47", 5, "💥"),
                person("Boss with a minigun", "AssnBig00", ENEMY, "Minigun", 1, "💥"),
                person("Zombie attack", "ZombieMale00", ENEMY, "", 6, "💀"),
                everyone("🗑", "Clear all people", CLEAR, "All gone", true),
                Item("💀", "My voodoo zombies") { send(27, done = "They fight for you") },
            ) },
            open("👥", "Everyone near me") { listOf(
                everyone("🛡", "Become my friends", FRIEND, "They follow you"),
                everyone("😈", "Attack me", ENEMY, "Run!"),
                everyone("💥", "Riot, all against all", RIOT, "Riot!"),
                everyone("🏃", "Run away", SCARED, "Panic!"),
                everyone("💀", "Become zombies", ZOMBIE, "Braaains"),
                everyone("💫", "Knock out", DOWN, "Good night"),
                everyone("🔥", "Set on fire", FIRE, "Hot"),
                everyone("☺", "Calm down", PLAIN, "All peaceful"),
                everyone("💥", "Kill", DEAD, "All dead", true),
                everyone("🗑", "Clear all people", CLEAR, "All gone", true),
            ) },
            open("🎉", "Fun") { listOf(
                switch("🕊", "Noclip flying", NOCLIP),
                cycle("»", "Fly speed", listOf("Normal" to 2500f, "Fast" to 6000f, "Very fast" to 14000f, "Slow" to 900f)) { flySpeed = it },
                switch("🔵", "Force field", FIELD),
                switch("🔥", "Burning aura", AURA),
                switch("💣", "Bomb rain", BOMBS),
                Item("💣", "Bombing run ahead") { send(47, done = "Take cover!") },
                switch("🎆", "Fireworks", FIREWORKS),
                switch("🌪", "Car tornado", TORNADO),
                switch("🧲", "Car magnet", MAGNET),
                switch("❄", "Freeze all cars", STILL),
                Item("👋", "Push cars away") { send(48, 32f, done = "Out of my way") },
                Item("🚁", "Fly-by") { send(52, done = "Look up") },
                Item("🎉", "Crowd around me, 12") { val all = ModMenuData.people[2].second; for (i in 0 until 12) ui.postDelayed({ send(21, 0f, 15f, i.toFloat(), all.random().second, "Hello everybody") }, i * 300L) },
                switch("🚀", "Turbo vehicles", TURBO),
                switch("🚷", "Empty streets", EMPTY),
                Item("🚨", "Siren (in a police car)") { send(29, done = "Wee-oo") },
                Item("🚀", "Jetpack") { send(11, name = "Jetpack", done = "Fly!") },
                Item("🚗", "Tank") { send(11, name = "Tank", done = "Tank: you are in") },
            ) },
            open("🚓", "Police") { listOf(
                switch("🚫", "Never wanted", NOCOPS),
                Item("🗑", "Clear stars") { send(20, 0f, done = "Police are gone") },
            ) + (1..5).map { n -> Item("⭐", "$n star${if (n > 1) "s" else ""}") { send(20, n.toFloat(), done = "$n stars") } } +
                switch("🔒", "Keep my stars", LOCKW) + listOf(
                    Item("🚨", "Big chase: 5 stars and a fast car") { send(11, name = "Lambo", done = "Go, go, go!"); ui.postDelayed({ send(20, 5f, done = "They are coming") }, 1500L) },
                    Item("🛡", "Two officers on my side") { for (i in 0 until 2) ui.postDelayed({ send(21, FRIEND.toFloat(), maxOf(guardLimit, 2).toFloat(), i.toFloat(), "SWAT|M16", "They work for you") }, i * 400L) },
                    Item("🏁", "Police car") { send(11, name = "CopCar", done = "You are the police") },
                ) },
            open("📍", "Teleport") { listOf(
                open("⭐", "My places") { myPlaces() },
                Item("🎲", "Surprise me") { ModMenuData.places.flatMap { it.second }.random().let { send(31, it.x, it.y, it.z + 30f, it.door, done = it.name) } },
            ) +
                ModMenuData.places.map { (name, items) -> open("📍", name) { items.map { teleport(it.name, it.x, it.y, it.z + 30f, it.door) } } } },
            head("World"),
            open("🌙", "World") { listOf(
                Item("⛅", "Weather", value = { weathers.firstOrNull { it.second == text("rio_weather") }?.first ?: "Auto" }) {
                    val next = weathers[(weathers.indexOfFirst { it.second == text("rio_weather") } + 1) % weathers.size]
                    runCatching { put("rio_weather", next.second) }; host.toast(if (next.second == "off") "No clouds, no haze: as in 2011" else "${next.first}: it builds up over half a minute"); reopen()
                },
                Item("☀", "Morning") { send(30, 7f, done = "07:00") },
                Item("🌞", "Midday") { send(30, 12f, done = "12:00") },
                Item("⛅", "Evening") { send(30, 18f, done = "18:00") },
                Item("🌙", "Night") { send(30, 23f, done = "23:00") },
                Item("⛅", "Sunrise") { send(30, 6f, done = "06:00") },
                Item("⌛", "One hour later") { if (read()) { val h = (number(5) + 1f) % 24f; send(30, h.toInt().toFloat(), (h % 1f) * 60f, done = "%02d:%02d".format(h.toInt(), ((h % 1f) * 60f).toInt())) } },
                switch("⌛", "Stop the clock", STOP),
                cycle("⌛", "Clock speed", listOf("1x" to 1f, "10x" to 10f, "60x" to 60f)) { clock = it; push() },
                cycle("⏱", "Game speed", listOf("1x" to 1f, "0.5x" to 0.5f, "0.25x" to 0.25f, "1.5x" to 1.5f)) { slow = it; push() },
                Item("🏃", "Everyone panics") { send(25, done = "Panic!") },
                Item("💥", "Blow up cars near me") { send(24, done = "Boom") },
                Item("🗑", "Remove cars near me", red = true) { send(23, done = "Streets are clear") },
            ) },
            open("🎬", "Missions") { listOf(
                Item("»", "Next checkpoint") { send(41, done = "You are there") },
                Item("🗑", "Stop this mission", red = true, ask = true) { send(42, done = "Mission stopped") },
            ) + ModMenuData.missions.map { (name, items) -> open("🎬", name) {
                items.map { (n, id) -> Item("►", n, ask = true) { backup("mission"); send(40, id.toFloat(), done = n) } }
            } } },
            open("🧪", "Experimental") { experimental() },
            open("🎮", "Controller") { controller() },
            open("⚙", "Settings") { listOf(
                setting("🚗", "Car feel", "4099", true, "Weight" to "0", "A little" to "0.5", "Original" to "-1"),
                switch("🎥", "Free camera", FREECAM),
                switch("👁", "Hide game buttons", NOHUD),
                Item("🕹", "Joystick", value = { if (text("rio_stick") == "1") "Plain" else "Original" }) {
                    runCatching { put("rio_stick", if (text("rio_stick") == "1") null else "1") }; StickOverlay.choose(); reopen()
                },
                Item("🔊", "Sound", value = { listOf("Original", "Clear", "More bass")[(text("rio_sound")?.toIntOrNull() ?: 1).coerceIn(0, 2)] }) {
                    runCatching { put("rio_sound", "${((text("rio_sound")?.toIntOrNull() ?: 1) + 1) % 3}") }; reopen()
                },
                Item("👆", "MOD button", value = { if (buttonShown) "Shown" else "Hidden" }) {
                    prefs.edit().putBoolean("mod_button", !buttonShown).apply(); (activity as? GuestActivity)?.modButton(); badge(); reopen()
                },
                Item("📐", "Menu size", value = { if (prefs.getFloat("size2", 1f) > 1f) "Big" else "Normal" }) {
                    prefs.edit().putFloat("size2", if (prefs.getFloat("size2", 1f) > 1f) 1f else 1.25f).apply(); reopen()
                },
                Item("💾", "Save game") { send(43, done = "Saved") },
                Item("↻", "Undo cheats, old save", ask = true) { restore("before") },
                Item("📤", "Share log") { close(); host.shareLog() },
                Item("↻", "Restart game", ask = true) { host.restart() },
            ) },
            Item("🗑", "Turn everything off", red = true) { allOff() },
        )
    }

    private var photo = false

    // ---- frames a second and the battery's heat, at the top of the screen; they stay on for the next start ----

    private var meter: PopupWindow? = null
    private var meterFrames = 0
    private var meterAt = 0L

    private fun flip(key: String) { prefs.edit().putBoolean(key, !prefs.getBoolean(key, false)).apply(); meter(); reopen() }

    /** Shows or hides the line; also called when the game's window is there. */
    fun meter() {
        ui.removeCallbacks(meterBeat)
        if (prefs.getBoolean("meter_fps", false) || prefs.getBoolean("meter_heat", false)) {
            meterFrames = GuestPresent.pictures; meterAt = System.nanoTime(); ui.postDelayed(meterBeat, 1000)
        } else hideMeter()
    }
    fun hideMeter() { ui.removeCallbacks(meterBeat); runCatching { meter?.dismiss() }; meter = null }

    private val meterBeat = object : Runnable {
        override fun run() {
            if (activity.isFinishing || activity.isDestroyed) { hideMeter(); return }
            ui.postDelayed(this, 1000)
            val now = System.nanoTime(); val seen = GuestPresent.pictures
            val fps = ((seen - meterFrames) * 1e9 / maxOf(now - meterAt, 1L)).roundToInt()
            meterFrames = seen; meterAt = now
            if (photo || File(activity.filesDir, "rio_clean").exists()) { runCatching { meter?.dismiss() }; meter = null; return }
            val heat = if (prefs.getBoolean("meter_heat", false)) activity.registerReceiver(null, android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED))
                ?.getIntExtra(android.os.BatteryManager.EXTRA_TEMPERATURE, 0)?.takeIf { it > 0 }?.div(10f) else null
            val text = listOfNotNull(if (prefs.getBoolean("meter_fps", false)) "$fps fps" else null, heat?.let { "%.0f °C".format(it) }).joinToString("   ")
            val color = when { heat == null || heat < 40f -> Color.WHITE; heat < 45f -> 0xFFFFA726.toInt(); else -> RED }
            val view = meter?.contentView as? TextView
            if (view != null) { view.text = text; view.setTextColor(color); return }
            runCatching {
                val fresh = label(text, 11f, color, true).apply { setShadowLayer(3f, 0f, 1f, Color.BLACK); alpha = 0.85f; gravity = Gravity.CENTER }
                meter = PopupWindow(fresh, dp(190),  // room for the longest line: the window does not grow with its text
                    WindowManager.LayoutParams.WRAP_CONTENT, false).apply {
                    isTouchable = false
                    showAtLocation(activity.window.decorView, Gravity.TOP or Gravity.CENTER_HORIZONTAL, 0, dp(32))
                }
            }.onFailure { meter = null }  // the window is not there yet: the next second tries again
        }
    }

    // ---- the button at a door: the game shows nothing there and opens only for somebody who walks right into it ----

    private var door: PopupWindow? = null
    private var doorBits = 0
    private var doorAfter = 0L
    private val doorNames = mapOf("Ni" to "nightclub", "Ba" to "bank", "Me" to "meth lab", "Mo" to "morgue", "Fa" to "favela house", "La" to "Larissa's house", "Pe" to "penthouse", "Ya" to "yacht")
    fun doors() { ui.removeCallbacks(doorBeat); ui.postDelayed(doorBeat, 1000) }
    fun hideDoor() { runCatching { door?.dismiss() }; door = null; doorBits = 0 }
    private val doorBeat = object : Runnable {
        override fun run() {
            if (activity.isFinishing || activity.isDestroyed) { hideDoor(); return }
            ui.postDelayed(this, 200)
            val ok = read() && !isOpen && !photo && !File(activity.filesDir, "rio_clean").exists() && System.currentTimeMillis() > doorAfter
            val bits = if (ok) info[10] and 0xFF.inv() else 0
            if (bits == doorBits) return
            hideDoor()
            if (bits == 0) return
            val name = doorNames["${(bits shr 16 and 255).toChar()}${(bits ushr 24).toChar()}"]
            val text = (if (pad?.active == true) pad!!.map.let { m -> "[ ${m.name(PadMap.FOOT.first { it.id == "use" })} ]\n" } else "") + when (bits shr 8 and 255) { 1 -> "ENTER" + (name?.let { "\n$it" } ?: ""); 2 -> "LEAVE"; else -> "RIDE" }
            runCatching {
                val view = label(text, 14f, Color.WHITE, true).apply {
                    gravity = Gravity.CENTER; setPadding(dp(18), dp(9), dp(18), dp(9))
                    background = GradientDrawable().apply { setColor(0xB3101010.toInt()); cornerRadius = dp(22).toFloat(); setStroke(maxOf(1, dp(1)), 0x99FFFFFF.toInt()) }
                    setOnClickListener { enterDoor() }
                }
                door = PopupWindow(view, WindowManager.LayoutParams.WRAP_CONTENT, WindowManager.LayoutParams.WRAP_CONTENT, false).apply {
                    isTouchable = true; isClippingEnabled = false; isSplitTouchEnabled = true
                    showAtLocation(activity.window.decorView, Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL, 0, dp(46))
                }
                doorBits = bits
            }.onFailure { door = null }
        }
    }
    /** The button at a door, by finger or by controller. */
    fun enterDoor() { if (door == null) return; hideDoor(); doorAfter = System.currentTimeMillis() + 5000; GuestNatives.rioMenuCommand(36, 0f, 0f, 0f, null) }

    // ---- the controller's page ----

    private var catching: PadMap.Action? = null
    private fun choice(icon: String, o: PadMap.Option) = Item(icon, o.name, value = { pad?.map?.let { it.step(o).let { i -> o.steps[i].first } } ?: "" }) { pad?.run { map.turn(o); save() }; reopen() }
    private fun action(list: List<PadMap.Action>, a: PadMap.Action) = Item("🎮", a.name, value = { if (catching === a) "Press a button…" else pad?.map?.name(a) ?: "" }) {
        val p = pad ?: return@Item
        if (p.name() == "None") { host.toast("Connect a controller first"); return@Item }
        if (catching === a) { catching = null; p.listen = null; return@Item reopen() }
        catching = a
        p.listen = { bit -> catching = null; if (bit != null) { p.map.assign(list, a, bit); p.save() }; reopen() }
        host.toast("${a.name}: press the button you want. Start = leave it"); reopen()
    }
    private fun controller(): List<Item> = listOf(
        Item("🎮", "Connected", value = { pad?.name()?.let { if (it.length > 15) it.take(14) + "…" else it } ?: "None" }) { host.toast(pad?.name() ?: "None") },
        Item("🎮", "Use controllers", value = { if (pad?.enabled != false) "ON" else "OFF" }) { pad?.run { enable(!enabled) }; reopen() },
        choice("🎮", PadMap.HOLD),
        head("Camera"),
        choice("🎥", PadMap.CAMX), choice("🎥", PadMap.CAMY), choice("🎥", PadMap.CURVE), choice("🎥", PadMap.INVERT),
        head("Sticks and triggers"),
        choice("🚗", PadMap.STEER), choice("🕹", PadMap.DEADL), choice("🕹", PadMap.DEADR), choice("🎯", PadMap.TRIGGER), choice("🕹", PadMap.SWAP), choice("🚶", PadMap.DMOVE),
        head("Buttons"),
        choice("🎮", PadMap.LAYOUT),
        open("🚶", "Buttons on foot") { PadMap.FOOT.map { action(PadMap.FOOT, it) } + buttonsBack() },
        open("🚗", "Buttons in a vehicle") { PadMap.CAR.map { action(PadMap.CAR, it) } + buttonsBack() },
        head("More"),
        choice("💥", PadMap.RUMBLE), choice("👆", PadMap.POINTER), choice("👁", PadMap.STAY),
        Item("↻", "Everything as made", ask = true) { pad?.run { map.allAsMade(); save() }; host.toast("Back to normal"); reopen() },
    )
    private fun buttonsBack() = Item("↻", "Buttons as made", ask = true) { pad?.run { map.buttonsAsMade(); save() }; reopen() }

    private fun number(i: Int) = Float.fromBits(info[i])
    private fun hour(): String { val h = number(5); return String.format(Locale.US, "%02d:%02d", h.toInt(), ((h - h.toInt()) * 60).toInt()) }

    // ---- the window ----

    fun toggleOpen() { catching = null; pad?.listen = null; if (isOpen) close() else { if (inCamera) toggle(FREECAM, false); open() } }

    private fun reopen() { if (isOpen) ui.post { close(); open() } }

    fun open() {
        if (isOpen || activity.isFinishing) return
        if (pages.isEmpty()) pages += main
        val window = PopupWindow(build(), dp(290), ViewGroup.LayoutParams.WRAP_CONTENT, false)
        window.isTouchable = true
        window.isOutsideTouchable = false
        window.isClippingEnabled = false
        popup = window
        show()
        runCatching { window.showAtLocation(activity.window.decorView, Gravity.TOP or Gravity.START, dp(12), dp(12)) }
            .onFailure { ArmbatLog.w("RioMenu", "open: $it"); popup = null; return }
        ui.post(beat)
        ArmbatLog.i("RioMenu", "opened")
    }

    fun close() {
        runCatching { popup?.dismiss() }
        popup = null
        confirming = null
    }

    fun destroy() { close(); hideMeter(); ui.removeCallbacks(doorBeat); hideDoor(); landing(); runCatching { camera?.dismiss() }; camera = null; runCatching { mark?.dismiss() }; mark = null }

    private val beat = object : Runnable {
        override fun run() {
            if (!isOpen) return
            foot()
            ui.postDelayed(this, 500)
        }
    }

    private fun foot() {
        status.text = if (read()) "${hour()}    Bodyguards: ${info[8]}    ${if (info[7] > 0) "★".repeat(info[7].coerceIn(0, 5)) else "No police"}"
        else "Continue your game first"
    }

    private fun count() = Integer.bitCount(on) + (if (run != 1f) 1 else 0) + (if (slow != 1f) 1 else 0) + (if (clock != 1f) 1 else 0)

    private fun label(text: String, size: Float, color: Int = Color.WHITE, bold: Boolean = false) = TextView(activity).apply {
        this.text = text; textSize = size * prefs.getFloat("size2", 1f); setTextColor(color); if (bold) typeface = Typeface.DEFAULT_BOLD
        isSingleLine = true
    }

    /** An emoji as a flat sign in one colour. */
    private fun sign(view: TextView, color: Int) {
        val r = Color.red(color).toFloat(); val g = Color.green(color).toFloat(); val b = Color.blue(color).toFloat()
        view.setLayerType(View.LAYER_TYPE_HARDWARE, Paint().apply {
            colorFilter = ColorMatrixColorFilter(ColorMatrix(floatArrayOf(0f, 0f, 0f, 0f, r, 0f, 0f, 0f, 0f, g, 0f, 0f, 0f, 0f, b, 0f, 0f, 0f, 1f, 0f)))
        })
    }

    @SuppressLint("ClickableViewAccessibility")
    private fun build(): View {
        val root = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            background = GradientDrawable().apply { setColor(PANEL); cornerRadius = dp(10).toFloat(); setStroke(maxOf(1, dp(1)), 0xFF2A2A2A.toInt()) }
            setOnTouchListener { _, _ -> true }
        }
        val top = LinearLayout(activity).apply { gravity = Gravity.CENTER_VERTICAL; setPadding(dp(14), dp(10), dp(6), dp(10)) }
        titleIcon = label("", 17f).apply { sign(this, GREEN) }
        top.addView(titleIcon, LinearLayout.LayoutParams(dp(34), ViewGroup.LayoutParams.WRAP_CONTENT))
        title = label("", 17f, GREEN, true)
        top.addView(title, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        top.addView(label("✕", 17f, Color.WHITE, true).apply { setPadding(dp(14), dp(4), dp(12), dp(4)); setOnClickListener { close() } })
        root.addView(top)
        root.addView(View(activity).apply { setBackgroundColor(0xFF2A2A2A.toInt()) }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, maxOf(1, dp(1))))
        list = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        // The game's stick stays free below the panel.
        val tallest = (activity.window.decorView.height * 0.56f).toInt()
        scroll = object : ScrollView(activity) {
            override fun onMeasure(w: Int, h: Int) = super.onMeasure(w, MeasureSpec.makeMeasureSpec(tallest, MeasureSpec.AT_MOST))
        }.apply { addView(list); isVerticalScrollBarEnabled = true }
        root.addView(scroll)
        status = label("", 12f, GREEN).apply { setPadding(dp(14), dp(8), dp(14), dp(9)) }
        root.addView(status)
        return root
    }

    private fun show() {
        if (!isOpen) return
        list.removeAllViews()
        val page = here
        title.text = page.name.uppercase(Locale.US)
        titleIcon.text = page.icon
        val items = (if (pages.size > 1) listOf(Item("←", "Back") { back() }) else emptyList()) + page.items()
        page.at = page.at.coerceIn(0, maxOf(items.size - 1, 0))
        while (page.at < items.size - 1 && items[page.at].head) page.at++
        rows = items.mapIndexed { i, item ->
            val view = LinearLayout(activity).apply { gravity = Gravity.CENTER_VERTICAL; setPadding(dp(14), dp(9), dp(14), dp(9)) }
            if (item.head) view.setPadding(dp(14), dp(if (i < 2) 6 else 13), dp(14), dp(3)) else view.setOnClickListener { page.at = i; press(item) }
            list.addView(view)
            item to view
        }
        paint()
        foot()
        scroll.post { reveal() }
    }

    private fun paint() = rows.forEachIndexed { i, (item, view) ->
        val chosen = i == here.at
        val sure = item.ask && confirming != null && confirmName == item.name
        val color = if (chosen) Color.BLACK else if (item.red) RED else Color.WHITE
        view.background = if (chosen) GradientDrawable().apply { setColor(if (item.red) RED else GREEN) } else null
        view.removeAllViews()
        if (item.head) { view.addView(label(item.name.uppercase(Locale.US), 11f, GREEN, true)); return@forEachIndexed }
        view.addView(label(item.icon, 15f).apply { sign(this, color) }, LinearLayout.LayoutParams(dp(34), ViewGroup.LayoutParams.WRAP_CONTENT))
        view.addView(label(if (sure) "Sure? Tap again" else item.name, 15f, color, true), LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        val right = item.value?.invoke() ?: if (item.page != null) "›" else ""
        if (right.isNotEmpty()) view.addView(label(right, if (item.page != null) 18f else 14f, when {
            chosen -> Color.BLACK
            right == "OFF" -> DIM
            item.page != null -> Color.WHITE
            else -> GREEN
        }, true))
    }

    private fun reveal() {
        val view = rows.getOrNull(here.at)?.second ?: return
        if (view.top < scroll.scrollY || view.bottom > scroll.scrollY + scroll.height) scroll.scrollTo(0, maxOf(0, view.top - scroll.height / 2))
    }

    private fun press(item: Item) {
        if (item.page != null) { confirming = null; pages += item.page; item.page.at = 1; return show() }
        if (item.ask && (confirming == null || confirmName != item.name)) { confirming = item; confirmName = item.name; return paint() }
        confirming = null
        val page = here
        item.run()
        if (!isOpen || page !== here) return
        // Lists that change with what was done are built again, the others only repainted.
        if (page.name == "My places") show() else paint()
    }

    /** One step back; false when there was nothing to go back to. */
    fun back(): Boolean {
        if (inCamera && !isOpen) { toggle(FREECAM, false); return true }
        if (flying && !isOpen) { toggle(NOCLIP, false); return true }
        if (!isOpen) return false
        confirming = null
        if (catching != null) { catching = null; pad?.listen = null }
        if (pages.size > 1) { pages.removeAt(pages.size - 1); show() } else close()
        return true
    }

    // ---- with a controller ----

    /** move: up and down; side: right opens or changes, left goes back; press: do it. */
    fun pad(move: Int, side: Int, press: Boolean, pinIt: Boolean) {
        if (!isOpen || rows.isEmpty()) return
        if (move != 0) { do here.at = (here.at + move + rows.size) % rows.size while (rows[here.at].first.head); confirming = null; paint(); reveal() }
        val item = rows[here.at].first
        if (side < 0) { if (pages.size > 1) back() } else if (press || side > 0 && (item.page != null || item.value != null)) press(item)
    }

    // ---- a mark on the screen while something is on ----

    private var mark: PopupWindow? = null

    /** Hidden unless he asks for it (28 Dec); volume down three times opens the menu either way. */
    val buttonShown get() = prefs.getBoolean("mod_button", false)
    fun firstHint(): Boolean = !buttonShown && !prefs.getBoolean("mod_hint", false).also { prefs.edit().putBoolean("mod_hint", true).apply() }

    private fun badge() {
        val n = count()
        if (n == 0 || !buttonShown || pad?.active == true || photo || File(activity.filesDir, "rio_clean").exists()) { runCatching { mark?.dismiss() }; mark = null; return }
        val text = "MOD $n"
        (mark?.contentView as? TextView)?.let { it.text = text; return }
        runCatching {
            val view = label(text, 9f, GREEN, true).apply { alpha = 0.7f; setPadding(dp(6), dp(2), dp(6), dp(2)) }
            mark = PopupWindow(view, WindowManager.LayoutParams.WRAP_CONTENT, WindowManager.LayoutParams.WRAP_CONTENT, false).apply {
                isTouchable = false
                showAtLocation(activity.window.decorView, Gravity.TOP or Gravity.CENTER_HORIZONTAL, 0, dp(14))
            }
        }
    }

    // ---- flying through everything: a stick at the left, up, down and stop at the right; the rest of the screen stays the game's ----

    private val flight = ArrayList<PopupWindow>()
    val flying get() = on and NOCLIP != 0

    private fun openFlight() {
        if (on and FREECAM != 0) toggle(FREECAM, false)
        close()
        landing()
        move = floatArrayOf(0f, 0f, 0f)
        fun window(view: View, w: Int, h: Int, gravity: Int, x: Int, y: Int) = runCatching {
            flight += PopupWindow(view, w, h, false).apply {
                isTouchable = true; isClippingEnabled = false; isSplitTouchEnabled = true
                showAtLocation(activity.window.decorView, gravity, x, y)
            }
        }.onFailure { ArmbatLog.w("RioMenu", "flight: $it") }
        val d = density
        window(FlyPad(activity, true), (200 * d).toInt(), (200 * d).toInt(), Gravity.BOTTOM or Gravity.START, (20 * d).toInt(), (10 * d).toInt())
        window(FlyPad(activity, false), (72 * d).toInt(), (216 * d).toInt(), Gravity.CENTER_VERTICAL or Gravity.END, (10 * d).toInt(), 0)
        push(); badge()
        host.toast("Look with your right thumb, ✕ stops flying")
    }

    private fun landing() { flight.forEach { runCatching { it.dismiss() } }; flight.clear() }

    private fun closeFlight() {
        landing()
        on = on and NOCLIP.inv()
        move = floatArrayOf(0f, 0f, 0f)
        push(); badge()
    }

    /** With a controller: left stick, triggers down and up. */
    fun flyMe(lx: Float, ly: Float, down: Float, up: Float) {
        val now = floatArrayOf(-ly * flySpeed, lx * flySpeed, (up - down) * flySpeed * 0.6f)
        if (!now.contentEquals(move)) { move = now; push() }
    }

    private inner class FlyPad(context: Context, private val stick: Boolean) : View(context) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private var x = 0f; private var y = 0f
        override fun onDraw(canvas: Canvas) {
            val r = width / 2f
            if (stick) {
                paint.color = 0x55000000; canvas.drawCircle(r, r, r * 0.95f, paint)
                paint.color = 0xBBFFFFFF.toInt(); canvas.drawCircle(r + x * r * 0.6f, r + y * r * 0.6f, r * 0.34f, paint)
                return
            }
            paint.textAlign = Paint.Align.CENTER; paint.typeface = Typeface.DEFAULT_BOLD
            for ((i, text) in listOf("✕", "▲", "▼").withIndex()) {
                val cy = height * (i * 2 + 1) / 6f
                paint.color = 0x77000000; canvas.drawCircle(r, cy, r * 0.9f, paint)
                paint.color = Color.WHITE; paint.textSize = r * 0.8f; canvas.drawText(text, r, cy + r * 0.28f, paint)
            }
        }
        @SuppressLint("ClickableViewAccessibility")
        override fun onTouchEvent(ev: MotionEvent): Boolean {
            val up = ev.actionMasked == MotionEvent.ACTION_UP || ev.actionMasked == MotionEvent.ACTION_CANCEL
            if (stick) {
                val r = width / 2f
                x = if (up) 0f else ((ev.x - r) / (r * 0.8f)); y = if (up) 0f else ((ev.y - r) / (r * 0.8f))
                val m = kotlin.math.hypot(x, y); if (m > 1f) { x /= m; y /= m }
                move[0] = -y * flySpeed; move[1] = x * flySpeed
            } else {
                val at = (ev.y * 3 / height).toInt()
                if (ev.actionMasked == MotionEvent.ACTION_DOWN && at == 0) { ui.post { toggle(NOCLIP, false) }; return true }
                move[2] = if (up || at == 0) 0f else (if (at == 1) 0.6f else -0.6f) * flySpeed
            }
            push(); invalidate()
            return true
        }
    }

    // ---- the free camera's controls ----

    private fun openCamera() {
        if (flying) closeFlight()
        close()
        runCatching {
            val view = CameraPad(activity)
            camera = PopupWindow(view, ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT, false).apply {
                isTouchable = true; isClippingEnabled = false
                showAtLocation(activity.window.decorView, Gravity.TOP or Gravity.START, 0, 0)
            }
        }.onFailure { ArmbatLog.w("RioMenu", "camera: $it") }
        if (photo) { on = on or NOHUD or FROZEN }
        push(); badge()
    }

    private fun closeCamera() {
        if (camera == null) return
        runCatching { camera?.dismiss() }
        camera = null
        move = floatArrayOf(0f, 0f, 0f); look = floatArrayOf(0f, 0f)
        on = on and FREECAM.inv()
        if (photo) { photo = false; on = on and (NOHUD or FROZEN).inv() }
        push(); badge()
    }

    /** The controller flies the camera: sticks, and the triggers for down and up. */
    fun fly(lx: Float, ly: Float, rx: Float, ry: Float, down: Float, up: Float) {
        if (!inCamera) return
        move = floatArrayOf(-ly * 1500f, lx * 1500f, (up - down) * 1000f)
        look = floatArrayOf(-rx * 110f, -ry * 80f)
        push()
    }

    private inner class CameraPad(context: Context) : View(context) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val sticks = HashMap<Int, FloatArray>()     // finger -> where it landed, where it is
        private val small = 34 * density
        private fun exit() = floatArrayOf(width / 2f, small * 1.4f)
        private fun up() = floatArrayOf(width - small * 1.6f, height * 0.36f)
        private fun down() = floatArrayOf(width - small * 1.6f, height * 0.36f + small * 2.4f)
        private fun hit(p: FloatArray, x: Float, y: Float) = kotlin.math.hypot(p[0] - x, p[1] - y) < small * 1.2f

        override fun onDraw(canvas: Canvas) {
            paint.textAlign = Paint.Align.CENTER
            paint.typeface = Typeface.DEFAULT_BOLD
            for ((p, text) in listOf(exit() to "✕", up() to "▲", down() to "▼")) {
                paint.color = 0x66000000; canvas.drawCircle(p[0], p[1], small, paint)
                paint.color = 0xCCFFFFFF.toInt(); paint.textSize = small * 0.8f; canvas.drawText(text, p[0], p[1] + small * 0.28f, paint)
            }
            if (sticks.isEmpty()) {
                paint.color = 0x99FFFFFF.toInt(); paint.textSize = 13 * density
                canvas.drawText("drag here to fly", width * 0.2f, height * 0.85f, paint)
                canvas.drawText("drag here to look", width * 0.75f, height * 0.85f, paint)
            }
            for (s in sticks.values) {
                paint.color = 0x55FFFFFF; canvas.drawCircle(s[0], s[1], small * 1.5f, paint)
                paint.color = 0xAAFFFFFF.toInt(); canvas.drawCircle(s[2], s[3], small * 0.6f, paint)
            }
        }

        @SuppressLint("ClickableViewAccessibility")
        override fun onTouchEvent(ev: MotionEvent): Boolean {
            val i = ev.actionIndex
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    val x = ev.getX(i); val y = ev.getY(i)
                    when {
                        hit(exit(), x, y) -> { toggle(FREECAM, false); return true }
                        hit(up(), x, y) -> move[2] = 800f
                        hit(down(), x, y) -> move[2] = -800f
                        else -> sticks[ev.getPointerId(i)] = floatArrayOf(x, y, x, y)
                    }
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                    if (sticks.remove(ev.getPointerId(i)) == null || ev.actionMasked == MotionEvent.ACTION_CANCEL) move[2] = 0f
                    if (ev.actionMasked != MotionEvent.ACTION_POINTER_UP) { sticks.clear(); move[2] = 0f }
                }
                else -> for (k in 0 until ev.pointerCount) sticks[ev.getPointerId(k)]?.let { it[2] = ev.getX(k); it[3] = ev.getY(k) }
            }
            move[0] = 0f; move[1] = 0f; look[0] = 0f; look[1] = 0f
            for (s in sticks.values) {
                val dx = ((s[2] - s[0]) / (small * 2.5f)).coerceIn(-1f, 1f)
                val dy = ((s[3] - s[1]) / (small * 2.5f)).coerceIn(-1f, 1f)
                if (s[0] < width / 2f) { move[0] = -dy * 1500f; move[1] = dx * 1500f } else { look[0] = -dx * 100f; look[1] = -dy * 70f }
            }
            push()
            invalidate()
            return true
        }
    }
}
