package dev.armbat

import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.iface.ClassDef
import com.android.tools.smali.dexlib2.iface.instruction.Instruction
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction21c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction35c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction3rc
import com.android.tools.smali.dexlib2.iface.reference.MethodReference
import com.android.tools.smali.dexlib2.iface.reference.TypeReference
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction21c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction3rc
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableTypeReference
import com.android.tools.smali.dexlib2.rewriter.ClassDefRewriter
import com.android.tools.smali.dexlib2.rewriter.Rewriters

/**
 * Points an archive's `new File(...)`, and the classes that open a file by its
 * name, at the container's subclasses; see [GuestFile].
 *
 * The verifier wants an allocation and its constructor call to name one class.
 * All of them change here, and so does the superclass of a class that extends
 * one of them, whose constructor calls its constructor: no code path can mix
 * the two, and the flow between the two instructions does not have to be
 * followed.
 */
internal object GuestDexFiles {
    /** The platform's class, and the subclass that takes its place. */
    val REPLACEMENTS = listOf(
        "File", "FileInputStream", "FileOutputStream", "RandomAccessFile", "FileReader", "FileWriter",
    ).associate { "Ljava/io/$it;" to "Ldev/armbat/Guest$it;" }

    /** The instruction to emit in place of [instruction], or null to keep it. */
    fun instruction(instruction: Instruction): Instruction? = when (instruction) {
        is Instruction21c -> if (instruction.opcode == Opcode.NEW_INSTANCE) {
            REPLACEMENTS[(instruction.reference as? TypeReference)?.type]?.let {
                ImmutableInstruction21c(
                    instruction.opcode,
                    instruction.registerA,
                    ImmutableTypeReference(it),
                )
            }
        } else {
            null
        }
        is Instruction35c -> constructor(instruction.reference as? MethodReference)?.let {
            ImmutableInstruction35c(
                instruction.opcode,
                instruction.registerCount,
                instruction.registerC,
                instruction.registerD,
                instruction.registerE,
                instruction.registerF,
                instruction.registerG,
                it,
            )
        }
        is Instruction3rc -> constructor(instruction.reference as? MethodReference)?.let {
            ImmutableInstruction3rc(
                instruction.opcode,
                instruction.startRegister,
                instruction.registerCount,
                it,
            )
        }
        else -> null
    }

    private fun constructor(method: MethodReference?): MethodReference? =
        if (method?.name != "<init>") {
            null
        } else {
            REPLACEMENTS[method.definingClass]?.let {
                ImmutableMethodReference(it, method.name, method.parameterTypes, method.returnType)
            }
        }

    /** Moves a class that extends one of the platform's below its replacement. */
    class Classes(rewriters: Rewriters) : ClassDefRewriter(rewriters) {
        override fun rewrite(classDef: ClassDef): ClassDef {
            val replacement = REPLACEMENTS[classDef.superclass] ?: return super.rewrite(classDef)
            return object : RewrittenClassDef(classDef) {
                override fun getSuperclass(): String = replacement
            }
        }
    }
}
