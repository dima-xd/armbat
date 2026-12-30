package dev.armbat

import java.io.File

/** Per-archive entries that silence a protection SDK; see guides/silence.md for the format. */
object Silence {

    /**
     * Entries shipped for archives known to end the process on a container.
     * Data, not a branch in the emulator: the same mechanism the user edits.
     */
    private const val CRISIS_FIRE =
        "libstub\nflag:android.support.v4.security.coM5#true=true"

    private const val CHAOS_RINGS = "call:java.lang.Runtime#exec"

    private val DEFAULTS = mapOf(
        "com.crisisfire.cmge.classichug" to CRISIS_FIRE,
        "com.crisisfire.android.uc" to CRISIS_FIRE,
        "com.square_enix.chaosrings.googleplay" to CHAOS_RINGS,
    )

    class Plan(
        /** Library or method names for [GuestNatives.silence], one per line. */
        val silenced: String,
        /** Java methods native callers get zero from, "class#method" per line. */
        val calls: String,
        /** Static fields to hold, "class#field=value". */
        val holds: List<String>,
    )

    enum class State {
        /** No file; the shipped entries apply. */
        DEFAULT,

        /** The file exists and holds at least one entry. */
        EDITED,

        /** No entries in force: no file and no shipped default, or an empty file. */
        OFF,
    }

    fun file(packageName: String): File = File(GuestStorage.root(), "silence/$packageName")

    /**
     * The entries in force: the file if it exists, else the shipped default.
     * An empty file is a decision of its own ("no entries"), not a missing one.
     */
    fun effective(packageName: String): String? {
        val marker = file(packageName)
        if (marker.isFile) {
            return runCatching { marker.readText() }.getOrNull() ?: ""
        }
        return DEFAULTS[packageName]
    }

    fun state(packageName: String): State {
        val marker = file(packageName)
        if (marker.isFile) {
            val text = runCatching { marker.readText() }.getOrNull()
            return if (text.isNullOrBlank()) State.OFF else State.EDITED
        }
        return if (DEFAULTS.containsKey(packageName)) State.DEFAULT else State.OFF
    }

    fun plan(packageName: String): Plan? = parse(effective(packageName) ?: return null)

    fun parse(text: String): Plan? {
        val silenced = StringBuilder()
        val calls = StringBuilder()
        val holds = ArrayList<String>()
        for (line in text.lineSequence()) {
            val entry = line.trim()
            if (entry.isEmpty() || entry.startsWith("#")) {
                continue
            }
            when {
                entry.startsWith("flag:") -> holds.add(entry.removePrefix("flag:").trim())
                entry.startsWith("call:") -> {
                    val call = entry.removePrefix("call:").trim()
                    if (call.isNotEmpty()) calls.append(call).append('\n')
                }
                else -> silenced.append(entry).append('\n')
            }
        }
        if (silenced.isEmpty() && calls.isEmpty() && holds.isEmpty()) {
            return null
        }
        return Plan(silenced.toString().trim(), calls.toString().trim(), holds)
    }

    /** Writes the file as given; an empty text turns the entries off. */
    fun save(packageName: String, text: String) {
        val marker = file(packageName)
        runCatching {
            marker.parentFile?.mkdirs()
            marker.writeText(text)
        }
    }

    /** Drops the file, which returns the package to its shipped default, if any. */
    fun reset(packageName: String) {
        runCatching { file(packageName).delete() }
    }
}
