package dev.armbat

import android.content.res.Resources
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Rect
import android.os.Build
import android.util.TypedValue
import java.io.FileDescriptor
import java.io.InputStream

/**
 * BitmapFactory for archives that read the pixels they decode.
 *
 * Until Android 3.2 a decode without a preferred format gave an opaque image as
 * RGB_565. Since 4.0 it is always ARGB_8888. Unity 3.3 copies the pixels of its
 * splash screen with `copyPixelsToBuffer` and uploads them as RGB_565, whatever
 * the bitmap says.
 *
 * [GuestDex] redirects the decode calls of an archive that uses
 * `copyPixelsToBuffer` here. For the rest the format makes no difference, and
 * they keep the better one.
 */
object GuestBitmaps {

    /** What the running archive targets, 0 if unknown. */
    @Volatile
    var targetSdk = 0

    /**
     * Fresh options as the archive's platform made them: until Android 2.2 they
     * preferred no format, since 2.3 ARGB_8888. What the archive sets counts.
     */
    class Options : BitmapFactory.Options() {
        init {
            if (targetSdk in 1..Build.VERSION_CODES.FROYO) {
                inPreferredConfig = null
            }
        }
    }

    private fun decode(
        given: BitmapFactory.Options?,
        decoder: (BitmapFactory.Options?) -> Bitmap?,
    ): Bitmap? {
        if (targetSdk !in 1..Build.VERSION_CODES.HONEYCOMB_MR2 ||
            given?.inPreferredConfig != null
        ) {
            return decoder(given)
        }
        // The platform still decodes an image with alpha as ARGB_8888.
        val options = given ?: BitmapFactory.Options()
        options.inPreferredConfig = Bitmap.Config.RGB_565
        try {
            return decoder(options)
        } finally {
            options.inPreferredConfig = null
        }
    }

    @JvmStatic
    fun decodeStream(stream: InputStream?): Bitmap? = decodeStream(stream, null, null)

    @JvmStatic
    fun decodeStream(stream: InputStream?, padding: Rect?, given: BitmapFactory.Options?): Bitmap? =
        decode(given) { BitmapFactory.decodeStream(stream, padding, it) }

    @JvmStatic
    fun decodeFile(path: String?): Bitmap? = decodeFile(path, null)

    @JvmStatic
    fun decodeFile(path: String?, given: BitmapFactory.Options?): Bitmap? =
        decode(given) { BitmapFactory.decodeFile(path, it) }

    @JvmStatic
    fun decodeByteArray(data: ByteArray?, offset: Int, length: Int): Bitmap? =
        decodeByteArray(data, offset, length, null)

    @JvmStatic
    fun decodeByteArray(
        data: ByteArray?,
        offset: Int,
        length: Int,
        given: BitmapFactory.Options?,
    ): Bitmap? = decode(given) { BitmapFactory.decodeByteArray(data, offset, length, it) }

    @JvmStatic
    fun decodeFileDescriptor(file: FileDescriptor?): Bitmap? =
        decodeFileDescriptor(file, null, null)

    @JvmStatic
    fun decodeFileDescriptor(
        file: FileDescriptor?,
        padding: Rect?,
        given: BitmapFactory.Options?,
    ): Bitmap? = decode(given) { BitmapFactory.decodeFileDescriptor(file, padding, it) }

    @JvmStatic
    fun decodeResource(resources: Resources?, id: Int): Bitmap? = decodeResource(resources, id, null)

    @JvmStatic
    fun decodeResource(resources: Resources?, id: Int, given: BitmapFactory.Options?): Bitmap? =
        decode(given) { BitmapFactory.decodeResource(resources, id, it) }

    @JvmStatic
    fun decodeResourceStream(
        resources: Resources?,
        value: TypedValue?,
        stream: InputStream?,
        padding: Rect?,
        given: BitmapFactory.Options?,
    ): Bitmap? =
        decode(given) { BitmapFactory.decodeResourceStream(resources, value, stream, padding, it) }
}
