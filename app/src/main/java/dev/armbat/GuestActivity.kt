package dev.armbat

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.graphics.Color
import android.graphics.Typeface
import android.os.Bundle
import android.view.Gravity
import android.view.KeyEvent
import android.view.WindowManager
import android.widget.TextView
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.activity.SystemBarStyle
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import java.io.File

/**
 * An activity that carries one archive and nothing else.
 *
 * The launcher hosts a guest inside its own window (see [GuestLauncher]): the
 * library stays underneath, and the guest never owns the task it lives in. This
 * activity is the other arrangement. The guest is the root of its own task, so
 * the platform treats it as the running application: it sits in recents as an
 * entry of its own, the home screen brings it back, and the library shows up
 * only when the player asks for it.
 *
 * Everything below the activity is the same session the embedded mode uses --
 * one launcher class drives the archive's lifecycle, its virtual screen, its
 * input and its orientation. The launcher only ever needs an activity to put
 * the guest's frame into (see GuestLauncher.settle), which is why this class is
 * a host and not a second implementation.
 */
class GuestActivity : ComponentActivity() {

    private lateinit var guest: GuestLauncher

    /** Controllers: straight into the game, and a pointer for its menus. */
    private val gamepad by lazy { GamepadBridge(this, { mods }) { guest.pressBack() } }

    /** The mod menu, once the game is up. */
    private var mods: ModMenu? = null

    /** The stage the boot screen shows while the archive is prepared. */
    private var stage by mutableStateOf(LaunchStage.PREPARE)

    /** Where the archive is, taken from the intent that started this activity. */
    private var archive: String? = null

    /** The archive's name and icon, so the boot screen shows the app, not us. */
    private var label by mutableStateOf<String?>(null)
    private var iconPath by mutableStateOf<String?>(null)

    private var launching = false
    private var asking = false
    private var askedPermissions = false
    private var askedStorage = false
    private var backKeyDelivered = false

