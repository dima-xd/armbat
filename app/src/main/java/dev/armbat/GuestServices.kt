package dev.armbat

import android.app.Application
import android.app.Service
import android.content.ComponentName
import android.content.Context
import android.content.ContextWrapper
import android.content.Intent
import android.content.ServiceConnection
import android.os.Handler
import android.os.IBinder
import android.os.Looper

/**
 * The services an archive declares, hosted in this process.
 *
 * The platform only instantiates a Service for a component of an installed
 * package: the component is in the system's registry, the caller's intent is
 * routed to the process named after the package, and the lifecycle calls come
 * from ActivityThread. None of that holds for a guest archive -- it is not
 * installed, so its services are in no registry, and a bind or a start for one
 * of its own services answers exactly like a call for a package that is absent.
 * Resident Evil 4 is such a case: Bio4PreActivity binds and then starts its
 * ApkDownloaderService -- a Play APK Expansions downloader -- and shows progress
 * only while that service answers through its own Messenger, so with the service
 * missing the expansion file is never fetched and the screen waits forever.
 *
 * A guest Service is an ordinary Android Service built from the archive's own
 * class loader and attached to the guest context, so every Context call it makes
 * (package name, package manager, storage, receivers) goes through the guest, as
 * it would on a device. The class is taken from the intent, not from the
 * manifest: a repacked archive (App Cloner and the like) can lose a component
 * declaration while its code still calls it by class name.
 *
 * Lifecycle calls are delivered on the main looper, where the platform delivers
 * them, and every one of them is guarded: a guest exception ends that service,
 * not the container.
 */
