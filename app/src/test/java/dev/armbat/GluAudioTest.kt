package dev.armbat

import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Test

class GluAudioTest {
    @Test
    fun shorterRefillsKeepTheReserveAndRespectTheDeviceThreshold() {
        assertEquals(1656, GluAudio.startupFrames(1772, 443, 22050, 443))
        assertEquals(2048, GluAudio.startupFrames(1772, 443, 22050, 2048))
        assertEquals(3544, GluAudio.startupFrames(1772, 1772, 22050, 1772))
    }

    private fun pcm(vararg samples: Int): ByteArray {
        val buffer = ByteBuffer.allocate(samples.size * 2).order(ByteOrder.LITTLE_ENDIAN)
        for (value in samples) buffer.putShort(value.toShort())
        return buffer.array()
    }

    @Test
    fun quietFramesPassThroughUnchanged() {
        val input = pcm(0, 0, -12000, 26000, 42, -42)
        val output = ByteArray(input.size)
        assertEquals(0, GluAudio.soften(input, output))
        assertArrayEquals(input, output)
    }

    @Test
    fun saturatedChannelDoesNotChangeItsNeighborOrTheGuestBuffer() {
        val input = pcm(-32768, 12, -32768, 0, -32768, -9)
        val original = input.copyOf()
        val output = ByteArray(input.size)
        assertEquals(3, GluAudio.soften(input, output))
        assertArrayEquals(original, input)
        assertArrayEquals(pcm(-29491, 12, -29491, 0, -29491, -9), output)
    }

    @Test
    fun smoothsBothEdgesOfAnIsolatedPeak() {
        val input = pcm(0, 0, 0, -32768, 0, 0)
        val output = ByteArray(input.size)
        assertEquals(3, GluAudio.soften(input, output))
        assertArrayEquals(pcm(0, -8192, 0, -16384, 0, -8192), output)
    }
}
