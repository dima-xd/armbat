package dev.armbat

import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkInfo

/**
 * Answers the guest's connectivity questions from the archive's own switch.
 *
 * The guest's Java runs in this process, so `ConnectivityManager` describes the
 * phone, not the archive: an application told to stay offline would still see
 * the Wi-Fi link and take its online branch. [GuestDex] points the manager's
 * queries here, and this answers for the container: no network while the
 * archive is offline, the framework's own answer otherwise. The methods keep
 * the framework's names and prototypes apart from the leading manager, which
 * the call site already has in its first register.
 *
 * The legacy `NetworkInfo` queries keep several old archives alive, checking
 * interface slots the modern framework no longer fills. When the platform has
 * an active network but returns no connected `NetworkInfo` for the requested
 * slot, a connected entry is built from the active network's capabilities. The
 * answers stay grounded in the host having an active network, so a device with
 * no link still reports none.
 */
object GuestConnectivity {

    @JvmStatic
    @Suppress("DEPRECATION")
    fun getActiveNetworkInfo(manager: ConnectivityManager?): NetworkInfo? {
        if (GuestNetwork.blocked || manager == null) {
            return null
        }
        val active = runCatching { manager.activeNetworkInfo }.getOrNull()
        if (active != null && active.isConnected) {
            return active
        }
        if (!hostHasNetwork(manager)) {
            return active
        }
        return connectedInfo(activeType(manager))
    }

    @JvmStatic
    @Suppress("DEPRECATION")
    fun getNetworkInfo(manager: ConnectivityManager?, networkType: Int): NetworkInfo? {
        if (GuestNetwork.blocked || manager == null) {
            return null
        }
        val info = runCatching { manager.getNetworkInfo(networkType) }.getOrNull()
        if (info != null && info.isConnected) {
            return info
        }
        if (!hostHasNetwork(manager)) {
            return info
        }
        val active = runCatching { manager.activeNetworkInfo }.getOrNull()
        if (active != null && active.isConnected && active.type == networkType) {
            return active
        }
        return connectedInfo(networkType)
    }

    /**
     * The same question asked about a resolved [Network] instead of a slot
     * number. Both overloads are deprecated, but archives still call either
     * one, and a redirected call must have a method to land in: without this
     * the guest dies with `NoSuchMethodError` before it can read the answer.
     */
    @JvmStatic
    @Suppress("DEPRECATION")
    fun getNetworkInfo(manager: ConnectivityManager?, network: Network?): NetworkInfo? {
        if (GuestNetwork.blocked || manager == null || network == null) {
            return null
        }
        val info = runCatching { manager.getNetworkInfo(network) }.getOrNull()
        if (info != null && info.isConnected) {
            return info
        }
        if (!hostHasNetwork(manager)) {
            return info
        }
        val active = runCatching { manager.activeNetworkInfo }.getOrNull()
        if (active != null && active.isConnected) {
            return active
        }
        return connectedInfo(activeType(manager))
    }

    @JvmStatic
    @Suppress("DEPRECATION")
    fun getAllNetworkInfo(manager: ConnectivityManager?): Array<NetworkInfo> {
        if (GuestNetwork.blocked || manager == null) {
            return emptyArray()
        }
        val info = runCatching { manager.allNetworkInfo }.getOrNull()
        if (!info.isNullOrEmpty() && info.any { it != null && it.isConnected }) {
            return info.filterNotNull().toTypedArray()
        }
        if (!hostHasNetwork(manager)) {
            return info?.filterNotNull()?.toTypedArray() ?: emptyArray()
        }
        return arrayOf(connectedInfo(activeType(manager)))
    }

    @JvmStatic
    fun getActiveNetwork(manager: ConnectivityManager?): Network? =
        if (GuestNetwork.blocked) null else manager?.activeNetwork

    @JvmStatic
    fun getNetworkCapabilities(
        manager: ConnectivityManager?,
        network: Network?,
    ): NetworkCapabilities? =
        if (GuestNetwork.blocked) null else manager?.getNetworkCapabilities(network)

    private fun hostHasNetwork(manager: ConnectivityManager): Boolean {
        val active = runCatching { manager.activeNetwork }.getOrNull()
        if (active != null) {
            return true
        }
        return runCatching { manager.activeNetworkInfo != null }.getOrDefault(false)
    }

    private fun activeType(manager: ConnectivityManager): Int {
        val network = runCatching { manager.activeNetwork }.getOrNull()
        val capabilities = if (network != null) {
            runCatching { manager.getNetworkCapabilities(network) }.getOrNull()
        } else {
            null
        }
        return when {
            capabilities?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true ->
                ConnectivityManager.TYPE_WIFI
            capabilities?.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) == true ->
                ConnectivityManager.TYPE_MOBILE
            else -> ConnectivityManager.TYPE_WIFI
        }
    }

    @Suppress("DEPRECATION")
    private fun connectedInfo(type: Int): NetworkInfo {
        val name = when (type) {
            ConnectivityManager.TYPE_WIFI -> "WIFI"
            ConnectivityManager.TYPE_MOBILE -> "MOBILE"
            ConnectivityManager.TYPE_ETHERNET -> "ETHERNET"
            else -> "UNKNOWN"
        }
        return NetworkInfo(type, 0, name, "").apply {
            setDetailedState(NetworkInfo.DetailedState.CONNECTED, null, null)
        }
    }
}
