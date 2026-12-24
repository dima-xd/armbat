package dev.armbat

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Rect
import java.io.FileDescriptor
import java.io.InputStream

/**
 * BitmapFactory for archives that read the pixels they decode.
 *
 * Until Android 3.2 a decode without options gave an opaque image as RGB_565.
 * Since 4.0 it is always ARGB_8888. Unity 3.3 copies the pixels of its splash
 * screen with `copyPixelsToBuffer` and uploads them as RGB_565, whatever the
 * bitmap says.
 *
 * [GuestDex] redirects the decode calls of a dex that uses
 * `copyPixelsToBuffer` here. For the rest the format makes no difference, and
 * they keep the better one.
 */
object GuestBitmaps {

    /** Whether the running archive targets Android 3.2 or earlier. */
    @Volatile
    var opaqueAs565 = false

    private fun options(given: BitmapFactory.Options?): BitmapFactory.Options? =
        if (given != null || !opaqueAs565) {
            given
        } else {
            // The platform still decodes an image with alpha as ARGB_8888.
            BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.RGB_565 }
        }

    @JvmStatic
    fun decodeStream(stream: InputStream?): Bitmap? = decodeStream(stream, null, null)

    @JvmStatic
    fun decodeStream(stream: InputStream?, padding: Rect?, given: BitmapFactory.Options?): Bitmap? =
        BitmapFactory.decodeStream(stream, padding, options(given))

    @JvmStatic
    fun decodeFile(path: String?): Bitmap? = decodeFile(path, null)

    @JvmStatic
    fun decodeFile(path: String?, given: BitmapFactory.Options?): Bitmap? =
        BitmapFactory.decodeFile(path, options(given))

    @JvmStatic
    fun decodeByteArray(data: ByteArray?, offset: Int, length: Int): Bitmap? =
        decodeByteArray(data, offset, length, null)

    @JvmStatic
    fun decodeByteArray(
        data: ByteArray?,
        offset: Int,
        length: Int,
        given: BitmapFactory.Options?,
    ): Bitmap? = BitmapFactory.decodeByteArray(data, offset, length, options(given))

    @JvmStatic
    fun decodeFileDescriptor(file: FileDescriptor?): Bitmap? =
        decodeFileDescriptor(file, null, null)

    @JvmStatic
    fun decodeFileDescriptor(
        file: FileDescriptor?,
        padding: Rect?,
        given: BitmapFactory.Options?,
    ): Bitmap? = BitmapFactory.decodeFileDescriptor(file, padding, options(given))
}
