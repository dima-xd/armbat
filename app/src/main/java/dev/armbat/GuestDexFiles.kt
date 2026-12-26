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
 * Points an archive's `new File(...)` at [GuestFile].
 *
 * The verifier wants an allocation and its constructor call to name one class.
 * All of them change here, and so does the superclass of a class that extends
 * File, whose constructor calls File's: no code path can mix the two, and the
 * flow between the two instructions does not have to be followed.
 */
internal object GuestDexFiles {
    const val FILE_CLASS = "Ljava/io/File;"
    private const val GUEST_FILE = "Ldev/armbat/GuestFile;"

    /** The instruction to emit in place of [instruction], or null to keep it. */
    fun instruction(instruction: Instruction): Instruction? = when (instruction) {
        is Instruction21c ->
            if (instruction.opcode == Opcode.NEW_INSTANCE &&
                (instruction.reference as? TypeReference)?.type == FILE_CLASS
            ) {
                ImmutableInstruction21c(
                    instruction.opcode,
                    instruction.registerA,
                    ImmutableTypeReference(GUEST_FILE),
                )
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
        if (method != null && method.definingClass == FILE_CLASS && method.name == "<init>") {
            ImmutableMethodReference(GUEST_FILE, method.name, method.parameterTypes, method.returnType)
        } else {
            null
        }

    /** Moves a class that extends File below [GuestFile]. */
    class Classes(rewriters: Rewriters) : ClassDefRewriter(rewriters) {
        override fun rewrite(classDef: ClassDef): ClassDef =
            if (classDef.superclass != FILE_CLASS) {
                super.rewrite(classDef)
            } else {
                object : RewrittenClassDef(classDef) {
                    override fun getSuperclass(): String = GUEST_FILE
                }
            }
    }
}
