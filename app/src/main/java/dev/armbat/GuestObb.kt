package dev.armbat

import android.os.Handler
import android.os.Looper
import android.os.storage.OnObbStateChangeListener
import android.os.storage.StorageManager
import java.io.File
import java.io.IOException
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors

/** Virtual OBB mounts rooted in the guest's shared-storage tree. */
object GuestObb {
    private const val STAMP_VERSION = "fat32-v1"
    private const val STAMP_FILE = ".armbat-obb"
    private val mounted = ConcurrentHashMap<String, String>()
    private val pending = ConcurrentHashMap<String, Any>()
    private val main = Handler(Looper.getMainLooper())
    private val worker = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "armbat-obb").apply { isDaemon = true }
    }

    @JvmStatic
    fun isObbMounted(manager: StorageManager?, rawPath: String?): Boolean =
        rawPath != null && mounted.containsKey(rawPath)

    @JvmStatic
    fun getMountedObbPath(manager: StorageManager?, rawPath: String?): String? =
        if (rawPath == null) null else mounted[rawPath]

    @JvmStatic
    fun mountObb(
        manager: StorageManager?,
        rawPath: String?,
        canonicalPath: String?,
        listener: OnObbStateChangeListener?,
    ): Boolean {
        val path = rawPath ?: throw IllegalArgumentException("OBB path is null")
        val source = File(path)
        if (!source.isFile) {
            throw IllegalArgumentException("OBB file does not exist: $path")
        }
        if (mounted.containsKey(path)) {
            notify(listener, path, OnObbStateChangeListener.MOUNTED)
            return true
        }
        val token = Any()
        if (pending.putIfAbsent(path, token) != null) {
            return true
        }
        worker.execute {
            try {
                val mountDir = prepare(source)
                if (pending.remove(path, token)) {
                    mounted[path] = mountDir.absolutePath
                    ArmbatLog.i("Armbat", "guest obb mounted: $path -> ${mountDir.absolutePath}")
                    notify(listener, path, OnObbStateChangeListener.MOUNTED)
                }
            } catch (error: Throwable) {
                if (pending.remove(path, token)) {
                    ArmbatLog.e("Armbat", "guest obb mount failed: $path", error)
                    notify(listener, path, OnObbStateChangeListener.ERROR_COULD_NOT_MOUNT)
                }
            }
        }
        return true
    }

    @JvmStatic
    fun unmountObb(
        manager: StorageManager?,
        rawPath: String?,
        forceUnmount: Boolean,
        listener: OnObbStateChangeListener?,
    ): Boolean {
        val path = rawPath ?: return false
        val hadPending = pending.remove(path) != null
        val hadMounted = mounted.remove(path) != null
        if (!hadPending && !hadMounted) {
            return false
        }
        if (hadMounted) {
            notify(listener, path, OnObbStateChangeListener.UNMOUNTED)
        }
        return true
    }

    private fun prepare(source: File): File {
        val absolute = source.absoluteFile
        val mountDir = File(absolute.parentFile, ".${absolute.name}.mount")
        val stamp = "$STAMP_VERSION:${absolute.length()}:${absolute.lastModified()}"
        val marker = File(mountDir, STAMP_FILE)
        if (mountDir.isDirectory && runCatching { marker.readText() }.getOrNull() == stamp) {
            return mountDir
        }
        if (mountDir.exists() && !mountDir.deleteRecursively()) {
            throw IOException("cannot remove stale OBB mount: $mountDir")
        }
        if (!mountDir.mkdirs()) {
            throw IOException("cannot create OBB mount directory: $mountDir")
        }
        try {
            ObbFat32.extract(absolute, mountDir)
            marker.writeText(stamp)
        } catch (error: Throwable) {
            runCatching { mountDir.deleteRecursively() }
            throw error
        }
        return mountDir
    }

    private fun notify(
        listener: OnObbStateChangeListener?,
        path: String,
        state: Int,
    ) {
        if (listener == null) {
            return
        }
        main.post {
            runCatching { listener.onObbStateChange(path, state) }
                .onFailure { ArmbatLog.e("Armbat", "guest obb state $state: $path", it) }
        }
    }
}
