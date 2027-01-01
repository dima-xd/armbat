package dev.armbat

import com.android.tools.smali.dexlib2.DexFileFactory
import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.Opcodes
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.iface.reference.FieldReference
import com.android.tools.smali.dexlib2.iface.reference.MethodReference
import com.android.tools.smali.dexlib2.immutable.ImmutableClassDef
import com.android.tools.smali.dexlib2.immutable.ImmutableMethod
import com.android.tools.smali.dexlib2.immutable.ImmutableMethodImplementation
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction11x
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction21c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableFieldReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.writer.io.FileDataStore
import com.android.tools.smali.dexlib2.writer.pool.DexPool
import java.io.File
import java.lang.reflect.Modifier
import java.nio.file.Files
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestDexAbiTest {

    private val root: File = Files.createTempDirectory("armbat-abi").toFile()

    @After
    fun cleanUp() {
        root.deleteRecursively()
    }

    private fun buildField(
        name: String,
        type: String,
        opcode: Opcode = Opcode.SGET_OBJECT,
        owner: String = BUILD,
    ): ImmutableInstruction21c = ImmutableInstruction21c(
        opcode,
        3,
        ImmutableFieldReference(owner, name, type),
    )

    @Test
    fun redirectsEveryBuildAbiField() {
        val fields = mapOf(
            "CPU_ABI" to "Ljava/lang/String;",
            "CPU_ABI2" to "Ljava/lang/String;",
            "SUPPORTED_ABIS" to "[Ljava/lang/String;",
            "SUPPORTED_32_BIT_ABIS" to "[Ljava/lang/String;",
            "SUPPORTED_64_BIT_ABIS" to "[Ljava/lang/String;",
        )
        for ((name, type) in fields) {
            val instruction = buildField(name, type)
            val rewritten = GuestDex.abiField(instruction) as ReferenceInstruction
            val field = rewritten.reference as FieldReference
            assertEquals(Opcode.SGET_OBJECT, rewritten.opcode)
            assertEquals(3, (rewritten as ImmutableInstruction21c).registerA)
            assertEquals("Ldev/armbat/GuestAbi;", field.definingClass)
            assertEquals(name, field.name)
            assertEquals(type, field.type)
            val helper = GuestAbi::class.java.getField(name)
            assertTrue(name, Modifier.isPublic(helper.modifiers))
            assertTrue(name, Modifier.isStatic(helper.modifiers))
            assertTrue(name, Modifier.isFinal(helper.modifiers))
            assertEquals(name, type, helper.type.descriptorString())
        }
    }

    @Test
    fun reportsTheGuestAbi() {
        assertEquals("armeabi-v7a", GuestAbi.CPU_ABI)
        assertEquals("armeabi", GuestAbi.CPU_ABI2)
        assertArrayEquals(arrayOf("armeabi-v7a", "armeabi"), GuestAbi.SUPPORTED_ABIS)
        assertArrayEquals(arrayOf("armeabi-v7a", "armeabi"), GuestAbi.SUPPORTED_32_BIT_ABIS)
        assertArrayEquals(emptyArray<String>(), GuestAbi.SUPPORTED_64_BIT_ABIS)
        assertFalse(GuestAbi.is64Bit())
    }

    @Test
    fun leavesOtherBuildFieldsAndWritesAlone() {
        assertNull(GuestDex.abiField(buildField("MODEL", "Ljava/lang/String;")))
        assertNull(GuestDex.abiField(buildField("FINGERPRINT", "Ljava/lang/String;")))
        assertNull(
            GuestDex.abiField(
                buildField("CPU_ABI", "Ljava/lang/String;", Opcode.SPUT_OBJECT),
            ),
        )
        assertNull(
            GuestDex.abiField(
                buildField("CPU_ABI", "Ljava/lang/String;", owner = "Landroid/os/Process;"),
            ),
        )
    }

    @Test
    fun redirectsProcessIs64Bit() {
        val call = ImmutableInstruction35c(
            Opcode.INVOKE_STATIC,
            0,
            0,
            0,
            0,
            0,
            0,
            ImmutableMethodReference(PROCESS, "is64Bit", emptyList(), "Z"),
        )
        val rewritten = GuestDex.redirect(call, false) as ReferenceInstruction
        val method = rewritten.reference as MethodReference
        assertEquals("Ldev/armbat/GuestAbi;", method.definingClass)
        assertEquals("is64Bit", method.name)
        assertEquals(emptyList<String>(), method.parameterTypes)
        assertEquals("Z", method.returnType)
        assertEquals(
            Boolean::class.javaPrimitiveType,
            GuestAbi::class.java.getMethod("is64Bit").returnType,
        )
        assertNull(
            GuestDex.redirect(
                ImmutableInstruction35c(
                    Opcode.INVOKE_STATIC,
                    0,
                    0,
                    0,
                    0,
                    0,
                    0,
                    ImmutableMethodReference(PROCESS, "myPid", emptyList(), "I"),
                ),
                false,
            ),
        )
    }

    @Test
    fun rewritesAbiQueriesInADex() {
        val dex = dexFile()
        GuestDex.rewrite(
            dex,
            "com.example",
            File(root, "data"),
            File(root, "obb"),
            File(root, "cpuinfo").absolutePath,
        )
        val rewritten = DexFileFactory.loadDexFile(dex, Opcodes.getDefault())
        val cls = rewritten.classes.single { it.type == "Lcom/example/Abi;" }
        val readAbi = cls.methods.single { it.name == "readAbi" }
        val sget = readAbi.implementation!!.instructions.first() as ReferenceInstruction
        val field = sget.reference as FieldReference
        assertEquals("Ldev/armbat/GuestAbi;", field.definingClass)
        assertEquals("CPU_ABI", field.name)
        assertEquals("Ljava/lang/String;", field.type)
        val is64 = cls.methods.single { it.name == "is64" }
        val call = is64.implementation!!.instructions.first() as ReferenceInstruction
        val method = call.reference as MethodReference
        assertEquals("Ldev/armbat/GuestAbi;", method.definingClass)
        assertEquals("is64Bit", method.name)
        assertEquals("Z", method.returnType)
    }

    private fun dexFile(): File {
        val pool = DexPool(Opcodes.getDefault())
        val readAbi = ImmutableMethod(
            "Lcom/example/Abi;",
            "readAbi",
            null,
            "Ljava/lang/String;",
            0x401,
            null,
            null,
            ImmutableMethodImplementation(
                1,
                listOf(
                    buildField("CPU_ABI", "Ljava/lang/String;"),
                    ImmutableInstruction11x(Opcode.RETURN_OBJECT, 0),
                ),
                emptyList(),
                emptyList(),
            ),
        )
        val is64 = ImmutableMethod(
            "Lcom/example/Abi;",
            "is64",
            null,
            "Z",
            0x401,
            null,
            null,
            ImmutableMethodImplementation(
                1,
                listOf(
                    ImmutableInstruction35c(
                        Opcode.INVOKE_STATIC,
                        0,
                        0,
                        0,
                        0,
                        0,
                        0,
                        ImmutableMethodReference(PROCESS, "is64Bit", emptyList(), "Z"),
                    ),
                    ImmutableInstruction11x(Opcode.MOVE_RESULT, 0),
                    ImmutableInstruction11x(Opcode.RETURN, 0),
                ),
                emptyList(),
                emptyList(),
            ),
        )
        pool.internClass(
            ImmutableClassDef(
                "Lcom/example/Abi;",
                1,
                "Ljava/lang/Object;",
                null,
                null,
                null,
                null,
                listOf(readAbi, is64),
            ),
        )
        return File(root, "classes.dex").also { pool.writeTo(FileDataStore(it)) }
    }

    private companion object {
        const val BUILD = "Landroid/os/Build;"
        const val PROCESS = "Landroid/os/Process;"
    }
}
