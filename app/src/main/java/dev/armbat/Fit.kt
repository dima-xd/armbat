package dev.armbat

import android.app.ActivityManager
import android.content.Context
import android.opengl.EGL14
import android.opengl.GLES20
import java.io.File

/**
 * The seven presets, and Auto: what suits this very device. Up to 1.0.3 a first start knew two answers, Low under 4.5 GB or 2.25 GHz and High for everybody else ("why are people default on max, auto
 * doesn't seem to even work, it should be different for everyone based on specs" ... "more options for all devices based of teraflops, ram and cpu power", 31 Dec 22:05 and 22:19).
 * How sharp the picture is drawn is a setting of its own, files/rio_res: no preset touches it, native is the default ("always native ... resolution scaler in settings", 31 Dec 22:42).
 */
internal object Fit {
    class Quality(val name: String, val file: String?, val tune: Map<String, String>, val streets: String? = null)

    val normal = mapOf("4096" to "1.0", "88" to "30720", "76" to "81000000", "4127" to "0", "4120" to "0", "92" to "60000", "96" to "120000", "212" to "34000", "228" to "42000")

    /** The names are short because "Auto (Medium)" has to stand between the arrows of the game's own menu, 13 letters at most. Nothing changes by itself any more (28 Dec): each preset says how large, how far and how many. Low, Medium, High and Max are those of 1.0.0. */
    val qualities = listOf(
        Quality("Lowest", "1.0 1 hand", normal + mapOf("4096" to "2.0", "88" to "7680", "76" to "18000000", "4127" to "-1", "4120" to "0.5", "92" to "22000"), "50"),
        Quality("Low", "1.0 1 hand", normal + mapOf("4096" to "1.5", "88" to "7680", "76" to "18000000", "4127" to "-1", "4120" to "0.5", "92" to "30000"), "100"),
        Quality("Medium", "1.0 0 hand", normal + mapOf("4120" to "0.5"), "75"), Quality("High", "1.0 0 hand", normal, "100"),
        Quality("High+", "1.0 0 hand", normal + mapOf("4096" to "0.75", "92" to "90000", "96" to "180000"), "100"),
        Quality("Ultra", "1.0 0 hand", normal + mapOf("4096" to "0.4", "212" to "50000", "228" to "58000", "92" to "90000", "96" to "180000"), "125"),
        Quality("Max", "1.0 0 max", normal + mapOf("4096" to "0.25", "88" to "30720", "212" to "50000", "228" to "58000", "92" to "160000", "96" to "320000"), "150"),   // GuestActivity brings older files up to this
    )
    val MAX = qualities.lastIndex

    /** Work of one core in one tick, Cortex-A76 = 1. The game runs on one core, so the fastest one counts. By maker and part number out of /proc/cpuinfo; estimates from public single-core results. */
    private val cores = mapOf(
        "41:d03" to 0.4, "41:d04" to 0.3, "41:d05" to 0.5, "41:d07" to 0.65, "41:d08" to 0.7, "41:d09" to 0.72, "41:d0a" to 0.85, "41:d0b" to 1.0, "41:d0d" to 1.2, "41:d41" to 1.28, "41:d44" to 1.5,
        "41:d46" to 0.5, "41:d47" to 1.35, "41:d48" to 1.6, "41:d4d" to 1.4, "41:d4e" to 1.8, "41:d80" to 0.55, "41:d81" to 1.45, "41:d82" to 2.0, "41:d85" to 2.3, "41:d87" to 1.55,
        "51:800" to 0.72, "51:801" to 0.4, "51:802" to 0.85, "51:803" to 0.5, "51:804" to 1.0, "51:805" to 0.5, "51:001" to 2.2, "51:002" to 2.2,
        "53:001" to 0.75, "53:002" to 0.95, "53:003" to 1.1, "53:004" to 1.2, "48:d40" to 1.05,
    )

