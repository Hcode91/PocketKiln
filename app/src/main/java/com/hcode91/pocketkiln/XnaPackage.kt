package com.hcode91.pocketkiln

import android.content.Context
import java.io.File
import java.io.InputStream
import java.io.RandomAccessFile
import java.util.zip.ZipFile

/**
 * Xbox Live Indie Games: C# programs made with Microsoft's XNA, in Xbox 360 packages (one file with a long name and no
 * extension, starting "LIVE", "PIRS" or "CON "). This unpacks one: the game's program and its Content folder.
 */
object XnaPackage {
    class Unpacked(
        /** The game's name, as the package has it. */
        val title: String,
        /** Its program (a .NET .exe), from [unpack]'s folder. */
        val exe: String,
        /** The package's licence is only for the trial: the game is told so, as on the console. */
        val trial: Boolean)

    class Bad(message: String) : Exception(message)

    private fun isPackage(b: ByteArray) = String(b, 0, 4, Charsets.ISO_8859_1).let { it == "LIVE" || it == "PIRS" || it == "CON " }

    /** The package in [picked]: the file itself, or the one inside a .zip, which goes to [tmp]. */
    fun find(picked: File, tmp: File): File {
        val head = ByteArray(4).also { b -> picked.inputStream().use { readFully(it, b) } }
        if (isPackage(head)) return picked
        if (head[0] != 'P'.code.toByte() || head[1] != 'K'.code.toByte()) throw Bad("That isn't an Xbox 360 package or a .zip with one in it.")
        ZipFile(picked).use { z ->
            for (e in z.entries()) {
                if (e.isDirectory || e.size in 0 until 0xB000) continue
                z.getInputStream(e).use { s ->
                    val h = ByteArray(4)
                    if (readFully(s, h) && isPackage(h)) {
                        tmp.outputStream().use { o -> o.write(h); s.copyTo(o) }
                        return tmp
                    }
                }
            }
        }
        throw Bad("There's no Xbox 360 package in that .zip. The game is one file with a long name and no extension.")
    }

    private fun readFully(s: InputStream, b: ByteArray): Boolean {
        var n = 0
        while (n < b.size) { val k = s.read(b, n, b.size - n); if (k < 0) return false; n += k }
        return true
    }

    private class Entry(val name: String, val folder: Boolean, val inARow: Boolean, val block: Int, val parent: Int, val size: Int)

