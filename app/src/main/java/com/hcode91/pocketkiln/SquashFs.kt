package com.hcode91.pocketkiln

import java.io.File
import java.io.IOException
import java.nio.ByteBuffer
import java.nio.channels.FileChannel
import java.nio.ByteOrder
import java.util.zip.Inflater

/**
 * Reads one file out of a SquashFS 4 image (gzip-compressed, as Linux AppImages are), e.g. an Electron game's
 * resources/app.asar out of its .AppImage. [base] is where the image starts in the file (after an AppImage's runtime).
 */
class SquashFs(private val ch: FileChannel, private val base: Long) {
    private val blockSize: Int
    private val rootRef: Long
    private val inodeTable: Long
    private val dirTable: Long
    private val fragTable: Long

    init {
        val sb = read(0, 96)
        if (sb.int != 0x73717368) throw IOException("not a SquashFS image")
        sb.position(12); blockSize = sb.int
        sb.position(20); val comp = sb.short.toInt()
        if (comp != 1) throw IOException("SquashFS compression $comp isn't supported (only gzip)")
        sb.position(28); if (sb.short.toInt() != 4) throw IOException("not SquashFS 4")
        sb.position(32); rootRef = sb.long
        sb.position(64); inodeTable = sb.long; dirTable = sb.long; fragTable = sb.long
    }

    private fun readFully(at: Long, b: ByteArray) {
        val bb = ByteBuffer.wrap(b)
        var pos = at
        while (bb.hasRemaining()) {
            val r = ch.read(bb, pos)
            if (r < 0) throw IOException("the image is cut short")
            pos += r
        }
    }

