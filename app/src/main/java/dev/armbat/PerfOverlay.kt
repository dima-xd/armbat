package dev.armbat

import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Region
import android.graphics.Typeface
import android.hardware.display.DisplayManager
import android.os.BatteryManager
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.util.TypedValue
import android.view.Display
import android.view.MotionEvent
import android.view.View
import java.io.File
import java.util.Arrays
import java.util.Locale
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/** Stores which performance overlay sections are shown. */
object PerfOverlay {
    private const val PREFS = "armbat.overlay"

    /** Optional overlay sections; each one can be hidden independently. */
    enum class Part(val key: String) {
        Fps("fps"),
        FrameTime("frame_time"),
        Cpu("cpu"),
        Ram("ram"),
        Gpu("gpu"),
        Battery("battery"),
        Display("display"),
    }

    /** Resolved sections passed to a standalone launch in another process. */
    data class Launch(val parts: Set<Part>)

    fun show(context: Context, part: Part): Boolean =
        prefs(context).getBoolean(part.key, false)

    fun setShow(context: Context, part: Part, shown: Boolean) {
        prefs(context).edit().putBoolean(part.key, shown).commit()
    }

    fun shown(context: Context): Set<Part> =
        Part.entries.filter { show(context, it) }.toSet()

    private fun prefs(context: Context) =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
}

