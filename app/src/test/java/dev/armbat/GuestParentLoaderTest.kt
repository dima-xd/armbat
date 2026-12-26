package dev.armbat

import java.io.File
import java.net.URL
import java.net.URLClassLoader
import java.nio.file.Files
import java.util.Collections
import java.util.Enumeration
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertThrows
import org.junit.Test

class GuestParentLoaderTest {

    private val root: File = Files.createTempDirectory("armbat loader").toFile()
    private val open = ArrayList<URLClassLoader>()

    @After
    fun cleanUp() {
        open.forEach { it.close() }
        root.deleteRecursively()
    }

    private val container = GuestDex::class.java.classLoader!!

    @Test
    fun servesThePlatformAndTheHelpers() {
        val loader = GuestParentLoader(container, emptyList())
        assertSame(String::class.java, loader.loadClass("java.lang.String"))
        assertSame(GuestDex::class.java, loader.loadClass("dev.armbat.GuestDex"))
    }

    @Test
    fun hidesTheLibrariesOfTheContainer() {
        val loader = GuestParentLoader(container, emptyList())
        for (name in listOf("com.google.common.util.concurrent.Futures", "kotlin.Unit")) {
            container.loadClass(name)
            assertThrows(ClassNotFoundException::class.java) { loader.loadClass(name) }
        }
    }

    /** A zip whose files each hold its own name. */
    private fun zip(name: String, vararg files: String): File {
        val zip = File(root, name)
        ZipOutputStream(zip.outputStream()).use { out ->
            for (file in files) {
                out.putNextEntry(ZipEntry(file))
                out.write(name.toByteArray())
            }
        }
        return zip
    }

    private fun over(zip: File, parent: ClassLoader?) =
        URLClassLoader(arrayOf(zip.toURI().toURL()), parent).also { open += it }

    /** Searches as BaseDexClassLoader does: the parent, the shared library, the APK. */
    private class Container(
        platform: ClassLoader,
        private val shared: URLClassLoader,
        private val apk: URLClassLoader,
    ) : ClassLoader(platform) {
        override fun findResource(name: String): URL? =
            shared.findResource(name) ?: apk.findResource(name)

        override fun findResources(name: String): Enumeration<URL> = Collections.enumeration(
            shared.findResources(name).toList() + apk.findResources(name).toList(),
        )
    }

    private fun loader(): GuestParentLoader {
        val apk = zip("base.apk", "own.txt", "both.txt", "all.txt")
        val container = Container(
            over(zip("platform.jar", "platform.txt", "all.txt"), null),
            over(zip("shared.jar", "shared.txt", "both.txt", "all.txt"), null),
            over(apk, null),
        )
        return GuestParentLoader(container, listOf(apk.path))
    }

    private fun GuestParentLoader.first(name: String) = getResource(name)?.readText()

    private fun GuestParentLoader.all(name: String) =
        getResources(name).toList().map { it.readText() }

    @Test
    fun servesTheResourcesOfASharedLibrary() {
        val loader = loader()
        assertEquals("shared.jar", loader.first("shared.txt"))
        assertEquals(listOf("shared.jar"), loader.all("shared.txt"))
        assertEquals("shared.jar", loader.getResourceAsStream("shared.txt")!!.reader().readText())
    }

    @Test
    fun hidesTheResourcesOfTheContainer() {
        val loader = loader()
        assertNull(loader.first("own.txt"))
        assertEquals(emptyList<String>(), loader.all("own.txt"))
        assertEquals("shared.jar", loader.first("both.txt"))
        assertEquals(listOf("shared.jar"), loader.all("both.txt"))
    }

    @Test
    fun servesEachPlatformResourceOnce() {
        val loader = loader()
        assertEquals("platform.jar", loader.first("platform.txt"))
        assertEquals(listOf("platform.jar"), loader.all("platform.txt"))
        assertEquals(listOf("platform.jar", "shared.jar"), loader.all("all.txt"))
    }
}
