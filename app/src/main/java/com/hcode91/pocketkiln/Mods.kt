package com.hcode91.pocketkiln

import org.apache.commons.compress.archivers.sevenz.SevenZFile
import org.json.JSONObject
import java.io.File
import java.util.zip.ZipFile

/**
 * Mods for one game, kept per game and switched on and off from its page.
 *
 * - A file mod replaces files in the game folder (MRS: Content/System/SwatGUIState.ini). It's kept in the app's own
 *   storage (files/games/<id>/mods/<name>/). Switching it on copies its files into the game folder, keeping the
 *   originals (files/games/<id>/mods/.originals/); switching it off puts the originals back, or removes a file the game
 *   didn't have. The runtime notices the change and stops using its saved copies of those files.
 *   A game's config can name folders that a mod may come as on their own and that go inside one of the game's folders
 *   (GTR2: Teams and Locations, which go into GameData).
 * - A folder mod has a folder of its own beside the game's (SWAT: Elite Force: SEF, with SEF/System/Swat4X.ini). It
 *   lives in the game folder and the original game isn't touched: switched on, the game starts inside it.
 *
 * Mod files are the player's own: nothing of them is bundled with the app.
 */
object Mods {
    class Mod(val name: String, val folder: String?, val on: Boolean)

    class Failed(msg: String) : Exception(msg)

    private fun root(files: File, cfg: GameConfig) = File(files, "games/${cfg.id}/mods").apply { mkdirs() }
    private fun stateFile(files: File, cfg: GameConfig) = File(root(files, cfg), "state.json")
    private fun originals(files: File, cfg: GameConfig) = File(root(files, cfg), ".originals")

    private fun load(files: File, cfg: GameConfig): JSONObject =
        runCatching { JSONObject(stateFile(files, cfg).readText()) }.getOrNull() ?: JSONObject()

    private fun save(files: File, cfg: GameConfig, s: JSONObject) = stateFile(files, cfg).writeText(s.toString(1))

    private fun JSONObject.obj(k: String): JSONObject = optJSONObject(k) ?: JSONObject().also { put(k, it) }

    /** The settings file named after the game's exe (Swat4X.ini), which a folder mod has in its own System folder. */
    private fun exeIni(cfg: GameConfig) = cfg.exe.substringAfterLast('/').substringBeforeLast('.') + ".ini"

    private fun child(dir: File, name: String): File? =
        File(dir, name).takeIf { it.exists() } ?: dir.listFiles()?.firstOrNull { it.name.equals(name, ignoreCase = true) }

    /** A folder next to the game's own that's a mod for this game: it has System/<exe>.ini and no engine of its own. */
    private fun isFolderMod(dir: File, cfg: GameConfig): Boolean {
        val sys = child(dir, "System")?.takeIf { it.isDirectory } ?: return false
        return child(sys, exeIni(cfg)) != null && child(sys, "Core.dll") == null
    }

    /** The game's mods: added ones, and folder mods found in the game folder (put there by hand). */
    fun list(files: File, cfg: GameConfig, gameDir: File): List<Mod> {
        val s = load(files, cfg)
        val mods = s.obj("mods")
        // folder mods copied in by hand are listed too
        var changed = false
        gameDir.listFiles()?.filter { it.isDirectory && isFolderMod(it, cfg) }?.forEach { d ->
            val known = mods.keys().asSequence().any { mods.getJSONObject(it).optString("folder") == d.name }
            if (!known) { mods.put(d.name, JSONObject().put("folder", d.name).put("on", false)); changed = true }
        }
        // and folder mods deleted by hand go
        for (k in mods.keys().asSequence().toList()) {
            val f = mods.getJSONObject(k).optString("folder")
            if (f.isNotEmpty() && !File(gameDir, f).isDirectory) { mods.remove(k); changed = true }
        }
        if (changed) save(files, cfg, s)
        return mods.keys().asSequence().sorted().map { k ->
            val m = mods.getJSONObject(k)
            Mod(k, m.optString("folder").ifEmpty { null }, m.optBoolean("on"))
        }.toList()
    }

    /** Where the game starts with a folder mod on ("SEF/System"), or null. */
    fun workDir(files: File, cfg: GameConfig, gameDir: File): String? {
        val on = list(files, cfg, gameDir).firstOrNull { it.on && it.folder != null } ?: return null
        val dir = File(gameDir, on.folder!!)
        return "${on.folder}/${child(dir, "System")?.name ?: "System"}"
    }

    /** A readable name from an archive's file name ("MRS_-_Main_Game-8-1-1-0-1761483254.7z" -> "MRS - Main Game"). */
    fun nameFrom(file: String): String =
        file.substringBeforeLast('.').replace('_', ' ').replace(Regex("(-\\d+)+$"), "").replace(Regex("\\s+"), " ").trim()
            .replace(Regex("[^A-Za-z0-9 ._()-]"), "").ifEmpty { "Mod" }

