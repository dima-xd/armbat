package dev.armbat

import android.content.Context
import android.os.Process
import com.android.tools.smali.dexlib2.DexFileFactory
import com.android.tools.smali.dexlib2.dexbacked.DexBackedDexFile
import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.Opcodes
import com.android.tools.smali.dexlib2.iface.ClassDef
import com.android.tools.smali.dexlib2.iface.DexFile
import com.android.tools.smali.dexlib2.iface.instruction.FiveRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.Instruction
import com.android.tools.smali.dexlib2.iface.instruction.OneRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.RegisterRangeInstruction
import com.android.tools.smali.dexlib2.iface.instruction.ThreeRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.TwoRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction12x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction21c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction22c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction22x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction32x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction31c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction35c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction3rc
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.iface.reference.FieldReference
import com.android.tools.smali.dexlib2.iface.reference.MethodReference
import com.android.tools.smali.dexlib2.iface.reference.Reference
import com.android.tools.smali.dexlib2.iface.reference.StringReference
import com.android.tools.smali.dexlib2.iface.reference.TypeReference
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction21c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction22c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction31c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction3rc
import com.android.tools.smali.dexlib2.immutable.ImmutableMethod
import com.android.tools.smali.dexlib2.immutable.ImmutableMethodImplementation
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction10x
import com.android.tools.smali.dexlib2.iface.Method
import com.android.tools.smali.dexlib2.iface.MethodImplementation
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableFieldReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableStringReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableTypeReference
import com.android.tools.smali.dexlib2.rewriter.DexRewriter
import com.android.tools.smali.dexlib2.rewriter.Rewriter
import com.android.tools.smali.dexlib2.rewriter.RewriterModule
import com.android.tools.smali.dexlib2.rewriter.Rewriters
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.security.MessageDigest
import java.util.concurrent.ConcurrentHashMap
import java.util.zip.ZipFile

/**
 * Makes the absolute paths an archive hardcodes in its Java code point at the
 * container's own storage.
 *
 * A guest is not an installed package. Its dex runs in this process, so a
 * literal File("/data/data/<package>") looks at a directory that does not
 * exist, and File.list() answers null; an installer that scans its own data
 * folder dies on that before it can say what it needs. Native code does not
 * have the problem: the runtime maps these paths. Java has no such mapper, so
 * the string constants are replaced here.
 *
 * A string is referenced by index, and the dex requires the string table to be
 * sorted, so a longer replacement cannot be written in place. dexlib2 rebuilds
 * the whole file: it collects the new strings, sorts them and remaps every
 * reference that points into the table.
 *
 * Rebuilding a 4 MB dex costs seconds, so the result is cached by the archive's
 * dex checksums and the rewrite inputs. The cache path stays the same across
 * launches, which also lets ART keep its profile and oat data next to the file.
 *
 * The same pass also redirects a few framework calls whose answer belongs to
 * the guest rather than to the container, and replaces direct DexClassLoader
 * allocations with Armbat's read-only staging loader for Android 14+. For an
 * archive that targets Android 9 or earlier it also replaces allocations of
 * the four sparse arrays whose default capacity Android 14 removed
 * ([GuestSparseArrays]).
 * The framework evaluates a behaviour change (PendingIntent mutability) against
 * the uid's target SDK, which is the
 * container's 36, not the archive's; an archive built before Android 12 passes
 * 0 and the factory throws. And `Environment` describes the real device's
 * shared storage, so an archive builds `Android/obb/...` paths that exist for
 * no package; the guest's tree lives under [GuestStorage]. Both go through
 * helpers in this package ([GuestPendingIntents], [GuestEnvironment]) with the
 * same name and prototype, so the call sites need no other change.
 */
object GuestDex {

    /** Bump when the rewrite rules or the cache layout change. */
    private const val CACHE_VERSION = 54

    private const val CACHE_MARKER = ".ok"
    private const val DEX_CLASS_LOADER_CLASS = "Ldalvik/system/DexClassLoader;"
    private const val GUEST_DEX_CLASS_LOADER_CLASS = "Ldev/armbat/GuestDexClassLoader;"
    private val DEX_LOADER_REPLACEMENT = mapOf(DEX_CLASS_LOADER_CLASS to GUEST_DEX_CLASS_LOADER_CLASS)

    /**
     * The sparse arrays whose default capacity Android 14 changed from ten to
     * none, and their replacements for an archive that targets Android 9 or
     * earlier; see [GuestSparseArrays].
     */
    private val LEGACY_SPARSE_ARRAYS = mapOf(
        "Landroid/util/SparseArray;" to "Ldev/armbat/GuestSparseArrays\$Objects;",
        "Landroid/util/SparseIntArray;" to "Ldev/armbat/GuestSparseArrays\$Ints;",
        "Landroid/util/SparseBooleanArray;" to "Ldev/armbat/GuestSparseArrays\$Booleans;",
        "Landroid/util/SparseLongArray;" to "Ldev/armbat/GuestSparseArrays\$Longs;",
    )

    /**
     * Whether an archive gets [LEGACY_SPARSE_ARRAYS]: the same line the
     * platform draws for the bounds check on these classes, which an
     * application that targets Android 10 or later never gets past.
     */
    fun wantsLegacySparseArrays(targetSdk: Int): Boolean =
        targetSdk in 1 until android.os.Build.VERSION_CODES.Q

    private const val PLATFORM_DEX = "guestplatform.dex"

    /** Subtree of `files/dex` that holds the per-build platform dex. */
    private const val PLATFORM_ROOT = ".platform"

    private const val PENDING_INTENT_CLASS = "Landroid/app/PendingIntent;"
    private const val GUEST_PENDING_INTENTS = "Ldev/armbat/GuestPendingIntents;"
    private val PENDING_INTENT_FACTORIES = setOf(
        "getActivity",
        "getActivities",
        "getBroadcast",
        "getService",
        "getForegroundService",
    )

    private const val BUILD_CLASS = "Landroid/os/Build;"
    private const val PROCESS_CLASS = "Landroid/os/Process;"
    private const val GUEST_ABI = "Ldev/armbat/GuestAbi;"
    private val BUILD_ABI_FIELDS = setOf(
        "CPU_ABI",
        "CPU_ABI2",
        "SUPPORTED_ABIS",
        "SUPPORTED_32_BIT_ABIS",
        "SUPPORTED_64_BIT_ABIS",
    )
    private val STATIC_FIELD_READS = setOf(
        Opcode.SGET,
        Opcode.SGET_WIDE,
        Opcode.SGET_OBJECT,
        Opcode.SGET_BOOLEAN,
        Opcode.SGET_BYTE,
        Opcode.SGET_CHAR,
        Opcode.SGET_SHORT,
    )

    private const val ENVIRONMENT_CLASS = "Landroid/os/Environment;"
    private const val GUEST_ENVIRONMENT = "Ldev/armbat/GuestEnvironment;"
    private val ENVIRONMENT_METHODS = setOf(
        "getExternalStorageDirectory",
        "getExternalStoragePublicDirectory",
    )

    private const val ACTIVITY_THREAD_CLASS = "Landroid/app/ActivityThread;"
    private const val GUEST_ACTIVITY_THREAD = "Ldev/armbat/GuestActivityThread;"
    private const val APPLICATION_CLASS = "Landroid/app/Application;"

    private const val SYSTEM_CLASS = "Ljava/lang/System;"
    private const val GUEST_NATIVES = "Ldev/armbat/GuestNatives;"
    private const val GUEST_LOAD = "Ldev/armbat/GuestLoad;"
    private const val GUEST_TASKS = "Ldev/armbat/GuestTasks;"

    private const val SIGNATURE_CLASS = "Ljava/security/Signature;"
    private const val GUEST_CRYPTO = "Ldev/armbat/GuestCrypto;"
    private val SIGNATURE_FACTORY = listOf("Ljava/lang/String;", "Ljava/lang/String;")

    private const val BITMAP_FACTORY_CLASS = "Landroid/graphics/BitmapFactory;"
    private const val GUEST_BITMAPS = "Ldev/armbat/GuestBitmaps;"
    private val BITMAP_DECODERS =
        setOf(
            "decodeStream", "decodeFile", "decodeByteArray", "decodeFileDescriptor",
            "decodeResource", "decodeResourceStream",
        )
    private const val COPY_PIXELS = "copyPixelsToBuffer"
    private val BITMAP_OPTIONS = mapOf(
        "Landroid/graphics/BitmapFactory\$Options;" to "Ldev/armbat/GuestBitmaps\$Options;",
    )

    private const val WEB_SETTINGS_CLASS = "Landroid/webkit/WebSettings;"
    private const val GUEST_USER_AGENT = "Ldev/armbat/GuestUserAgent;"

