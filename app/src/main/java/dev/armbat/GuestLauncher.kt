package dev.armbat

import android.app.Activity
import android.app.Application
import android.app.Instrumentation
import android.app.Service
import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.ContentResolver
import android.content.Context
import android.content.ContextWrapper
import android.content.Intent
import android.content.IntentFilter
import android.content.ServiceConnection
import android.content.SharedPreferences
import android.content.pm.ActivityInfo
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.content.res.Resources
import android.database.DatabaseErrorHandler
import android.database.sqlite.SQLiteDatabase
import android.graphics.PixelFormat
import android.graphics.Rect
import android.graphics.Region
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.StrictMode
import android.view.Display
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceControl
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.ViewParent
import android.view.ViewTreeObserver
import android.view.Window
import android.view.WindowManager
import android.view.WindowMetrics
import android.widget.FrameLayout
import com.android.tools.smali.dexlib2.AccessFlags
import com.android.tools.smali.dexlib2.DexFileFactory
import com.android.tools.smali.dexlib2.Opcodes
import dalvik.system.DexClassLoader
import org.lsposed.hiddenapibypass.HiddenApiBypass
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.net.URL
import java.security.MessageDigest
import java.util.concurrent.ConcurrentHashMap
import java.util.zip.ZipFile
import kotlin.math.min

/**
 * Runs an APK's Java part inside this process.
 *
 * The dex is loaded with DexClassLoader; the launchable Activity is instantiated
 * and given the pieces Activity.attach() would normally give it: a base context
 * whose resources come from the archive, a PhoneWindow, the application, the
 * main thread, the host's window token. The guest's decor view is then placed
 * into the host Activity's own content, so both windows share one real
 * ViewRootImpl and the framework handles drawing and touch.
 *
 * Activity.attach itself is not used: it is hidden and its parameter list changes
 * between releases. Everything here is either public API or a field that a
 * container has to set anyway.
 *
 * The guest sees a virtual display sized after the application's own era (see
 * [virtualSize]) unless a size was chosen in Settings, not the physical one.
 * Old games read the display size to lay
 * out their interface and then compare raw touch coordinates against it, so both
 * have to agree, and the physical screen of a current phone is far too tall for
 * them. The guest's picture is scaled to fit and the leftover space is left
 * black; touches are translated back into the virtual space.
 *
 * The process is exempt from ART's hidden API enforcement (see
 * ArmbatApp.installHiddenApiExemptions), so fields like Activity.mWindow and
 * the PhoneWindow class are reachable without a debuggable process.
 */
