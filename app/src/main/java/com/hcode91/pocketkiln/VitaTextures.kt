package com.hcode91.pocketkiln

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import java.io.Closeable
import java.io.File
import java.io.RandomAccessFile
import java.util.zip.CRC32
import java.util.zip.Inflater

/**
 * Texture mods for PS Vita games (first: Dead or Alive Xtreme 3: Venus), on the game page.
 *
 * Extract: each model (a .tmc file: its textures' GXT headers, in TTNH, and where their data sits, in TTNL) and its
 * texture file beside it (the same name, _TMCL.tmcl: the data, after a 0x80-byte header) are read from the game
 * folder or its PSARC archives, and every texture becomes a PNG under <game folder>/kiln_mods/textures/ (mip 0, as
 * the game shows it), with a list (manifest.tsv) of where each came from.
 *
 * Build: each PNG that was changed is made into the texture's own format again (BC1/BC2/BC3 or RGBA, swizzled,
 * every mip level) and put back in its place in a copy of its texture file, which goes in
 * <game folder>/kiln_mods/files/ at the file's path in the game. The Vita player (vita/runtime/io.c) reads a file
 * there in place of the game's, whether that's loose or in an archive. The copy is exactly the original's size:
 * the game reads its files at the sizes in its index (00/package_data.bin), so a changed PNG must keep its size.
 */
object VitaTextures {
    const val MODS = "kiln_mods"

    // ---------------------------------------------------------------- PSARC archives (zlib), read only
    class Psarc(file: File) : Closeable {
        class Entry(val name: String, val size: Long, val block: Int)
        private val raf = RandomAccessFile(file, "r")
        private val blockSize: Int
        private val blocks: IntArray
        private val blockOff: LongArray
        val entries = ArrayList<Entry>()

        init {
            val h = ByteArray(32); raf.seek(0); raf.readFully(h)
            require(String(h, 0, 4, Charsets.ISO_8859_1) == "PSAR") { "not a PSARC archive" }
            val tocLen = be32(h, 12); val esize = be32(h, 16); val n = be32(h, 20); blockSize = be32(h, 24)
            val toc = ByteArray(tocLen); raf.seek(0); raf.readFully(toc)
            val sizes = LongArray(n); val offs = LongArray(n); val firsts = IntArray(n)
            for (i in 0 until n) { val e = 32 + esize * i; firsts[i] = be32(toc, e + 16); sizes[i] = be40(toc, e + 20); offs[i] = be40(toc, e + 25) }
            val bw = if (blockSize <= 0x10000) 2 else if (blockSize <= 0x1000000) 3 else 4
            val start = 32 + esize * n
            val nb = (tocLen - start) / bw
            blocks = IntArray(nb) { i -> var v = 0; for (k in 0 until bw) v = (v shl 8) or (toc[start + bw * i + k].toInt() and 255); v }
            blockOff = LongArray(nb)
            for (i in 0 until n) {   // each file's blocks are back to back from its offset
                var o = offs[i]
                val cnt = ((sizes[i] + blockSize - 1) / blockSize).toInt()
                for (k in 0 until cnt) { val bi = firsts[i] + k; if (bi >= nb) break; blockOff[bi] = o; o += if (blocks[bi] != 0) blocks[bi] else blockSize }
            }
            val names = if (n > 0) String(read(sizes[0], firsts[0]), Charsets.UTF_8).split('\n') else emptyList()
            for (i in 1 until n) entries += Entry(names.getOrNull(i - 1)?.trim()?.trimStart('/') ?: "", sizes[i], firsts[i])
        }
        fun read(e: Entry): ByteArray = read(e.size, e.block)
        private fun read(size: Long, first: Int): ByteArray {
            val out = ByteArray(size.toInt())
            var done = 0; var bi = first
            val inf = Inflater()
            try {
                while (done < size) {
                    val c = if (blocks[bi] != 0) blocks[bi] else blockSize
                    val u = minOf(blockSize.toLong(), size - done).toInt()
                    val buf = ByteArray(c); raf.seek(blockOff[bi]); raf.readFully(buf)
                    var took = false
                    if (c < u || (buf[0] == 0x78.toByte() && c != u)) {
                        inf.reset(); inf.setInput(buf)
                        val got = runCatching { inf.inflate(out, done, u) }.getOrDefault(0)
                        took = got == u
                    }
                    if (!took) System.arraycopy(buf, 0, out, done, minOf(c, u))
                    done += u; bi++
                }
            } finally { inf.end() }
            return out
        }
        override fun close() = raf.close()
    }

