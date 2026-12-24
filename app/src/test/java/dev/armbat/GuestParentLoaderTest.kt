package dev.armbat

import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertThrows
import org.junit.Test

class GuestParentLoaderTest {

    private val container = GuestDex::class.java.classLoader!!
    private val loader = GuestParentLoader(container)

    @Test
    fun servesThePlatformAndTheHelpers() {
        assertSame(String::class.java, loader.loadClass("java.lang.String"))
        assertSame(GuestDex::class.java, loader.loadClass("dev.armbat.GuestDex"))
    }

    @Test
    fun hidesTheLibrariesOfTheContainer() {
        for (name in listOf("com.google.common.util.concurrent.Futures", "kotlin.Unit")) {
            container.loadClass(name)
            assertThrows(ClassNotFoundException::class.java) { loader.loadClass(name) }
        }
    }

    @Test
    fun hidesTheResourcesOfTheContainer() {
        assertNull(loader.getResource("kotlin/kotlin.kotlin_builtins"))
    }
}
