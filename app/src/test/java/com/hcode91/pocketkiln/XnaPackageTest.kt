package com.hcode91.pocketkiln

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class XnaPackageTest {
    private val dir: File = Files.createTempDirectory("xna").toFile()

    /** A package with a folder, a program in it (made-up bytes) and a file whose blocks aren't in a row. */
    private fun sample(licence: Int, exe: ByteArray, song: ByteArray, name: String = "game.exe"): ByteArray {
        val base = 0xB000
        val b = ByteArray(base + 0x1000 * 12)
        fun be(at: Int, v: Int, n: Int) { for (i in 0 until n) b[at + i] = (v ushr 8 * (n - 1 - i)).toByte() }
        "LIVE".toByteArray().copyInto(b)
        be(0x340, 0xAD0E, 4)
        b[0x37B] = 1                                   // one copy of each table
        be(0x22C + 8, licence, 4)
        b[0x37C] = 1
        "Test Game".toByteArray(Charsets.UTF_16BE).copyInto(b, 0x411)
        fun block(n: Int) = base + 0x1000 * (n + 1)    // after the first table
        fun entry(k: Int, n: String, flags: Int, first: Int, parent: Int, size: Int) {
            val at = block(0) + k * 0x40
            n.toByteArray().copyInto(b, at)
            b[at + 0x28] = (n.length or flags).toByte()
            for (i in 0..2) b[at + 0x2F + i] = (first ushr 8 * i).toByte()
            be(at + 0x32, parent, 2)
            be(at + 0x34, size, 4)
        }
        entry(0, "ABCD", 0x80, 0, 0xFFFF, 0)
        entry(1, name, 0x40, 1, 0, exe.size)
        entry(2, "song", 0, 5, 0, song.size)
        exe.copyInto(b, block(1))
        song.copyInto(b, block(5), 0, 0x1000)
        song.copyInto(b, block(3), 0x1000)
        be(base + 5 * 0x18 + 0x15, 3, 3)               // block 3 follows block 5
        return b
    }

    @Test fun unpacks() {
        val exe = ByteArray(0x1234) { (it * 7).toByte() }
        val song = ByteArray(0x1800) { (it / 9).toByte() }
        val zip = File(dir, "game.zip")
        ZipOutputStream(zip.outputStream()).use { z ->
            z.putNextEntry(ZipEntry("readme.txt")); z.write(1); z.closeEntry()
            z.putNextEntry(ZipEntry("5841/0000/AB12")); z.write(sample(1, exe, song)); z.closeEntry()
        }
        val out = File(dir, "out").apply { mkdirs() }
        val g = XnaPackage.unpack(XnaPackage.find(zip, File(dir, "tmp")), out)
        assertEquals("Test Game", g.title)
        assertEquals("ABCD/game.exe", g.exe)
        assertFalse(g.trial)
        assertArrayEquals(exe, File(out, g.exe).readBytes())
        assertArrayEquals(song, File(out, "ABCD/song").readBytes())
    }

    @Test fun trialAndBadNames() {
        val pkg = File(dir, "pkg").apply { writeBytes(sample(0, ByteArray(9), ByteArray(0x1001))) }
        assertTrue(XnaPackage.unpack(XnaPackage.find(pkg, File(dir, "tmp")), File(dir, "o2")).trial)
        pkg.writeBytes(sample(1, ByteArray(9), ByteArray(0x1001), "../up.exe"))
        assertThrows(XnaPackage.Bad::class.java) { XnaPackage.unpack(pkg, File(dir, "o3")) }
    }

    /** The real thing, when it's there (never in the repository): KILN_XNA_ZIP, and its files unpacked in KILN_XNA_DIR. */
    @Test fun realGame() {
        val zip = System.getenv("KILN_XNA_ZIP") ?: return
        val out = File(dir, "real").apply { mkdirs() }
        val g = XnaPackage.unpack(XnaPackage.find(File(zip), File(dir, "tmp")), out)
        println("${g.title} / ${g.exe} / trial ${g.trial}")
        val want = File(System.getenv("KILN_XNA_DIR")!!)
        val files = want.walk().filter { it.isFile }.toList()
        assertTrue(files.isNotEmpty())
        for (f in files) assertArrayEquals(f.path, f.readBytes(), File(out, f.relativeTo(want).path).readBytes())
        assertEquals(files.size, out.walk().count { it.isFile })
    }
}
