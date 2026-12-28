package com.hcode91.pocketkiln

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayOutputStream
import java.io.DataOutputStream
import java.io.File
import java.nio.file.Files

class TrophiesTest {
    private val dir: File = Files.createTempDirectory("trp").toFile()

    private fun trp(files: List<Pair<String, ByteArray>>): File {
        val b = ByteArrayOutputStream(); val o = DataOutputStream(b)
        o.writeInt(0xDCA24D00.toInt()); o.writeInt(1); o.writeLong(0); o.writeInt(files.size); o.writeInt(64); o.writeInt(0)
        while (b.size() < 64) o.write(0)
        var at = 64L + 64 * files.size
        for ((n, d) in files) {
            o.write(n.toByteArray().copyOf(32)); o.writeLong(at); o.writeLong(d.size.toLong()); o.writeInt(0); o.write(ByteArray(12))
            at += d.size
        }
        files.forEach { o.write(it.second) }
        return File(dir, "TROPHY.TRP").apply { writeBytes(b.toByteArray()) }
    }

    @Test fun reads() {
        val conf = """<trophyconf><trophy id="000" hidden="no" ttype="P" pid="-1"/><trophy id="001" hidden="yes" ttype="S" pid="000"/></trophyconf>"""
        val words = """<trophyconf><trophy id="000" hidden="no" ttype="P" pid="-1">
            <name>All</name><detail>Get them all.</detail></trophy><trophy id="001" hidden="yes" ttype="S" pid="000"><name>Salt &amp; Pepper</name>
            <detail>Season it.</detail></trophy></trophyconf>"""
        val pictures = HashMap<Int, ByteArray>()
        val list = Trophies.extract(trp(listOf("TROPCONF.SFM" to conf.toByteArray(), "TROP.SFM" to "<x/>".toByteArray(), "TROP_01.SFM" to words.toByteArray(),
            "TROP001.PNG" to byteArrayOf(1, 2, 3)))) { i, b -> pictures[i] = b }
        assertEquals(listOf("All", "Salt & Pepper"), list.map { it.name })
        assertEquals(listOf("Platinum", "Silver"), list.map { it.grade })
        assertEquals("Season it.", list[1].desc)
        assertTrue(list[1].hidden && !list[0].hidden)
        assertArrayEquals(byteArrayOf(1, 2, 3), pictures[1])
    }

    @Test fun damagedFiles() {
        val f = trp(listOf("TROPCONF.SFM" to ByteArray(10)))
        assertTrue(Trophies.extract(f) { _, _ -> }.isEmpty())
        f.writeBytes(f.readBytes().copyOf(90))
        assertTrue(Trophies.extract(f) { _, _ -> }.isEmpty())
        f.writeBytes(ByteArray(200) { 7 })
        assertTrue(Trophies.extract(f) { _, _ -> }.isEmpty())
    }

    /** A real one, when it's there (never in the repository): KILN_TRP. */
    @Test fun realSet() {
        val f = System.getenv("KILN_TRP") ?: return
        var pictures = 0
        val list = Trophies.extract(File(f)) { _, b -> if (b[1] == 'P'.code.toByte()) pictures++ }
        list.forEach { println("${it.id} ${it.grade}${if (it.hidden) " (hidden)" else ""}: ${it.name} - ${it.desc}") }
        assertEquals(list.size, pictures)
        assertTrue(list.none { it.desc.isEmpty() })
    }
}
