package dev.armbat

import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.Opcodes
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.immutable.ImmutableClassDef
import com.android.tools.smali.dexlib2.immutable.ImmutableMethod
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.writer.io.FileDataStore
import com.android.tools.smali.dexlib2.writer.pool.DexPool
import java.io.File
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestDexBitmapsTest {

    private val root: File = Files.createTempDirectory("armbat-dex").toFile()

    @After
    fun cleanUp() {
        root.deleteRecursively()
    }

    private fun decode(name: String, vararg parameters: String) = ImmutableInstruction35c(
        Opcode.INVOKE_STATIC, parameters.size, 0, 1, 2, 3, 4,
        ImmutableMethodReference(FACTORY, name, parameters.toList(), BITMAP),
    )

    private val decoders = listOf(
        decode("decodeStream", STREAM),
        decode("decodeStream", STREAM, RECT, OPTIONS),
        decode("decodeFile", STRING),
        decode("decodeFile", STRING, OPTIONS),
        decode("decodeByteArray", "[B", "I", "I"),
        decode("decodeByteArray", "[B", "I", "I", OPTIONS),
        decode("decodeFileDescriptor", DESCRIPTOR),
        decode("decodeFileDescriptor", DESCRIPTOR, RECT, OPTIONS),
        decode("decodeResource", RESOURCES, "I"),
        decode("decodeResource", RESOURCES, "I", OPTIONS),
        decode("decodeResourceStream", RESOURCES, VALUE, STREAM, RECT, OPTIONS),
    )

    @Test
    fun redirectsEveryDecoder() {
        for (call in decoders) {
            val redirected = GuestDex.redirect(call, readsPixels = true) as ReferenceInstruction
            assertEquals(
                call.reference.toString().replace(FACTORY, "Ldev/armbat/GuestBitmaps;"),
                redirected.reference.toString(),
            )
        }
    }

    /** A redirect to a method that is not there would only fail once the archive calls it. */
    @Test
    fun hasEveryDecoder() {
        val helpers = GuestBitmaps::class.java.methods
            .filter { it.name.startsWith("decode") }
            .map { method -> method.name to method.parameterTypes.map { it.descriptorString() } }
        for (call in decoders) {
            val reference = call.reference as ImmutableMethodReference
            assertTrue(
                reference.toString(),
                reference.name to reference.parameterTypes.map { it.toString() } in helpers,
            )
        }
    }

    @Test
    fun leavesAnArchiveThatReadsNoPixelsAlone() {
        for (call in decoders) {
            assertNull(GuestDex.redirect(call, readsPixels = false))
        }
    }

    private fun dex(name: String, called: String): File {
        val pool = DexPool(Opcodes.getDefault())
        pool.internClass(
            ImmutableClassDef(
                "Lcom/example/A;", 1, "Ljava/lang/Object;", null, null, null, null,
                listOf(ImmutableMethod("Lcom/example/A;", called, null, "V", 0x401, null, null, null)),
            ),
        )
        return File(root, name).also { pool.writeTo(FileDataStore(it)) }
    }

    @Test
    fun oneDexThatReadsPixelsIsEnough() {
        val first = dex("classes.dex", "decodeStream")
        val second = dex("classes2.dex", "copyPixelsToBuffer")
        assertFalse(GuestDex.readsPixels(listOf(first)))
        assertTrue(GuestDex.readsPixels(listOf(first, second)))
    }

    private companion object {
        const val FACTORY = "Landroid/graphics/BitmapFactory;"
        const val OPTIONS = "Landroid/graphics/BitmapFactory\$Options;"
        const val BITMAP = "Landroid/graphics/Bitmap;"
        const val RECT = "Landroid/graphics/Rect;"
        const val RESOURCES = "Landroid/content/res/Resources;"
        const val VALUE = "Landroid/util/TypedValue;"
        const val STREAM = "Ljava/io/InputStream;"
        const val DESCRIPTOR = "Ljava/io/FileDescriptor;"
        const val STRING = "Ljava/lang/String;"
    }
}
