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
 */
object GuestConnectivity {

    @JvmStatic
    @Suppress("DEPRECATION")
    fun getActiveNetworkInfo(manager: ConnectivityManager?): NetworkInfo? =
        if (GuestNetwork.blocked) null else manager?.activeNetworkInfo

    @JvmStatic
    @Suppress("DEPRECATION")
    fun getNetworkInfo(manager: ConnectivityManager?, networkType: Int): NetworkInfo? =
        if (GuestNetwork.blocked) null else manager?.getNetworkInfo(networkType)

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
        return manager.getNetworkInfo(network)
    }

    @JvmStatic
    @Suppress("DEPRECATION")
    fun getAllNetworkInfo(manager: ConnectivityManager?): Array<NetworkInfo> =
        if (GuestNetwork.blocked) emptyArray() else manager?.allNetworkInfo ?: emptyArray()

    @JvmStatic
    fun getActiveNetwork(manager: ConnectivityManager?): Network? =
        if (GuestNetwork.blocked) null else manager?.activeNetwork

    @JvmStatic
    fun getNetworkCapabilities(
        manager: ConnectivityManager?,
        network: Network?,
    ): NetworkCapabilities? =
        if (GuestNetwork.blocked) null else manager?.getNetworkCapabilities(network)
}