    /** Unpacks [pkg] into the empty folder [to]. */
    fun unpack(pkg: File, to: File): Unpacked = RandomAccessFile(pkg, "r").use { f ->
        val head = ByteArray(0x971A).also { if (f.length() < 0xB000) throw Bad("That Xbox 360 package is cut short."); f.readFully(it) }
        if (!isPackage(head)) throw Bad("That isn't an Xbox 360 package.")
        fun be(at: Int, n: Int): Int { var v = 0; for (i in 0 until n) v = v shl 8 or (head[at + i].toInt() and 255); return v }
        fun le(b: ByteArray, at: Int, n: Int): Int { var v = 0; for (i in n - 1 downTo 0) v = v shl 8 or (b[at + i].toInt() and 255); return v }
        if (be(0x3A9, 4) != 0) throw Bad("That Xbox 360 package is of a kind indie games don't come in.")
        val title = String(head, 0x411, 0x80, Charsets.UTF_16BE).substringBefore('\u0000').trim()
        // sixteen licences: who may play, and whether the whole game
        val trial = (0 until 16).none { k -> be(0x22C + 16 * k + 8, 4) and 1 != 0 }
        val headerSize = be(0x340, 4)
        val base = (headerSize.toLong() + 0xFFF) and 0xFFF.toLong().inv()
        // blocks of 4 KB, with tables of which follows which between them (two copies of each in most packages)
        val shift = if (head[0x37B].toInt() and 1 != 0) 0 else 1
        fun blockAt(b: Int): Long {
            var r = (((b + 0xAA) / 0xAA) shl shift).toLong() + b
            if (b >= 0xAA) r += ((b + 0x70E4) / 0x70E4) shl shift
            if (b >= 0x70E4) r += 1 shl shift
            return base + r * 0x1000
        }
        val e = ByteArray(0x18)
        fun next(b: Int): Int {
            f.seek(blockAt(b - b % 0xAA) - (0x1000L shl shift) + (b % 0xAA) * 0x18L)
            f.readFully(e)
            return (e[0x15].toInt() and 255 shl 16) or (e[0x16].toInt() and 255 shl 8) or (e[0x17].toInt() and 255)
        }
        val buf = ByteArray(0x1000)
        fun read(first: Int, size: Int, inARow: Boolean, out: (ByteArray, Int) -> Unit) {
            var b = first; var left = size
            while (left > 0) {
                if (b == 0xFFFFFF || b < 0) throw Bad("That Xbox 360 package is damaged.")
                val n = minOf(left, 0x1000)
                try { f.seek(blockAt(b)); f.readFully(buf, 0, n) } catch (x: java.io.EOFException) { throw Bad("That Xbox 360 package is cut short.") }
                out(buf, n)
                left -= n
                if (left > 0) b = if (inARow) b + 1 else next(b)
            }
        }
        val table = java.io.ByteArrayOutputStream()
        read(le(head, 0x37E, 3), le(head, 0x37C, 2) * 0x1000, false) { b, n -> table.write(b, 0, n) }
        val t = table.toByteArray()
        val all = ArrayList<Entry?>()
        for (at in 0 until t.size - 0x3F step 0x40) {
            val flags = t[at + 0x28].toInt() and 255
            val n = flags and 0x3F
            fun beT(o: Int, k: Int): Int { var v = 0; for (i in 0 until k) v = v shl 8 or (t[at + o + i].toInt() and 255); return v }
            all += if (n == 0) null else Entry(String(t, at, minOf(n, 0x28), Charsets.UTF_8), flags and 0x80 != 0, flags and 0x40 != 0,
                le(t, at + 0x2F, 3), beT(0x32, 2).toShort().toInt(), beT(0x34, 4))
        }
        fun path(k: Int, depth: Int = 0): String {
            val x = all.getOrNull(k)
            if (x == null || depth > 16 || x.name.isEmpty() || x.name == "." || x.name == ".." || x.name.any { it == '/' || it == '\\' || it < ' ' })
                throw Bad("That Xbox 360 package is damaged.")
            return if (x.parent >= 0) path(x.parent, depth + 1) + "/" + x.name else x.name
        }
        var exe: String? = null
        for ((k, x) in all.withIndex()) {
            if (x == null) continue
            val p = path(k)
            val dest = File(to, p)
            if (x.folder) { dest.mkdirs(); continue }
            if (x.size < 0) throw Bad("That Xbox 360 package is damaged.")
            dest.parentFile?.mkdirs()
            dest.outputStream().buffered().use { o -> read(x.block, x.size, x.inARow) { b, n -> o.write(b, 0, n) } }
            if (exe == null && p.endsWith(".exe", true)) exe = p
        }
        Unpacked(title, exe ?: throw Bad("${title.ifEmpty { "That package" }} isn't an XNA indie game: there's no program (.exe) in it."), trial)
    }

    // ---------------------------------------------------------------- the .NET libraries

    /**
     * The .NET libraries and PocketKiln's XNA, copied out of the app the first time (and after an update): the runtime
     * reads them as files. Null if this copy of the app was built without them.
     */
    fun libraries(ctx: Context): File? {
        val names = (ctx.assets.list("dotnet") ?: emptyArray()).filter { it.endsWith(".dll") }
        if ("Microsoft.Xna.Framework.dll" !in names) return null
        val dir = File(ctx.filesDir, "dotnet")
        val stamp = File(dir, "stamp")
        val now = ctx.packageManager.getPackageInfo(ctx.packageName, 0).lastUpdateTime.toString()
        if (runCatching { stamp.readText() }.getOrNull() == now) return dir
        dir.mkdirs()
        stamp.delete()
        dir.listFiles()?.filter { it.name.endsWith(".dll") && it.name !in names }?.forEach { it.delete() }
        for (n in names) ctx.assets.open("dotnet/$n").use { i -> File(dir, n).outputStream().use { i.copyTo(it) } }
        stamp.writeText(now)
        return dir
    }
}
