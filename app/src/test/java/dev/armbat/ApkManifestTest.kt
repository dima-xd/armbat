package dev.armbat

import java.io.ByteArrayOutputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class ApkManifestTest {

    @Test
    fun picksLauncherDeclaredAfterHelperActivity() {
        assertEquals(
            "com.nvidia.residentevil5.UE3JavaDownloaderActivity",
            ApkManifest.launcherActivity(residentEvilShaped(utf8 = false)),
        )
    }

    @Test
    fun readsUtf8StringPool() {
        assertEquals(
            "com.nvidia.residentevil5.UE3JavaDownloaderActivity",
            ApkManifest.launcherActivity(residentEvilShaped(utf8 = true)),
        )
    }

    @Test
    fun prefersLauncherOverMainOnlyActivity() {
        val manifest = document(
            element(
                "manifest",
                element(
                    "application",
                    element(
                        "activity",
                        mapOf("name" to "com.example.Service"),
                        element("intent-filter", element("action", main())),
                    ),
                    element("activity", mapOf("name" to "com.example.Launcher"), launcherFilter()),
                ),
            ),
        )

        assertEquals("com.example.Launcher", ApkManifest.launcherActivity(manifest))
    }

    @Test
    fun skipsComponentInsideActivity() {
        // As in Shark Dash: the receiver comes before the activity's own filter.
        val manifest = document(
            element(
                "manifest",
                element(
                    "application",
                    element(
                        "activity",
                        mapOf("name" to "com.example.Game"),
                        element(
                            "receiver",
                            mapOf("name" to "com.example.Network"),
                            element("intent-filter", element("action", mapOf("name" to "CHANGE"))),
                        ),
                        launcherFilter(),
                    ),
                    element(
                        "activity",
                        mapOf("name" to "com.example.Splash"),
                        element("intent-filter", element("action", main())),
                    ),
                ),
            ),
        )

        assertEquals("com.example.Game", ApkManifest.launcherActivity(manifest))
        val filters = ApkManifest.filters(manifest, null)
        assertEquals(setOf(ApkManifest.Kind.ACTIVITY), filters.keys)
        assertEquals(1, filters.getValue(ApkManifest.Kind.ACTIVITY)["com.example.Game"]?.size)
    }

    @Test
    fun skipsDisabledLauncher() {
        val manifest = document(
            element(
                "manifest",
                element(
                    "application",
                    element(
                        "activity",
                        mapOf("name" to "com.example.Disabled", "enabled" to "false"),
                        launcherFilter(),
                    ),
                    element("activity", mapOf("name" to "com.example.Launcher"), launcherFilter()),
                ),
            ),
        )

        assertEquals("com.example.Launcher", ApkManifest.launcherActivity(manifest))
    }

    @Test
    fun followsAliasTarget() {
        val manifest = document(
            element(
                "manifest",
                element(
                    "application",
                    element("activity", mapOf("name" to "com.example.Target")),
                    element(
                        "activity-alias",
                        mapOf("name" to "com.example.Alias", "targetActivity" to "com.example.Target"),
                        launcherFilter(),
                    ),
                ),
            ),
        )

        assertEquals("com.example.Target", ApkManifest.launcherActivity(manifest))
    }

    @Test
    fun expandsRelativeComponentName() {
        val manifest = document(
            element(
                "manifest",
                mapOf("package" to "com.example"),
                element(
                    "application",
                    element("activity", mapOf("name" to ".Main"), launcherFilter()),
                ),
            ),
        )

        assertEquals("com.example.Main", ApkManifest.launcherActivity(manifest))
    }

    @Test
    fun manifestWithoutEntryPointAnswersNothing() {
        val manifest = document(
            element(
                "manifest",
                element(
                    "application",
                    element("activity", mapOf("name" to "com.example.Helper")),
                ),
            ),
        )

        assertNull(ApkManifest.launcherActivity(manifest))
    }

    @Test
    fun readsTextureFormats() {
        val manifest = document(
            element(
                "manifest",
                element(
                    "supports-gl-texture",
                    mapOf("name" to "GL_EXT_texture_compression_s3tc"),
                ),
                element("application"),
            ),
        )

        assertEquals(
            setOf("GL_EXT_texture_compression_s3tc"),
            ApkManifest.glTextures(manifest),
        )
        assertEquals(emptySet<String>(), ApkManifest.glTextures(residentEvilShaped(utf8 = false)))
    }

    @Test
    fun malformedManifestAnswersNothing() {
        assertNull(ApkManifest.launcherActivity(byteArrayOf(1, 2, 3)))
        assertEquals(emptyMap<ApkManifest.Kind, Any>(), ApkManifest.filters(byteArrayOf(1, 2, 3), null))
    }

    @Test
    fun readsReceiverFilters() {
        val manifest = document(
            element(
                "manifest",
                mapOf("package" to "com.example"),
                element(
                    "application",
                    element("activity", mapOf("name" to ".Main"), launcherFilter()),
                    element(
                        "receiver",
                        mapOf("name" to ".Push"),
                        element(
                            "intent-filter",
                            mapOf("priority" to "5"),
                            element("action", mapOf("name" to "com.google.android.c2dm.intent.RECEIVE")),
                            element("category", mapOf("name" to "com.example")),
                        ),
                    ),
                    element(
                        "receiver",
                        mapOf("name" to "com.example.Installs"),
                        element(
                            "intent-filter",
                            element("action", mapOf("name" to "android.intent.action.PACKAGE_ADDED")),
                            element("data", mapOf("scheme" to "package")),
                            element("data", mapOf("host" to "example.com", "port" to "80")),
                        ),
                    ),
                ),
            ),
        )

        val receivers = ApkManifest.filters(manifest, null).getValue(ApkManifest.Kind.RECEIVER)
        assertEquals(setOf("com.example.Push", "com.example.Installs"), receivers.keys)
        val push = receivers.getValue("com.example.Push").single()
        assertEquals(setOf("com.google.android.c2dm.intent.RECEIVE"), push.actions)
        assertEquals(setOf("com.example"), push.categories)
        assertEquals(5, push.priority)
        val installs = receivers.getValue("com.example.Installs").single()
        assertEquals(0, installs.priority)
        assertEquals(
            listOf(mapOf("scheme" to "package"), mapOf("host" to "example.com", "port" to "80")),
            installs.data,
        )
    }

    @Test
    fun readsEachComponentKind() {
        val manifest = document(
            element(
                "manifest",
                mapOf("package" to "com.example"),
                element(
                    "application",
                    element("activity", mapOf("name" to ".Main"), launcherFilter()),
                    element(
                        "activity-alias",
                        mapOf("name" to ".Shortcut", "targetActivity" to ".Main"),
                        element("intent-filter", element("action", mapOf("name" to "com.example.OPEN"))),
                    ),
                    element(
                        "service",
                        mapOf("name" to ".Sync"),
                        element("intent-filter", element("action", mapOf("name" to "com.example.SYNC"))),
                    ),
                    element("service", element("intent-filter", element("action", main()))),
                    element("provider", mapOf("name" to ".Data", "authorities" to "com.example.data")),
                ),
            ),
        )

        val filters = ApkManifest.filters(manifest, null)
        assertEquals(
            setOf("com.example.Main", "com.example.Shortcut"),
            filters.getValue(ApkManifest.Kind.ACTIVITY).keys,
        )
        assertEquals(
            setOf("com.example.SYNC"),
            filters.getValue(ApkManifest.Kind.SERVICE).getValue("com.example.Sync").single().actions,
        )
        assertEquals(emptyList<Any>(), filters.getValue(ApkManifest.Kind.PROVIDER).getValue("com.example.Data"))
        assertEquals("com.example.Main", ApkManifest.launcherActivity(manifest))
    }

    @Test
    fun resolvesReferencesTheParserResolves() {
        val manifest = document(
            element(
                "manifest",
                mapOf("package" to "com.example"),
                element(
                    "application",
                    element(
                        "receiver",
                        mapOf("name" to ".Links"),
                        element(
                            "intent-filter",
                            mapOf("priority" to "@0x7f040001"),
                            element("action", mapOf("name" to "android.intent.action.VIEW")),
                            element("data", mapOf("scheme" to "@0x7f050001", "host" to "@0x7f050002")),
                        ),
                    ),
                ),
            ),
        )
        val values = object : ApkManifest.Values {
            override fun string(id: Int): String? = mapOf(0x7f050001 to "example").get(id)
            override fun integer(id: Int): Int? = if (id == 0x7f040001) 9 else null
        }

        val resolved = ApkManifest.filters(manifest, values)
            .getValue(ApkManifest.Kind.RECEIVER).getValue("com.example.Links").single()
        assertEquals(9, resolved.priority)
        // The host names a string that changes with the configuration: dropped, as
        // getNonConfigurationString drops it.
        assertEquals(listOf(mapOf("scheme" to "example")), resolved.data)

        val unresolved = ApkManifest.filters(manifest, null)
            .getValue(ApkManifest.Kind.RECEIVER).getValue("com.example.Links").single()
        assertEquals(0, unresolved.priority)
        assertEquals(listOf(emptyMap<String, String>()), unresolved.data)
    }

    @Test
    fun readsFilterLabelAndIcon() {
        val manifest = document(
            element(
                "manifest",
                mapOf("package" to "com.example"),
                element(
                    "application",
                    element(
                        "activity",
                        mapOf("name" to ".Share"),
                        element(
                            "intent-filter",
                            mapOf("label" to "@0x7f060001", "icon" to "@0x7f020001", "roundIcon" to "@0x7f020002"),
                            element("action", mapOf("name" to "android.intent.action.SEND")),
                        ),
                        element(
                            "intent-filter",
                            mapOf("label" to "Send to the game", "icon" to "@0x7f020003"),
                            element("action", mapOf("name" to "android.intent.action.VIEW")),
                        ),
                    ),
                ),
            ),
        )

        val plain = ApkManifest.filters(manifest, null)
            .getValue(ApkManifest.Kind.ACTIVITY).getValue("com.example.Share")
        assertEquals(0x7f060001, plain[0].labelRes)
        assertEquals(null, plain[0].nonLocalizedLabel)
        assertEquals(0x7f020001, plain[0].icon)
        // A label written out is its own text, with no resource.
        assertEquals(0, plain[1].labelRes)
        assertEquals("Send to the game", plain[1].nonLocalizedLabel)
        assertEquals(0x7f020003, plain[1].icon)

        // Where the platform reads round icons, a filter without one keeps its icon.
        val round = ApkManifest.filters(manifest, null, useRoundIcon = true)
            .getValue(ApkManifest.Kind.ACTIVITY).getValue("com.example.Share")
        assertEquals(0x7f020002, round[0].icon)
        assertEquals(0x7f020003, round[1].icon)
    }

    @Test
    fun receiverIsNeverTheLauncher() {
        val manifest = document(
            element(
                "manifest",
                element(
                    "application",
                    element("receiver", mapOf("name" to "com.example.Boot"), launcherFilter()),
                    element("receiver", launcherFilter()),
                    element("activity", mapOf("name" to "com.example.Launcher"), launcherFilter()),
                ),
            ),
        )

        assertEquals("com.example.Launcher", ApkManifest.launcherActivity(manifest))
    }

    /** The shape Resident Evil 5 has: a Play Games wrapper first, the launcher second. */
    private fun residentEvilShaped(utf8: Boolean): ByteArray = document(
        utf8 = utf8,
        root = element(
            "manifest",
            element(
                "application",
                element("activity", mapOf("name" to "com.nvidia.residentevil5.NvidiaGPGS")),
                element(
                    "activity",
                    mapOf("name" to "com.nvidia.residentevil5.UE3JavaDownloaderActivity"),
                    launcherFilter(),
                ),
            ),
        ),
    )

    private fun launcherFilter(): Node = element(
        "intent-filter",
        element("action", main()),
        element("category", mapOf("name" to "android.intent.category.LAUNCHER")),
    )

    private fun main(): Map<String, String> =
        mapOf("name" to "android.intent.action.MAIN")

    private class Node(
        val name: String,
        val attributes: Map<String, String>,
        val children: List<Node>,
    )

    private fun element(
        name: String,
        attributes: Map<String, String> = emptyMap(),
        vararg children: Node,
    ): Node = Node(name, attributes, children.toList())

    private fun element(name: String, vararg children: Node): Node =
        Node(name, emptyMap(), children.toList())

    /**
     * Encodes a manifest the way aapt does: one string pool, then a start chunk
     * and an end chunk per element, each attribute held as an index into the
     * pool. `enabled` is typed as a boolean, `priority` as an integer and a
     * value written `@0x...` as a resource reference, as a build tool compiles
     * them.
     */
    private fun document(root: Node, utf8: Boolean = false): ByteArray {
        val strings = collect(root)
        val chunks = ByteArrayOutputStream()
        writeNode(chunks, root, strings)
        val pool = stringPool(strings, utf8)
        val out = ByteArrayOutputStream()
        out.i16(XML)
        out.i16(8)
        out.i32(8 + pool.size + chunks.size())
        out.writeBytes(pool)
        chunks.writeTo(out)
        return out.toByteArray()
    }

    private fun collect(root: Node): List<String> {
        val strings = ArrayList<String>()
        fun intern(value: String) {
            if (value !in strings) {
                strings += value
            }
        }
        fun walk(node: Node) {
            intern(node.name)
            for ((name, value) in node.attributes) {
                intern(name)
                if (name != "enabled" && name != "priority" && !value.startsWith("@0x")) {
                    intern(value)
                }
            }
            node.children.forEach(::walk)
        }
        walk(root)
        return strings
    }

    private fun writeNode(out: ByteArrayOutputStream, node: Node, strings: List<String>) {
        val attributes = node.attributes.entries.toList()
        val body = ByteArrayOutputStream()
        body.i32(0)
        body.i32(-1)
        body.i32(-1)
        body.i32(strings.indexOf(node.name))
        body.i16(20)
        body.i16(20)
        body.i16(attributes.size)
        body.i16(0)
        body.i16(0)
        body.i16(0)
        for ((name, value) in attributes) {
            val type = when {
                value.startsWith("@0x") -> TYPE_REFERENCE
                name == "enabled" -> TYPE_INT_BOOLEAN
                name == "priority" -> TYPE_INT_DEC
                else -> TYPE_STRING
            }
            val data = when (type) {
                TYPE_REFERENCE -> value.removePrefix("@0x").toLong(16).toInt()
                TYPE_INT_BOOLEAN -> if (value == "true") -1 else 0
                TYPE_INT_DEC -> value.toInt()
                else -> strings.indexOf(value)
            }
            body.i32(-1)
            body.i32(strings.indexOf(name))
            body.i32(if (type == TYPE_STRING) data else -1)
            body.i16(8)
            body.write(0)
            body.write(type)
            body.i32(data)
        }
        out.chunk(START_ELEMENT, body)

        node.children.forEach { writeNode(out, it, strings) }

        val end = ByteArrayOutputStream()
        end.i32(0)
        end.i32(-1)
        end.i32(-1)
        end.i32(strings.indexOf(node.name))
        out.chunk(END_ELEMENT, end)
    }

    private fun stringPool(strings: List<String>, utf8: Boolean): ByteArray {
        val data = ByteArrayOutputStream()
        val offsets = IntArray(strings.size)
        strings.forEachIndexed { index, value ->
            offsets[index] = data.size()
            if (utf8) {
                val encoded = value.toByteArray(Charsets.UTF_8)
                data.write(value.length)
                data.write(encoded.size)
                data.writeBytes(encoded)
                data.write(0)
            } else {
                data.i16(value.length)
                data.writeBytes(value.toByteArray(Charsets.UTF_16LE))
                data.i16(0)
            }
        }
        val header = 28
        val dataStart = header + strings.size * 4
        val out = ByteArrayOutputStream()
        out.i16(STRING_POOL)
        out.i16(header)
        out.i32(dataStart + data.size())
        out.i32(strings.size)
        out.i32(0)
        out.i32(if (utf8) UTF8_FLAG else 0)
        out.i32(dataStart)
        out.i32(0)
        offsets.forEach { out.i32(it) }
        data.writeTo(out)
        return out.toByteArray()
    }

    private fun ByteArrayOutputStream.chunk(type: Int, body: ByteArrayOutputStream) {
        i16(type)
        i16(16)
        // The sixteen-byte header covers the eight bytes written here plus the
        // line number and comment that open the body.
        i32(8 + body.size())
        body.writeTo(this)
    }

    private fun ByteArrayOutputStream.i16(value: Int) {
        write(value and 0xFF)
        write((value ushr 8) and 0xFF)
    }

    private fun ByteArrayOutputStream.i32(value: Int) {
        i16(value and 0xFFFF)
        i16((value ushr 16) and 0xFFFF)
    }

    private companion object {
        const val XML = 0x0003
        const val STRING_POOL = 0x0001
        const val START_ELEMENT = 0x0102
        const val END_ELEMENT = 0x0103
        const val TYPE_REFERENCE = 0x01
        const val TYPE_STRING = 0x03
        const val TYPE_INT_DEC = 0x10
        const val TYPE_INT_BOOLEAN = 0x12
        const val UTF8_FLAG = 0x100
    }
}
