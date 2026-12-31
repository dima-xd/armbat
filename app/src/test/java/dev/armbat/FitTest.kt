package dev.armbat

import org.junit.Assert.assertEquals
import org.junit.Test

/** Which preset real devices get. */
class FitTest {
    private fun cpu(vararg parts: String) = parts.withIndex().joinToString("\n\n") { (i, p) -> "processor\t: $i\nBogoMIPS\t: 38.40\nCPU implementer\t: 0x${p.substringBefore(':')}\nCPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0x${p.substringAfter(':')}\nCPU revision\t: 0" }
    private fun fit(want: String, name: String, small: String, large: String, ghz: Double, chip: String, memory: Double, wide: Int, high: Int) {
        val speed = Fit.speed(cpu(small, small, small, small, large), listOf(1800000, 1800000, 1800000, 1800000, (ghz * 1e6).toInt()))
        assertEquals("$name (processor %.1f, %.2f teraflops)".format(speed, Fit.teraflops(chip)), want, Fit.pick(speed, Fit.teraflops(chip), memory, wide * high / 1e6).name)
    }

    @Test fun devices() {
        fit("Lowest 50%", "Redmi 9A, Helio G25, 2 GB", "41:d03", "41:d03", 2.0, "PowerVR Rogue GE8320", 1.9, 720, 1600)
        fit("Lowest 50%", "Galaxy A13, Exynos 850, 4 GB", "41:d05", "41:d05", 2.0, "Mali-G52", 3.7, 1080, 2408)
        fit("Low 50%", "Redmi Note 11, Snapdragon 680, 6 GB", "41:d05", "41:d09", 2.4, "Adreno (TM) 610", 5.6, 1080, 2400)
        fit("Low 50%", "Helio G99, 8 GB", "41:d05", "41:d0b", 2.2, "Mali-G57 MC2", 7.6, 1080, 2400)
        fit("Medium 65%", "Galaxy A90 5G, Snapdragon 855, 6 GB", "51:805", "51:804", 2.84, "Adreno (TM) 640", 5.6, 1080, 2400)
        fit("Medium 60%", "Galaxy A55, Exynos 1480, 8 GB", "41:d05", "41:d41", 2.75, "Samsung Xclipse 530", 7.5, 1080, 2340)
        fit("High+ 75%", "Galaxy S21, Snapdragon 888, 8 GB", "41:d05", "41:d44", 2.84, "Adreno (TM) 660", 7.5, 1080, 2400)
        fit("High+ 100%", "Retroid, Snapdragon 8 Gen 2, 12 GB", "41:d46", "41:d4e", 3.2, "Adreno (TM) 740", 11.4, 1280, 960)
        fit("Ultra 100%", "Galaxy S24 Ultra, Snapdragon 8 Gen 3, 12 GB", "41:d80", "41:d82", 3.39, "Adreno (TM) 750", 11.4, 1080, 2340)
        fit("Max 100%", "Galaxy S25, Snapdragon 8 Elite, 12 GB", "51:001", "51:001", 4.47, "Adreno (TM) 830", 11.4, 1080, 2340)
    }

    @Test fun rates() { assertEquals(60, Fit.rate(3.52, 0.8)); assertEquals(60, Fit.rate(2.2, 0.24)); assertEquals(90, Fit.rate(3.84, 1.03)); assertEquals(90, Fit.rate(9.8, 3.69)); assertEquals(90, Fit.rate(0.0, 0.0)) }

    /** Nothing readable: High, as before. */
    @Test fun unknown() = assertEquals("High 65%", Fit.pick(Fit.speed("", listOf(0, 0)), Fit.teraflops(""), 8.0, 2.6).name)
}
