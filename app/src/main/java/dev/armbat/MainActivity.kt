package dev.armbat

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.net.Uri
import android.os.Bundle
import android.os.StatFs
import android.view.KeyEvent
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.activity.SystemBarStyle
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.statusBars
import androidx.compose.material3.LocalTextStyle
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

/**
 * The launcher: imported archives on a page grid, a dock, and the three soft
 * keys of the platform the reference comes from.
 *
 * A tap starts an application, a long press opens its details, the dock holds
 * the container's own actions, and Settings carries the language choice.
 */
class MainActivity : ComponentActivity() {

    private data class Notice(val title: String, val text: String? = null)

    private sealed interface Screen {
        data object Home : Screen
        data class Details(val app: ApkInfo) : Screen
        data class PackageSettings(val app: ApkInfo) : Screen
        data object Settings : Screen
        data object OverlaySettings : Screen
        data object Themes : Screen
        data object Wallpapers : Screen
        // The editor belongs to whatever opened it: the info screen before this
        // menu existed, the package's own settings now.
        data class SilenceEdit(val app: ApkInfo, val back: Screen = Details(app)) : Screen
        data object About : Screen
        data object Apps : Screen
        data object MicroG : Screen
    }

    private lateinit var guest: GuestLauncher
    private lateinit var library: Library

    /** A back key of the guest's that this activity took and must finish. */
    private var backKeyDelivered = false

    /**
     * Work the shell wants repeated when this activity comes back into view --
     * returning from the platform's install-permission screen is the one case.
     * Set while the shell is composed and cleared with it.
     */
    private var onResumed: (() -> Unit)? = null

    /** An archive handed over by another application, consumed by [Shell]. */
    private var pendingImport by mutableStateOf<Uri?>(null)

    /**
     * An archive the shell has been asked to start from outside itself: the dev
     * hook over adb, or a shortcut pinned on the phone's home screen. Consumed
     * once the library it names is loaded.
     */
    private var launchRequest by mutableStateOf<String?>(null)

    /** Where the boot screen is while [GuestLauncher] prepares an archive. */
    private var launchStage by mutableStateOf(LaunchStage.PREPARE)

    /**
     * Whether the shared tree the guests live in can be read. The permission is
     * granted on a system screen outside this activity, so the answer is read
     * again on every resume rather than once at start.
     */
    private var storageReady by mutableStateOf(false)

