package com.hcode91.pocketkiln

import org.json.JSONObject
import java.io.File
import java.io.InputStream
import java.io.OutputStream
import java.nio.file.Files
import java.nio.file.attribute.PosixFilePermission
import java.util.zip.Deflater
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

/**
 * Everything PocketKiln keeps on a phone in one .zip, to move to another phone without building the games again: the
 * built games, their saves, mods, controls, covers and settings. (AppBackup is the Android side of it.)
 *
 * The .zip starts with a description and a list of every file (size, time, whether it's read-only), so a backup that
 * was cut short or damaged is noticed. An import is unpacked and checked in full beside what's there, then put in
 * place by renaming when PocketKiln next starts, before anything has opened its files. What was there before is moved
 * aside, not deleted, so an import can be undone. If the phone stops half way, the next start carries on.
 */
object FullBackup {
    const val INFO = "pocketkiln-backup.json"
    private const val LIST = "pocketkiln-files.txt"
    const val FORMAT = 1
    const val FILES = "files"
    const val PREFS = "prefs"

    class Failed(message: String) : Exception(message)

    /** Where PocketKiln's files and settings (shared_prefs) are. */
    class Dirs(val files: File, val prefs: File)

    private class Item(val path: String, val size: Long, val time: Long, val readOnly: Boolean, val dir: Boolean)

    // ---------------------------------------------------------------- what goes in

    /** Things in the files folder that belong to this phone or this run: never in a backup, and left alone by an import. */
    private fun stays(top: String) = top == "logs" || top == "logs-server" || top.startsWith("running_") ||
        top == "server_running.txt" || top == "profileInstalled"

    /** Whether [rel] (in the files folder) goes in a backup. [parts]: with the compiled parts kept for later builds. */
    fun included(rel: String, parts: Boolean): Boolean {
        val p = rel.split('/')
        return when {
            stays(p[0]) -> false
            p[0] == "build" -> parts
            p[0] == "games" && p.size > 1 && p[1].startsWith(".") -> false                  // half-finished additions
            p[0] == "games" && p.size > 3 && p[2] == "save" && p[3] == "shadercache" -> false // this GPU driver's own programs
            p[0] == "vulkan_drivers" && p.size > 1 && p[1] == ".adding" -> false
            p[0] == "relic" && p.size > 1 && p[1] == "logs" -> false
            else -> true
        }
    }

    /** Whether a settings file moves. The Steam sign-in is locked to the phone it was made on, so it stays there. */
    fun prefsIncluded(name: String) = name.endsWith(".xml") && name != "steam.xml" &&
        name != "relic_global_launch_log.xml" && !name.startsWith("WebView")

    private fun readOnly(f: File) = runCatching {
        PosixFilePermission.OWNER_WRITE !in Files.getPosixFilePermissions(f.toPath())
    }.getOrDefault(false)

    private fun items(d: Dirs, parts: Boolean): List<Item> {
        val out = ArrayList<Item>()
        fun walk(dir: File, rel: String) {
            val list = dir.listFiles() ?: throw Failed("Couldn't read $rel.")
            if (rel.isNotEmpty()) out.add(Item("$FILES/$rel", 0, dir.lastModified(), false, true))
            for (f in list.sortedBy { it.name }) {
                val r = if (rel.isEmpty()) f.name else "$rel/${f.name}"
                if (!included(r, parts)) continue
                if (f.isDirectory) walk(f, r)
                else if (f.isFile) out.add(Item("$FILES/$r", f.length(), f.lastModified(), readOnly(f), false))
            }
        }
        if (d.files.isDirectory) walk(d.files, "")
        d.prefs.listFiles()?.filter { it.isFile && prefsIncluded(it.name) }?.sortedBy { it.name }
            ?.forEach { out.add(Item("$PREFS/${it.name}", it.length(), it.lastModified(), false, false)) }
        return out
    }

    /** How many bytes a backup would hold, before compressing. */
    fun size(d: Dirs, parts: Boolean): Long = items(d, parts).sumOf { it.size }

    // ---------------------------------------------------------------- the .zip

    private fun escape(s: String) = s.replace("\\", "\\\\").replace("\n", "\\n").replace("\r", "\\r")
    private fun unescape(s: String): String {
        if ('\\' !in s) return s
        val b = StringBuilder()
        var i = 0
        while (i < s.length) {
            val c = s[i++]
            if (c != '\\' || i == s.length) { b.append(c); continue }
            b.append(when (val n = s[i++]) { 'n' -> '\n'; 'r' -> '\r'; else -> n })
        }
        return b.toString()
    }

    private fun copy(from: InputStream, to: OutputStream?, moved: (Int) -> Unit): Long {
        val buf = ByteArray(256 * 1024)
        var n = 0L
        while (true) {
            val r = from.read(buf)
            if (r < 0) return n
            to?.write(buf, 0, r)
            n += r
            moved(r)
        }
    }

