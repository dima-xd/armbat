package dev.armbat

import android.media.AudioFormat
import android.media.AudioTrack
import android.os.SystemClock
import java.lang.reflect.Field
import java.util.Collections
import java.util.WeakHashMap
import kotlin.math.abs

/**
 * Glu primes one silent block and refills from its position listener. With a
 * notification period equal to that block the queue is empty by the time
 * the mixer starts. Keep a refill reserve queued, without changing how many
 * frames the guest produces per second.
 */
internal object GluAudio {
    private const val TAG = "Armbat"
    private const val FRAME_BYTES = 4
    private const val GUN_BROS_PERIOD = 1772
    private const val GUN_BROS_RESERVE_MS = 55
    private const val FULL_SCALE = 32768
    private const val KNEE = FULL_SCALE * 4 / 5
    private const val KNEE_WIDTH = FULL_SCALE - KNEE
    private const val FADE = FULL_SCALE / 16
    private const val REPORT_NS = 5_000_000_000L
    private val seen = Collections.synchronizedMap(WeakHashMap<AudioTrack, Boolean>())

    fun prepare(owner: Any, field: Field, original: AudioTrack) {
        if (field.name != "m_PCMMediaPlayer" ||
            field.declaringClass.name != "com.glu.platform.android.GluPlatformActivity" ||
            owner !is AudioTrack.OnPlaybackPositionUpdateListener ||
            seen.containsKey(original)) return

        var pending: AudioTrack? = null
        try {
            if (original.state != AudioTrack.STATE_INITIALIZED ||
                original.playState != AudioTrack.PLAYSTATE_STOPPED ||
                original.playbackHeadPosition != 0 || original.notificationMarkerPosition != 0 ||
                original.audioFormat != AudioFormat.ENCODING_PCM_16BIT ||
                original.channelCount != 2 || original.sampleRate != 22050) return
            val originalPeriod = original.positionNotificationPeriod
            if (originalPeriod !in 1..original.sampleRate || field.get(owner) !== original) return
            val pcm = field.declaringClass.getDeclaredField("m_PCMBuffer").apply {
                isAccessible = true
            }
            val buffer = pcm.get(owner) as? ByteArray ?: return
            if (buffer.size != originalPeriod * FRAME_BYTES || buffer.any { it != 0.toByte() }) return
            // Gun Bros passes this byte count to both its native mixer and
            // AudioTrack.write. Use four ~20 ms refills per original block.
            val gunBros = owner.javaClass.name == "com.glu.android.gunbros_free.GunBros"
            val sizes = if (gunBros && originalPeriod == GUN_BROS_PERIOD) {
                try {
                    val bytes = field.declaringClass.getDeclaredField("m_PCMBufferSizeInBytes")
                    val frames = field.declaringClass.getDeclaredField("m_PCMBufferSizeInFrames")
                    bytes.isAccessible = true
                    frames.isAccessible = true
                    if (bytes.type == Int::class.javaPrimitiveType &&
                        frames.type == Int::class.javaPrimitiveType &&
                        bytes.getInt(owner) == buffer.size && frames.getInt(owner) == originalPeriod
                    ) {
                        bytes to frames
                    } else null
                } catch (_: ReflectiveOperationException) {
                    null
                }
            } else null
            val period = if (sizes != null) originalPeriod / 4 else originalPeriod
            // GetPrimitiveArrayCritical copies the entire array both ways.
            // Keep one reusable array sized to the actual mixer request.
            val block = if (sizes != null) ByteArray(period * FRAME_BYTES) else buffer
            if (seen.put(original, true) != null) return

            // The constructor fixes capacity. Prepare the replacement before
            // publishing it so a short write leaves the guest's track intact.
            val track = GluTrack(original, buffer.size, block.size)
            pending = track
            check(track.bufferSizeInFrames >= originalPeriod * 2) { "capacity" }
            val threshold = track.setStartThresholdInFrames(period)
            check(threshold in 1..(originalPeriod * 2)) { "threshold=$threshold" }
            // Use the same default callback looper as Glu's original track.
            track.setPlaybackPositionUpdateListener(Refill(owner, field, pcm, block))
            val result = track.setPositionNotificationPeriod(period)
            check(result == AudioTrack.SUCCESS) { "period result=$result" }

            // Do not reuse the guest's writable buffer for startup silence.
            val primeFrames = startupFrames(originalPeriod, period, track.sampleRate, threshold)
            val silence = ByteArray(primeFrames * FRAME_BYTES)
            var offset = 0
            while (offset < silence.size) {
                val written = track.write(silence, offset, silence.size - offset,
                    AudioTrack.WRITE_NON_BLOCKING)
                check(written > 0 && written % FRAME_BYTES == 0) { "prime=$written at $offset" }
                offset += written
            }
            if (field.get(owner) !== original || pcm.get(owner) !== buffer ||
                original.state != AudioTrack.STATE_INITIALIZED ||
                original.playState != AudioTrack.PLAYSTATE_STOPPED ||
                original.playbackHeadPosition != 0 || original.positionNotificationPeriod != originalPeriod ||
                original.notificationMarkerPosition != 0 || buffer.any { it != 0.toByte() }) return
            seen[track] = true
            if (sizes == null) {
                field.set(owner, track)
            } else {
                val (bytes, frames) = sizes
                if (bytes.getInt(owner) != buffer.size || frames.getInt(owner) != originalPeriod) return
                // Shrink the request before the array. Restore the larger
                // array first if publishing the new track fails.
                try {
                    bytes.setInt(owner, block.size)
                    frames.setInt(owner, period)
                    pcm.set(owner, block)
                    field.set(owner, track)
                } catch (failure: Exception) {
                    pcm.set(owner, buffer)
                    bytes.setInt(owner, buffer.size)
                    frames.setInt(owner, originalPeriod)
                    throw failure
                }
            }
            pending = null
            // Publication succeeded. Cleanup must not roll back the new track.
            try {
                original.release()
            } catch (failure: IllegalStateException) {
                ArmbatLog.i(TAG, "audio: Glu original already released")
            }
            ArmbatLog.i(TAG, "audio: Glu primed period=$period frames=${track.bufferSizeInFrames} " +
                "rate=${track.sampleRate} periodUs=${period * 1_000_000L / track.sampleRate} " +
                "threshold=$threshold primedFrames=$primeFrames")
        } catch (failure: Exception) {
            ArmbatLog.i(TAG, "audio: Glu setup failed ${failure.javaClass.simpleName}: " +
                "${failure.message}")
        } finally {
            pending?.release()
        }
    }

