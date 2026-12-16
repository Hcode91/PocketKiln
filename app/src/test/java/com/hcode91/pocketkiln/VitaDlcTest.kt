package com.hcode91.pocketkiln

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class VitaDlcTest {
    /** A param.sfo with text values only (as a DLC item's has). */
    private fun sfo(vararg kv: Pair<String, String>): ByteArray {
        val keys = ByteArrayOutputStream(); val data = ByteArrayOutputStream(); val index = ByteArrayOutputStream()
        fun le16(o: ByteArrayOutputStream, v: Int) { o.write(v and 0xff); o.write(v shr 8 and 0xff) }
        fun le32(o: ByteArrayOutputStream, v: Int) { le16(o, v and 0xffff); le16(o, v ushr 16) }
        for ((k, v) in kv) {
            val b = v.toByteArray() + 0
            le16(index, keys.size()); le16(index, 0x0204); le32(index, b.size); le32(index, b.size); le32(index, data.size())
            keys.write(k.toByteArray() + 0); data.write(b)
        }
        val keyStart = 20 + index.size(); val dataStart = keyStart + keys.size()
        val out = ByteArrayOutputStream()
        out.write(byteArrayOf(0, 'P'.code.toByte(), 'S'.code.toByte(), 'F'.code.toByte()))
        le32(out, 0x101); le32(out, keyStart); le32(out, dataStart); le32(out, kv.size)
        out.write(index.toByteArray()); out.write(keys.toByteArray()); out.write(data.toByteArray())
        return out.toByteArray()
    }

    private fun zip(vararg files: Pair<String, ByteArray>): ByteArray {
        val bytes = ByteArrayOutputStream()
        ZipOutputStream(bytes).use { z -> for ((n, b) in files) { z.putNextEntry(ZipEntry(n)); z.write(b); z.closeEntry() } }
        return bytes.toByteArray()
    }

    @Test fun installsItemsAndSkipsOthers() {
        val save = Files.createTempDirectory("dlc").toFile()
        val z = zip(
            "PCSX00000/00DLC00200000000/sce_sys/param.sfo" to sfo("CATEGORY" to "ac", "TITLE" to "Swimsuit A", "TITLE_ID" to "PCSX00000"),
            "PCSX00000/00DLC00200000000/character/a.tmc" to byteArrayOf(1, 2, 3),
            "00DLC00210000000/sce_sys/param.sfo" to sfo("CATEGORY" to "ac", "TITLE" to "Swimsuit B"),
            "NOTADLCFOLDER123/sce_sys/param.sfo" to sfo("CATEGORY" to "gd"),
            "../../evil0000000000/x" to byteArrayOf(9),
        )
        val (installed, skipped) = VitaDlc.installZip(z.inputStream(), save)
        assertEquals(listOf("00DLC00200000000", "00DLC00210000000"), installed.map { it.dir })
        assertEquals(listOf("NOTADLCFOLDER123"), skipped)
        assertTrue(File(save, "addcont/00DLC00200000000/character/a.tmc").readBytes().contentEquals(byteArrayOf(1, 2, 3)))
        assertEquals(listOf("Swimsuit A", "Swimsuit B"), VitaDlc.list(save).map { it.title })
        assertEquals("PCSX00000", VitaDlc.list(save)[0].titleId)
        assertTrue(!File(save, "addcont.tmp").exists())
        VitaDlc.remove(save, "00DLC00200000000")
        assertEquals(listOf("00DLC00210000000"), VitaDlc.list(save).map { it.dir })
        save.deleteRecursively()
    }

    /** With KILN_DLC_ZIP set (a real DLC .zip, outside the repo), installs it and lists what it found. */
    @Test fun realZipIfGiven() {
        val path = System.getenv("KILN_DLC_ZIP") ?: return
        val save = Files.createTempDirectory("dlc").toFile()
        val (installed, skipped) = File(path).inputStream().use { VitaDlc.installZip(it, save) }
        println("installed: $installed, skipped: $skipped")
        assertTrue(installed.isNotEmpty())
        save.deleteRecursively()
    }
}
