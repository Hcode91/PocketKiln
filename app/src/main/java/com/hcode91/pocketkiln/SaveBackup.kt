package com.hcode91.pocketkiln

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

/**
 * A PC game's saves backed up to a .zip and brought back, for players who don't sign in to Steam (or want a copy).
 *
 * A backup holds the game's save folder as it is on the phone (saves, settings, achievements and stats), without
 * what PocketKiln makes by itself (the shader cache), and a pocketkiln-save.txt naming the game. Importing one first
 * keeps what was there as "save-before-import-<date>.zip" in the game's own files, then puts the backup in its place.
 *
 * Save files copied from a PC go into the game's PC save folder on the phone, where the config gives one
 * ("pc_saves": the folder in the save folder, and where the PC keeps them, to show the player).
 */
object SaveBackup {
    private const val MARKER = "pocketkiln-save.txt"
    /** Made by PocketKiln, not the game: left out of backups and kept on import. */
    private val OWN = setOf("shadercache", "kiln_game_files.txt", "kiln_unpacked")

    private fun stamp() = SimpleDateFormat("yyyy-MM-dd HHmm", Locale.UK).format(Date())

    /** A file name for [cfg]'s backup. */
    fun fileName(cfg: GameConfig) = "${cfg.title.replace(Regex("[^A-Za-z0-9 ._-]"), "").trim().ifEmpty { cfg.id }} saves ${stamp()}.zip"

    private fun files(save: File): List<File> =
        save.walkTopDown().onEnter { it == save || it.relativeTo(save).invariantSeparatorsPath.substringBefore('/') !in OWN }
            .filter { it.isFile && it.relativeTo(save).invariantSeparatorsPath !in OWN && !it.name.endsWith(".tmp") }.toList()

    /** Whether there's anything in [save] to back up. */
    fun hasSaves(save: File) = save.isDirectory && files(save).isNotEmpty()

    private fun zipTo(ctx: Context, cfg: GameConfig, save: File, out: java.io.OutputStream): Int {
        val list = files(save)
        ZipOutputStream(out.buffered()).use { z ->
            val version = runCatching { ctx.packageManager.getPackageInfo(ctx.packageName, 0).versionName }.getOrNull() ?: ""
            z.putNextEntry(ZipEntry(MARKER))
            z.write("game\t${cfg.id}\ntitle\t${cfg.title}\nmade\t${stamp()}\npocketkiln\t$version\n".toByteArray())
            z.closeEntry()
            for (f in list) {
                z.putNextEntry(ZipEntry(f.relativeTo(save).invariantSeparatorsPath).apply { time = f.lastModified() })
                f.inputStream().use { it.copyTo(z) }
                z.closeEntry()
            }
        }
        return list.size
    }

    /** [cfg]'s saves from [save] into the .zip at [uri]. Returns how many files went in. */
    fun backup(ctx: Context, cfg: GameConfig, save: File, uri: Uri): Int =
        (ctx.contentResolver.openOutputStream(uri) ?: throw Failed("Couldn't write there.")).use { zipTo(ctx, cfg, save, it) }

    class Failed(msg: String) : Exception(msg)

    /** The game id a backup at [uri] was made for, or null when it isn't a PocketKiln save backup. */
    fun backupGame(ctx: Context, uri: Uri): String? {
        ctx.contentResolver.openInputStream(uri)?.use { ins ->
            ZipInputStream(ins.buffered()).use { z ->
                while (true) {
                    val e = z.nextEntry ?: break
                    if (e.name == MARKER) return z.readBytes().toString(Charsets.UTF_8).lines()
                        .firstOrNull { it.startsWith("game\t") }?.substringAfter('\t')?.trim()
                }
            }
        }
        return null
    }

    /** Keeps what's in [save] now as save-before-import-<date>.zip beside it (if there's anything). */
    private fun keepCurrent(ctx: Context, cfg: GameConfig, save: File): File? {
        if (!hasSaves(save)) return null
        val f = File(save.parentFile, "save-before-import-${stamp().replace(' ', '-')}.zip")
        f.outputStream().use { zipTo(ctx, cfg, save, it) }
        return f
    }

    /** The backup at [uri] in place of [save]'s saves. Returns how many files came in. */
    fun import(ctx: Context, cfg: GameConfig, save: File, uri: Uri): Int {
        if (backupGame(ctx, uri) != cfg.id) throw Failed("That isn't a save backup of ${cfg.title}.")
        keepCurrent(ctx, cfg, save)
        save.mkdirs()
        // unpacked next to the save folder first, so a broken zip leaves the saves as they were
        val tmp = File(save.parentFile, "save-import.tmp").apply { deleteRecursively(); mkdirs() }
        var n = 0
        try {
            (ctx.contentResolver.openInputStream(uri) ?: throw Failed("Couldn't open it.")).use { ins ->
                ZipInputStream(ins.buffered()).use { z ->
                    while (true) {
                        val e = z.nextEntry ?: break
                        if (e.isDirectory || e.name == MARKER) continue
                        val rel = e.name.replace('\\', '/').trimStart('/')
                        if (rel.split('/').any { it == ".." } || rel.substringBefore('/') in OWN) continue
                        val out = File(tmp, rel)
                        out.parentFile?.mkdirs()
                        out.outputStream().use { z.copyTo(it) }
                        if (e.time > 0) out.setLastModified(e.time)
                        n++
                    }
                }
            }
            // in with the backup: everything the game made goes, PocketKiln's own files stay
            save.listFiles()?.filter { it.name !in OWN }?.forEach { it.deleteRecursively() }
            tmp.listFiles()?.forEach { f -> if (!f.renameTo(File(save, f.name))) { f.copyRecursively(File(save, f.name), overwrite = true) } }
        } finally {
            tmp.deleteRecursively()
        }
        return n
    }

    private fun displayName(ctx: Context, uri: Uri): String? =
        ctx.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(0) else null
        }

    /**
     * Save files copied from a PC ([uris]) into [cfg]'s PC save folder in [save]. Files already there with the same
     * name are kept first as "<name>.before-import". Returns the names brought in.
     */
    fun importPcFiles(ctx: Context, cfg: GameConfig, save: File, uris: List<Uri>): List<String> {
        val folder = cfg.pcSaveFolder.takeIf { it.isNotEmpty() } ?: throw Failed("PocketKiln doesn't know where ${cfg.title} keeps its saves.")
        val dir = File(save, folder).apply { mkdirs() }
        val names = ArrayList<String>()
        for (u in uris) {
            val name = displayName(ctx, u)?.substringAfterLast('/')?.takeIf { it.isNotEmpty() && it != "." && it != ".." } ?: continue
            if (name == MARKER || name.endsWith(".zip", ignoreCase = true)) continue
            // the PC's file names may differ in case from what's on the phone: reuse what's there
            val out = dir.listFiles()?.firstOrNull { it.name.equals(name, ignoreCase = true) } ?: File(dir, name)
            if (out.exists()) out.copyTo(File(out.path + ".before-import"), overwrite = true)
            val tmp = File(out.path + ".tmp")
            (ctx.contentResolver.openInputStream(u) ?: continue).use { ins -> tmp.outputStream().use { ins.copyTo(it) } }
            if (!tmp.renameTo(out)) { out.delete(); tmp.renameTo(out) }
            names += out.name
        }
        return names
    }
}
