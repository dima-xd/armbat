package dev.armbat

import java.io.ByteArrayInputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.InetAddress
import java.net.URL
import java.net.URLConnection
import java.net.UnknownHostException
import java.security.cert.Certificate
import java.util.concurrent.ConcurrentHashMap
import javax.net.ssl.HttpsURLConnection
import javax.net.ssl.SSLPeerUnverifiedException

/**
 * Answers the archive's ad requests with an empty response.
 *
 * Games that ship an ad SDK often stop at the first screen while the SDK waits
 * for a fill. The request itself is ordinary Java networking, so it is visible
 * in the dex and can be pointed here: the archive keeps running, the SDK gets
 * an empty successful response (or a loopback address), and its own "no ad"
 * path takes over instead of an invisible interstitial holding the game
 * hostage. A thrown network error makes some SDKs schedule a retry that later
 * crashes on missing ad UI, so the response itself has to look complete.
 *
 * The block is deliberately general -- a list of ad networks, not a list of
 * packages -- because the container has no business knowing which game is
 * running. Requests to every other host pass through untouched.
 */
object GuestAds {
    private const val TAG = "ads"

    /**
     * Ad endpoints used by the SDKs that commonly ship inside offline games.
     * A host matches a domain exactly or as one of its subdomains.
     */
    private val DOMAINS = setOf(
        // Unity Ads.
        "unityads.unity3d.com",
        "unityads.unity3dusercontent.com",
        // Facebook Audience Network. `graph.facebook.com` is left alone on
        // purpose: it is the Graph API, which Facebook login and progress sync
        // use, and a host block cannot tell an auction request from a login one.
        "an.facebook.com",
        // Vungle.
        "vungle.com",
        // Fuse / Mopub-style mediators.
        "fusepowered.com",
        "mopub.com",
        // AdColony.
        "adcolony.com",
        // Rovio's own ad service.
        "ads.rovio.com",
        "rovioads.com",
        // Google ad exchange.
        "googleads.g.doubleclick.net",
        "pagead2.googlesyndication.com",
        "pubads.g.doubleclick.net",
        // Amazon ads.
        "aax.amazon-adsystem.com",
        // Other common networks reached by bundled SDKs.
        "applovin.com",
        "chartboost.com",
        "heyzap.com",
        "supersonicads.com",
        "ironsrc.com",
        "inmobi.com",
        "startapp.com",
        "tapjoy.com",
        "tapjoyads.com",
        "smaato.net",
        "millennialmedia.com",
        // SEGA's ads for its other games. The SDK crashes when the answer has
        // no entry for the running game.
        "grid.hardlightgames.com",
    )

    /** Hosts already reported, so a retry loop does not flood the log. */
    private val reported = ConcurrentHashMap.newKeySet<String>()

    /** Callbacks with no matching method, reported once each. */
    private val missed = ConcurrentHashMap.newKeySet<String>()

    /** Public peers refused while this archive's network switch is off. */
    private val offlineReported = ConcurrentHashMap.newKeySet<String>()

    /** Whether [host] belongs to an ad network. */
    @JvmStatic
    fun isAdHost(host: String?): Boolean {
        val name = host?.lowercase() ?: return false
        return DOMAINS.any { name == it || name.endsWith(".$it") }
    }

    /**
     * Finishes an RCS-style ad without displaying it.
     *
     * The Rovio RCS SDK wraps the ad UI in `AdsSdk.show()`; the view and video
     * it creates never complete inside the container, so the game waits for the
     * `onAdHidden` callback forever. The dex rewrite points `AdsSdk.show` here,
     * which fires the same listener callbacks the SDK itself would: the game
     * sees an ad shown and immediately completed, then continues its flow.
     */
    @JvmStatic
    fun skipAd(ad: Any) {
        deliver(ad, "onAdShown", null, null)
        // `true` is the "the player earned the reward" arm of the same callback
        // the SDK fires when its ad closes; a skipped ad has to count as one the
        // player watched, otherwise the game keeps the flow blocked.
        deliver(ad, "onAdHidden", java.lang.Boolean.TYPE, true)
        ArmbatLog.i(TAG, "ad display skipped")
    }

    /**
     * The RCS SDK keeps the game on its loading screen until the ad it was
     * asked to load reports ready, and the downloadable creative never
     * finishes in the container. Answer the load at once with the same
     * listener callback the SDK would fire, so the game's flow can continue
     * to the ad step, which [skipAd] then completes as well.
     */
    @JvmStatic
    fun skipLoad(ad: Any) {
        deliver(ad, "onAdReady", java.lang.Boolean.TYPE, true)
        ArmbatLog.i(TAG, "ad load skipped")
    }