    /** The best core: work in a tick times gigahertz; 0 = not to be found out. hertz: the highest speed of each core in kHz. */
    fun speed(cpuinfo: String, hertz: List<Int>): Double {
        var core = -1; var maker = ""; val kinds = HashMap<Int, String>()
        for (line in cpuinfo.lines()) {
            val key = line.substringBefore(':').trim(); val value = line.substringAfter(':', "").trim().lowercase().removePrefix("0x")
            when (key) { "processor" -> core = value.toIntOrNull() ?: core; "CPU implementer" -> maker = value; "CPU part" -> if (core >= 0) kinds[core] = "$maker:${value.padStart(3, '0')}" }
        }
        return hertz.withIndex().maxOfOrNull { (i, h) -> val ghz = h / 1e6; ghz * (cores[kinds[i]] ?: if (ghz >= 3) 1.5 else 1.0) } ?: 0.0
    }

    /** Teraflops (32 bit) of the graphics chips; Adreno out of Wikipedia's table (highest clock), Mali per core out of the same for the usual number of cores, Xclipse and the newest Mali by benchmark. */
    private val adreno = sortedMapOf(504 to 0.03, 505 to 0.06, 506 to 0.07, 508 to 0.12, 509 to 0.11, 510 to 0.16, 512 to 0.17, 530 to 0.33, 540 to 0.36, 608 to 0.11, 610 to 0.24, 612 to 0.23, 613 to 0.26, 615 to 0.22,
        616 to 0.31, 618 to 0.42, 619 to 0.46, 620 to 0.58, 630 to 0.73, 640 to 0.95, 642 to 0.75, 643 to 0.8, 644 to 1.01, 650 to 1.03, 660 to 1.38, 680 to 1.8, 690 to 2.1, 695 to 3.0, 702 to 0.1, 710 to 0.52,
        720 to 1.0, 722 to 1.18, 725 to 1.19, 730 to 1.84, 732 to 1.46, 735 to 1.69, 740 to 2.2, 750 to 3.07, 810 to 0.59, 825 to 2.36, 829 to 2.5, 830 to 3.69, 840 to 3.99)
    private val mali = mapOf(31 to (0.010 to 2), 51 to (0.02 to 4), 52 to (0.041 to 2), 57 to (0.122 to 2), 68 to (0.1 to 4), 71 to (0.025 to 8), 72 to (0.033 to 10), 76 to (0.05 to 10), 77 to (0.105 to 9),
        78 to (0.097 to 14), 310 to (0.08 to 2), 510 to (0.12 to 3), 610 to (0.165 to 4), 615 to (0.3 to 2), 620 to (0.3 to 3), 710 to (0.165 to 10), 715 to (0.33 to 7), 720 to (0.33 to 8), 725 to (0.33 to 8), 925 to (0.33 to 12))

    /** The chip's teraflops by its name; 0 = not known. */
    fun teraflops(name: String): Double {
        val n = Regex("\\d{2,4}").find(name)?.value?.toInt() ?: 0
        return when {
            name.contains("Adreno", true) -> when { n < 200 -> 0.0; n < 504 -> 0.02; n > 840 -> 4.0; else -> adreno[n] ?: adreno.entries.last { it.key <= n }.value }
            name.contains("Mali-T", true) -> 0.05
            name.contains("Mali", true) || name.contains("Immortalis", true) -> {
                val one = mali[n] ?: return if (n > 700 || name.contains("G1", true)) 3.0 else 0.0
                val own = Regex("M[CP](\\d+)").find(name)?.groupValues?.get(1)?.toInt()
                one.first * (own ?: if (n == 715 && name.contains("Immortalis", true)) 11 else one.second)
            }
            name.contains("Xclipse", true) -> when { n < 540 -> 0.8; n < 900 -> 1.0; n < 940 -> 1.4; n < 950 -> 2.3; else -> 2.8 }
            name.contains("PowerVR", true) || name.contains("IMG", true) -> if (name.contains("DXT") || name.contains("CXT")) 1.5 else 0.06
            else -> 0.0
        }
    }

    private fun step(value: Double, vararg limits: Double) = limits.count { value >= it }

