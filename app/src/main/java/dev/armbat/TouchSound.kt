package dev.armbat

import android.content.Context
import android.media.AudioAttributes
import android.media.SoundPool
import android.net.Uri
import android.provider.Settings
import java.io.File
import kotlin.coroutines.resume
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext

/**
 * The sound the launcher's own buttons make. A guest never goes through here. It
 * plays as a system sound, so a silenced phone stays silent.
 */
object TouchSound {
    enum class Mode(val volume: Float = 1f) {
        OFF,

        // Android 4.4 plays its click 6 dB down (config_soundEffectVolumeDb).
        KITKAT(0.5f),
        BUBBLE,
        CUSTOM,
    }

    private const val PREFS = "armbat_ui"
    private const val KEY = "touch_sound"

    // SoundPool keeps the decoded sound in memory and cuts it at a megabyte.
    private const val MAX_BYTES = 1L shl 20

    private var pool: SoundPool? = null
    private var sound = 0
    private var volume = 1f

    /** The user's choice; until there is one, the click, if the phone has touch sounds on. */
    fun mode(context: Context): Mode {
        val name = prefs(context).getString(KEY, null)
        Mode.entries.firstOrNull { it.name == name }?.let { return it }
        val enabled = Settings.System.getInt(
            context.contentResolver, Settings.System.SOUND_EFFECTS_ENABLED, 1,
        ) != 0
        return if (enabled) Mode.KITKAT else Mode.OFF
    }

    fun play() {
        if (sound != 0) pool?.play(sound, volume, volume, 1, 0, 1f)
    }

    /** Makes the stored choice ready to play. */
    suspend fun load(context: Context) {
        val mode = mode(context)
        volume = mode.volume
        when (mode) {
            Mode.OFF -> replace(null, 0)
            Mode.KITKAT -> open { it.load(context, R.raw.touch_kitkat, 1) }
            Mode.BUBBLE -> open { it.load(context, R.raw.touch_bubble, 1) }
            Mode.CUSTOM -> open { it.load(file(context).path, 1) }
        }
    }

    suspend fun setMode(context: Context, mode: Mode) {
        prefs(context).edit().putString(KEY, mode.name).apply()
        load(context)
        play()
    }

    /** Takes a copy of the sound at [uri]; false when it is too large or cannot be played. */
    suspend fun setCustom(context: Context, uri: Uri): Boolean {
        val staged = File(context.cacheDir, "touch_sound")
        val copied = withContext(Dispatchers.IO) {
            runCatching {
                context.contentResolver.openInputStream(uri)?.use { input ->
                    staged.outputStream().use { output ->
                        val buffer = ByteArray(1 shl 16)
                        var total = 0L
                        while (true) {
                            val count = input.read(buffer)
                            if (count < 0) break
                            total += count
                            if (total > MAX_BYTES) return@runCatching false
                            output.write(buffer, 0, count)
                        }
                        total > 0
                    }
                } ?: false
            }.getOrDefault(false)
        }
        val usable = copied && open { it.load(staged.path, 1) }
        withContext(Dispatchers.IO) {
            if (usable) staged.copyTo(file(context), overwrite = true)
            staged.delete()
        }
        if (usable) setMode(context, Mode.CUSTOM) else load(context)
        return usable
    }

    private fun prefs(context: Context) =
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

    private fun file(context: Context): File =
        File(File(context.filesDir, "ui").apply { mkdirs() }, "touch_sound")

    private suspend fun open(load: (SoundPool) -> Int): Boolean {
        val next = SoundPool.Builder()
            .setMaxStreams(2)
            .setAudioAttributes(
                AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_ASSISTANCE_SONIFICATION)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
                    .build(),
            )
            .build()
        val loaded = suspendCancellableCoroutine { waiting ->
            waiting.invokeOnCancellation { next.release() }
            next.setOnLoadCompleteListener { _, id, status ->
                if (waiting.isActive) waiting.resume(if (status == 0) id else 0)
            }
            if (load(next) == 0 && waiting.isActive) waiting.resume(0)
        }
        if (loaded == 0) next.release() else replace(next, loaded)
        return loaded != 0
    }

    private fun replace(next: SoundPool?, id: Int) {
        pool?.release()
        pool = next
        sound = id
    }
}