    /**
     * Adds a mod from a .zip or .7z, or a folder; returns its name and how many program files (.exe/.dll) were left
     * out, as they'd replace the game's own code, which PocketKiln builds from the original.
     */
    fun add(files: File, cfg: GameConfig, gameDir: File, source: File, progress: (String) -> Unit): Pair<String, Int> {
        val g = gameDir.canonicalPath
        if (source.isDirectory && (source.canonicalPath == g || g.startsWith(source.canonicalPath + File.separator)))
            throw Failed("That's the game's own folder (or one holding it). Pick the mod's folder or its .zip/.7z.")
        val incoming = File(root(files, cfg), ".incoming").apply { deleteRecursively(); mkdirs() }
        try {
            val src = if (source.isDirectory) source else {
                progress("Unpacking ${source.name}…")
                when (source.extension.lowercase()) {
                    "zip" -> unzip(source, incoming)
                    "7z" -> un7z(source, incoming)
                    else -> throw Failed("Mods can be added from a .zip or .7z file, or a folder. For other archives (.rar), unpack it with a file manager first and add the folder.")
                }
                incoming
            }
            val top = gameDir.listFiles()?.filter { it.isDirectory }?.map { it.name.lowercase() }?.toSet() ?: emptySet()
            // where the mod's files start: the shallowest folder holding one of the game folder's own folders
            // (a file mod: Content, ContentExpansion...) or a folder mod's folder, or else one holding folders that
            // go inside one of the game's (GTR2: Teams or Locations on their own, for GameData) - "inside" is true then
            class Found(val base: File, val folder: File?, val inside: Boolean = false)
            fun find(d: File, depth: Int, inside: Boolean): Found? {
                val kids = d.listFiles()?.filter { it.isDirectory } ?: return null
                if (!inside) {
                    kids.firstOrNull { isFolderMod(it, cfg) }?.let { return Found(d, it) }
                    if (kids.any { it.name.lowercase() in top }) return Found(d, null)
                } else if (kids.any { it.name.lowercase() in cfg.modFolders }) return Found(d, null, true)
                if (depth >= 4) return null
                for (k in kids) find(k, depth + 1, inside)?.let { return it }
                return null
            }
            val found = find(src, 0, false) ?: (if (isFolderMod(src, cfg)) Found(src.parentFile!!, src) else null)
                ?: (if (cfg.modFolders.isNotEmpty()) find(src, 0, true) else null)
                ?: throw Failed(if (cfg.modFolders.isNotEmpty())
                    "Couldn't work out where this mod goes: it has none of the game's folders (like ${cfg.modFolders.values.first()}), and none of the folders that go in them (${cfg.modFolders.keys.sorted().joinToString(", ")})."
                else "Couldn't work out where this mod goes: it has none of the game's folders (like Content) and no folder of its own with System/${exeIni(cfg)}.")
            val base = found.base
            val folder = found.folder
            val s = load(files, cfg)
            val mods = s.obj("mods")
            var skipped = 0
            val name: String
            if (folder != null) {
                // a folder mod: into the game folder, beside the game's own
                name = folder.name
                val dest = File(gameDir, folder.name)
                if (dest.exists() && mods.optJSONObject(name)?.optBoolean("on") == true) throw Failed("$name is on: switch it off before adding it again.")
                if (folder.canonicalPath != dest.canonicalPath) {   // not already in place
                    progress("Copying $name into the game folder…")
                    dest.deleteRecursively()
                    skipped = copyTree(folder, dest)
                }
                mods.put(name, JSONObject().put("folder", folder.name).put("on", false))
            } else {
                // a file mod: kept here until it's switched on
                name = nameFrom(if (source.isDirectory) source.name else source.name)
                if (mods.optJSONObject(name)?.optBoolean("on") == true) throw Failed("$name is on: switch it off before adding it again.")
                val dest = File(root(files, cfg), "files/$name").apply { deleteRecursively(); mkdirs() }
                progress("Keeping $name…")
                for (k in base.listFiles() ?: emptyArray()) {
                    if (!found.inside) { skipped += copyTree(k, File(dest, k.name)); continue }
                    // folders that go inside one of the game's: there (a readme beside them stays out)
                    val into = cfg.modFolders[k.name.lowercase()] ?: continue
                    if (k.isDirectory) skipped += copyTree(k, File(dest, "$into/${k.name}"))
                }
                if (dest.walkTopDown().none { it.isFile }) { dest.deleteRecursively(); throw Failed("The mod has no files PocketKiln can use.") }
                mods.put(name, JSONObject().put("on", false))
            }
            save(files, cfg, s)
            return name to skipped
        } finally {
            incoming.deleteRecursively()
        }
    }

