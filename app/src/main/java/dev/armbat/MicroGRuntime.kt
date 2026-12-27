package dev.armbat

import android.app.Application
import android.content.ContentResolver
import android.content.Context
import android.content.ContextWrapper
import android.content.Intent
import android.content.ServiceConnection
import android.content.SharedPreferences
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.content.res.AssetManager
import android.content.res.Resources
import android.database.DatabaseErrorHandler
import android.database.sqlite.SQLiteDatabase
import dalvik.system.InMemoryDexClassLoader
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.nio.ByteBuffer
import java.util.zip.ZipFile

/** The downloaded microG packages hosted next to the running guest. */
class MicroGRuntime private constructor(
    private val host: Context,
    private val gameContext: Context,
    private val packages: MicroGPackages,
    private val sharedPackageManager: PackageManager,
) {
    private val lock = Any()
    private val hosted = HashMap<String, HostedPackage>()

    fun targets(intent: Intent): Boolean = packages.targets(intent)

    fun contextFor(packageName: String): Context? {
        if (!packages.has(packageName)) return null
        return runCatching { hostedPackage(packageName).context }.getOrNull()
    }

    fun bindService(intent: Intent, connection: ServiceConnection, flags: Int): Boolean =
        resolveTargets(intent).any { (packageName, serviceIntent) ->
            bind(packageName, serviceIntent, connection, flags)
        }

    fun startService(intent: Intent): android.content.ComponentName? {
        for ((packageName, serviceIntent) in resolveTargets(intent)) {
            val started = runCatching {
                hostedPackage(packageName).start(serviceIntent)
            }.onFailure {
                ArmbatLog.e(TAG, "microG service start failed: $packageName", it)
            }.getOrNull()
            if (started != null) return started
        }
        return null
    }

    fun stopService(intent: Intent): Boolean =
        resolveTargets(intent).any { (packageName, serviceIntent) ->
            runCatching { hostedPackage(packageName).stop(serviceIntent) }
                .getOrDefault(false)
        }

    fun unbindService(connection: ServiceConnection): Boolean {
        val snapshot = synchronized(lock) { hosted.values.toList() }
        return snapshot.any { runCatching { it.unbind(connection) }.getOrDefault(false) }
    }

    fun providerHostsFor(authority: String): List<GuestContentProviderSource>? {
        val owner = packages.authorityOwner(authority) ?: return null
        val provider = runCatching { hostedPackage(owner).providerHost }.getOrElse {
            ArmbatLog.e(TAG, "microG provider host failed: $owner", it)
            return null
        }
        return listOf(provider)
    }

    fun destroy() {
        val snapshot = synchronized(lock) { hosted.values.toList() }
        hosted.clear()
        for (item in snapshot) {
            runCatching { item.destroy() }
        }
    }

    private fun resolveTargets(intent: Intent): List<Pair<String, Intent>> {
        val targetNames: List<String> = when {
            intent.component != null -> listOfNotNull(intent.component?.packageName)
            intent.`package` != null -> listOfNotNull(intent.`package`)
            else -> packages.packageNames.toList()
        }
        val resolved = ArrayList<Pair<String, Intent>>()
        for (packageName in targetNames) {
            if (!packages.has(packageName)) continue
            val explicit = packages.resolveService(packageName, intent, 0) ?: continue
            resolved.add(packageName to explicit)
        }
        return resolved
    }

    private fun bind(
        packageName: String,
        intent: Intent,
        connection: ServiceConnection,
        flags: Int,
    ): Boolean = runCatching {
        hostedPackage(packageName).bind(intent, connection, flags)
    }.getOrElse {
        ArmbatLog.e(TAG, "microG service bind failed: $packageName", it)
        false
    }

    private fun hostedPackage(packageName: String): HostedPackage =
        synchronized(lock) {
            hosted[packageName] ?: HostedPackage(packageName).also { hosted[packageName] = it }
        }

    private inner class HostedPackage(val packageName: String) {
        val archivePath: String = packages.apkPath(packageName)
        val resources: Resources? = packages.resources(packageName)
        val appInfo: ApplicationInfo by lazy {
            packages.applicationInfo(packageName, 0)
        }

        @Volatile
        private var loadedApplication: Application? = null

        val applicationOrNull: Application? get() = loadedApplication

        val loader: ClassLoader by lazy { buildLoader() }

        val context: Context by lazy { MicroGContext(host, this) }

        val application: Application
            get() = loadedApplication ?: synchronized(this) {
                loadedApplication ?: createApplication().also { loadedApplication = it }
            }

        val providerHost: GuestContentProviders by lazy {
            GuestContentProviders(context, loader, packageName, packages.rawProviders(packageName))
        }

        @Volatile
        private var serviceHost: GuestServices? = null

        private fun services(): GuestServices {
            serviceHost?.let { return it }
            synchronized(this) {
                serviceHost?.let { return it }
                val created = GuestServices(context, loader, packageName) { application }
                serviceHost = created
                return created
            }
        }

        fun bind(intent: Intent, connection: ServiceConnection, flags: Int): Boolean =
            services().bind(intent, connection, flags)

        fun start(intent: Intent): android.content.ComponentName? = services().start(intent)

        fun stop(intent: Intent): Boolean = services().stop(intent)

        fun unbind(connection: ServiceConnection): Boolean =
            serviceHost?.unbind(connection) ?: false

        fun destroy() {
            serviceHost?.destroyAll()
            serviceHost = null
        }

        private fun createApplication(): Application {
            val className = runCatching { appInfo.className }.getOrNull()
            val app = if (className.isNullOrEmpty()) {
                Application()
            } else {
                runCatching {
                    val type = Class.forName(className, true, loader)
                    val constructor = type.getDeclaredConstructor()
                    constructor.isAccessible = true
                    constructor.newInstance() as Application
                }.onFailure {
                    ArmbatLog.w(TAG, "microG application class failed: $className", it)
                }.getOrElse { Application() }
            }
            loadedApplication = app
            runCatching {
                val attach = ContextWrapper::class.java.getDeclaredMethod(
                    "attachBaseContext",
                    Context::class.java,
                )
                attach.isAccessible = true
                attach.invoke(app, context)
            }.onFailure {
                ArmbatLog.e(TAG, "microG application attach failed: $packageName", it)
            }
            runCatching { app.onCreate() }.onFailure {
                ArmbatLog.e(TAG, "microG application onCreate failed: $packageName", it)
            }
            return app
        }

        private fun buildLoader(): ClassLoader {
            val cacheRoot = File(host.codeCacheDir, "microg/$packageName")
            val stamp = File(cacheRoot, "stamp")
            val archive = File(archivePath)
            val expected = "v2:${archive.absolutePath}:${archive.length()}:${archive.lastModified()}"
            val libDir = File(cacheRoot, "lib")
            val current = runCatching { stamp.readText() }.getOrNull()
            if (current != expected || !libDir.isDirectory) {
                cacheRoot.deleteRecursively()
                if (!cacheRoot.mkdirs() || !libDir.mkdirs()) {
                    throw IOException("Cannot prepare ${cacheRoot.absolutePath}")
                }
                ZipFile(archivePath).use { zip ->
                    val entries = zip.entries()
                    while (entries.hasMoreElements()) {
                        val entry = entries.nextElement()
                        if (entry.isDirectory) continue
                        val name = entry.name
                        if (name.startsWith("lib/arm64-v8a/") && name.endsWith(".so")) {
                            copyEntry(zip, entry, File(libDir, name.substringAfterLast('/')))
                        }
                    }
                }
                stamp.writeText(expected)
            }
            val buffers = ZipFile(archivePath).use { zip -> dexBuffers(zip) }
            val libPath = if (libDir.list()?.isNotEmpty() == true) libDir.absolutePath else null
            // Android rejects dynamically loaded dex files in writable app storage.
            return HostedDexClassLoader(buffers, libPath, host.classLoader)
        }

        private fun copyEntry(zip: ZipFile, entry: java.util.zip.ZipEntry, target: File) {
            target.parentFile?.mkdirs()
            zip.getInputStream(entry).use { input ->
                FileOutputStream(target).use { output -> input.copyTo(output, 64 * 1024) }
            }
        }

        private fun dexBuffers(zip: ZipFile): Array<ByteBuffer> {
            val names = ArrayList<String>()
            val entries = zip.entries()
            while (entries.hasMoreElements()) {
                val name = entries.nextElement().name
                if (DEX_NAME.matches(name)) names.add(name)
            }
            names.sortBy(::dexIndex)
            if (names.isEmpty()) throw IOException("No classes.dex in $archivePath")
            return Array(names.size) { index ->
                zip.getInputStream(zip.getEntry(names[index])).use { input ->
                    ByteBuffer.wrap(input.readBytes())
                }
            }
        }

        private fun dexIndex(name: String): Int {
            val digits = name.removePrefix("classes").removeSuffix(".dex")
            return if (digits.isEmpty()) 1 else digits.toIntOrNull() ?: Int.MAX_VALUE
        }
    }

    private inner class MicroGContext(
        base: Context,
        private val owner: HostedPackage,
    ) : ContextWrapper(base) {

        private fun dir(name: String): File =
            File(privateRootDir(), name).apply { mkdirs() }

        private fun privateRootDir(): File {
            val root = File(host.filesDir, "microg-runtime/${owner.packageName}")
            root.mkdirs()
            return root
        }

        override fun getPackageName(): String = owner.packageName

        override fun getApplicationInfo(): ApplicationInfo = owner.appInfo

        override fun getPackageManager(): PackageManager = sharedPackageManager

        override fun getResources(): Resources = owner.resources ?: super.getResources()

        override fun getAssets(): AssetManager = resources.assets

        override fun getClassLoader(): ClassLoader = owner.loader

        override fun getContentResolver(): ContentResolver = gameContext.contentResolver

        override fun getApplicationContext(): Context = owner.applicationOrNull ?: this

        override fun getFilesDir(): File = dir("files")

        override fun getCacheDir(): File = dir("cache")

        override fun getCodeCacheDir(): File = dir("code_cache")

        override fun getNoBackupFilesDir(): File = dir("no_backup")

        override fun getDir(name: String, mode: Int): File = dir("app_$name")

        override fun getDatabasePath(name: String): File = File(dir("databases"), name)

        override fun getSharedPreferences(name: String, mode: Int): SharedPreferences =
            super.getSharedPreferences("microg.${owner.packageName}.$name", mode)

        override fun getPackageCodePath(): String = owner.archivePath

        override fun getPackageResourcePath(): String = owner.archivePath

        override fun getExternalFilesDir(type: String?): File =
            if (type == null) dir("external_files") else dir("external_files/$type")

        override fun getExternalFilesDirs(type: String?): Array<File> =
            arrayOf(getExternalFilesDir(type))

        override fun getExternalCacheDir(): File = dir("external_cache")

        override fun getExternalCacheDirs(): Array<File> = arrayOf(getExternalCacheDir())

        override fun getObbDir(): File = dir("obb")

        override fun getObbDirs(): Array<File> = arrayOf(getObbDir())

        private fun granted(permission: String?): Boolean =
            permission != null && packages.requestsPermission(owner.packageName, permission)

        override fun checkPermission(permission: String, pid: Int, uid: Int): Int =
            if (granted(permission)) {
                PackageManager.PERMISSION_GRANTED
            } else {
                super.checkPermission(permission, pid, uid)
            }

        override fun checkCallingPermission(permission: String): Int =
            if (granted(permission)) {
                PackageManager.PERMISSION_GRANTED
            } else {
                super.checkCallingPermission(permission)
            }

        override fun checkCallingOrSelfPermission(permission: String): Int =
            if (granted(permission)) {
                PackageManager.PERMISSION_GRANTED
            } else {
                super.checkCallingOrSelfPermission(permission)
            }

        override fun checkSelfPermission(permission: String): Int =
            if (granted(permission)) {
                PackageManager.PERMISSION_GRANTED
            } else {
                super.checkSelfPermission(permission)
            }

        override fun enforcePermission(
            permission: String,
            pid: Int,
            uid: Int,
            message: String?,
        ) {
            if (!granted(permission)) super.enforcePermission(permission, pid, uid, message)
        }

        override fun enforceCallingPermission(permission: String, message: String?) {
            if (!granted(permission)) super.enforceCallingPermission(permission, message)
        }

        override fun enforceCallingOrSelfPermission(permission: String, message: String?) {
            if (!granted(permission)) super.enforceCallingOrSelfPermission(permission, message)
        }

        override fun openOrCreateDatabase(
            name: String,
            mode: Int,
            factory: SQLiteDatabase.CursorFactory?,
        ): SQLiteDatabase = SQLiteDatabase.openOrCreateDatabase(getDatabasePath(name), factory)

        override fun openOrCreateDatabase(
            name: String,
            mode: Int,
            factory: SQLiteDatabase.CursorFactory?,
            errorHandler: DatabaseErrorHandler?,
        ): SQLiteDatabase = SQLiteDatabase.openOrCreateDatabase(getDatabasePath(name), factory)

        override fun deleteDatabase(name: String): Boolean =
            SQLiteDatabase.deleteDatabase(getDatabasePath(name))

        override fun createPackageContext(packageName: String, flags: Int): Context {
            if (packageName == owner.packageName) return this
            if (packageName == gameContext.packageName) return gameContext
            if (packages.has(packageName)) {
                return contextFor(packageName) ?: throw PackageManager.NameNotFoundException(packageName)
            }
            if (sharedPackageManager is GuestPackageManager &&
                sharedPackageManager.isAbsentPackage(packageName)
            ) {
                throw PackageManager.NameNotFoundException("$packageName is not installed")
            }
            return super.createPackageContext(packageName, flags)
        }

        override fun getSystemService(name: String): Any? {
            // PackageUtils identifies callers by running processes; the virtual
            // package answers through the package manager instead.
            if (name == Context.ACTIVITY_SERVICE) return null
            return super.getSystemService(name)
        }
    }

    companion object {
        private const val TAG = "Armbat"
        private val DEX_NAME = Regex("^classes\\d*\\.dex$")

        fun create(
            host: Context,
            gameContext: Context,
            sharedPackageManager: PackageManager,
            packages: MicroGPackages?,
        ): MicroGRuntime? = if (packages == null) {
            null
        } else {
            MicroGRuntime(host, gameContext, packages, sharedPackageManager)
        }
    }
}

// Hosted packages must resolve classes they bundle before host app classes.
private class HostedDexClassLoader(
    buffers: Array<ByteBuffer>,
    librarySearchPath: String?,
    parent: ClassLoader?,
) : ClassLoader(parent) {
    // A null parent keeps the in-memory dex on bootstrap lookup, without host classes.
    private val hosted = InMemoryDexClassLoader(buffers, librarySearchPath, null)

    override fun loadClass(name: String, resolve: Boolean): Class<*> = synchronized(this) {
        try {
            return hosted.loadClass(name)
        } catch (_: ClassNotFoundException) {
        }
        super.loadClass(name, resolve)
    }
}
