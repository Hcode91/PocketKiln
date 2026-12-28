package com.hcode91.pocketkiln

import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/** What Android hands back to the library screen is told apart by number only: two uses of one number mix them up. */
class RequestCodesTest {
    @Test fun everyNumberIsUsedOnce() {
        val dir = File("src/main/java/com/hcode91/pocketkiln")
        val use = Regex("""const val (REQ_\w+) = (\d+)""")
        val own = listOf("MainActivity.kt", "BackupScreens.kt").flatMap { f -> use.findAll(File(dir, f).readText()).map { f + " " + it.groupValues[1] to it.groupValues[2].toInt() } }
        val relic = Regex("""\b([A-Z_]+) = (71\d\d)\b""").findAll(File(dir, "relic/RelicLibrary.java").readText()).map { "RelicLibrary " + it.groupValues[1] to it.groupValues[2].toInt() }
        val all = own + relic
        assertTrue(all.size > 18)
        val twice = all.groupBy { it.second }.filter { it.value.size > 1 }
        assertTrue("used twice: $twice", twice.isEmpty())
    }
}
