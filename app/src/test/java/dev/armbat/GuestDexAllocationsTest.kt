package dev.armbat

import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.iface.instruction.Instruction
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.iface.reference.MethodReference
import com.android.tools.smali.dexlib2.iface.reference.TypeReference
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction10x
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction11n
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction12x
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction21c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableTypeReference
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestDexAllocationsTest {

    private val sparse = "Landroid/util/SparseArray;"
    private val ints = "Landroid/util/SparseIntArray;"
    private val longs = "Landroid/util/LongSparseArray;"
    private val loader = "Ldalvik/system/DexClassLoader;"
    private val legacy = mapOf(
        sparse to "Ldev/armbat/GuestSparseArrays\$Objects;",
        ints to "Ldev/armbat/GuestSparseArrays\$Ints;",
        loader to "Ldev/armbat/GuestDexClassLoader;",
    )

    private fun newInstance(register: Int, type: String) =
        ImmutableInstruction21c(Opcode.NEW_INSTANCE, register, ImmutableTypeReference(type))

    private fun init(type: String, vararg registers: Int, parameters: List<String> = emptyList()) =
        ImmutableInstruction35c(
            Opcode.INVOKE_DIRECT,
            registers.size,
            registers.getOrElse(0) { 0 },
            registers.getOrElse(1) { 0 },
            registers.getOrElse(2) { 0 },
            registers.getOrElse(3) { 0 },
            registers.getOrElse(4) { 0 },
            ImmutableMethodReference(type, "<init>", parameters, "V"),
        )

    /** The method as the rewriter emits it: each instruction or its replacement. */
    private fun rewrite(replacements: Map<String, String>, vararg code: Instruction): List<Instruction> {
        val allocations = GuestDexAllocations(replacements)
        return code.map { allocations.rewrite(it) ?: it }
    }

    private fun typeOf(instruction: Instruction): String =
        when (val reference = (instruction as ReferenceInstruction).reference) {
            is TypeReference -> reference.type
            is MethodReference -> reference.definingClass
            else -> error("no class in $instruction")
        }

    @Test
    fun replacesTheDefaultConstructor() {
        val out = rewrite(legacy, newInstance(0, sparse), init(sparse, 0), ImmutableInstruction10x(Opcode.RETURN_VOID))
        assertEquals("Ldev/armbat/GuestSparseArrays\$Objects;", typeOf(out[0]))
        assertEquals("Ldev/armbat/GuestSparseArrays\$Objects;", typeOf(out[1]))
        assertEquals(emptyList<String>(), ((out[1] as ReferenceInstruction).reference as MethodReference).parameterTypes)
    }

    @Test
    fun keepsAnExplicitCapacity() {
        val out = rewrite(
            legacy,
            newInstance(0, ints),
            ImmutableInstruction11n(Opcode.CONST_4, 1, 5),
            init(ints, 0, 1, parameters = listOf("I")),
        )
        val call = out[2] as ImmutableInstruction35c
        assertEquals("Ldev/armbat/GuestSparseArrays\$Ints;", typeOf(call))
        assertEquals(listOf("I"), (call.reference as MethodReference).parameterTypes)
        assertEquals(listOf(0, 1), listOf(call.registerC, call.registerD))
    }

    @Test
    fun followsAMoveToTheConstructor() {
        val out = rewrite(
            legacy,
            newInstance(0, sparse),
            ImmutableInstruction12x(Opcode.MOVE_OBJECT, 2, 0),
            init(sparse, 2),
        )
        assertEquals("Ldev/armbat/GuestSparseArrays\$Objects;", typeOf(out[2]))
    }

    @Test
    fun pairsNestedAllocations() {
        // new SparseArray(...) whose argument evaluation allocates a SparseIntArray.
        val out = rewrite(
            legacy,
            newInstance(0, sparse),
            newInstance(1, ints),
            init(ints, 1),
            init(sparse, 0),
        )
        assertEquals("Ldev/armbat/GuestSparseArrays\$Ints;", typeOf(out[2]))
        assertEquals("Ldev/armbat/GuestSparseArrays\$Objects;", typeOf(out[3]))
    }

    @Test
    fun leavesASubclassSuperCallAlone() {
        // An archive's own subclass calls the platform constructor on `this`,
        // which no new-instance in this method allocated.
        val call = init(sparse, 3)
        assertEquals(call, rewrite(legacy, call).single())
    }

    @Test
    fun leavesOtherClassesAlone() {
        val code = arrayOf<Instruction>(newInstance(0, longs), init(longs, 0))
        assertEquals(code.toList(), rewrite(legacy, *code))
    }

    @Test
    fun withoutTheLegacyTableOnlyTheLoaderChanges() {
        val out = rewrite(
            mapOf(loader to "Ldev/armbat/GuestDexClassLoader;"),
            newInstance(0, sparse),
            init(sparse, 0),
            newInstance(1, loader),
            init(loader, 1, 2, 3, 4, 5, parameters = listOf(
                "Ljava/lang/String;", "Ljava/lang/String;", "Ljava/lang/String;", "Ljava/lang/ClassLoader;",
            )),
        )
        assertEquals(sparse, typeOf(out[0]))
        assertEquals(sparse, typeOf(out[1]))
        assertEquals("Ldev/armbat/GuestDexClassLoader;", typeOf(out[2]))
        assertEquals("Ldev/armbat/GuestDexClassLoader;", typeOf(out[3]))
    }

    @Test
    fun legacySparseArraysFollowTheBoundsCheckLine() {
        assertTrue(GuestDex.wantsLegacySparseArrays(26))
        assertTrue(GuestDex.wantsLegacySparseArrays(28))
        assertFalse(GuestDex.wantsLegacySparseArrays(29))
        assertFalse(GuestDex.wantsLegacySparseArrays(36))
        assertFalse(GuestDex.wantsLegacySparseArrays(0))
    }
}
