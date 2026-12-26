package dev.armbat

import java.io.File
import java.net.URL
import java.util.Collections
import java.util.Enumeration

/**
 * The parent of an archive's class loader: the platform, the shared libraries
 * and the container's own helpers, but none of the libraries in its APK.
 *
 * A parent is asked first, so an archive with a Guava, a Kotlin or an AndroidX
 * of its own would run on the container's version of them. On a device it only
 * ever sees the one it shipped. The same goes for their resources: [apks], the
 * container's own files, are left out of every answer.
 */
internal class GuestParentLoader(private val container: ClassLoader, apks: List<String>) :
    ClassLoader(container.parent) {

    private val hidden = apks.map { "jar:${File(it).toURI()}!/" }

    override fun loadClass(name: String, resolve: Boolean): Class<*> {
        val type = container.loadClass(name)
        // A shared library, org.apache.http for one, has a loader of its own.
        if (type.classLoader === container && !name.startsWith(HELPERS)) {
            throw ClassNotFoundException(name)
        }
        return type
    }

    override fun findResource(name: String): URL? = sharedResources(name).firstOrNull()

    override fun findResources(name: String): Enumeration<URL> =
        Collections.enumeration(sharedResources(name))

    /** What the shared libraries have: [getResources] adds the platform's itself. */
    private fun sharedResources(name: String): List<URL> {
        // As text, because URL.equals looks the host up.
        val platform = container.parent?.getResources(name)?.toList().orEmpty()
            .mapTo(HashSet()) { it.toString() }
        return container.getResources(name).toList().filter { url ->
            val text = url.toString()
            text !in platform && hidden.none { text.startsWith(it) }
        }
    }

    private companion object {
        const val HELPERS = "dev.armbat."
    }
}