class GuestLauncher(
    private val host: Activity,
    private val overlayConfig: () -> PerfOverlay.Launch? = { null },
) {

    /**
     * DexClassLoader over the archive's dex files, plus the archive itself as a
     * source of class-path resources.
     *
     * Old games (Doodle Jump included) read their game data with
     * Class.getResourceAsStream("/assets/data/..."), which asks the defining
     * class loader, not the package's AssetManager. A plain DexClassLoader only
     * looks at its parent and at the extracted dex directory, so those lookups
     * have to be answered from the APK's zip. The same is true of resources at
     * the zip root: on a device the APK is itself a class-path element, and
     * libraries such as ResourceBundle read their version properties there.
     */
    private class GuestClassLoader(
        private val dexPath: String,
        private val optimizedDirectory: String,
        libraryPath: String?,
        parent: ClassLoader,
        private val apkPath: String,
        private val hostImage: Boolean,
    ) : DexClassLoader(dexPath, optimizedDirectory, libraryPath, parent) {
        private val archive: String = File(apkPath).toURI().toURL().toString()
        private val parentLoader: ClassLoader = parent

        /**
         * The dex a protector decrypted in memory, if it never reached this
         * loader's dex path; see recoverProtectorDex. Looked up only after the
         * archive's own dex, so nothing already resolvable changes.
         */
        private var memoryLoader: DexClassLoader? = null

        /** Payload dexes outside [dexPath]; native tables are read from them too. */
        private val extraDexes = ArrayList<File>()

        fun hasMemoryDex(): Boolean = synchronized(this) { memoryLoader != null }

        fun adoptMemoryDex(file: File): Boolean = synchronized(this) {
            if (memoryLoader != null) return false
            memoryLoader = PayloadClassLoader(file, optimizedDirectory, parentLoader, this)
            extraDexes += file
            nativeTables.clear()
            true
        }

        /** A class this loader defines itself, bypassing parents; used for platform stand-ins. */
        fun ownClass(name: String): Class<*> = findClass(name)

        /** A class from the archive and platform dexes only, without the payload fallback. */
        fun archiveClass(name: String, resolve: Boolean): Class<*> = super.loadClass(name, resolve)

        /**
         * Whether a type is one of the guest's own. An adopted payload defines
         * its classes itself, so the archive's classes and the protector's
         * classes share this loader as their owner even though their defining
         * loader is not the same object.
         */
        fun owns(type: Class<*>): Boolean = synchronized(this) {
            type.classLoader === this || (memoryLoader != null && type.classLoader === memoryLoader)
        }

        /**
         * An archive whose activity derives from NativeActivity expects the
         * platform class to own the native side. The platform class only knows
         * how to dlopen an arm64 library, which an armeabi-v7a archive does not
         * have, so the container ships its own: a dex next to the archive's that
         * defines android.app.NativeActivity. The runtime insists that the
         * loader resolves the name to the very class it is defining, so the
         * parent has to be skipped here and the class defined by this loader.
         */
        override fun loadClass(name: String, resolve: Boolean): Class<*> {
            // Both names have to come from this dex rather than from the
            // platform: the platform's NativeActivity cannot host an arm32
            // library, and the platform's TelephonyManager refuses to answer a
            // process that targets a current SDK (see the class itself).
            if (name == NATIVE_ACTIVITY || name == TELEPHONY_MANAGER) {
                return findClass(name)
            }
            // The container also carries a stand-in for the NVIDIA system class
            // a native library looks up by name. An emulated archive keeps its
            // own copy: its native methods belong to the library that runs in
            // the guest world. A 64-bit archive's library runs here instead,
            // and its copy is the wrong answer -- those methods wait for vendor
            // services this device does not have -- so the stand-in wins.
            if (name == NVSI_UTIL && !hostImage) {
                runCatching { findClass(name) }.getOrNull()?.let { return it }
            }
            try {
                return super.loadClass(name, resolve)
            } catch (missing: ClassNotFoundException) {
                // A protector can decrypt its real dex into memory and hand it
                // to the runtime through internals this ART no longer has (see
                // recoverProtectorDex). Those classes never appear in the path
                // the protector patched, so the adopted dex is the last answer.
                val adopted = memoryLoader ?: throw missing
                try {
                    return adopted.loadClass(name)
                } catch (absent: ClassNotFoundException) {
                    throw missing
                }
            }
        }

        override fun findResource(name: String): URL? {
            val present = runCatching {
                ZipFile(apkPath).use { it.getEntry(name) != null }
            }.getOrDefault(false)
            if (present) {
                return URL("jar:$archive!/$name")
            }
            return super.findResource(name)
        }

        /**
         * The platform runs a library's JNI_OnLoad when System.loadLibrary
         * loads it, after the archive's Java code has set up the state the
         * entry reads. The stand-ins here are empty files, so the archive's own
         * entry is run now, at that same point; a library without one passes
         * through untouched.
         */
        override fun findLibrary(name: String): String? {
            // The monitor libraryLoaded needs; Runtime.loadLibrary0 already holds it.
            synchronized(Runtime.getRuntime()) { GuestNatives.libraryLoaded(name) }
            return super.findLibrary(name)
        }

        /** Native methods of one class, as "name signature" lines. */
        private val nativeTables = ConcurrentHashMap<String, Array<String>>()

        /**
         * The native methods a class declares, read from the archive's own dex.
         *
         * Reflection answers with the whole class or not at all: one signature
         * that names a class the archive does not ship makes
         * `getDeclaredMethods` throw `NoClassDefFoundError` and hides every
         * native method of the class. Monster Hunter references a KDDI billing
         * class its repack dropped, and the container bound none of its twelve
         * natives. A dex does not depend on what the runtime can resolve.
         */
        fun nativeSignatures(descriptor: String): Array<String> {
            nativeTables[descriptor]?.let { return it }
            val found = ArrayList<String>()
            val files = synchronized(this) {
                dexPath.split(File.pathSeparatorChar).map { File(it) } + extraDexes
            }
            for (file in files) {
                if (!file.isFile) continue
                val dex = runCatching {
                    DexFileFactory.loadDexFile(file, Opcodes.getDefault())
                }.getOrNull() ?: continue
                for (type in dex.classes) {
                    if (type.type != descriptor) continue
                    for (method in type.methods) {
                        if ((method.accessFlags and AccessFlags.NATIVE.value) == 0) continue
                        val signature = method.parameterTypes.joinToString(
                            separator = "",
                            prefix = "(",
                            postfix = ")",
                        ) { it.toString() } + method.returnType
                        found.add(method.name + " " + signature)
                    }
                }
            }
            val table = found.toTypedArray()
            nativeTables[descriptor] = table
            return table
        }
    }

    /**
     * The loader for the dex a protector decrypted at run time.
     *
     * Its defining loader is this one, so `findLibrary`, `JNI_OnLoad`'s
     * `FindClass` and unregistered native methods reach the guest the same way
     * an archive class does, and classes it names in the platform dex are
     * resolved from the guest's own platform classes rather than the host's.
     */
    private class PayloadClassLoader(
        file: File,
        optimizedDirectory: String,
        parent: ClassLoader,
        private val owner: GuestClassLoader,
    ) : DexClassLoader(file.absolutePath, optimizedDirectory, null, parent) {
        override fun loadClass(name: String, resolve: Boolean): Class<*> {
            if (name == NATIVE_ACTIVITY || name == TELEPHONY_MANAGER) {
                return owner.ownClass(name)
            }
            try {
                return super.loadClass(name, resolve)
            } catch (missing: ClassNotFoundException) {
                try {
                    return owner.archiveClass(name, resolve)
                } catch (_: ClassNotFoundException) {
                    throw missing
                }
            }
        }

        override fun findLibrary(name: String): String? = owner.findLibrary(name)
    }

    private class GuestContext(
        base: Context,
        private val guestResources: Resources,
        private val guestLoader: ClassLoader,
        private val guestApkPath: String,
        private val guestArchive: android.content.pm.ApplicationInfo?,
        private val guestProviders: Array<android.content.pm.ProviderInfo>?,
        private val guestLibraryDir: String?,
        private val guestToken: IBinder?,
        private val guestPackage: String,
        private val startGuest: (Intent) -> Boolean,
    ) : ContextWrapper(base) {
        private var guestTheme: Resources.Theme? = null

        /**
         * The manager a guest obtains from this context, built on first use.
         *
         * It is a real platform WindowManagerImpl whose context answers with
         * the guest display and resources.
         * Window.setWindowManager casts a manager to WindowManagerImpl and
         * derives the parent window from it; a Dialog takes the activity's
         * local manager, and any window added through it lands on the real
         * default display with the guest's metrics (see guestDisplay).
         */
        private val guestWindowManager: WindowManager? by lazy {
            val bound = windowContext?.let { createGuestWindowManager(it, guestToken) }
            if (bound != null) return@lazy bound
            // Without a display-bound context guest windows would take host metrics; keep the
            // host manager only as a last resort and make the loss visible.
            ArmbatLog.w("Armbat", "guest window manager: no display context, using host display")
            runCatching {
                baseContext.getSystemService(android.content.Context.WINDOW_SERVICE) as? WindowManager
            }.getOrNull()
        }

        /**
         * The real default display viewed through the guest's resources.
         *
         * Its id stays 0, so windows the guest adds itself -- dialogs, popups,
         * toasts -- go to the host display and are visible. DisplayInfo reads
         * the virtual size from the guest configuration's app bounds and the
         * density through compatibility info, so code that maps touches from
         * the display still sees the guest screen, not the panel.
         */
        private val guestDisplay: Display by lazy {
            compatibleDisplay(guestResources) ?: baseContext.display
        }

        /**
         * The context the guest's WindowManagerImpl is bound to.
         *
         * ContextWrapper.getDisplayNoVerify() became final on Android 17, so
         * the manager reads the display through a display context instead.
         */
        private val windowContext: Context? by lazy {
            val context = createGuestDisplayContext()
            if (context == null) {
                ArmbatLog.w("Armbat", "guest window context: display context unavailable")
            }
            context?.let { GuestWindowContext(it) }
        }

        private fun createGuestDisplayContext(): Context? {
            // A token context is the platform's UI-context base; pinning the guest display on it
            // keeps the guest's adjustments and metrics.
            val tokenContext = guestToken?.let { token ->
                runCatching {
                    val method = Context::class.java.getMethod(
                        "createTokenContext",
                        IBinder::class.java,
                        Display::class.java,
                    )
                    method.invoke(baseContext, token, guestDisplay) as Context
                }.onFailure { ArmbatLog.w("Armbat", "guest token context: $it") }.getOrNull()
            }
            for (source in listOfNotNull(tokenContext, baseContext)) {
                runCatching { source.createDisplayContext(guestDisplay) }
                    .onSuccess { return it }
                    .onFailure { ArmbatLog.w("Armbat", "guest display context: $it") }
            }
            return null
        }

        private inner class GuestWindowContext(base: Context) : ContextWrapper(base) {
            override fun getResources(): Resources = guestResources
        }

        /**
         * The Application of this guest process, once it exists.
         *
         * On a device getApplicationContext() answers with the Application
         * itself, whatever context of the process it is asked on. The base
         * context has to exist before the Application is created, so this
         * stays unset until guestApplication below publishes it.
         */
        var guestApplication: Application? = null

        /** One line per call and target: a retry loop must not flood the log. */
        private val refusedServiceCalls: MutableSet<String> = ConcurrentHashMap.newKeySet<String>()

        /**
         * Package queries from a guest describe the archive, not the container:
         * an SDK reads its own <meta-data> and its own version through this, and
         * the platform would answer both from the container's manifest.
         */
        private val microGPackages: MicroGPackages? by lazy {
            MicroGPackages.create(baseContext, baseContext.packageManager, baseContext.packageName)
        }

        private val guestPackageManager: GuestPackageManager by lazy {
            GuestPackageManager(
                baseContext.packageManager,
                guestArchive,
                guestApkPath,
                guestResources,
                guestLibraryDir,
                { dataDir.path },
                baseContext.packageName,
                microGPackages,
            )
        }

        override fun getPackageManager(): android.content.pm.PackageManager = guestPackageManager

        /** Whether a launch error names a Google package this guest asked for and lacked. */
        fun missingGooglePackageMentioned(message: String): Boolean =
            guestPackageManager.missingGooglePackageMentioned(message)

        /**
         * The providers the archive declares in its own manifest, hosted in
         * this process (see GuestContentProviders).
         *
         * The platform never installs a guest archive, so its providers are not
         * in the system's registry and a resolver call for one of its own
         * authorities ends in `IllegalArgumentException: Unknown URL`. Piano
         * Tiles 2 queries its provider from the main thread while the engine
         * starts, and the exception ends the activity before the first frame.
         */
        private val guestContentProviders: GuestContentProviders by lazy {
            GuestContentProviders(this, guestLoader, guestPackage, guestProviders)
        }

        fun startGuestContentProviders() {
            guestContentProviders.start()
        }

        /**
         * The services the archive declares, hosted in this process (see
         * GuestServices).
         *
         * The platform never installs a guest archive, so a bind or a start for
         * one of its own services cannot be routed anywhere and answers like a
         * call for a package that is absent. Resident Evil 4 asks its own
         * downloader service to fetch the expansion file and never starts the
         * download while that service does not exist.
         *
         * Created on first use and forgotten with the session: a service is
         * part of the guest world, not of the container.
         */
        private var guestServicesHosted: GuestServices? = null

        /** Legacy Play licensing service answered locally (see GuestLicensing). */
        private var guestLicensingHosted: GuestLicensing? = null

        private val guestLicensing: GuestLicensing
            get() = guestLicensingHosted ?: GuestLicensing { packageName ->
                guestPackageManager.getPackageInfo(packageName, 0).versionCode.toString()
            }.also { guestLicensingHosted = it }

        /**
         * Host bindings registered through [HostServiceConnection], keyed by
         * the guest connection they forward to.
         */
        private val hostServiceConnections =
            ConcurrentHashMap<ServiceConnection, HostServiceConnection>()

        private val guestServices: GuestServices
            get() = guestServicesHosted ?: GuestServices(
                this,
                guestLoader,
                guestPackage,
            ) { guestApplication }.also { guestServicesHosted = it }

        /** Ends the services the guest left running, before its world goes. */
        fun destroyGuestServices() {
            if (microGRuntimeDelegate.isInitialized()) {
                microGRuntimeDelegate.value?.destroy()
            }
            guestServicesHosted?.destroyAll()
            guestLicensingHosted?.destroyAll()
        }

        private val microGRuntimeDelegate = lazy {
            MicroGRuntime.create(baseContext, this, guestPackageManager, microGPackages)
        }

        private val microGRuntime: MicroGRuntime? by microGRuntimeDelegate

        private fun microGTargets(intent: Intent): Boolean =
            microGPackages?.targets(intent, MicroGPackages.Kind.SERVICE, 0) == true

        /**
         * A resolver that answers the archive's own authorities from those
         * hosted providers and everything else from the system, as the guest
         * would get on a device with the package installed.
         */
        private val guestProviderSources: GuestProviderSources by lazy {
            GuestProviderSources(guestContentProviders) { authority ->
                if (microGPackages?.authorityOwner(authority) != null) {
                    runCatching { microGRuntime?.providerHostsFor(authority) }.getOrNull()
                } else {
                    null
                }
            }
        }

        private val guestContentResolver: ContentResolver by lazy {
            GuestContentResolver(this, baseContext.contentResolver, guestProviderSources)
        }

        override fun getContentResolver(): ContentResolver = guestContentResolver

        /**
         * A package the device does not have answers the way the platform
         * answers for one that is not installed: with NameNotFoundException.
         *
         * The context may otherwise be built by the host, and the guest would
         * then read the phone's own copy of that package -- its resources, its
         * data, its code. An old game's bundled Google+ button asks Play
         * services for the context, resolves its own icon there, and calls
         * Resources.getDrawable(0) when only the modern package is present;
         * that exception is on the main thread and ends the process.
         */
        override fun createPackageContext(packageName: String, flags: Int): Context {
            if (packageName == guestPackage) return this
            if (microGPackages?.has(packageName) == true) {
                return runCatching { microGRuntime?.contextFor(packageName) }.getOrNull()
                    ?: throw android.content.pm.PackageManager.NameNotFoundException(
                        "$packageName is not available",
                    )
            }
            if (guestPackageManager.isAbsentPackage(packageName)) {
                guestPackageManager.noteAbsentPackage(packageName)
                throw android.content.pm.PackageManager.NameNotFoundException(
                    "$packageName is not installed",
                )
            }
            return super.createPackageContext(packageName, flags)
        }

        /**
         * The storage permissions the platform stopped granting.
         *
         * An archive built for the Android 4 era checks READ and
         * WRITE_EXTERNAL_STORAGE before it starts its engine. Both are capped by
         * target SDK on a current release: the platform answers "denied" to
         * every application, whatever the user chose, and the archive stops at
         * its own permission screen. The container cannot run at all without
         * all files access, which is strictly more than those permissions ever
         * gave, so the guest is answered from that grant.
         *
         * The answer has to be the same in every form the archive can ask it
         * in. The context returns "denied" from the container's own uid for a
         * permission the container does not declare, so an archive that asks
         * `checkCallingOrSelfPermission` (Unity's player does, before it starts
         * its engine) is told "denied" for storage while `checkPermission`
         * says "granted", and it then walks a runtime-permission path that a
         * current platform no longer supports.
         */
        private fun grantedByAllFiles(permission: String): Boolean =
            GuestStorage.isAvailable() && permission in STORAGE_FROM_ALL_FILES

        override fun checkPermission(permission: String, pid: Int, uid: Int): Int =
            if (grantedByAllFiles(permission)) {
                android.content.pm.PackageManager.PERMISSION_GRANTED
            } else {
                super.checkPermission(permission, pid, uid)
            }

        override fun checkCallingPermission(permission: String): Int =
            if (grantedByAllFiles(permission)) {
                android.content.pm.PackageManager.PERMISSION_GRANTED
            } else {
                super.checkCallingPermission(permission)
            }

        override fun checkCallingOrSelfPermission(permission: String): Int =
            if (grantedByAllFiles(permission)) {
                android.content.pm.PackageManager.PERMISSION_GRANTED
            } else {
                super.checkCallingOrSelfPermission(permission)
            }

        override fun checkSelfPermission(permission: String): Int =
            if (grantedByAllFiles(permission)) {
                android.content.pm.PackageManager.PERMISSION_GRANTED
            } else {
                super.checkSelfPermission(permission)
            }

        override fun enforcePermission(
            permission: String,
            pid: Int,
            uid: Int,
            message: String?,
        ) {
            if (!grantedByAllFiles(permission)) {
                super.enforcePermission(permission, pid, uid, message)
            }
        }

        override fun enforceCallingPermission(permission: String, message: String?) {
            if (!grantedByAllFiles(permission)) {
                super.enforceCallingPermission(permission, message)
            }
        }

        override fun enforceCallingOrSelfPermission(permission: String, message: String?) {
            if (!grantedByAllFiles(permission)) {
                super.enforceCallingOrSelfPermission(permission, message)
            }
        }

        /**
         * The application info the guest sees is the archive's manifest,
         * presented in this installed process.
         *
         * Cloning the archive wholesale would expose an uninstalled package:
         * uid -1, a data directory that does not exist, and a repacker's
         * FLAG_DEBUGGABLE. Those identity fields, together with the paths the
         * container answers for the archive, are the only parts taken from
         * the container; everything the manifest declares (SDK levels, theme,
         * labels, flags) comes from the archive. The platform reads the SDK
         * level here for behaviour the archive was built against, so leaving
         * the container's would give an old archive the current platform's
         * rules. (Android 17 removed WebView's own targetSdk gate; legacy
         * WebView calls are dispatched to the main thread by [GuestDex] via
         * LegacyWebViewDispatch.) nativeLibraryDir matters most for paths: a
         * Unity application hands it to its native loader, which dlopens
         * libunity.so from it, and the container's own directory holds 64-bit
         * stand-ins instead of the guest's libraries.
         */
        private val guestApplicationInfo: android.content.pm.ApplicationInfo by lazy {
            GuestApplicationInfo.present(
                guestArchive,
                baseContext.applicationInfo,
                guestApkPath,
                guestPackageManager.presentedLibraryDir(),
                dataDir.path,
                true,
            )
        }

        override fun getApplicationInfo(): android.content.pm.ApplicationInfo = guestApplicationInfo

        /**
         * The package the guest believes it is.
         *
         * Library code resolves its own resources by name -- Nimble asks the
         * framework for "components.xml" of the package it thinks it is -- and
         * the framework would look for the container's package instead, find
         * nothing and hand back a null map. Paths the guest builds from this
         * name also have to be the archive's, or they point at the container's
         * (nonexistent) external directory.
         */
        override fun getPackageName(): String = guestPackage

        /**
         * The display a guest may draw on: the default display with the guest's
         * metrics. Its real id keeps secondary windows (a WebView's window
         * context included) on the host display, where they are visible, while
         * the app bounds and compatibility scaling make its size and density
         * the guest's own.
         */
        override fun getDisplay(): Display = guestDisplay

        override fun getResources(): Resources = guestResources

        /**
         * The application context of a guest has to resolve the archive's
         * resources: SDKs inflate their own layouts and read their own strings
         * through it, and the container's resources do not contain those ids.
         *
         * It is the archive's Application, as on a device: code that keeps
         * process-wide state behind an `instanceof Application` check (the
         * playmods launcher of Slendytubbies does this in its own onCreate)
         * otherwise never initializes and dereferences a null singleton on
         * the first lifecycle callback. The Application is attached to this
         * context, so resources and package answers are still the archive's.
         */
        override fun getApplicationContext(): Context = guestApplication ?: this

        /**
         * A cloned inflater, so layouts referenced by the archive's ids are
         * inflated with the archive's resources instead of the container's.
         */
        private val guestInflater: android.view.LayoutInflater by lazy {
            android.view.LayoutInflater.from(baseContext).cloneInContext(this)
        }

        /**
         * The phone the archive sees. It has to be the guest's own class, not
         * the platform's: the archive's code casts what it gets to the
         * TelephonyManager its class loader resolves, and on a current platform
         * the real one throws a SecurityException at the identifiers that this
         * era of application reads before it does anything else.
         */
        private val guestTelephony: Any? by lazy {
            runCatching {
                guestLoader.loadClass(TELEPHONY_MANAGER)
                    .getDeclaredConstructor()
                    .newInstance()
            }.getOrNull()
        }

        override fun getSystemService(name: String): Any? = when (name) {
            LAYOUT_INFLATER_SERVICE -> guestInflater
            // A Dialog takes its manager here and the platform casts it to
            // WindowManagerImpl inside Window.setWindowManager, so this answers
            // a real manager bound to this context, not a substitute.
            android.content.Context.WINDOW_SERVICE -> guestWindowManager ?: super.getSystemService(name)
            android.content.Context.TELEPHONY_SERVICE -> guestTelephony ?: super.getSystemService(name)
            else -> super.getSystemService(name)
        }

        override fun getAssets() = guestResources.assets

        override fun getClassLoader(): ClassLoader = guestLoader

        /**
         * The directory is answered only once it is really there.
         *
         * The onCreate-returned promise is not enough: the tree sits on the
         * shared storage, where mkdirs answers a bare false -- the all-files
         * grant missing, the volume unmounted, the media provider refusing --
         * and a guest that gets such a path dies in its own code. Modern
         * Combat 4's installer asks getFilesDir at start-up, calls
         * File.list() on it and reads the length of the answer: a directory
         * that does not exist makes list() null, the length throws, and the
         * activity goes down before its first frame.
         *
         * The container's own private directory cannot fail that way, so it
         * answers when the shared tree cannot be created. The guest keeps
         * running and its data lives where the framework would have put it,
         * just outside the folder the user can browse.
         */
        private fun guestDirectory(shared: File, fallback: File): File {
            if (shared.isDirectory) {
                return shared
            }
            GuestStorage.ensure(guestPackage)
            if (!shared.isDirectory) {
                shared.mkdirs()
            }
            if (shared.isDirectory) {
                return shared
            }
            fallback.mkdirs()
            return fallback
        }

        /**
         * Set while the guest Application's attachBaseContext runs.
         *
         * A code protector unpacks its dex there and hands the directory to
         * the platform's dex writer, which only accepts a directory owned by
         * this uid. The shared guest tree belongs to the media provider, so
         * the unpack would be refused. For that call the directory answers
         * private storage: the unpacked code lands where the platform takes
         * it, and the guest's own data keeps living in the shared tree. So
         * does the data directory, which a protector uses the same way.
         */
        @Volatile
        var unpacking = false
            set(value) {
                field = value
                guestApplicationInfo.dataDir = dataDir.path
                guestApplicationInfo.deviceProtectedDataDir = dataDir.path
            }

        /**
         * What the archive has outside the shared tree: the code it unpacks,
         * which the platform only takes from a directory this uid owns, and the
         * files whose names the shared tree rejects.
         */
        private val privateDirectory: File by lazy {
            File(baseContext.filesDir, "guest/$guestPackage").apply { mkdirs() }
        }

        /**
         * The guest's own folder on the shared storage, one for each archive:
         * its files, cache and databases are in it, as on a device, and native
         * code finds the same ones under /data/data/<package>.
         */
        override fun getDataDir(): File = if (unpacking) {
            privateDirectory
        } else {
            guestDirectory(GuestStorage.dataDir(guestPackage), privateDirectory)
        }

        /** [name] in the data directory, also while [unpacking]. */
        private fun dataDirectory(name: String): File = guestDirectory(
            File(GuestStorage.dataDir(guestPackage), name),
            File(privateDirectory, name),
        )

        /**
         * Both kinds of storage are the archive's one data directory: a guest
         * never runs before the phone is unlocked. So there is nothing to move
         * between them, either. This context is the credential-protected one, as
         * an application's own context is.
         *
         * The two credential methods are hidden in the SDK, hence no `override`;
         * the platform calls them by their signature.
         */
        private inner class DeviceProtectedContext : ContextWrapper(this@GuestContext) {
            override fun isDeviceProtectedStorage(): Boolean = true

            @Suppress("unused")
            fun isCredentialProtectedStorage(): Boolean = false
        }

        override fun createDeviceProtectedStorageContext(): Context = DeviceProtectedContext()

        @Suppress("unused")
        fun createCredentialProtectedStorageContext(): Context = this

        override fun isDeviceProtectedStorage(): Boolean = false

        @Suppress("unused")
        fun isCredentialProtectedStorage(): Boolean = true

        override fun moveSharedPreferencesFrom(source: Context, name: String): Boolean = true

        override fun moveDatabaseFrom(source: Context, name: String): Boolean = true

        override fun getCodeCacheDir(): File =
            File(privateDirectory, "code_cache").apply { mkdirs() }

        override fun getNoBackupFilesDir(): File = dataDirectory("no_backup")

        /** The private tree attachBaseContext unpacks into; see [unpacking]. */
        val unpackDirectory: File by lazy {
            File(privateDirectory, "files").apply { mkdirs() }
        }

        /**
         * The guest's own folder on the shared storage rather than the
         * container's private one: the guest's Java code runs in this process
         * and touches the host filesystem directly, so a path the native side
         * maps would never be reached from here. Both sides answer the same
         * tree instead -- armbat/android/data/<package>.
         */
        override fun getFilesDir(): File = if (unpacking) {
            unpackDirectory
        } else {
            dataDirectory("files")
        }

        override fun getCacheDir(): File = dataDirectory("cache")

        /**
         * The external files directory is the `files` folder of the guest's own
         * tree, the same one its /sdcard/Android/data/<package> resolves to.
         *
         * It is kept apart from [getFilesDir]: the platform has both named
         * `files`, and applications rely on that difference. Asphalt 8 stores
         * its settings in the internal one and looks through this one for the
         * folder holding its expansion file.
         */
        override fun getExternalFilesDir(type: String?): File {
            val root = guestDirectory(
                GuestStorage.externalFilesDir(guestPackage),
                baseContext.filesDir,
            )
            if (type == null) {
                return root
            }
            val dir = File(root, type)
            return if (dir.isDirectory || dir.mkdirs()) dir else root
        }

        override fun getExternalFilesDirs(type: String?): Array<File?> =
            arrayOf(getExternalFilesDir(type))

        override fun getExternalCacheDir(): File =
            guestDirectory(GuestStorage.externalCacheDir(guestPackage), baseContext.cacheDir)

        override fun getExternalCacheDirs(): Array<File?> = arrayOf(getExternalCacheDir())

        /**
         * Where an application looks for its expansion files. Answered with the
         * shared tree so both a game that asks the framework and one that builds
         * /sdcard/Android/obb/<package> itself (the kernel maps that path) find
         * the files the user put there.
         */
        override fun getObbDir(): File =
            guestDirectory(GuestStorage.obbDir(guestPackage), File(baseContext.filesDir, "obb"))

        // The list has to agree with getObbDir: a Unity player takes the
        // expansion directory from it, and the container's own list sent it to
        // the container's folder.
        override fun getObbDirs(): Array<File?> = arrayOf(getObbDir())

        /**
         * Old games locate their raw data inside the package by seeking in the
         * package file: they take the asset's offset from the real asset manager
         * and read it from getPackageResourcePath(). Answering with the container
         * would point those reads into the container's own APK -- Doodle Jump
         * reads its sound bank that way and turns into white noise without this.
         */
        override fun getPackageResourcePath(): String = guestApkPath

        override fun getPackageCodePath(): String = guestApkPath

        /**
         * Old applications still pass MODE_WORLD_READABLE/MODE_WORLD_WRITEABLE,
         * which the framework has rejected since Android 7. The guest's tree sits
         * on the shared storage, so dropping those bits keeps the files private
         * and lets the application run.
         */
        private fun legacyMode(mode: Int): Int =
            mode and (MODE_WORLD_READABLE or MODE_WORLD_WRITEABLE).inv()

        /**
         * The file APIs that name a file inside the application's private
         * directory.
         *
         * The framework answers them from the container's own directory, while
         * [getFilesDir] answers the guest's tree: an archive that writes a file
         * through the context and then reads it back from the path it asked for
         * would look in two different places. Protectors and updaters do exactly
         * that -- an unpacker copies its library with openFileOutput and hands
         * `getFilesDir()/name` to System.load -- so every name the context
         * resolves lives under [getFilesDir] here.
         */
        override fun openFileOutput(name: String, mode: Int): FileOutputStream {
            val file = getFileStreamPath(name)
            return if (mode and MODE_APPEND != 0) {
                FileOutputStream(file, true)
            } else {
                FileOutputStream(file)
            }
        }

        override fun openFileInput(name: String): FileInputStream =
            FileInputStream(getFileStreamPath(name))

        override fun deleteFile(name: String): Boolean = getFileStreamPath(name).delete()

        /**
         * Names the shared FUSE tree rejects (colons, wildcards, control
         * bytes, leading tildes, trailing dots and spaces) live in the
         * container's private directory. The guest kernel passes this directory
         * through unchanged, so Java and guest native code still resolve the
         * same path.
         */
        private val fallbackFilesDir: File by lazy {
            File(privateDirectory, "files").apply { mkdirs() }
        }

        private fun needsPrivateFileFallback(name: String): Boolean {
            if (name.isEmpty() || name == "." || name == "..") return false
            if (name[0] == '~' || name[name.length - 1] == '.' || name[name.length - 1] == ' ') {
                return true
            }
            return name.any { ch ->
                ch.code < 0x20 || ch.code == 0x7f || ch == '\\' || ch == '/' ||
                    ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
                    ch == '<' || ch == '>' || ch == '|'
            }
        }

        override fun fileList(): Array<String> =
            ((getFilesDir().list() ?: emptyArray()) + (fallbackFilesDir.list() ?: emptyArray()))
                .distinct()
                .toTypedArray()

        override fun getFileStreamPath(name: String): File {
            // What the framework validates, for the same reason: the name is a
            // file in the application's directory, not a path of its own.
            require(!name.contains(File.separatorChar)) {
                "File $name contains a path separator"
            }
            if (needsPrivateFileFallback(name)) {
                return File(fallbackFilesDir, name)
            }
            return File(getFilesDir(), name)
        }

        /**
         * The framework puts getDir under the application's data directory next
         * to files and cache, and an archive may hand that path to its own
         * native code. The guest's data directory is the same tree.
         */
        override fun getDir(name: String, mode: Int): File {
            require(!name.contains(File.separatorChar)) {
                "File $name contains a path separator"
            }
            return dataDirectory("app_$name")
        }

        /** As [fallbackFilesDir], for a database with such a name. */
        private val fallbackDatabasesDir: File by lazy {
            File(privateDirectory, "databases").apply { mkdirs() }
        }

        /**
         * Databases belong to the archive too. In one folder for all, two games
         * that carry different versions of Google Analytics open the same file,
         * and the older one ends with "Can't downgrade database".
         */
        override fun getDatabasePath(name: String): File {
            if (name.startsWith(File.separatorChar)) {
                return super.getDatabasePath(name)
            }
            require(!name.contains(File.separatorChar)) {
                "File $name contains a path separator"
            }
            if (needsPrivateFileFallback(name)) {
                return File(fallbackDatabasesDir, name)
            }
            return File(dataDirectory("databases"), name)
        }

        override fun openOrCreateDatabase(
            name: String,
            mode: Int,
            factory: SQLiteDatabase.CursorFactory?,
        ): SQLiteDatabase = openOrCreateDatabase(name, mode, factory, null)

        override fun openOrCreateDatabase(
            name: String,
            mode: Int,
            factory: SQLiteDatabase.CursorFactory?,
            errorHandler: DatabaseErrorHandler?,
        ): SQLiteDatabase = super.openOrCreateDatabase(
            getDatabasePath(name).path,
            legacyMode(mode),
            factory,
            errorHandler,
        )

        override fun deleteDatabase(name: String): Boolean =
            runCatching { super.deleteDatabase(getDatabasePath(name).path) }.getOrDefault(false)

        override fun databaseList(): Array<String> =
            ((dataDirectory("databases").list() ?: emptyArray()) +
                (fallbackDatabasesDir.list() ?: emptyArray()))
                .distinct()
                .toTypedArray()

        /**
         * Preferences belong to the archive, as they do on a device.
         *
         * [guestPreferenceName] carries the reason the name is prefixed.
         */
        override fun getSharedPreferences(name: String, mode: Int): SharedPreferences =
            super.getSharedPreferences(
                guestPreferenceName(guestPackage, name),
                legacyMode(mode),
            )

        /** A service this phone does not have answers like a missing service on a device. */
        private fun refuseService(call: String, service: Intent) {
            val component = service.component
            val target = component?.let { "${it.packageName}/${it.className}" }
                ?: service.`package`
                ?: service.action
                ?: "service"
            if (!refusedServiceCalls.add("$call $target")) {
                return
            }
            ArmbatLog.i(TAG, "$call refused: $target is not part of this device")
        }

        /** The explicit host intent for a service this phone has, or null. */
        private fun hostServiceIntent(service: Intent): Intent? {
            val microG = microGPackages
            val matched = ArchiveComponents.matched(service)
            val component = matched.component
            if (component != null) {
                if (component.packageName == guestPackage) return null
                if (microG?.ownsPackage(component.packageName) == true) return null
                if (guestPackageManager.isAbsentPackage(component.packageName)) return null
                val installed = runCatching {
                    // Not this.getPackageManager: a signature-killer repack
                    // answers package probes through the guest (GuestPackageManager).
                    baseContext.packageManager.getApplicationInfo(component.packageName, 0)
                }.isSuccess
                return if (installed) resolvedServiceIntent(service, component) else null
            }
            val packageName = matched.`package`
            if (packageName != null) {
                if (packageName == guestPackage) return null
                if (microG?.ownsPackage(packageName) == true) return null
                if (guestPackageManager.isAbsentPackage(packageName)) return null
                val installed = runCatching {
                    baseContext.packageManager.getApplicationInfo(packageName, 0)
                }.isSuccess
                if (!installed) return null
            }
            val info = runCatching {
                // Resolve through the guest view so host and microG services rank together.
                guestPackageManager.resolveService(service, 0)?.serviceInfo
            }.getOrNull() ?: return null
            if (info.packageName == guestPackage) return null
            if (microG?.ownsPackage(info.packageName) == true) return null
            if (guestPackageManager.isAbsentPackage(info.packageName)) return null
            return runCatching {
                resolvedServiceIntent(service, ComponentName(info.packageName, info.name))
            }.getOrNull()
        }

        /**
         * A guest ServiceConnection seen by the host framework through a
         * concrete class of the container.
         *
         * Android 16 QPR added a hidden three-argument onServiceConnected
         * default method whose body delegates to the two-argument one, and
         * the framework now calls that overload for every connection. A
         * concrete class inherits the default body. A connection built with
         * java.lang.reflect.Proxy (Unity's jnibridge) intercepts the
         * three-argument call before the default can run, and its handler has
         * no entry for a signature it was not compiled against, so the main
         * thread dies with NoSuchMethodError. The proxy therefore never
         * reaches the framework; this adapter forwards only the calls the
         * guest interface has always had.
         */
        private class HostServiceConnection(
            private val guest: ServiceConnection,
        ) : ServiceConnection {
            override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
                guest.onServiceConnected(name, service)
            }

            override fun onServiceDisconnected(name: ComponentName?) {
                guest.onServiceDisconnected(name)
            }

            override fun onBindingDied(name: ComponentName?) {
                // Older archives know neither callback, and a proxy whose
                // handler predates them throws; the interface default is a
                // no-op, so a missing method must not be worse than that.
                runCatching { guest.onBindingDied(name) }
                    .onFailure { ArmbatLog.d(TAG, "host binding died callback failed: $it") }
            }

            override fun onNullBinding(name: ComponentName?) {
                runCatching { guest.onNullBinding(name) }
                    .onFailure { ArmbatLog.d(TAG, "host null binding callback failed: $it") }
            }
        }

        override fun bindService(service: Intent, conn: ServiceConnection, flags: Int): Boolean {
            if (guestLicensing.handles(service)) {
                return guestLicensing.bind(conn)
            }
            if (guestServices.handles(service)) {
                return guestServices.bind(service, conn, flags)
            }
            val host = hostServiceIntent(service)
            if (host != null) {
                var created = false
                val adapter = synchronized(hostServiceConnections) {
                    hostServiceConnections[conn] ?: HostServiceConnection(conn).also {
                        hostServiceConnections[conn] = it
                        created = true
                    }
                }
                val bound = runCatching {
                    super.bindService(host, adapter, flags)
                }.getOrDefault(false)
                if (!bound && created) {
                    synchronized(hostServiceConnections) {
                        if (hostServiceConnections[conn] === adapter) {
                            hostServiceConnections.remove(conn)
                        }
                    }
                }
                return bound
            }
            if (microGTargets(service)) {
                if (microGRuntime?.bindService(service, conn, flags) == true) return true
                refuseService("bindService", service)
                return false
            }
            refuseService("bindService", service)
            return false
        }

        override fun unbindService(conn: ServiceConnection) {
            if (guestLicensingHosted?.unbind(conn) == true) {
                return
            }
            if (microGRuntimeDelegate.isInitialized() &&
                microGRuntimeDelegate.value?.unbindService(conn) == true
            ) {
                return
            }
            if (guestServicesHosted?.unbind(conn) == true) {
                return
            }
            val adapter = synchronized(hostServiceConnections) {
                hostServiceConnections.remove(conn)
            }
            if (adapter != null) {
                super.unbindService(adapter)
                return
            }
            super.unbindService(conn)
        }

        override fun startService(service: Intent): ComponentName? {
            if (guestServices.handles(service)) {
                return guestServices.start(service)
            }
            val host = hostServiceIntent(service)
            if (host != null) {
                return runCatching { super.startService(host) }.getOrNull()
            }
            if (microGTargets(service)) {
                val started = microGRuntime?.startService(service)
                if (started != null) return started
                refuseService("startService", service)
                return null
            }
            refuseService("startService", service)
            return null
        }

        /** A newer archive asks for a foreground service by a call of its own. */
        override fun startForegroundService(service: Intent): ComponentName? {
            if (guestServices.handles(service)) {
                return guestServices.start(service)
            }
            val host = hostServiceIntent(service)
            if (host != null) {
                return runCatching { super.startForegroundService(host) }.getOrNull()
            }
            if (microGTargets(service)) {
                val started = microGRuntime?.startService(service)
                if (started != null) return started
                refuseService("startForegroundService", service)
                return null
            }
            refuseService("startForegroundService", service)
            return null
        }

        override fun stopService(service: Intent): Boolean {
            if (guestServices.handles(service)) {
                return guestServices.stop(service)
            }
            val host = hostServiceIntent(service)
            if (host != null) {
                return runCatching { super.stopService(host) }.getOrDefault(false)
            }
            if (microGTargets(service)) {
                if (microGRuntime?.stopService(service) == true) return true
                refuseService("stopService", service)
                return false
            }
            refuseService("stopService", service)
            return false
        }

        /**
         * An archive can also open one of its own screens through a Context a
         * helper only holds; Activity.startActivity goes through the guest
         * Instrumentation, this is the same rule for the other door.
         */
        override fun startActivity(intent: Intent) {
            if (startGuest(intent)) return
            super.startActivity(intent)
        }

        override fun startActivity(intent: Intent, options: android.os.Bundle?) {
            if (startGuest(intent)) return
            super.startActivity(intent, options)
        }

        /**
         * A receiver registered for a non-system broadcast must name EXPORTED or
         * NOT_EXPORTED since Android 14, and that rule is checked against the
         * process's own target SDK - which is the container's, not the archive's.
         * An archive written for an older platform therefore throws
         * SecurityException on a call that was legal when it was built, so the
         * container answers as the platform did then.
         */
        override fun registerReceiver(
            receiver: BroadcastReceiver?,
            filter: IntentFilter?,
            broadcastPermission: String?,
            scheduler: Handler?,
            flags: Int,
        ): Intent? {
            // Without a receiver it only looks up a sticky broadcast, which needs no flag.
            val complete = receiver == null || Build.VERSION.SDK_INT < 33 ||
                (flags and (RECEIVER_EXPORTED or RECEIVER_NOT_EXPORTED)) != 0
            return super.registerReceiver(
                receiver, filter, broadcastPermission, scheduler,
                if (complete) flags else flags or RECEIVER_EXPORTED,
            )
        }

        override fun registerReceiver(receiver: BroadcastReceiver?, filter: IntentFilter?): Intent? =
            registerReceiver(receiver, filter, null, null, 0)

        override fun registerReceiver(
            receiver: BroadcastReceiver?,
            filter: IntentFilter?,
            flags: Int,
        ): Intent? = registerReceiver(receiver, filter, null, null, flags)

        // Google's old push library registers its retry receiver with a permission.
        override fun registerReceiver(
            receiver: BroadcastReceiver?,
            filter: IntentFilter?,
            broadcastPermission: String?,
            scheduler: Handler?,
        ): Intent? = registerReceiver(receiver, filter, broadcastPermission, scheduler, 0)

        override fun getTheme(): Resources.Theme {
            var current = guestTheme
            if (current == null) {
                current = guestResources.newTheme()
                guestTheme = current
            }
            return current
        }
    }

    /**
     * Shows the guest decor at the virtual aspect ratio and maps touches into
     * its coordinate space.
     *
     * The archive's decor is a child of this view tree, laid out in the
     * archive's own pixels and scaled to the rectangle it asked for. One part of
     * that tree does not follow the scale: a SurfaceView is its own layer in the
     * window, placed by its position in window pixels and scaled only by the
     * ratio of its buffer to its view, so the scale of an ancestor view never
     * reaches it. On an 800x480 archive in a 2772x1272 window such a layer shows
     * its buffer 1:1 in the corner while the rest of the guest is 2.65x. The
     * frame therefore places those layers itself through SurfaceControl, which
     * changes neither the archive's resolution nor its view tree.
     *
     * Touches are mapped by hand instead of by the framework: a gesture that
     * starts in the letterbox belongs to no guest window and never reaches the
     * guest, while the rest keeps the pointer ids, pressure, action index and
     * event time a native activity reads.
     */
    private class GuestFrame(
        context: Context,
        private var virtualWidth: Int,
        private var virtualHeight: Int,
        private val guest: Activity,
    ) : FrameLayout(context) {
        private var factor = 1f
        private var shiftX = 0f
        private var shiftY = 0f
        private val layers = SurfaceControl.Transaction()
        // API 31-32 keep setMatrix hidden, while SurfaceView itself places layers with it.
        private val legacyMatrix: java.lang.reflect.Method? by lazy {
            runCatching {
                HiddenApiBypass.getDeclaredMethod(
                    SurfaceControl.Transaction::class.java,
                    "setMatrix",
                    SurfaceControl::class.java,
                    Float::class.javaPrimitiveType,
                    Float::class.javaPrimitiveType,
                    Float::class.javaPrimitiveType,
                    Float::class.javaPrimitiveType,
                )
            }.onFailure {
                ArmbatLog.i(TAG, "guest layer matrix unavailable: $it")
            }.getOrNull()
        }
        private val mainHandler = Handler(Looper.getMainLooper())
        private var observing: ViewTreeObserver? = null
        private var initialLayoutDone = false
        private var overlay: PerfOverlayView? = null
        private var overlayActive = false
        private var overlayWindow: WindowManager? = null
        private var overlayShown = false
        private var overlayAsChild = false

        fun addPerfOverlay(targetRate: Float, parts: Set<PerfOverlay.Part>) {
            if (overlay != null || parts.isEmpty()) {
                return
            }
            val view = PerfOverlayView(context, targetRate, parts)
            overlay = view
            view.visibility = if (overlayActive) View.VISIBLE else View.INVISIBLE
            view.setActive(overlayActive)
            attachOverlayWindow()
        }

        fun setOverlayActive(active: Boolean) {
            overlayActive = active
            overlay?.let { view ->
                view.setActive(active)
                view.visibility = if (active) View.VISIBLE else View.INVISIBLE
            }
        }

        // One subwindow above the host window keeps guest SurfaceViews from covering the panel.
        private fun attachOverlayWindow() {
            val view = overlay ?: return
            if (overlayShown || overlayAsChild || !isAttachedToWindow) {
                return
            }
            val token = windowToken ?: return
            val manager = context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager
                ?: return
            val params = WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_PANEL,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                    WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE or
                    WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL or
                    WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or
                    WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT,
            ).apply {
                this.token = token
                gravity = Gravity.TOP or Gravity.START
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    layoutInDisplayCutoutMode =
                        WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
                }
            }
            try {
                manager.addView(view, params)
                overlayWindow = manager
                overlayShown = true
            } catch (error: RuntimeException) {
                ArmbatLog.w(TAG, "perf overlay window unavailable: $error")
                overlayAsChild = true
                addView(
                    view,
                    LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT),
                )
            }
        }

        private fun detachOverlayWindow() {
            val view = overlay ?: return
            if (!overlayShown) {
                return
            }
            runCatching {
                overlayWindow?.removeViewImmediate(view)
            }.onFailure {
                ArmbatLog.w(TAG, "perf overlay window remove failed: $it")
            }
            overlayWindow = null
            overlayShown = false
        }

        private val preDraw = ViewTreeObserver.OnPreDrawListener {
            // The SurfaceView rewrites its own layer when the position of its
            // node changes, a report that comes from the render thread and may
            // arrive after any of our writes. Repeating the placement before
            // every frame keeps the last word on this side without a race.
            alignLayers()
            true
        }

        // A guest worker may propagate layout or invalidation into the shared
        // host ViewRootImpl; deliver boundary crossings on the host main thread.
        override fun requestLayout() {
            if (Looper.myLooper() == Looper.getMainLooper()) {
                super.requestLayout()
                return
            }
            mainHandler.post { performRequestLayout() }
        }

        override fun onDescendantInvalidated(child: View, target: View) {
            if (Looper.myLooper() == Looper.getMainLooper()) {
                super.onDescendantInvalidated(child, target)
                return
            }
            mainHandler.post { performDescendantInvalidated(child, target) }
        }

        @Deprecated("Deprecated in Java")
        override fun invalidateChildInParent(location: IntArray, dirty: Rect): ViewParent? {
            if (Looper.myLooper() == Looper.getMainLooper()) {
                return super.invalidateChildInParent(location, dirty)
            }
            mainHandler.post { invalidate() }
            return null
        }

        private fun performRequestLayout() {
            super.requestLayout()
        }

        private fun performDescendantInvalidated(child: View, target: View) {
            super.onDescendantInvalidated(child, target)
        }

        fun resize(width: Int, height: Int) {
            virtualWidth = width
            virtualHeight = height
            val child = getChildAt(0) ?: return
            child.layoutParams = LayoutParams(width, height)
            requestLayout()
            fit()
        }

        fun fit() {
            if (width == 0 || height == 0) {
                return
            }
            factor = min(width / virtualWidth.toFloat(), height / virtualHeight.toFloat())
            shiftX = (width - virtualWidth * factor) / 2f
            shiftY = (height - virtualHeight * factor) / 2f
            val child = getChildAt(0) ?: return
            child.pivotX = 0f
            child.pivotY = 0f
            child.scaleX = factor
            child.scaleY = factor
            child.translationX = shiftX
            child.translationY = shiftY
            GuestNatives.imageDownscaled(factor < 1f)
            ArmbatLog.i(TAG, "guest surface ${virtualWidth}x$virtualHeight at ${factor}x, shift $shiftX,$shiftY")
            alignLayers()
        }

        override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
            super.onSizeChanged(w, h, oldw, oldh)
            fit()
        }

        override fun onLayout(changed: Boolean, left: Int, top: Int, right: Int, bottom: Int) {
            super.onLayout(changed, left, top, right, bottom)
            if (initialLayoutDone || width == 0 || height == 0) {
                return
            }
            initialLayoutDone = true
            // A guest that adds a view from its own onSizeChanged does so in the
            // middle of this traversal. The platform records the layout request,
            // then clears the force-layout flags while laying out that child at
            // zero size, so no second pass follows; a real window gets one from
            // the startup focus and insets changes, which an embedded decor never
            // receives. Force a full follow-up pass after the first traversal.
            post {
                val decor = getChildAt(0) ?: return@post
                forceLayoutTree(decor)
                decor.requestLayout()
            }
        }

        private fun forceLayoutTree(view: View) {
            view.forceLayout()
            if (view is ViewGroup) {
                for (index in 0 until view.childCount) {
                    forceLayoutTree(view.getChildAt(index))
                }
            }
        }

        override fun onAttachedToWindow() {
            super.onAttachedToWindow()
            val observer = viewTreeObserver
            observing = observer
            observer.addOnPreDrawListener(preDraw)
            attachOverlayWindow()
        }

        override fun onDetachedFromWindow() {
            observing?.removeOnPreDrawListener(preDraw)
            observing = null
            detachOverlayWindow()
            super.onDetachedFromWindow()
        }

        /**
         * Places every surface layer of the guest where the view itself is drawn.
         *
         * The layer of a SurfaceView is positioned in window pixels and scaled
         * by buffer-to-view ratio only; the scale of this frame is invisible to
         * it. The placement is taken from the view: its window location already
         * includes the shift and the factor of every ancestor, so scaling the
         * layer by that same factor over its own buffer reproduces exactly what
         * the compositor does with the rest of the decor.
         *
         * SurfaceControl's own javadoc calls the layer effectively read-only and
         * warns that the SurfaceView may rewrite this at any time, which is why
         * the call repeats before every frame.
         */
        private fun alignLayers() {
            val surfaces = ArrayList<SurfaceView>(1)
            collectSurfaces(this, surfaces)
            var placed = 0
            for (surface in surfaces) {
                val control = surface.surfaceControl ?: continue
                val frame = surface.holder.surfaceFrame
                if (!control.isValid || frame.width() <= 0 || frame.height() <= 0 ||
                    surface.width <= 0 || surface.height <= 0
                ) {
                    continue
                }
                val location = IntArray(2)
                surface.getLocationInWindow(location)
                // The view's own scale is not applied to its layer by the
                // platform, so only the ancestors count.
                var ancestorX = 1f
                var ancestorY = 1f
                var parent = surface.parent
                while (parent is View) {
                    ancestorX *= parent.scaleX
                    ancestorY *= parent.scaleY
                    parent = parent.parent
                }
                val scaleX = ancestorX * surface.width / frame.width()
                val scaleY = ancestorY * surface.height / frame.height()
                if (Build.VERSION.SDK_INT >= 33) {
                    layers.setPosition(control, location[0].toFloat(), location[1].toFloat())
                    layers.setScale(control, scaleX, scaleY)
                } else {
                    layers.setPosition(control, location[0].toFloat(), location[1].toFloat())
                    val matrix = legacyMatrix ?: continue
                    try {
                        matrix.invoke(layers, control, scaleX, 0f, 0f, scaleY)
                    } catch (error: ReflectiveOperationException) {
                        ArmbatLog.i(TAG, "guest layer matrix failed: $error")
                        continue
                    }
                }
                placed++
            }
            if (placed == 0) {
                return
            }
            try {
                layers.apply()
            } catch (error: RuntimeException) {
                ArmbatLog.i(TAG, "guest layer apply failed: $error")
            }
        }

        private fun collectSurfaces(view: View, into: MutableList<SurfaceView>) {
            if (view is SurfaceView && view !== this) {
                into.add(view)
            }
            if (view is ViewGroup) {
                for (index in 0 until view.childCount) {
                    collectSurfaces(view.getChildAt(index), into)
                }
            }
        }

        private var forwarding = false
        private var touchReported = false
        private val native = isNativeActivity(guest)

        fun setInteractive(active: Boolean) {
            isEnabled = active
            if (!active) {
                forwarding = false
            }
        }

        override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
            // This frame is the guest's window: the one place an event enters
            // the archive, already in the archive's own pixels.
            if (!isEnabled) {
                return false
            }
            if (ev.actionMasked == MotionEvent.ACTION_DOWN) {
                forwarding = false
                val x = (ev.x - shiftX) / factor
                val y = (ev.y - shiftY) / factor
                if (x < 0f || y < 0f || x >= virtualWidth || y >= virtualHeight) {
                    // The letterbox belongs to no window of the guest; a gesture
                    // begun there must not reach it.
                    return false
                }
                if (!touchReported) {
                    // One line per launch: a guest that ignores its touches is
                    // diagnosed from the mapping, not from a screenshot.
                    touchReported = true
                    ArmbatLog.i(TAG, "input: first touch host ${ev.x},${ev.y} guest $x,$y")
                }
            } else if (!forwarding) {
                // Only a gesture this frame started belongs to the activity: a
                // view tree that consumed the down is not offered the rest of it.
                return false
            }
            val scaled = MotionEvent.obtain(ev)
            val matrix = android.graphics.Matrix()
            matrix.setScale(1f / factor, 1f / factor)
            matrix.postTranslate(-shiftX / factor, -shiftY / factor)
            scaled.transform(matrix)
            val handled = try {
                // A window whose activity took the input queue reads touches
                // there and nowhere else; the platform stops dispatching such a
                // queue to the Java view tree, and the activity reaches Java
                // only with the event it dispatches back itself. An activity
                // that took no queue is an ordinary Java window: the event goes
                // to it and it hands the event to its views.
                // Only a native activity's window reads the native queue; a Java
                // activity on top of it gets its own touches, as on a device.
                if (native && GuestNatives.touch(scaled)) {
                    true
                } else {
                    val java = withGuestRawCoordinates(scaled)
                    try {
                        guest.dispatchTouchEvent(java)
                    } finally {
                        java.recycle()
                    }
                }
            } finally {
                scaled.recycle()
            }
            // The activity's own dispatchTouchEvent may report false after it has
            // already fed the engine. The host stops sending a gesture to a view
            // that returned false on the down, so the frame has to keep it: an up
            // that never arrives leaves the guest's button stuck pressed.
            forwarding = ev.actionMasked != MotionEvent.ACTION_UP &&
                ev.actionMasked != MotionEvent.ACTION_CANCEL
            return handled || forwarding
        }

        /**
         * The same event with its raw coordinates in the guest's pixels.
         *
         * MotionEvent.transform() moves the points into the guest's space but
         * deliberately leaves getRawX()/getRawY() in the space of the device's
         * display. An engine of the 2.x era compares that pair with the screen
         * size it read from the display and hit-tests with it -- Doodle Jump
         * reads nothing but the raw pair -- so with the phone's coordinates
         * every touch landed outside the guest's screen. A rebuilt event has
         * no raw offset, which is what a full-screen window sees on a device,
         * and keeps the pointer ids, pressure, flags and history a guest may
         * read.
         */
        private fun withGuestRawCoordinates(ev: MotionEvent): MotionEvent {
            val count = ev.pointerCount
            val properties = Array(count) { MotionEvent.PointerProperties() }
            val current = Array(count) { MotionEvent.PointerCoords() }
            for (index in 0 until count) {
                ev.getPointerProperties(index, properties[index])
                ev.getPointerCoords(index, current[index])
            }
            val event = MotionEvent.obtain(
                ev.downTime, ev.eventTime, ev.action, count, properties, current,
                ev.metaState, ev.buttonState, ev.xPrecision, ev.yPrecision,
                ev.deviceId, ev.edgeFlags, ev.source, ev.flags,
            )
            if (ev.historySize > 0) {
                val history = Array(count) { MotionEvent.PointerCoords() }
                for (position in 0 until ev.historySize) {
                    for (index in 0 until count) {
                        ev.getHistoricalPointerCoords(index, position, history[index])
                    }
                    event.addBatch(ev.getHistoricalEventTime(position), history, ev.metaState)
                }
            }
            return event
        }
    }

    /**
     * One archive activity being hosted, with the window and the frame its
     * decor is placed in.
     *
     * An activity an archive started with startActivityForResult stays alive
     * until it is finished, exactly as a real back stack keeps the caller: the
     * result it waits for arrives from the activity above it.
     */
    private class Hosted(
        val info: ActivityInfo,
        val activity: Activity,
        val window: Window,
        val frame: GuestFrame,
        /** The code the caller asked for this activity's result with. */
        val requestCode: Int,
    ) {
        var started = false
        var resumed = false

        /**
         * The activity's one launch onPostCreate has been delivered.
         *
         * Only a launch runs it, between the first onStart and the first
         * onResume; an activity coming back from the background does not.
         */
        var postCreated = false

        /**
         * The archive was handed this activity's input queue (see settle).
         *
         * On a device the queue belongs to the window and lives as long as it
         * does: an activity that comes back to the front after another one
         * covered it still has its queue and is not told about it again.
         */
        var inputQueueDelivered = false

        /** The window focus the activity and its views were last told about. */
        var windowFocused = false

        /** A focus was due while the window was not on screen yet (see settle). */
        var focusPending = false

        /** The archive called finish(); the result still has to be handed back. */
        var finished = false
        var destroyed = false

        /**
         * The result the archive had set when it called finish().
         *
         * The platform records the result at that moment, so a setResult() from
         * onDestroy never reaches the caller: it only matters here because the
         * activity is destroyed before the result is delivered.
         */
        var resultCode = Activity.RESULT_CANCELED
        var resultData: Intent? = null
    }

    /** One request the archive made about its own activities. */
    private sealed interface Action {
        class Start(
            val className: String,
            val intent: Intent,
            val requestCode: Int,
        ) : Action

        class Finish(val hosted: Hosted) : Action
        class FinishAffinity(val targets: List<Hosted>) : Action
    }

    /**
     * One launch of an archive: everything that outlives a single activity.
     *
     * An archive may hand its startup from a permission screen to its engine's
     * own activity, and a game may open another one of its own later. All of
     * them share the guest userland, the Application object and the virtual
     * display; only the activity, its window and the frame in the host change.
     */
    private class Session(
        val prepared: Prepared,
        val context: GuestContext,
        val application: Application,
        var virtualWidth: Int,
        var virtualHeight: Int,
    ) {
        /** The archive's activities, bottom first; the last one is on screen. */
        val stack = ArrayDeque<Hosted>()
    }

    private var session: Session? = null
    /** Context for the launch before a session owns it; cleared once handed off. */
    private var launchContext: GuestContext? = null
    private var hosted: Hosted? = null
    // Frames stay attached while covered, so their EGL contexts survive.
    private var frameHost: FrameLayout? = null
    private var paused = false

    /**
     * Whether an archive activity has reached the host's window (see [settle]).
     *
     * Before the first one the host still shows its launch splash, so a
     * failure there has nowhere to appear and is passed to the launcher
     * instead of being logged and dropped (see [pump]).
     */
    private var settled = false

    /**
     * Watches the panel turn while the guest runs.
     *
     * The panel's rotation is not part of the window's shape: a flip through 180
     * degrees leaves the aspect alone, so [onConfigurationChanged] is not
     * guaranteed to fire and the sensor samples would stay in the frame of the
     * previous orientation. Registered while the world runs, dropped with it.
     */
    private var displayListener: DisplayManager.DisplayListener? = null

    /**
     * Keeps the archive's own protection flags at their values while it runs
     * (see [holdFlags]); null unless the archive asked for it.
     */
    private var protectionTimer: java.util.Timer? = null

    /**
     * Whether this process has already been claimed by a guest world.
     *
     * The native side keeps exactly one container per process: a second
     * loadArchive returns the first world instead of building a new one. The
     * Java side is bound to that world through JNI ids and one class loader, and
     * ART refuses to map the same library into a second loader. There is no way
     * back, so the process ends with its guest (see [endWorld]).
     */
    private var worldLoaded = false

    /**
     * Whether start applied the archive's own SparseArray bounds check. The
     * switch is process-wide, and in the embedded mode the process is the
     * launcher's, so [destroy] gives the container its own value back.
     */
    private var sparseBoundsApplied = false

    /** Whether windows focus their first view as for the archive's target. */
    private var initialFocusApplied = false

    /** The main thread policy replaced for an archive predating Honeycomb. */
    private var restoredThreadPolicy: StrictMode.ThreadPolicy? = null

    /**
     * The service this launcher started, and the binding that ties the service
     * to it.
     *
     * There is one foreground service per host process (see the manifest), and
     * only the launcher that started it may stop it: the launcher in the other
     * task has no session and must not take the running game's notification
     * away.
     */
    private var serviceClass: Class<out Service>? = null
    private var serviceConnection: ServiceConnection? = null

    /** Whether the foreground service reached startForeground, or could not start. */
    private var serviceForeground = false

    /** Guest start waiting for the service callback before it blocks the main thread. */
    private var pendingStart: (() -> Unit)? = null

    /** A launch whose preparation is still pending; invalidated by destroy and failure. */
    private var launchActive = false
    @Volatile
    private var launchToken = 0


    /**
     * Activity requests the archive made, in the order it made them.
     *
     * startActivity and finish run inside a guest callback, so the activity
     * that asked cannot be replaced in the middle of its own onCreate: the
     * request is queued and [pump] applies it between lifecycle steps. A
     * request that arrives from an event handler is drained from the looper
     * instead, once that handler has unwound.
     */
    private val pending = java.util.concurrent.ConcurrentLinkedQueue<Action>()
    private var pumping = false

    /**
     * Starts queued or currently being applied.
     *
     * The guest calls moveTaskToBack right after startActivity returns, while
     * [pump] may already have taken the start off [pending] and still be
     * preparing the new activity. Counting starts from the moment they are
     * queued until [open] finishes closes that gap.
     */
    private val starts = java.util.concurrent.atomic.AtomicInteger()

    /**
     * A request the archive sent outside the container and expects an answer to.
     *
     * `who` is the fragment the result belongs to, or null for an activity. The
     * code is the guest's own: the host was asked with a code of its own, and
     * the translation happens when the platform answers.
     */
    private class ExternalRequest(
        val activity: Activity?,
        val who: String?,
        val requestCode: Int,
    )

    /**
     * External requests waiting for the host activity's result, keyed by the
     * host's code.
     *
     * Requests and answers both run on the host UI thread, so the map needs no
     * locking. Host codes start below 0x10000: androidx's
     * ActivityResultRegistry hands out its own codes from 0x10000 upwards, and
     * a container request must never be mistaken for one of those.
     */
    private val externalRequests = HashMap<Int, ExternalRequest>()
    private var nextExternalRequestCode = 0x7700

    private fun allocateExternalRequestCode(): Int {
        while (true) {
            val code = nextExternalRequestCode
            nextExternalRequestCode = if (code >= 0xfffe) 0x7700 else code + 1
            if (!externalRequests.containsKey(code)) {
                return code
            }
        }
    }

    /**
     * Called once the archive has no activity left: the guest is done and the
     * host should show its own screen again.
     */
    var onFinished: (() -> Unit)? = null

    /** Called on the UI thread for every step of the boot sequence. */
    var onStage: ((LaunchStage) -> Unit)? = null

    /**
     * The guest's Instrumentation.
     *
     * Activity.startActivityForResult always hands the intent to
     * Instrumentation.execStartActivity. The platform marks that method hidden,
     * so it is absent from the SDK, but it is public and virtual in the runtime:
     * a method of the same name and descriptor below overrides it, and the
     * framework's call lands here instead of in the platform's implementation.
     * An archive is not installed, so the platform has no record of its
     * activities and answers an explicit intent naming one with
     * ActivityNotFoundException; the container hosts the requested activity
     * itself and never asks the platform for it.
     *
     * Anything the archive does not own still leaves the process through the
     * container's own activity, exactly as it did when the guest borrowed the
     * container's Instrumentation.
     */
    private inner class GuestInstrumentation : Instrumentation() {
        @Suppress("UNUSED_PARAMETER")
        fun execStartActivity(
            who: Context,
            contextThread: IBinder?,
            token: IBinder?,
            target: Activity?,
            intent: Intent,
            requestCode: Int,
            options: android.os.Bundle?,
        ): Instrumentation.ActivityResult? =
            leaveContainer(who, target, intent, requestCode, options)

        /**
         * The overload a fragment's request uses.
         *
         * Activity.startActivityForResult(String who, ...) -- the path
         * Fragment.requestPermissions and Fragment.startActivityForResult take
         * -- hands the instrumentation a result target instead of an Activity.
         * A permission request is not a screen: the container already holds the
         * grants the archive asks for, so the result is built here and
         * delivered through the activity's own dispatcher (see
         * [GuestNatives.dispatchActivityResult]), which is what calls the
         * requesting fragment back. Nothing is shown, and the platform is never
         * asked for a permission controller the archive is not installed with.
         */
        @Suppress("UNUSED_PARAMETER")
        fun execStartActivity(
            who: Context,
            contextThread: IBinder?,
            token: IBinder?,
            target: String?,
            intent: Intent,
            requestCode: Int,
            options: android.os.Bundle?,
        ): Instrumentation.ActivityResult? {
            if (intent.action == ACTION_REQUEST_PERMISSIONS) {
                answerPermissionRequest(who, target, intent, requestCode)
                return null
            }
            return leaveContainer(who, target, intent, requestCode, options)
        }

        /**
         * Answers a permission request from the grants this process holds.
         *
         * The archive is not installed, so the platform has no record of it,
         * and the permission controller's activity is not part of the
         * container; the request is answered locally instead. The reply is
         * posted, not delivered here: the platform sends it from ActivityThread
         * after the caller has returned, and a fragment that removes itself in
         * the callback must not do that while its onCreate is still running.
         */
        private fun answerPermissionRequest(
            who: Context,
            target: String?,
            intent: Intent,
            requestCode: Int,
        ) {
            val activity = who as? Activity
            val permissions = intent.getStringArrayExtra(EXTRA_REQUEST_PERMISSIONS_NAMES)
            if (activity == null || target == null || permissions == null) {
                return
            }
            val results = IntArray(permissions.size) { index ->
                if (who.checkSelfPermission(permissions[index]) ==
                    PackageManager.PERMISSION_GRANTED
                ) {
                    PackageManager.PERMISSION_GRANTED
                } else {
                    PackageManager.PERMISSION_DENIED
                }
            }
            val result = Intent()
                .putExtra(EXTRA_REQUEST_PERMISSIONS_NAMES, permissions)
                .putExtra(EXTRA_REQUEST_PERMISSIONS_RESULTS, results)
            android.os.Handler(Looper.getMainLooper()).post {
                val delivered = GuestNatives.dispatchActivityResult(
                    activity,
                    target,
                    requestCode,
                    Activity.RESULT_OK,
                    result,
                )
                if (!delivered) {
                    ArmbatLog.i(TAG, "permission result undeliverable: $target")
                }
            }
        }

        /**
         * Launches what the archive asked for, or lets the platform have it.
         *
         * An archive is not installed, so the platform has no record of its
         * activities and answers an explicit intent naming one with
         * ActivityNotFoundException; the container hosts the requested activity
         * itself. Anything the archive does not own still leaves the process
         * through the container's own activity, as before.
         *
         * A request that expects a result has to leave through
         * startActivityForResult on the host activity: the platform keys the
         * result on the activity that asked, and a guest activity is not one it
         * knows. The guest's target and request code wait in [externalRequests]
         * until the host activity receives the answer (see
         * [onHostActivityResult]).
         */
        private fun leaveContainer(
            who: Context,
            target: Any?,
            intent: Intent,
            requestCode: Int,
            options: android.os.Bundle?,
        ): Instrumentation.ActivityResult? {
            if (startGuestActivity(intent, requestCode)) {
                return null
            }
            ArmbatLog.i(TAG, "guest startActivity leaves the container: $intent")
            val activity = who as? Activity
            if (requestCode < 0 || activity == null) {
                host.startActivity(intent, options)
                return null
            }
            val hostCode = allocateExternalRequestCode()
            externalRequests[hostCode] = ExternalRequest(
                activity = target as? Activity ?: activity,
                who = target as? String,
                requestCode = requestCode,
            )
            try {
                host.startActivityForResult(intent, hostCode, options)
            } catch (error: RuntimeException) {
                // The platform refused the start; no result will ever arrive.
                externalRequests.remove(hostCode)
                throw error
            }
            return null
        }
    }

    private val instrumentation by lazy { GuestInstrumentation() }

    /**
     * Everything a launch needs that does not touch the view hierarchy, done on
     * a worker thread.
     *
     * Booting the guest userland, mapping the archive's ARMv7 libraries and
     * running their JNI_OnLoad take seconds, and the platform kills an activity
     * whose main thread is unavailable for 5. The framework's input dispatcher
     * is what enforces that, so the work has to happen off the main thread.
     */
    private class Prepared(
        val name: String,
        val activityActivity: android.content.pm.ActivityInfo,
        val loader: ClassLoader,
        val resources: Resources,
        val archiveInfo: android.content.pm.ApplicationInfo?,
        val providers: Array<android.content.pm.ProviderInfo>?,
        val processName: String?,
        val targetSdk: Int,
        val builtForXLarge: Boolean,
        val apkPath: String,
        val screenOrientation: Int,
        val packageName: String,
        val virtualWidth: Int,
        val virtualHeight: Int,
        var densityDpi: Int,
        var resolution: GuestScreen.Resolution,
        var widescreen: Boolean,
        val refreshRate: Float,
        val perfOverlay: Boolean,
        val overlayParts: Set<PerfOverlay.Part>,
        // The archive's own 64-bit activity image, when it ships one and no
        // 32-bit image. Such an archive is not a guest at all: this process's
        // core is the architecture it was built for, so the platform maps it
        // and the container only has to start the activity it exports.
        val hostLibrary: String?,
        val libraryDir: String?,
    )

    private fun prepare(apkPath: String, token: Int): Prepared? {
        if (token != launchToken) return null
        val activity = launchableActivity(apkPath)
            ?: throw IllegalStateException(host.getString(R.string.error_no_activity))
        val name = activity.name
        // The archive's package names its data and obb folder on the shared
        // storage. The guest itself answers as the container's package, so this
        // is read from the manifest rather than from the guest's context.
        @Suppress("DEPRECATION")
        val archivePackage = host.packageManager.getPackageArchiveInfo(apkPath, 0)
            ?.packageName.orEmpty()
        GuestStorage.ensure(archivePackage)
        // A rebuilt archive may carry its initial external files inside its own
        // assets; the guest expects them on its first run, before anything it
        // ships starts. The container's tree is where they belong now.
        GuestBundles.restore(apkPath, archivePackage)
        ArmbatLog.i(TAG, "guest package: $archivePackage")
        ArmbatLog.i(TAG, "guest activity: $name theme=0x${archiveTheme(activity).toString(16)}")
        // A closed launch must not rotate the host or build more resources.
        if (token != launchToken) return null
        // The window is rotated while the archive is being prepared, not once
        // it starts: mapping its libraries takes seconds and the platform
        // rotates asynchronously, so asking here means the guest opens on a
        // window that already has the shape its manifest asked for.
        if (activity.screenOrientation != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED) {
            val orientation = activity.screenOrientation
            Handler(Looper.getMainLooper()).post {
                if (token == launchToken) {
                    ArmbatLog.i(TAG, "guest requests orientation $orientation")
                    host.requestedOrientation = orientation
                }
            }
        }

        // The archive's own target SDK, read before its dex is prepared and
        // before anything native happens: both the dex rewrite and the guest's
        // linker need it to keep the behaviour this build was tested against.
        val targetSdk = activity.applicationInfo?.targetSdkVersion ?: 0
        val dexFiles = GuestDex.prepare(
            host,
            apkPath,
            archivePackage,
            GuestStorage.dataDir(archivePackage),
            GuestStorage.obbDir(archivePackage),
            onStage = { value -> stage(value, token) },
            legacyWebView = targetSdk < 18,
            legacySparseArrays = GuestDex.wantsLegacySparseArrays(targetSdk),
        )
        if (token != launchToken) return null
        if (dexFiles.isEmpty()) {
            throw IllegalStateException(host.getString(R.string.error_no_dex))
        }
        val screens = activity.applicationInfo?.flags ?: 0
        val builtForXLarge = screens and ApplicationInfo.FLAG_SUPPORTS_XLARGE_SCREENS != 0 &&
            (targetSdk < Build.VERSION_CODES.GINGERBREAD || screens and SMALLER_SCREENS == 0)
        stage(LaunchStage.NATIVE, token)
        val native = nativeLibraries(apkPath)
        // The directory the archive's libraries really live in on this host:
        // the guest's extracted images, or the 64-bit copies this process runs.
        // It is reported as nativeLibraryDir, because a guest checks for a
        // library with File.exists before loading it.
        val libraryDir = native.directory?.let { directory ->
            if (native.host) directory else File(host.codeCacheDir, "armbat/app-libs").absolutePath
        }
        // A 64-bit archive names its activity's library in the manifest, the
        // way android.app.NativeActivity reads it, and the container's stand-in
        // for that class never loads anything: the file is resolved here.
        val hostLibrary = if (native.host) {
            // The image belongs to the activity that names it, which is not
            // necessarily the one launched first: a store wrapper runs before
            // the native activity and hands over to it.
            val name = activityLibrary(apkPath)
            val library = native.directory?.let { dir ->
                name?.takeIf { it.isNotEmpty() }?.let { File(dir, "lib$it.so") }
            }
            if (library == null || !library.isFile) {
                ArmbatLog.i(TAG, "native: 64-bit archive without a native activity image")
                null
            } else {
                library.absolutePath
            }
        } else {
            null
        }
        val loader = GuestClassLoader(
            dexFiles.joinToString(File.pathSeparator) { it.absolutePath },
            host.codeCacheDir.absolutePath,
            native.directory,
            GuestParentLoader(
                host.classLoader,
                host.applicationInfo.run { listOf(sourceDir) + splitSourceDirs.orEmpty() },
            ),
            apkPath,
            native.host,
        )
        // The screen the guest is going to draw on is fixed here, before its
        // resources exist: an archive layouts its interface from the screen the
        // resources describe, and those have to be the pixels of the surface it
        // renders into, not the panel's. A size or a rate the user picked is
        // read here for the same reason: the guest's resources and its display
        // are built once, so a change made while it runs belongs to the next
        // launch.
        val landscape = wantsLandscape(activity.screenOrientation)
        val resolution = GuestScreen.resolution(host, archivePackage)
        val widescreen = GuestScreen.widescreen(host, archivePackage)
        val (virtualWidth, virtualHeight) =
            virtualSize(resolution, targetSdk, landscape, builtForXLarge, widescreen)
        val densityDpi = virtualDensity(resolution, minOf(virtualWidth, virtualHeight))
        val refreshRate = guestRefreshRate(GuestScreen.refreshRate(host, archivePackage))
        val overlay = overlayConfig()
        val overlayParts = overlay?.parts ?: PerfOverlay.shown(host)
        val perfOverlay = overlayParts.isNotEmpty()
        ArmbatLog.i(
            TAG,
            "perf overlay: enabled=$perfOverlay sections=${overlayParts.size}" +
                " source=${if (overlay != null) "launch" else "prefs"}",
        )
        val screen = ApkResources.Screen(virtualWidth, virtualHeight, densityDpi)
        stage(LaunchStage.RESOURCES, token)
        // A failed attach is fatal: serving the container's own resources would
        // hand the guest the wrong package's assets and hide the real reason
        // behind a screen that never loads.
        val resources = ApkResources.of(host, apkPath, screen)
            ?: error("apk resources not attached: $apkPath")
        val archivePackageInfo = runCatching {
            host.packageManager.getPackageArchiveInfo(
                apkPath,
                PackageManager.GET_META_DATA or PackageManager.GET_PROVIDERS,
            )
        }.getOrNull()
        val archiveInfo = archivePackageInfo?.applicationInfo
        // A component declared in a process of its own -- a provider, usually
        // the service side of the archive's own IPC -- is hosted here, in the
        // container's single process. That process therefore has to answer as
        // the one the manifest declared the component in; the platform already
        // expanded the name to `<package>:<name>`.
        val mainProcess = archiveInfo?.processName ?: archivePackage
        val guestProcess = archivePackageInfo?.providers
            ?.asSequence()
            ?.mapNotNull { it.processName }
            ?.firstOrNull { it != mainProcess }
        if (token != launchToken) return null
        return Prepared(
            name = name,
            activityActivity = activity,
            loader = loader,
            resources = resources,
            archiveInfo = archiveInfo,
            providers = archivePackageInfo?.providers,
            processName = guestProcess,
            targetSdk = targetSdk,
            builtForXLarge = builtForXLarge,
            apkPath = apkPath,
            screenOrientation = activity.screenOrientation,
            packageName = archivePackage,
            virtualWidth = virtualWidth,
            virtualHeight = virtualHeight,
            densityDpi = densityDpi,
            resolution = resolution,
            widescreen = widescreen,
            refreshRate = refreshRate,
            perfOverlay = perfOverlay,
            overlayParts = overlayParts,
            hostLibrary = hostLibrary,
            libraryDir = libraryDir,
        )
    }

    /**
     * Keeps the archive's own state flags at their values, and reports every
     * write it has to undo.
     *
     * A guard reads such a flag long after the moment it expects it set -- this
     * one sleeps three minutes from the process start and then ends the process
     * unless the flag says its engine is running -- and the flag is raised from
     * the guard's native half, which is exactly the half that is not called
     * here. Holding it raised is what a process the guard accepts looks like. The
     * value is written before the archive's own code starts, and the class is
     * initialized then too, so the guard's own default (written by its static
     * initializer) cannot overwrite it later.
     *
     * Runs on its own timer: the guest's main thread is its UI thread and must
     * not be scheduled on.
     */
    private fun holdFlags(prepared: Prepared, holds: List<String>): java.util.Timer? {
        val fields = ArrayList<Triple<java.lang.reflect.Field, Any, String>>()
        for (entry in holds) {
            val typeName = entry.substringBefore('#', "")
            val rest = entry.substringAfter('#', "")
            val fieldName = rest.substringBefore('=', "")
            val text = rest.substringAfter('=', "")
            if (typeName.isEmpty() || fieldName.isEmpty() || text.isEmpty()) {
                ArmbatLog.w(TAG, "protection: unusable flag \"$entry\"")
                continue
            }
            val type = runCatching { Class.forName(typeName, true, prepared.loader) }.getOrNull()
            val field = type
                ?.let { runCatching { it.getDeclaredField(fieldName) }.getOrNull() }
                ?.also { it.isAccessible = true }
            if (field == null) {
                ArmbatLog.w(TAG, "protection: no field $typeName#$fieldName")
                continue
            }
            val value: Any = when (field.type) {
                java.lang.Boolean.TYPE -> text == "true" || text == "1"
                Integer.TYPE -> text.toIntOrNull() ?: 0
                else -> {
                    ArmbatLog.w(TAG, "protection: $typeName#$fieldName has no held type")
                    continue
                }
            }
            runCatching { field.set(null, value) }
            fields.add(Triple(field, value, "$typeName#$fieldName"))
        }
        if (fields.isEmpty()) {
            return null
        }
        val timer = java.util.Timer("armbat-protection", true)
        timer.schedule(object : java.util.TimerTask() {
            private var reported = 0

            override fun run() {
                for ((field, value, name) in fields) {
                    val current = runCatching { field.get(null) }.getOrNull() ?: continue
                    if (current == value) {
                        continue
                    }
                    if (reported < 8) {
                        reported++
                        ArmbatLog.i(TAG, "protection: the archive set $name to $current")
                    }
                    runCatching { field.set(null, value) }
                }
            }
        }, 200L, 500L)
        return timer
    }

    /**
     * Builds the guest's native world and hosts the archive's first activity.
     * Runs on the main thread: everything it creates belongs to the view
     * hierarchy, and the guest's own code has to start on the thread the
     * platform would have started it on (see loadArchive below).
     */
    private fun start(prepared: Prepared) {
        // The archive's own network switch. The guest's sockets are answered by
        // the container, so the choice has to be in place before the kernel is
        // built, not when the first request arrives.
        GuestNatives.network(GuestNetwork.bind(host, prepared.packageName))
        GuestNatives.s3tcTextures(S3TC_EXTENSION in ApkManifest.glTextures(prepared.apkPath))
        // glFrame diagnostics are opt-in and read before the guest world exists.
        GuestNatives.frameDiagnostics(FrameDiagnostics.enabled(host))
        // How the finished frame is treated on its way to the panel. The mode
        // is read here and nowhere else: the guest's context is created later,
        // and the native side takes it before that happens. The path is where
        // the run writes down the GL API it found, for the archive's page.
        GuestNatives.imageEnhance(
            GuestImage.mode(host, prepared.packageName),
            GuestImage.record(host, prepared.packageName),
        )
        GuestBitmaps.targetSdk = prepared.targetSdk
        val recordsFrames = PerfOverlay.Part.Fps in prepared.overlayParts ||
            PerfOverlay.Part.FrameTime in prepared.overlayParts
        GuestNatives.perfOverlay(prepared.perfOverlay && recordsFrames)
        // The process got the container's StrictMode policy, whose
        // NetworkOnMainThreadException did not exist for archives predating HC.
        if (prepared.targetSdk < Build.VERSION_CODES.HONEYCOMB) {
            if (restoredThreadPolicy == null) {
                restoredThreadPolicy = StrictMode.getThreadPolicy()
            }
            StrictMode.setThreadPolicy(StrictMode.ThreadPolicy.LAX)
            ArmbatLog.i(TAG, "guest thread policy relaxed for targetSdk ${prepared.targetSdk}")
        }
        // Since Android 10 an index past the end of a SparseArray throws, but
        // only for an application that targets 10 or later: ActivityThread
        // sets UtilConfig from the targetSdkVersion when it binds the
        // application, and this process was bound as the container. Apply the
        // archive's own target before any of its code runs. Fieldrunners 2
        // (target 26) reads valueAt(pointerId) on an empty array for its first
        // touch and expects null.
        if (prepared.targetSdk > 0) {
            val checked = prepared.targetSdk >= Build.VERSION_CODES.Q
            if (setSparseArrayBounds(checked)) {
                sparseBoundsApplied = true
                ArmbatLog.i(TAG, "guest sparse array bounds checked=$checked")
            }
            // Before Android 9 a new window focused its first focusable view,
            // and still does for an application that targets less. The views
            // read the target of the process, which is the container's. The
            // keyboard dialog of old Unity games (target 14 in Punch Hero)
            // relies on it: showSoftInput is ignored for a view without focus.
            if (prepared.targetSdk < Build.VERSION_CODES.P && setInitialFocus(true)) {
                initialFocusApplied = true
                ArmbatLog.i(TAG, "guest windows focus their first view")
            }
        }
        // Guest code reads /proc/self/cmdline to learn which of its own
        // processes it runs in. A component the archive declares in another
        // process is hosted here, in the container's single one, so that file
        // has to answer with the name the manifest declared: without it a
        // provider that serves only the archive's other process refuses the
        // archive's own main code. Embedded mode shares the launcher's process,
        // whose name is the library's, so only the standalone host renames.
        val guestProcess = prepared.processName
        if (guestProcess != null && host is GuestActivity) {
            if (GuestNatives.setProcessName(guestProcess)) {
                ArmbatLog.i(TAG, "guest process: $guestProcess")
            } else {
                ArmbatLog.w(TAG, "guest process: $guestProcess was not applied")
            }
        }
        stage(LaunchStage.SURFACE)
        val targetSdk = prepared.targetSdk
        // An application that declares an orientation gets the window it asked
        // for. The platform rotates the whole activity for an application
        // installed on the device, and a guest that asked for a landscape screen
        // but was handed a portrait surface draws a rotated picture -- or a
        // letterboxed strip -- however correct its own layout is. The virtual
        // screen takes the same aspect, so the picture fills the window at the
        // resolution the application was written for.
        val landscape = wantsLandscape(prepared.screenOrientation)
        ArmbatLog.i(TAG, "guest orientation ${prepared.screenOrientation} landscape=$landscape")
        if (prepared.screenOrientation != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED) {
            host.requestedOrientation = prepared.screenOrientation
        }
        // The window belongs to a current application, so a 120 Hz phone gives
        // it 120 frames a second, and a guest that steps its world once per
        // frame runs at double speed. Ask the display for the rate the guest is
        // meant to see: the era's sixty unless the user chose another one.
        val panel = host.window.attributes
        panel.preferredRefreshRate = prepared.refreshRate
        host.window.attributes = panel
        val (virtualWidth, virtualHeight) = prepared.virtualWidth to prepared.virtualHeight
        ArmbatLog.i(
            TAG,
            "guest screen ${virtualWidth}x$virtualHeight at ${prepared.densityDpi}dpi " +
                "for targetSdk $targetSdk, ${prepared.resolution} ${prepared.refreshRate}Hz",
        )
        ApkResources.setDefaultDensity(prepared.densityDpi)
        val context = GuestContext(
            host,
            prepared.resources,
            prepared.loader,
            prepared.apkPath,
            prepared.archiveInfo,
            prepared.providers,
            prepared.libraryDir,
            hostToken,
            prepared.packageName,
            startGuest = { startGuestActivity(it, -1) },
        )
        launchContext = context
        // The archive's own libraries are mapped here and not on the thread that
        // read the dex: mapping runs their initializers, and native code that
        // records the thread it was loaded on records the main thread on a
        // device, where that thread is the process itself (tid == pid). A worker
        // is gone by the time the guest asks about "its" thread, and the guest
        // sees a stale id where a device would answer.
        //
        // The data roots are the guest's folders on the shared storage; the
        // runtime answers /data/data/<package> and /sdcard/Android/{data,obb}/
        // <package> from them, and /sdcard in general from the container's own
        // folder, which is the root its Java half sees.
        GuestNatives.loadArchive(
            prepared.apkPath,
            host.codeCacheDir.absolutePath,
            targetSdk,
            GuestStorage.dataDir(prepared.packageName).absolutePath,
            GuestStorage.externalDir(prepared.packageName).absolutePath,
            GuestStorage.obbDir(prepared.packageName).absolutePath,
            prepared.packageName,
            GuestStorage.root().absolutePath,
        )
        // A protector writes its unpacker into the guest's files tree on the
        // shared storage and hands that path to System.load; the platform's
        // linker does not open it from there (see GuestNatives.stageLibrary).
        GuestNatives.libraryStage = File(host.codeCacheDir, "guest-libs").absolutePath
        // An archive that shipped a protection SDK may have asked the container
        // to leave it out of the picture (see Silence). Applied before any of
        // the archive's own code runs, and usually absent.
        Silence.plan(prepared.packageName)?.let { guard ->
            ArmbatLog.i(
                TAG,
                "guest silence: silenced=[" + guard.silenced.replace('\n', ' ') + "]" +
                    " calls=[" + guard.calls.replace('\n', ' ') + "]" +
                    " held=" + guard.holds.joinToString(" "),
            )
            if (guard.silenced.isNotEmpty() || guard.calls.isNotEmpty()) {
                ArmbatLog.i(TAG, GuestNatives.silence(guard.silenced, guard.calls).trim())
            }
            protectionTimer = holdFlags(prepared, guard.holds)
        }
        // From here the process belongs to this guest world; a second launch
        // cannot build another one (see worldLoaded and worldOwner).
        worldLoaded = true
        worldOwner = this
        // The archive's native methods have to be bound before its Java part
        // calls any of them, which starts with onCreate.
        GuestNatives.registerNatives(prepared.loader)
        // An archive whose native half is 64-bit runs on the platform's own
        // linker, not in the guest world. It is handed what the platform's
        // NativeActivity hands at this point -- its library, its AssetManager and
        // the real directories it opens -- so the container's stand-in for the
        // class only has to forward the window and the lifecycle to it.
        prepared.hostLibrary?.let { library ->
            ArmbatLog.i(
                TAG,
                GuestNatives.hostImage(
                    library,
                    prepared.resources.assets,
                    File(GuestStorage.dataDir(prepared.packageName), "files").absolutePath,
                    GuestStorage.externalFilesDir(prepared.packageName).absolutePath,
                    GuestStorage.obbDir(prepared.packageName).absolutePath,
                    android.os.Build.VERSION.SDK_INT,
                ).trim(),
            )
        }
        // The platform creates the archive's Application before its first
        // activity and answers getApplication() with it. An archive keeps
        // process-wide state there (Fruit Ninja's Application caches its own
        // instance, and every helper that needs a ContentResolver reads it), so
        // the container's Application is not a substitute: that state stays
        // null and the guest's first framework call throws.
        //
        // The order is also what lets a protector unpack: StubApplication's
        // attachBaseContext decrypts the real dex and appends it to the loader
        // this context answers getClassLoader() with, so the activity class
        // exists only after the Application has run.
        val application = guestApplication(prepared, context)
        // A protector appends its dex while the Application runs, so the pass
        // above found no classes in it and left every native method of the
        // payload unbound. Now that the dex is there, the table is rebuilt.
        if ((prepared.loader as? GuestClassLoader)?.hasMemoryDex() == true) {
            ArmbatLog.i(TAG, GuestNatives.registerNatives(prepared.loader).trim())
        }
        val guestActivity = prepared.loader.loadClass(prepared.name)
        if (!Activity::class.java.isAssignableFrom(guestActivity)) {
            throw IllegalStateException(
                host.getString(R.string.error_not_activity, prepared.name),
            )
        }
        val session = Session(prepared, context, application, virtualWidth, virtualHeight)
        this.session = session
        launchContext = null
        // The guest's display cannot be rotated, so the runtime is told how the
        // phone actually stands: the host's sensors report in the panel's frame,
        // and the runtime turns them into the guest's screen frame. The listener
        // keeps the value current -- the panel can turn without the window's
        // shape changing.
        pushRotation()
        val displays = host.getSystemService(DisplayManager::class.java)
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) = Unit

            override fun onDisplayRemoved(displayId: Int) = Unit

            override fun onDisplayChanged(displayId: Int) {
                pushRotation()
            }
        }
        displays?.registerDisplayListener(listener, android.os.Handler(host.mainLooper))
        displayListener = listener
        stage(LaunchStage.ACTIVITY)
        request(
            Action.Start(
                prepared.name,
                // The intent names the archive, so an application that reads
                // the component it was started with sees the package its
                // PackageManager knows, not the container's.
                Intent().setClassName(prepared.packageName, prepared.name),
                -1,
            ),
        )
    }

    /**
     * Applies every queued activity request until the archive makes no more.
     *
     * A request runs the lifecycle steps the platform would run and asks after
     * each of them whether the archive has already moved on: an activity that
     * hands over to another one from its own onCreate is never started, and one
     * that finishes itself is never resumed. The queue is applied here, after
     * the guest callback that filled it has returned, never in the middle of
     * that callback.
     */
    private fun pump() {
        if (pumping) {
            return
        }
        pumping = true
        try {
            while (true) {
                val session = session ?: break
                val action = pending.poll() ?: break
                val isStart = action is Action.Start
                try {
                    when (action) {
                        is Action.Start -> open(session, action)
                        is Action.Finish -> close(session, action.hosted)
                        is Action.FinishAffinity -> closeAffinity(session, action.targets)
                    }
                } finally {
                    if (isStart) {
                        starts.decrementAndGet()
                    }
                }
            }
        } catch (error: Throwable) {
            ArmbatLog.e(TAG, "guest activity failed", error)
            // Nothing of the archive is on screen yet, so the host still shows
            // its launch splash and this failure would leave it there forever:
            // launch() would also see start() return normally and report
            // success. Once a first activity was settled the container keeps
            // whatever it has, as before. A request posted from the guest
            // reaches the main looper as an uncaught exception, which is what a
            // device does with a throwing onCreate as well.
            if (!settled) {
                // lifecycle() calls the callback through reflection, so the
                // archive's own exception is the target: it carries the name
                // the user is shown.
                throw (error as? java.lang.reflect.InvocationTargetException)
                    ?.targetException ?: error
            }
        } finally {
            pumping = false
        }
    }

    /**
     * Answers a guest activity's moveTaskToBack call.
     *
     * All guest activities live in one flat stack inside the host's real task,
     * while the platform would have put a singleInstance activity in a task of
     * its own: whatever it starts goes to another task, so moving the caller's
     * task to the back leaves the new activity in front. In this container the
     * host task carries both, and forwarding the call would minimize the game
     * right after it asked for its next activity. A caller that is no longer in
     * front is already behind and is not moving the host either. Only the
     * displayed activity with nothing launched behind it moves the host task.
     */
    fun moveGuestTaskToBack(activity: Activity, nonRoot: Boolean): Boolean {
        val session = session ?: return host.moveTaskToBack(nonRoot)
        val caller = session.stack.firstOrNull { it.activity === activity }
            ?: return host.moveTaskToBack(nonRoot)
        if (hosted?.activity !== activity) {
            return true
        }
        val ownTask = caller.info.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
        if (ownTask && starts.get() > 0) {
            return true
        }
        return host.moveTaskToBack(nonRoot)
    }

    /** Queues a request, and applies it as soon as the caller has unwound. */
    private fun request(action: Action) {
        // Count before publishing the action: pump may take it off the queue
        // before this thread returns from startActivity.
        if (action is Action.Start) {
            starts.incrementAndGet()
        }
        pending.add(action)
        if (pumping) {
            return
        }
        if (Looper.myLooper() == Looper.getMainLooper()) {
            pump()
        } else {
            host.window.decorView.post { pump() }
        }
    }

    /** Builds an activity the archive asked for and drives it to the screen. */
    private fun open(session: Session, start: Action.Start) {
        // An activity the archive declares singleTop/singleTask/singleInstance
        // is not built a second time. On a device the platform routes the start
        // to the instance already in the task and delivers the intent through
        // onNewIntent(). The archive may keep process-wide state in a static
        // (Sonic 4's FoxActivity_Core skips its sensor setup once its static
        // flag is set), so a fresh instance would throw from its first
        // lifecycle callback that reads a field set only by that setup.
        val existing = reusableHosted(session, start)
        if (existing != null) {
            bringToFront(session, existing, start)
            return
        }
        val caller = session.stack.lastOrNull()
        if (caller != null) {
            suspendHosted(caller)
        }
        val created = createHosted(session, start)
        // An activity that starts another one from onCreate() still completes
        // its own launch on the platform: onStart (and its field
        // initialization) runs before the queued activity is brought up. The
        // pending check belongs after onStart, not before it. An activity that
        // already finished in onCreate() is not started, matching the platform.
        if (!created.finished && !created.destroyed) {
            startHosted(created)
        }
        if (pending.isNotEmpty()) {
            return
        }
        if (created.finished || created.destroyed) {
            return
        }
        if (!created.started) {
            startHosted(created)
            if (pending.isNotEmpty()) {
                return
            }
        }
        if (!created.resumed) {
            resumeHosted(created)
        }
        if (pending.isNotEmpty()) {
            return
        }
        settle(created)
    }

    /**
     * The activity of the stack that the archive's manifest says a start has
     * to reuse instead of instantiating anew, if any.
     *
     * singleTop reuses only the activity already on top; singleTask and
     * singleInstance reuse their one instance wherever it sits in the task.
     */
    private fun reusableHosted(session: Session, start: Action.Start): Hosted? {
        val archive = archiveActivity(session.prepared, start.className) ?: return null
        val mode = archive.launchMode
        val singleTask = mode == ActivityInfo.LAUNCH_SINGLE_TASK ||
            mode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
        val singleTop = mode == ActivityInfo.LAUNCH_SINGLE_TOP ||
            start.intent.flags and Intent.FLAG_ACTIVITY_SINGLE_TOP != 0
        val top = session.stack.lastOrNull { !it.finished && !it.destroyed }
        if (!singleTask) {
            return if (singleTop && top != null && top.info.name == start.className) top else null
        }
        return session.stack.lastOrNull {
            !it.finished && !it.destroyed && it.info.name == start.className
        }
    }

    /**
     * Brings an activity already in the task back to the front for a
     * singleTask/singleInstance start: everything above it is finished (as the
     * platform clears the task down to it), its window is shown again and the
     * intent reaches it through onNewIntent() before it is started and resumed.
     */
    private fun bringToFront(session: Session, target: Hosted, start: Action.Start) {
        while (true) {
            val top = session.stack.lastOrNull() ?: break
            if (top === target) {
                break
            }
            session.stack.remove(top)
            destroyHosted(top)
        }
        if (this.hosted !== target) {
            settle(target)
        }
        target.activity.setIntent(start.intent)
        lifecycle(target.activity, "onNewIntent", start.intent)
        ArmbatLog.i(TAG, "lifecycle: onNewIntent returned")
        if (pending.isNotEmpty()) {
            return
        }
        if (!target.started) {
            startHosted(target)
            if (pending.isNotEmpty()) {
                return
            }
        }
        if (!target.resumed) {
            resumeHosted(target)
        }
    }

    /**
     * Ends an activity the archive finished and hands its result to the
     * activity that asked for it, which is then resumed.
     */
    private fun close(session: Session, hosted: Hosted) {
        if (hosted.destroyed) {
            return
        }
        if (session.stack.lastOrNull() !== hosted) {
            // It finished while another activity was on top of it: it is
            // already suspended, and nothing is waiting for its result yet.
            session.stack.remove(hosted)
            destroyHosted(hosted)
            // The activity above it may have been created while this finish was
            // still queued (see open): the archive started the next screen and
            // ended itself from the same onCreate, so the open that built the
            // new one stopped before any of its own lifecycle steps. Nothing
            // else would drive it, and the archive would sit on a created but
            // never shown activity.
            val top = session.stack.lastOrNull() ?: return
            if (top.finished || top.destroyed) {
                return
            }
            if (!top.started) {
                startHosted(top)
                if (pending.isNotEmpty()) {
                    return
                }
            }
            if (!top.resumed) {
                resumeHosted(top)
                if (pending.isNotEmpty()) {
                    return
                }
            }
            if (this.hosted !== top) {
                settle(top)
            }
            return
        }
        session.stack.removeLast()
        destroyHosted(hosted)
        val caller = session.stack.lastOrNull()
        if (caller == null) {
            guestFinished()
            return
        }
        // The caller is coming back from a stopped state, so its onStart runs
        // before it receives the result. An archive may initialize state there
        // that onActivityResult() and onDestroy() rely on; delivering the result
        // to a created-only activity left those fields uninitialized.
        if (!caller.started && !caller.finished && !caller.destroyed) {
            startHosted(caller)
        }
        deliverResult(caller, hosted)
        // The result callback may have finished the caller itself. The platform
        // does not bring an activity back to the foreground after onActivityResult
        // when it asked to finish there; the queued finish below ends it instead.
        if (caller.finished || caller.destroyed) {
            return
        }
        // The caller's view tree comes back on screen before its lifecycle
        // resumes. A view is detached while another activity covers it, and
        // GLSurfaceView stops its render thread on detach and builds a new one
        // when the view is attached again. Resuming first made the archive post
        // work to the thread that was already gone: RE4 queues its
        // native_onResume from onResume, the call landed on the dead thread, and
        // the engine never left the paused state it entered when the video
        // player took the screen.
        if (this.hosted !== caller) {
            settle(caller)
        }
        if (!caller.started) {
            startHosted(caller)
            if (pending.isNotEmpty()) {
                return
            }
        }
        if (!caller.resumed) {
            resumeHosted(caller)
        }
    }

    /**
     * Ends the activities a guest finishAffinity() request named.
     *
     * The caller and every guest activity below it end; activities started
     * above the caller stay in the stack and are driven back to the screen.
     * Targets are ended from the top down, matching the lifecycle order of a
     * task being cleared.
     */
    private fun closeAffinity(session: Session, targets: List<Hosted>) {
        val ending = targets.toSet()
        val removing = session.stack.filter { it in ending }
        session.stack.removeAll(ending)
        for (entry in removing.asReversed()) {
            destroyHosted(entry)
        }
        val top = session.stack.lastOrNull()
        if (top == null) {
            guestFinished()
            return
        }
        if (top.finished || top.destroyed) {
            return
        }
        if (!top.started) {
            startHosted(top)
            if (pending.isNotEmpty()) {
                return
            }
        }
        if (!top.resumed) {
            resumeHosted(top)
            if (pending.isNotEmpty()) {
                return
            }
        }
        if (this.hosted !== top) {
            settle(top)
        }
    }

    /**
     * The archive finished every activity it had: its session is over, and the
     * host is told so it can show its own screen again.
     */
    private fun guestFinished() {
        ArmbatLog.i(TAG, "guest finished: the archive has no activity left")
        destroy()
        onFinished?.invoke()
    }

    /**
     * The framework's ActivityInfo for an activity of the archive.
     *
     * The archive is not installed, so its manifest entry is read out of the
     * package file: an activity that asked for a theme of its own, or for
     * orientation and configuration changes, has to be given them exactly as a
     * device would.
     */
    private fun archiveActivity(prepared: Prepared, className: String): ActivityInfo? {
        @Suppress("DEPRECATION")
        val archive = host.packageManager.getPackageArchiveInfo(
            prepared.apkPath,
            PackageManager.GET_ACTIVITIES or PackageManager.GET_META_DATA,
        ) ?: return null
        return archive.activities?.firstOrNull { it.name == className }
    }

    /**
     * The theme an activity of the archive runs with.
     *
     * The manifest can declare the theme on <application> instead of on the
     * activity, and the platform then answers ActivityInfo.getThemeResource
     * with the application's. An archive that declares it only there was being
     * started with the platform's default theme instead: a Holo title/action
     * bar the game never accounts for, taking 48dp off a full-screen surface
     * and shifting the picture down.
     */
    private fun archiveTheme(archive: ActivityInfo): Int =
        if (archive.theme != 0) archive.theme else archive.applicationInfo?.theme ?: 0

    /**
     * The ActivityInfo the guest sees. attach() publishes it, and Activity
     * reads the parent activity, theme and orientation from it.
     *
     * The identity fields are the archive's, like getPackageName() and the
     * component: an activity that reports the container's package here while
     * its context answers the archive's name sends every PackageManager round
     * trip -- AppCompat resolves the parent activity that way -- to a package
     * the container's manifest does not declare.
     */
    private fun hostedInfo(archive: ActivityInfo): ActivityInfo {
        val info = ActivityInfo()
        info.packageName = archive.packageName
        info.name = archive.name
        info.applicationInfo = archive.applicationInfo ?: host.applicationInfo
        info.theme = archiveTheme(archive)
        // NativeActivity takes the library it has to start from the activity's
        // own meta-data, so the archive's entry has to survive.
        info.metaData = archive.metaData
        info.screenOrientation = archive.screenOrientation
        info.configChanges = archive.configChanges
        info.launchMode = archive.launchMode
        return info
    }

    /**
     * Instantiates one archive activity and gives it everything attach() would
     * normally provide. onCreate is already run; the caller drives the rest.
     */
    private fun createHosted(session: Session, request: Action.Start): Hosted {
        val prepared = session.prepared
        val archive = archiveActivity(prepared, request.className)
            ?: throw IllegalStateException(
                host.getString(R.string.error_activity_not_declared, request.className),
            )
        val type = prepared.loader.loadClass(request.className)
        val activity = type.getDeclaredConstructor().newInstance() as Activity
        val context = session.context
        val theme = archiveTheme(archive)
        // PhoneWindow takes its theme from the context as well as from the
        // Activity, so the archive's theme has to land here: otherwise the
        // decor grows a title/action bar that the guest does not know about.
        if (theme != 0) {
            context.theme.applyStyle(theme, true)
        }
        // The guest's window is the archive's whole screen. A title or action
        // bar the platform adds on its own takes that strip off the surface, so
        // the picture starts below it and the archive's layout and hit-testing
        // are off by its height. The platform's own NoTitleBar style is applied
        // last, after the archive's theme, so no theme of an archive can put the
        // bar back.
        context.theme.applyStyle(android.R.style.Theme_NoTitleBar, true)
        attachBaseContext(activity, context)
        attachFragments(activity)
        field(activity, "mResources", prepared.resources)
        field(activity, "mApplication", session.application)
        // Activity.runOnUiThread compares against mUiThread, which attach() sets
        // and the non-SDK policy denies this application's classes (max-target-o).
        // Without it every runOnUiThread only posts: work an archive queues from
        // onCreate is still pending when onResume runs, and Jetpack Joyride's
        // Facebook client dereferences the singleton its posted runnable has not
        // created yet. The field is written from native code instead.
        if (!GuestNatives.setActivityUiThread(activity, Looper.getMainLooper().thread)) {
            ArmbatLog.w(TAG, "guest ui thread not set")
        }
        optional(activity, "mMainThread", activityThread())
        // The guest activity is a child of the container's activity, which is
        // how an embedded activity is declared to the platform: the questions
        // it asks about the task it lives in (isTaskRoot, the task id, the
        // orientation) are answered for the task the container runs in, and
        // finish() comes back to the host instead of ending the container.
        optional(activity, "mToken", hostToken)
        // Written from native: the non-SDK policy denies this application's
        // classes the reflection for it (see GuestNatives.setActivityParent).
        if (!GuestNatives.setActivityParent(activity, host)) {
            ArmbatLog.w(TAG, "guest parent not set")
        }
        optional(activity, "mInstrumentation", instrumentation)

        optional(activity, "mActivityInfo", hostedInfo(archive))
        // attach() publishes the application info too, and Activity.getTheme()
        // reads the archive's target SDK from it to choose the platform default
        // theme. Without it the theme starts empty and the first View the
        // archive inflates fails on an android:* attribute.
        optional(activity, "mApplicationInfo", archive.applicationInfo ?: host.applicationInfo)
        // The activity names the archive's package, not the container's: the
        // guest context answers getPackageName() with the archive's name, and
        // framework code that turns the component back into a PackageManager
        // query -- AppCompat asks NavUtils for the parent activity -- has to
        // land in GuestPackageManager, where only the archive's name is known.
        // With the container's name the query misses the archive's manifest and
        // surfaces as IllegalArgumentException from AppCompatDelegate onCreate.
        optional(
            activity, "mComponent",
            ComponentName(prepared.packageName, request.className),
        )

        // The guest's own window: its decor is what gets transplanted into the
        // host, but the window still behaves normally for the guest's
        // setContentView, findViewById and theme calls. Layout-in-screen keeps
        // the decor from insetting itself for system bars, which would shift
        // the picture away from the coordinates the guest hit-tests.
        //
        // The platform builds the window against the activity, not against the
        // activity's base context: the activity is the ContextThemeWrapper that
        // owns the theme, and the window's inflater and every view it creates
        // read the theme from there.
        val window = newWindow(activity)
        // The platform builds the decor layout from the window style, and the
        // style is read from the theme: asking for the feature as well is what
        // keeps the decor from installing an action bar even when the archive's
        // theme declares one. It has to happen before any content is added.
        window.requestFeature(Window.FEATURE_NO_TITLE)
        // A guest dialog is a window of its own: Dialog captures the activity's
        // manager in its constructor and adds its decor through it. As in
        // Activity.attach, the base manager comes from the activity's context
        // and Window.setWindowManager turns it into a local manager whose
        // parent is this activity's guest window, which carries the host's
        // token. The activity keeps that local manager, so a dialog is added
        // against the container's activity instead of with a null token and
        // with the guest's display metrics.
        val baseManager = context.getSystemService(android.content.Context.WINDOW_SERVICE)
            as? WindowManager
            ?: host.windowManager
        window.setWindowManager(baseManager, hostToken, host.packageName)
        field(activity, "mWindowManager", window.windowManager)
        field(activity, "mWindow", window)
        window.callback = activity
        val attributes = window.attributes
        attributes.flags = attributes.flags or
            WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or
            WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
        window.attributes = attributes

        // The archive's theme is what removes the title bar and the action
        // bar; without it the guest gets the platform default and its content
        // is laid out below a strip that the guest does not account for.
        if (theme != 0) {
            activity.setTheme(theme)
        }
        activity.setIntent(request.intent)

        // The activity joins the stack before onCreate runs. An archive may
        // finish an activity from inside its own onCreate -- Marmalade's
        // permission screen starts the loader and then ends itself -- and
        // finish() arrives here as finishFromChild on the host. An activity the
        // session does not know yet is mistaken for a foreign child, and the
        // host ends instead: the window goes away while the guest keeps running
        // behind it. Registered first, the same finish() becomes the ordinary
        // "finish while creating" the queue already supports.
        val frame = GuestFrame(host, session.virtualWidth, session.virtualHeight, activity)
        val hosted = Hosted(hostedInfo(archive), activity, window, frame, request.requestCode)
        session.stack.addLast(hosted)
        try {
            lifecycle(activity, "onCreate", null)
        } catch (error: Throwable) {
            session.stack.remove(hosted)
            throw error
        }
        ArmbatLog.i(TAG, "lifecycle: onCreate returned")
        // The window's decor exists only once onCreate has set its content, so
        // it is transplanted into the frame after the callback, not before it.
        frame.addView(
            window.decorView,
            FrameLayout.LayoutParams(session.virtualWidth, session.virtualHeight),
        )
        frame.addPerfOverlay(prepared.refreshRate, prepared.overlayParts)
        return hosted
    }

    private fun startHosted(hosted: Hosted) {
        lifecycle(hosted.activity, "onStart")
        hosted.started = true
        ArmbatLog.i(TAG, "lifecycle: onStart returned")
        // ActivityThread calls onPostCreate right after the launch's first
        // onStart and before onResume; an archive may build its views there
        // (Asphalt 8 creates its VideoView in onPostCreate and seeks it in
        // onResume). A restart after onStop does not call it again.
        if (!hosted.postCreated) {
            hosted.postCreated = true
            lifecycle(hosted.activity, "onPostCreate", null)
        }
    }

    private fun resumeHosted(hosted: Hosted) {
        lifecycle(hosted.activity, "onResume")
        hosted.resumed = true
        ArmbatLog.i(TAG, "lifecycle: onResume returned")
        // The guest activity is a child of the host, so its orientation request
        // reaches the host; repeat it after resume so the window keeps it.
        if (hosted.info.screenOrientation != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED) {
            runCatching {
                host.requestedOrientation = hosted.activity.requestedOrientation
            }.onFailure { ArmbatLog.w(TAG, "guest orientation: $it") }
        }
        // The platform reports the focus of the window to the activity right
        // after the resume, and an archive may drive its whole engine from
        // there: Unity's player only wakes up in onWindowFocusChanged. The
        // guest's decor never sees the host's focus, so the call is made here.
        windowFocus(hosted, true)
    }

    // A hosted view tree is not a device window, and a SurfaceView that renders
    // but never presents leaves no other trace: the container log records no
    // swap (the archive's Java half owns EGL) and SurfaceFlinger only reports an
    // empty layer. One dump a few seconds after the activity is shown prints the
    // surfaces the archive installed and where its render threads stand, which
    // is what separates a presentation break from a loading stall.
    private fun logGuestSurfaces(hosted: Hosted) {
        val decor = hosted.activity.window.decorView
        val surfaces = ArrayList<SurfaceView>()
        fun walk(view: View) {
            if (view is SurfaceView) surfaces.add(view)
            if (view is ViewGroup) {
                for (index in 0 until view.childCount) walk(view.getChildAt(index))
            }
        }
        walk(decor)
        ArmbatLog.i(TAG, "guest views: ${surfaces.size} surface views under ${decor.javaClass.name}")
        if (surfaces.isEmpty()) return
        for (surface in surfaces) {
            val holder = surface.holder
            val state = "valid=${holder.surface.isValid} frame=${holder.surfaceFrame}"
            ArmbatLog.i(
                TAG,
                "guest surface view ${surface.javaClass.name} ${surface.width}x${surface.height} " +
                    "shown=${surface.isShown} $state",
            )
        }
        for ((thread, stack) in Thread.getAllStackTraces()) {
            if (!thread.name.startsWith("GLThread")) continue
            ArmbatLog.i(TAG, "guest thread ${thread.name} state=${thread.state}")
            for (element in stack.take(24)) ArmbatLog.i(TAG, "  at $element")
        }
    }

    /** Puts the activity's decor into the host and makes it the visible one. */
    private fun settle(hosted: Hosted) {
        val frame = hosted.frame
        // The guest decor is not a window of its own, so the host's system bar
        // insets must not reach it: they would shift its content down inside
        // the virtual area while the guest still hit-tests from 0.
        frame.setOnApplyWindowInsetsListener { _, _ -> android.view.WindowInsets.CONSUMED }
        stage(LaunchStage.READY)
        // Covered frames stay attached to one content view: detaching a
        // GLSurfaceView destroys its EGL context and the archive's GL objects.
        val root = frameHost ?: FrameLayout(host).also { container ->
            frameHost = container
            host.setContentView(
                container,
                ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT,
                ),
            )
        }
        if (frame.parent !== root) {
            (frame.parent as? ViewGroup)?.removeView(frame)
            root.addView(
                frame,
                FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT,
                ),
            )
        }
        frame.bringToFront()
        frame.setInteractive(true)
        frame.importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_AUTO
        // The guest's window is on screen now; from here the platform may focus
        // the host and drive keys and touch into the archive (see launch).
        host.window.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)
        // The archive is visible from here, so a later failure keeps what the
        // session already has instead of taking the splash down with it.
        settled = true
        // The queue a native activity reads its touches from. It belongs to the
        // window, and the container hands it over with every window the archive
        // names to it (see windowCreated); this call is for an archive that
        // installs its own surface and never names one, so the queue has to
        // reach that archive without a window of ours.
        //
        // Only a NativeActivity has a native input queue. A plain Java activity
        // the archive opens over it -- Toca Boca's intro video player is one --
        // never reaches onInputQueueCreated on a device; delivering it there
        // made Unity's input thread detach its queue, and the re-delivery when
        // the native activity came back left the queue on a looper the game
        // thread no longer polls, so no touch ever reached the game again.
        if (!hosted.inputQueueDelivered && isNativeActivity(hosted.activity)) {
            hosted.inputQueueDelivered = true
            GuestNatives.inputQueue()
        }
        androidx.core.view.WindowCompat.setDecorFitsSystemWindows(host.window, false)
        val bars = androidx.core.view.WindowCompat.getInsetsController(host.window, frame)
        bars.hide(androidx.core.view.WindowInsetsCompat.Type.systemBars())
        bars.systemBarsBehavior =
            androidx.core.view.WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        this.hosted = hosted
        frame.setOverlayActive(!paused)
        ArmbatLog.i(TAG, "guest activity shown: ${hosted.info.name}")
        frame.postDelayed({ if (this.hosted === hosted) logGuestSurfaces(hosted) }, 15_000)
        if (hosted.focusPending) {
            // The window is on screen now, so the focus that was withheld can
            // be reported (see windowFocus). It is posted rather than delivered
            // here because the platform reports the focus of a window after its
            // first traversal, not in the middle of adding it.
            frame.post {
                if (hosted.focusPending && hosted.resumed && this.hosted === hosted) {
                    windowFocus(hosted, true)
                }
            }
        }
    }

    /**
     * Takes an activity off the screen without ending it.
     *
     * Another activity of the archive is above it now, so it goes through the
     * two steps the platform runs for a covered activity, and keeps everything
     * it built: the frame, the views and its state stay for the moment it is
     * resumed again.
     */
    private fun suspendHosted(hosted: Hosted) {
        if (hosted.resumed) {
            windowFocus(hosted, false)
            lifecycle(hosted.activity, "onPause")
            hosted.resumed = false
        }
        if (hosted.started) {
            lifecycle(hosted.activity, "onStop")
            hosted.started = false
        }
        if (this.hosted === hosted) {
            this.hosted = null
        }
        hosted.frame.setInteractive(false)
        hosted.frame.setOverlayActive(false)
        hosted.frame.importantForAccessibility =
            View.IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS
    }

    /**
     * Ends an activity for good.
     *
     * The archive's finish() arrives here through the host (see createHosted)
     * instead of through the activity service, so the container ends the
     * activity itself, in the order the platform would.
     */
    private fun destroyHosted(hosted: Hosted) {
        if (hosted.destroyed) {
            return
        }
        hosted.destroyed = true
        if (this.hosted === hosted) {
            this.hosted = null
        }
        runCatching {
            if (hosted.resumed) {
                windowFocus(hosted, false)
                ArmbatLog.i(TAG, "destroy: pause ${hosted.info.name}")
                lifecycle(hosted.activity, "onPause")
                hosted.resumed = false
                ArmbatLog.i(TAG, "destroy: paused ${hosted.info.name}")
            }
            if (hosted.started) {
                lifecycle(hosted.activity, "onStop")
                hosted.started = false
            }
            lifecycle(hosted.activity, "onDestroy")
            ArmbatLog.i(TAG, "destroy: destroyed ${hosted.info.name}")
        }.onFailure { ArmbatLog.w(TAG, "guest activity ${hosted.info.name}: $it") }
        (hosted.frame.parent as? ViewGroup)?.removeView(hosted.frame)
    }

    /**
     * An archive activity called finish().
     *
     * The guest activity is a child of the host activity (see createHosted), so
     * the platform hands that request here instead of ending the container's own
     * activity. It is queued: a finish() from onCreate must not run inside the
     * callback that made it.
     *
     * Returns false when the activity is not one of the archive's, so the host
     * can let the platform handle its own children.
     */
    fun finishGuestActivity(activity: Activity): Boolean {
        val hosted = session?.stack?.firstOrNull { it.activity === activity }
        if (hosted == null) {
            // A finish from one of the archive's own activities belongs to the
            // archive even when that activity is already gone — the archive calls
            // finish() from its own onDestroy, right after the container destroyed
            // it. Answering false hands the child to the platform, and the
            // platform finishes this activity, which ends the whole session.
            val prepared = session?.prepared
            val own = prepared?.let { (it.loader as? GuestClassLoader)?.owns(activity.javaClass) }
                ?: (prepared != null && activity.javaClass.classLoader === prepared.loader)
            if (own) {
                ArmbatLog.i(TAG, "guest finish: ${activity.javaClass.name} already gone")
                return true
            }
            return false
        }
        if (hosted.finished) {
            return true
        }
        hosted.finished = true
        // Activity.isFinishing reads this field, and the platform would have set
        // it: an archive that checks it after finish() has to see the truth.
        // Written from native, since the non-SDK policy denies this
        // application's classes the reflection for it.
        if (!GuestNatives.setActivityFinished(hosted.activity)) {
            ArmbatLog.w(TAG, "guest finished not set")
        }
        hosted.resultCode = resultCode(hosted.activity)
        hosted.resultData = resultData(hosted.activity)
        request(Action.Finish(hosted))
        return true
    }

    /**
     * An archive activity called finishAffinity().
     *
     * The guest activity is a child of the host activity, where the framework
     * refuses finishAffinity(). All guest activities share the host's task, so
     * the call ends the caller and every guest activity below it while keeping
     * any activity already started above it. The targets are marked finished
     * at call time, as finish() does, and the lifecycle steps are queued for
     * after the calling callback returns.
     *
     * Returns false when the activity is not one of the archive's, so the
     * helper can let the framework handle it.
     */
    fun finishGuestAffinity(activity: Activity): Boolean {
        val session = session ?: return true
        val stack = session.stack
        val index = stack.indexOfFirst { it.activity === activity }
        if (index < 0) {
            val prepared = session.prepared
            val own = (prepared.loader as? GuestClassLoader)?.owns(activity.javaClass)
                ?: (activity.javaClass.classLoader === prepared.loader)
            if (own) {
                ArmbatLog.i(
                    TAG,
                    "guest finishAffinity: ${activity.javaClass.name} already gone",
                )
                return true
            }
            return false
        }
        val targets = ArrayList<Hosted>(index + 1)
        for (position in 0..index) {
            val target = stack[position]
            if (!target.finished) {
                target.finished = true
                if (!GuestNatives.setActivityFinished(target.activity)) {
                    ArmbatLog.w(TAG, "guest finished not set")
                }
                target.resultCode = resultCode(target.activity)
                target.resultData = resultData(target.activity)
            }
            targets.add(target)
        }
        request(Action.FinishAffinity(targets))
        return true
    }

    /**
     * Hosts an intent that names one of the archive's own activities.
     *
     * The archive is not installed, so the platform has no record of its
     * activities and an explicit intent naming one comes back as
     * ActivityNotFoundException. The class itself is already loaded from the
     * archive's dex in this process, so the activity is built here instead.
     *
     * Returns false for anything the guest does not own, including a class its
     * class loader did not define: that intent has to leave the container.
     */
    fun startGuestActivity(intent: Intent, requestCode: Int): Boolean {
        val session = session ?: return false
        val component = intent.component ?: implicitGuestActivity(session, intent) ?: return false
        val className = resolveGuestActivity(session, component.className) ?: return false
        ArmbatLog.i(TAG, "guest activity requested: $className")
        // The copy carries the resolved class and the archive's package: the
        // intent is handed to the guest through setIntent, so both halves have
        // to describe the package GuestPackageManager answers for.
        val forwarded = Intent(intent)
        forwarded.component = ComponentName(session.prepared.packageName, className)
        request(Action.Start(className, forwarded, requestCode))
        return true
    }

    /**
     * Hands an external result to the guest that asked for it.
     *
     * The platform answers the host activity, because that is the activity it
     * saw make the request (see [GuestInstrumentation.leaveContainer]). This
     * maps the host's code back to the guest's target and request code and
     * delivers the result the way the platform would have: through the
     * activity's own onActivityResult, or through its fragment dispatcher when
     * the guest asked from a fragment.
     *
     * Returns false for a code that belongs to neither the container nor a
     * running guest, so the host activity can leave it to the platform (and to
     * androidx).
     */
    fun onHostActivityResult(requestCode: Int, resultCode: Int, data: Intent?): Boolean {
        val request = externalRequests.remove(requestCode)
        if (request == null) {
            // A request that left through the platform's own instrumentation
            // rather than this launcher's still comes back to the host: the
            // guest activity carries the host token, so the platform keys the
            // result on this activity record and keeps the guest's own code.
            // The resumed guest is the one that asked.
            val current = hosted
            if (requestCode >= 0 && current != null) {
                deliverActivityResult(current.activity, requestCode, resultCode, data)
                return true
            }
            return false
        }
        val activity = request.activity ?: return true
        if (request.who != null) {
            val delivered = GuestNatives.dispatchActivityResult(
                activity,
                request.who,
                request.requestCode,
                resultCode,
                data,
            )
            if (!delivered) {
                ArmbatLog.w(TAG, "activity result undeliverable: ${request.who}")
            }
            return true
        }
        deliverActivityResult(activity, request.requestCode, resultCode, data)
        return true
    }

    /** Invokes an activity's onActivityResult as the platform does. */
    private fun deliverActivityResult(
        activity: Activity,
        requestCode: Int,
        resultCode: Int,
        data: Intent?,
    ) {
        runCatching {
            val method = Activity::class.java.getDeclaredMethod(
                "onActivityResult",
                Integer.TYPE,
                Integer.TYPE,
                Intent::class.java,
            )
            method.isAccessible = true
            method.invoke(activity, requestCode, resultCode, data)
        }.onFailure {
            // The wrapper alone says InvocationTargetException and nothing
            // about which guest call failed; the cause is the guest's own.
            val cause = it.cause ?: it
            ArmbatLog.w(TAG, "guest activity result: $cause")
            ArmbatLog.w(
                TAG,
                "guest activity result stack: " + android.util.Log.getStackTraceString(cause),
            )
        }
    }

    /**
     * The archive's activity that an intent without a component starts, or
     * null when it starts none of them.
     *
     * The platform does not know the archive. The guest's package manager
     * resolves the intent against both, as a start does on a device
     * (MATCH_DEFAULT_ONLY), and an alias starts its target. Punch Hero opens its
     * game screen with a gamevil:// link that names no package.
     */
    private fun implicitGuestActivity(session: Session, intent: Intent): ComponentName? {
        val archive = session.prepared.packageName
        val info = session.context.packageManager
            .resolveActivity(intent, android.content.pm.PackageManager.MATCH_DEFAULT_ONLY)
            ?.activityInfo
            ?.takeIf { it.packageName == archive } ?: return null
        return ComponentName(archive, info.targetActivity ?: info.name)
    }

    /**
     * The class an intent names when that intent belongs to the archive.
     *
     * A guest normally names the archive's own package, but the container's
     * name still reaches an intent built from a path or an identity the
     * platform reported, so a class name in the container's namespace is
     * resolved to the archive's part after it as well.
     */
    private fun resolveGuestActivity(session: Session, name: String): String? {
        val archive = session.prepared.packageName
        val container = host.packageName
        val candidates = buildList {
            add(name)
            if (name.startsWith("$container.")) {
                add(archive + name.removePrefix(container))
            }
            if (name.startsWith(".")) {
                add(archive + name)
            }
        }
        for (candidate in candidates) {
            val type = runCatching {
                Class.forName(candidate, false, session.prepared.loader)
            }.getOrNull() ?: continue
            val loader = session.prepared.loader
            val own = (loader as? GuestClassLoader)?.owns(type)
                ?: (type.classLoader === loader)
            if (own && Activity::class.java.isAssignableFrom(type)) {
                return candidate
            }
        }
        return null
    }

    /**
     * Hands the result of a finished activity to the one that asked for it,
     * which is the step ActivityThread takes before it resumes the caller.
     */
    private fun deliverResult(caller: Hosted, finished: Hosted) {
        val requestCode = finished.requestCode
        if (requestCode < 0) {
            return
        }
        // The activity is destroyed by the time the result is delivered, so the
        // result recorded when it called finish() is the one to hand back.
        ArmbatLog.i(
            TAG,
            "guest activity result: ${finished.activity.javaClass.name} " +
                "request=$requestCode result=${finished.resultCode}",
        )
        deliverActivityResult(caller.activity, requestCode, finished.resultCode, finished.resultData)
    }

    /**
     * The result an archive set before finishing, as the platform reads it.
     *
     * Read from native: the non-SDK policy denies this application's classes
     * the reflection (see GuestNatives.activityResultCode).
     */
    private fun resultCode(activity: Activity): Int = GuestNatives.activityResultCode(activity)

    private fun resultData(activity: Activity): Intent? = GuestNatives.activityResultData(activity)

    /**
     * The token of the platform activity the guest is drawn in.
     *
     * The guest activity is a child of that activity, so this is the token the
     * platform knows: it is what makes isTaskRoot() answer about the task the
     * container lives in instead of about a record that does not exist.
     *
     * Resolved from native for the same reason as [resultCode].
     */
    private val hostToken: IBinder? by lazy { GuestNatives.activityToken(host) }

    /**
     * Starts an archive. Reading the archive's dex happens on a worker thread
     * (a cold run rewrites it for seconds); the guest's native world, its
     * window and its lifecycle are then created on the main thread.
     * The callback reports null on success.
     */
    fun launch(apkPath: String, onResult: (String?) -> Unit) {
        // One world per process: the JIT, the guest heap and the archive's
        // libraries are mapped once, and a second prepare would rebind native
        // methods the running world already uses. Two hosts can exist in one
        // process -- the library and a standalone guest activity (see
        // GuestActivity) -- so the claim is process-wide, not per activity.
        val owner = worldOwner
        if ((owner != null && owner !== this) || launchActive || session != null) {
            ArmbatLog.w(TAG, "launch refused: a guest world is already running")
            onResult(host.getString(R.string.error_app_running))
            return
        }
        worldOwner = this
        launchActive = true
        val token = ++launchToken
        // The host window must not take focus before the guest's first activity
        // is on screen. A guest onCreate can block the main thread for longer
        // than the input dispatcher's five seconds (Shrek's splash sleeps in
        // onCreate); a focus event queued for the visible splash window then
        // ends the process with an input ANR. settle() clears the flag once the
        // guest's frame is actually shown, matching the point where a device
        // resumes the activity and its window becomes focusable.
        host.window.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)
        stage(LaunchStage.PREPARE, token)
        // The service has to reach startForeground before the main thread blocks
        // in guest code, or Android 12 kills the app on its 20 second timeout.
        serviceForeground = false
        pendingStart = null
        val service = if (host is GuestActivity) {
            GuestServiceGuest::class.java
        } else {
            GuestService::class.java
        }
        val started = try {
            GuestService.start(host, host.javaClass, service) {
                if (token != launchToken) {
                    return@start
                }
                serviceForeground = true
                val pending = pendingStart
                pendingStart = null
                if (pending != null) {
                    // Leave onStartCommand before guest code blocks the main thread.
                    Handler(Looper.getMainLooper()).post(pending)
                }
            }
        } catch (error: Throwable) {
            launchActive = false
            launchToken++
            releaseWorld()
            resetHostWindow()
            ArmbatLog.e(TAG, "guest launch failed", error)
            val reason = error.message ?: host.getString(R.string.error_no_message)
            onResult("${error.javaClass.simpleName}: $reason")
            return
        }
        if (started) {
            serviceClass = service
            connectService(service)
        } else {
            serviceForeground = true
        }
        Thread({
            var prepared: Prepared? = null
            var failure: String? = null
            try {
                prepared = prepare(apkPath, token)
            } catch (error: Throwable) {
                ArmbatLog.e(TAG, "guest launch failed", error)
                failure = "${error.javaClass.simpleName}: ${error.message ?: host.getString(R.string.error_no_message)}"
            }
            val ready = prepared
            if (token != launchToken) {
                return@Thread
            }
            host.runOnUiThread {
                if (token != launchToken) {
                    return@runOnUiThread
                }
                // The activity may have gone away while the guest booted; putting
                // its view back at that point would resurrect a destroyed window.
                if (host.isDestroyed || host.isFinishing) {
                    cancelLaunch()
                    return@runOnUiThread
                }
                if (ready == null) {
                    // Nothing was built, so the claim goes away with the failure.
                    cancelLaunch()
                    onResult(failure)
                    return@runOnUiThread
                }
                val begin = {
                    if (token == launchToken) {
                        if (host.isDestroyed || host.isFinishing) {
                            cancelLaunch()
                        } else {
                            val error = try {
                                start(ready)
                                null
                            } catch (error: Throwable) {
                                restoreThreadPolicy()
                                ArmbatLog.e(TAG, "guest launch failed", error)
                                stopGuestService()
                                resetHostWindow()
                                launchFailureMessage(error)
                            }
                            launchActive = false
                            onResult(error)
                        }
                    }
                }
                if (serviceForeground) {
                    begin()
                } else {
                    pendingStart = begin
                }
            }
        }, "armbat-launch").start()
    }

    /** Drops a launch that has not built a session, including a pending service start. */
    private fun cancelLaunch() {
        launchToken++
        launchActive = false
        stopGuestService()
        releaseWorld()
        resetHostWindow()
    }

    /** Restores the host window after a launch that did not reach a session. */
    private fun resetHostWindow() {
        if (host.isDestroyed || host.isFinishing) return
        host.window.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)
        runCatching { host.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED }
    }

    /** Shows a microG hint when the launch error is a missing Google package query. */
    private fun launchFailureMessage(error: Throwable): String {
        val reason = error.message ?: host.getString(R.string.error_no_message)
        val detail = "${error.javaClass.simpleName}: $reason"
        val context = launchContext ?: session?.context
        launchContext = null
        if (context == null || !context.missingGooglePackageMentioned(detail)) {
            return detail
        }
        val microG = MicroGComponents.installed(host)
        val message = when {
            microG == null -> R.string.error_microg_install
            !MicroGComponents.isEnabled(host) -> R.string.error_microg_enable
            else -> return detail
        }
        return host.getString(message)
    }

    private fun stage(value: LaunchStage, token: Int = launchToken) {
        if (token != launchToken) return
        ArmbatLog.i(TAG, "launch stage: $value")
        host.runOnUiThread {
            if (token == launchToken && !host.isDestroyed && !host.isFinishing) {
                onStage?.invoke(value)
            }
        }
    }

    /**
     * The platform paused the window the archive draws into.
     *
     * A pause stops the archive's engine -- Unity stops its player loop from
     * the focus change and from onPause, and from then on it neither renders
     * nor runs the code that answers the network -- so this is the exact point
     * at which a "the game hung" report either started or did not. The guest's
     * own onPause is arbitrary application code and may throw or take seconds,
     * and the previous silent `runCatching` left nothing in the log either
     * way; the outcome is recorded now because the rest of the session depends
     * on it.
     */
    fun pause() {
        paused = true
        val hosted = hosted ?: return
        hosted.frame.setOverlayActive(false)
        hosted.resumed = false
        val start = android.os.SystemClock.uptimeMillis()
        try {
            windowFocus(hosted, false)
            lifecycle(hosted.activity, "onPause")
            ArmbatLog.i(TAG, "paused: ${hosted.info.name} in ${since(start)} ms")
        } catch (error: Throwable) {
            ArmbatLog.w(TAG, "paused: ${hosted.info.name} failed in ${since(start)} ms: $error")
        }
    }

    /** Whether an archive is loaded or starting in this process. */
    fun isRunning(): Boolean = session != null || launchActive

    /**
     * The platform's back action, delivered where the archive actually reads it.
     *
     * A native activity never sees a key in Java: the platform's NativeActivity
     * takes its window's input queue, and every key reaches the archive's own
     * loop as an AINPUT_EVENT_TYPE_KEY event. That is where Minecraft answers
     * back -- its Java dispatchKeyEvent deliberately lets the key up go
     * unanswered and its onBackPressed is empty, so the pause screen is opened
     * natively from AKEYCODE_BACK. The queue is the same one touches go
     * through, so back is queued there first.
     *
     * An archive that never took the queue is an ordinary Java window, and the
     * key goes through its own key handling instead: a game answering in
     * dispatchKeyEvent or onKeyDown gets it, and the default chain ends the
     * archive's activity -- the archive leaving the screen, not the container
     * closing under it.
     *
     * Both halves of the press go to the same side: a game that acts on the key
     * up never sees it otherwise.
     *
     * Returns false when no archive is on screen, so the container keeps its
     * own back behaviour.
     */
    fun pressBack(): Boolean {
        val hosted = hosted ?: return false
        val time = android.os.SystemClock.uptimeMillis()
        val down = backKey(time, KeyEvent.ACTION_DOWN)
        val up = backKey(time, KeyEvent.ACTION_UP)
        if (isNativeActivity(hosted.activity) && GuestNatives.key(down)) {
            GuestNatives.key(up)
            ArmbatLog.i(TAG, "back: ${hosted.info.name} queued")
            return true
        }
        val handled = runCatching {
            val downHandled = hosted.activity.dispatchKeyEvent(down)
            val upHandled = hosted.activity.dispatchKeyEvent(up)
            downHandled || upHandled
        }.onFailure { ArmbatLog.w(TAG, "back: ${hosted.info.name}: $it") }.getOrDefault(false)
        ArmbatLog.i(TAG, "back: ${hosted.info.name} handled=$handled")
        return true
    }

    /**
     * One half of a back press, shaped the way a device reports its own back
     * key: a keyboard source and the virtual device, no characters, no repeat.
     * An archive that inspects the event sees what it would see on a phone.
     */
    private fun backKey(time: Long, action: Int): KeyEvent = KeyEvent(
        time,
        time,
        action,
        KeyEvent.KEYCODE_BACK,
        0,
        0,
        KeyCharacterMap.VIRTUAL_KEYBOARD,
        0,
        0,
        InputDevice.SOURCE_KEYBOARD,
    )

    /**
     * The window the archive draws into is in front of the user again.
     *
     * The focus is what wakes an engine up -- Unity's player restarts from
     * the focus event, not from onResume -- and the guest's onResume is again
     * arbitrary application code. So the focus is delivered even when that
     * call throws: otherwise one failing callback leaves a paused engine that
     * keeps the last frame on screen for the rest of the session, with input,
     * network and rendering all silent and nothing in the log to say why.
     */
    fun resume() {
        paused = false
        val hosted = hosted ?: return
        hosted.frame.setOverlayActive(true)
        val start = android.os.SystemClock.uptimeMillis()
        var failure: Throwable? = null
        try {
            lifecycle(hosted.activity, "onResume")
        } catch (error: Throwable) {
            failure = error
        }
        windowFocus(hosted, true)
        hosted.resumed = true
        if (failure == null) {
            ArmbatLog.i(TAG, "resumed: ${hosted.info.name} in ${since(start)} ms")
        } else {
            ArmbatLog.w(TAG, "resumed: ${hosted.info.name} onResume failed in ${since(start)} ms: $failure")
        }
    }

    /**
     * The window the guest draws into changed its shape.
     *
     * An archive that does not pin an orientation follows the phone -- osu!droid
     * asks for landscape from the onCreate of its menu activity -- and the
     * platform turns this activity with it. The guest's canvas was built for the
     * old shape, so the picture would be a small rectangle in the middle of the
     * window: the canvas is swapped for the new one and the archive is told
     * about the change, as it is told on the device.
     */
    fun onConfigurationChanged(config: Configuration) {
        val session = session ?: return
        // The platform has just put the phone's density back.
        ApkResources.setDefaultDensity(session.prepared.densityDpi)
        // Before the shape check: a flip through 180 degrees leaves the window's
        // aspect alone while the panel the sensors report in has turned.
        pushRotation()
        val landscape = config.orientation == Configuration.ORIENTATION_LANDSCAPE
        if (landscape == session.virtualWidth > session.virtualHeight) {
            return
        }
        // Queued: the platform is still walking its own configuration change,
        // and the activities below are torn down and built again.
        val copy = Configuration(config)
        host.window.decorView.post { rotate(copy) }
    }

    private fun rotate(config: Configuration) {
        val session = session ?: return
        val landscape = config.orientation == Configuration.ORIENTATION_LANDSCAPE
        if (landscape == session.virtualWidth > session.virtualHeight) {
            return
        }
        val resolution = session.prepared.resolution
        val (width, height) = virtualSize(
            resolution,
            session.prepared.targetSdk,
            landscape,
            session.prepared.builtForXLarge,
            session.prepared.widescreen,
        )
        ArmbatLog.i(TAG, "guest screen rotated: ${width}x$height")
        val densityDpi = virtualDensity(resolution, minOf(width, height))
        session.prepared.densityDpi = densityDpi
        val updated = ApkResources.reconfigure(
            session.prepared.resources,
            ApkResources.Screen(width, height, densityDpi),
            host.resources.displayMetrics,
            session.prepared.resources.configuration,
        ) ?: Configuration(session.prepared.resources.configuration)
        session.virtualWidth = width
        session.virtualHeight = height
        // A renderer usually reads the surface once and follows it afterwards,
        // and an activity is told about the new configuration the way the
        // platform tells one that declares it handles the change: the window
        // hands it to the decor, and the view tree lays itself out again on the
        // canvas it now has. Tearing the activities down instead would rebuild
        // an engine in the middle of a session, which is the platform's answer
        // only for an activity that never asked to be kept.
        for (entry in session.stack) {
            entry.frame.resize(width, height)
            runCatching { entry.activity.onConfigurationChanged(updated) }
                .onFailure { ArmbatLog.w(TAG, "guest configuration ${entry.info.name}: $it") }
        }
    }

    fun destroy() {
        launchToken++
        launchActive = false
        runCatching {
            host.window.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)
        }
        displayListener?.let { listener ->
            runCatching {
                val displays = host.getSystemService(DisplayManager::class.java)
                displays?.unregisterDisplayListener(listener)
            }
        }
        displayListener = null
        // No guest, no requests: an activity an archive asks for while its
        // session is being torn down would otherwise be built on a released
        // display.
        pending.clear()
        session?.stack?.let { stack ->
            while (stack.isNotEmpty()) {
                destroyHosted(stack.removeLast())
            }
        }
        hosted = null
        // A hosted guest service belongs to the guest world: its threads and its
        // callbacks must not outlive the session that started it.
        runCatching { session?.context?.destroyGuestServices() }
        GuestActivityThread.unbind()
        this.session = null
        launchContext = null
        // The library is a list, and a list belongs to whatever way the user
        // holds the phone; the archive's orientation only applies while it runs.
        runCatching { host.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED }
        ApkResources.setDefaultDensity(host.resources.displayMetrics.densityDpi)
        // No guest, no guest frame rate: the window goes back to the panel's.
        runCatching {
            val panel = host.window.attributes
            panel.preferredRefreshRate = 0f
            host.window.attributes = panel
        }
        stopGuestService()
        // The bounds check is process-wide: a process that outlives the session
        // goes back to the value ActivityThread set from the container's target.
        if (sparseBoundsApplied) {
            sparseBoundsApplied = false
            val checked = host.applicationInfo.targetSdkVersion >= Build.VERSION_CODES.Q
            if (setSparseArrayBounds(checked)) {
                ArmbatLog.i(TAG, "container sparse array bounds restored checked=$checked")
            }
        }
        if (initialFocusApplied) {
            initialFocusApplied = false
            setInitialFocus(host.applicationInfo.targetSdkVersion < Build.VERSION_CODES.P)
        }
        restoreThreadPolicy()
        // A session that never built a world leaves the process usable.
        releaseWorld()
        endWorld()
    }

    private fun restoreThreadPolicy() {
        restoredThreadPolicy?.let { policy ->
            restoredThreadPolicy = null
            StrictMode.setThreadPolicy(policy)
            ArmbatLog.i(TAG, "container thread policy restored")
        }
    }

    /** Sets the switch View and ViewRootImpl take from the target; false if it could not. */
    private fun setInitialFocus(assigned: Boolean): Boolean =
        runCatching {
            for (name in arrayOf("android.view.ViewRootImpl", "android.view.View")) {
                val field = Class.forName(name).getDeclaredField("sAlwaysAssignFocus")
                field.isAccessible = true
                field.setBoolean(null, assigned)
            }
            val zero = Class.forName("android.view.View").getDeclaredField("sCanFocusZeroSized")
            zero.isAccessible = true
            zero.setBoolean(null, assigned)
        }.onFailure { ArmbatLog.w(TAG, "guest initial focus: $it") }.isSuccess

    /** Sets UtilConfig's switch as ActivityThread does at bind; false if it could not. */
    private fun setSparseArrayBounds(checked: Boolean): Boolean =
        runCatching {
            HiddenApiBypass.getDeclaredMethod(
                Class.forName("android.util.UtilConfig"),
                "setThrowExceptionForUpperArrayOutOfBounds",
                java.lang.Boolean.TYPE,
            ).invoke(null, checked)
        }.onFailure { ArmbatLog.w(TAG, "guest sparse array bounds: $it") }.isSuccess

    /**
     * Gives up the process-wide claim when nothing was built.
     *
     * A world that got as far as mapping the archive's libraries cannot be
     * handed back -- the native container has one world per process -- so the
     * claim stays until the process ends (see endWorld).
     */
    private fun releaseWorld() {
        if (!worldLoaded && worldOwner === this) {
            worldOwner = null
        }
    }

    /** Stops and unbinds the foreground service started for this launch. */
    private fun stopGuestService() {
        pendingStart = null
        serviceForeground = false
        val service = serviceClass ?: return
        serviceClass = null
        val connection = serviceConnection
        serviceConnection = null
        if (connection != null) {
            runCatching { host.unbindService(connection) }
                .onFailure { ArmbatLog.w(TAG, "guest service not unbound: ${it.message}") }
        }
        GuestService.stop(host, service)
    }

    /**
     * Binds this launcher to the guest service so the service ends with it.
     *
     * In the embedded mode the service runs in this same process -- the world
     * is here -- but a plain started service outlives the process that dies
     * without an orderly stop, which is exactly what a guest world does when it
     * exits. A binding disappears when its client does, and the service stops
     * itself on the last unbind (see [GuestService.onUnbind]), so a notification
     * cannot outlive the world it describes.
     */
    private fun connectService(service: Class<out Service>) {
        if (serviceConnection != null) {
            return
        }
        val connection = object : ServiceConnection {
            override fun onServiceConnected(name: ComponentName?, binder: IBinder?) = Unit
            override fun onServiceDisconnected(name: ComponentName?) = Unit
        }
        val bound = runCatching {
            host.bindService(
                Intent(host, service),
                connection,
                Context.BIND_AUTO_CREATE,
            )
        }.getOrDefault(false)
        if (!bound) {
            ArmbatLog.w(TAG, "guest service not bound")
            return
        }
        serviceConnection = connection
    }

    /**
     * Ends the process together with the guest world it hosted.
     *
     * A guest leaves its JIT, its guest heap and its ARMv7 libraries mapped in
     * this process, ART will not map a library into a second class loader
     * ("already opened by ClassLoader ..., can't open in ClassLoader ..."), and
     * the native container has one world per process by construction. Keeping
     * the process alive would hand the next launch a dead world and a class
     * loader that cannot load a single library, which is exactly what happened
     * after the task was swiped away and the same archive was opened again. The
     * next launch therefore starts from a fresh process.
     *
     * In the standalone mode this is the guest's own process (see
     * GuestActivity): the launcher's process and the library in it are not
     * touched, and the guest's task simply goes away.
     */
    private fun endWorld() {
        if (!worldLoaded) {
            return
        }
        ArmbatLog.i(TAG, "guest world ends with the process")
        protectionTimer?.cancel()
        ArmbatLog.flush()
        android.os.Process.killProcess(android.os.Process.myPid())
    }

    /**
     * Activity's lifecycle methods are protected, and performCreate/performStart
     * do bookkeeping that assumes a real attach(). Calling the overrides directly
     * is enough for an old application and keeps the host's own lifecycle intact.
     */
    private fun lifecycle(activity: Activity, name: String, argument: Any? = null) {
        // The platform's perform* methods prepare the activity's fragments
        // before the callback runs: performRestart and performStart clear the
        // saved-state flag so transactions may commit again, performStart and
        // performResume run what was committed meanwhile, and
        // performPause/performStop/performDestroy move them down.
        when (name) {
            "onRestart" -> fragments(activity) { it.noteStateNotSaved() }
            "onStart" -> fragments(activity) {
                it.noteStateNotSaved()
                it.execPendingActions()
            }
            "onResume" -> fragments(activity) { it.execPendingActions() }
            "onPause" -> fragments(activity) { it.dispatchPause() }
            "onStop" -> fragments(activity) { it.dispatchStop() }
            "onDestroy" -> fragments(activity) { it.dispatchDestroy() }
        }
        val method = when (name) {
            "onCreate", "onPostCreate" ->
                Activity::class.java.getDeclaredMethod(name, android.os.Bundle::class.java)
            "onNewIntent" -> Activity::class.java.getDeclaredMethod(name, Intent::class.java)
            else -> Activity::class.java.getDeclaredMethod(name)
        }
        method.isAccessible = true
        if (method.parameterCount > 0) {
            method.invoke(activity, argument)
        } else {
            method.invoke(activity)
        }
        // ...and performCreate/performStart/performResume move them up after it.
        when (name) {
            "onCreate" -> fragments(activity) { it.dispatchActivityCreated() }
            "onStart" -> fragments(activity) { it.dispatchStart() }
            "onResume" -> fragments(activity) {
                it.dispatchResume()
                it.execPendingActions()
            }
        }
    }

    /**
     * The activity's own android.app fragments, as the platform's perform*
     * methods drive them.
     *
     * The container calls the lifecycle callbacks themselves, not the
     * platform's perform* wrappers, and those wrappers are what move the
     * activity's FragmentController through its states: Activity.onStart and
     * onResume never do. A framework fragment added after onCreate therefore
     * stayed CREATED for good, and a DialogFragment shows its dialog from its
     * own onStart -- Toca Boca's permission explanation never appeared, and
     * the archive sat on a black screen waiting for an answer to it. The
     * support library's fragments are not affected: FragmentActivity drives
     * its own controller from the callbacks this container does call.
     */
    @Suppress("DEPRECATION")
    private fun fragments(activity: Activity, action: (android.app.FragmentController) -> Unit) {
        val controller = runCatching {
            val field = Activity::class.java.getDeclaredField("mFragments")
            field.isAccessible = true
            field.get(activity) as? android.app.FragmentController
        }.getOrNull()
        if (controller == null) {
            if (!fragmentsUnavailableReported) {
                fragmentsUnavailableReported = true
                ArmbatLog.w(TAG, "fragments: the activity's controller is out of reach")
            }
            return
        }
        runCatching { action(controller) }.onFailure {
            ArmbatLog.w(TAG, "fragments: ${activity.javaClass.name}: $it")
        }
    }

    private var fragmentsUnavailableReported = false

    private fun since(start: Long): Long = android.os.SystemClock.uptimeMillis() - start

    /**
     * The focus of the window, as the platform reports it to the activity.
     *
     * The guest's window is the host's window, and the guest's decor is only a
     * view inside it, so nothing would ever call this on the archive. An archive
     * may depend on it completely: Unity's activity forwards it to its player,
     * which is where the engine is told to resume rendering. Only the changes
     * are reported, as the platform reports them: the guest is never told it
     * lost a focus it never had.
     */
    private fun windowFocus(hosted: Hosted, hasFocus: Boolean) {
        if (!hasFocus) {
            hosted.focusPending = false
            if (!hosted.windowFocused) {
                return
            }
            dispatchWindowFocus(hosted, false)
            return
        }
        if (hosted.windowFocused) {
            return
        }
        // The platform reports the focus of a window that is on screen, and the
        // guest's decor may not be there yet: an archive that starts another
        // activity from its own onCreate is resumed and then covered by the
        // container before settle() ever puts its frame into the host, and the
        // platform never shows that window at all. Handing its views a focus
        // gain and a focus loss in that state arms engines that resume from the
        // second event: N.O.V.A. 3's renderer then calls GameResume() on its
        // first frame, before the engine has built its subsystems, and faults
        // on the null VoiceChat singleton. The focus waits for settle().
        if (!dispatchWindowFocus(hosted, true)) {
            hosted.focusPending = true
            ArmbatLog.i(TAG, "window focus: ${hosted.info.name} waits for its window")
        }
    }

    /**
     * Tells the guest's activity and the decor's children about the focus.
     *
     * The archive's views need the same event. On a device the window's root
     * calls dispatchWindowFocusChanged on the decor: the decor's own handler
     * forwards it to the activity first, and then every view in the tree gets
     * its onWindowFocusChanged. Here the host's window already has the focus
     * when the guest decor is transplanted into it, so the views never heard of
     * it. Gameloft's copy of GLSurfaceView only lets its renderer call the
     * engine's step() after its own onWindowFocusChanged(true): N.O.V.A. 3
     * (GAND 1.0.8e) ran a frame loop that never drew, and the screen stayed
     * black until the host lost the focus and got it back. The decor's
     * children are dispatched to, in the platform's order after the activity,
     * and not the decor itself, which would call the activity a second time.
     *
     * A gain is refused while the decor is not attached to a window, because
     * the platform never delivers one in that state; a loss always goes out.
     * Returns false when the gain was refused.
     */
    private fun dispatchWindowFocus(hosted: Hosted, hasFocus: Boolean): Boolean {
        val decor = hosted.window.peekDecorView() as? ViewGroup
        if (hasFocus && (decor == null || !decor.isAttachedToWindow)) {
            return false
        }
        try {
            val method = Activity::class.java.getDeclaredMethod(
                "onWindowFocusChanged",
                java.lang.Boolean.TYPE,
            )
            method.isAccessible = true
            method.invoke(hosted.activity, hasFocus)
            ArmbatLog.i(TAG, "window focus: $hasFocus delivered")
        } catch (error: Throwable) {
            ArmbatLog.i(TAG, "window focus: $hasFocus failed: ${error.cause ?: error}")
        }
        hosted.windowFocused = hasFocus
        if (decor == null) {
            return true
        }
        for (index in 0 until decor.childCount) {
            val view = decor.getChildAt(index)
            try {
                view.dispatchWindowFocusChanged(hasFocus)
            } catch (error: Throwable) {
                ArmbatLog.i(TAG, "window focus: $hasFocus to ${view.javaClass.name} failed: $error")
            }
        }
        return true
    }

    /**
     * The screen the application was written for, or the one the user picked.
     *
     * Games of the Android 2.x/4.x era were laid out for a 480x800 "normal"
     * phone or a 720p panel, and draw their interface in display pixels; later
     * ones expect a modern 1080p screen. Before API 9 xlarge support is off by
     * default, so an archive from that era that declares it explicitly was
     * built for the tablet/720p class, not for the WVGA phone; its assets may
     * only carry a 1280x720 graphics config. The same goes for a later archive
     * that supports no smaller screen: the tablet edition of ZombieSmash draws
     * its artwork past every edge of the phone's. The guest is given that size
     * and the picture is then scaled to the real display. A fixed size in
     * Settings replaces the era's, and the panel's own pixels replace both (see
     * GuestScreen.Resolution).
     *
     * In widescreen the short side keeps that size and the long one follows the
     * panel: these games scale their width and their height independently and
     * only lay out along the short side, so on a 19.5:9 phone the same
     * interface simply has more room, and the picture fills the display the way
     * it does when the application is installed on the device. The panel's own
     * size needs neither: it already has the panel's aspect.
     */
    private fun virtualSize(
        resolution: GuestScreen.Resolution,
        targetSdk: Int,
        landscape: Boolean,
        builtForXLarge: Boolean,
        widescreen: Boolean,
    ): Pair<Int, Int> {
        if (resolution == GuestScreen.Resolution.NATIVE) {
            val (short, long) = GuestScreen.panelSize(host)
            return if (landscape) long to short else short to long
        }
        val (short, long) = when (resolution) {
            GuestScreen.Resolution.P720 -> 720 to 1280
            GuestScreen.Resolution.P1080 -> 1080 to 1920
            GuestScreen.Resolution.P1440 -> 1440 to 2560
            GuestScreen.Resolution.P2160 -> 2160 to 3840
            else -> when {
                targetSdk <= Build.VERSION_CODES.KITKAT ->
                    if (builtForXLarge) 720 to 1280 else 480 to 800
                targetSdk <= Build.VERSION_CODES.LOLLIPOP_MR1 -> 720 to 1280
                else -> 1080 to 1920
            }
        }
        if (!widescreen) {
            return if (landscape) long to short else short to long
        }
        val panel = host.resources.displayMetrics
        val ratio = maxOf(panel.widthPixels, panel.heightPixels).toFloat() /
            minOf(panel.widthPixels, panel.heightPixels)
        val wide = (short * ratio).toInt()
        return if (landscape) wide to short else short to wide
    }

    /**
     * The density of a virtual screen.
     *
     * The guest lays its interface out in dp and the picture is scaled to the
     * panel afterwards, so the density belongs to the virtual screen, not to the
     * phone: 720p at xhdpi is the phone this era was written for, and the panel's
     * density on a 720p screen would draw every menu and dialog three times its
     * intended size. The bucket is the one nearest to that reference.
     *
     * A screen that is the panel itself answers with the panel's own density:
     * the guest then lays its interface out in the dp a real application gets on
     * this phone, which is the point of asking for the panel's pixels.
     */
    private fun virtualDensity(resolution: GuestScreen.Resolution, shortSide: Int): Int {
        if (resolution == GuestScreen.Resolution.NATIVE) {
            return host.resources.displayMetrics.densityDpi
        }
        val wanted = shortSide * 320 / 720
        return DENSITY_BUCKETS.minByOrNull { kotlin.math.abs(it - wanted) } ?: 320
    }

    /**
     * Whether the archive asked for a landscape window.
     *
     * The manifest's screenOrientation uses the same numbers as the platform's
     * requestedOrientation, so the container passes the value through unchanged;
     * this only answers the question the virtual screen has to know. An archive
     * that follows the device (unspecified, sensor, full sensor) gets the way
     * the phone is held: the display's rotation, not this activity's
     * configuration, which still describes the window the previous archive left
     * behind while the platform turns it back.
     */
    private fun wantsLandscape(screenOrientation: Int): Boolean = when (screenOrientation) {
        ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE,
        ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE,
        ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE,
        ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE,
        -> true

        ActivityInfo.SCREEN_ORIENTATION_PORTRAIT,
        ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT,
        ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT,
        ActivityInfo.SCREEN_ORIENTATION_USER_PORTRAIT,
        -> false

        else -> heldLandscape()
    }

    /**
     * Publishes how the phone stands, for the archives that ask.
     *
     * The guest's display is a virtual one and cannot be rotated: it always
     * answers zero, while a phone held in landscape answers 90 or 270. An
     * archive of the cocos2d-x era reads that answer to decide whether the
     * accelerometer samples it receives are already in screen axes, and with
     * zero it turns them an extra 90 degrees. The rewrite in [GuestDex] sends
     * those questions to [GuestDisplay], which answers this value. A flip
     * through 180 degrees keeps the window's shape, so it is pushed from the
     * display callback as well as from the configuration change.
     */
    private fun pushRotation() {
        val rotation = runCatching { host.display?.rotation }.getOrNull() ?: Surface.ROTATION_0
        GuestDisplay.update(rotation)
    }

    /** Whether the phone itself is held sideways, whatever the window still says. */
    private fun heldLandscape(): Boolean = runCatching {
        when (host.display?.rotation) {
            Surface.ROTATION_90, Surface.ROTATION_270 -> true
            Surface.ROTATION_0, Surface.ROTATION_180 -> false
            else -> null
        }
    }.getOrNull()
        ?: (host.resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE)

    /**
     * The rate asked of the window and of the guest's display.
     *
     * [GuestScreen.AUTO_RATE] means the rate the guest was written for, and that
     * is the era's sixty (see GUEST_FRAME_RATE); a chosen rate is passed through
     * as the preference it is, and the platform may still settle on another
     * mode when the panel is busy or the request is unsupported.
     */
    private fun guestRefreshRate(hz: Int): Float =
        if (hz <= GuestScreen.AUTO_RATE) GUEST_FRAME_RATE else hz.toFloat()

    /**
     * The permissions a guest may need before it starts.
     *
     * The archive's manifest is the declaration, and the container's own is
     * added to it: the guest asks the platform about its own package by the
     * container's name (the archive is not installed), so a permission only the
     * container declares would look like one of the guest's that it does not
     * hold.
     */
    fun declaredPermissions(apkPath: String): Set<String> {
        @Suppress("DEPRECATION")
        val archive = runCatching {
            host.packageManager.getPackageArchiveInfo(apkPath, PackageManager.GET_PERMISSIONS)
                ?.requestedPermissions
        }.getOrNull()
        @Suppress("DEPRECATION")
        val own = runCatching {
            host.packageManager.getPackageInfo(host.packageName, PackageManager.GET_PERMISSIONS)
                ?.requestedPermissions
        }.getOrNull()
        return buildSet {
            archive?.let { addAll(it) }
            own?.let { addAll(it) }
        }
    }

    /**
     * The archive's permissions that this package can actually be granted.
     *
     * The platform only grants a permission a package declares, and the archive
     * is not installed: the container's own manifest is what carries its
     * permissions. A request that mixes names the container declares with names
     * it does not comes back all-denied in one shot, because the framework
     * refuses the unknown ones before the dialog is drawn -- so an archive that
     * declares, say, camera access the container never asked for would have its
     * phone-state request silently refused as well, and the user would see a
     * dialog that closes by itself. Only the intersection is requested; the rest
     * stays denied, exactly as it would for a package that never declared it,
     * and the guest's own checks then see the platform's real answer.
     */
    fun requestablePermissions(apkPath: String): Set<String> {
        @Suppress("DEPRECATION")
        val archive = runCatching {
            host.packageManager.getPackageArchiveInfo(apkPath, PackageManager.GET_PERMISSIONS)
                ?.requestedPermissions?.toSet().orEmpty()
        }.getOrDefault(emptySet())
        @Suppress("DEPRECATION")
        val carried = runCatching {
            host.packageManager.getPackageInfo(host.packageName, PackageManager.GET_PERMISSIONS)
                ?.requestedPermissions?.toSet().orEmpty()
        }.getOrDefault(emptySet())
        val requestable = (archive intersect carried) - satisfiedWithoutAsking()
        val notCarried = archive - carried
        if (notCarried.isNotEmpty()) {
            // The archive may rely on a permission the container does not
            // declare. The refusal is otherwise silent, so say it once.
            ArmbatLog.i(TAG, "permissions not declared by the container: $notCarried")
        }
        return requestable
    }

    /**
     * The permissions that cannot be granted any more but that the guest already
     * sees as held.
     *
     * A current platform refuses READ and WRITE_EXTERNAL_STORAGE by target SDK,
     * so asking for them opens a dialog that closes itself with "denied" and the
     * launch then shows an error for a permission the guest never lacked. The
     * guest is answered from all files access instead (see GuestContext), so the
     * request is only noise and is skipped while that access is held.
     */
    private fun satisfiedWithoutAsking(): Set<String> =
        if (GuestStorage.isAvailable()) STORAGE_FROM_ALL_FILES else emptySet()

    private fun launchableActivity(apkPath: String): android.content.pm.ActivityInfo? {
        @Suppress("DEPRECATION")
        val archive = host.packageManager.getPackageArchiveInfo(
            apkPath,
            PackageManager.GET_ACTIVITIES or PackageManager.GET_META_DATA,
        ) ?: return null
        val activities = archive.activities ?: return null
        for (activity in activities) {
            ArmbatLog.i(TAG, "activity in manifest: ${activity.name}")
        }
        // The entry point an icon starts, not the first component the manifest
        // lists: an archive may declare a helper before it (a store sign-in
        // wrapper, a licence check), and that helper then asks the platform for
        // a service the guest does not have -- a dialog where the application
        // should be. PackageManager drops intent filters, so the manifest is
        // read from the archive itself.
        val entry = runCatching {
            ZipFile(apkPath).use { zip ->
                val manifest = zip.getEntry(ApkManifest.FILE)
                if (manifest == null) {
                    null
                } else {
                    zip.getInputStream(manifest).use { ApkManifest.launcherActivity(it.readBytes()) }
                }
            }
        }.getOrNull()
        return activities.firstOrNull { it.name == entry } ?: activities.firstOrNull()
    }

    /**
     * The directory the guest's class loader resolves native library names in.
     *
     * An archive that only ships armeabi-v7a has no arm64 file for
     * System.loadLibrary to find, and the runtime refuses to continue when the
     * name is missing. The container puts its empty stand-in there under every
     * name the archive uses; the code that name refers to runs in the guest
     * world instead.
     *
     * The directory lives in the container's own cache, never in the data tree
     * the guest reads: an archive that keeps its own copies of the libraries
     * under files/ would otherwise find 64-bit stand-ins in place of the armv7
     * files it wrote, and the guest's loader cannot map those.
     */
    /**
     * The image a 64-bit archive's native activity names in its manifest.
     *
     * android.app.NativeActivity reads `android.app.lib_name` from the activity
     * it hosts, and the container asks the same entry. The archive's launcher
     * may be a wrapper that runs first and hands over to that activity, so the
     * whole manifest is scanned instead of the one activity being started.
     */
    private fun activityLibrary(apkPath: String): String? {
        @Suppress("DEPRECATION")
        val info = host.packageManager.getPackageArchiveInfo(
            apkPath,
            PackageManager.GET_ACTIVITIES or PackageManager.GET_META_DATA,
        ) ?: return null
        return info.activities?.firstNotNullOfOrNull { it.metaData?.getString(META_LIB_NAME) }
            ?: info.applicationInfo?.metaData?.getString(META_LIB_NAME)
    }

    private fun nativeLibraries(apkPath: String): NativeLibraries {
        // Android picks one ABI directory per application: armeabi-v7a when the
        // archive has one, armeabi otherwise. An archive built before the v7a
        // ABI existed still runs here, and System.loadLibrary has to find a
        // stand-in for it like any other. An archive with only 64-bit images is
        // the other case: this process's core is the architecture it was built
        // for, so the images are copied out and run on the platform's linker.
        val byAbi = LinkedHashMap<String, MutableList<String>>()
        ZipFile(apkPath).use { zip ->
            val entries = zip.entries()
            while (entries.hasMoreElements()) {
                val entry = entries.nextElement().name
                val abi = when {
                    entry.startsWith(ARM64_ABI) -> ARM64_ABI
                    entry.startsWith("lib/armeabi-v7a/") -> "lib/armeabi-v7a/"
                    entry.startsWith("lib/armeabi/") -> "lib/armeabi/"
                    else -> continue
                }
                if (entry.endsWith(".so")) {
                    byAbi.getOrPut(abi) { mutableListOf() } += entry.substringAfterLast('/')
                }
            }
        }
        val arm32 = byAbi["lib/armeabi-v7a/"] ?: byAbi["lib/armeabi/"]
        if (arm32 == null) {
            val arm64 = byAbi[ARM64_ABI]
            return if (arm64.isNullOrEmpty()) {
                NativeLibraries(null, false)
            } else {
                NativeLibraries(hostLibraries(apkPath, arm64), true)
            }
        }
        val names = arm32
        if (names.isEmpty()) {
            return NativeLibraries(null, false)
        }

        // The container's own APK stores native libraries uncompressed and does
        // not extract them to nativeLibraryDir, so the stand-in is read out of
        // the archive itself.
        val stub = ZipFile(host.applicationInfo.sourceDir).use { zip ->
            val entry = zip.getEntry("lib/arm64-v8a/${STUB_LIBRARY}") ?: return NativeLibraries(null, false)
            zip.getInputStream(entry).use { it.readBytes() }
        }

        val directory = File(
            host.codeCacheDir,
            "native-stubs/${File(apkPath).nameWithoutExtension}",
        )
        directory.deleteRecursively()
        directory.mkdirs()
        for (name in names) {
            File(directory, name).writeBytes(stub)
        }
        // Earlier builds wrote the same stand-ins under files/, where an archive
        // that keeps its own copy of the libraries finds them first. Remove that
        // directory only while it still holds nothing but the stand-ins.
        val legacy = File(host.filesDir, "native/${File(apkPath).nameWithoutExtension}")
        val leftovers = legacy.listFiles()
        if (leftovers != null && leftovers.isNotEmpty() &&
            leftovers.all { it.isFile && it.length().toInt() == stub.size &&
                it.readBytes().contentEquals(stub) }
        ) {
            legacy.deleteRecursively()
        }
        return NativeLibraries(directory.absolutePath, false)
    }

    /**
     * Copies an archive's 64-bit images out of the APK. A shared library inside
     * an archive has no path the platform's linker can open, and that linker is
     * exactly what is meant to map these: the process runs on the core they were
     * built for. The copy lives in the container's cache and is rebuilt on every
     * launch, so an update of the archive cannot leave the previous build's
     * images in place.
     */
    private fun hostLibraries(apkPath: String, names: List<String>): String {
        val directory = File(host.codeCacheDir, "native-host/${File(apkPath).nameWithoutExtension}")
        directory.deleteRecursively()
        directory.mkdirs()
        ZipFile(apkPath).use { zip ->
            for (name in names) {
                val entry = zip.getEntry("$ARM64_ABI$name") ?: continue
                zip.getInputStream(entry).use { input ->
                    File(directory, name).writeBytes(input.readBytes())
                }
            }
        }
        // The container's own images stay inside its APK: the platform keeps
        // them packed and loads them from there, so its "native library
        // directory" is empty and the linker cannot resolve one by name. The
        // trust-zone stub is exactly the image an archive expects to find by
        // name, because libnvsi lists it in DT_NEEDED, so it is unpacked next to
        // the archive's images and opened from that path first. An archive that
        // ships its own copy keeps it.
        if (names.none { it == TSEC_WRAPPER }) {
            ZipFile(host.applicationInfo.sourceDir).use { zip ->
                val entry = zip.getEntry("$ARM64_ABI$TSEC_WRAPPER") ?: return@use
                zip.getInputStream(entry).use { input ->
                    File(directory, TSEC_WRAPPER).writeBytes(input.readBytes())
                }
            }
        }
        return directory.absolutePath
    }

    /**
     * Where an archive's native libraries are answered from, and whether the
     * archive is a 64-bit one this process can run without the guest world.
     */
    private class NativeLibraries(val directory: String?, val host: Boolean)

    private fun attachBaseContext(activity: ContextWrapper, context: Context) {
        val method = ContextWrapper::class.java.getDeclaredMethod("attachBaseContext", Context::class.java)
        method.isAccessible = true
        method.invoke(activity, context)
    }

    /**
     * The Application a guest process starts with, made from the manifest's
     * <application android:name> exactly as the platform makes it.
     *
     * An archive that names none still gets one: that is what a device
     * installs, and it is the framework's own class attached to the archive's
     * base context. Falling back to the container's Application instead handed
     * the guest a context whose services are the container's -- HockeyApp asks
     * getApplication() for the phone service, receives the platform's
     * TelephonyManager, and the archive's cast to the guest class of that name
     * fails before its activity has started.
     */
    private fun guestApplication(prepared: Prepared, context: GuestContext): Application {
        val className = prepared.archiveInfo?.className
        val application = if (className.isNullOrEmpty()) {
            Application()
        } else {
            runCatching {
                val type = Class.forName(className, true, prepared.loader)
                check(Application::class.java.isAssignableFrom(type)) {
                    "$className is not an Application"
                }
                val created = type.getDeclaredConstructor().newInstance() as Application
                ArmbatLog.i(TAG, "application: $className")
                created
            }.getOrElse {
                ArmbatLog.w(TAG, "application $className: $it")
                Application()
            }
        }
        // A protector's Application replaces the process's Application from
        // inside onCreate by editing the host ActivityThread and LoadedApk --
        // there is one ActivityThread per process and this container runs the
        // guest inside the host's. On a device that LoadedApk's classloader is
        // the app's own, the same one its Context returns, so the replacement
        // class it just unpacked into that loader resolves; here the host's
        // LoadedApk belongs to the container, so its classloader is pointed at
        // the guest's for the duration. The edits it makes on the way would
        // leave the container without its own Application, so the host fields
        // are put back when it returns or throws.
        val hostState = hostApplicationState()
        hostState?.adopt(prepared.loader)
        // Mappings that exist before the Application runs cannot be its payload.
        val baseline = anonymousRegions()
        try {
            // What Application.attach does before onCreate: the base context is
            // where getPackageName, getResources and getContentResolver answer from.
            // The unpacker a protector runs here needs a files directory the
            // platform's dex writer accepts (see GuestContext.unpacking); the
            // flag is on only for this call, so the guest's data stays shared.
            context.unpacking = true
            GuestNatives.unpackRoot = context.unpackDirectory.absolutePath
            GuestNatives.beginAttach()
            try {
                attachBaseContext(application, context)
            } finally {
                GuestNatives.endAttach()
                context.unpacking = false
            }
            // The platform answers getApplicationContext() with the Application
            // from inside its own onCreate as well, so publish it before that call.
            context.guestApplication = application
            GuestActivityThread.bind(application)
            // Manifest providers run after the process is attached and before Application.onCreate.
            context.startGuestContentProviders()
            // The dex a protector unpacks in attachBaseContext is what the
            // activity is then resolved from; onCreate may fail after that
            // (see above) without undoing it, so the failure is logged and the
            // archive keeps the Application the platform part of it built.
            runCatching { application.onCreate() }.onFailure {
                ArmbatLog.w(TAG, "application onCreate ${application.javaClass.name}: $it")
            }
            // onCreate is where an old archive installs its package manager
            // proxy; the platform around it needs that proxy to understand the
            // ABI of a newer interface than the archive was built for.
            GuestPackageHook.adapt()
            // A protector's payload that never reached the class loader during
            // onCreate is still in memory; the activity needs it next.
            recoverProtectorDex(prepared, baseline)
        } finally {
            hostState?.restore()
        }
        return application
    }

    /**
     * Makes the dex a protector decrypted in memory available to the guest.
     *
     * Old shells decrypt their payload and hand it to the runtime by hooking
     * the file I/O of `libart.so`; since Android 10 the dex loader lives in
     * libdexfile and those hooks patch nothing, so the runtime only ever sees
     * the shell's placeholder dex while the real image sits in an anonymous
     * mapping. The image is copied out, rewritten the way the archive's own
     * dex is (see GuestDex.rewrite), and adopted behind the archive's dex.
     */
    private fun recoverProtectorDex(prepared: Prepared, baseline: Map<Long, Int>) {
        val loader = prepared.loader as? GuestClassLoader ?: return
        if (loader.hasMemoryDex()) return
        val (start, bytes) = decryptedDex(baseline) ?: return
        ArmbatLog.i(
            TAG,
            "protector dex in memory: ${bytes.size} bytes at 0x${start.toString(16)}",
        )
        val file = protectorDex(prepared, bytes) ?: return
        if (loader.adoptMemoryDex(file)) {
            ArmbatLog.i(TAG, "protector dex adopted: ${file.parentFile?.name}/${file.name}")
        }
    }

    /** The first dex in a mapping created since [baseline], with its bytes. */
    private fun decryptedDex(baseline: Map<Long, Int>): Pair<Long, ByteArray>? {
        var fresh = 0
        for ((start, size) in anonymousRegions()) {
            if (baseline.containsKey(start)) continue
            fresh++
            val header = GuestNatives.readMemory(start, DEX_HEADER_SIZE)
            if (header == null) {
                ArmbatLog.w(TAG, "protector dex: no header at 0x${start.toString(16)}")
                continue
            }
            val length = dexSize(header, size) ?: continue
            val data = GuestNatives.readMemory(start, length) ?: continue
            return start to data
        }
        ArmbatLog.i(TAG, "protector dex: none among $fresh new mappings")
        return null
    }

    /**
     * The recovered payload as a rewritten dex in the container's dex cache.
     * The folder is named by the content digest, so the next launch of the same
     * archive adopts the rewritten copy without decrypting or rewriting again.
     */
    private fun protectorDex(prepared: Prepared, bytes: ByteArray): File? {
        val key = runCatching {
            MessageDigest.getInstance("SHA-256").digest(bytes)
                .joinToString("") { "%02x".format(it) }
                .take(16)
        }.getOrNull() ?: return null
        // Its own root: GuestDex sweeps everything but the current archive
        // build out of its cache, and this copy is not part of that build.
        val root = File(host.filesDir, "payload/${File(prepared.apkPath).nameWithoutExtension}")
        val packageName = prepared.packageName
        val data = GuestStorage.dataDir(packageName)
        val obb = GuestStorage.obbDir(packageName)
        val cpuInfo = File(host.codeCacheDir, "cpuinfo").absolutePath
        val legacyWebView = prepared.targetSdk < 18
        val legacySparseArrays = GuestDex.wantsLegacySparseArrays(prepared.targetSdk)
        val rewriteKey = GuestDex.rewriteKey(
            packageName, data, obb, cpuInfo, legacyWebView, legacySparseArrays,
        )
        val directory = File(root, "memory-$key-$rewriteKey")
        val target = File(directory, "classes.dex")
        if (target.isFile) {
            sweepPayloadCache(root, directory)
            return target
        }
        val built = runCatching {
            target.parentFile?.mkdirs()
            val temporary = File(target.parentFile, "payload.dex")
            temporary.delete()
            temporary.writeBytes(bytes)
            GuestDex.rewrite(
                temporary,
                packageName,
                data,
                obb,
                cpuInfo,
                legacyWebView = legacyWebView,
                legacySparseArrays = legacySparseArrays,
            )
            if (!temporary.renameTo(target)) {
                target.delete()
                temporary.renameTo(target)
            }
            target.setReadOnly()
            target
        }.onFailure {
            ArmbatLog.w(TAG, "protector dex rewrite: $it")
        }.getOrNull() ?: return null
        sweepPayloadCache(root, directory)
        return built
    }

    private fun sweepPayloadCache(root: File, keep: File) {
        root.listFiles()?.forEach { sibling ->
            if (sibling != keep) {
                sibling.deleteRecursively()
            }
        }
    }

    /** Anonymous writable mappings of this process: start address to length. */
    private fun anonymousRegions(): Map<Long, Int> = runCatching {
        val regions = HashMap<Long, Int>()
        File("/proc/self/maps").forEachLine { line ->
            val fields = line.trim().split(Regex("\\s+"), limit = 6)
            if (fields.size < 5 || !fields[1].startsWith("r")) return@forEachLine
            val path = fields.getOrNull(5).orEmpty()
            if (path.isNotEmpty() && !path.startsWith("[anon") && path != "/dev/zero") {
                return@forEachLine
            }
            val dash = fields[0].indexOf('-')
            if (dash <= 0) return@forEachLine
            val start = fields[0].substring(0, dash).toLongOrNull(16) ?: return@forEachLine
            val end = fields[0].substring(dash + 1).toLongOrNull(16) ?: return@forEachLine
            val size = end - start
            if (size < DEX_MIN_BYTES || size > DEX_MAX_BYTES) return@forEachLine
            regions[start] = size.toInt()
        }
        regions
    }.getOrDefault(emptyMap())

    /** The declared size of a dex header, if the image is plausible within this mapping. */
    private fun dexSize(header: ByteArray, mappingSize: Int): Int? {
        if (header.size < DEX_HEADER_SIZE) return null
        if (header[0] != 'd'.code.toByte() || header[1] != 'e'.code.toByte() ||
            header[2] != 'x'.code.toByte() || header[3] != '\n'.code.toByte() ||
            header[7] != 0.toByte()
        ) {
            return null
        }
        val headerSize = littleInt(header, 0x24)
        if (headerSize < DEX_HEADER_SIZE || headerSize > 0x80) return null
        if (littleInt(header, 0x28) != 0x12345678) return null
        val fileSize = littleInt(header, 0x20)
        if (fileSize < headerSize || fileSize > mappingSize) return null
        return fileSize
    }

    private fun littleInt(data: ByteArray, offset: Int): Int =
        (data[offset].toInt() and 0xff) or
            ((data[offset + 1].toInt() and 0xff) shl 8) or
            ((data[offset + 2].toInt() and 0xff) shl 16) or
            ((data[offset + 3].toInt() and 0xff) shl 24)

    /**
     * The host process's Application as the platform installed it, captured
     * around a guest Application's onCreate so a protector cannot take the
     * container's own Application away.
     */
    private inner class HostApplicationState(
        private val thread: Any?,
        private val loaded: Any?,
        private val application: Any?,
        private val initialApplication: Any?,
        private val className: Any?,
        private val classLoader: Any?,
        private val allApplications: List<Any?>?,
        private val providerContexts: List<Pair<Any, Any?>>,
    ) {
        fun adopt(loader: ClassLoader) {
            runCatching { loaded?.let { field(it, "mClassLoader", loader) } }
        }

        fun restore() {
            runCatching { loaded?.let { field(it, "mApplication", application) } }
            runCatching {
                val info = loaded?.let { readField(it, "mApplicationInfo") }
                if (info != null) {
                    field(info, "className", className)
                }
            }
            runCatching { thread?.let { field(it, "mInitialApplication", initialApplication) } }
            runCatching {
                val list = readField(thread, "mAllApplications") as? MutableList<Any?>
                    ?: return@runCatching
                if (allApplications != null) {
                    list.clear()
                    list.addAll(allApplications)
                }
            }
            providerContexts.forEach { (provider, context) ->
                runCatching { field(provider, "mContext", context) }
            }
            runCatching { loaded?.let { field(it, "mClassLoader", classLoader) } }
        }
    }

    private fun hostApplicationState(): HostApplicationState? = runCatching {
        val thread = activityThread()
        val bind = readField(thread, "mBoundApplication")
        val loaded = readField(bind, "info")
        val info = readField(loaded, "mApplicationInfo")
        val providers = mutableListOf<Pair<Any, Any?>>()
        val records = readField(thread, "mProviderMap") as? Map<*, *>
        val values = records?.values ?: emptyList<Any?>()
        values.forEach { record ->
            val provider = readField(record, "mLocalProvider") ?: return@forEach
            providers += provider to readField(provider, "mContext")
        }
        HostApplicationState(
            thread = thread,
            loaded = loaded,
            application = readField(loaded, "mApplication"),
            initialApplication = readField(thread, "mInitialApplication"),
            className = readField(info, "className"),
            classLoader = readField(loaded, "mClassLoader"),
            allApplications = (readField(thread, "mAllApplications") as? Collection<*>)?.toList(),
            providerContexts = providers,
        )
    }.getOrNull()

    /**
     * Activity.onCreate dispatches to the fragment manager, and the fragment
     * manager refuses to run until attachHost has been called: that happens in
     * Activity.attach, which is not used here.
     */
    private fun attachFragments(activity: Activity) {
        val controller = Activity::class.java.getDeclaredField("mFragments").run {
            isAccessible = true
            get(activity)
        } ?: return
        val method = controller.javaClass.methods.firstOrNull { it.name == "attachHost" } ?: return
        method.isAccessible = true
        method.invoke(controller, null)
    }

    private fun activityThread(): Any? = runCatching {
        val type = Class.forName("android.app.ActivityThread")
        val method = type.getDeclaredMethod("currentActivityThread")
        method.isAccessible = true
        method.invoke(null)
    }.getOrNull()

    private fun newWindow(context: Context): Window {
        runCatching {
            val type = Class.forName("com.android.internal.policy.PhoneWindow")
            val constructor = type.getDeclaredConstructor(Context::class.java)
            constructor.isAccessible = true
            return constructor.newInstance(context) as Window
        }
        val policy = Class.forName("com.android.internal.policy.PolicyManager")
        val method = policy.getDeclaredMethod("makeNewWindow", Context::class.java)
        method.isAccessible = true
        return method.invoke(null, context) as Window
    }

    private fun readField(target: Any?, name: String): Any? {
        var type: Class<*>? = target?.javaClass
        while (type != null) {
            try {
                val field = type.getDeclaredField(name)
                field.isAccessible = true
                return field.get(target)
            } catch (missing: NoSuchFieldException) {
                type = type.superclass
            }
        }
        return null
    }

    private fun field(target: Any, name: String, value: Any?) {
        // A guest subclass can declare a field with the same name as one in the
        // platform class it extends (EnhanceActivity has its own mWindowManager).
        // Setting that shadow leaves Activity.mWindowManager null, and code that
        // calls getWindowManager() then sees null. The container's fields belong
        // to the platform class, so take a platform declaration over a guest's.
        var type: Class<*>? = target.javaClass
        var fallback: java.lang.reflect.Field? = null
        var chosen: java.lang.reflect.Field? = null
        while (type != null) {
            val declared = try {
                type.getDeclaredField(name)
            } catch (missing: NoSuchFieldException) {
                null
            }
            if (declared != null) {
                val platform = type.name.startsWith("android.") || type.name.startsWith("com.android.")
                if (platform) {
                    chosen = declared
                    break
                }
                if (fallback == null) fallback = declared
            }
            type = type.superclass
        }
        val field = chosen ?: fallback
            ?: throw NoSuchFieldException("${target.javaClass.simpleName}.$name")
        field.isAccessible = true
        field.set(target, value)
    }

    private fun optional(target: Any, name: String, value: Any?) {
        runCatching { field(target, name, value) }
    }

    private companion object {
        const val TAG = "Armbat"
        const val DEX_HEADER_SIZE = 0x70
        const val DEX_MIN_BYTES = 64 * 1024
        const val DEX_MAX_BYTES = 256 * 1024 * 1024
        // The launcher that owns this process's guest world, null until one is
        // built. The world belongs to the process (see endWorld), so a second
        // host -- the library and a standalone guest activity -- must not build
        // another one on top of it.
        @Volatile
        private var worldOwner: GuestLauncher? = null
        const val NATIVE_ACTIVITY = "android.app.NativeActivity"
        const val TELEPHONY_MANAGER = "android.telephony.TelephonyManager"

        /**
         * Whether the archive's activity derives from NativeActivity. The guest
         * loader serves its own copy of that class (see GuestClassLoader), so
         * the check goes by name rather than by `is`.
         */
        fun isNativeActivity(activity: Activity): Boolean {
            var type: Class<*>? = activity.javaClass
            while (type != null) {
                if (type.name == NATIVE_ACTIVITY) {
                    return true
                }
                type = type.superclass
            }
            return false
        }
        // The NVIDIA system class a native library finds by name; the container
        // carries a copy (see NvSecureInterfaceUtil), and an archive that ships
        // its own keeps that one.
        const val NVSI_UTIL = "com.nvidia.nvsi.NvSecureInterfaceUtil"
        const val STUB_LIBRARY = "libguestsdk.so"
        // The directory an archive's 64-bit images live in. This process's core
        // is the architecture they were built for, so they need no emulation.
        const val ARM64_ABI = "lib/arm64-v8a/"
        // The trust-zone wrapper an NVIDIA archive's security library links
        // against. The container ships the entry points (see tsec_wrapper.c).
        const val TSEC_WRAPPER = "libtsec_wrapper.so"
        // The manifest key android.app.NativeActivity reads to find the library
        // an activity is allowed to start.
        const val META_LIB_NAME = "android.app.lib_name"
        // The frame rate the guest's era assumes. Every archive the container
        // can run is 32-bit, so none of them was written for a faster panel: the
        // engine advances its simulation once per presented frame and counts on
        // sixty of them a second.
        const val GUEST_FRAME_RATE = 60f
        // The intent Fragment.requestPermissions and Activity.requestPermissions
        // hand to Instrumentation for the permission controller to answer, and
        // the extras its result carries. They are system API and absent from
        // the public SDK, so they are spelled out.
        const val ACTION_REQUEST_PERMISSIONS = "android.content.pm.action.REQUEST_PERMISSIONS"
        const val EXTRA_REQUEST_PERMISSIONS_NAMES =
            "android.content.pm.extra.REQUEST_PERMISSIONS_NAMES"
        const val EXTRA_REQUEST_PERMISSIONS_RESULTS =
            "android.content.pm.extra.REQUEST_PERMISSIONS_RESULTS"
        // The storage permissions of the Android 4 era, plus the media location
        // one that arrived with scoped storage, which all files access strictly
        // subsumes: the container itself runs from all files access and the
        // platform no longer grants any of these to any application, whatever
        // the user answers.
        val STORAGE_FROM_ALL_FILES = setOf(
            "android.permission.READ_EXTERNAL_STORAGE",
            "android.permission.WRITE_EXTERNAL_STORAGE",
            "android.permission.ACCESS_MEDIA_LOCATION",
        )
        const val SMALLER_SCREENS = ApplicationInfo.FLAG_SUPPORTS_SMALL_SCREENS or
            ApplicationInfo.FLAG_SUPPORTS_NORMAL_SCREENS or
            ApplicationInfo.FLAG_SUPPORTS_LARGE_SCREENS
        const val S3TC_EXTENSION = "GL_EXT_texture_compression_s3tc"
        // The densities the platform recognises. A virtual screen takes the one
        // nearest its reference, so a guest sees a real device's configuration.
        val DENSITY_BUCKETS = intArrayOf(120, 160, 240, 320, 480, 640)
    }
}

