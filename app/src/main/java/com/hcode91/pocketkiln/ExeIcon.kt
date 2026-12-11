package com.hcode91.pocketkiln

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import java.io.File
import java.io.RandomAccessFile
import java.nio.channels.FileChannel
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * A Windows program's own icon, read from its .exe (the PE resource section: every RT_ICON image, the largest
 * one wins), and laid out as a 2:3 cover for the library.
 */
object ExeIcon {

    /** The largest icon image in [exe], or null if it has none. */
    fun largest(exe: File): Bitmap? = runCatching {
        // mapped rather than read: an exe can be hundreds of MB (a Godot game's has its whole data pack at the end)
        val b = RandomAccessFile(exe, "r").use { r ->
            r.channel.map(FileChannel.MapMode.READ_ONLY, 0, minOf(r.length(), Int.MAX_VALUE.toLong()))
        }.order(ByteOrder.LITTLE_ENDIAN)
        val pe = b.getInt(0x3C)
        if (b.getInt(pe) != 0x4550) return null                      // "PE\0\0"
        val sections = b.getShort(pe + 6).toInt() and 0xFFFF
        val optSize = b.getShort(pe + 20).toInt() and 0xFFFF
        val opt = pe + 24
        val dirs = if ((b.getShort(opt).toInt() and 0xFFFF) == 0x20B) opt + 112 else opt + 96   // PE32+ or PE32
        val rsrcRva = b.getInt(dirs + 2 * 8)
        if (rsrcRva == 0) return null
        val secTable = opt + optSize
        fun offset(rva: Int): Int {
            for (i in 0 until sections) {
                val s = secTable + 40 * i
                val vsize = b.getInt(s + 8); val va = b.getInt(s + 12); val rawSize = b.getInt(s + 16); val raw = b.getInt(s + 20)
                if (rva >= va && rva < va + maxOf(vsize, rawSize)) return rva - va + raw
            }
            return -1
        }
        val base = offset(rsrcRva)
        if (base < 0) return null
        // a resource directory's entries: (id or name, offset with the high bit set for a subdirectory)
        fun entries(dir: Int): List<Pair<Int, Int>> {
            val named = b.getShort(base + dir + 12).toInt() and 0xFFFF
            val ids = b.getShort(base + dir + 14).toInt() and 0xFFFF
            return (0 until named + ids).map { k -> b.getInt(base + dir + 16 + 8 * k) to b.getInt(base + dir + 16 + 8 * k + 4) }
        }
        var best: Bitmap? = null
        for ((type, typeDir) in entries(0)) {
            if (type != 3 || typeDir >= 0) continue                    // RT_ICON, a subdirectory
            for ((_, nameDir) in entries(typeDir and 0x7FFFFFFF)) {
                if (nameDir >= 0) continue
                for ((_, leaf) in entries(nameDir and 0x7FFFFFFF)) {
                    if (leaf < 0) continue
                    val rva = b.getInt(base + leaf)
                    val size = b.getInt(base + leaf + 4)
                    val off = offset(rva)
                    if (off < 0 || size <= 0 || off.toLong() + size > b.capacity()) continue
                    val bytes = ByteArray(size)
                    b.position(off)
                    b.get(bytes)
                    val bmp = decode(bytes, 0, size) ?: continue
                    if (best == null || bmp.width > best.width) best = bmp
                }
            }
        }
        best
    }.getOrNull()

    /** One RT_ICON image: a PNG, or a bitmap (DIB) that gets an .ico header so it can be decoded. */
    private fun decode(data: ByteArray, off: Int, size: Int): Bitmap? {
        val png = size > 8 && data[off] == 0x89.toByte() && data[off + 1] == 'P'.code.toByte()
        if (png) return BitmapFactory.decodeByteArray(data, off, size)
        val dib = ByteBuffer.wrap(data, off, size).order(ByteOrder.LITTLE_ENDIAN)
        val w = dib.getInt(off + 4)
        val h = dib.getInt(off + 8) / 2
        val bits = dib.getShort(off + 14).toInt()
        val ico = ByteBuffer.allocate(22 + size).order(ByteOrder.LITTLE_ENDIAN)
        ico.putShort(0).putShort(1).putShort(1)                              // ICONDIR: one image
        ico.put((if (w >= 256) 0 else w).toByte()).put((if (h >= 256) 0 else h).toByte()).put(0).put(0)
        ico.putShort(1).putShort(bits.toShort()).putInt(size).putInt(22)    // ICONDIRENTRY
        ico.put(data, off, size)
        return BitmapFactory.decodeByteArray(ico.array(), 0, ico.position())
    }

    /**
     * The icon as a 2:3 cover: at its own resolution (small icons enlarged a whole number of times, so pixel art stays
     * sharp), centred a little above the middle, on the icon's own background colour where it has one.
     */
    fun cover(icon: Bitmap): Bitmap {
        val scale = maxOf(1, 192 / icon.width)
        val iw = icon.width * scale
        val w = iw * 3 / 2
        val h = w * 3 / 2
        val out = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
        val c = Canvas(out)
        val corner = icon.getPixel(0, 0)
        c.drawColor(if (Color.alpha(corner) == 255) corner else Color.rgb(24, 26, 34))
        val left = (w - iw) / 2
        val top = (h - iw) * 2 / 5
        c.drawBitmap(icon, Rect(0, 0, icon.width, icon.height), Rect(left, top, left + iw, top + iw), Paint().apply { isFilterBitmap = false })
        return out
    }
}
