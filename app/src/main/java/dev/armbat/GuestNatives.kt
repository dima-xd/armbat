package dev.armbat

import android.app.Activity
import android.content.Intent
import android.content.res.AssetManager
import android.os.IBinder
import android.system.Os
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface

import java.io.File
import java.io.IOException
import java.lang.ref.PhantomReference
import java.lang.ref.ReferenceQueue
import java.nio.ByteBuffer

/**
 * The container's native world: the JIT, the guest heap and the archive's ARMv7
 * libraries.
 *
 * The Java part of a guest keeps running on the framework, but everything the
 * archive compiled for armeabi-v7a runs here. Both sides meet at the JNI bridge,
 * which is why the entry points live in one object.
 */
internal object GuestNatives {
    init {
        System.loadLibrary("armbat_jni")
    }

    /**
     * Maps every ARMv7 library of the archive and returns the loader's report.
     * Called before the guest's classes are instantiated: their static
     * initializers expect the libraries to be there. The target SDK the archive
     * was built for goes with it: bionic's linker keeps its legacy behaviour
     * (text relocations, DT_NEEDED repair) for applications targeting API 22 or
     * older, and nothing else tells it which application it is loading for.
     *
     * dataRoot, externalRoot and obbRoot are the guest's folders on the shared
     * storage, the stand-ins for /data/data/<package>,
     * /sdcard/Android/data/<package> and /sdcard/Android/obb/<package>;
     * packageName is the name the archive was built with, and sharedRoot is the
     * folder the guest's own /sdcard names.
     */
    external fun loadArchive(
        apkPath: String,
        cacheDir: String,
        targetSdk: Int,
        dataRoot: String,
        externalRoot: String,
        obbRoot: String,
        packageName: String,
        sharedRoot: String,
    ): String

    /**
     * Binds the archive's Java_* entry points in its ARMv7 libraries to the
     * classes of its Java part. The class loader that defines those classes is
     * the only one that can resolve their names, so it is passed along.
     */
    external fun registerNatives(loader: ClassLoader): String

    /**
     * Answers, instead of running, the native methods of the libraries whose
     * image path, or whose method name, contains one of the given names: one
     * substring per line.
     *
     * For an archive that carries a protection SDK which ends the process from
     * its own code when it does not like the device it runs on. The SDK's Java
     * half cannot tell a check that ran and found nothing from one that never
     * ran, so answering its native methods with zero leaves the archive working
     * and the SDK's engine out of the process. Explicit and per archive: with an
     * empty string nothing changes.
     */
    external fun silence(libraries: String): String

    /**
     * Runs the archive's JNI_OnLoad for the library its Java side is loading
     * through System.loadLibrary, the point where the platform calls it: the
     * entry reads Java state the caller has set up by then (Unity's proxy asks
     * UnityPlayer.currentActivity for the archive's path).
     *
     * Answers the version the archive returned, or -1 when the library has no
     * pending entry. Throws [UnsatisfiedLinkError] when the entry refuses, the
     * way a failed load fails on the platform.
     *
     * Call it holding the [Runtime]'s monitor, as Runtime.loadLibrary0 holds it
     * around findLibrary: [load] takes the same one, so loads run one at a time.
     */
    external fun libraryLoaded(name: String): Int

    /**
     * System.load for the archive's own code.
     *
     * A protector unpacks its stub into the application's data directory and
     * loads it by absolute path. The platform's System.load would hand an ARMv7
     * image to this process's AArch64 linker and fail; the file goes to the
     * guest's linker instead, its JNI_OnLoad runs and its Java_* entry points
     * are bound to the classes of the loader in use.
     *
     * [GuestDex] redirects the guest's System.load calls here.
     */
    @JvmStatic
    fun load(path: String) {
        // Held as Runtime.load0, which this replaces, holds it. System.loadLibrary
        // holds the same monitor, so the two loads cannot deadlock on each other.
        val answer = synchronized(Runtime.getRuntime()) { loadFromPath(path) }
        when (answer) {
            // Taken by the guest's linker.
            null -> Unit
            // Not an ARMv7 image: the platform names that problem precisely.
            "" -> System.load(path)
            else -> throw UnsatisfiedLinkError(answer)
        }
    }

    /**
     * Maps a library the archive wrote after it started. Null when the guest's
     * linker took it; an empty string when the file is not an ARMv7 image and
     * the platform's System.load should answer instead; otherwise the reason
     * the guest's linker refused it.
     */
    private external fun loadFromPath(path: String): String?