/**
 * A real platform WindowManagerImpl bound to [context].
 *
 * The class is public at runtime but hidden from android.jar, hence reflection.
 * Window.setWindowManager casts its argument to WindowManagerImpl, and its
 * createLocalWindowManager creates dialogs' managers from the same class.
 */
private fun createGuestWindowManager(context: Context, token: IBinder?): WindowManager? =
    runCatching {
        val type = Class.forName("android.view.WindowManagerImpl")
        val constructor = type.getDeclaredConstructor(Context::class.java)
        constructor.isAccessible = true
        val manager = constructor.newInstance(context) as WindowManager
        if (token != null) {
            // A dialog built on a non-activity context has no parent window, so
            // the platform would see a null token; the host activity's token
            // is the window this guest lives in.
            runCatching {
                val setter = type.getDeclaredMethod("setDefaultToken", IBinder::class.java)
                setter.isAccessible = true
                setter.invoke(manager, token)
            }.onFailure { ArmbatLog.w("Armbat", "guest default window token: $it") }
        }
        manager
    }.onFailure { ArmbatLog.w("Armbat", "guest window manager: $it") }.getOrNull()

/**
 * The default display adjusted by the guest's Resources: the real display id 0
 * (so added windows are visible on the host display) with the virtual screen's
 * app bounds, max bounds and compatibility density. Display gets both from the
 * Resources' DisplayAdjustments (see ApkResources.applyScreen).
 */
private fun compatibleDisplay(resources: Resources): Display? = runCatching {
    val type = Class.forName("android.hardware.display.DisplayManagerGlobal")
    val instance = type.getDeclaredMethod("getInstance").apply { isAccessible = true }.invoke(null)
    val method = type.getDeclaredMethod(
        "getCompatibleDisplay",
        Int::class.javaPrimitiveType,
        Resources::class.java,
    )
    method.isAccessible = true
    method.invoke(instance, Display.DEFAULT_DISPLAY, resources) as? Display
}.onFailure { ArmbatLog.w("Armbat", "guest display: $it") }.getOrNull()

/**
 * The preference file an archive named [guestPackage] gets for [name].
 *
 * Several archives run in the container's process and the framework keys a
 * preference file by its name alone, so an unprefixed name let one archive
 * read another's values. Asphalt 8 kept its data folder in
 * `GamePrefs.SDFolder`, and an earlier Gameloft archive in the same container
 * had stored the path of its own files there; Asphalt 8 opened that path,
 * found no resources and crashed in native code. The package in the file name
 * gives every archive the private store the platform would have given it.
 */
internal fun guestPreferenceName(guestPackage: String, name: String): String =
    "guest.$guestPackage.$name"
