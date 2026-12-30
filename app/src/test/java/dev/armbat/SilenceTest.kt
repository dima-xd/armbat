package dev.armbat

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class SilenceTest {
    @Test
    fun parsesCallsSeparatelyFromNativeNamesAndHolds() {
        val plan = Silence.parse(
            "libstub\ncall:java.lang.Runtime#exec\nflag:a.B#c=true",
        )
        assertEquals("libstub", plan?.silenced)
        assertEquals("java.lang.Runtime#exec", plan?.calls)
        assertEquals(listOf("a.B#c=true"), plan?.holds)
    }

    @Test
    fun ignoresEmptyCallAndCommentLines() {
        assertNull(Silence.parse("# comment\ncall:\n"))
    }
}