    /**
     * Writes a backup of [d]. [about] is kept in its description (version, phone and so on). [progress] gets the part
     * done, 0 to 1, and may throw to stop.
     */
    fun write(d: Dirs, out: OutputStream, about: JSONObject, parts: Boolean, progress: (Double) -> Unit = {}): Int {
        val items = items(d, parts)
        val total = items.sumOf { it.size }
        val info = JSONObject(about.toString()).put("format", FORMAT).put("parts", parts)
            .put("files", items.count { !it.dir }).put("bytes", total)
        // closed only when it's whole: closing writes the end of the .zip
        val z = ZipOutputStream(out.buffered(256 * 1024))
        z.setLevel(Deflater.BEST_SPEED)   // gigabytes on a phone
        z.putNextEntry(ZipEntry(INFO)); z.write(info.toString(1).toByteArray()); z.closeEntry()
        z.putNextEntry(ZipEntry(LIST))
        for (i in items) z.write("${if (i.dir) "d" else if (i.readOnly) "r" else "f"}\t${i.size}\t${i.time}\t${escape(i.path)}\n".toByteArray())
        z.closeEntry()
        var done = 0L
        for (i in items) {
            if (i.dir) continue
            val f = if (i.path.startsWith("$PREFS/")) File(d.prefs, i.path.removePrefix("$PREFS/")) else File(d.files, i.path.removePrefix("$FILES/"))
            z.putNextEntry(ZipEntry(i.path))
            val n = f.inputStream().use { inp -> copy(inp, z) { done += it; progress(if (total > 0) done.toDouble() / total else 1.0) } }
            z.closeEntry()
            if (n != i.size) throw Failed("${f.name} changed while it was being backed up. Try again with no game running.")
        }
        z.finish()
        z.flush()
        return items.count { !it.dir }
    }

    /** Reads a whole backup, checking every file, and unpacks it into [into] if that's given. Returns its description. */
    fun read(input: InputStream, into: File?, space: () -> Long = { Long.MAX_VALUE }, progress: (Double) -> Unit = {}): JSONObject {
        val notOurs = "That isn't a full PocketKiln backup."
        val z = ZipInputStream(input.buffered(256 * 1024))
        try {
            val first = try { z.nextEntry } catch (e: java.util.zip.ZipException) { null }
            if (first?.name == "pocketkiln-save.txt") throw Failed("That's one game's saves. Import it from the game's page instead.")
            if (first?.name != INFO) throw Failed(notOurs)
            val info = runCatching { JSONObject(z.readBytes().decodeToString()) }.getOrNull() ?: throw Failed(notOurs)
            if (info.optInt("format") > FORMAT) throw Failed("That backup was made by a newer PocketKiln. Update PocketKiln on this phone first.")
            if (z.nextEntry?.name != LIST) throw Failed(notOurs)
            val want = LinkedHashMap<String, Item>()
            for (line in z.readBytes().decodeToString().split('\n')) {
                if (line.isEmpty()) continue
                val p = line.split('\t', limit = 4)
                val size = p.getOrNull(1)?.toLongOrNull()
                val time = p.getOrNull(2)?.toLongOrNull()
                if (p.size != 4 || size == null || time == null || size < 0) throw Failed("That backup is damaged.")
                val path = unescape(p[3])
                if (!allowed(path)) throw Failed("That backup has a file that doesn't belong in it ($path).")
                want[path] = Item(path, size, time, p[0] == "r", p[0] == "d")
            }
            val total = want.values.sumOf { it.size }
            // each file takes whole 4 KB blocks, and some room has to be left for the phone
            val need = total + want.size * 4096L + 200L * 1024 * 1024
            if (into != null && space() < need)
                throw Failed("There isn't enough free space: this needs ${sizeText(need)}, and the phone has ${sizeText(space())} free.")
            var done = 0L
            val got = HashSet<String>()
            while (true) {
                val e = z.nextEntry ?: break
                val item = want[e.name]?.takeIf { !it.dir } ?: throw Failed("That backup is damaged (${e.name}).")
                if (!got.add(e.name)) throw Failed("That backup is damaged (${e.name}).")
                val moved = { n: Int -> done += n; progress(if (total > 0) minOf(1.0, done.toDouble() / total) else 1.0) }
                val f = into?.let { File(it, item.path) }
                f?.parentFile?.mkdirs()
                val n = if (f != null) f.outputStream().use { copy(z, it, moved) } else copy(z, null, moved)   // (checks the CRC too)
                if (n != item.size) throw Failed("That backup is damaged (${e.name}).")
                if (f != null) {
                    f.setLastModified(item.time)   // builds are told apart by their files' times
                    if (item.readOnly) f.setReadOnly()   // Android only loads a converted Java game that's read-only
                }
            }
            if (want.values.any { !it.dir && it.path !in got }) throw Failed("That backup is incomplete: it was probably cut short while copying.")
            if (into != null) {
                // the folders' times last (deepest first): drivers are listed in the order they were added
                val dirs = want.values.filter { it.dir }
                dirs.forEach { File(into, it.path).mkdirs() }
                dirs.asReversed().forEach { File(into, it.path).setLastModified(it.time) }
            }
            return info
        } catch (e: java.util.zip.ZipException) {
            throw Failed("That backup is damaged.")
        } catch (e: java.io.EOFException) {
            throw Failed("That backup is incomplete: it was probably cut short while copying.")
        }
    }