    /**
     * Fires one listener callback on the ads object the SDK handed out.
     *
     * `AdsSdk` implements `AdsSdkBase$Listener` and declares these callbacks
     * itself, so the reflective call lands on the same path the SDK uses to
     * notify the game. If the shipped SDK spells the callback differently, the
     * game would otherwise wait for an event that never comes with nothing in
     * the log to show for it: report the class and the missing callback once.
     */
    private fun deliver(ad: Any, name: String, parameter: Class<*>?, value: Any?) {
        val type = ad.javaClass
        try {
            val method = if (parameter == null) type.getMethod(name) else type.getMethod(name, parameter)
            method.invoke(ad, value)
        } catch (error: Throwable) {
            if (missed.add("$type.$name")) {
                ArmbatLog.w(
                    TAG,
                    "no $name(${parameter?.name ?: ""}) on $type, the game may wait for it: $error",
                )
            }
        }
    }

    /**
     * Answers an ad request before any DNS lookup happens. Almost every SDK
     * builds its request through `URL.openConnection`, so this is the earliest
     * and cheapest place to stop it.
     */
    @JvmStatic
    fun openConnection(url: URL): URLConnection {
        val host = url.host
        refuseOffline(host)
        if (isAdHost(host)) {
            report(host)
            return EmptyHttpConnection(url)
        }
        return url.openConnection()
    }

    /** Guards connections that were built without [openConnection]. */
    @JvmStatic
    fun connect(connection: URLConnection) {
        check(connection)
        connection.connect()
    }

    /** Guards connections that connect implicitly on the first read. */
    @JvmStatic
    fun getInputStream(connection: URLConnection): InputStream {
        check(connection)
        return connection.inputStream
    }

    @JvmStatic
    fun getOutputStream(connection: URLConnection): OutputStream {
        check(connection)
        return connection.outputStream
    }

    /**
     * Resolves an ad host to loopback. Some SDKs treat a loopback config server
     * as a test environment and disable themselves quietly, which is exactly
     * the behaviour wanted here.
     */
    @JvmStatic
    fun getByName(host: String?): InetAddress {
        refuseOfflineHost(host)
        if (host != null && isAdHost(host)) {
            report(host)
            return InetAddress.getLoopbackAddress()
        }
        return InetAddress.getByName(host)
    }

    /** The multi-address form used by OkHttp and other clients. */
    @JvmStatic
    fun getAllByName(host: String?): Array<InetAddress> {
        refuseOfflineHost(host)
        if (host != null && isAdHost(host)) {
            report(host)
            return arrayOf(InetAddress.getLoopbackAddress())
        }
        return InetAddress.getAllByName(host)
    }

    private fun check(connection: URLConnection) {
        if (connection is EmptyHttpConnection) return
        val host = connection.url?.host ?: return
        refuseOffline(host)
        if (isAdHost(host)) {
            report(host)
            throw IOException("armbat: ad host blocked: $host")
        }
    }

    private fun refuseOffline(host: String?) {
        if (!GuestNetwork.blocked || host.isNullOrEmpty() || isLoopbackHost(host)) {
            return
        }
        if (offlineReported.add(host)) {
            ArmbatLog.i(TAG, "offline $host")
        }
        throw IOException("armbat: network disabled: $host")
    }

    private fun refuseOfflineHost(host: String?) {
        // A server socket is bound to one of these; no peer is behind them.
        val local = host.isNullOrEmpty() || host == "0.0.0.0" || host == "::"
        if (!GuestNetwork.blocked || local || isLoopbackHost(host)) {
            return
        }
        if (offlineReported.add(host)) {
            ArmbatLog.i(TAG, "offline $host")
        }
        throw UnknownHostException("armbat: network disabled: $host")
    }

    private fun isLoopbackHost(host: String): Boolean {
        val name = host.lowercase().removePrefix("[").removeSuffix("]")
        if (name == "localhost" || name == "::1") {
            return true
        }
        val parts = name.split('.')
        return parts.size == 4 &&
            parts[0] == "127" &&
            parts.all { part -> part.toIntOrNull() in 0..255 }
    }

    /**
     * A completed HTTP exchange with no headers and an empty body.
     *
     * An SDK casts what an https URL opens to HttpsURLConnection, and for an
     * http URL this still is the HttpURLConnection it expects.
     */
    private class EmptyHttpConnection(url: URL) : HttpsURLConnection(url) {
        override fun getCipherSuite(): String = "SSL_NULL_WITH_NULL_NULL"

        override fun getLocalCertificates(): Array<Certificate>? = null

        override fun getServerCertificates(): Array<Certificate> =
            throw SSLPeerUnverifiedException("armbat: ad host blocked: ${url.host}")

        override fun connect() {
            connected = true
        }

        override fun disconnect() = Unit

        override fun usingProxy(): Boolean = false

        override fun getResponseCode(): Int = HTTP_OK

        override fun getResponseMessage(): String = "OK"

        override fun getHeaderFields(): Map<String, List<String>> = emptyMap()

        override fun getInputStream(): InputStream = ByteArrayInputStream(ByteArray(0))

        override fun getOutputStream(): OutputStream = object : OutputStream() {
            override fun write(value: Int) = Unit

            override fun write(buffer: ByteArray, offset: Int, length: Int) = Unit
        }
    }

    private fun report(host: String) {
        if (reported.add(host)) {
            ArmbatLog.i(TAG, "blocked $host")
        }
    }
}
