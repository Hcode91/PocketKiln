package com.hcode91.pocketkiln

import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.RandomAccessFile
import java.security.MessageDigest

/**
 * Games PocketKiln hasn't been set up for: what a game folder looks like it's made with, and whether one of the
 * recompilers PocketKiln has could have a go at it. A game tried this way gets a config of its own (kept in the app's
 * files, not the repository) and is built and played like any other; its logs show what works and what's missing.
 */
object GameDetect {
    /** What a folder holds: [engine] in words; [config] when PocketKiln can try it, otherwise [why] it can't yet. */
    data class Found(val engine: String, val config: JSONObject?, val why: String = "")

    private const val DIR = "tried"
    fun dir(filesDir: File) = File(filesDir, DIR)

    /** The configs of the games being tried. */
    fun configs(filesDir: File): List<File> = dir(filesDir).listFiles { f -> f.name.endsWith(".json") }?.sortedBy { it.name } ?: emptyList()

    fun save(filesDir: File, config: JSONObject): File =
        File(dir(filesDir).apply { mkdirs() }, config.getString("id") + ".json").apply { writeText(config.toString(1)) }

    fun remove(filesDir: File, id: String) { File(dir(filesDir), "$id.json").delete() }

    // installers, crash reporters and the like: never the game
    private val helper = Regex("(?i)^(unitycrashhandler.*|unins.*|setup.*|vcredist.*|vc_redist.*|dxsetup|dxwebsetup|dotnet.*|crashpad.*|" +
        "crashreport.*|uninstall.*|redist.*|ue4prereq.*|easyanticheat.*|start_protected_game|.*launcher.*)\\.exe$")

    /** The PE machine of an exe: 0x14c (32-bit x86), 0x8664 (x86-64), or 0 if it isn't one. */
    fun machine(f: File): Int = runCatching {
        RandomAccessFile(f, "r").use { r ->
            if (r.length() < 0x40) return 0
            val mz = ByteArray(2); r.readFully(mz)
            if (mz[0] != 'M'.code.toByte() || mz[1] != 'Z'.code.toByte()) return 0
            r.seek(0x3C)
            val pe = Integer.reverseBytes(r.readInt()).toLong()
            r.seek(pe)
            if (Integer.reverseBytes(r.readInt()) != 0x4550) return 0
            java.lang.Short.reverseBytes(r.readShort()).toInt() and 0xFFFF
        }
    }.getOrDefault(0)

    private fun child(dir: File, name: String): File? = dir.listFiles()?.firstOrNull { it.name.equals(name, ignoreCase = true) }

    fun sha1(f: File): String {
        val md = MessageDigest.getInstance("SHA-1")
        f.inputStream().use { input ->
            val buf = ByteArray(1 shl 16)
            while (true) { val n = input.read(buf); if (n <= 0) break; md.update(buf, 0, n) }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    /** Looks at the game folder [dir] (its own files only, not its subfolders' games). Null if there's no game exe. */
    fun detect(dir: File): Found? {
        val files = dir.listFiles() ?: return null
        val exes = files.filter { it.isFile && it.name.endsWith(".exe", ignoreCase = true) && !helper.matches(it.name) }
        if (exes.isEmpty()) return null

        // Unity: <Name>.exe beside <Name>_Data
        val unity = exes.firstOrNull { e -> child(dir, e.name.dropLast(4) + "_Data")?.isDirectory == true }
        if (unity != null) {
            val data = child(dir, unity.name.dropLast(4) + "_Data")!!
            val il2cpp = child(dir, "GameAssembly.dll")
            val player = child(dir, "UnityPlayer.dll")
            return when {
                il2cpp != null && player != null && machine(il2cpp) == 0x8664 -> {
                    val modules = listOfNotNull(player.name, il2cpp.name, child(dir, "baselib.dll")?.name)
                    Found("Unity (IL2CPP, 64-bit)", config("Unity (IL2CPP, 64-bit)", unity, "win64-x64", "mouse", modules = modules, requires = modules))
                }
                il2cpp != null -> Found("Unity (IL2CPP, 32-bit)", null, "PocketKiln runs 64-bit Unity games only so far.")
                child(data, "Managed") != null ->
                    Found("Unity (Mono)", null, "This Unity game runs its scripts on Mono, which PocketKiln can't run yet (only IL2CPP games so far).")
                else -> Found("Unity", null, "PocketKiln couldn't tell how this Unity game runs its scripts.")
            }
        }

        // GameMaker: data.win beside the runner
        if (child(dir, "data.win") != null) {
            val exe = exes.maxByOrNull { it.length() }!!
            return if (machine(exe) == 0x8664) Found("GameMaker (64-bit)", config("GameMaker (64-bit)", exe, "win64-x64", "native", requires = listOf("data.win")))
            else Found("GameMaker (32-bit)", config("GameMaker (32-bit)", exe, "win32-x86", "mouse"))
        }

        // Godot: a data pack inside the exe (or beside it)
        for (e in exes) {
            val v = GodotPack.version(e) ?: continue
            return if (GodotPack.madeWith(e, GODOT)) Found("Godot $v", config("Godot $v", e, "godot", "mouse", godot = GODOT))
            else Found("Godot $v", null, "This game was made with Godot $v. PocketKiln runs games made with Godot $GODOT.")
        }
        val pck = files.firstOrNull { it.name.endsWith(".pck", ignoreCase = true) }
        if (pck != null) {
            val v = GodotPack.version(pck) ?: "?"
            return Found("Godot $v", null, "Its data pack is a separate .pck file, which PocketKiln can't run yet (only packs inside the exe).")
        }

        // anything else: the biggest exe, on the recompiler for its kind
        val exe = exes.maxByOrNull { it.length() }!!
        return when (machine(exe)) {
            0x8664 -> Found("Windows (64-bit)", config("Windows (64-bit)", exe, "win64-x64", "mouse"))
            0x14c -> Found("Windows (32-bit)", config("Windows (32-bit)", exe, "win32-x86", "mouse"))
            else -> Found("Unknown", null, "${exe.name} isn't a Windows program PocketKiln can read.")
        }
    }

    /** The Godot version PocketKiln's Godot engine runs. */
    private const val GODOT = "4.7"

    private fun config(engine: String, exe: File, platform: String, touch: String, modules: List<String> = emptyList(), requires: List<String> = emptyList(),
                       godot: String = ""): JSONObject {
        val sha = sha1(exe)
        val name = exe.name.dropLast(4)
        return JSONObject()
            .put("id", "try-" + sha.take(12))
            .put("title", "$name (trying)")
            .put("platform", platform)
            .put("exe", exe.name)
            .put("sha1", sha)
            .put("tried", true)
            .put("engine", engine)
            .put("touch_layout", touch)
            .put("notes", "Not set up for PocketKiln: being tried on the recompiler for its kind of game.")
            .apply {
                if (modules.isNotEmpty()) put("modules", JSONArray(modules))
                if (requires.isNotEmpty()) put("requires", JSONArray(requires))
                if (godot.isNotEmpty()) put("godot_version", godot)
            }
    }
}