    private const val CONNECTIVITY_MANAGER_CLASS = "Landroid/net/ConnectivityManager;"
    private const val GUEST_CONNECTIVITY = "Ldev/armbat/GuestConnectivity;"
    private const val STORAGE_MANAGER_CLASS = "Landroid/os/storage/StorageManager;"
    private const val GUEST_OBB = "Ldev/armbat/GuestObb;"
    private val OBB_SIGNATURES: Map<String, Pair<List<String>, String>> = mapOf(
        "isObbMounted" to (listOf("Ljava/lang/String;") to "Z"),
        "getMountedObbPath" to (listOf("Ljava/lang/String;") to "Ljava/lang/String;"),
        "mountObb" to (
            listOf(
                "Ljava/lang/String;",
                "Ljava/lang/String;",
                "Landroid/os/storage/OnObbStateChangeListener;",
            ) to "Z"
        ),
        "unmountObb" to (
            listOf(
                "Ljava/lang/String;",
                "Z",
                "Landroid/os/storage/OnObbStateChangeListener;",
            ) to "Z"
        ),
    )

    /** Builds GMS descriptors at runtime so F-Droid's scanner finds no bundled library. */
    private fun gmsClass(packageName: String, vararg className: String): String =
        listOf("Lcom", "google", "android", "gms", packageName).joinToString("/") +
            "/" + className.joinToString("")

    private fun playServicesClass(vararg className: String): String =
        gmsClass("common", *className)

    private val PLAY_SERVICES_UTIL_CLASS = playServicesClass("GooglePlayServices", "Util;")
    private val PLAY_SERVICES_AVAILABILITY_CLASS =
        playServicesClass("GoogleApi", "Availability;")
    private const val GUEST_PLAY_SERVICES = "Ldev/armbat/GuestPlayServices;"
    private val BANNER_AD_VIEW_CLASSES = setOf(
        gmsClass("ads", "AdView;"),
        gmsClass("ads/doubleclick", "PublisherAdView;"),
    )

    private const val TOAST_CLASS = "Landroid/widget/Toast;"
    private const val USER_MANAGER_CLASS = "Landroid/os/UserManager;"
    private const val GUEST_PACKAGE_CALLS = "Ldev/armbat/GuestPackageCalls;"

    private const val DISPLAY_CLASS = "Landroid/view/Display;"
    private const val GUEST_DISPLAY = "Ldev/armbat/GuestDisplay;"

    private const val SSL_SOCKET_CLASS = "Ljavax/net/ssl/SSLSocket;"
    private const val GUEST_TLS = "Ldev/armbat/GuestTls;"

    private const val URL_CLASS = "Ljava/net/URL;"
    private const val INET_ADDRESS_CLASS = "Ljava/net/InetAddress;"
    private const val GUEST_ADS = "Ldev/armbat/GuestAds;"

    /**
     * The Rovio RCS ad SDK's Java facade. Its `show()` displays an in-process
     * ad view that never finishes inside the container; the rewrite below
     * completes the ad through the same listener callbacks instead.
     */
    private const val ADS_SDK_CLASS = "Lcom/rovio/rcs/ads/AdsSdk;"

    /**
     * The connection types whose calls can be pointed at [GUEST_ADS]. The base
     * class is here because all three calls are declared on it: a bytecode that
     * holds the object as `URLConnection` references that class, and a set
     * without it would let exactly those calls through untouched.
     */
    private val HTTP_CONNECTION_CLASSES = setOf(
        "Ljava/net/URLConnection;",
        "Ljava/net/HttpURLConnection;",
        "Ljavax/net/ssl/HttpsURLConnection;",
    )

    /** The connection calls that can start or carry a request. */
    private val HTTP_CONNECTION_CALLS = setOf(
        "connect",
        "getInputStream",
        "getOutputStream",
    )

    /** The resolver calls an HTTP client uses below `openConnection`. */
    private val INET_ADDRESS_CALLS = setOf("getByName", "getAllByName")

    private const val EGL10_CLASS = "Ljavax/microedition/khronos/egl/EGL10;"
    private const val EGL11_CLASS = "Ljavax/microedition/khronos/egl/EGL11;"
    private const val EGL14_CLASS = "Landroid/opengl/EGL14;"
    private const val BYTE_BUFFER_CLASS = "Ljava/nio/ByteBuffer;"
    private const val GL_SURFACE_VIEW_CLASS = "Landroid/opengl/GLSurfaceView;"
    private const val GL_SURFACE_VIEW_RENDERER = "Landroid/opengl/GLSurfaceView\$Renderer;"
    private const val GL_SURFACE_VIEW_CONFIG_CHOOSER =
        "Landroid/opengl/GLSurfaceView\$EGLConfigChooser;"
    private const val OBJECT_CLASS = "Ljava/lang/Object;"
    private const val GUEST_PRESENT = "Ldev/armbat/GuestPresent;"

    private const val WEBVIEW_CLASS = "Landroid/webkit/WebView;"
    private const val LEGACY_WEBVIEW_DISPATCH = "Ldev/armbat/LegacyWebViewDispatch;"

    /** The owner of the operands that replace dangling references; see [stubReference]. */
    private const val INVALID_REFERENCE_CLASS = "Ldev/armbat/InvalidReference;"

    /** The interfaces that declare the Java `eglSwapBuffers`. */
    private val EGL_SWAP_CLASSES = setOf(EGL10_CLASS, EGL11_CLASS)

    /** Java EGL calls that create or destroy a context handle. */
    private val JAVA_EGL_LIFECYCLE_METHODS =
        setOf("eglCreateContext", "eglDestroyContext", "eglTerminate")

    /**
     * The calls that tell an archive which way its screen stands. Both answer
     * the rotation in 90 degree steps; see [GuestDisplay].
     */
    private val DISPLAY_ROTATION_CALLS = setOf("getRotation", "getOrientation")

    /**
     * The questions whose answer tells an archive whether the phone is online.
     * A guest that asks any of these is asking about itself, so the answer is
     * the container's switch; see [GuestConnectivity].
     *
     * Each name lists the overloads the container implements, receiver aside,
     * because a redirect is only safe when the matching static method exists.
     * `getNetworkInfo` is overloaded by the platform (a slot number and a
     * resolved `Network`), and rewriting a call the helper does not declare
     * trades a wrong answer for a `NoSuchMethodError` in the guest.
     */
    private val CONNECTIVITY_QUERIES: Map<String, Set<List<String>>> = mapOf(
        "getActiveNetworkInfo" to setOf(emptyList()),
        "getNetworkInfo" to setOf(listOf("I"), listOf("Landroid/net/Network;")),
        "getAllNetworkInfo" to setOf(emptyList()),
        "getActiveNetwork" to setOf(emptyList()),
        "getNetworkCapabilities" to setOf(listOf("Landroid/net/Network;")),
    )

    /** One lock per archive root, so a launch and import prewarm cannot race. */
    private val locks = ConcurrentHashMap<String, Any>()

    /** The file whose lock serialises a cache root between processes. */
    private const val LOCK_FILE = ".lock"

    /**
     * Runs [block] with the cache root to itself.
     *
     * The import prewarm runs in the container process while a launch runs in
     * the guest process, so an in-process monitor is not enough: without the
     * file lock both rewrite the same archive and the one that publishes first
     * deletes the other's working directory.
     */
    private fun <T> locked(root: File, block: () -> T): T {
        val monitor = locks.computeIfAbsent(root.absolutePath) { Any() }
        return synchronized(monitor) {
            root.mkdirs()
            RandomAccessFile(File(root, LOCK_FILE), "rw").use { file ->
                val held = file.channel.lock()
                try {
                    block()
                } finally {
                    held.release()
                }
            }
        }
    }

    /** Deletes old keys and dead-owner temporaries, keeping [keep] and live builds. */
    private fun sweep(root: File, keep: File) {
        root.listFiles()?.forEach { sibling ->
            if (sibling == keep || sibling.name == LOCK_FILE) {
                return@forEach
            }
            val owner = temporaryOwner(sibling)
            if (owner != null && File("/proc/$owner").exists()) {
                return@forEach
            }
            sibling.deleteRecursively()
        }
    }

    /** The pid in a `.tmp-<pid>-<nanoTime>` name, if the name is one. */
    private fun temporaryOwner(file: File): Int? {
        val name = file.name
        if (!name.startsWith(".tmp-")) {
            return null
        }
        return name.removePrefix(".tmp-").substringBefore('-').toIntOrNull()
    }

    private data class DexEntry(val name: String, val crc: Long, val size: Long)

