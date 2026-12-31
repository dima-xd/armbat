package dev.armbat

import android.app.ActivityManager
import android.content.Context
import android.opengl.EGL14
import android.opengl.GLES20
import java.io.File

/**
 * The four presets, and which of them suits a device. Up to 1.0.3 a first start knew two answers, Low under 4.5 GB or 2.25 GHz and High for everybody else, so nearly all phones ran High ("why are people
 * default on max, auto doesn't seem to even work, it should be different for everyone based on specs", 31 Dec 22:05). A gigahertz says little: 2.4 of them are twice as fast in one core as in another.
 */
internal object Fit {
    class Quality(val name: String, val file: String?, val tune: Map<String, String>, val streets: String? = null)

    val normal = mapOf("4096" to "1.0", "88" to "30720", "76" to "81000000", "4127" to "0", "4120" to "0", "92" to "60000", "96" to "120000", "212" to "34000", "228" to "42000")

    /** Nothing changes by itself any more (28 Dec): each preset says how large, how far and how many. */
    val qualities = listOf(
        Quality("Low", "0.6 1 hand", normal + mapOf("4096" to "1.5", "88" to "7680", "76" to "18000000", "4127" to "-1", "4120" to "0.5", "92" to "30000"), "100"),
        Quality("Medium", "0.8 0 hand", normal + mapOf("4120" to "0.5"), "75"), Quality("High", "1.0 0 hand", normal, "100"),
        Quality("Max", "1.0 0 max", normal + mapOf("4096" to "0.25", "88" to "30720", "212" to "50000", "228" to "58000", "92" to "160000", "96" to "320000"), "150"),   // GuestActivity brings older files up to this
    )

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

    /** The highest preset for a graphics chip, by its name; 3 when it is not known. */
    fun chip(name: String): Int {
        val n = Regex("\\d{2,4}").find(name)?.value?.toInt() ?: 0
        return when {
            name.contains("Adreno", true) -> when { n < 200 -> 3; n < 612 -> 0; n < 640 || n in 641..643 || n == 710 -> 1; n < 735 -> 2; else -> 3 }
            name.contains("Immortalis", true) -> 3
            name.contains("Mali-T", true) -> 0
            name.contains("Mali", true) -> when (n) { 31, 51, 52 -> 0; 57, 68, 71, 72, 76, 615 -> 1; 77, 78, 310, 510, 610, 710 -> if (n < 600 && n > 100) 1 else 2; else -> 3 }
            name.contains("Xclipse", true) -> when { n < 900 -> 1; n < 940 -> 2; else -> 3 }
            name.contains("PowerVR", true) || name.contains("IMG", true) -> if (name.contains("GE8") || name.contains("BXM")) 0 else 1
            else -> 3
        }
    }

    /** Which preset: the weakest of processor, graphics chip and memory decides. */
    fun preset(speed: Double, chip: String, gigabytes: Double): Int = minOf(
        when { speed <= 0 -> 2; speed < 2.0 -> 0; speed < 3.7 -> 1; speed < 6.0 -> 2; else -> 3 },
        chip(chip), when { gigabytes < 4.5 -> 0; gigabytes < 6.5 -> 1; else -> 3 },
    )

    /** For this device. Asked at the first start and whenever Auto is chosen; nothing changes by itself afterwards. */
    fun here(context: Context): Int {
        val memory = ActivityManager.MemoryInfo().also { (context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager).getMemoryInfo(it) }.totalMem / 1e9
        val hertz = (0 until Runtime.getRuntime().availableProcessors()).map { runCatching { File("/sys/devices/system/cpu/cpu$it/cpufreq/cpuinfo_max_freq").readText().trim().toInt() }.getOrDefault(0) }
        val speed = speed(runCatching { File("/proc/cpuinfo").readText() }.getOrDefault(""), hertz); val gpu = runCatching { gpu() }.getOrDefault("")
        val n = preset(speed, gpu, memory)
        ArmbatLog.i("RioFit", "processor %.1f, graphics \"%s\" (%d), memory %.1f GB: %s".format(java.util.Locale.ROOT, speed, gpu, chip(gpu), memory, qualities[n].name))
        return n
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
        val low = to.name == "Low"; val small = low || to.name == "Medium"
        put("rio_quality", to.file); put("rio_budget", to.streets); put("rio_models", if (low) "0" else null); put("rio_carpics", if (small) "0" else null)
        put("rio_parts", if (small) "0" else null); put("rio_posts", if (low) "0" else null); put("rio_grain", if (small) "0" else null)
    }

    /**
     * The first start, and once for everybody who still has what the first start of 1.0.0 to 1.0.3 wrote and never chose anything: the preset that suits the device, shown as Auto in the menu.
     * Whoever chose a preset or changed a single setting keeps it.
     */
    fun first(context: Context, dir: File, tune: File) {
        val prefs = context.getSharedPreferences("rio_menu", Context.MODE_PRIVATE); if (prefs.contains("auto_is")) return
        val who = File(dir, "rio_quality").let { if (it.exists()) it.readText().trim() else "" }; val lines = tune.readLines()
        val now = lines.associate { it.trim().substringBefore(' ') to it.trim().substringAfter(' ') }
        if (who.endsWith("hand") || who.endsWith("max")) {
            val as_ = qualities.firstOrNull { it.file == who && (it.name == "Low" || it.name == "High") } ?: return
            if (prefs.getInt("look", -1) != -1 || prefs.contains("style") || File(dir, "rio_look").exists() || File(dir, "rio_budget").let { it.exists() && it.readText().trim() != "100" }) return
            if (as_.tune.any { (k, v) -> now[k]?.toFloatOrNull() != v.toFloat() }) return
        }
        val n = here(context); val to = qualities[n]
        tune.writeText((lines.filter { it.isNotBlank() && it.trim().substringBefore(' ') !in to.tune } + to.tune.map { "${it.key} ${it.value}" }).joinToString("\n", postfix = "\n"))
        files(dir, to); prefs.edit().putInt("auto_is", n).apply()
    }
}
