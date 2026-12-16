// PocketKiln - downloadable content for PS Vita games: each item (a folder such as 00DLC00200000000, with its
// sce_sys/param.sfo) goes in the game's save folder's addcont, which the Vita player shows the game as addcont0:
// (vita/runtime/io.c) and reports as installed when the game asks (sceAppUtilDrmOpen in vita/runtime/misc.c).
// The items have to be decrypted already, as the game's own files are.
// SPDX-License-Identifier: MIT
package com.hcode91.pocketkiln

import android.content.Context
import android.net.Uri
import java.io.File
import java.util.zip.ZipInputStream

object VitaDlc {
    data class Item(val dir: String, val title: String, val titleId: String)

    fun folder(saveDir: File) = File(saveDir, "addcont")

    /** The items installed for a game. */
    fun list(saveDir: File): List<Item> =
        folder(saveDir).listFiles()?.filter { it.isDirectory }?.sortedBy { it.name }?.map { d ->
            val sfo = sfo(File(d, "sce_sys/param.sfo"))
            Item(d.name, sfo["TITLE"] ?: d.name, sfo["TITLE_ID"] ?: "")
        } ?: emptyList()

    fun remove(saveDir: File, dir: String) { File(folder(saveDir), dir).deleteRecursively() }

    /** A DLC item's folder name: 16 letters, digits or underscores (00DLC00200000000). */
    private val ITEM = Regex("^[0-9A-Za-z_]{16}$")

    /**
     * Installs the items in a .zip: every folder in it named like an item, with what's under it. Items without a
     * param.sfo saying they're add-on content are left out. Returns the items installed, and the folders left out.
     */
    fun installZip(ctx: Context, uri: Uri, saveDir: File): Pair<List<Item>, List<String>> =
        (ctx.contentResolver.openInputStream(uri) ?: throw IllegalStateException("couldn't open the file")).use { installZip(it, saveDir) }

    fun installZip(input: java.io.InputStream, saveDir: File): Pair<List<Item>, List<String>> {
        val root = folder(saveDir).apply { mkdirs() }
        val tmp = File(saveDir, "addcont.tmp").apply { deleteRecursively(); mkdirs() }
        val found = linkedSetOf<String>()
        try {
            run {
                ZipInputStream(input.buffered()).let { zip ->
                    while (true) {
                        val e = zip.nextEntry ?: break
                        val parts = e.name.replace('\\', '/').split('/').filter { it.isNotEmpty() }
                        if (parts.any { it == ".." }) continue
                        val at = parts.indexOfFirst { ITEM.matches(it) }
                        if (at < 0) continue
                        val item = parts[at]
                        found += item
                        val rest = parts.drop(at + 1)
                        val out = File(File(tmp, item), rest.joinToString("/"))
                        if (!out.canonicalPath.startsWith(tmp.canonicalPath + File.separator)) continue
                        if (e.isDirectory) { out.mkdirs(); continue }
                        out.parentFile?.mkdirs()
                        out.outputStream().use { zip.copyTo(it) }
                    }
                }
            }
            val installed = mutableListOf<Item>()
            val skipped = mutableListOf<String>()
            for (item in found) {
                val src = File(tmp, item)
                val sfo = sfo(File(src, "sce_sys/param.sfo"))
                if (sfo["CATEGORY"] != "ac") { skipped += item; continue }
                val dst = File(root, item)
                dst.deleteRecursively()
                if (!src.renameTo(dst)) { src.copyRecursively(dst, overwrite = true) }
                installed += Item(item, sfo["TITLE"] ?: item, sfo["TITLE_ID"] ?: "")
            }
            return installed to skipped
        } finally {
            tmp.deleteRecursively()
        }
    }

    /** The text and number values in a param.sfo. */
    fun sfo(f: File): Map<String, String> {
        val d = runCatching { f.readBytes() }.getOrNull() ?: return emptyMap()
        if (d.size < 20 || d[0] != 0.toByte() || d[1] != 'P'.code.toByte()) return emptyMap()
        fun u16(o: Int) = (d[o].toInt() and 0xff) or ((d[o + 1].toInt() and 0xff) shl 8)
        fun u32(o: Int) = u16(o) or (u16(o + 2) shl 16)
        val keys = u32(8); val data = u32(12); val n = u32(16)
        val out = mutableMapOf<String, String>()
        for (i in 0 until n) {
            val e = 20 + 16 * i
            if (e + 16 > d.size) break
            val ko = keys + u16(e); val fmt = u16(e + 2); val len = u32(e + 4); val off = data + u32(e + 12)
            var ke = ko
            while (ke < d.size && d[ke] != 0.toByte()) ke++
            if (ke >= d.size || off + len > d.size) continue
            val k = String(d, ko, ke - ko, Charsets.UTF_8)
            out[k] = if (fmt == 0x0404) u32(off).toString() else String(d, off, len, Charsets.UTF_8).trimEnd('\u0000')
        }
        return out
    }
}