    private val permissions = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions(),
    ) { granted ->
        asking = false
        // The guest starts whether or not every answer was "allow": the
        // platform's answer is the truth the archive reads through its own
        // checks, and refusing to start turned one denied optional permission
        // into an application that never runs.
        val denied = granted.filterValues { !it }.keys
        if (denied.isNotEmpty()) {
            ArmbatLog.i(TAG, "permissions denied: $denied")
        }
        begin()
    }

    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(AppLocale.wrap(newBase))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        runCatching { java.io.File(filesDir, "game_running").writeText("1") }
        // The game library's own first-start file still asks for near models from far away (4096 0.75); 1.0 is the value of 22 Dec.
        runCatching {
            val tune = java.io.File(filesDir, "rio_tune.txt")
            if (!tune.exists()) { tune.writeText("4096 1.0\n76 81000000\n276 291573378\n4099 0\n4100 1\n"); java.io.File(filesDir, "rio_tune_v5").createNewFile() }
            else if (tune.readLines().contains("4096 0.75")) tune.writeText(tune.readLines().joinToString("\n", postfix = "\n") { if (it == "4096 0.75") "4096 1.0" else it })
            // The first start on a device chooses a preset by what the device is, once; after that only the menu changes it (28 Dec: "remove adaptive quality").
            val chosen = java.io.File(filesDir, "rio_quality"); val streets = java.io.File(filesDir, "rio_budget"); val who = if (chosen.exists()) chosen.readText().trim() else ""
            if (!who.endsWith("hand") && !who.endsWith("max")) {
                val memory = android.app.ActivityManager.MemoryInfo().also { (getSystemService(ACTIVITY_SERVICE) as android.app.ActivityManager).getMemoryInfo(it) }.totalMem / 1e9
                val fastest = (0 until Runtime.getRuntime().availableProcessors()).maxOfOrNull { runCatching { java.io.File("/sys/devices/system/cpu/cpu$it/cpufreq/cpuinfo_max_freq").readText().trim().toInt() }.getOrDefault(0) } ?: 0
                if (memory < 4.5 || fastest in 1..2250000) {
                    chosen.writeText("0.6 1 hand\n"); streets.writeText("100\n")
                    val low = mapOf("4096" to "1.5", "88" to "7680", "96" to "120000", "212" to "34000", "228" to "42000", "76" to "18000000", "4127" to "-1", "4120" to "0.5", "92" to "30000") ; java.io.File(filesDir, "rio_models").writeText("0\n"); java.io.File(filesDir, "rio_carpics").writeText("0\n"); java.io.File(filesDir, "rio_parts").writeText("0\n"); java.io.File(filesDir, "rio_posts").writeText("0\n"); java.io.File(filesDir, "rio_grain").writeText("0\n")
                    tune.writeText((tune.readLines().filter { it.trim().substringBefore(' ') !in low } + low.map { "${it.key} ${it.value}" }).joinToString("\n", postfix = "\n"))
                } else {
                    // All that the preset High says (ModMenu.kt), not only its size: a clean install had five lines, and Max picked from the menu then ran with the small room for near models (30 Dec).
                    chosen.writeText("1.0 0 hand\n"); streets.writeText("100\n")
                    val high = mapOf("4096" to "1.0", "88" to "30720", "76" to "81000000", "4127" to "0", "4120" to "0", "92" to "60000", "96" to "120000", "212" to "34000", "228" to "42000")
                    tune.writeText((tune.readLines().filter { it.trim().substringBefore(' ') !in high } + high.map { "${it.key} ${it.value}" }).joinToString("\n", postfix = "\n"))
                }
            } else if (!streets.exists()) streets.writeText(if (who.endsWith("max")) "150\n" else "100\n")
            // Preset Max up to b121 had too little room for near models: trees and walls were missing in dense streets, and hills came in pieces (28 Dec). Now twice the room, fetched from 500 m.
            val max = java.io.File(filesDir, "rio_quality").let { it.exists() && it.readText().trim().endsWith("max") }
            val now = tune.readLines()
            if (max && now.contains("88 15360") && now.none { it.startsWith("212 ") }) tune.writeText((now.map { if (it == "88 15360") "88 30720" else it } + listOf("212 50000", "228 58000")).joinToString("\n", postfix = "\n"))
            // Up to b125 half of what lay 600 m away was haze (rio_weather.inc), and on Max things turned from coarse to fine 50 to 200 m in front of him ("still building everything in my eyes", 28 Dec 19:37)
            if (max) tune.writeText(tune.readLines().joinToString("\n", postfix = "\n") { if (it == "4096 0.6") "4096 0.25" else it })
        }
        guest = GuestLauncher(this)
        // The archive has no activity left, so the task is over. A world that
        // was built never gets here: destroying it ends the process (see
        // GuestLauncher.destroy).
        guest.onFinished = { finish() }
        guest.onStage = { value -> stage = value }
        // Back belongs to the archive while it runs, exactly as in the
        // launcher: the gesture arrives as a back invocation, not as a key.
        onBackPressedDispatcher.addCallback(
            this,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    if (mods?.back() == true) return
                    if (guest.pressBack()) {
                        return
                    }
                    isEnabled = false
                    onBackPressedDispatcher.onBackPressed()
                    isEnabled = true
                }
            },
        )
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.dark(Color.BLACK),
            navigationBarStyle = SystemBarStyle.dark(Color.BLACK),
        )
        hideSystemBars()
        // The archive draws its own frames and asks for a screen that stays on
        // through its own window, which the platform never sees: the flag is
        // held by the activity the window really belongs to.
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (GameBundle.present(this)) {
            ArmbatLog.i("DevPanel", "build $RIO_BUILD")
            ArmbatLog.i("RioBuild", "Gangstar Rio build $RIO_BUILD")
            mods = ModMenu(this, modHost).also { it.pad = gamepad }
            window.decorView.postDelayed({ modButton() }, 1500)
            window.decorView.postDelayed({ if (mods?.firstHint() == true) toast("MOD menu: press volume down 3 times") }, 6000)
            window.decorView.postDelayed({ mods?.meter(); mods?.doors(); mods?.watch(true) }, 2500)
            window.decorView.postDelayed({ StickOverlay.attach(this) }, 1500)
            gamepad.start()
        }
        // A close request that reaches this activity is delivered to the host
        // of the running world (see GuestService): closing from the shade is
        // closing the application, and the library is what the next start shows.
        if (intent?.action == MainActivity.ACTION_CLOSE) {
            launching = true
            ArmbatLog.i(TAG, "host closed from the notification")
            ArmbatLog.flush()
            finish()
            return
        }
        // The activity is recreated with its own intent, so the archive is read
        // from the intent every time: the session itself never survives.
        archive = intent?.getStringExtra(EXTRA_ARCHIVE)
        label = intent?.getStringExtra(EXTRA_LABEL)
        iconPath = intent?.getStringExtra(EXTRA_ICON)
        describeArchive()
        setContent { Boot() }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        // A bare "come to the front" must not replace the intent that names the
        // archive: a recreated activity reads it again.
        if (intent.action != MainActivity.ACTION_CLOSE && !intent.hasExtra(EXTRA_ARCHIVE)) {
            return
        }
        setIntent(intent)
        if (intent.action == MainActivity.ACTION_CLOSE) {
            ArmbatLog.i(TAG, "host closed from the notification")
            ArmbatLog.flush()
            guest.destroy()
            finish()
            return
        }
        // One task, one world: a second start of another archive while one runs
        // only brings this task forward. The guard in GuestLauncher answers the
        // same way for a launch from the library.
        if (guest.isRunning() || launching) {
            return
        }
        archive = intent.getStringExtra(EXTRA_ARCHIVE) ?: return
        label = intent.getStringExtra(EXTRA_LABEL)
        iconPath = intent.getStringExtra(EXTRA_ICON)
        describeArchive()
        begin()
    }

    @Composable
    private fun Boot() {
        if (GameSplash.get(this) != null) {
            GameSplashScreen()
            return
        }
        LaunchScreen(
            label = label,
            iconPath = iconPath,
            stage = stage,
            modifier = Modifier.fillMaxSize(),
        )
    }

    /**
     * Reads the archive's own name and icon when the intent did not carry them.
     *
     * The library sends both, so this is the fallback for an intent that lost
     * its extras (a task restored after a process death, a start from an old
     * caller). The archive is read directly: the guest process must not scan
     * the whole library to name one window.
     */
    private fun describeArchive() {
        val path = archive ?: return
        val icon = iconPath
        if (label != null && icon != null && File(icon).isFile) {
            return
        }
        Thread({
            val info = runCatching { Library(applicationContext).describe(path) }
                .getOrNull() ?: return@Thread
            runOnUiThread {
                if (archive != path) {
                    return@runOnUiThread
                }
                if (label == null) {
                    label = info.label
                }
                val described = info.iconPath
                if (described != null && File(described).isFile) {
                    iconPath = described
                }
            }
        }, "armbat-describe").apply { isDaemon = true }.start()
    }

    /**
     * Starts the archive once the activity can show a dialog and the shared
     * tree is readable. Called on every resume: the storage grant and the
     * permission answers both live on system screens outside this activity.
     */
    private fun begin() {
        if (launching || asking || guest.isRunning()) {
            return
        }
        val path = archive ?: return
        // The shared tree is the only place a guest can work in, so nothing is
        // started until the platform grants access to it. The request is made
        // once; coming back from that screen simply retries.
        if (!GuestStorage.isAvailable()) {
            if (askedStorage) {
                showError(getString(R.string.storage_access_detail))
                return
            }
            askedStorage = true
            GuestStorage.request(this)
            return
        }
        if (!askedPermissions) {
            val missing = GuestPermissions.missing(this, guest, path)
            if (missing.isNotEmpty()) {
                askedPermissions = true
                asking = true
                permissions.launch(missing)
                return
            }
        }
        launching = true
        ArmbatLog.i(TAG, "standalone launch: $path")
        guest.launch(path) { error ->
            launching = false
            if (error != null) {
                showError(error)
            }
        }
    }

    /**
     * Replaces whatever is on screen with the reason the archive did not start.
     *
     * The boot screen is a Compose view, and a failed start may already have put
     * the guest's frame into the window: a plain view is the one thing that
     * always reaches the user, whatever the session left behind.
     */
    private fun showError(message: String) {
        ArmbatLog.e(TAG, "standalone launch failed: $message")
        val inset = (24 * resources.displayMetrics.density).toInt()
        val view = TextView(this).apply {
            setBackgroundColor(Color.BLACK)
            setTextColor(Color.rgb(0xD8, 0xA6, 0x57))
            typeface = Typeface.MONOSPACE
            textSize = 14f
            gravity = Gravity.CENTER
            setPadding(inset, inset, inset, inset)
            text = if (GameBundle.present(context)) "$message\n\nTap to share the log" else "$message\n\n${getString(R.string.tap_to_close)}"
            setOnClickListener {
                if (GameBundle.present(context)) LogShare.share(context)
                finish()
            }
        }
        setContentView(view)
    }

    override fun onResume() {
        super.onResume()
        mods?.watch(true)
        ArmbatLog.i(TAG, "host resume")
        guest.resume()
        hideSystemBars()
        begin()
        unpinScreen()
        lockRefreshRate()
    }

    /**
     * Keep the panel at its fastest mode. Without this the system drops the
     * tablet to 60 Hz whenever the screen goes untouched for a moment, and the
     * game is then capped at 60 fps until the next touch.
     */
    private fun lockRefreshRate() {
        runCatching {
            @Suppress("DEPRECATION")
            val display = windowManager.defaultDisplay ?: return
            val current = display.mode
            val best = display.supportedModes
                .filter { it.physicalWidth == current.physicalWidth && it.physicalHeight == current.physicalHeight }
                // The game tops out near 90 fps: a 90 Hz panel paces every
                // frame evenly, while 120/165 Hz would show 90 fps as uneven
                // 1-2 vsync steps (judder). Take the mode closest to 90 Hz.
                .minByOrNull { kotlin.math.abs(it.refreshRate - wantedRate()) } ?: return
            GuestPresent.panelNanos = (1e9 / best.refreshRate).toLong()
            val attrs = window.attributes
            if (attrs.preferredDisplayModeId != best.modeId) {
                attrs.preferredDisplayModeId = best.modeId
                attrs.preferredRefreshRate = best.refreshRate
                window.attributes = attrs
            }
            ArmbatLog.i(TAG, "refresh locked to ${best.refreshRate} Hz (mode ${best.modeId}) of " + display.supportedModes.joinToString { "%.0f".format(it.refreshRate) })
        }
    }

    /**
     * 90 frames a second, or 60 to save power: with the system's battery saver
     * on, or with 20 % or less left and no charger. files/rio_fps (a number)
     * overrides both.
     */
    private fun wantedRate(): Float {
        val forced = runCatching { File(filesDir, "rio_fps").readText().trim().toFloat() }.getOrNull()
        val power = getSystemService(android.os.PowerManager::class.java)
        val saver = forced != null && forced < 0f                   // "60 on battery" in the menu: 90 on the charger, 60 without it
        val rate = if (saver) (if (charging) 90f else 60f) else forced ?: if (power?.isPowerSaveMode == true || (batteryLevel in 0..20 && !charging)) 60f else 90f
        GuestPresent.paceNanos = if (rate >= 75f || rate <= 0f) 0L else (1e9 / rate).toLong()
        if (rate != lastRate) {
            lastRate = rate
            // The scheduler hint follows, so the cores are not kept fast for frames nobody draws.
            runCatching {
                val hint = File(filesDir, "rio_hint")
                if (rate < 75f) hint.writeText("15500") else hint.delete()
            }
            ArmbatLog.i(TAG, "frame rate target $rate (battery $batteryLevel %, charging $charging)")
        }
        return rate
    }

    private var lastRate = 0f
    private var batteryLevel = -1
    private var charging = true

    private val powerReceiver = object : android.content.BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action == Intent.ACTION_BATTERY_CHANGED) {
                val level = intent.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1)
                val scale = intent.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, 100)
                batteryLevel = if (level >= 0 && scale > 0) level * 100 / scale else -1
                charging = intent.getIntExtra(android.os.BatteryManager.EXTRA_PLUGGED, 0) != 0
                val now = getSystemService(android.os.BatteryManager::class.java)
                ArmbatLog.i("RioPower", "level=$batteryLevel charging=$charging current=" +
                    now?.getIntProperty(android.os.BatteryManager.BATTERY_PROPERTY_CURRENT_NOW) + " charge=" +
                    now?.getIntProperty(android.os.BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER) + " mV=" +
                    intent.getIntExtra(android.os.BatteryManager.EXTRA_VOLTAGE, 0) + " heat=" +
                    intent.getIntExtra(android.os.BatteryManager.EXTRA_TEMPERATURE, 0) / 10f + " rate=$lastRate")
            }
            val before = lastRate
            if (wantedRate() != before) {
                lockRefreshRate()
            }
        }
    }

    /** "1" while the game is on the screen, "0" while it waits behind another app: Android may end it there to free memory, and that is no crash. */
    private fun mark(seen: Boolean) { runCatching { java.io.File(filesDir, "game_running").let { if (it.exists()) it.writeText(if (seen) "1" else "0") } } }

    override fun onStart() {
        super.onStart()
        mark(true)
        if (GameBundle.present(this)) {
            val filter = android.content.IntentFilter(Intent.ACTION_BATTERY_CHANGED)
            filter.addAction(android.os.PowerManager.ACTION_POWER_SAVE_MODE_CHANGED)
            runCatching { registerReceiver(powerReceiver, filter) }
        }
    }

    override fun onStop() {
        runCatching { unregisterReceiver(powerReceiver) }
        mark(false)
        super.onStop()
    }

    /** Build 37 asked for screen pinning; the player does not want it, so undo it. */
    private fun unpinScreen() {
        runCatching {
            val am = getSystemService(android.app.ActivityManager::class.java)
            if (am != null && am.lockTaskModeState != android.app.ActivityManager.LOCK_TASK_MODE_NONE) {
                stopLockTask()
                ArmbatLog.i(TAG, "screen unpinned")
            }
        }
    }

    override fun onPause() {
        mods?.watch(false)
        ArmbatLog.i(TAG, "host pause")
        gamepad.release()
        guest.pause()
        super.onPause()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        ArmbatLog.i(TAG, "host focus: $hasFocus")
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            hideSystemBars()
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        guest.onConfigurationChanged(newConfig)
    }

    private val devPresses = LongArray(3)
    private val devVolumes = IntArray(3)
    private var devIndex = 0

    /**
     * The mod menu: volume-down three times within a second and a half. There is
     * no button on the screen unless Settings > MOD button says so.
     */
    private fun devPanelKey(event: KeyEvent): Boolean {
        if (!GameBundle.present(this) || mods?.buttonShown == true || event.keyCode != KeyEvent.KEYCODE_VOLUME_DOWN ||
            event.action != KeyEvent.ACTION_DOWN || event.repeatCount != 0
        ) {
            return false
        }
        val now = android.os.SystemClock.uptimeMillis()
        val audio = getSystemService(android.media.AudioManager::class.java)
        val music = android.media.AudioManager.STREAM_MUSIC
        devPresses[devIndex % 3] = now
        devVolumes[devIndex % 3] = runCatching { audio.getStreamVolume(music) }.getOrDefault(-1)
        devIndex++
        if (devIndex >= 3 && now - devPresses[devIndex % 3] < 1500) {
            // The three presses were for the menu: the sound goes back to where it was.
            val before = devVolumes[devIndex % 3]
            if (before >= 0) window.decorView.postDelayed({ runCatching { audio.setStreamVolume(music, before, 0) } }, 250)
            devIndex = 0
            mods?.toggleOpen() ?: showDevPanel()
        }
        return false
    }

    private var devButton: android.widget.PopupWindow? = null

    /**
     * A small DEV button in its own window, so it stays above the game's
     * surface (which is ordered on top of this activity's window).
     */
    fun modButton() {
        if (mods?.buttonShown == true) return showDevButton()
        runCatching { devButton?.dismiss() }
        devButton = null
    }

    private fun showDevButton() {
        if (isFinishing || devButton != null) return
        runCatching {
            val label = TextView(this).apply {
                text = "MOD"
                setTextColor(Color.WHITE)
                textSize = 9f
                alpha = 0.5f
                typeface = Typeface.DEFAULT_BOLD
                setPadding(24, 4, 24, 4)
                setBackgroundColor(0x44000000)
                setOnClickListener { mods?.toggleOpen() ?: showDevPanel() }
                setOnLongClickListener { showDevPanel(); true }
            }
            val popup = android.widget.PopupWindow(
                label,
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                false,
            )
            popup.isTouchable = true
            popup.isOutsideTouchable = false
            // Top middle: the minimap in the corner opens the map when tapped.
            popup.showAtLocation(window.decorView, Gravity.TOP or Gravity.CENTER_HORIZONTAL, 0, 0)
            devButton = popup
            val clean = java.io.File(filesDir, "rio_clean")      // a picture for films: no buttons
            label.post(object : Runnable {
                override fun run() { label.visibility = if (clean.exists() || gamepad.active) android.view.View.INVISIBLE else android.view.View.VISIBLE; label.postDelayed(this, 2000) }
            })
        }.onFailure { ArmbatLog.w("DevPanel", "button: $it") }
    }

    private fun toast(text: String) {
        android.widget.Toast.makeText(this, text, android.widget.Toast.LENGTH_SHORT).show()
    }

    private fun restartGame() {
        runCatching { java.io.File(filesDir, "game_running").delete() }
        val again = packageManager.getLaunchIntentForPackage(packageName)
        if (again != null) {
            again.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TASK)
            startActivity(again)
        }
        finishAndRemoveTask()
        android.os.Process.killProcess(android.os.Process.myPid())
    }

    private fun showDevPanel() {
        ArmbatLog.i("DevPanel", "opened")
        val items = arrayOf(
            "Test scenarios (police, time, traffic...)",
            "Share full log",
            "Test A: game picture on top",
            "Test B: game picture behind (normal)",
            "Test C: turn layer alignment on/off",
            "Test D: re-attach game view",
            "Log surface info",
            "Graphics: toggle Ultra profile (restarts)",
            "Diagnostics sampling on/off (slower, restarts)",
            "Restart game",
            "Close",
        )
        runCatching {
            android.app.AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("Gangstar Rio dev panel")
                .setItems(items) { _, which ->
                    when (which) {
                        0 -> showScenarios()
                        1 -> { guest.devInfo(); LogShare.share(this) }
                        2 -> { guest.devZOrder(true); toast("Test A applied") }
                        3 -> { guest.devZOrder(false); toast("Test B applied") }
                        4 -> { val on = guest.devToggleAlign(); toast("Alignment " + (if (on) "ON" else "OFF")) }
                        5 -> { guest.devReattach(); toast("Test D applied") }
                        6 -> { guest.devInfo(); toast("Logged") }
                        7 -> {
                            val prefs = getSharedPreferences("rio_dev", MODE_PRIVATE)
                            val ultra = !prefs.getBoolean("ultra", true)
                            prefs.edit().putBoolean("ultra", ultra).commit()
                            toast("Ultra " + (if (ultra) "ON" else "OFF") + " - restarting")
                            restartGame()
                        }
                        8 -> {
                            val prefs = getSharedPreferences("rio_dev", MODE_PRIVATE)
                            val diag = !prefs.getBoolean("diag", false)
                            prefs.edit().putBoolean("diag", diag).commit()
                            toast("Diagnostics " + (if (diag) "ON" else "OFF") + " - restarting")
                            restartGame()
                        }
                        9 -> restartGame()
                    }
                }
                .show()
        }.onFailure { ArmbatLog.w("DevPanel", "dialog: $it"); LogShare.share(this) }
    }

    /** What the scenario list has switched, for its labels. A restart of the game puts everything back. */
    private val scenarioOff = HashSet<String>()
    private var scenarioCount = 0

    /**
     * Sends live keys to the game once (its RioCmd reads and deletes the file). Written under
     * another name first, so the game never reads half of it.
     */
    private fun gameCommand(line: String, said: String) {
        runCatching {
            val part = File(filesDir, "rio_cmd.part")
            part.writeText(line)
            check(part.renameTo(File(filesDir, "rio_cmd.txt")))
            ArmbatLog.i("DevPanel", "command $line")
            toast(said)
        }.onFailure { ArmbatLog.w("DevPanel", "command: $it"); toast("Did not work: $it") }
    }

    /** Test scenarios, for trying a change without having to play up to it. */
    private fun showScenarios() {
        // The clock only takes an hour that differs from the last one sent.
        fun hour(h: Int): String = "4103 " + (h + (++scenarioCount % 50) * 0.002f)
        fun switch(name: String, off: String, on: String, key: String): Pair<String, () -> Unit> {
            val isOff = name in scenarioOff
            return "$name: ${if (isOff) "OFF" else "ON"} (tap to switch)" to {
                if (isOff) scenarioOff.remove(name) else scenarioOff.add(name)
                gameCommand("$key ${if (isOff) on else off}", "$name ${if (isOff) "ON" else "OFF"}")
            }
        }
        val list = listOf<Pair<String, () -> Unit>>(
            "Police after me: 1 star" to { gameCommand("4196 1", "1 star") },
            "Police after me: 3 stars" to { gameCommand("4196 3", "3 stars") },
            "Police after me: 5 stars" to { gameCommand("4196 5", "5 stars") },
            "Police: leave me alone" to { gameCommand("4196 0", "Wanted level cleared") },
            "Full health and armour" to { gameCommand("4198 1", "Health and armour full") },
            "Put an empty police car in front of me" to { gameCommand("4197 1", "Police car") },
            "Put a car in front of me (block a road for a jam)" to { gameCommand("4199 1", "Car") },
            "Time: midday" to { gameCommand(hour(12), "12:00") },
            "Time: sunset" to { gameCommand(hour(18), "18:00") },
            "Time: night" to { gameCommand(hour(23), "23:00") },
            switch("Police and jam rules", "-1", "0", "4125"),
            switch("Smooth motion", "-1", "0", "4123"),
            switch("New sprint start", "-1", "0", "4124"),
        )
        runCatching {
            android.app.AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("Test scenarios")
                .setItems(list.map { it.first }.toTypedArray()) { _, which -> list[which].second() }
                .show()
        }.onFailure { ArmbatLog.w("DevPanel", "scenarios: $it") }
    }

    private val modHost = object : ModMenu.Host {
        override fun toast(text: String) = this@GuestActivity.toast(text)
        override fun tune(line: String) = sendKey(line)
        override fun restart() = restartGame()
        override fun shareLog() { guest.devInfo(); LogShare.share(this@GuestActivity) }
        override fun screenTests() = showDevPanel()
        override fun frameRate(rate: Int?) {
            val file = File(filesDir, "rio_fps")
            runCatching { if (rate == null) file.delete() else file.writeText(rate.toString()) }
            wantedRate()
            lockRefreshRate()
        }
    }

    private fun sendKey(line: String) {
        runCatching {
            val part = File(filesDir, "rio_cmd.part")
            part.writeText(line)
            check(part.renameTo(File(filesDir, "rio_cmd.txt")))
        }.onFailure { ArmbatLog.w("DevPanel", "command: $it") }
    }

    override fun dispatchTouchEvent(ev: android.view.MotionEvent): Boolean {
        gamepad.onTouch()
        return super.dispatchTouchEvent(ev)
    }

    override fun dispatchGenericMotionEvent(ev: android.view.MotionEvent): Boolean {
        if (gamepad.onMotion(ev)) return true
        return super.dispatchGenericMotionEvent(ev)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        devPanelKey(event)
        if (gamepad.onKey(event)) return true
        if (event.keyCode == KeyEvent.KEYCODE_BACK) {
            if (event.action == KeyEvent.ACTION_DOWN) {
                backKeyDelivered = mods?.back() == true || guest.pressBack()
                if (backKeyDelivered) {
                    return true
                }
            } else if (backKeyDelivered) {
                backKeyDelivered = false
                return true
            }
        }
        return super.dispatchKeyEvent(event)
    }

    override fun onDestroy() {
        gamepad.end()
        runCatching { devButton?.dismiss() }
        mods?.destroy()
        StickOverlay.detach()
        devButton = null
        if (isFinishing) runCatching { java.io.File(filesDir, "game_running").delete() }
        ArmbatLog.i(TAG, "host destroy finishing=$isFinishing changing=$isChangingConfigurations")
        guest.destroy()
        super.onDestroy()
    }

    /**
     * An archive activity is a child of this activity (see GuestLauncher), so
     * the platform hands its finish() and its startActivityForResult() here;
     * both belong to the guest.
     */
    @Suppress("DEPRECATION")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        if (::guest.isInitialized &&
            guest.onHostActivityResult(requestCode, resultCode, data)
        ) {
            return
        }
        super.onActivityResult(requestCode, resultCode, data)
    }

    @Suppress("DEPRECATION")
    override fun finishFromChild(child: Activity) {
        if (guest.finishGuestActivity(child)) {
            return
        }
        super.finishFromChild(child)
    }

    @Suppress("DEPRECATION")
    override fun startActivityFromChild(child: Activity, intent: Intent, requestCode: Int) {
        if (guest.startGuestActivity(intent, requestCode)) {
            return
        }
        super.startActivityFromChild(child, intent, requestCode)
    }

    @Suppress("DEPRECATION")
    override fun startActivityFromChild(
        child: Activity,
        intent: Intent,
        requestCode: Int,
        options: Bundle?,
    ) {
        if (guest.startGuestActivity(intent, requestCode)) {
            return
        }
        super.startActivityFromChild(child, intent, requestCode, options)
    }

    /** The archive draws into the whole window; the bars slide in on a swipe. */
    private fun hideSystemBars() {
        val controller = WindowCompat.getInsetsController(window, window.decorView)
        controller.systemBarsBehavior =
            WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        controller.hide(WindowInsetsCompat.Type.systemBars())
        // A swipe from an edge may still bring the bars in for a moment; they
        // float see-through over the picture instead of a black band, and the
        // game never moves or shrinks under them.
        WindowCompat.setDecorFitsSystemWindows(window, false)
        @Suppress("DEPRECATION")
        run {
            window.statusBarColor = Color.TRANSPARENT
            window.navigationBarColor = Color.TRANSPARENT
        }
        if (android.os.Build.VERSION.SDK_INT >= 29) {
            window.isNavigationBarContrastEnforced = false
            window.isStatusBarContrastEnforced = false
        }
        // Draw under the camera cutout too, so the game owns the whole panel.
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
            }
        }
        lockEdges()
    }

    /**
     * Touches near the left and right edges (the joystick, the fire button) are the
     * game's, not the system back gesture's. Android exempts at most 200 dp of
     * each edge, so the exempt band is the lower part of each side, where the
     * thumbs rest; it is set again whenever the window is laid out.
     */
    private fun lockEdges() {
        val root = window.decorView
        val apply = {
            val density = resources.displayMetrics.density
            val band = (200 * density).toInt()
            val width = (48 * density).toInt()
            val w = root.width
            val h = root.height
            if (w > 0 && h > 0) {
                val top = (h - band).coerceAtLeast(0)
                root.systemGestureExclusionRects = listOf(
                    android.graphics.Rect(0, top, width, h),
                    android.graphics.Rect(w - width, top, w, h),
                )
            }
        }
        if (!edgesHooked) {
            edgesHooked = true
            root.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ -> apply() }
        }
        root.post { apply() }
    }

    private var edgesHooked = false

    companion object {
        private const val TAG = "Armbat"
        private const val EXTRA_ARCHIVE = "archive"
        private const val EXTRA_LABEL = "label"
        private const val EXTRA_ICON = "icon"

        /**
         * Opens the archive in an activity of its own.
         *
         * A separate task is the whole point: the guest has to survive leaving
         * the library and has to be reachable from recents and from the home
         * screen. The task does not keep the library in it, so the back key
         * leaves the game rather than returning to a library that is not there.
         */
        fun start(context: Context, apkPath: String, label: String?, iconPath: String?) {
            val intent = Intent(context, GuestActivity::class.java)
                .putExtra(EXTRA_ARCHIVE, apkPath)
                .putExtra(EXTRA_LABEL, label)
                .putExtra(EXTRA_ICON, iconPath)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            context.startActivity(intent)
        }
    }
}

private const val RIO_BUILD = 129
