package dev.armbat

import com.android.tools.smali.dexlib2.DexFileFactory
import com.android.tools.smali.dexlib2.Opcode
import com.android.tools.smali.dexlib2.Opcodes
import com.android.tools.smali.dexlib2.iface.ClassDef
import com.android.tools.smali.dexlib2.iface.instruction.Instruction
import com.android.tools.smali.dexlib2.iface.instruction.ReferenceInstruction
import com.android.tools.smali.dexlib2.immutable.ImmutableClassDef
import com.android.tools.smali.dexlib2.immutable.ImmutableMethod
import com.android.tools.smali.dexlib2.immutable.ImmutableMethodImplementation
import com.android.tools.smali.dexlib2.immutable.ImmutableMethodParameter
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction10x
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction21c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction35c
import com.android.tools.smali.dexlib2.immutable.instruction.ImmutableInstruction3rc
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableMethodReference
import com.android.tools.smali.dexlib2.immutable.reference.ImmutableTypeReference
import com.android.tools.smali.dexlib2.writer.io.FileDataStore
import com.android.tools.smali.dexlib2.writer.pool.DexPool
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.FileReader
import java.io.FileWriter
import java.io.RandomAccessFile
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestDexFilesTest {

    private val string = "Ljava/lang/String;"
    private val file = "Ljava/io/File;"
    private val sqlite = "Landroid/database/sqlite/SQLiteDatabase;"
    private val factory = "Landroid/database/sqlite/SQLiteDatabase\$CursorFactory;"
    private val errors = "Landroid/database/DatabaseErrorHandler;"

    private val classes = listOf(
        File::class.java to GuestFile::class.java,
        FileInputStream::class.java to GuestFileInputStream::class.java,
        FileOutputStream::class.java to GuestFileOutputStream::class.java,
        RandomAccessFile::class.java to GuestRandomAccessFile::class.java,
        FileReader::class.java to GuestFileReader::class.java,
        FileWriter::class.java to GuestFileWriter::class.java,
    )

    private fun call(opcode: Opcode, type: String, name: String, vararg parameters: String) =
        ImmutableInstruction35c(
            opcode, parameters.size + 1, 0, 1, 2, 3, 4,
            ImmutableMethodReference(type, name, parameters.toList(), "V"),
        )

    private fun allocate(type: String) =
        ImmutableInstruction21c(Opcode.NEW_INSTANCE, 0, ImmutableTypeReference(type))

    private fun target(instruction: Instruction?): String =
        (instruction as ReferenceInstruction).reference.toString()

    @Test
    fun replacesEveryClassAndConstructor() {
        assertEquals(
            classes.associate { (from, to) -> from.descriptorString() to to.descriptorString() },
            GuestDexFiles.REPLACEMENTS,
        )
        for ((from, to) in classes) {
            assertEquals(
                to.descriptorString(),
                target(GuestDexFiles.instruction(allocate(from.descriptorString()))),
            )
            for (constructor in from.constructors) {
                to.getConstructor(*constructor.parameterTypes)
                val parameters = constructor.parameterTypes.map { it.descriptorString() }.toTypedArray()
                val before = call(Opcode.INVOKE_DIRECT, from.descriptorString(), "<init>", *parameters)
                assertEquals(
                    "${to.descriptorString()}-><init>(${parameters.joinToString("")})V",
                    target(GuestDexFiles.instruction(before)),
                )
            }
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
        assertNull(GuestDexFiles.instruction(call(Opcode.INVOKE_VIRTUAL, file, "delete")))
        assertNull(GuestDexFiles.instruction(call(Opcode.INVOKE_DIRECT, "Lgame/File;", "<init>")))
        for (opcode in listOf(Opcode.CHECK_CAST, Opcode.CONST_CLASS)) {
            assertNull(
                GuestDexFiles.instruction(ImmutableInstruction21c(opcode, 3, ImmutableTypeReference(file))),
            )
        }
    }

    /** A redirect to a method that is not there would only fail once the archive calls it. */
    @Test
    fun redirectsADatabaseOpenedByItsPath() {
        val helpers = GuestDatabases::class.java.methods
            .map { method -> method.name to method.parameterTypes.map { it.descriptorString() } }
        for ((name, parameters) in listOf(
            "openDatabase" to listOf(string, factory, "I"),
            "openDatabase" to listOf(string, factory, "I", errors),
            "openOrCreateDatabase" to listOf(string, factory),
            "openOrCreateDatabase" to listOf(string, factory, errors),
        )) {
            val before = ImmutableInstruction35c(
                Opcode.INVOKE_STATIC, parameters.size, 0, 1, 2, 3, 4,
                ImmutableMethodReference(sqlite, name, parameters, sqlite),
            )
            assertEquals(
                "Ldev/armbat/GuestDatabases;->$name(${parameters.joinToString("")})$sqlite",
                target(GuestDex.redirect(before, readsPixels = false)),
            )
            assertTrue(name, name to parameters in helpers)
        }
        val byFile = ImmutableInstruction35c(
            Opcode.INVOKE_STATIC, 2, 0, 1, 2, 3, 4,
            ImmutableMethodReference(sqlite, "openOrCreateDatabase", listOf(file, factory), sqlite),
        )
        assertNull(GuestDex.redirect(byFile, readsPixels = false))
    }

    /** The whole pass, on a dex that holds nothing else to rewrite. */
    @Test
    fun rewritesADex() {
        val root = Files.createTempDirectory("armbat-dex").toFile()
        try {
            val dex = File(root, "classes.dex")
            write(dex)
            GuestDex.rewrite(dex, "com.example.game", File(root, "data"), File(root, "obb"), "/cpu")
            val out = DexFileFactory.loadDexFile(dex, Opcodes.getDefault()).classes.associateBy { it.type }
            assertEquals("Ldev/armbat/GuestFile;", out.getValue("Lgame/Save;").superclass)
            assertEquals(
                listOf("Ldev/armbat/GuestFile;-><init>($string)V"),
                references(out.getValue("Lgame/Save;")),
            )
            assertEquals("Ljava/lang/Object;", out.getValue("Lgame/Menu;").superclass)
            assertEquals(
                listOf(
                    "Ldev/armbat/GuestFile;", "Ldev/armbat/GuestFile;-><init>($string)V",
                    "Ldev/armbat/GuestFileInputStream;",
                    "Ldev/armbat/GuestFileInputStream;-><init>($string)V",
                ),
                references(out.getValue("Lgame/Menu;")),
            )
        } finally {
            root.deleteRecursively()
        }
    }

    private fun references(type: ClassDef): List<String> =
        type.methods.single().implementation!!.instructions
            .filterIsInstance<ReferenceInstruction>().map { it.reference.toString() }

    private fun write(dex: File) {
        val stream = "Ljava/io/FileInputStream;"
        val method = ImmutableMethod(
            "Lgame/Menu;", "open", null, "V", 9, null, null,
            ImmutableMethodImplementation(
                2,
                listOf(
                    allocate(file), call(Opcode.INVOKE_DIRECT, file, "<init>", string),
                    allocate(stream), call(Opcode.INVOKE_DIRECT, stream, "<init>", string),
                    ImmutableInstruction10x(Opcode.RETURN_VOID),
                ),
                null, null,
            ),
        )
        val pool = DexPool(Opcodes.getDefault())
        val constructor = ImmutableMethod(
            "Lgame/Save;", "<init>", listOf(ImmutableMethodParameter(string, null, null)), "V",
            0x10001, null, null,
            ImmutableMethodImplementation(
                2,
                listOf(
                    call(Opcode.INVOKE_DIRECT, file, "<init>", string),
                    ImmutableInstruction10x(Opcode.RETURN_VOID),
                ),
                null, null,
            ),
        )
        pool.internClass(
            ImmutableClassDef("Lgame/Save;", 1, file, null, null, null, null, listOf(constructor)),
        )
        pool.internClass(
            ImmutableClassDef("Lgame/Menu;", 1, "Ljava/lang/Object;", null, null, null, null, listOf(method)),
        )
        pool.writeTo(FileDataStore(dex))
    }
}
