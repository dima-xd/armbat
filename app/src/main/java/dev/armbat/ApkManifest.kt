package dev.armbat

import android.content.IntentFilter
import android.content.res.Resources
import android.os.PatternMatcher
import android.util.TypedValue
import java.util.zip.ZipFile

/**
 * The activity an archive declares as the one its icon starts, and the intent
 * filters of its components.
 *
 * The package manager answers an archive's components but drops their intent
 * filters, so the entry point cannot be recognised from PackageInfo alone. The
 * container started the first activity the manifest lists, and an archive may
 * list a helper before its entry point -- a store sign-in wrapper, a licence
 * check -- which then asks the platform for a service the guest does not have
 * and shows a dialog instead of the game.
 *
 * Only the manifest knows, and only in its compiled form, so that form is read
 * here: the string pool, the element names, and the handful of attributes that
 * identify a component. Anything malformed answers nothing and the caller keeps
 * its own fallback.
 */
internal object ApkManifest {
    private const val CHUNK_STRING_POOL = 0x0001
    private const val CHUNK_XML = 0x0003
    private const val CHUNK_START_ELEMENT = 0x0102
    private const val CHUNK_END_ELEMENT = 0x0103

    private const val TYPE_REFERENCE = 0x01
    private const val TYPE_STRING = 0x03
    private const val TYPE_INT_DEC = 0x10
    private const val TYPE_INT_HEX = 0x11
    private const val TYPE_INT_BOOLEAN = 0x12

    private const val ACTION_MAIN = "android.intent.action.MAIN"
    private const val CATEGORY_LAUNCHER = "android.intent.category.LAUNCHER"
    private const val CATEGORY_LEANBACK = "android.intent.category.LEANBACK_LAUNCHER"

    private val COMPONENTS =
        setOf("activity", "activity-alias", "receiver", "service", "provider")

    /** The compiled manifest, at the archive's root. */
    const val FILE = "AndroidManifest.xml"

    /** The component kinds a manifest gives intent filters to. */
    enum class Kind { ACTIVITY, RECEIVER, SERVICE, PROVIDER }

    /**
     * Values a manifest names by resource id instead of writing them out. The
     * package parser reads an intent filter's priority and its <data> through
     * the archive's resources; the entry point is found without them.
     */
    internal interface Values {
        /** The string, unless it changes with the configuration (getNonConfigurationString). */
        fun string(id: Int): String?

        /** The integer (TypedArray.getInt). */
        fun integer(id: Int): Int?
    }

    /**
     * An intent filter and what the platform copies from it into each match
     * (ComponentResolver's newResult): its label, a resource or text written
     * out, and its icon.
     */
    class DeclaredFilter(
        val filter: IntentFilter,
        val labelRes: Int,
        val nonLocalizedLabel: CharSequence?,
        val icon: Int,
    )

    /** The entry point declared by [manifest], or null when it declares none. */
    fun launcherActivity(manifest: ByteArray): String? =
        runCatching { components(Bin(manifest), null, false)?.let(::chooseLauncher) }.getOrNull()

    /**
     * The intent filters of each component the archive at [path] declares, by
     * kind and expanded class name, references read through [resources]. The
     * package manager answers an archive's components without them, and
     * matching an intent to a component needs them. A filter's round icon is
     * read first when [useRoundIcon], as the platform's parser does. Empty when
     * the archive or its manifest cannot be read.
     */
    fun componentFilters(
        path: String,
        resources: Resources?,
        useRoundIcon: Boolean,
    ): Map<Kind, Map<String, List<DeclaredFilter>>> =
        runCatching {
            val manifest = ZipFile(path).use { zip ->
                val entry = zip.getEntry(FILE) ?: return@runCatching emptyMap()
                zip.getInputStream(entry).use { it.readBytes() }
            }
            filters(manifest, resources?.let(::ResourceValues), useRoundIcon).mapValues { (_, named) ->
                named.mapValues { (_, filters) -> filters.map(Filter::toDeclaredFilter) }
            }
        }.getOrDefault(emptyMap())

    /**
     * The texture compression formats the archive at [path] is built for, as
     * its <supports-gl-texture> elements name them. A store offered each edition
     * of a game to the devices with that extension.
     */
    fun glTextures(path: String): Set<String> =
        runCatching {
            ZipFile(path).use { zip ->
                val entry = zip.getEntry(FILE) ?: return@runCatching emptySet<String>()
                glTextures(zip.getInputStream(entry).use { it.readBytes() })
            }
        }.getOrDefault(emptySet())

    internal fun glTextures(manifest: ByteArray): Set<String> =
        LinkedHashSet<String>().also { found ->
            runCatching { components(Bin(manifest), null, false, found) }
        }

