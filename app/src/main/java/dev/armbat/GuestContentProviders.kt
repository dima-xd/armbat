package dev.armbat

import android.content.ContentProvider
import android.content.Context
import android.content.pm.ProviderInfo

/**
 * The archive's ContentProviders, hosted in the guest's own process.
 *
 * On a device the framework instantiates every provider declared in a package's
 * manifest when the package's process starts, and a resolver reaches it through
 * the provider transport the system hands out. The container never installs a
 * guest archive, so that registration does not exist: a resolver call for one
 * of the archive's own authorities goes to system_server, which does not know
 * it, and ends in `IllegalArgumentException: Unknown URL content://...`.
 * Piano Tiles 2 asks its own provider for a cloud setting from
 * Cocos2dxSound's constructor -- on the main thread, before the first frame --
 * and the exception ends the activity.
 *
 * Hosting them here is the general answer: the class comes from the guest's
 * class loader, `attachInfo` is the same public call the framework makes (it
 * runs onCreate once), and the resolver then hands the guest the transport of
 * that instance. The authority list is the archive's own manifest, so any
 * archive that declares providers is served the same way.
 */
interface GuestContentProviderSource {
    fun acquire(authority: String): Any?
    fun owns(transport: Any?): Boolean
}

class GuestContentProviders(
    private val context: Context,
    private val loader: ClassLoader,
    private val packageName: String,
    private val declared: Array<ProviderInfo>?,
) : GuestContentProviderSource {
    /** Authority to declaration; a declaration can answer several authorities. */
    private val declarations: Map<String, ProviderInfo> = buildMap {
        declared.orEmpty().forEach { info ->
            info.authority?.split(';')?.forEach { authority ->
                if (authority.isNotEmpty()) put(authority, info)
            }
        }
    }

    /**
     * One transport per provider class: the authorities of a declaration name
     * the same instance, exactly as on a device, and onCreate runs once.
     */
    private val transports: MutableMap<String, Any> = HashMap()

    /** Providers that could not be hosted; reported once, then answered as absent. */
    private val failed: MutableSet<String> = HashSet()

    /** The guest's own transport for [authority], or null when the archive does not declare one. */
    override fun acquire(authority: String): Any? {
        val info = declarations[authority] ?: return null
        val name = info.name ?: return null
        synchronized(this) {
            transports[name]?.let { return it }
            if (name in failed) return null
            val transport = runCatching { host(info, name) }.getOrElse { error ->
                failed += name
                // The platform's own NotFound path follows, so one line is the
                // whole diagnostic and a retry loop must not repeat it.
                ArmbatLog.e(TAG, "guest provider $name failed", error)
                return null
            }
            transports[name] = transport
            return transport
        }
    }

    /** Whether this transport belongs to a provider hosted here rather than to the system. */
    override fun owns(transport: Any?): Boolean {
        if (transport == null) return false
        synchronized(this) { return transports.containsValue(transport) }
    }

    /** Starts the main-process providers in the order the platform installs them. */
    fun start() {
        val mainProcess = context.applicationInfo.processName ?: packageName
        val started = HashSet<String>()
        declared.orEmpty()
            .filter { it.isEnabled && (it.processName ?: mainProcess) == mainProcess }
            .sortedByDescending { it.initOrder }
            .forEach { info ->
                val name = info.name ?: return@forEach
                val authority = info.authority?.split(';')?.firstOrNull { it.isNotEmpty() }
                    ?: return@forEach
                if (started.add(name)) acquire(authority)
            }
    }

    private fun host(info: ProviderInfo, name: String): Any {
        val provider = loader.loadClass(name)
            .getDeclaredConstructor()
            .apply { isAccessible = true }
            .newInstance() as ContentProvider
        // The archive's declarations carry the archive's package and its own
        // ApplicationInfo; the guest's context answers as the container, and a
        // provider compares the two (assets, uid, data dir) while it starts.
        val attached = ProviderInfo(info)
        attached.packageName = packageName
        attached.applicationInfo = context.applicationInfo
        provider.attachInfo(context, attached)
        // Hidden but greylisted: the framework's registry returns this object
        // for a registered provider, and it is what a resolver is expected to
        // hand back from its acquire methods.
        return ContentProvider::class.java.getMethod("getIContentProvider").invoke(provider)
            ?: error("no transport for $name")
    }

    private companion object {
        const val TAG = "Armbat"
    }
}

/**
 * The guest's providers first, then providers of installed virtual packages
 * such as microG when their authority is requested. The extra sources are
 * created lazily so an unused package loads no code.
 */
class GuestProviderSources(
    private val primary: GuestContentProviderSource,
    private val extra: (String) -> List<GuestContentProviderSource>?,
) : GuestContentProviderSource {
    private val loaded = java.util.concurrent.CopyOnWriteArrayList<GuestContentProviderSource>()

    override fun acquire(authority: String): Any? {
        primary.acquire(authority)?.let { return it }
        for (source in loaded) {
            source.acquire(authority)?.let { return it }
        }
        val fresh = extra(authority) ?: return null
        var answer: Any? = null
        for (source in fresh) {
            if (loaded.none { it === source }) loaded.add(source)
            val transport = source.acquire(authority)
            if (answer == null && transport != null) answer = transport
        }
        return answer
    }

    override fun owns(transport: Any?): Boolean =
        primary.owns(transport) || loaded.any { it.owns(transport) }
}