    /** Only PocketKiln's own places, whatever the .zip says. */
    private fun allowed(path: String): Boolean {
        val p = path.split('/')
        if (p.size < 2 || p.any { it.isEmpty() || it == "." || it == ".." } || '\u0000' in path) return false
        return when (p[0]) {
            FILES -> included(path.removePrefix("$FILES/"), true)
            PREFS -> p.size == 2 && prefsIncluded(p[1])
            else -> false
        }
    }

    fun sizeText(bytes: Long): String {
        val mb = bytes / (1024.0 * 1024)
        return if (mb >= 1024) String.format(java.util.Locale.UK, "%.1f GB", mb / 1024) else "${maxOf(1, Math.ceil(mb).toLong())} MB"
    }

    // ---------------------------------------------------------------- putting an import in place

    private const val READY = "ready"
    private const val OUT = "moving-out"
    private const val IN = "moving-in"
    private const val UNDO = "undo"

    fun isReady(staged: File) = File(staged, READY).isFile

    /** Marks what's unpacked in [staged] as whole, to be put in place at the next start. */
    fun markReady(staged: File, undo: Boolean = false) {
        if (undo) File(staged, UNDO).writeText("")
        File(staged, READY).writeText("")
    }

    private fun move(from: File, to: File) {
        to.parentFile?.mkdirs()
        if (!from.renameTo(to)) throw Failed("Couldn't move ${from.name}.")
    }

    /** What an import replaces: everything a backup could hold, and what's left over from half-finished work. */
    private fun current(d: Dirs): List<Pair<File, String>> =
        (d.files.listFiles()?.filter { !stays(it.name) }?.map { it to "$FILES/${it.name}" } ?: emptyList()) +
            (d.prefs.listFiles()?.filter { prefsIncluded(it.name) }?.map { it to "$PREFS/${it.name}" } ?: emptyList())

    private fun inside(root: File): List<Pair<File, String>> = listOf(FILES, PREFS).flatMap { s ->
        File(root, s).listFiles()?.map { it to "$s/${it.name}" } ?: emptyList()
    }

    private fun place(d: Dirs, path: String) =
        if (path.startsWith("$PREFS/")) File(d.prefs, path.removePrefix("$PREFS/")) else File(d.files, path.removePrefix("$FILES/"))

    /**
     * Puts a checked import in place: what's there now goes to [before], then [staged] takes its place. Only renames, so
     * it takes a moment however big the games are. Safe to run again if the phone stopped part way. If something can't
     * be moved, everything goes back as it was and this throws. False if there was nothing to do. [step] is for the tests.
     */
    fun apply(staged: File, before: File, d: Dirs, step: () -> Unit = {}, discard: (File) -> Unit): Boolean {
        if (!isReady(staged)) return false
        val out = File(staged, OUT)
        val inn = File(staged, IN)
        try {
            if (!inn.exists()) {
                if (!out.exists()) {
                    if (before.exists()) discard(before)
                    if (!before.mkdirs() && !before.isDirectory) throw Failed("Couldn't keep what's here now.")
                    out.writeText("")
                }
                // a settings write that was cut off leaves the good copy under this name
                d.prefs.listFiles()?.filter { it.name.endsWith(".xml.bak") && prefsIncluded(it.name.removeSuffix(".bak")) }
                    ?.forEach { move(it, File(d.prefs, it.name.removeSuffix(".bak"))) }
                for ((f, path) in current(d)) { step(); move(f, File(before, path)) }
                step()
                inn.writeText("")
            }
            for ((f, path) in inside(staged)) { step(); move(f, place(d, path)) }
            step()
        } catch (e: Exception) {
            if (inn.exists()) for ((f, path) in current(d)) runCatching { move(f, File(staged, path)) }
            for ((f, path) in inside(before)) runCatching { move(f, place(d, path)) }
            val undo = File(staged, UNDO).exists()
            listOf(READY, OUT, IN, UNDO).forEach { File(staged, it).delete() }
            if (inside(before).isEmpty()) before.deleteRecursively()
            if (!undo || !staged.renameTo(before)) discard(staged)
            throw e
        }
        File(staged, READY).delete()
        discard(staged)
        return true
    }
}