    /** The filters of each component [manifest] declares, by kind and expanded class name. */
    internal fun filters(
        manifest: ByteArray,
        values: Values?,
        useRoundIcon: Boolean = false,
    ): Map<Kind, Map<String, List<Filter>>> =
        runCatching {
            components(Bin(manifest), values, useRoundIcon).orEmpty().groupBy { it.kind }
                .mapValues { (_, declared) -> declared.associate { it.name to it.filters } }
        }.getOrDefault(emptyMap())

    private fun components(
        bin: Bin,
        values: Values?,
        useRoundIcon: Boolean,
        glTextures: MutableSet<String>? = null,
    ): List<Candidate>? {
        require(bin.u16(0) == CHUNK_XML)
        val end = minOf(bin.size, bin.u32(4))
        var strings: List<String>? = null
        var offset = 8
        var packageName: String? = null
        val candidates = ArrayList<Candidate>()
        var current: Candidate? = null
        var filter: Filter? = null
        // Depth inside a component declared within another one, which the
        // platform's parser skips with everything in it.
        var skipped = 0

        while (offset + 8 <= end) {
            val type = bin.u16(offset)
            val header = bin.u16(offset + 2)
            val size = bin.u32(offset + 4)
            require(header >= 8 && size >= header && offset + size <= end)
            when (type) {
                CHUNK_STRING_POOL -> strings = readStrings(bin, offset)

                CHUNK_START_ELEMENT -> {
                    val pool = strings ?: return null
                    val name = pool[bin.u32(offset + header + 4)]
                    val attributes = readAttributes(bin, offset, header, pool)
                    if (skipped > 0 || current != null && name in COMPONENTS) {
                        skipped++
                    } else when (name) {
                        "manifest" -> packageName = attributes["package"]?.text

                        "supports-gl-texture" ->
                            attributes["name"]?.text?.let { glTextures?.add(it) }

                        "activity", "activity-alias" -> {
                            current = Candidate(
                                name = resolve(
                                    attributes["name"]?.text ?: return null,
                                    packageName,
                                ),
                                alias = name == "activity-alias",
                                target = attributes["targetActivity"]?.text?.let {
                                    resolve(it, packageName)
                                },
                                enabled = attributes["enabled"]?.flag ?: true,
                                kind = Kind.ACTIVITY,
                            )
                        }

                        // Another component that cannot be named is skipped; it
                        // must not cost the archive its entry point.
                        "receiver", "service", "provider" -> {
                            current = attributes["name"]?.text?.let {
                                Candidate(
                                    name = resolve(it, packageName),
                                    alias = false,
                                    target = null,
                                    enabled = attributes["enabled"]?.flag ?: true,
                                    kind = when (name) {
                                        "receiver" -> Kind.RECEIVER
                                        "service" -> Kind.SERVICE
                                        else -> Kind.PROVIDER
                                    },
                                )
                            }
                        }

                        "intent-filter" -> current?.let {
                            val priority = attributes["priority"]?.let { value ->
                                value.number ?: value.reference?.let { id -> values?.integer(id) }
                            }
                            // As ParsedIntentInfoUtils reads them: a label that is
                            // not a resource is its own text, and an icon is a
                            // resource or nothing.
                            val label = attributes["label"]
                            val round = attributes["roundIcon"]?.reference?.takeIf { useRoundIcon }
                            filter = Filter(
                                priority = priority ?: 0,
                                labelRes = label?.reference ?: 0,
                                nonLocalizedLabel = label?.takeIf { it.reference == null }?.text,
                                icon = round?.takeIf { it != 0 } ?: attributes["icon"]?.reference ?: 0,
                            ).also(it.filters::add)
                        }

                        // Names are read as written: the package parser does not
                        // resolve a reference here either.
                        "action" -> attributes["name"]?.text?.let { filter?.actions?.add(it) }
                        "category" -> attributes["name"]?.text?.let { filter?.categories?.add(it) }
                        "data" -> filter?.data?.add(
                            attributes.mapNotNull { (key, value) ->
                                (value.text ?: value.reference?.let { id -> values?.string(id) })
                                    ?.let { key to it }
                            }.toMap(),
                        )
                    }
                }

                CHUNK_END_ELEMENT -> {
                    val pool = strings ?: return null
                    val name = pool[bin.u32(offset + header + 4)]
                    if (skipped > 0) {
                        skipped--
                    } else when (name) {
                        "intent-filter" -> filter = null
                        in COMPONENTS -> {
                            current?.let(candidates::add)
                            current = null
                        }
                    }
                }
            }
            offset += size
        }
        return candidates
    }