/** Holo Dark performance panel drawn above the guest surfaces. */
class PerfOverlayView(
    context: Context,
    private val targetRate: Float,
    parts: Set<PerfOverlay.Part>,
) : View(context) {
    private var showFps = PerfOverlay.Part.Fps in parts
    private var showFrameTime = PerfOverlay.Part.FrameTime in parts
    private var showCpu = PerfOverlay.Part.Cpu in parts
    private var showRam = PerfOverlay.Part.Ram in parts
    private var showGpu = PerfOverlay.Part.Gpu in parts
    private var showBattery = PerfOverlay.Part.Battery in parts
    private var showDisplay = PerfOverlay.Part.Display in parts
    private val density = resources.displayMetrics.density
    private val scaledDensity = TypedValue.applyDimension(
        TypedValue.COMPLEX_UNIT_SP, 1f, resources.displayMetrics,
    )
    private val labelSize = 9f * scaledDensity
    private val valueSize = 9.5f * scaledDensity
    private val rightLineHeight = labelSize * 1.35f
    private val rowHeight = valueSize * 1.5f

    private val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.create("sans-serif", Typeface.NORMAL)
        textSize = labelSize
        color = COLOR_LABEL
        setShadowLayer(1.5f * density, 0f, 0.5f * density, COLOR_SHADOW)
    }
    private val valuePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.create("sans-serif", Typeface.NORMAL)
        textSize = valueSize
        color = COLOR_TEXT
        setShadowLayer(1.5f * density, 0f, 0.5f * density, COLOR_SHADOW)
    }
    private val dimValuePaint = Paint(valuePaint).apply { color = COLOR_DIM }
    private val statusPaint = Paint(valuePaint)
    private val unitPaint = Paint(labelPaint)
    private val bigPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.create("sans-serif", Typeface.BOLD)
        textSize = 20f * scaledDensity
        color = COLOR_TEXT
        setShadowLayer(2f * density, 0f, 0.5f * density, COLOR_SHADOW)
    }
    private val accentPaint = Paint().apply {
        color = COLOR_ACCENT
        style = Paint.Style.FILL
    }
    private val graphPaint = Paint().apply {
        color = COLOR_GRAPH_BG
        style = Paint.Style.FILL
    }
    private val graphBorderPaint = Paint().apply {
        color = COLOR_GRAPH_BORDER
        style = Paint.Style.STROKE
        strokeWidth = 1f
    }
    private val graphLinePaint = Paint().apply {
        color = COLOR_GRAPH_LINE
        strokeWidth = 1f
        style = Paint.Style.STROKE
    }
    private val barPaint = Paint().apply { style = Paint.Style.FILL }

    private val handler = Handler(Looper.getMainLooper())
    private val appContext = context.applicationContext
    private val cpuSampler = CpuSampler()
    private val gpuReader = GpuReader()
    private val hasGpu: Boolean
        get() = showGpu && gpuReader.available

    private val frameTimes = LongArray(512)
    private val intervals = FloatArray(512)
    private val intervalEnds = LongArray(512)
    private val sortScratch = FloatArray(512)

    private var active = false
    private var attached = false
    private var ticks = 0

    private var liveFps: Float? = null
    private var avgFps: Float? = null
    private var lowFps: Float? = null
    private var frameMs: Float? = null
    private var intervalCount = 0

    private var cpuText = "--"
    private var ramText = "--"
    private var gpuText = "--"
    private var batteryText = "--"
    private var displayText = "--"

    private val ticker = object : Runnable {
        override fun run() {
            if (!active || !attached) return
            sample()
            invalidate()
            handler.postDelayed(this, INTERVAL_MS)
        }
    }

    init {
        setWillNotDraw(false)
        isClickable = false
        isFocusable = false
        importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
    }

    // Keep the overlay from subtracting a full-screen rect from the SurfaceView transparent hole.
    override fun gatherTransparentRegion(region: Region?): Boolean = false

    fun setActive(active: Boolean) {
        if (this.active == active) return
        this.active = active
        if (active && attached) {
            startTicker()
        } else {
            handler.removeCallbacks(ticker)
        }
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        attached = true
        if (active) startTicker()
    }

    override fun onDetachedFromWindow() {
        attached = false
        handler.removeCallbacks(ticker)
        super.onDetachedFromWindow()
    }

    override fun onTouchEvent(event: MotionEvent?): Boolean = false

    private fun startTicker() {
        handler.removeCallbacks(ticker)
        ticker.run()
    }

    private fun sample() {
        if (showFps || showFrameTime) sampleFrames()
        if (showCpu) cpuSampler.sample()?.let { cpuText = it }
        if (ticks % 5 == 0) {
            if (showRam) sampleMemory()
            if (showBattery) sampleBattery()
            if (showDisplay) sampleDisplay()
        }
        if (hasGpu) gpuReader.read()?.let { gpuText = it }
        ticks++
    }

    private fun sampleFrames() {
        val count = runCatching { GuestNatives.perfFrames(frameTimes) }.getOrDefault(0)
        intervalCount = 0
        if (count < 2) {
            liveFps = null
            avgFps = null
            lowFps = null
            frameMs = null
            return
        }
        val newest = frameTimes[count - 1]
        val now = System.nanoTime()
        if (newest <= 0L || now - newest > STALE_NS) {
            liveFps = null
            avgFps = null
            lowFps = null
            frameMs = null
            return
        }
        var first = count - 1
        while (first > 0 && newest - frameTimes[first - 1] <= WINDOW_NS) {
            first--
        }
        var index = if (first > 0) first else 1
        var total = 0f
        while (index < count) {
            val delta = frameTimes[index] - frameTimes[index - 1]
            index++
            if (delta <= 0L || delta >= 1_000_000_000L) continue
            val ms = delta / 1_000_000f
            intervals[intervalCount] = ms
            intervalEnds[intervalCount] = frameTimes[index - 1]
            intervalCount++
            total += ms
        }
        if (intervalCount == 0) {
            liveFps = null
            avgFps = null
            lowFps = null
            frameMs = null
            return
        }
        val avgMs = total / intervalCount
        avgFps = 1000f / avgMs
        frameMs = intervals[intervalCount - 1]

        val liveStart = newest - 1_000_000_000L
        var liveCount = 0
        var liveTotal = 0f
        for (i in 0 until intervalCount) {
            if (intervalEnds[i] >= liveStart) {
                liveTotal += intervals[i]
                liveCount++
            }
        }
        liveFps = if (liveCount > 0) 1000f / (liveTotal / liveCount) else 1000f / frameMs!!

        System.arraycopy(intervals, 0, sortScratch, 0, intervalCount)
        Arrays.sort(sortScratch, 0, intervalCount)
        val worstCount = max(1, (intervalCount + 99) / 100)
        var worstTotal = 0f
        for (i in intervalCount - worstCount until intervalCount) {
            worstTotal += sortScratch[i]
        }
        lowFps = 1000f / (worstTotal / worstCount)
    }

    private fun sampleMemory() {
        val am = appContext.getSystemService(Context.ACTIVITY_SERVICE) as? ActivityManager
        if (am == null) {
            ramText = "--"
            return
        }
        val pssKb = runCatching {
            am.getProcessMemoryInfo(intArrayOf(Process.myPid())).firstOrNull()?.totalPss
        }.getOrNull()
        val info = ActivityManager.MemoryInfo()
        val gotInfo = runCatching { am.getMemoryInfo(info) }.isSuccess
        val pssMb = pssKb?.takeIf { it > 0 }?.let { it / 1024 }
        val avail = if (gotInfo && info.availMem > 0L) formatBytes(info.availMem) else null
        ramText = when {
            pssMb != null && avail != null -> "$pssMb MB / $avail free"
            pssMb != null -> "$pssMb MB"
            avail != null -> "$avail free"
            else -> "--"
        }
    }

    private fun formatBytes(bytes: Long): String {
        val gib = 1024.0 * 1024.0 * 1024.0
        return if (bytes >= gib.toLong()) {
            String.format(Locale.US, "%.1f GB", bytes / gib)
        } else {
            String.format(Locale.US, "%d MB", bytes / (1024L * 1024L))
        }
    }

    private fun sampleBattery() {
        val intent = runCatching {
            appContext.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        }.getOrNull()
        if (intent == null) {
            batteryText = "--"
            return
        }
        val level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
        val scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, -1)
        val percent = if (level >= 0 && scale > 0) {
            (level * 100f / scale).roundToInt().coerceIn(0, 100)
        } else {
            null
        }
        val tempTenths = if (intent.hasExtra(BatteryManager.EXTRA_TEMPERATURE)) {
            intent.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0)
        } else {
            0
        }
        val temp = if (tempTenths != 0 && tempTenths in -200..1000) tempTenths / 10f else null
        val text = buildString {
            if (percent != null) append("$percent%")
            if (temp != null) {
                if (isNotEmpty()) append(' ')
                append(String.format(Locale.US, "%.1f\u00B0C", temp))
            }
        }
        batteryText = if (text.isEmpty()) "--" else text
    }

    private fun sampleDisplay() {
        val dm = appContext.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        val mode = dm?.getDisplay(Display.DEFAULT_DISPLAY)?.mode
        val width: Int
        val height: Int
        val hz: Int
        if (mode != null) {
            width = mode.physicalWidth
            height = mode.physicalHeight
            hz = mode.refreshRate.roundToInt()
        } else {
            val metrics = resources.displayMetrics
            width = metrics.widthPixels
            height = metrics.heightPixels
            hz = targetFps().roundToInt()
        }
        displayText = if (width > 0 && height > 0) {
            "${width}x$height ${hz.coerceAtLeast(1)}Hz"
        } else {
            "--"
        }
    }

    private fun targetFps(): Float = targetRate.coerceIn(1f, 240f)

    private fun fpsColor(fps: Float): Int {
        val target = targetFps()
        return when {
            fps >= target * 0.9f -> COLOR_GREEN
            fps >= target * 0.6f -> COLOR_ORANGE
            else -> COLOR_RED
        }
    }

    private fun frameColor(ms: Float): Int {
        val targetMs = 1000f / targetFps()
        return when {
            ms <= targetMs / 0.9f -> COLOR_GREEN
            ms <= targetMs / 0.6f -> COLOR_ORANGE
            else -> COLOR_RED
        }
    }

    override fun onDraw(canvas: Canvas) {
        val viewWidth = width.toFloat()
        val viewHeight = height.toFloat()
        if (viewWidth <= 0f || viewHeight <= 0f) return

        val rows = ArrayList<Pair<String, String>>(5)
        if (showCpu) rows.add("CPU" to cpuText)
        if (showRam) rows.add("RAM" to ramText)
        if (hasGpu) rows.add("GPU" to gpuText)
        if (showBattery) rows.add("BAT" to batteryText)
        if (showDisplay) rows.add("DISP" to displayText)
        if (!showFps && !showFrameTime && rows.isEmpty()) return

        val target = targetFps()
        val targetMs = 1000f / target
        val left = dp(6f)
        val top = dp(6f)
        val panelWidth = min(viewWidth - left * 2f, dp(182f))
        if (panelWidth <= 0f) return
        val padding = dp(5f)
        val innerLeft = left + padding
        val innerRight = left + panelWidth - padding
        val innerWidth = innerRight - innerLeft
        if (innerWidth <= 0f) return

        val bigHeight = bigPaint.fontMetrics.bottom - bigPaint.fontMetrics.top
        val headerHeight = if (showFps) max(bigHeight, rightLineHeight * 2f) else 0f
        val accentHeight = dp(1.5f)
        val headerTop = top + padding
        val accentTop = headerTop + headerHeight
        val bodyTop = accentTop + accentHeight + dp(3f)
        val graphHeight = GRAPH_HEIGHT_DP * density
        val graphTop = if (showFrameTime) bodyTop + rowHeight + dp(1f) else bodyTop
        val graphBottom = graphTop + graphHeight
        val rowsTop = if (showFrameTime) graphBottom + dp(3f) else bodyTop
        canvas.drawRect(left, accentTop, left + panelWidth, accentTop + accentHeight, accentPaint)

        if (showFps) {
            val bigBaseline = headerTop - bigPaint.fontMetrics.top
            val live = liveFps
            val fpsText = live?.let { String.format(Locale.US, "%.0f", it) } ?: "--"
            bigPaint.color = live?.let { fpsColor(it) } ?: COLOR_DIM
            canvas.drawText(fpsText, innerLeft, bigBaseline, bigPaint)
            val unitX = innerLeft + bigPaint.measureText(fpsText) + dp(4f)
            canvas.drawText("FPS", unitX, bigBaseline, unitPaint)

            val rightPaint = Paint(valuePaint)
            var rightBaseline = headerTop - valuePaint.fontMetrics.top
            val avg = avgFps
            drawPair(
                canvas, innerRight, rightBaseline, "AVG",
                avg?.let { String.format(Locale.US, "%.1f", it) } ?: "--",
                if (avg != null) rightPaint else dimValuePaint,
            )
            rightBaseline += rightLineHeight
            val low = lowFps
            drawPair(
                canvas, innerRight, rightBaseline, "1% LOW",
                low?.let { String.format(Locale.US, "%.1f", it) } ?: "--",
                if (low != null) rightPaint else dimValuePaint,
            )
        }

        var labelWidth = 0f
        if (showFrameTime) labelWidth = labelPaint.measureText("FRAME")
        for ((label, _) in rows) labelWidth = max(labelWidth, labelPaint.measureText(label))
        val valueX = innerLeft + labelWidth + dp(4f)

        if (showFrameTime) {
            val bodyBaseline = bodyTop - valuePaint.fontMetrics.top
            canvas.drawText("FRAME", innerLeft, bodyBaseline, labelPaint)
            val currentMs = frameMs
            if (currentMs != null) {
                statusPaint.color = frameColor(currentMs)
                canvas.drawText(
                    String.format(Locale.US, "%.1f ms", currentMs),
                    valueX, bodyBaseline, statusPaint,
                )
            } else {
                canvas.drawText("--", valueX, bodyBaseline, dimValuePaint)
            }
            drawPair(
                canvas, innerRight, bodyBaseline, "TARGET",
                target.roundToInt().toString(), valuePaint,
            )

            canvas.drawRect(innerLeft, graphTop, innerRight, graphBottom, graphPaint)
            var maxMs = 0f
            for (i in 0 until intervalCount) maxMs = max(maxMs, intervals[i])
            val scaleMs = max(20f, max(maxMs * 1.05f, targetMs * 2f)).coerceAtMost(100f)
            val graphWidth = innerRight - innerLeft
            if (intervalCount > 0) {
                val step = dp(2f)
                val barCount = (graphWidth / step).toInt().coerceAtLeast(1)
                val barWidth = max(1f, step - dp(0.75f))
                val shown = min(barCount, intervalCount)
                val offset = barCount - shown
                val start = intervalCount - shown
                for (i in 0 until shown) {
                    val ms = intervals[start + i]
                    val heightFraction = (ms / scaleMs).coerceIn(0f, 1f)
                    val barHeight = max(1f, heightFraction * (graphHeight - 1f))
                    val x = innerLeft + (offset + i) * step
                    barPaint.color = frameColor(ms)
                    canvas.drawRect(x, graphBottom - barHeight, x + barWidth, graphBottom, barPaint)
                }
            }
            val targetY = graphBottom - (targetMs / scaleMs).coerceIn(0f, 1f) * (graphHeight - 1f)
            canvas.drawLine(innerLeft, targetY, innerRight, targetY, graphLinePaint)
            canvas.drawRect(innerLeft, graphTop, innerRight, graphBottom, graphBorderPaint)
        }

        var rowTop = rowsTop
        val metricsTop = valuePaint.fontMetrics.top
        for ((label, value) in rows) {
            val baseline = rowTop - metricsTop
            canvas.drawText(label, innerLeft, baseline, labelPaint)
            val empty = value == "--"
            canvas.drawText(value, valueX, baseline, if (empty) dimValuePaint else valuePaint)
            rowTop += rowHeight
        }
    }

    private fun drawPair(
        canvas: Canvas,
        right: Float,
        baseline: Float,
        label: String,
        value: String,
        valuePaint: Paint,
    ) {
        val valueWidth = valuePaint.measureText(value)
        val valueX = right - valueWidth
        canvas.drawText(value, valueX, baseline, valuePaint)
        val labelRight = valueX - dp(4f)
        canvas.drawText(label, labelRight - labelPaint.measureText(label), baseline, labelPaint)
    }

    private fun dp(value: Float): Float = value * density

    private class CpuSampler {
        private var prevProcessMs = -1L
        private var prevBusy = -1L
        private var prevTotal = -1L
        private var prevNanos = 0L
        private var hasSystem = false

        fun sample(): String? {
            val processMs = runCatching { Process.getElapsedCpuTime() }.getOrNull() ?: return null
            val system = readSystemJiffies()
            val now = System.nanoTime()
            if (prevProcessMs < 0L || now <= prevNanos) {
                prevProcessMs = processMs
                prevNanos = now
                if (system != null) {
                    prevBusy = system.first
                    prevTotal = system.second
                    hasSystem = true
                }
                return null
            }
            val elapsedMs = (now - prevNanos) / 1_000_000.0
            if (elapsedMs <= 0.0) return null
            val deltaProcess = (processMs - prevProcessMs).coerceAtLeast(0L)
            val processPercent = deltaProcess / elapsedMs * 100.0
            var systemPercent: Double? = null
            if (system != null) {
                if (hasSystem && prevBusy >= 0L && prevTotal >= 0L) {
                    val deltaTotal = system.second - prevTotal
                    val deltaBusy = system.first - prevBusy
                    if (deltaTotal > 0L && deltaBusy >= 0L) {
                        systemPercent = (deltaBusy.toDouble() / deltaTotal.toDouble() * 100.0)
                            .coerceIn(0.0, 100.0)
                    }
                }
                prevBusy = system.first
                prevTotal = system.second
                hasSystem = true
            }
            prevProcessMs = processMs
            prevNanos = now
            return if (systemPercent != null) {
                String.format(Locale.US, "%.0f%% / %.0f%% sys", processPercent, systemPercent)
            } else {
                String.format(Locale.US, "%.0f%%", processPercent)
            }
        }

        private fun readSystemJiffies(): Pair<Long, Long>? = runCatching {
            val reader = File("/proc/stat").bufferedReader()
            val line = reader.use { it.readLine() } ?: return null
            val tokens = line.trim().split(Regex("\\s+"))
            if (tokens.size < 9 || tokens[0] != "cpu") return null
            var total = 0L
            for (i in 1..8) total += tokens[i].toLongOrNull() ?: 0L
            val idle = (tokens[4].toLongOrNull() ?: 0L) + (tokens[5].toLongOrNull() ?: 0L)
            Pair((total - idle).coerceAtLeast(0L), total.coerceAtLeast(0L))
        }.getOrNull()
    }

    private class GpuReader {
        private val busyPaths = listOf(
            "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",
            "/sys/class/kgsl/kgsl-3d0/gpu_utilization",
        )
        private val freqPaths = listOf(
            "/sys/class/kgsl/kgsl-3d0/gpuclk",
            "/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq",
            "/sys/kernel/gpu/gpu_freq",
        )
        private var busyPath: String? = null
        private var freqPath: String? = null

        val available: Boolean
            get() = busyPath != null || freqPath != null

        init {
            for (path in busyPaths) {
                if (readNumber(path) != null) {
                    busyPath = path
                    break
                }
            }
            for (path in freqPaths) {
                if (readNumber(path) != null) {
                    freqPath = path
                    break
                }
            }
            if (freqPath == null) {
                val dir = File("/sys/class/devfreq")
                val entries = runCatching { dir.listFiles() }.getOrNull()
                if (entries != null) {
                    for (entry in entries) {
                        val name = entry.name.lowercase(Locale.US)
                        if (!name.contains("gpu") && !name.contains("kgsl") &&
                            !name.contains("g3d") && !name.contains("mali")
                        ) {
                            continue
                        }
                        val candidate = File(entry, "cur_freq").absolutePath
                        if (readNumber(candidate) != null) {
                            freqPath = candidate
                            break
                        }
                    }
                }
            }
        }

        fun read(): String? {
            val busy = busyPath?.let { readNumber(it) }?.coerceIn(0L, 100L)
            val rawFreq = freqPath?.let { readNumber(it) }
            val freqMhz = rawFreq?.let {
                when {
                    it >= 10_000_000L -> it / 1_000_000L
                    it >= 10_000L -> it / 1_000L
                    else -> it
                }
            }
            if (busy == null && freqMhz == null) return null
            return buildString {
                if (busy != null) append("$busy%")
                if (freqMhz != null) {
                    if (isNotEmpty()) append(" / ")
                    append("$freqMhz MHz")
                }
            }
        }

        private fun readNumber(path: String): Long? = runCatching {
            val text = File(path).readText()
            Regex("-?\\d+").find(text)?.value?.toLongOrNull()
        }.getOrNull()
    }

    private companion object {
        const val INTERVAL_MS = 200L
        const val GRAPH_HEIGHT_DP = 22f
        const val STALE_NS = 1_200_000_000L
        const val WINDOW_NS = 3_000_000_000L

        val COLOR_TEXT = 0xFFFFFFFF.toInt()
        val COLOR_DIM = 0xFFAAAAAA.toInt()
        val COLOR_LABEL = 0xFFAAAAAA.toInt()
        val COLOR_GREEN = 0xFF99CC00.toInt()
        val COLOR_ORANGE = 0xFFFFBB33.toInt()
        val COLOR_RED = 0xFFFF4444.toInt()
        val COLOR_ACCENT = 0xFF33B5E5.toInt()
        val COLOR_SHADOW = 0xE0000000.toInt()
        val COLOR_GRAPH_BG = 0x1A000000.toInt()
        val COLOR_GRAPH_BORDER = 0x40333333.toInt()
        val COLOR_GRAPH_LINE = 0xCC33B5E5.toInt()
    }
}