    /** the game's files by their path in the game ("01/character/..."): loose, or in its archives (which win, as in the player) */
    class GameFiles(val dir: File) : Closeable {
        private val archives = ArrayList<Psarc>()
        private val archived = HashMap<String, Pair<Psarc, Psarc.Entry>>()
        private val loose = HashMap<String, File>()
        init {
            dir.walkTopDown().onEnter { it.name != MODS }.filter { it.isFile }.forEach { f ->
                val rel = f.relativeTo(dir).invariantSeparatorsPath
                if (f.extension.equals("psarc", true)) runCatching {
                    val a = Psarc(f); archives += a
                    for (e in a.entries) if (e.name.isNotEmpty()) archived[e.name.lowercase()] = a to e
                } else loose[rel.lowercase()] = f
            }
        }
        /** every path (in the game's own case) ending with the extension */
        fun paths(ext: String): List<String> {
            val out = LinkedHashMap<String, String>()
            for ((k, v) in archived) if (k.endsWith(ext)) out[k] = v.second.name
            for ((k, f) in loose) if (k.endsWith(ext) && k !in out) out[k] = f.relativeTo(dir).invariantSeparatorsPath
            return out.values.sorted()
        }
        fun read(path: String): ByteArray? {
            val k = path.lowercase()
            archived[k]?.let { (a, e) -> return a.read(e) }
            return loose[k]?.readBytes()
        }
        override fun close() = archives.forEach { it.close() }
    }

    // ---------------------------------------------------------------- a model's textures
    class Tex(val tmcl: String, val index: Int, val format: Int, val type: Int, val w: Int, val h: Int, val mips: Int, val offset: Int, val size: Int,
              val lump: ByteArray)   // TTNL's texture count and total size, which the texture file's data starts with

    private fun find(d: ByteArray, tag: String, from: Int = 0): Int {
        val t = tag.toByteArray(Charsets.ISO_8859_1)
        outer@ for (i in from..d.size - t.size) { for (k in t.indices) if (d[i + k] != t[k]) continue@outer; return i }
        return -1
    }
    /** the textures a .tmc lists (offset: from the texture file's data, which starts after its header) */
    fun textures(tmcPath: String, tmc: ByteArray): List<Tex> {
        val nh = find(tmc, "TTNH"); val nl = find(tmc, "TTNL")
        if (nh < 0 || nl < 0) return emptyList()
        val count = le32(tmc, nh + 20)
        val tab = nh + le32(tmc, nh + 0x20); val ltab = nl + le32(tmc, nl + 0x20)
        val tmcl = tmcPath.replace(Regex("_TMC\\.tmc$", RegexOption.IGNORE_CASE), "_TMCL.tmcl")
        val out = ArrayList<Tex>()
        for (i in 0 until count) {
            val entry = nh + le32(tmc, tab + 4 * i)
            val g = find(tmc, "GXT\u0000", entry)
            if (g < 0 || g > entry + 0x40) continue
            val info = g + 32
            val size = le32(tmc, info + 4); val type = le32(tmc, info + 16); val format = le32(tmc, info + 20)
            val w = le16(tmc, info + 24); val h = le16(tmc, info + 26); val mips = tmc[info + 28].toInt() and 255
            out += Tex(tmcl, i, format, type, w, h, mips, le32(tmc, ltab + 4 * i), size, tmc.copyOfRange(nl + 0x40, nl + 0x48))
        }
        return out
    }
    /** where a texture file's data starts: at a copy of TTNL's count and total size (0x80, after its header, in
       nearly every file; looked for in the first 4 KB otherwise); -1 if it isn't there */
    private fun dataBase(tmcl: ByteArray, lump: ByteArray): Int {
        fun at(o: Int) = o + 8 <= tmcl.size && (0 until 8).all { tmcl[o + it] == lump[it] }
        if (at(0x80)) return 0x80
        for (o in 0 until minOf(0x1000, tmcl.size - 8) step 4) if (at(o)) return o
        return -1
    }