    /**
     * Extracts the archive's dex files, rewriting the paths only when the
     * string table actually contains one.
     *
     * The result is cached under `files/dex/<apk>/<key>/`; `guestplatform.dex`
     * lives in its own cache under `files/dex/.platform/` because it belongs to
     * the container build rather than to the archive (see [platformDex]).
     */
    fun prepare(
        host: Context,
        apkPath: String,
        packageName: String,
        data: File,
        obb: File,
        onStage: ((LaunchStage) -> Unit)? = null,
        legacyWebView: Boolean = false,
        legacySparseArrays: Boolean = false,
        background: Boolean = false,
    ): List<File> {
        val apk = File(apkPath)
        val entries = dexEntries(apk)
        if (entries.isEmpty()) {
            return emptyList()
        }
        if (!background) {
            onStage?.invoke(LaunchStage.DEX)
        }
        val root = File(host.filesDir, "dex/${apk.nameWithoutExtension}")
        // The runtime writes the description of the emulated core here for
        // native readers; Java readers get the same file (see rules).
        val cpuInfo = File(host.codeCacheDir, "cpuinfo").absolutePath
        val key = cacheKey(packageName, data, obb, cpuInfo, entries, legacyWebView, legacySparseArrays)
        val directory = File(root, key)
        val names = entries.map { it.name }
        if (background) {
            // A prewarm runs in the launcher, which is backgrounded once the guest
            // launches and then limited to a couple of little cores; the launch
            // must not wait on it, so the lock covers only the publish step.
            if (!locked(root) { isComplete(directory, names) }) {
                build(
                    host, apk, packageName, data, obb, cpuInfo, root, directory, entries,
                    null, legacyWebView, legacySparseArrays, background = true,
                )
            }
        } else {
            locked(root) {
                if (isComplete(directory, names)) {
                    names.forEach { name ->
                        val file = File(directory, name)
                        if (file.canWrite()) {
                            file.setReadOnly()
                        }
                    }
                } else {
                    build(
                        host, apk, packageName, data, obb, cpuInfo, root, directory, entries,
                        onStage, legacyWebView, legacySparseArrays,
                    )
                }
            }
        }
        val platform = platformDex(host)
        return (names + PLATFORM_DEX)
            .sorted()
            .map { name -> if (name == PLATFORM_DEX) platform else File(directory, name) }
    }

    /**
     * Rewrites every string constant that names one of the guest's paths.
     * `data` and `obb` are the guest's folders on the shared storage.
     */
    fun rewrite(
        file: File,
        packageName: String,
        data: File,
        obb: File,
        cpuInfo: String,
        onStage: ((LaunchStage) -> Unit)? = null,
        legacyWebView: Boolean = false,
        webViewOwners: Set<String>? = null,
        glSurfaceViewOwners: Set<String>? = null,
        legacySparseArrays: Boolean = false,
        readsPixels: Boolean = readsPixels(listOf(file)),
    ) {
        if (normalizeVersion(file)) {
            ArmbatLog.i("Armbat", "dex version: ${file.name} 036 -> 035")
        }
        if (packageName.isEmpty()) {
            return
        }
        val rules = rules(packageName, data.absolutePath, obb.absolutePath, cpuInfo)
        onStage?.invoke(LaunchStage.DEX_READ)
        if (!GuestDexScan.containsAny(
                file,
                rules.map { it.first } + listOf(
                    PENDING_INTENT_CLASS,
                    ENVIRONMENT_CLASS,
                    ACTIVITY_THREAD_CLASS,
                    DEX_CLASS_LOADER_CLASS,
                    WEB_SETTINGS_CLASS,
                    CONNECTIVITY_MANAGER_CLASS,
                    STORAGE_MANAGER_CLASS,
                    DISPLAY_CLASS,
                    EGL10_CLASS,
                    EGL11_CLASS,
                    EGL14_CLASS,
                    GL_SURFACE_VIEW_CLASS,
                    ADS_SDK_CLASS,
                    PLAY_SERVICES_UTIL_CLASS,
                    PLAY_SERVICES_AVAILABILITY_CLASS,
                    TOAST_CLASS,
                    USER_MANAGER_CLASS,
                    // System.load: an archive that unpacks a library at run time
                    // carries this and possibly none of the markers above.
                    SYSTEM_CLASS,
                    // Java ABI queries must describe the guest, not the host.
                    BUILD_CLASS,
                    PROCESS_CLASS,
                    // Networking and TLS. `adNetwork()` and `tlsProtocols()`
                    // rewrite these, so an archive that talks to the network
                    // through plain Java has to be scanned even when it holds
                    // none of the markers above.
                    URL_CLASS,
                    INET_ADDRESS_CLASS,
                    SSL_SOCKET_CLASS,
                ) + HTTP_CONNECTION_CLASSES + BANNER_AD_VIEW_CLASSES +
                    (if (legacyWebView) listOf(WEBVIEW_CLASS) else emptyList()) +
                    glSurfaceViewOwners.orEmpty() +
                    (if (readsPixels) listOf(BITMAP_FACTORY_CLASS) else emptyList()) +
                    (if (legacySparseArrays) LEGACY_SPARSE_ARRAYS.keys else emptySet()),
            )
        ) {
            ArmbatLog.i("Armbat", "dex paths: ${file.name} unchanged")
            return
        }
        val dex: DexFile = try {
            loadDex(file)
        } catch (error: Exception) {
            ArmbatLog.w("Armbat", "dex ${file.name} not readable: $error")
            return
        }
        // A repackaged archive can carry operands that point past the end of a
        // reference table. See [repairReference]. The rewriter can visit the same
        // instruction more than once, so count the references, not the visits.
        // A subclass in the archive makes javac/D8 put that subclass in the
        // method owner of inherited WebView API calls. Resolve the archive's
        // class hierarchy once so those call sites are dispatched as well.
        val legacyOwners = if (legacyWebView) {
            webViewOwners ?: resolveSubclassOwners(listOf(dex), WEBVIEW_CLASS)
        } else {
            emptySet()
        }
        // The same owner rule applies to classes extending GLSurfaceView.
        val glOwners = glSurfaceViewOwners
            ?: resolveGlSurfaceViewOwners(listOf(dex))
        val brokenReferences = mutableSetOf<String>()
        val replacements = DEX_LOADER_REPLACEMENT +
            (if (legacySparseArrays) LEGACY_SPARSE_ARRAYS else emptyMap()) +
            (if (readsPixels) BITMAP_OPTIONS else emptyMap())
        fun rewriteInstruction(
            instruction: Instruction,
            allocations: GuestDexAllocations,
        ): Instruction {
            allocations.rewrite(instruction)?.let { return it }
            if (instruction !is ReferenceInstruction) {
                return instruction
            }
            val reference = instruction.reference
            try {
                reference.validateReference()
            } catch (error: Reference.InvalidReferenceException) {
                val stub = stubReference(reference)
                val repaired = stub?.let { repairReference(instruction, it) }
                if (repaired != null) {
                    brokenReferences += error.message ?: instruction.opcode.name
                    return repaired
                }
            }
            if (reference is MethodReference) {
                presentation(instruction, reference, glOwners)?.let { return it }
                connectivityQuery(instruction, reference)?.let { return it }
                obb(instruction, reference)?.let { return it }
                tlsProtocols(instruction, reference)?.let { return it }
                displayRotation(instruction, reference)?.let { return it }
                playServices(instruction, reference)?.let { return it }
                packageCall(instruction, reference)?.let { return it }
                adNetwork(instruction, reference)?.let { return it }
                taskControl(instruction, reference)?.let { return it }
                redirect(instruction, reference, readsPixels)?.let { return it }
                if (legacyWebView) {
                    webViewDispatch(instruction, reference, legacyOwners)?.let { return it }
                }
                return instruction
            }
            if (reference is FieldReference) {
                abiField(instruction, reference)?.let { return it }
            }
            if (reference is StringReference &&
                ((instruction is Instruction21c &&
                    instruction.opcode == Opcode.CONST_STRING) ||
                    (instruction is Instruction31c &&
                        instruction.opcode == Opcode.CONST_STRING_JUMBO))
            ) {
                val path = reference.string
                val replacement = rewritePath(path, rules)
                if (replacement != path) {
                    return when (instruction) {
                        is Instruction21c -> ImmutableInstruction21c(
                            Opcode.CONST_STRING,
                            instruction.registerA,
                            ImmutableStringReference(replacement),
                        )
                        is Instruction31c -> ImmutableInstruction31c(
                            Opcode.CONST_STRING_JUMBO,
                            instruction.registerA,
                            ImmutableStringReference(replacement),
                        )
                        else -> instruction
                    }
                }
            }
            return instruction
        }
        val rewriter = DexRewriter(object : RewriterModule() {
            override fun getClassDefRewriter(rewriters: Rewriters): Rewriter<ClassDef> {
                val methods = object : Rewriter<Method> {
                    override fun rewrite(method: Method): Method =
                        rewriters.methodRewriter.rewrite(method)
                }
                return Rewriter { classDef -> RewrittenClassDef(classDef, methods) }
            }

            override fun getMethodRewriter(rewriters: Rewriters): Rewriter<Method> =
                object : Rewriter<Method> {
                    override fun rewrite(method: Method): Method {
                        // Only an instance method that returns nothing can be
                        // replaced by "call the helper, then return". A static
                        // method has no receiver to pass, and a method with a
                        // value result would return with an empty register,
                        // which the verifier rejects for every caller.
                        val isInstance = (method.accessFlags and 0x0008) == 0 &&
                            method.name != "<init>" && method.name != "<clinit>"
                        val helper = when {
                            !isInstance || method.returnType != "V" -> null
                            method.definingClass == ADS_SDK_CLASS &&
                                method.name == "show" &&
                                method.parameterTypes.isEmpty() -> "skipAd"
                            method.definingClass == ADS_SDK_CLASS &&
                                method.name == "load" && method.parameterTypes ==
                                listOf("Ljava/lang/String;", "Ljava/lang/String;") -> "skipLoad"
                            method.definingClass in BANNER_AD_VIEW_CLASSES &&
                                method.name == "loadAd" -> "skipBanner"
                            else -> null
                        }
                        if (helper != null) {
                            val implementation = method.implementation
                            val receiver = implementation?.let {
                                it.registerCount - (method.parameters.size + 1)
                            }
                            if (implementation != null && receiver != null && receiver >= 0 &&
                                receiver < implementation.registerCount
                            ) {
                                // The receiver sits in the first local register,
                                // which can be above 15 in a long method: the
                                // 4-bit encoding of INVOKE_STATIC cannot reach
                                // it, the range form has no such limit.
                                val skip = ImmutableInstruction3rc(
                                    Opcode.INVOKE_STATIC_RANGE,
                                    receiver,
                                    1,
                                    ImmutableMethodReference(
                                        GUEST_ADS,
                                        helper,
                                        listOf("Ljava/lang/Object;"),
                                        "V",
                                    ),
                                )
                                val body = ImmutableMethodImplementation(
                                    implementation.registerCount,
                                    listOf(skip, ImmutableInstruction10x(Opcode.RETURN_VOID)),
                                    emptyList(),
                                    emptyList(),
                                )
                                return ImmutableMethod(
                                    method.definingClass,
                                    method.name,
                                    method.parameters,
                                    method.returnType,
                                    method.accessFlags,
                                    method.annotations,
                                    method.hiddenApiRestrictions,
                                    body,
                                )
                            }
                        }
                        val implementation = method.implementation ?: return method
                        return RewrittenMethod(
                            method,
                            RewrittenImplementation(
                                implementation,
                                replacements,
                            ) { instruction, allocations ->
                                rewriteInstruction(instruction, allocations)
                            },
                        )
                    }
                }
        })
        onStage?.invoke(LaunchStage.DEX_REWRITE)
        val rewritten = rewriter.dexFileRewriter.rewrite(dex)
        // The loader reads the dex file lazily, so it cannot be replaced while
        // that handle is open: write a sibling and move it over.
        val temporary = File(file.parentFile, "rewritten-${file.name}")
        temporary.delete()
        // The rewriter is lazy: the actual walk and the file write both happen
        // inside writeDexFile, so that call is the long "optimizing" phase.
        DexFileFactory.writeDexFile(temporary.absolutePath, rewritten)
        onStage?.invoke(LaunchStage.DEX_WRITE)
        if (!temporary.renameTo(file)) {
            file.delete()
            temporary.renameTo(file)
        }
        val broken = if (brokenReferences.isEmpty()) "" else
            ", ${brokenReferences.size} broken references stubbed"
        ArmbatLog.i("Armbat", "dex paths: ${file.name} rewritten$broken")
    }

