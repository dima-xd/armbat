package dev.armbat

/**
 * Answers the guest's "can Play services be fixed here?" question.
 *
 * The device the guest is shown has one package, the archive, and no Play
 * Store, so a missing or outdated Play services cannot be installed or
 * updated from inside a game. The bundled client library still marks those
 * errors recoverable, and an old archive then builds an error dialog instead
 * of continuing. [GuestDex] points both the static
 * `GooglePlayServicesUtil` call and the `GoogleApiAvailability` instance call
 * here, so the archive takes its "not supported" branch and carries on
 * without Play services.
 *
 * The second overload keeps the instance call's receiver as its first
 * argument. It is typed as Object because this package does not depend on the
 * Play services jar.
 */
object GuestPlayServices {

    @JvmStatic
    fun isUserRecoverableError(errorCode: Int): Boolean = false

    @JvmStatic
    fun isUserRecoverableError(availability: Any?, errorCode: Int): Boolean = false
}