    internal fun startupFrames(originalPeriod: Int, period: Int, rate: Int, threshold: Int): Int {
        val reserve = if (period < originalPeriod) {
            minOf(originalPeriod, (rate * GUN_BROS_RESERVE_MS + 999) / 1000)
        } else {
            period
        }
        return maxOf(period + reserve, threshold)
    }

    private fun readSample(data: ByteArray, i: Int) =
        (data[i].toInt() and 255) or (data[i + 1].toInt() shl 8)

    // Fade in the 1:2:1 filter near full scale. A hard switch at
    // 32767 would make a one-bit change audible as a sudden jump.
    private fun smooth(value: Int, neighbor: Int): Int {
        val peak = maxOf(abs(value), abs(neighbor))
        val weight = maxOf(0, peak - (FULL_SCALE - FADE))
        return (neighbor - value) * weight
    }

    // Render into the track's scratch space, leaving the guest array intact.
    internal fun soften(data: ByteArray, output: ByteArray): Int {
        val size = output.size
        require(size <= data.size && size % FRAME_BYTES == 0)
        var changed = 0
        var i = 0
        while (i < size) {
            val value = readSample(data, i)
            // Exchange equal amounts between adjacent frames of the same
            // channel. Never read across a period boundary.
            var sum = 0
            if (i >= FRAME_BYTES)
                sum += smooth(value, readSample(data, i - FRAME_BYTES))
            if (i + FRAME_BYTES < size)
                sum += smooth(value, readSample(data, i + FRAME_BYTES))
            var result = value + sum / (4 * FADE)

            // A quadratic knee above 80% leaves about 1 dB of headroom.
            val excess = abs(result) - KNEE
            if (excess > 0) {
                val reduction = (excess * excess + KNEE_WIDTH) / (2 * KNEE_WIDTH)
                result += if (result < 0) reduction else -reduction
            }
            if (result != value) changed++
            output[i] = result.toByte()
            output[i + 1] = (result shr 8).toByte()
            i += 2
        }
        return changed
    }