    private fun chooseLauncher(candidates: List<Candidate>): String? {
        var chosen: Candidate? = null
        var chosenRank = Int.MAX_VALUE
        for (candidate in candidates) {
            val rank = rank(candidate) ?: continue
            if (rank < chosenRank) {
                chosen = candidate
                chosenRank = rank
            }
        }
        val entry = chosen ?: return null
        // An alias has no class of its own; the platform starts its target.
        return if (entry.alias) entry.target ?: entry.name else entry.name
    }

    /**
     * How well a component fits "the activity an icon starts": a launcher
     * category beats a leanback one (the archive runs on a phone here), and
     * both beat a bare MAIN filter, which no launcher shows.
     */
    private fun rank(candidate: Candidate): Int? {
        if (!candidate.enabled || candidate.kind != Kind.ACTIVITY) {
            return null
        }
        var best: Int? = null
        for (filter in candidate.filters) {
            if (ACTION_MAIN !in filter.actions) {
                continue
            }
            val value = when {
                CATEGORY_LAUNCHER in filter.categories -> 0
                CATEGORY_LEANBACK in filter.categories -> 1
                else -> 2
            }
            val previous = best
            if (previous == null || value < previous) {
                best = value
            }
        }
        return best
    }

    /**
     * A component name as the platform stores it: a manifest may write it
     * relative to the package (".MainActivity"), and the answer is compared
     * against PackageInfo, which only has the expanded form.
     */
    private fun resolve(name: String, packageName: String?): String = when {
        packageName == null -> name
        name.startsWith(".") -> packageName + name
        '.' !in name -> "$packageName.$name"
        else -> name
    }

    private fun readStrings(bin: Bin, chunk: Int): List<String> {
        val header = bin.u16(chunk + 2)
        val count = bin.u32(chunk + 8)
        val flags = bin.u32(chunk + 16)
        val start = bin.u32(chunk + 20)
        require(count >= 0 && start >= 0)
        val offsets = chunk + header
        val base = chunk + start
        val utf8 = flags and UTF8_FLAG != 0
        val strings = ArrayList<String>(count)
        for (index in 0 until count) {
            strings += readString(bin, base + bin.u32(offsets + index * 4), utf8)
        }
        return strings
    }

    /**
     * One pool entry: a length prefix, then the characters, in whichever of the
     * two encodings the pool declares. The prefix is one unit, or two when its
     * high bit is set; the count is not needed, only the width of the text.
     */
    private fun readString(bin: Bin, at: Int, utf8: Boolean): String {
        if (!utf8) {
            var cursor = at
            var length = bin.u16(cursor)
            cursor += 2
            if (length and 0x8000 != 0) {
                length = ((length and 0x7FFF) shl 16) or bin.u16(cursor)
                cursor += 2
            }
            return bin.utf16(cursor, length)
        }
        var cursor = at
        var characters = bin.u8(cursor++)
        if (characters and 0x80 != 0) {
            characters = ((characters and 0x7F) shl 8) or bin.u8(cursor++)
        }
        require(characters >= 0)
        var length = bin.u8(cursor++)
        if (length and 0x80 != 0) {
            length = ((length and 0x7F) shl 8) or bin.u8(cursor++)
        }
        return bin.utf8(cursor, length)
    }

    private fun readAttributes(
        bin: Bin,
        chunk: Int,
        header: Int,
        strings: List<String>,
    ): Map<String, Attribute> {
        val attributeStart = bin.u16(chunk + header + 8)
        val attributeSize = bin.u16(chunk + header + 10)
        val count = bin.u16(chunk + header + 12)
        require(attributeSize >= 20)
        val attributes = HashMap<String, Attribute>(count)
        for (index in 0 until count) {
            val at = chunk + header + attributeStart + index * attributeSize
            val name = strings[bin.u32(at + 4)]
            val raw = bin.u32(at + 8)
            val valueType = bin.u8(at + 15)
            val data = bin.u32(at + 16)
            val number = data.takeIf { valueType == TYPE_INT_DEC || valueType == TYPE_INT_HEX }
            attributes[name] = when {
                // A reference is resolved by the caller that knows the attribute's
                // type; a raw value kept next to it is the reference's own text.
                valueType == TYPE_REFERENCE -> Attribute(null, null, null, data)
                // A string attribute keeps its text in the pool, named either
                // by the raw value or by the typed value.
                raw != -1 -> Attribute(strings[raw], null, number)
                valueType == TYPE_STRING -> Attribute(strings[data], null, null)
                valueType == TYPE_INT_BOOLEAN -> Attribute(null, data != 0, null)
                else -> Attribute(null, null, number)
            }
        }
        return attributes
    }

