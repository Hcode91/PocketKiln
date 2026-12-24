package com.hcode91.pocketkiln

import com.hcode91.pocketkiln.j2me.J2me
import com.hcode91.pocketkiln.j2me.Platform
import com.hcode91.pocketkiln.j2me.Scaler
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import java.io.File
import java.nio.file.Files
import javax.microedition.lcdui.Graphics
import javax.microedition.lcdui.Image
import javax.microedition.lcdui.ImageAccess
import javax.microedition.rms.RecordStore

class J2meRuntimeTest {
    private val dir: File = Files.createTempDirectory("j2me").toFile()

    init {
        J2me.platform = object : Platform {
            override fun decodeImage(data: ByteArray, off: Int, len: Int, size: IntArray): IntArray? = null
            override fun fontMetrics(px: Int, style: Int, out: IntArray) { out[0] = px; out[1] = 2 }
            override fun renderText(s: String, px: Int, style: Int, out: IntArray): ByteArray? = null
            override fun measureText(s: String, px: Int, style: Int) = s.length * px / 2f
            override fun present(pixels: IntArray, w: Int, h: Int) {}
            override fun saveDir() = dir
            override fun appProperty(key: String): String? = null
            override fun exit() {}
        }
    }

    /** A 3 x 2 picture with every pixel different: 1 2 3 / 4 5 6 (opaque). */
    private fun source(): Image = Image.createRGBImage(IntArray(6) { 0xFF000000.toInt() or (it + 1) }, 3, 2, true)

    private fun drawn(transform: Int, w: Int, h: Int): IntArray {
        val target = Image.createImage(w, h)
        target.graphics.drawRegion(source(), 0, 0, 3, 2, transform, 0, 0, Graphics.TOP or Graphics.LEFT)
        return ImageAccess.pixels(target).map { it and 0xFF }.toIntArray()
    }

    @Test fun drawRegionTransforms() {
        J2me.scale = 1
        assertArrayEquals(intArrayOf(1, 2, 3, 4, 5, 6), drawn(0, 3, 2))           // NONE
        assertArrayEquals(intArrayOf(3, 2, 1, 6, 5, 4), drawn(2, 3, 2))           // MIRROR
        assertArrayEquals(intArrayOf(6, 5, 4, 3, 2, 1), drawn(3, 3, 2))           // ROT180
        assertArrayEquals(intArrayOf(4, 5, 6, 1, 2, 3), drawn(1, 3, 2))           // MIRROR_ROT180
        assertArrayEquals(intArrayOf(4, 1, 5, 2, 6, 3), drawn(5, 2, 3))           // ROT90 (clockwise)
        assertArrayEquals(intArrayOf(3, 6, 2, 5, 1, 4), drawn(6, 2, 3))           // ROT270
        assertArrayEquals(intArrayOf(1, 4, 2, 5, 3, 6), drawn(4, 2, 3))           // MIRROR_ROT270
        assertArrayEquals(intArrayOf(6, 3, 5, 2, 4, 1), drawn(7, 2, 3))           // MIRROR_ROT90
    }

    @Test fun scaledDrawingCoversWholeGamePixels() {
        J2me.scale = 3
        val img = Image.createImage(4, 4)
        val g = img.graphics
        g.setColor(0x000000)
        g.fillRect(0, 0, 4, 4)
        g.setColor(0xFF0000)
        g.translate(1, 1)
        g.fillRect(0, 0, 1, 1)
        val px = ImageAccess.pixels(img)
        for (y in 0 until 12) for (x in 0 until 12) {
            val red = x in 3..5 && y in 3..5
            assertEquals("($x,$y)", if (red) 0xFFFF0000.toInt() else 0xFF000000.toInt(), px[y * 12 + x])
        }
        J2me.scale = 1
    }

    @Test fun scale2xRoundsDiagonals() {
        val a = 1; val b = 2
        // a diagonal edge: the corner pixel takes its neighbours' colour
        val out = Scaler.scale2x(intArrayOf(a, b, b, b), 2, 2)
        assertEquals(4 * 4, out.size)
        assertEquals(a, out[0])
        // the top-left pixel's bottom-right quarter becomes b (b above-right... both neighbours b)
        assertEquals(b, out[1 * 4 + 1])
        assertArrayEquals(IntArray(16) { 7 }, Scaler.scale(IntArray(4) { 7 }, 2, 2, 2, Scaler.FILTER_SCALEX))
        assertEquals(36, Scaler.scale(IntArray(1) { 5 }, 1, 1, 6, Scaler.FILTER_SCALEX).size)
    }

    @Test fun recordStoresAreKept() {
        val s = RecordStore.openRecordStore("GOW save", true)
        val id = s.addRecord(byteArrayOf(1, 2, 3), 0, 3)
        s.setRecord(id, byteArrayOf(9, 8), 0, 2)
        s.closeRecordStore()
        val again = RecordStore.openRecordStore("GOW save", false)
        assertEquals(1, again.numRecords)
        assertArrayEquals(byteArrayOf(9, 8), again.getRecord(id))
        again.closeRecordStore()
        assertEquals(listOf("GOW save"), RecordStore.listRecordStores()!!.toList())
        RecordStore.deleteRecordStore("GOW save")
        assertNull(RecordStore.listRecordStores())
    }

    @Test fun keySets() {
        val k = J2meGameActivity.keyCodes("siemens")
        assertEquals(-26, k["ok"]); assertEquals(-59, k["up"]); assertEquals(-4, k["soft_right"]); assertEquals(35, k["#"])
    }
}