    /**
     * The file native code gets for [path]: `/data/data/<package>/lib` leads
     * to the archive's libraries.
     */
    @JvmStatic
    external fun hostPath(path: String): String

    /** A copy of this process's memory at [address], or null when it is not mapped. */
    external fun readMemory(address: Long, size: Int): ByteArray?

    /**
     * Set while the guest Application's attachBaseContext runs.
     *
     * A code protector unpacks and writes its dex there. The platform refuses
     * to load a dex file that carries a write bit, so files created during
     * that call start read-only. The descriptor that creates a file is
     * writable regardless of its mode, and the unpacker skips files that
     * already exist on later launches.
     */
    @Volatile
    private var attaching = false

    @Volatile
    private var savedUmask = -1

    /** The scratch tree the guest Application unpacks into; see `GuestContext`. */
    @Volatile
    var unpackRoot: String? = null

    @JvmStatic
    fun beginAttach() {
        attaching = true
    }

    @JvmStatic
    fun endAttach() {
        attaching = false
        val saved = savedUmask
        if (saved >= 0) {
            savedUmask = -1
            Os.umask(saved)
        }
    }

    /**
     * Where a host image the archive wrote is staged before System.load.
     *
     * The platform's linker only opens paths inside the process's own
     * namespace (/data), and the archive's files tree lives on the shared
     * storage, so a protector's unpacked library sits in a place the linker
     * refuses. It is also writable, which newer platforms warn about and will
     * reject. A copy under the container's cache is inside the namespace and
     * is made read-only before it is opened.
     */
    @Volatile
    var libraryStage: String? = null

    /** A path System.load can open, staging the image when it is outside /data. */
    @JvmStatic
    fun stageLibrary(path: String): String {
        // A protector loads its unpacker from the directory it just filled and
        // then writes the dex it hands to the platform. From here on created
        // files must not carry a write bit; the protector's own directories
        // already exist, so the mask only reaches the unpacked images.
        if (attaching) {
            if (savedUmask < 0) {
                savedUmask = Os.umask(0x92)
            }
            discardStaleImages()
        }
        if (path.startsWith("/data/")) {
            return path
        }
        val source = File(path)
        val root = libraryStage ?: return path
        if (!source.isFile) {
            return path
        }
        val directory = File(root)
        if (!directory.isDirectory && !directory.mkdirs() && !directory.isDirectory) {
            return path
        }
        val target = File(directory, Integer.toHexString(path.hashCode()) + "-" + source.name)
        return try {
            if (!target.isFile || target.length() != source.length() ||
                target.lastModified() != source.lastModified()
            ) {
                target.delete()
                source.copyTo(target, overwrite = true)
                target.setLastModified(source.lastModified())
                target.setReadOnly()
            }
            target.absolutePath
        } catch (error: IOException) {
            ArmbatLog.w("Armbat", "library stage $path: $error")
            path
        }
    }

    /**
     * Deletes code images a previous attach left in the private unpack tree.
     *
     * The unpacker skips a file that already exists, so one written before the
     * mask was in place keeps its write bit and the platform refuses to load
     * it. These are derived artifacts of the unpack, never guest data, and the
     * unpacker rebuilds them.
     */
    private fun discardStaleImages() {
        val root = unpackRoot ?: return
        val directory = File(root)
        if (!directory.isDirectory) {
            return
        }
        directory.walkTopDown().forEach { file ->
            if (file.isFile && (file.name.endsWith(".dex") || file.name.endsWith(".oat"))) {
                file.delete()
            }
        }
    }

    /**
     * Starts the archive's native activity. Mirrors what android.app.NativeActivity
     * does once it has loaded the library: the archive's ANativeActivity_onCreate
     * runs with the container's activity as its Java side.
     */
    external fun create(surface: Surface?)

    /**
     * Prepares the archive's own 64-bit activity, the one the platform would run
     * on a device of this architecture. The library is a real image of this
     * process, not a guest one: [create] maps it, builds the ANativeActivity the
     * platform would have built and calls the entry the archive exports. The
     * asset manager has to carry the archive's APK path, because the activity
     * reads its assets itself; the three roots are the real directories the
     * archive opens its data, save files and expansion files from.
     */
    external fun hostImage(
        library: String,
        assets: AssetManager,
        internalPath: String,
        externalPath: String,
        obbPath: String,
        sdk: Int,
    ): String

    /** The surface exists: the archive's ANativeActivity gets its window. */
    external fun windowCreated(surface: Surface?)

    /** The surface is gone; the archive gets onNativeWindowDestroyed. */
    external fun windowDestroyed()

