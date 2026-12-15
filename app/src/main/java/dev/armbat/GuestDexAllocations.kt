package dev.armbat

import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.iface.instruction.FiveRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.Instruction
import com.android.tools.smali.dexlib2.iface.instruction.OneRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.iface.instruction.RegisterRangeInstruction
import com.android.tools.smali.dexlib2.iface.instruction.ThreeRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.TwoRegisterInstruction
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction12x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction21c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction22x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction32x
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction35c
import com.android.tools.smali.dexlib2.iface.instruction.formats.Instruction3rc
import com.android.tools.smali.dexlib2.iface.reference.MethodReference
import com.android.tools.smali.dexlib2.iface.reference.TypeReference
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction21c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction3rc
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableTypeReference

/**
 * Points an archive's `new X(...)` at a container subclass of X.
 *
 * An allocation is two instructions: `new-instance vA, X` and, once the
 * arguments are ready, `invoke-direct {vA, ...}, X-><init>(...)`. Both have to
 * name the same class or the verifier rejects the method, so the allocation is
 * followed by register from one to the other, through move-object aliases.
 * Arguments can hold allocations of their own, so each pending one keeps its
 * own identity. Each replacement subclasses its platform class and declares
 * the same constructors, so the archive can keep the object anywhere the
 * platform type is expected.
 *
 * [replacements] maps a platform type descriptor to its replacement's. One
 * instance follows the instructions of a dex in the order the rewriter visits
 * them.
 */
internal class GuestDexAllocations(private val replacements: Map<String, String>) {
    private val pending = mutableMapOf<Int, Pending>()
    private var nextId = 0

    private class Pending(val id: Int, val platformType: String, val replacementType: String)

    /**
     * The instruction to emit in place of [instruction], or null to keep it.
     * Called for every instruction, in order, so that aliases and abandoned
     * allocations are seen.
     */
    fun rewrite(instruction: Instruction): Instruction? {
        if (instruction is Instruction21c && instruction.opcode == Opcode.NEW_INSTANCE) {
            pending.remove(instruction.registerA)
            val type = (instruction.reference as? TypeReference)?.type ?: return null
            val replacement = replacements[type] ?: return null
            pending[instruction.registerA] = Pending(nextId++, type, replacement)
            return ImmutableInstruction21c(
                Opcode.NEW_INSTANCE,
                instruction.registerA,
                ImmutableTypeReference(replacement),
            )
        }

        val move = when (instruction) {
            is Instruction12x -> if (instruction.opcode == Opcode.MOVE_OBJECT) {
                instruction.registerA to instruction.registerB
            } else null
            is Instruction22x -> if (instruction.opcode == Opcode.MOVE_OBJECT_FROM16) {
                instruction.registerA to instruction.registerB
            } else null
            is Instruction32x -> if (instruction.opcode == Opcode.MOVE_OBJECT_16) {
                instruction.registerA to instruction.registerB
            } else null
            else -> null
        }
        if (move != null) {
            val allocation = pending[move.second]
            pending.remove(move.first)
            if (allocation != null) {
                pending[move.first] = allocation
            }
            return null
        }
        if (pending.isEmpty()) {
            return null
        }
        val receiver = when (instruction) {
            is Instruction35c -> if (instruction.opcode == Opcode.INVOKE_DIRECT &&
                instruction.registerCount > 0
            ) instruction.registerC else null
            is Instruction3rc -> if (instruction.opcode == Opcode.INVOKE_DIRECT_RANGE &&
                instruction.registerCount > 0
            ) instruction.startRegister else null
            else -> null
        }
        val allocation = receiver?.let { pending[it] }
        if (allocation != null) {
            val constructor = constructor(instruction, allocation)
            if (constructor != null) {
                pending.entries.removeAll { it.value.id == allocation.id }
                return constructor
            }
        }
        // Any other use of an uninitialized reference is not a constructor
        // path. Forget only the registers this instruction touches: an outer
        // allocation stays pending while an inner argument is evaluated.
        for (register in registersOf(instruction)) {
            pending.remove(register)
        }
        if (instruction.opcode == Opcode.THROW || instruction.opcode.name.startsWith("RETURN")) {
            pending.clear()
        }
        return null
    }

    /** The constructor call on the replacement, if [instruction] initializes [allocation]. */
    private fun constructor(instruction: Instruction, allocation: Pending): Instruction? {
        val reference = (instruction as? ReferenceInstruction)?.reference as? MethodReference
            ?: return null
        if (reference.definingClass != allocation.platformType || reference.name != "<init>") {
            return null
        }
        val target = ImmutableMethodReference(
            allocation.replacementType,
            reference.name,
            reference.parameterTypes,
            reference.returnType,
        )
        return when (instruction) {
            is Instruction35c -> ImmutableInstruction35c(
                instruction.opcode,
                instruction.registerCount,
                instruction.registerC,
                instruction.registerD,
                instruction.registerE,
                instruction.registerF,
                instruction.registerG,
                target,
            )
            is Instruction3rc -> ImmutableInstruction3rc(
                instruction.opcode,
                instruction.startRegister,
                instruction.registerCount,
                target,
            )
            else -> null
        }
    }

    /** Register operands carried by an instruction, including output registers. */
    private fun registersOf(instruction: Instruction): List<Int> =
        when (instruction) {
            is FiveRegisterInstruction -> listOf(
                instruction.registerC,
                instruction.registerD,
                instruction.registerE,
                instruction.registerF,
                instruction.registerG,
            ).take(instruction.registerCount)
            is RegisterRangeInstruction ->
                (instruction.startRegister until instruction.startRegister + instruction.registerCount).toList()
            is ThreeRegisterInstruction -> listOf(
                instruction.registerA, instruction.registerB, instruction.registerC,
            )
            is TwoRegisterInstruction -> listOf(instruction.registerA, instruction.registerB)
            is OneRegisterInstruction -> listOf(instruction.registerA)
            else -> emptyList()
        }
}