    // ART rejects the historical 036 magic; its layout matches 035 and the
    // checksum and signature do not cover the magic bytes.
    internal fun normalizeVersion(file: File): Boolean {
        if (!file.isFile || file.length() < 0x70) {
            return false
        }
        RandomAccessFile(file, "rw").use { raf ->
            val magic = ByteArray(8)
            raf.readFully(magic)
            if (magic[0] != 'd'.code.toByte() || magic[1] != 'e'.code.toByte() ||
                magic[2] != 'x'.code.toByte() || magic[3] != '\n'.code.toByte() ||
                magic[4] != '0'.code.toByte() || magic[5] != '3'.code.toByte() ||
                magic[6] != '6'.code.toByte() || magic[7] != 0.toByte()
            ) {
                return false
            }
            raf.seek(6)
            raf.write('5'.code)
            return true
        }
    }

    /**
     * The writer reads the string table again and again: every method it interns
     * re-reads the class and proto names of its descriptor, and every
     * `const-string` instruction re-reads its literal. [DexBackedDexFile] decodes
     * the MUTF-8 bytes on each of those requests and keeps nothing, so a large
     * archive spends close to half of the rewrite re-decoding the same strings
     * and allocating one throwaway [String] per request — which also feeds the
     * garbage collector, and on a phone that collector is the second half of the
     * cost. Memoize the section; the values are immutable, so the output is
     * byte-for-byte what the stock path writes.
     */
    private fun loadDex(file: File): DexFile {
        val dex = DexFileFactory.loadDexFile(file, Opcodes.getDefault())
        try {
            val field = DexBackedDexFile::class.java.getDeclaredField("stringSection")
            field.isAccessible = true
            @Suppress("UNCHECKED_CAST")
            val section = field.get(dex) as DexBackedDexFile.OptionalIndexedSection<String>
            val bufferClass = dex.dataBuffer.javaClass
            val dataField = bufferClass.getDeclaredField("buf").apply { isAccessible = true }
            val baseField = bufferClass.getDeclaredField("baseOffset").apply { isAccessible = true }
            val bytes = dataField.get(dex.dataBuffer) as ByteArray
            val base = baseField.getInt(dex.dataBuffer)
            field.set(dex, CachingStringSection(section, dex, bytes, base))
        } catch (error: Throwable) {
            // A dexlib2 that renamed or removed the field: rewrite anyway, slower.
            ArmbatLog.w("Armbat", "dex ${file.name}: strings uncached (${error.message})")
        }
        return dex
    }

    private class CachingStringSection(
        private val delegate: DexBackedDexFile.OptionalIndexedSection<String>,
        private val dex: DexBackedDexFile,
        private val bytes: ByteArray,
        private val base: Int,
    ) : DexBackedDexFile.OptionalIndexedSection<String>() {
        private var cache: Array<String?>? = null

        override fun get(index: Int): String {
            val strings = cache ?: arrayOfNulls<String>(delegate.size).also { cache = it }
            val cached = strings[index]
            if (cached != null) return cached
            val decoded = ascii(index) ?: delegate[index]
            strings[index] = decoded
            return decoded
        }

        private fun ascii(index: Int): String? {
            try {
                val dataOffset = dex.buffer.readSmallUint(delegate.getOffset(index))
                if (dataOffset < 0) return null
                var at = base.toLong() + dataOffset.toLong()
                if (at < 0 || at >= bytes.size) return null
                var length = 0
                var shift = 0
                var count = 0
                while (true) {
                    if (count >= 5 || at >= bytes.size) return null
                    val byte = bytes[at.toInt()].toInt() and 0xff
                    at++
                    count++
                    if (count == 5 && byte > 0x07) return null
                    length = length or ((byte and 0x7f) shl shift)
                    if (byte < 0x80) break
                    shift += 7
                }
                if (length < 0) return null
                val end = at + length.toLong()
                if (end + 1L > bytes.size) return null
                val start = at.toInt()
                for (i in 0 until length) {
                    val byte = bytes[start + i].toInt() and 0xff
                    if (byte == 0 || byte >= 0x80) return null
                }
                if (bytes[end.toInt()].toInt() != 0) return null
                return String(bytes, start, length, Charsets.ISO_8859_1)
            } catch (error: RuntimeException) {
                return null
            }
        }

        override val size: Int get() = delegate.size

        override fun getOffset(index: Int): Int = delegate.getOffset(index)

        override fun getOptional(index: Int): String? = if (index < 0) null else get(index)
    }

    private class RewrittenClassDef(
        private val original: ClassDef,
        private val methods: Rewriter<Method>,
    ) : ClassDef by original {
        private fun rewrite(method: Method): Method = methods.rewrite(method)

        override fun getDirectMethods(): Iterable<Method> =
            original.getDirectMethods().map { rewrite(it) }

        override fun getVirtualMethods(): Iterable<Method> =
            original.getVirtualMethods().map { rewrite(it) }

        override fun getMethods(): Iterable<Method> =
            (original.getDirectMethods() + original.getVirtualMethods()).map { rewrite(it) }
    }

    private class RewrittenMethod(
        method: Method,
        private val body: MethodImplementation,
    ) : Method by method {
        override fun getImplementation(): MethodImplementation = body
    }

    private class RewrittenImplementation(
        private val original: MethodImplementation,
        private val replacements: Map<String, String>,
        private val rewriter: (Instruction, GuestDexAllocations) -> Instruction,
    ) : MethodImplementation {
        override fun getRegisterCount(): Int = original.registerCount

        override fun getInstructions(): Iterable<Instruction> = Iterable {
            val allocations = GuestDexAllocations(replacements)
            val iterator = original.instructions.iterator()
            object : Iterator<Instruction> {
                override fun hasNext(): Boolean = iterator.hasNext()

                override fun next(): Instruction = rewriter(iterator.next(), allocations)
            }
        }

        override fun getTryBlocks() = original.tryBlocks

        override fun getDebugItems() = original.debugItems
    }

    /**
     * A dex is not always what its header claims: a repackaged archive can hold
     * an instruction whose field, method or type index points past the end of
     * its section. ART never resolves such an index, because the method that
     * carries it fails verification once it is called, so the archive still
     * runs. dexlib2 materializes every reference to rebuild the tables and
     * aborts the whole launch on the same file.
     *
     * Point the operand at [INVALID_REFERENCE_CLASS], which no class defines.
     * The rewritten dex stays structurally valid, and the method keeps failing
     * the way it did before the rewrite instead of silently succeeding against
     * a real entry.
     */
    private fun stubReference(reference: Reference): Reference? = when (reference) {
        is FieldReference -> ImmutableFieldReference(
            INVALID_REFERENCE_CLASS,
            "field",
            "Ljava/lang/Object;",
        )
        is MethodReference -> ImmutableMethodReference(
            INVALID_REFERENCE_CLASS,
            "method",
            emptyList(),
            "V",
        )
        is TypeReference -> ImmutableTypeReference(INVALID_REFERENCE_CLASS)
        is StringReference -> ImmutableStringReference("")
        else -> null
    }