    /** Which preset. speed: best core (see there); tera: teraflops, 0 = not known; gigabytes as Android tells them, a phone sold with 8 has about 7.5; dots: what is drawn natively, in millions. */
    fun pick(speed: Double, tera: Double, gigabytes: Double, dots: Double): Int {
        val chip = (if (tera > 0) tera else if (speed > 0) speed * 0.35 else 1.2) * (2.6 / maxOf(dots, 0.3)).coerceIn(0.5, 1.5)          // a phone with 1080 lines has 2.6 million; more dots leave less for each
        return minOf(if (speed <= 0) 3 else step(speed, 1.3, 2.0, 3.2, 4.0, 5.9, 7.0).coerceAtMost(MAX), step(chip, 0.15, 0.35, 0.9, 1.3, 2.0, 3.0), if (gigabytes < 6.5) step(gigabytes, 2.6, 4.5, 5.2) else if (gigabytes < 10) 5 else 6)
    }

    /**
     * How many pictures a second to aim for, for everybody who did not say it in the menu: 60 on what will not hold 90. Before, all aimed at 90, and a screen with 60 and 120 Hz only could end up at 120
     * without any limit: a Galaxy A55 ran its graphics chip at 100 % even on Low.
     */
    fun rate(speed: Double, tera: Double): Int = if ((speed > 0 && speed < 3.7) || (tera > 0 && tera < 0.95)) 60 else 90

    /** For this device. Asked at the first start and whenever Auto is chosen; nothing changes by itself afterwards. */
    fun here(context: Context): Int {
        val memory = ActivityManager.MemoryInfo().also { (context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager).getMemoryInfo(it) }.totalMem / 1e9
        val hertz = (0 until Runtime.getRuntime().availableProcessors()).map { runCatching { File("/sys/devices/system/cpu/cpu$it/cpufreq/cpuinfo_max_freq").readText().trim().toInt() }.getOrDefault(0) }
        val speed = speed(runCatching { File("/proc/cpuinfo").readText() }.getOrDefault(""), hertz); val gpu = runCatching { gpu() }.getOrDefault("")
        val screen = metrics(context)
        val lines = minOf(screen.widthPixels, screen.heightPixels, 1440).toDouble(); val dots = lines * lines * maxOf(screen.widthPixels, screen.heightPixels) / minOf(screen.widthPixels, screen.heightPixels) / 1e6
        val pick = pick(speed, teraflops(gpu), memory, dots)
        ArmbatLog.i("RioFit", "processor %.1f, graphics \"%s\" %.2f teraflops, memory %.1f GB, %.1f million dots: %s".format(java.util.Locale.ROOT, speed, gpu, teraflops(gpu), memory, dots, qualities[pick].name) + ", ${rate(speed, teraflops(gpu))} fps")
        File(context.filesDir, "rio_auto_fps").writeText("${rate(speed, teraflops(gpu))}\n")
        return pick
    }

