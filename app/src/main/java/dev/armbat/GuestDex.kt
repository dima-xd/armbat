package dev.armbat

import android.content.Context
import android.os.Process
import android.os.SystemClock
import com.android.tools.smali.dexlib2.DexFileFactory
import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.Opcodes
import com.android.tools.smali.dexlib2.iface.DexFile
import com.android.tools.smali.dexlib2.iface.instruction.FiveRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.Instruction
import com.android.tools.smali.dexlib2.iface.instruction.OneRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.RegisterRangeInstruction
import com.android.tools.smali.dexlib2.iface.instruction.ThreeRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.TwoRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction12x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction21c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction22x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction32x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction31c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction35c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction3rc
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.iface.reference.MethodReference
import com.android.tools.smali.dexlib2.iface.reference.StringReference
import com.android.tools.smali.dexlib2.iface.reference.TypeReference
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction21c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction31c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction3rc
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableStringReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableTypeReference
import com.android.tools.smali.dexlib2.rewriter.DexRewriter
import com.android.tools.smali.dexlib2.rewriter.InstructionRewriter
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
 * allocations with Armbat's read-only staging loader for Android 14+.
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
    private const val CACHE_VERSION = 18

    private const val CACHE_MARKER = ".ok"
    private const val DEX_CLASS_LOADER_CLASS = "Ldalvik/system/DexClassLoader;"
    private const val GUEST_DEX_CLASS_LOADER_CLASS = "Ldev/armbat/GuestDexClassLoader;"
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

    private const val ENVIRONMENT_CLASS = "Landroid/os/Environment;"
    private const val GUEST_ENVIRONMENT = "Ldev/armbat/GuestEnvironment;"
    private val ENVIRONMENT_METHODS = setOf(
        "getExternalStorageDirectory",
        "getExternalStoragePublicDirectory",
    )

    private const val SYSTEM_CLASS = "Ljava/lang/System;"
    private const val GUEST_NATIVES = "Ldev/armbat/GuestNatives;"

    private const val SIGNATURE_CLASS = "Ljava/security/Signature;"
    private const val GUEST_CRYPTO = "Ldev/armbat/GuestCrypto;"
    private val SIGNATURE_FACTORY = listOf("Ljava/lang/String;", "Ljava/lang/String;")

    private const val CONNECTIVITY_MANAGER_CLASS = "Landroid/net/ConnectivityManager;"
    private const val GUEST_CONNECTIVITY = "Ldev/armbat/GuestConnectivity;"

    private const val DISPLAY_CLASS = "Landroid/view/Display;"
    private const val GUEST_DISPLAY = "Ldev/armbat/GuestDisplay;"

    private const val SSL_SOCKET_CLASS = "Ljavax/net/ssl/SSLSocket;"
    private const val GUEST_TLS = "Ldev/armbat/GuestTls;"

    private const val EGL10_CLASS = "Ljavax/microedition/khronos/egl/EGL10;"
    private const val EGL11_CLASS = "Ljavax/microedition/khronos/egl/EGL11;"
    private const val EGL14_CLASS = "Landroid/opengl/EGL14;"
    private const val BYTE_BUFFER_CLASS = "Ljava/nio/ByteBuffer;"
    private const val GL_SURFACE_VIEW_CLASS = "Landroid/opengl/GLSurfaceView;"
    private const val GUEST_PRESENT = "Ldev/armbat/GuestPresent;"

    /** The interfaces that declare the Java `eglSwapBuffers`. */
    private val EGL_SWAP_CLASSES = setOf(EGL10_CLASS, EGL11_CLASS)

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

    /**
     * Deletes the builds nobody needs any more, and only those: a published key
     * other than [keep] is stale, a temporary directory is stale once the
     * process named in it is gone. A sibling that another process is building
     * right now stays.
     */
    private fun sweep(root: File, keep: File) {
        root.listFiles()?.forEach { sibling ->
            if (sibling == keep || sibling.name == LOCK_FILE) {
                return@forEach
            }
            val owner = temporaryOwner(sibling)
            if (owner != null && owner != Process.myPid() && File("/proc/$owner").exists()) {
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
    ): List<File> {
        val apk = File(apkPath)
        val entries = dexEntries(apk)
        if (entries.isEmpty()) {
            return emptyList()
        }
        onStage?.invoke(LaunchStage.DEX)
        val root = File(host.filesDir, "dex/${apk.nameWithoutExtension}")
        // The runtime writes the description of the emulated core here for
        // native readers; Java readers get the same file (see rules).
        val cpuInfo = File(host.codeCacheDir, "cpuinfo").absolutePath
        val key = cacheKey(packageName, data, obb, cpuInfo, entries)
        return locked(root) {
            val directory = File(root, key)
            val names = entries.map { it.name }
            val started = SystemClock.elapsedRealtime()
            val hit = isComplete(directory, names)
            if (hit) {
                names.forEach { name ->
                    val file = File(directory, name)
                    if (file.canWrite()) {
                        file.setReadOnly()
                    }
                }
            } else {
                build(
                    host, apk, packageName, data, obb, cpuInfo, root, directory, entries, onStage,
                )
            }
            val platform = platformDex(host)
            ArmbatLog.i(
                "Armbat",
                "dex cache: ${if (hit) "hit" else "built"} ${entries.size} files in " +
                    "${SystemClock.elapsedRealtime() - started} ms",
            )
            (names + PLATFORM_DEX)
                .sorted()
                .map { name -> if (name == PLATFORM_DEX) platform else File(directory, name) }
        }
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
    ) {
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
                    DEX_CLASS_LOADER_CLASS,
                    CONNECTIVITY_MANAGER_CLASS,
                    DISPLAY_CLASS,
                    EGL10_CLASS,
                    EGL11_CLASS,
                    EGL14_CLASS,
                    GL_SURFACE_VIEW_CLASS,
                ),
            )
        ) {
            ArmbatLog.i("Armbat", "dex paths: ${file.name} unchanged")
            return
        }
        val dex: DexFile = try {
            DexFileFactory.loadDexFile(file, Opcodes.getDefault())
        } catch (error: Exception) {
            ArmbatLog.w("Armbat", "dex ${file.name} not readable: $error")
            return
        }
        val rewriter = DexRewriter(object : RewriterModule() {
            override fun getInstructionRewriter(rewriters: Rewriters): Rewriter<Instruction> {
                // Track uninitialized DexClassLoader allocations by register.
                // Constructor arguments can contain other allocations, so keep
                // independent identities for nested loaders and follow move-object
                // aliases until the matching invoke-direct initializes each one.
                val pendingDexLoaderObjects = mutableMapOf<Int, Int>()
                var nextDexLoaderObjectId = 0
                return object : InstructionRewriter(rewriters) {
                    override fun rewrite(instruction: Instruction): Instruction {
                        if (instruction is Instruction21c && instruction.opcode == Opcode.NEW_INSTANCE) {
                            pendingDexLoaderObjects.remove(instruction.registerA)
                            if ((instruction.reference as? TypeReference)?.type == DEX_CLASS_LOADER_CLASS) {
                                val objectId = nextDexLoaderObjectId++
                                pendingDexLoaderObjects[instruction.registerA] = objectId
                                return ImmutableInstruction21c(
                                    Opcode.NEW_INSTANCE,
                                    instruction.registerA,
                                    ImmutableTypeReference(GUEST_DEX_CLASS_LOADER_CLASS),
                                )
                            }
                        }

                        val move = when (instruction) {
                            is Instruction12x -> if (instruction.opcode == Opcode.MOVE_OBJECT) {
                                instruction.registerA to instruction.registerB
                            } else null
                            is Instruction22x -> if (instruction.opcode == Opcode.MOVE_OBJECT_FROM16) {
                                instruction.registerA to instruction.registerB
                            } else null
                            is Instruction32x -> if (instruction.opcode == Opcode.MOVE_OBJECT_16) {
                                instruction.registerA to instruction.registerB
                            } else null
                            else -> null
                        }
                        if (move != null) {
                            val objectId = pendingDexLoaderObjects[move.second]
                            pendingDexLoaderObjects.remove(move.first)
                            if (objectId != null) {
                                pendingDexLoaderObjects[move.first] = objectId
                            }
                        } else if (pendingDexLoaderObjects.isNotEmpty()) {
                            val receiver = when (instruction) {
                                is Instruction35c -> if (instruction.opcode == Opcode.INVOKE_DIRECT &&
                                    instruction.registerCount > 0
                                ) instruction.registerC else null
                                is Instruction3rc -> if (instruction.opcode == Opcode.INVOKE_DIRECT_RANGE &&
                                    instruction.registerCount > 0
                                ) instruction.startRegister else null
                                else -> null
                            }
                            val objectId = receiver?.let { pendingDexLoaderObjects[it] }
                            if (objectId != null) {
                                val rewrittenConstructor = rewriteDexLoaderConstructor(instruction, receiver)
                                if (rewrittenConstructor != null) {
                                    pendingDexLoaderObjects.entries.removeAll { it.value == objectId }
                                    return rewrittenConstructor
                                }
                            }
                            // Any other use of an uninitialized reference is not
                            // a valid constructor path. Remove only the aliases
                            // touched by this instruction; unrelated pending
                            // allocations (for example, an outer constructor
                            // while evaluating an inner argument) remain tracked.
                            for (register in registersOf(instruction)) {
                                pendingDexLoaderObjects.remove(register)
                            }
                            if (instruction.opcode == Opcode.THROW ||
                                instruction.opcode.name.startsWith("RETURN")
                            ) {
                                pendingDexLoaderObjects.clear()
                            }
                        }
                        presentation(instruction)?.let { return it }
                        connectivityQuery(instruction)?.let { return it }
                        tlsProtocols(instruction)?.let { return it }
                        displayRotation(instruction)?.let { return it }
                        redirect(instruction)?.let { return it }
                        val path = pathOf(instruction) ?: return super.rewrite(instruction)
                        val replacement = rewritePath(path, rules)
                        if (replacement == path) {
                            return super.rewrite(instruction)
                        }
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
                            else -> super.rewrite(instruction)
                        }
                    }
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
        ArmbatLog.i("Armbat", "dex paths: ${file.name} rewritten")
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
     */
    private fun cacheKey(
        packageName: String,
        data: File,
        obb: File,
        cpuInfo: String,
        entries: List<DexEntry>,
    ): String {
        val raw = buildString {
            append(CACHE_VERSION).append('|')
            append(packageName).append('|')
            append(data.absolutePath).append('|')
            append(obb.absolutePath).append('|')
            append(cpuInfo).append('|')
            for (entry in entries) {
                append(entry.name).append(':').append(entry.crc).append(':').append(entry.size).append('|')
            }
        }
        return digest(raw).take(32)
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
    ) {
        val names = entries.map { it.name }
        val temporary = File(root, ".tmp-${Process.myPid()}-${System.nanoTime()}")
        temporary.deleteRecursively()
        if (!temporary.mkdirs()) {
            throw IOException(host.getString(R.string.error_dex_create, temporary.path))
        }
        try {
            ZipFile(apk).use { zip ->
                for (entry in entries) {
                    val target = File(temporary, entry.name)
                    val source = zip.getEntry(entry.name)
                        ?: throw IOException(host.getString(R.string.error_dex_missing, entry.name))
                    zip.getInputStream(source).use { input ->
                        target.outputStream().use { output -> input.copyTo(output) }
                    }
                    rewrite(target, packageName, data, obb, cpuInfo, onStage)
                    target.setReadOnly()
                }
            }
            // The marker is written last: a crash in the middle leaves a
            // directory that the next launch deletes instead of loading.
            File(temporary, CACHE_MARKER).writeText("")
            publish(host, temporary, directory, names)
            sweep(root, directory)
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
	
    /** Register operands carried by an instruction, including output registers. */
    private fun registersOf(instruction: Instruction): List<Int> =
        when (instruction) {
            is FiveRegisterInstruction -> listOf(
                instruction.registerC,
                instruction.registerD,
                instruction.registerE,
                instruction.registerF,
                instruction.registerG,
            ).take(instruction.registerCount)
            is RegisterRangeInstruction ->
                (instruction.startRegister until instruction.startRegister + instruction.registerCount).toList()
            is ThreeRegisterInstruction -> listOf(
                instruction.registerA, instruction.registerB, instruction.registerC,
            )
            is TwoRegisterInstruction -> listOf(instruction.registerA, instruction.registerB)
            is OneRegisterInstruction -> listOf(instruction.registerA)
            else -> emptyList()
        }

    /**
     * Changes the constructor paired with a rewritten DexClassLoader allocation.
     * The replacement subclasses DexClassLoader, so guest code can continue to
     * hold it and pass it anywhere a platform DexClassLoader is expected.
     */
    private fun rewriteDexLoaderConstructor(
        instruction: Instruction,
        receiverRegister: Int,
    ): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference as? MethodReference
            ?: return null
        if (reference.definingClass != DEX_CLASS_LOADER_CLASS || reference.name != "<init>") {
            return null
        }
        val target = ImmutableMethodReference(
            GUEST_DEX_CLASS_LOADER_CLASS,
            reference.name,
            reference.parameterTypes,
            reference.returnType,
        )
        return when (instruction) {
            is Instruction35c -> if (
                instruction.opcode == Opcode.INVOKE_DIRECT &&
                instruction.registerCount > 0 && instruction.registerC == receiverRegister
            ) {
                ImmutableInstruction35c(
                    instruction.opcode,
                    instruction.registerCount,
                    instruction.registerC,
                    instruction.registerD,
                    instruction.registerE,
                    instruction.registerF,
                    instruction.registerG,
                    target,
                )
            } else null
            is Instruction3rc -> if (
                instruction.opcode == Opcode.INVOKE_DIRECT_RANGE &&
                instruction.registerCount > 0 && instruction.startRegister == receiverRegister
            ) {
                ImmutableInstruction3rc(
                    instruction.opcode,
                    instruction.startRegister,
                    instruction.registerCount,
                    target,
                )
            } else null
            else -> null
        }
    }

    /** The value of a const-string/const-string/jumbo, or null for anything else. */
    private fun pathOf(instruction: Instruction): String? {
        if (instruction is Instruction21c && instruction.opcode == Opcode.CONST_STRING) {
            return (instruction.reference as? StringReference)?.string
        }
        if (instruction is Instruction31c && instruction.opcode == Opcode.CONST_STRING_JUMBO) {
            return (instruction.reference as? StringReference)?.string
        }
        return null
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
     *   absolute path. This process's linker would be handed an ARMv7 image it
     *   cannot map, so [GuestNatives] sends the file to the guest's own linker
     *   and answers for it.
     * Signature: an archive built against an older platform asks for an
     *   algorithm by provider name; the provider may have dropped it since.
     *   [GuestCrypto] falls back to whichever provider still implements it.
     *
     * The replacement keeps the same name and prototype, so the call site
     * needs no other change.
     */
    private fun redirect(instruction: Instruction): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference
            as? MethodReference ?: return null
        val helper = when (reference.definingClass) {
            PENDING_INTENT_CLASS ->
                GUEST_PENDING_INTENTS.takeIf { reference.name in PENDING_INTENT_FACTORIES }
            ENVIRONMENT_CLASS ->
                GUEST_ENVIRONMENT.takeIf { reference.name in ENVIRONMENT_METHODS }
            SYSTEM_CLASS ->
                GUEST_NATIVES.takeIf { reference.name == "load" && isSingleString(reference) }
            SIGNATURE_CLASS ->
                GUEST_CRYPTO.takeIf {
                    reference.name == "getInstance" &&
                        reference.parameterTypes == SIGNATURE_FACTORY
                }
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
    private fun presentation(instruction: Instruction): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference
            as? MethodReference ?: return null
        return when {
            reference.name == "eglSwapBuffers" && reference.definingClass in EGL_SWAP_CLASSES ->
                asStatic(
                    instruction,
                    ImmutableMethodReference(
                        GUEST_PRESENT,
                        reference.name,
                        listOf(EGL10_CLASS) + reference.parameterTypes,
                        reference.returnType,
                    ),
                )
            reference.name == "eglSwapBuffers" && reference.definingClass == EGL14_CLASS ->
                asStatic(
                    instruction,
                    ImmutableMethodReference(
                        GUEST_PRESENT,
                        reference.name,
                        reference.parameterTypes,
                        reference.returnType,
                    ),
                )
            reference.name == "setRenderer" &&
                reference.definingClass == GL_SURFACE_VIEW_CLASS &&
                reference.parameterTypes.size == 1 ->
                asStatic(
                    instruction,
                    ImmutableMethodReference(
                        GUEST_PRESENT,
                        reference.name,
                        listOf(GL_SURFACE_VIEW_CLASS) + reference.parameterTypes,
                        reference.returnType,
                    ),
                )
            reference.name == "allocateDirect" &&
                reference.definingClass == BYTE_BUFFER_CLASS &&
                reference.parameterTypes == listOf("I") ->
                asStatic(
                    instruction,
                    ImmutableMethodReference(
                        GUEST_NATIVES,
                        reference.name,
                        reference.parameterTypes,
                        reference.returnType,
                    ),
                )
            else -> null
        }
    }

    /**
     * Points a call at [target], keeping its registers.
     *
     * A virtual or interface call already carries its receiver as the first
     * argument, so the static helper takes it as the leading parameter; a static
     * call only changes its owner.
     *
     * A super call is the same shape: `this` is the receiver and it is an
     * instance of the superclass. This is how an archive that declares its own
     * `setRenderer` overload reaches the framework's one -- the subclass method
     * takes a renderer type of its own, so it is not an override, and the call
     * inside it is `invoke-super GLSurfaceView.setRenderer`. The helper's
     * virtual call lands on the framework method for the same reason: the
     * subclass overload has a different descriptor and cannot intercept it.
     * Any other shape is left alone.
     */
    private fun asStatic(instruction: Instruction, target: MethodReference): Instruction? =
        when (instruction) {
            is Instruction35c -> {
                val opcode = when (instruction.opcode) {
                    Opcode.INVOKE_VIRTUAL,
                    Opcode.INVOKE_INTERFACE,
                    Opcode.INVOKE_SUPER,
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
                    Opcode.INVOKE_SUPER_RANGE,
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

    /**
     * Redirects `SSLSocket.setEnabledProtocols` to [GuestTls].
     *
     * Only a plain virtual call is redirected. A super call comes from an
     * archive's own SSLSocket subclass reaching the framework method, and the
     * helper's virtual call would land back in that subclass's override.
     */
    private fun tlsProtocols(instruction: Instruction): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference
            as? MethodReference ?: return null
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
    private fun connectivityQuery(instruction: Instruction): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference
            as? MethodReference ?: return null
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
    private fun displayRotation(instruction: Instruction): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference
            as? MethodReference ?: return null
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
            "/storage/emulated/0/Android/data/$packageName" to data,
            "/mnt/sdcard/Android/data/$packageName" to data,
            "/sdcard/Android/data/$packageName" to data,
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