class GuestServices(
    private val context: Context,
    private val loader: ClassLoader,
    private val packageName: String,
    private val application: () -> Application?,
) {
    private class Instance(val name: String, val service: Service) {
        /** Started once and not stopped yet: a bind alone does not keep it alive. */
        var started = false

        var binder: IBinder? = null

        var bindCalled = false

        val connections: MutableSet<ServiceConnection> = LinkedHashSet()
    }

    private val main = Handler(Looper.getMainLooper())
    private val lock = Any()
    private val instances: MutableMap<String, Instance> = HashMap()
    private val bindings: MutableMap<ServiceConnection, String> = HashMap()
    private val usable: MutableMap<String, Boolean> = HashMap()
    private var nextStartId = 1

    /**
     * Whether the intent names a service of this guest.
     *
     * Only an explicit component can be answered: an implicit intent names no
     * class to instantiate, and the platform would have resolved it through the
     * package manager, which does not list an archive.
     */
    private fun componentOf(intent: Intent): ComponentName? =
        ArchiveComponents.matched(intent).component

    fun handles(intent: Intent): Boolean = componentOf(intent)?.packageName == packageName

    /** Answers a bind, or false when the guest has no such service. */
    fun bind(intent: Intent, connection: ServiceConnection, flags: Int): Boolean {
        val name = componentOf(intent)?.className ?: return false
        if (!isService(name)) {
            return false
        }
        main.post {
            val instance = obtain(name) ?: return@post
            val added = synchronized(lock) {
                instance.connections.add(connection).also { fresh ->
                    if (fresh) bindings[connection] = name
                }
            }
            if (!added) {
                return@post
            }
            val binder = ensureBinder(instance) ?: return@post
            runCatching {
                connection.onServiceConnected(ComponentName(packageName, name), binder)
            }.onFailure {
                ArmbatLog.e(TAG, "guest service $name not connected", it)
            }
        }
        return true
    }

    /** Answers a start, or null when the guest has no such service. */
    fun start(intent: Intent): ComponentName? {
        val component = componentOf(intent) ?: return null
        val name = component.className
        if (!isService(name)) {
            return null
        }
        val startId = synchronized(lock) { nextStartId++ }
        main.post {
            val instance = obtain(name) ?: return@post
            instance.started = true
            val delivered = Intent(intent).setComponent(component)
            runCatching { instance.service.onStartCommand(delivered, 0, startId) }
                .onFailure {
                    ArmbatLog.e(TAG, "guest service $name did not start", it)
                    end(instance)
                }
        }
        return ComponentName(packageName, name)
    }

    fun stop(intent: Intent): Boolean {
        val name = componentOf(intent)?.className ?: return false
        val instance = synchronized(lock) { instances[name] } ?: return false
        main.post { end(instance) }
        return true
    }

    /**
     * Answers an unbind this container took, or false when it took none.
     *
     * The connection has to leave the map synchronously: the caller may ask
     * again, and the platform's own map would then see a connection it never
     * registered and throw.
     */
    fun unbind(connection: ServiceConnection): Boolean {
        val name = synchronized(lock) { bindings.remove(connection) } ?: return false
        main.post {
            val instance = synchronized(lock) { instances[name] } ?: return@post
            val remaining = synchronized(lock) {
                instance.connections.remove(connection)
                instance.connections.size
            }
            if (remaining != 0) {
                return@post
            }
            runCatching {
                instance.service.onUnbind(Intent().setClassName(packageName, name))
            }.onFailure {
                ArmbatLog.e(TAG, "guest service $name not unbound", it)
            }
            val idle = synchronized(lock) { !instance.started }
            if (idle) {
                end(instance)
            }
        }
        return true
    }

    /** Ends every service the guest left running; a service is part of its world. */
    fun destroyAll() {
        val live = synchronized(lock) { instances.values.toList() }
        for (instance in live) {
            end(instance)
        }
    }

    /** The hosted instance, created on first use. */
    private fun obtain(name: String): Instance? {
        synchronized(lock) { instances[name] }?.let { return it }
        if (!isService(name)) {
            return null
        }
        val service = runCatching {
            val type = Class.forName(name, true, loader)
            val constructor = type.getDeclaredConstructor()
            constructor.isAccessible = true
            constructor.newInstance() as Service
        }.getOrElse {
            ArmbatLog.e(TAG, "guest service $name not instantiated", it)
            remember(name, false)
            return null
        }
        runCatching {
            attach(service, name)
            service.onCreate()
        }.onFailure {
            ArmbatLog.e(TAG, "guest service $name failed", it)
            remember(name, false)
            runCatching { service.onDestroy() }
            return null
        }
        ArmbatLog.i(TAG, "guest service: $packageName/$name")
        val instance = Instance(name, service)
        synchronized(lock) { instances[name] = instance }
        return instance
    }

    /** A started service never binds; onBind runs only when a caller binds it. */
    private fun ensureBinder(instance: Instance): IBinder? {
        val already = synchronized(lock) {
            if (instance.bindCalled) {
                true
            } else {
                instance.bindCalled = true
                false
            }
        }
        if (already) {
            return instance.binder
        }
        return runCatching {
            instance.service.onBind(Intent().setClassName(packageName, instance.name))
        }.onSuccess { binder ->
            synchronized(lock) { instance.binder = binder }
        }.getOrElse {
            ArmbatLog.e(TAG, "guest service ${instance.name} failed", it)
            remember(instance.name, false)
            end(instance)
            null
        }
    }

    private fun end(instance: Instance) {
        val removed = synchronized(lock) { instances.remove(instance.name) != null }
        if (!removed) {
            return
        }
        synchronized(lock) { bindings.entries.removeAll { it.value == instance.name } }
        runCatching { instance.service.onDestroy() }
            .onFailure { ArmbatLog.e(TAG, "guest service ${instance.name} not destroyed", it) }
    }

    /**
     * Gives the Service its guest base context.
     *
     * A Service reaches everything through the base context it is attached to,
     * and the field setters of the platform's attach() (mClassName,
     * mApplication) are not part of the public API. mActivityManager and mToken
     * stay null on purpose: stopSelf answers early without them, and no library
     * service calls startForeground, which is the only call that would need
     * them.
     */
    private fun attach(service: Service, name: String) {
        val method = ContextWrapper::class.java
            .getDeclaredMethod("attachBaseContext", Context::class.java)
        method.isAccessible = true
        method.invoke(service, context)
        field(service, "mClassName", name)
        application()?.let { field(service, "mApplication", it) }
    }

    private fun field(target: Any, name: String, value: Any?) {
        var type: Class<*>? = target.javaClass
        while (type != null) {
            try {
                val found = type.getDeclaredField(name)
                found.isAccessible = true
                found.set(target, value)
                return
            } catch (_: NoSuchFieldException) {
                type = type.superclass
            }
        }
        throw NoSuchFieldException(name)
    }

    /** Whether the class is a Service of the archive with a usable constructor. */
    private fun isService(name: String): Boolean {
        synchronized(lock) { usable[name] }?.let { return it }
        val result = runCatching {
            val type = Class.forName(name, false, loader)
            Service::class.java.isAssignableFrom(type) && type.getDeclaredConstructor() != null
        }.getOrElse {
            ArmbatLog.e(TAG, "guest service $name is not a service", it)
            false
        }
        remember(name, result)
        return result
    }

    private fun remember(name: String, result: Boolean) {
        synchronized(lock) { usable[name] = result }
    }

    private companion object {
        const val TAG = "Armbat"
    }
}