    /**
     * The surface changed size: the archive gets onNativeWindowResized and then
     * onNativeWindowRedrawNeeded, the pair the platform sends for a surface of
     * a new shape.
     */
    external fun windowResized()

    /** The surface needs a redraw without changing size. */
    external fun windowRedrawNeeded()

    /**
     * The window is active: the archive gets onInputQueueCreated, the way the
     * platform hands a native activity the queue it reads its touches from.
     * The window carries the queue with it; this is for an archive whose window
     * never reaches the container because it installs its own surface.
     */
    external fun inputQueue()

    /**
     * One touch in the archive's own window pixels. A native activity reads
     * input through AInputQueue, not through the view it drew on, so the event
     * is queued there for the archive's own loop to pick up.
     *
     * Answers true when the archive is reading that queue: from then on the
     * touch belongs to it, exactly as on a device, and the Java view tree must
     * not also receive it.
     */
    external fun touch(event: MotionEvent): Boolean

    /**
     * One key in the archive's own window. A native activity reads its keys
     * through AInputQueue, never through the Java activity: the platform's
     * NativeActivity takes its window's input queue, so the view tree and the
     * activity's own dispatchKeyEvent never see a key that the archive's
     * native loop is waiting for.
     *
     * Answers true when the archive is reading that queue, exactly as [touch]
     * does. An archive without a native input loop is an ordinary Java window,
     * and the caller dispatches the key to the activity itself.
     */
    external fun key(event: KeyEvent): Boolean

    /**
     * The archive's own activity object, handed over before onCreate so the
     * native side reaches it through ANativeActivity.clazz, the way the
     * platform does it.
     */
    external fun activity(activity: Any)

    /** Forwards one android.app.Activity lifecycle step to the archive. */
    external fun lifecycle(event: Int)

    /**
     * Initialises the vendor library an archive carries, the way the platform
     * of its own device does before an application's threads start.
     *
     * It is called from a thread of the archive's class loader (see the
     * platform dex), because the library finds its Java half by name through
     * the calling class's loader, and returns the status the library reports:
     * zero when it is ready, anything else when it is not.
     */
    external fun nvsiInit(): Int

    /**
     * Sets the guest Activity's mUiThread, which Activity.attach() normally does.
     * The platform denies this application's classes the reflection that field
     * needs, so native code writes it from a thread without Java frames there.
     */
    external fun setActivityUiThread(activity: Activity, thread: Thread): Boolean

    /**
     * Sets the guest Activity's mParent to the container's activity, the same
     * way and for the same reason as [setActivityUiThread]. The platform hands
     * a child's finish() and startActivityForResult() to its parent, which is
     * how the container keeps both inside the guest.
     */
    external fun setActivityParent(activity: Activity, parent: Activity): Boolean

    /**
     * Reads the result code an archive set before finishing its activity.
     *
     * Activity.mResultCode is hidden from this application's classes by the
     * non-SDK policy, so native code reads it on a thread without Java frames,
     * the same way as [setActivityUiThread]. Returns Activity.RESULT_CANCELED
     * when the field cannot be read.
     */
    external fun activityResultCode(activity: Activity): Int

    /**
     * Reads the result data an archive set before finishing its activity, for
     * the same reason as [activityResultCode]. Returns null when the field is
     * unset or cannot be read.
     */
    external fun activityResultData(activity: Activity): Intent?

    /**
     * Sets Activity.mFinished, which Activity.isFinishing() reads.
     *
     * The framework would set it when finish() is called; the container calls
     * finish() itself, so the field is written from native code instead of
     * reflection denied by the non-SDK policy.
     */
    external fun setActivityFinished(activity: Activity): Boolean

    /**
     * Returns the platform token of the guest's parent activity.
     *
     * Activity.getActivityToken() is hidden from this application by the
     * non-SDK policy, so native code resolves it on a thread without Java
     * frames and invokes it on the caller's thread, as [dispatchActivityResult]
     * does with its dispatcher.
     */
    external fun activityToken(activity: Activity): IBinder?

    /**
     * Reads the platform's IPackageManager handle, the static field an archive
     * of the pre-API-33 era replaces with its own proxy.
     *
     * Returns null when the platform keeps the handle somewhere else.
     */
    external fun activityThreadPackageManager(): Any?

    /**
     * Writes the platform's IPackageManager handle back.
     *
     * The field is hidden from this application's classes, so native code
     * reaches it, the same way and for the same reason as [setActivityParent].
     */
    external fun setActivityThreadPackageManager(manager: Any): Boolean