    // Glu writes one stereo PCM16 period from its listener. Its mixer already
    // clamps overlapping effects, so soften sharp edges before submission.
    // Keep the original bytes intact for the guest and the refill counters.
    private class GluTrack(original: AudioTrack, capacityBytes: Int, bytes: Int) : AudioTrack(
        original.audioAttributes, original.format, capacityBytes * 2,
        AudioTrack.MODE_STREAM, original.audioSessionId
    ) {
        private val output = ByteArray(bytes)
        @Volatile
        var softened = 0L
            private set

        @Synchronized
        override fun write(data: ByteArray, offset: Int, size: Int): Int {
            if (offset != 0 || size != output.size || size > data.size)
                return super.write(data, offset, size)

            val changed = soften(data, output)
            val written = super.write(output, 0, size)
            if (written == size) {
                softened += changed
            } else {
                // Only count samples actually accepted by AudioTrack.
                var j = 0
                while (j + 1 < written) {
                    if (readSample(data, j) != readSample(output, j)) softened++
                    j += 2
                }
            }
            return written
        }
    }

    private class Refill(
        private val owner: AudioTrack.OnPlaybackPositionUpdateListener,
        private val field: Field,
        private val pcm: Field,
        private val block: ByteArray
    ) : AudioTrack.OnPlaybackPositionUpdateListener {
        private var last = 0L
        private var report = 0L
        private var silent = 0
        private var near = 0L
        private var samples = 0L
        private var gap = 0L
        private var duration = 0L
        private var calls = 0
        private var lastSoftened = 0L

        // A callback may already be queued when the guest destroys its player.
        private fun active(track: AudioTrack) =
            field.get(owner) === track && track.state == AudioTrack.STATE_INITIALIZED &&
                track.playState == AudioTrack.PLAYSTATE_PLAYING && pcm.get(owner) === block

        override fun onMarkerReached(track: AudioTrack) {
            if (active(track)) owner.onMarkerReached(track)
        }

        override fun onPeriodicNotification(track: AudioTrack) {
            if (!active(track)) return
            val now = SystemClock.elapsedRealtimeNanos()
            if (report == 0L) report = now
            if (last != 0L) gap = maxOf(gap, now - last)
            last = now
            owner.onPeriodicNotification(track)
            duration = maxOf(duration, SystemClock.elapsedRealtimeNanos() - now)
            // Glu leaves the just-submitted stereo PCM16 block in this array.
            // Count samples only, without copying or logging audio data.
            if (pcm.get(owner) !== block) return
            val data = block
            var quiet = true
            var i = 0
            while (i + 1 < data.size) {
                val sample = readSample(data, i)
                if (sample != 0) quiet = false
                if (sample >= 32440 || sample <= -32440) near++
                i += 2
            }
            samples += data.size / 2
            if (quiet) silent++
            calls++
            if (now - report < REPORT_NS || !active(track)) return
            val softened = (track as GluTrack).softened
            ArmbatLog.i(TAG, "audio: Glu calls=$calls maxGapUs=${gap / 1000} " +
                "maxRefillUs=${duration / 1000} head=${track.playbackHeadPosition} " +
                "underruns=${track.underrunCount} silent=$silent near=$near samples=$samples " +
                "softened=${softened - lastSoftened}")
            lastSoftened = softened
            report = now
            gap = 0
            duration = 0
            silent = 0
            near = 0
            samples = 0
            calls = 0
        }
    }
}
