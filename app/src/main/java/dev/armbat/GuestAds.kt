package dev.armbat

import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.HttpURLConnection
import java.net.InetAddress
import java.net.URL
import java.net.URLConnection
import java.util.concurrent.ConcurrentHashMap

/**
 * Answers the archive's ad requests as if the ad network were unreachable.
 *
 * Games that ship an ad SDK often stop at the first screen while the SDK waits
 * for a fill. The request itself is ordinary Java networking, so it is visible
 * in the dex and can be pointed here: the archive keeps running, the SDK gets
 * an immediate network error (or a loopback address), and its own "no ad" path
 * takes over instead of an invisible interstitial holding the game hostage.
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
        // Facebook Audience Network. `graph.facebook.com` also carries the ad
        // auction; the rest of facebook.com is left alone.
        "an.facebook.com",
        "graph.facebook.com",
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
    )

    /** Hosts already reported, so a retry loop does not flood the log. */
    private val reported = ConcurrentHashMap.newKeySet<String>()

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
        try {
            val type = ad.javaClass
            type.getMethod("onAdShown").invoke(ad)
            type.getMethod("onAdHidden", java.lang.Boolean.TYPE).invoke(ad, true)
            ArmbatLog.i(TAG, "ad display skipped")
        } catch (error: Throwable) {
            ArmbatLog.w(TAG, "ad skip failed: $error")
        }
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
        try {
            ad.javaClass.getMethod("onAdReady", java.lang.Boolean.TYPE).invoke(ad, true)
            ArmbatLog.i(TAG, "ad load skipped")
        } catch (error: Throwable) {
            ArmbatLog.w(TAG, "ad load skip failed: $error")
        }
    }

    /**
     * Blocks the connection before any DNS lookup happens. Almost every SDK
     * builds its request through `URL.openConnection`, so this is the earliest
     * and cheapest place to stop it.
     */
    @JvmStatic
    fun openConnection(url: URL): URLConnection {
        val host = url.host
        if (isAdHost(host)) {
            report(host)
            throw IOException("armbat: ad host blocked: $host")
        }
        return url.openConnection()
    }

    /** Guards connections that were built without [openConnection]. */
    @JvmStatic
    fun connect(connection: HttpURLConnection) {
        check(connection)
        connection.connect()
    }

    /** Guards connections that connect implicitly on the first read. */
    @JvmStatic
    fun getInputStream(connection: HttpURLConnection): InputStream {
        check(connection)
        return connection.inputStream
    }

    @JvmStatic
    fun getOutputStream(connection: HttpURLConnection): OutputStream {
        check(connection)
        return connection.outputStream
    }

    /**
     * Resolves an ad host to loopback. Some SDKs treat a loopback config server
     * as a test environment and disable themselves quietly, which is exactly
     * the behaviour wanted here.
     */
    @JvmStatic
    fun getByName(host: String): InetAddress {
        if (isAdHost(host)) {
            report(host)
            return InetAddress.getLoopbackAddress()
        }
        return InetAddress.getByName(host)
    }

    /** The multi-address form used by OkHttp and other clients. */
    @JvmStatic
    fun getAllByName(host: String): Array<InetAddress> {
        if (isAdHost(host)) {
            report(host)
            return arrayOf(InetAddress.getLoopbackAddress())
        }
        return InetAddress.getAllByName(host)
    }

    private fun check(connection: HttpURLConnection) {
        val host = connection.url?.host ?: return
        if (isAdHost(host)) {
            report(host)
            throw IOException("armbat: ad host blocked: $host")
        }
    }

    /** Temporary: which ad player classes the native SDK actually constructs. */
    @JvmStatic
    fun diagRcsVideoPlayer() = diagnosed("rcs.ads.VideoPlayer")

    @JvmStatic
    fun diagRcsVideoAdsUi() = diagnosed("rcs.ads.VideoAdsUI")

    @JvmStatic
    fun diagRcsWebViewAd() = diagnosed("rcs.ads.WebViewAd")

    @JvmStatic
    fun diagFusionVideoPlayer() = diagnosed("fusion.VideoPlayer")

    @JvmStatic
    fun diagWebViewAdShow() = diagnosed("rcs.ads.WebViewAd.show")

    @JvmStatic
    fun diagWebViewAdLoad() = diagnosed("rcs.ads.WebViewAd.load")

    @JvmStatic
    fun diagWebViewAdSetRoot() = diagnosed("rcs.ads.WebViewAd.setRootViewGroup")

    @JvmStatic
    fun diagWebViewAdPlayVideo() = diagnosed("rcs.ads.WebViewAd.playVideo")

    private fun diagnosed(name: String) {
        ArmbatLog.i("adsdiag", "$name created")
    }

    private fun report(host: String) {
        if (reported.add(host)) {
            ArmbatLog.i(TAG, "blocked $host")
        }
    }
}
