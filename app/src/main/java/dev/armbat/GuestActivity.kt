package dev.armbat

import android.app.Activity
import android.app.ActivityManager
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
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.LocalTextStyle
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.unit.sp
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
    private var overlay: PerfOverlay.Launch? = null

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
        overlay = readOverlay(intent)
        guest = GuestLauncher(this) { overlay }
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
        overlay = readOverlay(intent)
        describeArchive()
        begin()
    }

    @Composable
    private fun Boot() {
        CompositionLocalProvider(
            LocalTextStyle provides TextStyle(
                fontFamily = KitKatFont,
                fontSize = 14.sp,
                lineHeight = 20.sp,
            ),
        ) {
            Column(
                Modifier
                    .fillMaxSize()
                    .background(androidx.compose.ui.graphics.Color.Black),
            ) {
                KitKatStatusBar()
                Box(Modifier.weight(1f)) {
                    LaunchScreen(
                        label = label,
                        iconPath = iconPath,
                        stage = stage,
                        modifier = Modifier.fillMaxSize(),
                    )
                }
            }
        }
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
            setTextColor(Color.rgb(0x33, 0xB5, 0xE5))
            typeface = Typeface.DEFAULT
            textSize = 14f
            gravity = Gravity.CENTER
            setPadding(inset, inset, inset, inset)
            text = "$message\n\n${getString(R.string.tap_to_close)}"
            setOnClickListener { finish() }
        }
        setContentView(view)
    }

    override fun onResume() {
        super.onResume()
        ArmbatLog.i(TAG, "host resume")
        guest.resume()
        hideSystemBars()
        begin()
    }

    override fun onPause() {
        ArmbatLog.i(TAG, "host pause")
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

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.keyCode == KeyEvent.KEYCODE_BACK) {
            if (event.action == KeyEvent.ACTION_DOWN) {
                backKeyDelivered = guest.pressBack()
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
        ArmbatLog.i(TAG, "host destroy")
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

    /** A guest activity's moveTaskToBack; see [GuestLauncher.moveGuestTaskToBack]. */
    internal fun moveGuestTaskToBack(activity: Activity, nonRoot: Boolean): Boolean =
        guest.moveGuestTaskToBack(activity, nonRoot)

    /** A guest activity's finishAffinity; see [GuestLauncher.finishGuestAffinity]. */
    internal fun finishGuestAffinity(activity: Activity): Boolean =
        guest.finishGuestAffinity(activity)

    @Suppress("DEPRECATION")
    override fun finishFromChild(child: Activity) {
        if (guest.finishGuestActivity(child)) {
            return
        }
        super.finishFromChild(child)
    }

    @Suppress("DEPRECATION")
    override fun startActivityFromChild(child: Activity, intent: Intent, requestCode: Int) {
        if (guest.startGuestActivity(child, intent, requestCode)) {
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
        if (guest.startGuestActivity(child, intent, requestCode)) {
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
    }

    companion object {
        private const val TAG = "Armbat"
        private const val EXTRA_ARCHIVE = "archive"
        private const val EXTRA_LABEL = "label"
        private const val EXTRA_ICON = "icon"
        private const val EXTRA_OVERLAY_PARTS = "overlay_parts"

        private fun readOverlay(intent: Intent?): PerfOverlay.Launch? {
            if (intent == null || !intent.hasExtra(EXTRA_OVERLAY_PARTS)) return null
            val keys = intent.getStringArrayListExtra(EXTRA_OVERLAY_PARTS).orEmpty()
            val parts = keys.mapNotNull { key ->
                PerfOverlay.Part.entries.firstOrNull { it.key == key }
            }.toSet()
            return PerfOverlay.Launch(parts)
        }

        /**
         * Opens the archive in an activity of its own.
         *
         * @param overlay settings resolved by the calling process; null reads them here.
         *
         * A separate task is the whole point: the guest has to survive leaving
         * the library and has to be reachable from recents and from the home
         * screen. The task does not keep the library in it, so the back key
         * leaves the game rather than returning to a library that is not there.
         */
        @Suppress("DEPRECATION")
        fun start(
            context: Context,
            apkPath: String,
            label: String?,
            iconPath: String?,
            overlay: PerfOverlay.Launch? = null,
        ) {
            // A standalone world owns the :guest process and can only end it
            // from its own main thread (see GuestLauncher.endWorld). A guest
            // whose onPause never returns wedges that thread, so its process
            // outlives the task and singleTask routes the next archive back
            // into the dead world, leaving only the splash screen. Every
            // standalone launch starts from a fresh process.
            val previous = previousGuestPid(context)
            if (previous != null) {
                ArmbatLog.i(TAG, "reaping stale guest process pid=$previous")
                android.os.Process.killProcess(previous)
            }
            val intent = Intent(context, GuestActivity::class.java)
                .putExtra(EXTRA_ARCHIVE, apkPath)
                .putExtra(EXTRA_LABEL, label)
                .putExtra(EXTRA_ICON, iconPath)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TASK)
            if (overlay != null) {
                intent.putStringArrayListExtra(
                    EXTRA_OVERLAY_PARTS,
                    ArrayList(overlay.parts.map { it.key }),
                )
            }
            context.startActivity(intent)
        }

        /** The process a previous standalone world left behind, if it still runs. */
        @Suppress("DEPRECATION")
        private fun previousGuestPid(context: Context): Int? {
            val name = context.packageName + ":guest"
            val manager = context.getSystemService(ActivityManager::class.java) ?: return null
            return manager.runningAppProcesses
                ?.firstOrNull { it.processName == name }?.pid
                ?.takeIf { it != android.os.Process.myPid() }
        }
    }
}