    // ---------------------------------------------------------------- screens' pictures (.kslt)
    /** a picture in a screen layout's texture list: data at offset (from the file's start) */
    class Pic(val name: String, val index: Int, val format: Int, val type: Int, val w: Int, val h: Int, val mips: Int, val offset: Int, val size: Int)

    /** the pictures of a .kslt ("TLSK1100": count, then a (name length, offset) pair each, then the names; each picture
       a 0x48-byte header (format, width, height; its data's size at 0x1c) and its data). BC3 ones are swizzled, as
       the models' are; 8-bit RGBA ones are in rows, bytes B, G, R, A. The kind is told by the data's size. */
    fun pictures(d: ByteArray): List<Pic> {
        if (d.size < 0x48 || String(d, 0, 8, Charsets.ISO_8859_1) != "TLSK1100") return emptyList()
        val n = le32(d, 8)
        if (n <= 0 || n > 4096 || 0x40 + 8 * n > d.size) return emptyList()
        val names = ArrayList<String>()
        var p = 0x40 + 8 * n
        repeat(n) { val e = (p until d.size).firstOrNull { d[it] == 0.toByte() } ?: d.size; names += String(d, p, e - p, Charsets.ISO_8859_1); p = e + 1 }
        val out = ArrayList<Pic>()
        for (i in 0 until n) {
            val o = le32(d, 0x44 + 8 * i)
            if (o < 0 || o + 0x48 > d.size) continue
            val w = le16(d, o + 4); val h = le16(d, o + 6); val field = le32(d, o + 12); val size = le32(d, o + 0x1c)
            if (w <= 0 || h <= 0 || size <= 0 || o + 0x48 + size > d.size) continue
            var fmt = 0; var type = 0; var mips = 0
            if (size == w * h * 4) { fmt = GxtCodec.U8U8U8U8 or 0x1000; type = 0x60000000; mips = 1 }   // (ARGB: bytes B, G, R, A; in rows)
            else for (f in intArrayOf(GxtCodec.UBC3, GxtCodec.UBC1)) {
                for (m in maxOf(1, minOf(field, 16)) downTo 1) if (GxtCodec.chainSize(f, w, h, m) == size) { fmt = f; mips = m; break }
                if (fmt != 0) break
            }
            if (fmt == 0) continue
            out += Pic(names.getOrElse(i) { "$i" }, i, fmt, type, w, h, mips, o + 0x48, size)
        }
        return out
    }

    // ---------------------------------------------------------------- extracting
    class Result(val done: Int, val skipped: Int, val note: String = "")

    /** does a path match what was typed: any case, and a space the same as an underscore ("character select") */
    private fun matches(path: String, filter: String): Boolean {
        val f = filter.trim().lowercase().replace(' ', '_')
        return f.isEmpty() || path.lowercase().contains(f)
    }

