package dev.armbat

import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.net.UnknownHostException
import javax.net.ssl.HttpsURLConnection
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestAdsTest {
    @Test
    fun blockedAdHostAnswersWithAnEmptyResponse() {
        val connection = GuestAds.openConnection(
            URL("https://googleads.g.doubleclick.net/pagead/ads"),
        ) as HttpURLConnection

        connection.connect()
        assertEquals(200, connection.responseCode)
        assertEquals(-1, connection.inputStream.read())
        assertTrue(connection.headerFields.isEmpty())
        connection.outputStream.use { it.write(byteArrayOf(1, 2, 3)) }
        connection.disconnect()
    }

    /** What an SDK does with an https URL; a plain HttpURLConnection fails the cast. */
    @Test
    fun blockedHttpsHostAnswersAsHttps() {
        val connection = GuestAds.openConnection(
            URL("https://googleads.g.doubleclick.net/pagead/ads"),
        ) as HttpsURLConnection

        connection.connect()
        assertEquals(200, connection.responseCode)
        assertThrows(IOException::class.java) { connection.serverCertificates }
    }

    @Test
    fun blockedConnectionPassesThroughTheRewrittenCalls() {
        val connection = GuestAds.openConnection(
            URL("https://pagead2.googlesyndication.com/pagead/js/adsbygoogle.js"),
        )

        GuestAds.connect(connection)
        GuestAds.getOutputStream(connection).use { it.write(1) }
        assertEquals(-1, GuestAds.getInputStream(connection).read())
    }

    @Test
    fun directConnectionToAdHostIsStillBlocked() {
        val connection = URL("https://pubads.g.doubleclick.net/").openConnection()

        assertThrows(IOException::class.java) { GuestAds.connect(connection) }
        assertThrows(IOException::class.java) { GuestAds.getInputStream(connection) }
    }

    @Test
    fun otherHostsKeepTheirOwnConnection() {
        val blocked = GuestAds.openConnection(URL("https://googleads.g.doubleclick.net/"))
        val allowed = GuestAds.openConnection(URL("http://127.0.0.1:1/"))

        assertNotEquals(blocked.javaClass, allowed.javaClass)
        assertEquals("127.0.0.1", allowed.url.host)
    }

    @Test
    fun adHostResolvesToLoopback() {
        assertTrue(GuestAds.getByName("googleads.g.doubleclick.net").isLoopbackAddress)
        assertNotNull(GuestAds.getAllByName("pubads.g.doubleclick.net").firstOrNull())
    }

    @Test
    fun offlineArchiveRefusesPublicHostsImmediately() {
        GuestNetwork.blocked = true
        try {
            assertThrows(IOException::class.java) {
                GuestAds.openConnection(URL("http://54.227.247.235:8080/SonicDash/GetOffer.hl"))
            }
            assertThrows(IOException::class.java) {
                GuestAds.connect(URL("http://example.com/").openConnection())
            }
            assertThrows(UnknownHostException::class.java) { GuestAds.getByName("example.com") }
            assertThrows(UnknownHostException::class.java) {
                GuestAds.getAllByName("example.com")
            }
            assertThrows(IOException::class.java) {
                GuestAds.openConnection(URL("http://example.com/"))
            }
            assertTrue(GuestAds.getByName("127.0.0.1").isLoopbackAddress)
            assertTrue(GuestAds.getAllByName("localhost").first().isLoopbackAddress)
            assertTrue(GuestAds.getByName("0.0.0.0").isAnyLocalAddress)
            assertTrue(GuestAds.getByName("::").isAnyLocalAddress)
            assertTrue(GuestAds.getByName("").isLoopbackAddress)
            assertTrue(GuestAds.getByName(null).isLoopbackAddress)
            assertTrue(GuestAds.getAllByName(null).first().isLoopbackAddress)
            // A client that resolves first connects to it next.
            assertThrows(UnknownHostException::class.java) { GuestAds.getByName("54.227.247.235") }
            assertNotNull(GuestAds.openConnection(URL("file:/tmp/test")))
            assertNotNull(GuestAds.openConnection(URL("http://127.0.0.1:1/")))
        } finally {
            GuestNetwork.blocked = false
        }
    }
}