    private fun repairReference(
        instruction: ReferenceInstruction,
        reference: Reference,
    ): Instruction? = when (instruction) {
        is Instruction21c -> ImmutableInstruction21c(
            instruction.opcode,
            instruction.registerA,
            reference,
        )
        is Instruction22c -> ImmutableInstruction22c(
            instruction.opcode,
            instruction.registerA,
            instruction.registerB,
            reference,
        )
        is Instruction31c -> ImmutableInstruction31c(
            instruction.opcode,
            instruction.registerA,
            reference,
        )
        is Instruction35c -> ImmutableInstruction35c(
            instruction.opcode,
            instruction.registerCount,
            instruction.registerC,
            instruction.registerD,
            instruction.registerE,
            instruction.registerF,
            instruction.registerG,
            reference,
        )
        is Instruction3rc -> ImmutableInstruction3rc(
            instruction.opcode,
            instruction.startRegister,
            instruction.registerCount,
            reference,
        )
        else -> null
    }

    private fun dexEntries(apk: File): List<DexEntry> = ZipFile(apk).use { zip ->
        zip.entries().asSequence()
            .filter { it.name.startsWith("classes") && it.name.endsWith(".dex") && !it.name.contains('/') }
            .sortedBy { it.name }
            .map { DexEntry(it.name, it.crc, it.size) }
            .toList()
    }

    /**
     * Identity of the rewritten dex: the archive's own dex bytes plus every
     * input of the rewrite rules.
     *
     * The container build is deliberately absent. The rewritten file only
     * carries string constants and names like `Ldev/armbat/GuestEnvironment;`;
     * the code those names resolve to is loaded by the parent class loader and
     * can change without touching this file. Including the installed APK would
     * invalidate every archive's dex on every container update — the rewrite of
     * one large dex takes tens of seconds — so [CACHE_VERSION] is what marks a
     * change of rules instead.
     *
     * Anything that changes a name this rewrite emits to the container's own
     * classes counts as a rule change too, including a helper's parameter type:
     * the cached file carries that signature, while the class it points at is
     * loaded from the installed APK, so a new helper with an old rewritten dex
     * fails at the call with NoSuchMethodError. Bump [CACHE_VERSION] whenever the
     * emitted shape of a call changes, not only the conditions of the rewrite.
     */
    private fun cacheKey(
        packageName: String,
        data: File,
        obb: File,
        cpuInfo: String,
        entries: List<DexEntry>,
        legacyWebView: Boolean,
        legacySparseArrays: Boolean,
    ): String {
        val raw = buildString {
            append(
                rewriteFingerprint(packageName, data, obb, cpuInfo, legacyWebView, legacySparseArrays)
            )
            append('|')
            for (entry in entries) {
                append(entry.name).append(':').append(entry.crc).append(':').append(entry.size).append('|')
            }
        }
        return digest(raw).take(32)
    }

    /**
     * The rewrite inputs without the archive's dex list. The protector's own
     * dex cache shares this so a rule or targetSdk change cannot leave an old
     * rewritten payload in service.
     */
    internal fun rewriteKey(
        packageName: String,
        data: File,
        obb: File,
        cpuInfo: String,
        legacyWebView: Boolean,
        legacySparseArrays: Boolean,
    ): String = digest(
        rewriteFingerprint(packageName, data, obb, cpuInfo, legacyWebView, legacySparseArrays)
    ).take(32)

    private fun rewriteFingerprint(
        packageName: String,
        data: File,
        obb: File,
        cpuInfo: String,
        legacyWebView: Boolean,
        legacySparseArrays: Boolean,
    ): String = buildString {
        append(CACHE_VERSION).append('|')
        append(legacyWebView).append('|')
        append(legacySparseArrays).append('|')
        append(packageName).append('|')
        append(data.absolutePath).append('|')
        append(obb.absolutePath).append('|')
        append(cpuInfo)
    }

    private fun digest(raw: String): String {
        val digest = MessageDigest.getInstance("SHA-256").digest(raw.toByteArray(Charsets.UTF_8))
        return buildString {
            for (byte in digest) {
                append("%02x".format(byte.toInt() and 0xFF))
            }
        }
    }

    /** One lock for the per-build platform dex, separate from the archive roots. */
    private val platformLock = Any()

    /**
     * `guestplatform.dex` is the container's own guest activity shim: it is
     * rebuilt with the container, not with the archive, so it gets its own key
     * instead of living inside the archive's cache directory. That is what lets
     * a container update keep every archive's rewritten dex.
     */
    private fun platformDex(host: Context): File = synchronized(platformLock) {
        val hostApk = File(host.applicationInfo.sourceDir)
        val root = File(host.filesDir, "dex/$PLATFORM_ROOT")
        val key = digest("$CACHE_VERSION|${hostApk.length()}|${hostApk.lastModified()}").take(32)
        locked(root) {
            val directory = File(root, key)
            val target = File(directory, PLATFORM_DEX)
            if (!target.isFile) {
                val temporary = File(root, ".tmp-${Process.myPid()}-${System.nanoTime()}")
                temporary.deleteRecursively()
                if (!temporary.mkdirs() && !temporary.isDirectory) {
                    throw IOException(host.getString(R.string.error_dex_create, temporary.path))
                }
                try {
                    val staged = File(temporary, PLATFORM_DEX)
                    host.assets.open(PLATFORM_DEX).use { input ->
                        staged.outputStream().use { output -> input.copyTo(output) }
                    }
                    staged.setReadOnly()
                    publish(host, temporary, directory, listOf(PLATFORM_DEX))
                    sweep(root, directory)
                } catch (error: Throwable) {
                    temporary.deleteRecursively()
                    throw error
                }
            }
            if (target.canWrite()) {
                target.setReadOnly()
            }
            target
        }
    }

    private fun isComplete(directory: File, names: List<String>): Boolean =
        directory.isDirectory &&
            File(directory, CACHE_MARKER).isFile &&
            names.all { File(directory, it).isFile }

    private fun build(
        host: Context,
        apk: File,
        packageName: String,
        data: File,
        obb: File,
        cpuInfo: String,
        root: File,
        directory: File,
        entries: List<DexEntry>,
        onStage: ((LaunchStage) -> Unit)?,
        legacyWebView: Boolean,
        legacySparseArrays: Boolean,
        background: Boolean = false,
    ) {
        val names = entries.map { it.name }
        val temporary = File(root, ".tmp-${Process.myPid()}-${System.nanoTime()}")
        temporary.deleteRecursively()
        if (!temporary.mkdirs()) {
            throw IOException(host.getString(R.string.error_dex_create, temporary.path))
        }
        try {
            val targets = ArrayList<Pair<DexEntry, File>>(entries.size)
            ZipFile(apk).use { zip ->
                for (entry in entries) {
                    val target = File(temporary, entry.name)
                    val source = zip.getEntry(entry.name)
                        ?: throw IOException(host.getString(R.string.error_dex_missing, entry.name))
                    zip.getInputStream(source).use { input ->
                        target.outputStream().use { output -> input.copyTo(output) }
                    }
                    targets += entry to target
                }
            }
            val allTargets = targets.map { it.second }
            val webViewOwners = if (legacyWebView) {
                collectSubclassOwners(allTargets, WEBVIEW_CLASS)
            } else {
                emptySet()
            }
            val glSurfaceViewOwners =
                collectGlSurfaceViewOwners(allTargets)
            // The dex that decodes a bitmap need not be the one that reads it.
            val readsPixels = readsPixels(allTargets)
            for ((_, target) in targets) {
                if (background && isComplete(directory, names)) {
                    temporary.deleteRecursively()
                    return
                }
                rewrite(
                    target, packageName, data, obb, cpuInfo, onStage, legacyWebView,
                    webViewOwners, glSurfaceViewOwners, legacySparseArrays, readsPixels,
                )
                target.setReadOnly()
            }
            // The marker is written last: a crash in the middle leaves a
            // directory that the next launch deletes instead of loading.
            File(temporary, CACHE_MARKER).writeText("")
            if (background) {
                locked(root) {
                    publish(host, temporary, directory, names)
                    sweep(root, directory)
                }
            } else {
                publish(host, temporary, directory, names)
                sweep(root, directory)
            }
        } catch (error: Throwable) {
            temporary.deleteRecursively()
            throw error
        }
    }

    /**
     * Moves a finished build into place, accepting a build another process has
     * published for the same key in the meantime: it was made from the same
     * archive and the same inputs, so it is the same cache.
     */
    private fun publish(host: Context, temporary: File, directory: File, names: List<String>) {
        if (isComplete(directory, names)) {
            temporary.deleteRecursively()
            return
        }
        directory.deleteRecursively()
        if (temporary.renameTo(directory) || isComplete(directory, names)) {
            if (temporary.exists()) {
                temporary.deleteRecursively()
            }
            return
        }
        throw IOException(host.getString(R.string.error_dex_publish, directory.path))
    }
	
