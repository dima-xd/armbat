package dev.armbat

import java.security.GeneralSecurityException
import java.security.Signature

/**
 * JCA factories for archives that name a provider the platform has outgrown.
 *
 * An archive built for an older Android asks for the algorithm together with
 * the provider it was written against: Amazon's MAP SDK, for one, signs its
 * app key with `Signature.getInstance("SHA256withRSA", "BC")`. The `BC`
 * provider still exists on a current release, but it was pared down and no
 * longer registers every algorithm it once did, so the factory throws
 * `NoSuchAlgorithmException` even though the platform itself can compute the
 * signature. The archive has no fallback, treats the key as unreadable, and
 * the affected SDK fails to initialise.
 *
 * The container answers the call the way that older platform would have: try
 * the requested provider first, and when it cannot supply the algorithm, ask
 * the platform for any provider that can. A genuinely unknown algorithm still
 * fails with the factory's own exception.
 *
 * [GuestDex] redirects `Signature.getInstance(String, String)` here.
 */
object GuestCrypto {

    @JvmStatic
    fun getInstance(algorithm: String, provider: String): Signature = try {
        Signature.getInstance(algorithm, provider)
    } catch (missing: GeneralSecurityException) {
        Signature.getInstance(algorithm)
    }
}
