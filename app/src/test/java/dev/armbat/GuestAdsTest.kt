package dev.armbat

import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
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
}
