package dev.armbat

/** The guest's 32-bit ARM ABI as Android's Java API reports it. */
object GuestAbi {

    @JvmField
    val CPU_ABI: String = "armeabi-v7a"

    @JvmField
    val CPU_ABI2: String = "armeabi"

    @JvmField
    val SUPPORTED_ABIS: Array<String> = arrayOf("armeabi-v7a", "armeabi")

    @JvmField
    val SUPPORTED_32_BIT_ABIS: Array<String> = arrayOf("armeabi-v7a", "armeabi")

    @JvmField
    val SUPPORTED_64_BIT_ABIS: Array<String> = emptyArray()

    @JvmStatic
    fun is64Bit(): Boolean = false
}