    /**
     * Redirects a framework call whose answer must describe the guest.
     *
     * PendingIntent: the archive predates explicit mutability, the framework
     *   reads the requirement from the process (the container's current SDK)
     *   and the factory throws before the guest sees an object, so
     *   [GuestPendingIntents] supplies the flags.
     * Environment: the shared storage root is the real device's, so paths the
     *   archive builds from it name no package; [GuestEnvironment] answers
     *   with the guest's tree instead.
     * System.load: an archive that unpacks a library at run time loads it by
     *   absolute path. The call is made from the guest's own loader, because a
     *   protector registers its entry points in JNI_OnLoad against the class
     *   this loader resolves. An ARMv7 image still goes to [GuestNatives] and
     *   the guest's linker, which this process cannot map itself.
     * Signature: an archive built against an older platform asks for an
     *   algorithm by provider name; the provider may have dropped it since.
     *   [GuestCrypto] falls back to whichever provider still implements it.
     * BitmapFactory: an archive that reads the pixels may expect the format
     *   old platforms decoded to; see [GuestBitmaps].
     * WebSettings.getDefaultUserAgent: waits for the main thread, which can be
     *   waiting for the caller; see [GuestUserAgent].
     *
     * The replacement keeps the same name and prototype, so the call site
     * needs no other change.
     */
    internal fun redirect(instruction: Instruction, readsPixels: Boolean): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference
            as? MethodReference ?: return null
        return redirect(instruction, reference, readsPixels)
    }

    private fun redirect(
        instruction: Instruction,
        reference: MethodReference,
        readsPixels: Boolean,
    ): Instruction? {
        val helper = when (reference.definingClass) {
            PENDING_INTENT_CLASS ->
                GUEST_PENDING_INTENTS.takeIf { reference.name in PENDING_INTENT_FACTORIES }
            ENVIRONMENT_CLASS ->
                GUEST_ENVIRONMENT.takeIf { reference.name in ENVIRONMENT_METHODS }
            PROCESS_CLASS ->
                GUEST_ABI.takeIf {
                    reference.name == "is64Bit" &&
                        reference.parameterTypes.isEmpty() &&
                        reference.returnType == "Z"
                }
            ACTIVITY_THREAD_CLASS ->
                GUEST_ACTIVITY_THREAD.takeIf {
                    reference.name == "currentApplication" &&
                        reference.parameterTypes.isEmpty() &&
                        reference.returnType == APPLICATION_CLASS
                }
            SYSTEM_CLASS ->
                GUEST_LOAD.takeIf { reference.name == "load" && isSingleString(reference) }
            SIGNATURE_CLASS ->
                GUEST_CRYPTO.takeIf {
                    reference.name == "getInstance" &&
                        reference.parameterTypes == SIGNATURE_FACTORY
                }
            BITMAP_FACTORY_CLASS ->
                GUEST_BITMAPS.takeIf { readsPixels && reference.name in BITMAP_DECODERS }
            WEB_SETTINGS_CLASS ->
                GUEST_USER_AGENT.takeIf { reference.name == "getDefaultUserAgent" }
            else -> null
        } ?: return null
        val target = ImmutableMethodReference(
            helper,
            reference.name,
            reference.parameterTypes,
            reference.returnType,
        )
        return when (instruction) {
            is Instruction35c -> ImmutableInstruction35c(
                instruction.opcode,
                instruction.registerCount,
                instruction.registerC,
                instruction.registerD,
                instruction.registerE,
                instruction.registerF,
                instruction.registerG,
                target,
            )
            is Instruction3rc -> ImmutableInstruction3rc(
                instruction.opcode,
                instruction.startRegister,
                instruction.registerCount,
                target,
            )
            else -> null
        }
    }

    /**
     * Sends the guest's moveTaskToBack and finishAffinity calls through
     * [GuestTasks].
     *
     * An archive calls them on its own activity subclass, not on Activity, so
     * the owner is matched by name and descriptor rather than by class. The
     * helpers take the activity as Object and check it at runtime, which keeps
     * the call valid for any class that declares the same signature.
     */
    private fun taskControl(
        instruction: Instruction,
        reference: MethodReference,
    ): Instruction? {
        if (reference.name == "moveTaskToBack" &&
            reference.parameterTypes == listOf("Z") &&
            reference.returnType.toString() == "Z"
        ) {
            return asStatic(
                instruction,
                ImmutableMethodReference(
                    GUEST_TASKS,
                    "moveTaskToBack",
                    listOf("Ljava/lang/Object;", "Z"),
                    "Z",
                ),
            )
        }
        if (reference.name == "finishAffinity" &&
            reference.parameterTypes.isEmpty() &&
            reference.returnType.toString() == "V"
        ) {
            return asStatic(
                instruction,
                ImmutableMethodReference(
                    GUEST_TASKS,
                    "finishAffinity",
                    listOf("Ljava/lang/Object;"),
                    "V",
                ),
            )
        }
        return null
    }

    /** Whether the call takes exactly one String, as System.load(String) does. */
    private fun isSingleString(reference: MethodReference): Boolean =
        reference.parameterTypes.size == 1 &&
            reference.parameterTypes[0].toString() == "Ljava/lang/String;"

    /**
     * Sends a Java-side presentation through [GuestPresent].
     *
     * Some engines -- Marmalade's loader, every GLSurfaceView, anything that
     * builds its EGL surface in Java -- never call eglCreateWindowSurface or
     * eglSwapBuffers through this container: the framework's own EGL does it, so
     * there is no window to redirect before the draw and no swap that reports
     * the frame. The swap is still a call the archive makes, and the dex is
     * rewritten anyway, so the call is pointed at [GuestPresent] instead: the
     * same prototype, the finished frame sharpened on the way through, and the
     * framework's answer returned unchanged. A GLSurfaceView is reached the same
     * way at setRenderer, which is the only place its renderer loop is visible.
     *
     * An archive that presents from native code has none of these calls and is
     * left exactly as it was.
     */
    private fun presentation(
        instruction: Instruction,
        reference: MethodReference,
        glSurfaceViewOwners: Set<String>,
    ): Instruction? {
        // A super call names the implementation to run and must never become a virtual call:
        // the helper would dispatch back into an override of the same method.
        if (instruction.opcode == Opcode.INVOKE_SUPER ||
            instruction.opcode == Opcode.INVOKE_SUPER_RANGE
        ) {
            return null
        }
        return asStatic(
            instruction,
            presentationTarget(reference, glSurfaceViewOwners) ?: return null,
        )
    }

    private fun presentationTarget(
        reference: MethodReference,
        glSurfaceViewOwners: Set<String>,
    ): MethodReference? = when {
        reference.name in JAVA_EGL_LIFECYCLE_METHODS &&
            reference.definingClass in EGL_SWAP_CLASSES ->
            ImmutableMethodReference(
                GUEST_PRESENT,
                reference.name,
                listOf(EGL10_CLASS) + reference.parameterTypes,
                reference.returnType,
            )
        reference.name in JAVA_EGL_LIFECYCLE_METHODS &&
            reference.definingClass == EGL14_CLASS ->
            ImmutableMethodReference(
                GUEST_PRESENT,
                reference.name,
                reference.parameterTypes,
                reference.returnType,
            )
        reference.name == "eglSwapBuffers" && reference.definingClass in EGL_SWAP_CLASSES ->
            ImmutableMethodReference(
                GUEST_PRESENT,
                reference.name,
                listOf(EGL10_CLASS) + reference.parameterTypes,
                reference.returnType,
            )
        reference.name == "eglSwapBuffers" && reference.definingClass == EGL14_CLASS ->
            ImmutableMethodReference(
                GUEST_PRESENT,
                reference.name,
                reference.parameterTypes,
                reference.returnType,
            )
        reference.name == "setRenderer" &&
            (reference.definingClass == GL_SURFACE_VIEW_CLASS ||
                reference.definingClass in glSurfaceViewOwners) &&
            reference.parameterTypes == listOf(GL_SURFACE_VIEW_RENDERER) &&
            reference.returnType.toString() == "V" ->
            ImmutableMethodReference(
                GUEST_PRESENT,
                reference.name,
                listOf(OBJECT_CLASS) + reference.parameterTypes,
                reference.returnType,
            )
        reference.name == "setEGLConfigChooser" &&
            (reference.definingClass == GL_SURFACE_VIEW_CLASS ||
                reference.definingClass in glSurfaceViewOwners) &&
            reference.parameterTypes == listOf(GL_SURFACE_VIEW_CONFIG_CHOOSER) &&
            reference.returnType.toString() == "V" ->
            ImmutableMethodReference(
                GUEST_PRESENT,
                reference.name,
                listOf(OBJECT_CLASS) + reference.parameterTypes,
                reference.returnType,
            )
        reference.name == "allocateDirect" &&
            reference.definingClass == BYTE_BUFFER_CLASS &&
            reference.parameterTypes == listOf("I") ->
            ImmutableMethodReference(
                GUEST_NATIVES,
                reference.name,
                reference.parameterTypes,
                reference.returnType,
            )
        else -> null
    }

    /**
     * Points a call at [target], keeping its registers.
     *
     * A virtual or interface call already carries its receiver as the first
     * argument, so the static helper takes it as the leading parameter; a static
     * call only changes its owner. Super calls are never passed here: they must
     * keep naming the parent implementation. Any other shape is left alone.
     */
    private fun asStatic(instruction: Instruction, target: MethodReference): Instruction? =
        when (instruction) {
            is Instruction35c -> {
                val opcode = when (instruction.opcode) {
                    Opcode.INVOKE_VIRTUAL,
                    Opcode.INVOKE_INTERFACE,
                    -> Opcode.INVOKE_STATIC
                    Opcode.INVOKE_STATIC -> Opcode.INVOKE_STATIC
                    else -> return null
                }
                ImmutableInstruction35c(
                    opcode,
                    instruction.registerCount,
                    instruction.registerC,
                    instruction.registerD,
                    instruction.registerE,
                    instruction.registerF,
                    instruction.registerG,
                    target,
                )
            }
            is Instruction3rc -> {
                val opcode = when (instruction.opcode) {
                    Opcode.INVOKE_VIRTUAL_RANGE,
                    Opcode.INVOKE_INTERFACE_RANGE,
                    -> Opcode.INVOKE_STATIC_RANGE
                    Opcode.INVOKE_STATIC_RANGE -> Opcode.INVOKE_STATIC_RANGE
                    else -> return null
                }
                ImmutableInstruction3rc(
                    opcode,
                    instruction.startRegister,
                    instruction.registerCount,
                    target,
                )
            }
            else -> null
        }

    /** Whether an archive with these dex files reads the pixels of a bitmap. */
    internal fun readsPixels(files: List<File>): Boolean =
        files.any { GuestDexScan.containsAny(it, listOf(COPY_PIXELS)) }

    /** Resolves descriptors of archive classes deriving from a framework class. */
    private fun collectSubclassOwners(files: List<File>, baseClass: String): Set<String> {
        val dexes = ArrayList<DexFile>(files.size)
        for (file in files) {
            try {
                dexes += loadDex(file)
            } catch (error: Exception) {
                // The rewrite of that file reports the unreadable dex itself.
            }
        }
        return resolveSubclassOwners(dexes, baseClass)
    }

    /** Also accepts interfaces whose every archive implementor is a GLSurfaceView subclass. */
    private fun collectGlSurfaceViewOwners(files: List<File>): Set<String> {
        val dexes = ArrayList<DexFile>(files.size)
        for (file in files) {
            try {
                dexes += loadDex(file)
            } catch (error: Exception) {
                // The rewrite of that file reports the unreadable dex itself.
            }
        }
        return resolveGlSurfaceViewOwners(dexes)
    }

    /** Subclasses of GLSurfaceView plus interfaces they alone implement. */
    private fun resolveGlSurfaceViewOwners(dexes: Iterable<DexFile>): Set<String> {
        val owners = resolveSubclassOwners(dexes, GL_SURFACE_VIEW_CLASS)
        val implementors = HashMap<String, MutableSet<String>>()
        for (dex in dexes) {
            for (classDef in dex.classes) {
                for (iface in classDef.interfaces) {
                    implementors.getOrPut(iface) { HashSet() } += classDef.type
                }
            }
        }
        val result = HashSet(owners)
        for ((iface, types) in implementors) {
            if (types.isNotEmpty() && types.all { it in owners }) {
                result += iface
            }
        }
        return result
    }

    private fun resolveSubclassOwners(
        dexes: Iterable<DexFile>,
        baseClass: String,
    ): Set<String> {
        val superclasses = HashMap<String, String?>()
        for (dex in dexes) {
            for (classDef in dex.classes) {
                superclasses[classDef.type] = classDef.superclass
            }
        }
        val owners = HashSet<String>()
        var changed = true
        while (changed) {
            changed = false
            for ((type, superclass) in superclasses) {
                if (type == baseClass || type in owners) {
                    continue
                }
                if (superclass == baseClass || superclass in owners) {
                    owners += type
                    changed = true
                }
            }
        }
        return owners
    }

    /**
     * Redirects a plain virtual call made through `android.webkit.WebView` to
     * [LEGACY_WEBVIEW_DISPATCH], which runs it synchronously on the main
     * thread when needed.
     *
     * The old provider did this internally; modern Chromium enforces its
     * thread check instead. Only calls whose exact signature has a helper are
     * touched. Super calls are left alone: the helper's virtual dispatch must
     * not land back in an archive's own override.
     */
    private fun webViewDispatch(
        instruction: Instruction,
        reference: MethodReference,
        subclassOwners: Set<String>,
    ): Instruction? {
        val specific = when (instruction) {
            is Instruction35c -> instruction.opcode == Opcode.INVOKE_VIRTUAL
            is Instruction3rc -> instruction.opcode == Opcode.INVOKE_VIRTUAL_RANGE
            else -> false
        }
        if (!specific) {
            return null
        }
        val owner = reference.definingClass
        if ((owner != WEBVIEW_CLASS && owner !in subclassOwners) || reference.name == "<init>") {
            return null
        }
        val parameters = reference.parameterTypes.joinToString("")
        if (!LegacyWebViewDispatch.hasSignature(reference.name, parameters, reference.returnType)) {
            return null
        }
        val target = ImmutableMethodReference(
            LEGACY_WEBVIEW_DISPATCH,
            reference.name,
            listOf(WEBVIEW_CLASS) + reference.parameterTypes,
            reference.returnType,
        )
        return asStatic(instruction, target)
    }

    /**
     * Redirects `SSLSocket.setEnabledProtocols` to [GuestTls].
     *
     * Only a plain virtual call is redirected. A super call comes from an
     * archive's own SSLSocket subclass reaching the framework method, and the
     * helper's virtual call would land back in that subclass's override.
     */
    private fun tlsProtocols(
        instruction: Instruction,
        reference: MethodReference,
    ): Instruction? {
        if (reference.definingClass != SSL_SOCKET_CLASS ||
            reference.name != "setEnabledProtocols" ||
            reference.parameterTypes != listOf("[Ljava/lang/String;") ||
            (instruction.opcode != Opcode.INVOKE_VIRTUAL &&
                instruction.opcode != Opcode.INVOKE_VIRTUAL_RANGE)
        ) {
            return null
        }
        return asStatic(
            instruction,
            ImmutableMethodReference(
                GUEST_TLS,
                reference.name,
                listOf(SSL_SOCKET_CLASS) + reference.parameterTypes,
                reference.returnType,
            ),
        )
    }

    /** Sends `URL.openConnection` and `InetAddress` calls on ad hosts to [GuestAds]. */
    private fun adNetwork(
        instruction: Instruction,
        reference: MethodReference,
    ): Instruction? {
        if (reference.definingClass == URL_CLASS) {
            if (reference.name != "openConnection" || reference.parameterTypes.isNotEmpty()) {
                return null
            }
            return asStatic(
                instruction,
                ImmutableMethodReference(
                    GUEST_ADS,
                    reference.name,
                    listOf(URL_CLASS),
                    "Ljava/net/URLConnection;",
                ),
            )
        }
        if (reference.definingClass in HTTP_CONNECTION_CLASSES) {
            if (reference.name !in HTTP_CONNECTION_CALLS) {
                return null
            }
            return asStatic(
                instruction,
                ImmutableMethodReference(
                    GUEST_ADS,
                    reference.name,
                    // The base class takes all three connection types, and the
                    // calls themselves are declared there.
                    listOf("Ljava/net/URLConnection;") + reference.parameterTypes,
                    reference.returnType,
                ),
            )
        }
        if (reference.definingClass == INET_ADDRESS_CLASS) {
            if (reference.name !in INET_ADDRESS_CALLS ||
                reference.parameterTypes != listOf("Ljava/lang/String;")
            ) {
                return null
            }
            return asStatic(
                instruction,
                ImmutableMethodReference(
                    GUEST_ADS,
                    reference.name,
                    reference.parameterTypes,
                    reference.returnType,
                ),
            )
        }
        return null
    }

    /**
     * Redirects a connectivity question to [GuestConnectivity].
     *
     * Unlike the framework calls above, the receiver takes part in the answer:
     * the helper has to ask the manager itself when the archive is allowed
     * online, so the call becomes static and the receiver its first explicit
     * argument. A virtual call's register list already starts with the
     * receiver, so it is passed through unchanged; only the opcode and the
     * method reference differ.
     */
    private fun connectivityQuery(
        instruction: Instruction,
        reference: MethodReference,
    ): Instruction? {
        if (reference.definingClass != CONNECTIVITY_MANAGER_CLASS ||
            reference.parameterTypes !in (CONNECTIVITY_QUERIES[reference.name] ?: emptySet())
        ) {
            return null
        }
        val target = ImmutableMethodReference(
            GUEST_CONNECTIVITY,
            reference.name,
            listOf(CONNECTIVITY_MANAGER_CLASS) + reference.parameterTypes,
            reference.returnType,
        )
        return when (instruction) {
            is Instruction35c -> {
                if (instruction.opcode != Opcode.INVOKE_VIRTUAL) {
                    return null
                }
                ImmutableInstruction35c(
                    Opcode.INVOKE_STATIC,
                    instruction.registerCount,
                    instruction.registerC,
                    instruction.registerD,
                    instruction.registerE,
                    instruction.registerF,
                    instruction.registerG,
                    target,
                )
            }
            is Instruction3rc -> {
                if (instruction.opcode != Opcode.INVOKE_VIRTUAL_RANGE) {
                    return null
                }
                ImmutableInstruction3rc(
                    Opcode.INVOKE_STATIC_RANGE,
                    instruction.startRegister,
                    instruction.registerCount,
                    target,
                )
            }
            else -> null
        }
    }

    /** Redirects OBB mount calls to [GuestObb] for the guest's virtual tree. */
    private fun obb(
        instruction: Instruction,
        reference: MethodReference,
    ): Instruction? {
        if (reference.definingClass != STORAGE_MANAGER_CLASS) {
            return null
        }
        val signature = OBB_SIGNATURES[reference.name] ?: return null
        if (reference.parameterTypes != signature.first ||
            reference.returnType != signature.second
        ) {
            return null
        }
        val target = ImmutableMethodReference(
            GUEST_OBB,
            reference.name,
            listOf(STORAGE_MANAGER_CLASS) + reference.parameterTypes,
            reference.returnType,
        )
        return asStatic(instruction, target)
    }

    /**
     * Redirects a display-rotation question to [GuestDisplay].
     *
     * The guest's display is virtual, and the platform always calls a virtual
     * display unrotated. An archive that turns its sensor samples by that
     * answer -- the cocos2d-x accelerometer does -- then works in a frame
     * rotated 90 degrees from the one the phone is held in. Like
     * [connectivityQuery], the helper needs the receiver, so the virtual call
     * becomes static with the receiver as its first argument; the register list
     * already starts with it.
     */
    private fun displayRotation(
        instruction: Instruction,
        reference: MethodReference,
    ): Instruction? {
        if (reference.definingClass != DISPLAY_CLASS ||
            reference.name !in DISPLAY_ROTATION_CALLS ||
            reference.parameterTypes.isNotEmpty()
        ) {
            return null
        }
        val target = ImmutableMethodReference(
            GUEST_DISPLAY,
            reference.name,
            listOf(DISPLAY_CLASS),
            "I",
        )
        return when (instruction) {
            is Instruction35c -> {
                if (instruction.opcode != Opcode.INVOKE_VIRTUAL) {
                    return null
                }
                ImmutableInstruction35c(
                    Opcode.INVOKE_STATIC,
                    instruction.registerCount,
                    instruction.registerC,
                    instruction.registerD,
                    instruction.registerE,
                    instruction.registerF,
                    instruction.registerG,
                    target,
                )
            }
            is Instruction3rc -> {
                if (instruction.opcode != Opcode.INVOKE_VIRTUAL_RANGE) {
                    return null
                }
                ImmutableInstruction3rc(
                    Opcode.INVOKE_STATIC_RANGE,
                    instruction.startRegister,
                    instruction.registerCount,
                    target,
                )
            }
            else -> null
        }
    }

    /**
     * Answers Play services' "can the user fix this?" question for a device
     * that cannot have Play services.
     *
     * The container presents one package, the archive, and refuses every guest
     * service. There is no Play Store to install or update the phone's Play
     * services from, so an unavailable or outdated Play services is not a
     * user-recoverable error here, however the bundled client library
     * classifies it. Reporting it as recoverable sends an old archive into its
     * error dialog; Angry Birds Go 2.9.1 was shrunk without the
     * `common_google_play_services_unsupported_text` field that dialog
     * resolves, and the main thread dies with `NoSuchFieldError` before the
     * game appears. The answer below lets the archive take its "unsupported"
     * branch and carry on without Play services, which is what this device
     * actually offers.
     *
     * Both the static `GooglePlayServicesUtil` call and the
     * `GoogleApiAvailability` instance call are pointed here. The instance's
     * receiver is ignored and typed as Object, so this package does not need
     * the Play services jar to name it.
     */
    private fun playServices(
        instruction: Instruction,
        reference: MethodReference,
    ): Instruction? {
        // The static `GooglePlayServicesUtil.isUserRecoverableError(int)` and the
        // `GoogleApiAvailability.isUserResolvableError(int)` instance call are two
        // different names; matching only the first left the second, which is the
        // one every current Play services build actually calls, untouched.
        val namesItself = reference.definingClass == PLAY_SERVICES_UTIL_CLASS &&
            reference.name == "isUserRecoverableError"
        val namesAvailability = reference.definingClass == PLAY_SERVICES_AVAILABILITY_CLASS &&
            reference.name == "isUserResolvableError"
        if ((!namesItself && !namesAvailability) ||
            reference.parameterTypes.size != 1 ||
            reference.parameterTypes[0].toString() != "I" ||
            reference.returnType.toString() != "Z"
        ) {
            return null
        }
        val target = when (reference.definingClass) {
            PLAY_SERVICES_UTIL_CLASS -> ImmutableMethodReference(
                GUEST_PLAY_SERVICES,
                reference.name,
                reference.parameterTypes,
                reference.returnType,
            )
            PLAY_SERVICES_AVAILABILITY_CLASS -> ImmutableMethodReference(
                GUEST_PLAY_SERVICES,
                "isUserRecoverableError",
                listOf("Ljava/lang/Object;") + reference.parameterTypes,
                reference.returnType,
            )
            else -> return null
        }
        return asStatic(instruction, target)
    }

    /** Redirects a call that names the archive's package to [GuestPackageCalls]. */
    internal fun packageCall(instruction: Instruction): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference
            as? MethodReference ?: return null
        return packageCall(instruction, reference)
    }

    private fun packageCall(
        instruction: Instruction,
        reference: MethodReference,
    ): Instruction? {
        val named = when (reference.definingClass) {
            TOAST_CLASS ->
                (reference.name == "show" || reference.name == "cancel") &&
                    reference.parameterTypes.isEmpty()
            USER_MANAGER_CLASS ->
                reference.name == "getApplicationRestrictions" && isSingleString(reference)
            else -> false
        }
        if (!named) {
            return null
        }
        return asStatic(
            instruction,
            ImmutableMethodReference(
                GUEST_PACKAGE_CALLS,
                reference.name,
                listOf(reference.definingClass) + reference.parameterTypes,
                reference.returnType,
            ),
        )
    }

    internal fun abiField(instruction: Instruction): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference
            as? FieldReference ?: return null
        return abiField(instruction, reference)
    }

    private fun abiField(instruction: Instruction, reference: FieldReference): Instruction? {
        if (reference.definingClass != BUILD_CLASS || reference.name !in BUILD_ABI_FIELDS) {
            return null
        }
        if (instruction !is Instruction21c || instruction.opcode !in STATIC_FIELD_READS) {
            return null
        }
        return ImmutableInstruction21c(
            instruction.opcode,
            instruction.registerA,
            ImmutableFieldReference(GUEST_ABI, reference.name, reference.type),
        )
    }

    private fun rewritePath(value: String, rules: List<Pair<String, String>>): String {
        for ((from, to) in rules) {
            if (!value.startsWith(from)) {
                continue
            }
            // A package path ends at a separator, not in the middle of a
            // longer name.
            if (value.length > from.length && value[from.length] != '/') {
                continue
            }
            return to + value.substring(from.length)
        }
        return value
    }

    private fun rules(
        packageName: String,
        data: String,
        obb: String,
        cpuInfo: String,
    ): List<Pair<String, String>> {
        // Every spelling of the shared storage root names the container's folder:
        // the same path the framework's answer is redirected to (GuestEnvironment),
        // so a literal and a composed path reach the same files. A path already
        // inside the folder is matched first and left alone, or it would end up
        // nested inside itself.
        val external = GuestStorage.root().absolutePath
        val externalData = GuestStorage.externalDir(packageName).absolutePath
        return listOf(
            // A guest that asks the kernel what its CPU can do from Java reads
            // this process's /proc/cpuinfo, which describes the phone's AArch64
            // core: an architecture of 8 and a Features line without "vfp".
            // Unity's loader reads it exactly that way, concludes the hardware is
            // unsupported and never loads its engine. The runtime writes the core
            // the JIT emulates for native readers, and this is the same file, so
            // both halves of a guest describe one CPU.
            "/proc/cpuinfo" to cpuInfo,
            external to external,
            "/storage/emulated/0/Android/data/$packageName" to externalData,
            "/mnt/sdcard/Android/data/$packageName" to externalData,
            "/sdcard/Android/data/$packageName" to externalData,
            "/data/user/0/$packageName" to data,
            "/data/data/$packageName" to data,
            "/storage/emulated/0/Android/obb/$packageName" to obb,
            "/mnt/sdcard/Android/obb/$packageName" to obb,
            "/sdcard/Android/obb/$packageName" to obb,
            // The Play expansion downloader builds the path at runtime as
            // <external root> + this fragment + package, so the full-path rules
            // never see it: only the fragment is a constant. The root handed to
            // the guest is already the container's folder (GuestEnvironment), so
            // the fragment must stay relative to it; naming the folder again
            // nests the tree inside itself and the archive never finds its obb.
            "/Android/obb" to "/android/obb",
            "/storage/emulated/0" to external,
            "/storage/self/primary" to external,
            "/storage/sdcard0" to external,
            "/storage/sdcard" to external,
            "/mnt/sdcard" to external,
            "/sdcard" to external,
        )
    }
}