    /** every texture of the models whose path contains filter (all if blank) to PNGs; progress(done, total) */
    fun extract(gameDir: File, filter: String, progress: (Int, Int) -> Unit): Result {
        val outDir = File(gameDir, "$MODS/textures").apply { mkdirs() }
        val manifest = File(outDir, "manifest.tsv")
        val rows = LinkedHashMap<String, String>()   // png -> its line
        if (manifest.exists()) manifest.readLines().filter { it.isNotBlank() }.forEach { rows[it.substringBefore('\t')] = it }
        var done = 0; var skipped = 0
        var note = ""
        GameFiles(gameDir).use { files ->
            val allTmcs = files.paths(".tmc")
            val tmcs = allTmcs.filter { matches(it, filter) }
            tmcs.forEachIndexed { n, path ->
                progress(n, tmcs.size)
                val tmc = files.read(path) ?: return@forEachIndexed
                val texs = textures(path, tmc)
                if (texs.isEmpty()) return@forEachIndexed
                val tmcl = files.read(texs[0].tmcl) ?: run { skipped += texs.size; return@forEachIndexed }
                val base = dataBase(tmcl, texs[0].lump)
                if (base < 0) { skipped += texs.size; return@forEachIndexed }
                for (t in texs) {
                    val at = base + t.offset
                    if (!GxtCodec.supported(t.format, t.type) || t.size != GxtCodec.chainSize(t.format, t.w, t.h, t.mips) || at + t.size > tmcl.size) { skipped++; continue }
                    val px = GxtCodec.decode(tmcl, at, t.format, t.type, t.w, t.h)
                    val bmp = Bitmap.createBitmap(t.w, t.h, Bitmap.Config.ARGB_8888)
                    bmp.setPixels(px, 0, t.w, 0, 0, t.w, t.h)
                    val rel = path.substringBeforeLast('.') + "/${t.index}_${t.w}x${t.h}.png"
                    val png = File(outDir, rel).apply { parentFile?.mkdirs() }
                    png.outputStream().use { bmp.compress(Bitmap.CompressFormat.PNG, 100, it) }
                    bmp.recycle()
                    rows[rel] = listOf(rel, t.tmcl, t.index, Integer.toHexString(t.format), Integer.toHexString(t.type), t.w, t.h, t.mips, t.offset, t.size, crc(png),
                                       base).joinToString("\t")
                    done++
                }
            }
            // the screens' pictures: in English (the player's text patch points the game at the _ENG_ lists), so
            // the Chinese and Korean lists, and a list that has an English one, are left out
            val all = files.paths(".kslt")
            val lower = all.map { it.lowercase() }.toHashSet()
            val ksl = all.filter { k ->
                val l = k.lowercase()
                matches(k, filter) && !l.contains("_chn_") && !l.contains("_kor_") &&
                    !(l.endsWith("_kslt.kslt") && !l.contains("_eng_") && l.replace(Regex("_kslt\\.kslt$"), "_eng_kslt.kslt") in lower)
            }
            ksl.forEachIndexed { n, path ->
                progress(tmcs.size + n, tmcs.size + ksl.size)
                val d = files.read(path) ?: return@forEachIndexed
                for (pic in pictures(d)) {
                    val px = GxtCodec.decode(d, pic.offset, pic.format, pic.type, pic.w, pic.h)
                    val bmp = Bitmap.createBitmap(pic.w, pic.h, Bitmap.Config.ARGB_8888)
                    bmp.setPixels(px, 0, pic.w, 0, 0, pic.w, pic.h)
                    val safe = pic.name.replace(Regex("[^A-Za-z0-9_.-]"), "_")
                    val rel = path.substringBeforeLast('.') + "/${pic.index}_${safe}_${pic.w}x${pic.h}.png"
                    val png = File(outDir, rel).apply { parentFile?.mkdirs() }
                    png.outputStream().use { bmp.compress(Bitmap.CompressFormat.PNG, 100, it) }
                    bmp.recycle()
                    rows[rel] = listOf(rel, path, pic.index, Integer.toHexString(pic.format), Integer.toHexString(pic.type), pic.w, pic.h, pic.mips,
                                       pic.offset, pic.size, crc(png), 0).joinToString("\t")
                    done++
                }
            }
            progress(tmcs.size + ksl.size, tmcs.size + ksl.size)
            if (done == 0) note = "Looked in ${gameDir.path}: ${allTmcs.size} models and ${all.size} screens there" +
                (if (filter.isNotBlank()) ", ${tmcs.size} and ${ksl.size} of them with \"${filter.trim()}\" in their path." else ".")
        }
        manifest.writeText(rows.values.joinToString("\n", postfix = "\n"))
        return Result(done, skipped, note)
    }