    /** Copies a file or folder, leaving out program files (.exe/.dll); returns how many were left out. */
    private fun copyTree(from: File, to: File): Int {
        if (from.isDirectory) {
            to.mkdirs()
            return (from.listFiles() ?: emptyArray()).sumOf { copyTree(it, File(to, it.name)) }
        }
        val ext = from.extension.lowercase()
        if (ext == "exe" || ext == "dll") return 1
        from.copyTo(to, overwrite = true)
        return 0
    }

    private fun safeChild(dest: File, name: String): File {
        val f = File(dest, name)
        if (!f.canonicalPath.startsWith(dest.canonicalPath + File.separator)) throw Failed("The archive has a file outside its own folder ($name).")
        return f
    }

    private fun unzip(zip: File, dest: File) = ZipFile(zip).use { z ->
        for (e in z.entries()) {
            val f = safeChild(dest, e.name)
            if (e.isDirectory) { f.mkdirs(); continue }
            f.parentFile?.mkdirs()
            z.getInputStream(e).use { i -> f.outputStream().use { i.copyTo(it) } }
        }
    }

    private fun un7z(file: File, dest: File) = SevenZFile.builder().setFile(file).get().use { z ->
        while (true) {
            val e = z.nextEntry ?: break
            val f = safeChild(dest, e.name)
            if (e.isDirectory) { f.mkdirs(); continue }
            f.parentFile?.mkdirs()
            z.getInputStream(e).use { i -> f.outputStream().use { i.copyTo(it) } }
        }
    }

    /** A path in the game folder ("Content/System/x.ini"), matching existing names without regard to case. */
    private fun gamePath(gameDir: File, rel: String): File {
        var cur = gameDir
        for (part in rel.split('/')) cur = child(cur, part) ?: File(cur, part)
        return cur
    }

    /** Switches a mod on or off. Returns a message if it can't be (another mod has the same files). */
    fun set(files: File, cfg: GameConfig, gameDir: File, name: String, on: Boolean): String? {
        val s = load(files, cfg)
        val mods = s.obj("mods")
        val m = mods.optJSONObject(name) ?: return "$name isn't added any more."
        if (m.optBoolean("on") == on) return null
        if (m.optString("folder").isNotEmpty()) {
            // one folder mod at a time: the game starts in one folder
            if (on) for (k in mods.keys()) mods.getJSONObject(k).let { o -> if (o.optString("folder").isNotEmpty()) o.put("on", false) }
            m.put("on", on)
            save(files, cfg, s)
            return null
        }
        val modDir = File(root(files, cfg), "files/$name")
        val rels = modDir.walkTopDown().filter { it.isFile }.map { it.relativeTo(modDir).invariantSeparatorsPath }.toList()
        val owners = s.obj("owners")   // game file (lower case) -> the mod that replaced it
        val had = s.obj("had")         // game file (lower case) -> the game had its own (kept in .originals)
        if (on) {
            rels.map { it.lowercase() }.mapNotNull { owners.optString(it).takeIf { o -> o.isNotEmpty() && o != name } }.distinct().firstOrNull()?.let {
                return "$name changes some of the same files as $it. Switch $it off first."
            }
            for (rel in rels) {
                val key = rel.lowercase()
                val target = gamePath(gameDir, rel)
                if (target.isFile) {
                    File(originals(files, cfg), key).apply { parentFile?.mkdirs(); target.copyTo(this, overwrite = true) }
                    had.put(key, true)
                } else had.put(key, false)
                target.parentFile?.mkdirs()
                File(modDir, rel).copyTo(target, overwrite = true)
                owners.put(key, name)
            }
        } else {
            for (rel in rels) {
                val key = rel.lowercase()
                if (owners.optString(key) != name) continue
                val target = gamePath(gameDir, rel)
                val orig = File(originals(files, cfg), key)
                if (had.optBoolean(key) && orig.isFile) { orig.copyTo(target, overwrite = true); orig.delete() } else target.delete()
                owners.remove(key); had.remove(key)
            }
        }
        m.put("on", on)
        save(files, cfg, s)
        return null
    }

    /** Removes a mod (switched off first). A folder mod's folder is deleted from the game folder. */
    fun remove(files: File, cfg: GameConfig, gameDir: File, name: String): String? {
        val s0 = load(files, cfg)
        val m = s0.obj("mods").optJSONObject(name) ?: return null
        if (m.optBoolean("on")) set(files, cfg, gameDir, name, false)?.let { return it }
        val s = load(files, cfg)
        val folder = m.optString("folder")
        if (folder.isNotEmpty()) File(gameDir, folder).deleteRecursively() else File(root(files, cfg), "files/$name").deleteRecursively()
        s.obj("mods").remove(name)
        save(files, cfg, s)
        return null
    }
}