    /** The name of the graphics chip, from a drawing surface of one dot. */
    private fun gpu(): String {
        if (EGL14.eglGetCurrentContext() != EGL14.EGL_NO_CONTEXT) return GLES20.glGetString(GLES20.GL_RENDERER) ?: ""
        val display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY); val v = IntArray(2); if (!EGL14.eglInitialize(display, v, 0, v, 1)) return ""
        val found = arrayOfNulls<android.opengl.EGLConfig>(1); val count = IntArray(1)
        EGL14.eglChooseConfig(display, intArrayOf(EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT, EGL14.EGL_NONE), 0, found, 0, 1, count, 0)
        val config = found[0] ?: return ""
        val context = EGL14.eglCreateContext(display, config, EGL14.EGL_NO_CONTEXT, intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE), 0)
        val surface = EGL14.eglCreatePbufferSurface(display, config, intArrayOf(EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE), 0)
        try { return if (EGL14.eglMakeCurrent(display, surface, surface, context)) GLES20.glGetString(GLES20.GL_RENDERER) ?: "" else "" }
        finally {       // not eglTerminate: the display is shared with the app's own drawing
            EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT); EGL14.eglDestroySurface(display, surface); EGL14.eglDestroyContext(display, context)
        }
    }

    /** All files that belong to a preset, except rio_tune.txt. */
    fun files(dir: File, to: Quality) {
        fun put(name: String, text: String?) { val f = File(dir, name); if (text == null) f.delete() else f.writeText(text + "\n") }
        val low = qualities.indexOf(to) <= 1; val small = qualities.indexOf(to) <= 2
        put("rio_quality", to.file); put("rio_budget", to.streets); put("rio_models", if (low) "0" else null); put("rio_carpics", if (small) "0" else null)
        put("rio_parts", if (small) "0" else null); put("rio_posts", if (low) "0" else null); put("rio_grain", if (small) "0" else null)
    }

    /**
     * The first start, and once for everybody who still has what the first start of 1.0.0 to 1.0.3 wrote and never chose anything: the preset that suits the device, shown as Auto in the menu.
     * Whoever chose a preset or changed a single setting keeps it.
     */
    fun first(context: Context, dir: File, tune: File) {
        try { choose(context, dir, tune) } finally { runCatching { resolution(context, dir) } }
    }

    /** Up to 1.0.3 Low drew 60 % of 1440 lines and Medium 80 %. Who chose one of them keeps as many lines, now as the setting Resolution. The game of 2011 keeps its own small picture. */
    private fun resolution(context: Context, dir: File) {
        val prefs = context.getSharedPreferences("rio_menu", Context.MODE_PRIVATE); if (prefs.contains("res_apart")) return
        val file = File(dir, "rio_quality"); val w = if (file.exists()) file.readText().trim().split(' ') else emptyList(); val old = w.getOrNull(0)?.toDoubleOrNull() ?: 1.0
        val m = metrics(context); val lines = minOf(m.widthPixels, m.heightPixels, 1440).toDouble()
        if (old < 1 && prefs.getInt("look", -1) != (if (prefs.contains("seven")) 9 else 6)) {
            val share = (old * 1440 / lines * 20).let { Math.round(it) / 20.0 }
            if (share < 1) File(dir, "rio_res").writeText("%.2f\n".format(java.util.Locale.ROOT, share.coerceAtLeast(0.5)))
            file.writeText("1.0 ${w.getOrElse(1) { "0" }} ${w.getOrElse(2) { "hand" }}\n")
        }
        prefs.edit().putBoolean("res_apart", true).apply()
    }

    @Suppress("DEPRECATION") private fun metrics(context: Context) = android.util.DisplayMetrics().also { (context.getSystemService(Context.WINDOW_SERVICE) as android.view.WindowManager).defaultDisplay.getRealMetrics(it) }

    private fun choose(context: Context, dir: File, tune: File) {
        val prefs = context.getSharedPreferences("rio_menu", Context.MODE_PRIVATE); if ((prefs.contains("auto_is") || prefs.getInt("look", -1) != -1) && File(dir, "rio_auto_fps").exists()) return
        val pick = here(context)                               // the pictures a second are for everybody, the preset only for who chose none
        if (prefs.contains("auto_is")) return
        val who = File(dir, "rio_quality").let { if (it.exists()) it.readText().trim() else "" }; val lines = tune.readLines()
        val now = lines.associate { it.trim().substringBefore(' ') to it.trim().substringAfter(' ') }
        if (who.endsWith("hand") || who.endsWith("max")) {
            val as_ = qualities.firstOrNull { who == (if (it.name == "Low") "0.6 1 hand" else if (it.name == "High") it.file else null) } ?: return
            if (prefs.getInt("look", -1) != -1 || prefs.contains("style") || File(dir, "rio_look").exists() || File(dir, "rio_budget").let { it.exists() && it.readText().trim() != "100" }) return
            if (as_.tune.any { (k, v) -> now[k]?.toFloatOrNull() != v.toFloat() }) return
        }
        val to = qualities[pick]
        tune.writeText((lines.filter { it.isNotBlank() && it.trim().substringBefore(' ') !in to.tune } + to.tune.map { "${it.key} ${it.value}" }).joinToString("\n", postfix = "\n"))
        files(dir, to); File(dir, "rio_res").delete(); prefs.edit().putInt("auto_is", pick).apply()
    }
}
