package dev.armbat

import java.lang.reflect.InvocationHandler
import java.lang.reflect.Method
import java.lang.reflect.Proxy

/**
 * Keeps an archive's package manager proxy usable on a platform newer than the
 * one the archive was built for.
 *
 * An old archive spoofs its signature by replacing the platform's
 * IPackageManager handle with a `Proxy` of its own (the classic PMS hook). That
 * hook was written against the pre-API-33 interface, where the `flags` argument
 * of `getPackageInfo` and its relatives is an `int`; the platform since API 33
 * passes a `long`, so the hook's `(Integer) args[1]` cast throws for every
 * query. The handle is not the archive's private business: the platform itself
 * queries through it (WebViewFactory, AppCompat, resource lookups), so one
 * archive proxy turns every one of those into a failure - the first WebView the
 * archive creates takes the whole plugin start down with it.
 *
 * Narrowing the arguments back to the ABI the archive was compiled against
 * keeps the hook doing its job without breaking the platform around it.
 * Archives that hook nothing, or that already speak the current ABI, are left
 * alone: this only wraps a proxy that is already installed.
 */
internal object GuestPackageHook {
    private const val TAG = "Armbat"

    /**
     * Wraps the archive's proxy, if one is installed, and publishes the
     * wrapper as the platform's handle.
     *
     * Called after the archive's Application.onCreate, which is where such a
     * hook is installed.
     */
    fun adapt() {
        val current = runCatching { GuestNatives.activityThreadPackageManager() }.getOrNull()
            ?: return
        if (!Proxy.isProxyClass(current.javaClass)) {
            return
        }
        val handler = runCatching { Proxy.getInvocationHandler(current) }.getOrNull() ?: return
        if (handler is Narrowed) {
            return
        }
        // The interfaces come from the proxy itself: the interface class is
        // hidden from this application, but the platform already handed it over.
        val interfaces = current.javaClass.interfaces
        if (interfaces.isEmpty()) {
            return
        }
        val loader = interfaces[0].classLoader ?: ClassLoader.getSystemClassLoader()
        val wrapped = runCatching {
            Proxy.newProxyInstance(loader, interfaces, Narrowed(handler))
        }.getOrNull() ?: return
        val published = runCatching { GuestNatives.setActivityThreadPackageManager(wrapped) }
            .getOrDefault(false)
        ArmbatLog.i(TAG, "package hook: archive proxy adapted=$published")
    }

    /** Forwards to the archive's handler with pre-API-33 argument types. */
    private class Narrowed(private val handler: InvocationHandler) : InvocationHandler {
        override fun invoke(proxy: Any?, method: Method, args: Array<out Any?>?): Any? {
            val narrowed = args?.map { value ->
                // The flags of a package query are the only longs here, and
                // every one of them fits the int the archive was written for.
                if (value is Long && value >= Int.MIN_VALUE && value <= Int.MAX_VALUE) {
                    value.toInt()
                } else {
                    value
                }
            }?.toTypedArray()
            return handler.invoke(proxy, method, narrowed)
        }
    }
}
