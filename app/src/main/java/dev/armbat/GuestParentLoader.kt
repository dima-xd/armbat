package dev.armbat

/**
 * The parent of an archive's class loader: the platform, the shared libraries
 * and the container's own helpers, but none of the libraries in its APK.
 *
 * A parent is asked first, so an archive with a Guava, a Kotlin or an AndroidX
 * of its own would run on the container's version of them. On a device it only
 * ever sees the one it shipped.
 */
internal class GuestParentLoader(private val container: ClassLoader) :
    ClassLoader(container.parent) {

    override fun loadClass(name: String, resolve: Boolean): Class<*> {
        val type = container.loadClass(name)
        // A shared library, org.apache.http for one, has a loader of its own.
        if (type.classLoader === container && !name.startsWith(HELPERS)) {
            throw ClassNotFoundException(name)
        }
        return type
    }

    private companion object {
        const val HELPERS = "dev.armbat."
    }
}
