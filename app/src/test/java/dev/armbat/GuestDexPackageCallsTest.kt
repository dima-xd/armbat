package dev.armbat

import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.iface.instruction.Instruction
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.iface.reference.MethodReference
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class GuestDexPackageCallsTest {

    private fun call(
        opcode: Opcode,
        type: String,
        name: String,
        parameters: List<String>,
        result: String,
    ): Instruction = ImmutableInstruction35c(
        opcode, parameters.size + 1, 3, 4, 0, 0, 0,
        ImmutableMethodReference(type, name, parameters, result),
    )

    private fun describe(instruction: Instruction?): String {
        val reference = (instruction as ReferenceInstruction).reference as MethodReference
        return "${instruction.opcode} $reference"
    }

    @Test
    fun passesTheReceiverFirst() {
        for (name in listOf("show", "cancel")) {
            assertEquals(
                "INVOKE_STATIC Ldev/armbat/GuestPackageCalls;->$name(Landroid/widget/Toast;)V",
                describe(
                    GuestDex.packageCall(
                        call(
                            Opcode.INVOKE_VIRTUAL, "Landroid/widget/Toast;", name, emptyList(), "V",
                        ),
                    ),
                ),
            )
        }
        assertEquals(
            "INVOKE_STATIC Ldev/armbat/GuestPackageCalls;->getApplicationRestrictions(" +
                "Landroid/os/UserManager;Ljava/lang/String;)Landroid/os/Bundle;",
            describe(
                GuestDex.packageCall(
                    call(
                        Opcode.INVOKE_VIRTUAL, "Landroid/os/UserManager;",
                        "getApplicationRestrictions", listOf("Ljava/lang/String;"),
                        "Landroid/os/Bundle;",
                    ),
                ),
            ),
        )
    }

    /** A Toast subclass that calls super.show() would come back to its own show(). */
    @Test
    fun leavesASuperCallAlone() {
        assertNull(
            GuestDex.packageCall(
                call(Opcode.INVOKE_SUPER, "Landroid/widget/Toast;", "show", emptyList(), "V"),
            ),
        )
    }
}
