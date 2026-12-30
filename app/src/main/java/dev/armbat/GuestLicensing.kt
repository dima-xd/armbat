package dev.armbat

import android.content.ComponentName
import android.content.Intent
import android.content.ServiceConnection
import android.os.Binder
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.Parcel
import java.util.concurrent.ConcurrentHashMap

/** Answers the legacy Play licensing binder locally with the guest's version code. */
class GuestLicensing(private val versionCode: (String) -> String) {
    private val main = Handler(Looper.getMainLooper())
    private val bindings = ConcurrentHashMap<ServiceConnection, Unit>()
    private val binder = LicensingBinder()

    private inner class LicensingBinder : Binder() {
        override fun onTransact(code: Int, data: Parcel, reply: Parcel?, flags: Int): Boolean {
            return when (code) {
                INTERFACE_TRANSACTION -> {
                    reply?.writeString(SERVICE_DESCRIPTOR)
                    true
                }
                TRANSACT_LICENSE -> {
                    data.enforceInterface(SERVICE_DESCRIPTOR)
                    val nonce = data.readLong()
                    val packageName = data.readString().orEmpty()
                    val listener = data.readStrongBinder()
                    if (listener != null) {
                        // LicenseChecker adds its pending request after this call returns.
                        main.post { deliver(listener, nonce, packageName) }
                    }
                    true
                }
                else -> super.onTransact(code, data, reply, flags)
            }
        }
    }

    private fun deliver(listener: IBinder, nonce: Long, packageName: String) {
        val code = runCatching { versionCode(packageName) }.getOrDefault("")
        val signedData = responseData(nonce, packageName, code)
        val data = Parcel.obtain()
        try {
            data.writeInterfaceToken(LISTENER_DESCRIPTOR)
            data.writeInt(LICENSE_OK)
            data.writeString(signedData)
            data.writeString(SIGNATURE)
            listener.transact(TRANSACT_RESULT, data, null, IBinder.FLAG_ONEWAY)
        } catch (error: Throwable) {
            ArmbatLog.e(TAG, "licensing response failed", error)
        } finally {
            data.recycle()
        }
    }

    fun handles(intent: Intent): Boolean =
        targets(intent.action, intent.component?.packageName, intent.`package`)

    fun bind(connection: ServiceConnection): Boolean {
        bindings[connection] = Unit
        // Some callers queue their request only after bindService returns.
        main.post {
            if (bindings.containsKey(connection)) {
                runCatching {
                    connection.onServiceConnected(COMPONENT, binder)
                }.onFailure { ArmbatLog.e(TAG, "licensing service not connected", it) }
            }
        }
        return true
    }

    fun unbind(connection: ServiceConnection): Boolean = bindings.remove(connection) != null

    fun destroyAll() {
        bindings.clear()
    }

    companion object {
        private const val TAG = "GuestLicensing"
        private const val VENDING_PACKAGE = "com.android.vending"
        private const val SERVICE_DESCRIPTOR = "com.android.vending.licensing.ILicensingService"
        private const val LISTENER_DESCRIPTOR =
            "com.android.vending.licensing.ILicenseResultListener"
        private const val TRANSACT_LICENSE = 1
        private const val TRANSACT_RESULT = 1
        private const val LICENSE_OK = 0
        private const val SIGNATURE = "AA=="
        private const val USER_ID = "armbat"
        private val COMPONENT =
            ComponentName(VENDING_PACKAGE, "com.google.android.finsky.services.LicensingService")

        internal fun targets(
            action: String?,
            componentPackage: String?,
            packageName: String?,
        ): Boolean {
            if (action != SERVICE_DESCRIPTOR) return false
            val owner = componentPackage ?: packageName
            return owner == null || owner == VENDING_PACKAGE
        }

        internal fun responseData(nonce: Long, packageName: String, versionCode: String): String =
            "$LICENSE_OK|${nonce.toInt()}|$packageName|$versionCode|$USER_ID|0"
    }
}