    /**
     * Delivers a result the platform would have sent to the guest activity.
     *
     * A guest activity is attached by hand and has no ActivityClientRecord, so
     * ActivityThread never routes a result back to it. A permission request is
     * one the container answers itself, and its result has to enter the
     * framework through the activity's own dispatcher, which is what finds the
     * requesting fragment by who-id and calls its onRequestPermissionsResult.
     * The dispatcher is hidden from this application by the non-SDK policy, so
     * native code resolves it without Java frames on the stack and invokes it
     * from the thread that calls this method, which must be the main one. `who`
     * is the framework's result target, prefix included, as the instrumentation
     * received it.
     */
    external fun dispatchActivityResult(
        activity: Activity,
        who: String,
        requestCode: Int,
        resultCode: Int,
        data: Intent?,
    ): Boolean

    /**
     * Presents this process as the archive's own. The kernel answers
     * `/proc/self/cmdline` from the argv strings the process was started with,
     * and guest code reads that file to decide which of its own processes it
     * runs in: an archive whose provider is declared in another process refuses
     * its own callers otherwise. The name is the one the archive's manifest
     * declares, never the container's package.
     */
    external fun setProcessName(name: String): Boolean

    /**
     * Whether this archive may reach the network. The guest's sockets are
     * answered by the container, so a single application can be kept offline
     * while the device stays connected. Call before the guest starts: the
     * kernel reads the choice when it is built.
     */
    external fun network(enabled: Boolean)

    /**
     * Whether the archive's textures are S3TC. The container then decodes them
     * and offers the extension, whatever the phone's GPU supports. Call before
     * the guest starts.
     */
    external fun s3tcTextures(declared: Boolean)

    /** Enables glFrame diagnostics; opt-in, debug only, and may affect performance. */
    external fun frameDiagnostics(enabled: Boolean)

    /**
     * How the finished frame reaches the panel: zero leaves it exactly as the
     * guest drew it, one sharpens it, two runs SMAA over it, three runs the
     * xBRZ corner blend (see GuestImage).
     * Called before the guest starts, because the native side reads it when the
     * guest's context is created.
     *
     * `probePath` is where the run writes down the GL API the guest asked EGL
     * for (see GuestImage.record), so the archive's page can say whether the
     * pass can do anything for it.
     */
    external fun imageEnhance(mode: Int, probePath: String)

    /** Tells native whether the host view downscales the guest surface. */
    external fun imageDownscaled(downscaled: Boolean)

    /** Switches the post-processing pass at the next frame without relaunching. */
    external fun imageMode(mode: Int)

    /** Enables the native frame recorder for the performance overlay. */
    external fun perfOverlay(enabled: Boolean)

    /** Copies the most recent frame timestamps in nanoseconds; returns the count. */
    external fun perfFrames(out: LongArray): Int

    private val directReleases = ReferenceQueue<ByteBuffer>()
    private val directBlocks = HashMap<PhantomReference<ByteBuffer>, Long>()

    /**
     * A direct buffer that lives where the guest's own machine code can see it.
     *
     * A buffer from the Java heap is mirrored into the guest arena on first use,
     * and the mirror only travels back when the guest asks for the address
     * again. An archive that hands the buffer to native code once and keeps
     * writing through that address -- the way a video decoder fills its frame
     * buffer -- writes into the mirror while the framework reads the untouched
     * heap copy: the picture is black although every call succeeded. Allocating
     * inside the arena removes the mirror, so both sides own one block.
     *
     * The release is tied to the buffer's reachability, not to a call the guest
     * may never make: a phantom reference puts the address back once the Java
     * object is gone. Falling back to the framework's allocator keeps an archive
     * working when the arena is full.
     */
    @JvmStatic
    fun allocateDirect(size: Int): ByteBuffer {
        val buffer = nativeAllocateDirect(size) ?: return ByteBuffer.allocateDirect(size)
        val address = nativeAddress(buffer)
        if (address != 0L) {
            synchronized(directBlocks) {
                drainDirectReleases()
                directBlocks[PhantomReference(buffer, directReleases)] = address
            }
        }
        return buffer
    }

    /** Runs the pending releases; the caller holds [directBlocks]. */
    private fun drainDirectReleases() {
        while (true) {
            val reference = directReleases.poll() ?: return
            directBlocks.remove(reference)?.let { nativeReleaseDirect(it) }
        }
    }

    private external fun nativeAllocateDirect(size: Int): ByteBuffer?

    private external fun nativeAddress(buffer: ByteBuffer): Long

    private external fun nativeReleaseDirect(address: Long)
}
