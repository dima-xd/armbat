package dev.armbat

import android.media.AudioTrack
import java.lang.reflect.Field
import java.lang.reflect.Modifier
import java.util.concurrent.ConcurrentHashMap

/**
 * Repairs the start threshold of a streaming AudioTrack that can never be
 * reached.
 *
 * A MODE_STREAM track starts playing when the frames queued for it reach the
 * start threshold, and that threshold defaults to the whole buffer. A mixer that
 * primes four periods of `getMinBufferSize()` writes `4 * (capacity / 8)` frames,
 * which is a few frames short whenever the capacity is not a multiple of four.
 * The track then never starts, the server drops it on the underrun timeout, and
 * the mixer -- whose only refill trigger is the position notification -- is never
 * asked for another block: its sound channels stay busy and it eventually runs
 * out of them.
 *
 * The track is found by field type and never by an archive's field names: the
 * mixer usually keeps it behind a helper object of its own, so one level of
 * archive-defined types is followed. Paths are cached per receiver class, which
 * keeps the check cheap after the first call.
 */
object GuestAudio {
    private const val TAG = "Armbat"
    private const val maxDepth = 2
    private val paths = ConcurrentHashMap<Class<*>, List<List<Field>>>()

    /** Called from the JNI bridge after a guest to Java call returns. */
    @JvmStatic
    fun adjust(receiver: Any?) {
        if (receiver == null) return
        val type = receiver.javaClass
        val found = paths[type] ?: scan(type).also { paths.putIfAbsent(type, it) }
        if (found.isEmpty()) return
        for (path in found) {
            val track = follow(receiver, path) as? AudioTrack ?: continue
            repair(track)
            if (path.size == 1) GluAudio.prepare(receiver, path[0], track)
        }
    }

    private fun repair(track: AudioTrack) {
        try {
            if (track.state != AudioTrack.STATE_INITIALIZED) return
            val capacity = track.bufferCapacityInFrames
            if (capacity <= 4 || capacity % 4 == 0) return
            val threshold = track.startThresholdInFrames
            if (threshold != capacity) return
            val applied = track.setStartThresholdInFrames(capacity - capacity % 4)
            ArmbatLog.i(TAG, "audio: adjusted start threshold capacity=$capacity " +
                "old=$threshold new=$applied reason=4-frame-alignment")
        } catch (failure: Throwable) {
            // A track past play() refuses the change; it keeps its old behaviour.
        }
    }

    private fun scan(type: Class<*>): List<List<Field>> {
        val found = ArrayList<List<Field>>()
        scan(type, ArrayList(), found)
        return found
    }

    private fun scan(type: Class<*>, path: MutableList<Field>, found: MutableList<List<Field>>) {
        var level: Class<*>? = type
        while (level != null) {
            val declared = try {
                level.declaredFields
            } catch (failure: Throwable) {
                emptyArray<Field>()
            }
            for (field in declared) {
                if (Modifier.isStatic(field.modifiers)) continue
                val member = field.type
                if (AudioTrack::class.java.isAssignableFrom(member)) {
                    field.isAccessible = true
                    path.add(field)
                    found.add(ArrayList(path))
                    path.removeAt(path.size - 1)
                } else if (path.size + 1 < maxDepth && !platform(member.name)) {
                    field.isAccessible = true
                    path.add(field)
                    scan(member, path, found)
                    path.removeAt(path.size - 1)
                }
            }
            level = level.superclass
        }
    }

    private fun follow(receiver: Any, path: List<Field>): Any? {
        var current: Any? = receiver
        for (field in path) {
            current = try {
                field.get(current)
            } catch (failure: Throwable) {
                null
            }
            if (current == null) return null
        }
        return current
    }

    private fun platform(name: String): Boolean =
        name.startsWith("java.") || name.startsWith("android.") || name.startsWith("androidx.") ||
            name.startsWith("dalvik.") || name.startsWith("kotlin.") || name.startsWith("[")
}
