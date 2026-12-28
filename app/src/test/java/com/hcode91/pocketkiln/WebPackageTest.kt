package com.hcode91.pocketkiln

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Test
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class WebPackageTest {
    private fun zip(vararg files: Pair<String, String>): File = File.createTempFile("web", ".zip").also { f ->
        ZipOutputStream(f.outputStream()).use { z -> for ((n, t) in files) { z.putNextEntry(ZipEntry(n)); z.write(t.toByteArray()); z.closeEntry() } }
    }

    @Test fun findsTheGameInItsFolder() {
        val z = zip("Windows 64-Bit/x64/Game.exe" to "MZ", "Windows 64-Bit/x64/package.json" to "{\"name\":\"MyGame\"}",
            "Windows 64-Bit/x64/www/index.html" to "<html>", "Windows 64-Bit/x64/www/media/a b.webm" to "x")
        assertEquals("MyGame", WebPackage.nameOf(z))
        val out = Files.createTempDirectory("web").toFile()
        WebPackage.unpack(z, out)
        assertEquals("<html>", File(out, "index.html").readText())
        assertTrue(File(out, "media/a b.webm").isFile)
        assertFalse(File(out, "Game.exe").exists())
    }

    @Test fun otherZipsArent() {
        assertNull(WebPackage.nameOf(zip("readme.txt" to "hi")))
        assertNull(WebPackage.nameOf(zip("www/index.html" to "<html>")))      // (no package.json: another kind of website)
    }

    @Test fun nothingLandsOutsideTheGame() {
        val z = zip("package.json" to "{}", "www/index.html" to "x", "www/../../evil.txt" to "x")
        assertThrows(IOException::class.java) { WebPackage.unpack(z, Files.createTempDirectory("web").toFile()) }
    }

    /** With KILN_WEB_ZIP: a real one. */
    @Test fun realGame() {
        val f = System.getenv("KILN_WEB_ZIP")
        assumeTrue(f != null)
        val out = Files.createTempDirectory("web").toFile()
        assertEquals("EasyasPi", WebPackage.nameOf(File(f!!)))
        WebPackage.unpack(File(f), out)
        assertEquals(56, out.walk().count { it.isFile })
    }
}