    private fun read(off: Long, n: Int): ByteBuffer {
        val b = ByteArray(n)
        readFully(base + off, b)
        return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN)
    }

    private fun inflate(data: ByteArray, expect: Int): ByteArray {
        val inf = Inflater()
        inf.setInput(data)
        val out = ByteArray(expect)
        var n = 0
        while (!inf.finished() && n < expect) {
            val r = inf.inflate(out, n, expect - n)
            if (r == 0 && (inf.needsInput() || inf.needsDictionary())) break
            n += r
        }
        inf.end()
        return if (n == expect) out else out.copyOf(n)
    }

    /** A metadata block at [off]: its bytes and where the next one starts. */
    private fun metaBlock(off: Long): Pair<ByteArray, Long> {
        val h = read(off, 2).short.toInt() and 0xFFFF
        val n = h and 0x7FFF
        val d = ByteArray(n)
        readFully(base + off + 2, d)
        return (if (h and 0x8000 != 0) d else inflate(d, 8192)) to off + 2 + n
    }

    /** [n] bytes of metadata from [table] + [block], starting [offset] into that (decompressed) block. */
    private fun meta(table: Long, block: Long, offset: Int, n: Int): ByteBuffer {
        val out = ByteArray(n)
        var got = 0
        var (d, next) = metaBlock(table + block)
        var pos = offset
        while (got < n) {
            val take = minOf(n - got, d.size - pos)
            if (take <= 0) {
                val m = metaBlock(next); d = m.first; next = m.second; pos = 0
                continue
            }
            System.arraycopy(d, pos, out, got, take)
            got += take; pos += take
        }
        return ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)
    }

    private fun inode(ref: Long, n: Int) = meta(inodeTable, ref ushr 16, (ref and 0xFFFF).toInt(), n)

    private fun list(ref: Long): Map<String, Long> {
        val i = inode(ref, 40)
        val type = i.getShort(0).toInt()
        val start: Long; val size: Int; val off: Int
        when (type) {
            1 -> { i.position(16); start = i.int.toLong() and 0xFFFFFFFFL; i.int; size = i.short.toInt() and 0xFFFF; off = i.short.toInt() and 0xFFFF }
            8 -> { i.position(16); i.int; size = i.int; start = i.int.toLong() and 0xFFFFFFFFL; i.int; i.short; off = i.short.toInt() and 0xFFFF }
            else -> throw IOException("not a folder")
        }
        val out = HashMap<String, Long>()
        if (size <= 3) return out
        val d = meta(dirTable, start, off, size - 3)
        while (d.remaining() >= 12) {
            val count = d.int + 1
            val blk = d.int.toLong() and 0xFFFFFFFFL
            d.int
            repeat(count) {
                val o = d.short.toInt() and 0xFFFF
                d.short; d.short
                val ns = (d.short.toInt() and 0xFFFF) + 1
                val name = ByteArray(ns).also { d.get(it) }.toString(Charsets.UTF_8)
                out[name] = (blk shl 16) or o.toLong()
            }
        }
        return out
    }

    /** The file at [path] ("resources/app.asar") written to [out]; false if it isn't there. */
    fun extract(path: String, out: File, progress: (Long, Long) -> Unit = { _, _ -> }): Boolean {
        var ref = rootRef
        for (part in path.split('/').filter { it.isNotEmpty() }) ref = list(ref)[part] ?: return false
        val h = inode(ref, 16)
        val type = h.getShort(0).toInt()
        val blocks: Long; val frag: Long; val fragOff: Int; val size: Long; val hdr: Int
        when (type) {
            2 -> { val i = inode(ref, 32); i.position(16); blocks = i.int.toLong() and 0xFFFFFFFFL; frag = i.int.toLong() and 0xFFFFFFFFL; fragOff = i.int; size = i.int.toLong() and 0xFFFFFFFFL; hdr = 32 }
            9 -> { val i = inode(ref, 56); i.position(16); blocks = i.long; size = i.long; i.long; i.int; frag = i.int.toLong() and 0xFFFFFFFFL; fragOff = i.int; hdr = 56 }
            else -> throw IOException("$path isn't a file")
        }
        val hasFrag = frag != 0xFFFFFFFFL
        val nb = if (hasFrag) (size / blockSize).toInt() else ((size + blockSize - 1) / blockSize).toInt()
        val sizes = inode(ref, hdr + 4 * nb).apply { position(hdr) }
        out.parentFile?.mkdirs()
        val tmp = File(out.path + ".part")
        tmp.outputStream().buffered(1 shl 20).use { os ->
            var pos = blocks
            var done = 0L
            for (k in 0 until nb) {
                val s = sizes.int
                val n = s and 0xFFFFFF
                if (n == 0) { os.write(ByteArray(blockSize)); done += blockSize; continue }
                val d = ByteArray(n)
                readFully(base + pos, d)
                pos += n
                val want = minOf(blockSize.toLong(), size - done).toInt()
                os.write(if (s and (1 shl 24) != 0) d else inflate(d, want))
                done += want
                if (k % 32 == 0) progress(done, size)
            }
            if (hasFrag) {
                val ptr = read(fragTable + 8 * (frag / 512), 8).long
                val e = meta(ptr, 0, ((frag % 512) * 16).toInt(), 16)
                val fs = e.long; val fz = e.int
                val d = ByteArray(fz and 0xFFFFFF)
                readFully(base + fs, d)
                val blk = if (fz and (1 shl 24) != 0) d else inflate(d, blockSize)
                os.write(blk, fragOff, (size % blockSize).toInt())
            }
        }
        if (tmp.length() != size) { tmp.delete(); throw IOException("$path came out ${tmp.length()} bytes, not $size") }
        out.delete()
        if (!tmp.renameTo(out)) throw IOException("can't write ${out.path}")
        progress(size, size)
        return true
    }

    companion object {
        /** Where the SquashFS image starts in a Linux AppImage: right after its runtime (an ELF), by its section headers. */
        fun appImageOffset(ch: FileChannel): Long {
            val h = ByteArray(64)
            ch.read(ByteBuffer.wrap(h), 0)
            val b = ByteBuffer.wrap(h).order(ByteOrder.LITTLE_ENDIAN)
            if (b.getInt(0) != 0x464C457F) throw IOException("not an AppImage")
            return if (h[4].toInt() == 2) b.getLong(0x28) + (b.getShort(0x3A).toLong() and 0xFFFF) * (b.getShort(0x3C).toLong() and 0xFFFF)
            else (b.getInt(0x20).toLong() and 0xFFFFFFFFL) + (b.getShort(0x2E).toLong() and 0xFFFF) * (b.getShort(0x30).toLong() and 0xFFFF)
        }
    }
}
