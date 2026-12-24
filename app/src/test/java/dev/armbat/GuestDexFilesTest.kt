package dev.armbat

import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.Opcodes
import com.android.tools.smali.dexlib2.iface.ClassDef
import com.android.tools.smali.dexlib2.iface.instruction.Instruction
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.immutable.ImmutableClassDef
import com.android.tools.smali.dexlib2.immutable.ImmutableDexFile
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction21c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction3rc
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableTypeReference
import com.android.tools.smali.dexlib2.rewriter.DexRewriter
import com.android.tools.smali.dexlib2.rewriter.Rewriter
import com.android.tools.smali.dexlib2.rewriter.RewriterModule
import com.android.tools.smali.dexlib2.rewriter.Rewriters
import java.io.File
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class GuestDexFilesTest {

    private val file = "Ljava/io/File;"
    private val string = "Ljava/lang/String;"

    private fun call(opcode: Opcode, type: String, name: String, parameters: List<String>) =
        ImmutableInstruction35c(
            opcode, parameters.size + 1, 3, 4, 5, 0, 0,
            ImmutableMethodReference(type, name, parameters, "V"),
        )

    private fun target(instruction: Instruction?): String =
        (instruction as ReferenceInstruction).reference.toString()

    @Test
    fun replacesTheAllocationAndEveryConstructor() {
        val allocation = GuestDexFiles.instruction(
            ImmutableInstruction21c(Opcode.NEW_INSTANCE, 3, ImmutableTypeReference(file)),
        )
        assertEquals("Ldev/armbat/GuestFile;", target(allocation))
        for (constructor in File::class.java.constructors) {
            val parameters = constructor.parameterTypes.map { "L${it.name.replace('.', '/')};" }
            GuestFile::class.java.getConstructor(*constructor.parameterTypes)
            assertEquals(
                "Ldev/armbat/GuestFile;-><init>(${parameters.joinToString("")})V",
                target(GuestDexFiles.instruction(call(Opcode.INVOKE_DIRECT, file, "<init>", parameters))),
            )
        }
    }

    @Test
    fun replacesTheRangeForm() {
        val out = GuestDexFiles.instruction(
            ImmutableInstruction3rc(
                Opcode.INVOKE_DIRECT_RANGE, 20, 2,
                ImmutableMethodReference(file, "<init>", listOf(string), "V"),
            ),
        ) as ImmutableInstruction3rc
        assertEquals("Ldev/armbat/GuestFile;-><init>($string)V", target(out))
        assertEquals(20 to 2, out.startRegister to out.registerCount)
    }

    @Test
    fun keepsEverythingElse() {
        assertNull(GuestDexFiles.instruction(call(Opcode.INVOKE_VIRTUAL, file, "delete", emptyList())))
        assertNull(GuestDexFiles.instruction(call(Opcode.INVOKE_DIRECT, "Lgame/File;", "<init>", emptyList())))
        for (opcode in listOf(Opcode.CHECK_CAST, Opcode.CONST_CLASS)) {
            assertNull(
                GuestDexFiles.instruction(ImmutableInstruction21c(opcode, 3, ImmutableTypeReference(file))),
            )
        }
    }

    @Test
    fun movesASubclassBelowTheReplacement() {
        fun define(type: String, superclass: String) =
            ImmutableClassDef(type, 1, superclass, null, null, null, null, null)
        val module = object : RewriterModule() {
            override fun getClassDefRewriter(rewriters: Rewriters): Rewriter<ClassDef> =
                GuestDexFiles.Classes(rewriters)
        }
        val out = DexRewriter(module).dexFileRewriter.rewrite(
            ImmutableDexFile(
                Opcodes.getDefault(),
                listOf(define("Lgame/Save;", file), define("Lgame/Menu;", "Ljava/lang/Object;")),
            ),
        )
        assertEquals(
            mapOf("Lgame/Save;" to "Ldev/armbat/GuestFile;", "Lgame/Menu;" to "Ljava/lang/Object;"),
            out.classes.associate { it.type to it.superclass },
        )
    }
}