    // ---------------------------------------------------------------- building the mod
    /** every changed PNG back into a copy of its texture file in kiln_mods/files; progress(done, total) */
    fun build(gameDir: File, progress: (Int, Int) -> Unit): Result {
        val outDir = File(gameDir, "$MODS/textures")
        val manifest = File(outDir, "manifest.tsv")
        if (!manifest.exists()) return Result(0, 0, "Extract the textures first.")
        class Row(val png: File, val tmcl: String, val format: Int, val type: Int, val w: Int, val h: Int, val mips: Int, val offset: Int, val size: Int, val base: Int)
        val changed = manifest.readLines().filter { it.isNotBlank() }.mapNotNull { line ->
            val c = line.split('\t')
            if (c.size < 12) return@mapNotNull null
            val png = File(outDir, c[0])
            if (!png.exists() || crc(png) == c[10].toLong()) null
            else Row(png, c[1], c[3].toLong(16).toInt(), c[4].toLong(16).toInt(), c[5].toInt(), c[6].toInt(), c[7].toInt(), c[8].toInt(), c[9].toInt(), c[11].toInt())
        }.groupBy { it.tmcl }
        val filesDir = File(gameDir, "$MODS/files")
        // texture files no PNG changes any more: back to the game's own
        filesDir.walkTopDown().filter { it.isFile }.forEach { f -> if (f.relativeTo(filesDir).invariantSeparatorsPath !in changed.keys) f.delete() }
        var done = 0; var skipped = 0
        val problems = ArrayList<String>()
        GameFiles(gameDir).use { files ->
            var n = 0
            for ((tmclPath, rows) in changed) {
                progress(n++, changed.size)
                val data = files.read(tmclPath) ?: run { skipped += rows.size; problems += "$tmclPath isn't in the game"; null } ?: continue
                for (r in rows) {
                    val base = r.base
                    val opts = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888; inPremultiplied = false }
                    val bmp = BitmapFactory.decodeFile(r.png.path, opts)
                    if (bmp == null) { skipped++; problems += "${r.png.name}: not a picture"; continue }
                    if (bmp.width != r.w || bmp.height != r.h) { skipped++; problems += "${r.png.name}: ${bmp.width}x${bmp.height}, must stay ${r.w}x${r.h}"; bmp.recycle(); continue }
                    val px = IntArray(r.w * r.h); bmp.getPixels(px, 0, r.w, 0, 0, r.w, r.h); bmp.recycle()
                    val enc = GxtCodec.encode(px, r.format, r.type, r.w, r.h, r.mips)
                    if (enc.size != r.size || base + r.offset + r.size > data.size) { skipped++; problems += "${r.png.name}: size mismatch"; continue }
                    System.arraycopy(enc, 0, data, base + r.offset, enc.size)
                    done++
                }
                val out = File(filesDir, tmclPath).apply { parentFile?.mkdirs() }
                val tmp = File(out.path + ".tmp")
                tmp.writeBytes(data); tmp.renameTo(out)
            }
            progress(changed.size, changed.size)
        }
        return Result(done, skipped, problems.take(8).joinToString("\n"))
    }

    /** takes the texture mod out (the game's own files are used again) */
    fun remove(gameDir: File) = File(gameDir, "$MODS/files").deleteRecursively()
    fun active(gameDir: File) = File(gameDir, "$MODS/files").walkTopDown().any { it.isFile }

    // ---------------------------------------------------------------- bits
    private fun crc(f: File) = CRC32().apply { update(f.readBytes()) }.value
    private fun le16(d: ByteArray, o: Int) = (d[o].toInt() and 255) or ((d[o + 1].toInt() and 255) shl 8)
    private fun le32(d: ByteArray, o: Int) = le16(d, o) or (le16(d, o + 2) shl 16)
    private fun be32(d: ByteArray, o: Int) = ((d[o].toInt() and 255) shl 24) or ((d[o + 1].toInt() and 255) shl 16) or ((d[o + 2].toInt() and 255) shl 8) or (d[o + 3].toInt() and 255)
    private fun be40(d: ByteArray, o: Int) = ((d[o].toLong() and 255) shl 32) or (be32(d, o + 1).toLong() and 0xffffffffL)
}