    private const val UTF8_FLAG = 0x100

    private class Attribute(
        val text: String?,
        val flag: Boolean?,
        val number: Int?,
        val reference: Int? = null,
    )

    /** [Values] read from the archive's own resource table. */
    private class ResourceValues(private val resources: Resources) : Values {
        override fun string(id: Int): String? = value(id)?.takeIf { it.changingConfigurations == 0 }
            ?.coerceToString()?.toString()

        override fun integer(id: Int): Int? = value(id)?.takeIf {
            it.type in TypedValue.TYPE_FIRST_INT..TypedValue.TYPE_LAST_INT
        }?.data

        private fun value(id: Int): TypedValue? =
            runCatching { TypedValue().also { resources.getValue(id, it, true) } }.getOrNull()
    }

    /** One <intent-filter> as the manifest writes it. */
    internal class Filter(
        val priority: Int,
        val labelRes: Int = 0,
        val nonLocalizedLabel: String? = null,
        val icon: Int = 0,
    ) {
        val actions = HashSet<String>()
        val categories = HashSet<String>()

        /** The attributes of each <data> element, by name. */
        val data = ArrayList<Map<String, String>>()

        /**
         * The filter the platform's package parser builds from the same
         * elements (ParsedIntentInfoUtils.parseData): every <data> adds to the
         * one filter, and a port counts only next to a host. A mimeGroup is
         * filled at run time by the installed package, which an archive never
         * is, so it stays empty, as if absent.
         */
        fun toIntentFilter(): IntentFilter = IntentFilter().also { filter ->
            actions.forEach(filter::addAction)
            categories.forEach(filter::addCategory)
            filter.priority = priority
            for (element in data) {
                element["mimeType"]?.let(filter::addDataType)
                element["scheme"]?.let(filter::addDataScheme)
                element["host"]?.let { filter.addDataAuthority(it, element["port"]) }
                for ((name, value) in element) {
                    when (name) {
                        "ssp" -> filter.addDataSchemeSpecificPart(value, PatternMatcher.PATTERN_LITERAL)
                        "sspPrefix" -> filter.addDataSchemeSpecificPart(value, PatternMatcher.PATTERN_PREFIX)
                        "sspPattern" -> filter.addDataSchemeSpecificPart(value, PatternMatcher.PATTERN_SIMPLE_GLOB)
                        "sspAdvancedPattern" -> filter.addDataSchemeSpecificPart(value, PatternMatcher.PATTERN_ADVANCED_GLOB)
                        "sspSuffix" -> filter.addDataSchemeSpecificPart(value, PatternMatcher.PATTERN_SUFFIX)
                        "path" -> filter.addDataPath(value, PatternMatcher.PATTERN_LITERAL)
                        "pathPrefix" -> filter.addDataPath(value, PatternMatcher.PATTERN_PREFIX)
                        "pathPattern" -> filter.addDataPath(value, PatternMatcher.PATTERN_SIMPLE_GLOB)
                        "pathAdvancedPattern" -> filter.addDataPath(value, PatternMatcher.PATTERN_ADVANCED_GLOB)
                        "pathSuffix" -> filter.addDataPath(value, PatternMatcher.PATTERN_SUFFIX)
                    }
                }
            }
        }

        fun toDeclaredFilter() = DeclaredFilter(toIntentFilter(), labelRes, nonLocalizedLabel, icon)
    }

    private class Candidate(
        val name: String,
        val alias: Boolean,
        val target: String?,
        val enabled: Boolean,
        val kind: Kind,
    ) {
        val filters = ArrayList<Filter>()
    }

    /** Bounds-checked little-endian reads; a broken manifest throws and is caught above. */
    private class Bin(private val bytes: ByteArray) {
        val size: Int get() = bytes.size

        fun u8(at: Int): Int {
            require(at in bytes.indices)
            return bytes[at].toInt() and 0xFF
        }

        fun u16(at: Int): Int {
            require(at >= 0 && at + 2 <= bytes.size)
            return u8(at) or (u8(at + 1) shl 8)
        }

        fun u32(at: Int): Int {
            require(at >= 0 && at + 4 <= bytes.size)
            return u8(at) or (u8(at + 1) shl 8) or (u8(at + 2) shl 16) or (u8(at + 3) shl 24)
        }

        fun utf8(at: Int, length: Int): String {
            require(at >= 0 && length >= 0 && at + length <= bytes.size)
            return String(bytes, at, length, Charsets.UTF_8)
        }

        fun utf16(at: Int, length: Int): String {
            require(at >= 0 && length >= 0 && at + length * 2 <= bytes.size)
            return String(bytes, at, length * 2, Charsets.UTF_16LE)
        }
    }
}
