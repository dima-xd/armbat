package dev.armbat

import javax.net.ssl.SSLSocket

/**
 * TLS versions an archive names that the platform no longer has.
 *
 * An archive of the Android 4 to 9 era may pin its sockets to the protocols of
 * its day: `setEnabledProtocols(arrayOf("TLSv1"))` was valid on every device
 * it shipped for. A current platform dropped TLS 1.0 and 1.1, and Conscrypt
 * answers such a list with an IllegalArgumentException instead of the
 * IOException a connection failure is. Nothing in an engine's network code
 * catches that: an analytics SDK that installs its socket factory as the
 * process default took Unity's own WWW thread down with it, and the whole
 * archive with that thread.
 *
 * The request is honoured exactly when the platform can honour it. When it
 * cannot, the socket keeps the protocols of the list the platform still
 * supports, or its own defaults when none are left -- the connection then
 * negotiates what the peer and the platform share, and fails the ordinary way
 * when they share nothing.
 */
object GuestTls {

    @JvmStatic
    fun setEnabledProtocols(socket: SSLSocket, protocols: Array<String>?) {
        try {
            socket.enabledProtocols = protocols
            return
        } catch (rejected: IllegalArgumentException) {
            if (protocols == null) {
                throw rejected
            }
        }
        val supported = socket.supportedProtocols.toSet()
        val kept = protocols.filter { it in supported }
        ArmbatLog.i(
            "Armbat",
            "tls: ${protocols.joinToString()} not all supported; " +
                if (kept.isEmpty()) "keeping the socket's defaults" else "enabling ${kept.joinToString()}",
        )
        if (kept.isNotEmpty()) {
            socket.enabledProtocols = kept.toTypedArray()
        }
    }
}