    /** Whether this activity is currently resumed, for foreground-only UI handoffs. */
    private var hostResumed by mutableStateOf(false)

    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(AppLocale.wrap(newBase))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        guest = GuestLauncher(this)
        guest.onFinished = { showLibrary() }
        guest.onStage = { stage -> launchStage = stage }
        // Back belongs to the archive while it runs: it is the game's own pause
        // screen or its own way out, not the container's. The platform turns
        // the gesture into a back invocation on this activity (the application
        // targets a current SDK, so it no longer arrives as a key event), and
        // that invocation is handed to the guest; a guest with nothing to do
        // about it ends itself, and the launcher comes back. The callback is
        // added before the shell is composed, so every screen of the shell
        // keeps priority over it.
        onBackPressedDispatcher.addCallback(
            this,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    if (guest.pressBack()) {
                        return
                    }
                    // No archive on screen: behave exactly as before, with the
                    // shell's own handlers and then the platform's default.
                    isEnabled = false
                    onBackPressedDispatcher.onBackPressed()
                    isEnabled = true
                }
            },
        )
        library = Library(this)
        storageReady = GuestStorage.isAvailable()
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.dark(android.graphics.Color.BLACK),
            navigationBarStyle = SystemBarStyle.dark(android.graphics.Color.BLACK),
        )
        // A close request that reaches a process with no guest is the remains of
        // an earlier one: the shell simply comes up, and the archive the activity
        // was started for is dropped with the request.
        intent?.let { request ->
            if (request.action == ACTION_CLOSE) {
                request.removeExtra(EXTRA_LAUNCH)
                request.action = null
            }
        }
        launchRequest = intent?.getStringExtra(EXTRA_LAUNCH)
        // Only on a fresh start: after a recreation the view intent is still
        // attached, and importing the same archive twice is exactly what the
        // library refuses.
        if (savedInstanceState == null) {
            pendingImport = viewArchive(intent)
        }
        setContent { Shell() }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (intent.action == ACTION_CLOSE) {
            closeGuest()
            return
        }
        // A shortcut on the phone's home screen starts this activity again while
        // it already exists; the archive it names is handed to the shell the same
        // way a start from adb is. The extra is taken off the intent after each
        // request, so a recreation does not start the same archive twice.
        intent.getStringExtra(EXTRA_LAUNCH)?.let { target ->
            intent.removeExtra(EXTRA_LAUNCH)
            launchRequest = target
        }
        pendingImport = viewArchive(intent)
    }

    /** The URI of an archive handed over by a file manager, or null for a normal start. */
    private fun viewArchive(intent: Intent?): Uri? {
        when (intent?.action) {
            Intent.ACTION_VIEW, Intent.ACTION_INSTALL_PACKAGE -> Unit
            else -> return null
        }
        // Most managers put the archive in the data URI, a few older ones in the
        // stream extra of the same intent.
        @Suppress("DEPRECATION")
        return intent.data ?: intent.getParcelableExtra(Intent.EXTRA_STREAM)
    }

    override fun onResume() {
        super.onResume()
        ArmbatLog.i("Armbat", "host resume")
        storageReady = GuestStorage.isAvailable()
        hostResumed = true
        guest.resume()
        keepScreenOn()
        hideSystemNav()
        onResumed?.invoke()
    }

    /**
     * A guest that draws its own frames expects the display to stay awake while
     * it runs, but it asks through its own window, and that window is a window
     * inside this one: the flag never reaches the real display. A display
     * timeout would pause the guest mid-load, so the container holds the flag
     * for as long as a guest is running here.
     */
    private fun keepScreenOn() {
        if (guest.isRunning()) {
            window.addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        }
    }

    /**
     * The launcher draws its own navigation bar, so the platform's has to stay
     * out of the way; it comes back with a swipe from the edge, as expected.
     */
    private fun hideSystemNav() {
        val controller = WindowCompat.getInsetsController(window, window.decorView)
        controller.systemBarsBehavior =
            WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        controller.hide(WindowInsetsCompat.Type.systemBars())
    }

    override fun onPause() {
        hostResumed = false
        // The platform decides when this happens and never says why: a dialog
        // above us, the shade, the keyguard, the screen going off and a switch
        // to another application all arrive here the same way, and the guest
        // stops its engine on every one of them. The line makes the difference
        // between "the archive froze" and "the archive was paused" readable in
        // a log that otherwise only carries the archive's own output.
        ArmbatLog.i("Armbat", "host pause")
        guest.pause()
        super.onPause()
    }

    /**
     * A key guard that came and went between two pause/resume pairs can leave
     * the platform's focus state in the guest's engine ahead of ours, so the
     * real focus is recorded next to the pause the container synthesises.
     */
    override fun onWindowFocusChanged(hasFocus: Boolean) {
        ArmbatLog.i("Armbat", "host focus: $hasFocus")
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideSystemNav()
    }

    /**
     * The window was rotated. The guest's canvas is the shape of the window it
     * draws into, so it has to follow; the shell's own layout follows on its
     * own.
     */
    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        guest.onConfigurationChanged(newConfig)
    }

    /**
     * A back key from a keyboard or a remote reaches the activity this way
     * rather than through the dispatcher. It is the archive's back all the
     * same, so it is offered to the guest first and never treated as the
     * container's own; the key up of a press the guest already got is
     * swallowed with it, or the platform's key tracking would turn the same
     * press into a second back.
     */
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
        // The window is going away for good: whatever the guest built dies with
        // the process, so this is the last point at which the log can say the
        // app was closed rather than crashed.
        ArmbatLog.i("Armbat", "host destroy")
        guest.destroy()
        super.onDestroy()
    }

    /** A guest activity's moveTaskToBack; see [GuestLauncher.moveGuestTaskToBack]. */
    internal fun moveGuestTaskToBack(activity: Activity, nonRoot: Boolean): Boolean =
        guest.moveGuestTaskToBack(activity, nonRoot)

    /** A guest activity's finishAffinity; see [GuestLauncher.finishGuestAffinity]. */
    internal fun finishGuestAffinity(activity: Activity): Boolean =
        guest.finishGuestAffinity(activity)

    /**
     * An archive activity is a child of this activity (see GuestLauncher), so
     * the platform hands its finish() and its startActivityForResult() here.
     * Both belong to the guest: the container ends the archive's activity and
     * resumes the one under it, and a request for another of its activities
     * stays inside the session. Anything else is the platform's business, as
     * before.
     */
    @Suppress("DEPRECATION")
    override fun finishFromChild(child: Activity) {
        if (guest.finishGuestActivity(child)) {
            return
        }
        super.finishFromChild(child)
    }

    /**
     * The answer to a guest request that left the container.
     *
     * The platform knows only this activity as the requester (see
     * GuestLauncher), so results from the document picker, the camera or any
     * other external screen arrive here; the launcher maps the code back to the
     * guest that asked and calls its onActivityResult. Codes the container did
     * not issue stay with the platform.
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

    /**
     * The archive has no activity left: its session is over, so the launcher
     * comes back instead of leaving the last frame of a finished game on
     * screen. The dev hook's extra is dropped first, or the shell would start
     * the same archive again the moment it is composed.
     */
    private fun showLibrary() {
        intent?.removeExtra(EXTRA_LAUNCH)
        setContent { Shell() }
    }

    /**
     * Ends the running application when the player closes it from the shade.
     *
     * The guest world cannot outlive its process: its JIT, its guest heap and
     * one class loader per archive stay mapped, and ART refuses to map the same
     * libraries into a second one, so [GuestLauncher.destroy] ends the process
     * with the world.
     *
     * The shell is not brought back afterwards. The platform only allows an
     * activity start from a PendingIntent if its creator or its sender is
     * currently entitled to start activities from the background, and neither
     * is: the container is gone by the time the request is delivered, and the
     * alarm service that delivers it has no such privilege of its own. An exact
     * alarm cannot outrace that either -- it needs a permission this container
     * does not hold. So closing from the shade is closing the application, and
     * the library is what the next start shows.
     */
    private fun closeGuest() {
        intent?.removeExtra(EXTRA_LAUNCH)
        if (!guest.isRunning()) {
            // The notification outlived its guest only if the session was already
            // gone; there is nothing to close.
            showLibrary()
            return
        }
        ArmbatLog.i("Armbat", "guest closed from the notification")
        ArmbatLog.flush()
        // The process ends here once a world was loaded; the shell below is what
        // a session that never got that far falls back to.
        guest.destroy()
        showLibrary()
    }

    @Composable
    private fun Shell() {
        val context = LocalContext.current
        val scope = rememberCoroutineScope()
        var themeId by remember { mutableStateOf(UiCustomization.themeId(context)) }
        var wallpaperChoice by remember { mutableStateOf(UiCustomization.wallpaper(context)) }
        var touchSound by remember { mutableStateOf(TouchSound.mode(context)) }
        var apps by remember { mutableStateOf<List<ApkInfo>>(emptyList()) }
        // False until the folder was read once: only then is an empty list empty.
        var listed by remember { mutableStateOf(false) }
        var screen by remember { mutableStateOf<Screen>(Screen.Home) }
        var query by remember { mutableStateOf("") }
        var busy by remember { mutableStateOf(false) }
        var running by remember { mutableStateOf<String?>(null) }
        var notice by remember { mutableStateOf<Notice?>(null) }
        // The long-press menu: the tile it belongs to and where that tile sits
        // in the window, so the panel opens next to the icon.
        var menuApp by remember { mutableStateOf<ApkInfo?>(null) }
        var menuAnchor by remember { mutableStateOf(Rect.Zero) }
        // The archive a confirmation is being asked about; null is no question.
        var deleteApp by remember { mutableStateOf<ApkInfo?>(null) }
        var launchError by remember { mutableStateOf("") }
        var waitingForPermission by remember { mutableStateOf<ApkInfo?>(null) }
        var localeTag by remember { mutableStateOf(AppLocale.current(context)) }
        var logLevel by remember { mutableStateOf(ArmbatLog.level()) }
        var glFrame by remember { mutableStateOf(FrameDiagnostics.enabled(context)) }
        var jniTrace by remember { mutableStateOf(JniTrace.enabled(context)) }
        var widescreen by remember { mutableStateOf(GuestScreen.widescreen(context)) }
        var standalone by remember { mutableStateOf(LaunchMode.standalone(context)) }
        var resolution by remember { mutableStateOf(GuestScreen.resolution(context, null)) }
        var density by remember { mutableStateOf(GuestScreen.density(context, null)) }
        var screenRate by remember { mutableStateOf(GuestScreen.refreshRate(context, null)) }
        var imageMode by remember { mutableStateOf(GuestImage.mode(context)) }
        // Data import: the two files a game needs besides its own archive, which
        // a current platform no longer lets a file manager place by hand.
        var zipQueue by remember { mutableStateOf<List<Pair<Uri, String>>>(emptyList()) }
        var zipApp by remember { mutableStateOf<ApkInfo?>(null) }
        var zipTarget by remember { mutableStateOf(GuestData.Target.ROOT) }
        var dataName by remember { mutableStateOf("") }
        // -1 when nothing is being written; the panel reads it as a percentage.
        var dataPercent by remember { mutableStateOf(-1) }
        var dataJob by remember { mutableStateOf<Job?>(null) }
        var channel by remember { mutableStateOf(Updates.channel(context)) }
        var updateStatus by remember { mutableStateOf<Updates.Status>(Updates.Status.Idle) }
        var updateOffer by remember { mutableStateOf<Updates.Update?>(null) }
        // -1 when nothing is being fetched; the dialog reads it as a percentage.
        var updateDownload by remember { mutableStateOf(-1) }
        // The offer whose file is already in the cache and only waits for the
        // platform's install permission.
        var pendingInstall by remember { mutableStateOf<Updates.Update?>(null) }
        var installPermissionAsked by remember { mutableStateOf(false) }
        val version = remember(context) {
            val name = runCatching {
                context.packageManager.getPackageInfo(context.packageName, 0).versionName
            }.getOrNull().orEmpty()
            UpdateRules.displayVersion(name, BuildConfig.CHANNEL, BuildConfig.BUILD_ID)
        }

        suspend fun refresh() {
            apps = withContext(Dispatchers.IO) { library.read() }
            listed = true
            ArmbatLog.i("Armbat", "library: ${apps.size} apk")
            library.warm(apps)
        }

        /**
         * Asks the chosen channel whether something newer exists.
         *
         * The launch check is quiet unless there is something to offer; the
         * settings row shows the answer either way, so a tap that finds nothing
         * still says so. Answers are cached for a few minutes and a turned-down
         * offer is not repeated in the same run, so coming back from a guest
         * does not put the same panel on screen again.
         */
        suspend fun checkUpdates(manual: Boolean) {
            if (!Updates.enabled) {
                return
            }
            val wanted = Updates.channel(context)
            updateStatus = Updates.Status.Checking
            val result = Updates.check(context, fresh = manual)
            // A check started before the channel was switched answers a question
            // nobody is asking any more.
            if (Updates.channel(context) != wanted) {
                return
            }
            updateStatus = result
            val found = (result as? Updates.Status.Available)?.update ?: return
            if (manual || Updates.shouldAnnounce(found)) {
                updateOffer = found
            }
        }

        fun requestInstallAccess(update: Updates.Update) {
            pendingInstall = update
            installPermissionAsked = true
            notice = Notice(
                context.getString(R.string.install_permission_title),
                context.getString(R.string.install_permission_detail),
            )
            Updates.requestInstallPermission(this@MainActivity)
        }

        suspend fun deliverUpdate(update: Updates.Update) {
            val file = try {
                Updates.download(this@MainActivity, update) { percent ->
                    updateDownload = percent
                }
            } catch (cancelled: kotlinx.coroutines.CancellationException) {
                throw cancelled
            } catch (error: Exception) {
                updateDownload = -1
                notice = Notice(
                    context.getString(R.string.update_failed),
                    error.message ?: error.javaClass.simpleName,
                )
                return
            }
            updateDownload = -1
            if (!hostResumed) {
                pendingInstall = update
                return
            }
            if (Updates.install(this@MainActivity, file)) {
                pendingInstall = null
                installPermissionAsked = false
                updateOffer = null
                Updates.dismiss(update)
                return
            }
            // The platform wants its own switch flipped before it opens the
            // installer. The verified file stays in the cache, so coming back
            // from that screen installs it instead of fetching it again.
            requestInstallAccess(update)
        }

        /** Fetches the offered build and hands it to the platform installer. */
        fun installUpdate(update: Updates.Update) {
            if (updateDownload >= 0) {
                return
            }
            installPermissionAsked = false
            updateDownload = 0
            scope.launch { deliverUpdate(update) }
        }

        /** Called when the activity comes back, e.g. from the install permission screen. */
        suspend fun resumeInstall() {
            val update = pendingInstall ?: return
            if (updateDownload >= 0) {
                return
            }
            updateDownload = 0
            deliverUpdate(update)
        }

        lateinit var permission: androidx.activity.result.ActivityResultLauncher<Array<String>>

        /**
         * The runtime permissions the archive declares that the platform has
         * not granted yet.
         *
         * The guest cannot ask for one itself: the dialog belongs to a real
         * activity and the answer is delivered to a real ActivityThread, so a
         * guest that waits for it waits forever. The container asks here,
         * before the guest starts, and the guest then reads the platform's
         * answer through its own checks.
         */
        fun missingPermissions(apkPath: String): Array<String> =
            GuestPermissions.missing(this@MainActivity, guest, apkPath)

        fun startGuest(app: ApkInfo) {
            // Preparing an archive rewrites the extracted dex and rebinds its
            // JNI entry points in the shared native world, so a second prepare
            // does not just waste a launch: it leaves the first guest's native
            // methods unresolved. The dev hook and the launcher can both reach
            // here for the same start (a recomposition restarts the effect), and
            // a tap during a start is the same story.
            if (running != null) {
                return
            }
            // Standalone: the archive gets an activity and a task of its own
            // (see GuestActivity). The library stays behind in its own task, so
            // no shell of it is on screen under the guest.
            if (LaunchMode.standalone(this@MainActivity, app.packageName)) {
                val overlay = PerfOverlay.Launch(PerfOverlay.shown(this@MainActivity))
                GuestActivity.start(this@MainActivity, app.path, app.label, app.iconPath, overlay)
                return
            }
            launchError = ""
            launchStage = LaunchStage.PREPARE
            running = app.path
            // The native world is built on a worker thread: booting the guest
            // userland and mapping the archive's libraries takes seconds, and
            // this thread is the one the platform watches.
            guest.launch(app.path) { error ->
                running = null
                launchError = error ?: ""
                keepScreenOn()
            }
        }

        /**
         * The shared tree is the only place a guest can work in, so nothing is
         * imported or started until the platform grants access to it.
         */
        fun requireStorage(): Boolean {
            if (GuestStorage.isAvailable()) {
                return true
            }
            notice = Notice(
                title = context.getString(R.string.storage_access_title),
                text = context.getString(R.string.storage_access_detail),
            )
            GuestStorage.request(this@MainActivity)
            return false
        }

        fun run(app: ApkInfo) {
            if (!requireStorage()) {
                return
            }
            val missing = missingPermissions(app.path)
            if (missing.isEmpty()) {
                startGuest(app)
            } else {
                waitingForPermission = app
                permission.launch(missing)
            }
        }

        /**
         * Asks the system launcher for a shortcut on the phone's own home
         * screen. The launcher owns that screen, so the container cannot draw
         * the icon itself: the platform shows its own confirmation instead.
         */
        fun pinShortcut(app: ApkInfo) {
            scope.launch {
                val pinned = withContext(Dispatchers.IO) {
                    Shortcuts.pin(this@MainActivity, app)
                }
                if (!pinned) {
                    notice = Notice(
                        title = context.getString(R.string.shortcut_title),
                        text = context.getString(R.string.shortcut_unsupported),
                    )
                }
            }
        }

        permission = rememberLauncherForActivityResult(
            ActivityResultContracts.RequestMultiplePermissions(),
        ) { granted ->
            val app = waitingForPermission ?: return@rememberLauncherForActivityResult
            waitingForPermission = null
            // The guest starts whether or not every answer was "allow": the
            // platform's answer is the truth the guest reads through its own
            // checks, and an application that needs a permission it did not get
            // says so in its own words. Refusing to start here turned one
            // denied optional permission into an application that never runs.
            val denied = granted.filterValues { !it }.keys
            if (denied.isNotEmpty()) {
                ArmbatLog.i("Armbat", "permissions denied: $denied")
            }
            startGuest(app)
        }

        LaunchedEffect(storageReady) {
            if (!storageReady) {
                // Asked once the shell exists, so the answer comes back to a
                // resumed activity rather than to a window still being built.
                GuestStorage.request(this@MainActivity)
                return@LaunchedEffect
            }
            refresh()
        }

        // Dev hook and pinned shortcut: `am start -e launch <package>` and a home
        // screen icon both name an archive instead of a tap. The request waits
        // for the library scan and is dropped once it was answered, so a
        // recomposition never starts the same archive twice.
        LaunchedEffect(storageReady, launchRequest, apps) {
            if (!storageReady || apps.isEmpty()) {
                return@LaunchedEffect
            }
            val target = launchRequest ?: return@LaunchedEffect
            launchRequest = null
            intent?.removeExtra(EXTRA_LAUNCH)
            apps.firstOrNull { it.packageName == target }?.let { run(it) }
        }

        // Resume an update download that survived process recreation;
        // otherwise ask whether a newer build exists.
        LaunchedEffect(Unit) {
            val pending = withContext(Dispatchers.IO) {
                Updates.pendingUpdate(this@MainActivity)
            }
            if (pending != null) {
                updateOffer = pending
                updateDownload = 0
                deliverUpdate(pending)
            } else {
                checkUpdates(manual = false)
            }
        }

        // The install permission is granted on a system screen, so the only
        // thing that tells this activity the answer changed is its own resume.
        DisposableEffect(Unit) {
            onResumed = {
                val pending = pendingInstall
                if (pending != null && updateDownload < 0) {
                    if (Updates.canInstall(this@MainActivity)) {
                        scope.launch { resumeInstall() }
                    } else if (!installPermissionAsked) {
                        requestInstallAccess(pending)
                    }
                }
            }
            onDispose { onResumed = null }
        }

        // One import path for both the file picker and an APK opened from
        // outside the container, so a tap on an archive behaves the same way
        // wherever it happens.
        suspend fun importArchive(uri: android.net.Uri) {
            if (!requireStorage()) {
                return
            }
            busy = true
            val result = withContext(Dispatchers.IO) { library.import(uri) }
            busy = false
            when (result) {
                is Library.Import.Added -> {
                    screen = Screen.Home
                    refresh()
                }

                is Library.Import.Duplicate -> notice = Notice(
                    title = context.getString(R.string.error_already_added),
                    text = context.getString(
                        R.string.error_already_added_detail,
                        result.app.label,
                    ),
                )

                Library.Import.Unreadable -> notice = Notice(
                    title = context.getString(R.string.error_read_apk),
                )
            }
        }

        /**
         * Places an expansion file next to the game it names.
         *
         * The name carries a package and a version, but the version in it is
         * whatever the site the file came from shipped. A game looks its
         * expansion file up by the version code it reads from its own
         * application info, and the container reports the archive's code there;
         * the copy is therefore named after that code. Without the rename the
         * file sits on disk and the game never opens it.
         */
        suspend fun placeExpansion(
            expansion: GuestData.Expansion,
            name: String,
            uri: Uri,
        ) {
            val app = apps.firstOrNull { it.packageName == expansion.packageName }
            if (app == null) {
                notice = Notice(
                    context.getString(R.string.data_no_package, name, expansion.packageName),
                )
                return
            }
            @Suppress("DEPRECATION")
            val code = runCatching {
                this@MainActivity.packageManager.getPackageArchiveInfo(app.path, 0)?.versionCode
            }.getOrNull() ?: expansion.version.toIntOrNull()
            if (code == null) {
                notice = Notice(context.getString(R.string.data_failed, name))
                return
            }
            val directory = GuestStorage.obbDir(expansion.packageName)
            val target = File(directory, "${expansion.kind}.$code.${expansion.packageName}.obb")
            val expected = GuestData.size(this@MainActivity, uri)
            val free = runCatching { StatFs(directory.absolutePath).availableBytes }
                .getOrDefault(Long.MAX_VALUE)
            if (expected > 0 && free < expected + FREE_MARGIN) {
                notice = Notice(context.getString(R.string.data_no_space, name))
                return
            }
            directory.mkdirs()
            dataName = name
            dataPercent = 0
            val done = withContext(Dispatchers.IO) {
                val input = runCatching { context.contentResolver.openInputStream(uri) }.getOrNull()
                if (input == null) {
                    return@withContext false
                }
                GuestData.copy(input, target, expected, cancelled = { !isActive }) { percent ->
                    dataPercent = percent
                }
            }
            // Stopped from the panel: there is no result to report, and the
            // .part file is already gone.
            if (dataJob?.isActive != true) {
                return
            }
            dataPercent = -1
            if (done) {
                // The game looks the file up by its own version code and reads
                // no other one, so a copy named after the previous version is
                // dead weight rather than a spare. It is removed only once the
                // new file is in place: a failed copy must not take the working
                // file with it.
                directory.listFiles { file ->
                    file.name.startsWith("${expansion.kind}.") && file.name.endsWith(".obb")
                }?.forEach { if (it != target) it.delete() }
            }
            notice = if (done) {
                Notice(context.getString(R.string.data_done_obb, name))
            } else {
                Notice(context.getString(R.string.data_failed, name))
            }
        }

        /**
         * Unpacks a cache archive into the folder it was packed from.
         *
         * A game reads its cache through paths the container maps, so the four
         * destinations are the four layouts that occur in the wild. The first
         * one is the shared tree: [GuestData.shared] strips any wrapper above
         * `Android/obb` or `Android/data`, sends `.obb` entries into the obb
         * tree, and puts the rest under game data.
         */
        suspend fun unpack(uri: Uri, name: String) {
            val app = zipApp
            if (zipTarget != GuestData.Target.ROOT && app == null) {
                return
            }
            val directory = when (zipTarget) {
                GuestData.Target.ROOT -> GuestStorage.root()
                GuestData.Target.INTERNAL ->
                    File(GuestStorage.dataDir(app!!.packageName), "files")

                GuestData.Target.EXTERNAL -> GuestStorage.externalFilesDir(app!!.packageName)
                GuestData.Target.DATA -> GuestStorage.dataDir(app!!.packageName)
            }
            val expected = GuestData.size(this@MainActivity, uri)
            val free = runCatching { StatFs(directory.absolutePath).availableBytes }
                .getOrDefault(Long.MAX_VALUE)
            // The packed size of a zip says little about what it holds; three
            // times is where a full volume stops being a surprise, and an
            // archive that is actually bigger still fails cleanly.
            if (expected > 0 && free < expected * 3 + FREE_MARGIN) {
                notice = Notice(context.getString(R.string.data_no_space, name))
                return
            }
            directory.mkdirs()
            dataName = name
            dataPercent = 0
            // The shared tree is the archive's own Android/obb and Android/data
            // layout, one folder deep or not; the other placements are a folder
            // the user picked, and an archive that names a path of its own there
            // is kept exactly as it is.
            val place: (String) -> String =
                if (zipTarget == GuestData.Target.ROOT) GuestData::shared else { name -> name }
            val result = withContext(Dispatchers.IO) {
                runCatching {
                    val input = context.contentResolver.openInputStream(uri)
                        ?: return@runCatching null
                    input.use {
                        GuestData.extract(
                            it,
                            directory,
                            expected,
                            cancelled = { !isActive },
                            place = place,
                        ) { percent -> dataPercent = percent }
                    }
                }.getOrNull()
            }
            if (dataJob?.isActive != true) {
                return
            }
            dataPercent = -1
            notice = when {
                result == null -> Notice(context.getString(R.string.data_failed, name))
                result.files == 0 -> Notice(context.getString(R.string.data_empty_zip, name))
                else -> Notice(context.getString(R.string.data_done_zip, result.files))
            }
        }

        /**
         * Takes the files the picker returned: expansion files go in at once, a
         * zip waits for the placement panel because only the user knows which
         * game a random archive belongs to.
         */
        fun importData(uris: List<Uri>) {
            if (uris.isEmpty() || !requireStorage()) {
                return
            }
            dataJob = scope.launch {
                try {
                    val zips = mutableListOf<Pair<Uri, String>>()
                    for (uri in uris) {
                        val name = GuestData.displayName(this@MainActivity, uri)
                        val zip = GuestData.isCacheArchive(this@MainActivity, uri, name)
                        if (name == null && !zip) {
                            continue
                        }
                        val shown = name ?: uri.lastPathSegment ?: "archive.zip"
                        val expansion = GuestData.expansion(shown)
                        when {
                            expansion != null -> placeExpansion(expansion, shown, uri)
                            zip -> zips += uri to shown
                            else -> notice = Notice(
                                context.getString(R.string.data_unknown, shown),
                            )
                        }
                    }
                    if (zips.isNotEmpty()) {
                        // A cache archive is usually renamed after its package,
                        // and a library of one entry makes the answer obvious;
                        // anything else is the user's choice in the panel.
                        val first = zips.first()
                        zipApp = apps.firstOrNull {
                            first.second.contains(it.packageName, ignoreCase = true)
                        } ?: apps.singleOrNull()
                        zipTarget = GuestData.Target.ROOT
                        zipQueue = zips
                    }
                } finally {
                    dataPercent = -1
                    dataJob = null
                }
            }
        }

        /** Places one archive of the queue; the panel then moves to the next. */
        fun startUnpack(uri: Uri, name: String) {
            dataJob = scope.launch {
                try {
                    unpack(uri, name)
                } finally {
                    dataPercent = -1
                    dataJob = null
                    zipQueue = zipQueue.filterNot { it.first == uri }
                }
            }
        }

        val dataPicker = rememberLauncherForActivityResult(
            ActivityResultContracts.OpenMultipleDocuments(),
        ) { uris -> importData(uris) }

        val picker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
            if (uri == null) return@rememberLauncherForActivityResult
            scope.launch { importArchive(uri) }
        }

        val soundPicker = rememberLauncherForActivityResult(
            ActivityResultContracts.OpenDocument(),
        ) { uri ->
            if (uri == null) return@rememberLauncherForActivityResult
            scope.launch {
                if (TouchSound.setCustom(context, uri)) {
                    touchSound = TouchSound.Mode.CUSTOM
                } else {
                    notice = Notice(
                        context.getString(R.string.touch_sound),
                        context.getString(R.string.touch_sound_unusable),
                    )
                }
            }
        }
        LaunchedEffect(Unit) { TouchSound.load(context) }

        // An archive opened from a file manager arrives as a VIEW intent with a
        // read grant for its content URI; the activity hands it over once and
        // clears it so a recreation does not import the same file again. An APK
        // joins the library, while a ZIP goes straight to the cache placement
        // panel. The handover is cleared only after the import finishes:
        // clearing it first would change this effect's key and cancel the copy
        // in flight.
        val incoming = pendingImport
        LaunchedEffect(incoming) {
            val uri = incoming ?: return@LaunchedEffect
            if (GuestData.isCacheArchive(context, uri)) {
                importData(listOf(uri))
            } else {
                importArchive(uri)
            }
            pendingImport = null
        }

        val filtering = query.isNotBlank()
        val visible = remember(apps, query) {
            if (!filtering) {
                apps
            } else {
                apps.filter {
                    it.label.contains(query, ignoreCase = true) ||
                        it.packageName.contains(query, ignoreCase = true)
                }
            }
        }

        BackHandler(enabled = screen != Screen.Home) {
            screen = when (val current = screen) {
                is Screen.SilenceEdit -> current.back
                Screen.MicroG, Screen.Themes, Screen.Wallpapers, Screen.OverlaySettings ->
                    Screen.Settings
                else -> Screen.Home
            }
        }
        BackHandler(enabled = menuApp != null) { menuApp = null }
        BackHandler(enabled = notice != null) { notice = null }
        // A running copy is the newest thing on screen, so the back key stops it
        // before it dismisses anything underneath.
        BackHandler(enabled = dataPercent >= 0) { dataJob?.cancel() }

        val selectedTheme = ArmbatThemes.resolve(themeId)
        ArmbatThemeProvider(theme = selectedTheme, wallpaper = wallpaperChoice) {
            Box(
                Modifier
                    .fillMaxSize()
                    .background(LocalArmbatTheme.current.palette.background),
            ) {
            Column(Modifier.fillMaxSize()) {
                KitKatStatusBar()
                Box(Modifier.weight(1f)) {
                    when (val current = screen) {
                        Screen.Home -> HomeScreen(
                            apps = visible,
                            loading = storageReady && !listed,
                            filtering = filtering,
                            query = query,
                            onQueryChange = { query = it },
                            running = running,
                            busy = busy,
                            message = launchError,
                            onLaunch = { run(it) },
                            onMenu = { app, anchor ->
                                menuAnchor = anchor
                                menuApp = app
                            },
                            onAddApk = { picker.launch(arrayOf("*/*")) },
                            onAddData = { dataPicker.launch(arrayOf("*/*")) },
                            onSettings = { screen = Screen.Settings },
                            onApps = { screen = Screen.Apps },
                        )

                        is Screen.Details -> DetailsScreen(
                            app = current.app,
                            launching = running == current.app.path,
                            launchError = launchError,
                            onBack = { screen = Screen.Home },
                            onLaunch = { run(current.app) },
                            onDelete = { deleteApp = current.app },
                        )

                        is Screen.PackageSettings -> PackageSettingsScreen(
                            app = current.app,
                            onBack = { screen = Screen.Home },
                            onSilence = {
                                screen = Screen.SilenceEdit(
                                    current.app,
                                    back = Screen.PackageSettings(current.app),
                                )
                            },
                        )

                        Screen.MicroG -> MicroGScreen(
                            onBack = { screen = Screen.Settings },
                        )

                        Screen.Settings -> SettingsScreen(
                            localeTag = localeTag,
                            logLevel = logLevel,
                            glFrame = glFrame,
                            jniTrace = jniTrace,
                            widescreen = widescreen,
                            standalone = standalone,
                            resolution = resolution,
                            density = density,
                            refreshRate = screenRate,
                            imageMode = imageMode,
                            channel = channel,
                            version = version,
                            updateStatus = updateStatus,
                            themeName = stringResource(selectedTheme.name),
                            wallpaperName = stringResource(
                                resolvedWallpaper(selectedTheme, wallpaperChoice, context).label,
                            ),
                            onTheme = { screen = Screen.Themes },
                            onWallpaper = { screen = Screen.Wallpapers },
                            touchSound = touchSound,
                            onTouchSound = { picked ->
                                if (picked == TouchSound.Mode.CUSTOM) {
                                    soundPicker.launch(arrayOf("audio/*"))
                                } else {
                                    touchSound = picked
                                    scope.launch { TouchSound.setMode(context, picked) }
                                }
                            },
                            onLocale = { tag ->
                                localeTag = tag
                                AppLocale.set(this@MainActivity, tag)
                            },
                            onLogLevel = { level ->
                                logLevel = level
                                ArmbatLog.setLevel(level)
                            },
                            onGlFrame = { on ->
                                glFrame = on
                                FrameDiagnostics.setEnabled(this@MainActivity, on)
                            },
                            onJniTrace = { on ->
                                jniTrace = on
                                JniTrace.setEnabled(this@MainActivity, on)
                            },
                            onWidescreen = { on ->
                                widescreen = on
                                GuestScreen.setWidescreen(this@MainActivity, on)
                            },
                            onStandalone = { on ->
                                standalone = on
                                LaunchMode.setStandalone(this@MainActivity, on)
                            },
                            onResolution = { picked ->
                                resolution = picked
                                GuestScreen.setResolution(this@MainActivity, null, picked)
                            },
                            onDensity = { picked ->
                                density = picked
                                GuestScreen.setDensity(this@MainActivity, null, picked)
                            },
                            onRefreshRate = { hz ->
                                screenRate = hz
                                GuestScreen.setRefreshRate(this@MainActivity, null, hz)
                            },
                            onImageMode = { picked ->
                                imageMode = picked
                                GuestImage.setMode(this@MainActivity, picked)
                            },
                            onOverlaySettings = { screen = Screen.OverlaySettings },
                            onMicroG = { screen = Screen.MicroG },
                            onChannel = { picked ->
                                channel = picked
                                Updates.setChannel(this@MainActivity, picked)
                                updateStatus = Updates.Status.Idle
                                // Anything found for the other channel is not an
                                // answer about this one.
                                updateOffer = null
                                pendingInstall = null
                                installPermissionAsked = false
                                // The point of picking a channel is to see what
                                // it offers, so the check follows the tap.
                                scope.launch { checkUpdates(manual = true) }
                            },
                            onCheckUpdates = { scope.launch { checkUpdates(manual = true) } },
                            onAbout = { screen = Screen.About },
                            onBack = { screen = Screen.Home },
                        )

                        is Screen.SilenceEdit -> SilenceEditorScreen(
                            packageName = current.app.packageName,
                            title = current.app.label,
                            onDone = { screen = current.back },
                            onBack = { screen = current.back },
                        )

                        Screen.About -> AboutScreen(
                            appCount = apps.size,
                            version = version,
                            onBack = { screen = Screen.Settings },
                        )

                        Screen.Apps -> AppsScreen(
                            apps = apps,
                            running = running,
                            onLaunch = { run(it) },
                            onMenu = { app, anchor ->
                                menuAnchor = anchor
                                menuApp = app
                            },
                            onBack = { screen = Screen.Home },
                        )

                        Screen.OverlaySettings -> OverlaySettingsScreen(
                            onBack = { screen = Screen.Settings },
                        )

                        Screen.Themes -> ThemePickerScreen(
                            currentThemeId = themeId,
                            onPick = { id ->
                                themeId = id
                                UiCustomization.setThemeId(context, id)
                            },
                            onBack = { screen = Screen.Settings },
                        )

                        Screen.Wallpapers -> WallpaperPickerScreen(
                            choice = wallpaperChoice,
                            onApply = { picked ->
                                wallpaperChoice = picked
                                UiCustomization.setWallpaper(context, picked)
                                screen = Screen.Settings
                            },
                            onBack = { screen = Screen.Settings },
                        )
                    }

                    // The menu a held tile opens. Each entry closes it first, so
                    // the panel never floats over the screen it switched to.
                    menuApp?.let { app ->
                        AppContextMenu(
                            app = app,
                            anchor = menuAnchor,
                            onInfo = { screen = Screen.Details(app) },
                            onSettings = { screen = Screen.PackageSettings(app) },
                            onShortcut = { pinShortcut(app) },
                            onDelete = { deleteApp = app },
                            onDismiss = { menuApp = null },
                        )
                    }

                    // Deleting removes the archive, not the game's data: a save
                    // is the one thing the container cannot get back.
                    deleteApp?.let { app ->
                        ConfirmDialog(
                            title = context.getString(R.string.delete_confirm_title),
                            text = context.getString(R.string.delete_confirm_detail, app.label),
                            confirm = context.getString(R.string.delete),
                            onConfirm = {
                                deleteApp = null
                                scope.launch {
                                    busy = true
                                    withContext(Dispatchers.IO) { library.delete(app) }
                                    busy = false
                                    // Every screen that names the archive is
                                    // about a file that no longer exists.
                                    screen = Screen.Home
                                    refresh()
                                }
                            },
                            onDismiss = { deleteApp = null },
                        )
                    }

                    updateOffer?.let { offer ->
                        UpdateDialog(
                            version = offer.version,
                            download = updateDownload,
                            onInstall = { installUpdate(offer) },
                            onDismiss = {
                                if (updateDownload < 0) {
                                    updateOffer = null
                                    Updates.dismiss(offer)
                                }
                            },
                        )
                    }

                    zipQueue.firstOrNull()?.let { (uri, name) ->
                        DataDialog(
                            fileName = name,
                            apps = apps,
                            app = zipApp,
                            target = zipTarget,
                            onApp = { zipApp = it },
                            onTarget = { zipTarget = it },
                            onUnpack = { startUnpack(uri, name) },
                            onDismiss = { zipQueue = emptyList() },
                        )
                    }

                    if (dataPercent >= 0) {
                        DataProgressDialog(
                            name = dataName,
                            percent = dataPercent,
                            onCancel = { dataJob?.cancel() },
                        )
                    }

                    // An alert of the updater (a failed download, a missing
                    // install permission) has to be readable over the offer that
                    // caused it, so it is drawn last.
                    notice?.let { current ->
                        MessageDialog(
                            title = current.title,
                            text = current.text,
                            onDismiss = { notice = null },
                        )
                    }
                }

                NavBar(
                    onBack = {
                        when (screen) {
                            Screen.Home -> finish()
                            Screen.MicroG, Screen.Themes, Screen.Wallpapers,
                            Screen.OverlaySettings -> screen = Screen.Settings
                            else -> screen = Screen.Home
                        }
                    },
                    onHome = { screen = Screen.Home },
                    onRecents = { screen = Screen.Apps },
                )
            }

            if (running != null) {
                LaunchScreen(
                    app = apps.firstOrNull { it.path == running },
                    stage = launchStage,
                )
            }
        }
        }
    }

    companion object {
        /** What the notification's close button asks this activity to do. */
        const val ACTION_CLOSE = "dev.armbat.CLOSE"

        /**
         * The package an outside start asks the shell to run: the dev hook's
         * extra and the intent a pinned home-screen shortcut carries.
         */
        const val EXTRA_LAUNCH = "launch"

        /**
         * How much room an expansion file or an archive needs on top of its own
         * size. A volume filled to the last byte makes the write fail halfway
         * through, which is the one outcome the .part file cannot hide.
         */
        private const val FREE_MARGIN = 16L * 1024 * 1024
    }
}
