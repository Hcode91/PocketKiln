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
        // RPG Maker XP / VX / VX Ace: Game.ini with the game's packed archive or its Data folder
        files.firstOrNull { it.isFile && it.name.equals("Game.ini", true) }?.let { ini ->
            val packed = files.firstOrNull { it.isFile && it.name.substringAfterLast('.').lowercase() in setOf("rgssad", "rgss2a", "rgss3a") }
            val data = child(dir, "Data")
            val rgss = when {
                packed != null -> mapOf("rgssad" to 1, "rgss2a" to 2, "rgss3a" to 3)[packed.name.substringAfterLast('.').lowercase()] ?: 0
                data != null && child(data, "Scripts.rxdata") != null -> 1
                data != null && child(data, "Scripts.rvdata") != null -> 2
                data != null && child(data, "Scripts.rvdata2") != null -> 3
                else -> -1
            }
            if (rgss >= 0) {
                val kind = listOf("RPG Maker", "RPG Maker XP", "RPG Maker VX", "RPG Maker VX Ace")[rgss]
                return Found(kind, config(kind, ini, "rgss", "pad", name = dir.name).apply {
                    put("rgss_version", rgss)
                    // RPG Maker's own keys (and Pokemon Essentials'): C/Enter confirm, X/Esc cancel and menu, Shift
                    // (Input::A: run, sort), F5 (Essentials' registered item), Q/W page
                    put("pad_buttons", JSONArray()
                        .put(JSONObject().put("label", "OK").put("button", "A").put("icon", "ok"))
                        .put(JSONObject().put("label", "Cancel / Menu").put("button", "B").put("icon", "back"))
                        .put(JSONObject().put("label", "Run (hold)").put("button", "X").put("icon", "bolt"))
                        .put(JSONObject().put("label", "F5").put("button", "Y").put("icon", ""))
                        .put(JSONObject().put("label", "Q").put("button", "LB").put("icon", ""))
                        .put(JSONObject().put("label", "W").put("button", "RB").put("icon", "")))
                    put("pad_keys", JSONObject().put("A", "ENTER").put("B", "ESCAPE").put("X", "SHIFT_LEFT").put("Y", "F5")
                        .put("LB", "Q").put("RB", "W"))
                    put("notes", "Not set up for PocketKiln: being tried on mkxp-z, the RPG Maker player in the app. It reads the game's folder in place, and the game saves there as on a PC.")
                })
            }
        }
        // OHRRPGCE: a game's .rpg file, on the player in the app (whatever the folder's exe; Mac and Linux copies have none)
        files.filter { it.isFile && it.name.endsWith(".rpg", ignoreCase = true) }.maxByOrNull { it.length() }?.let { rpg ->
            return Found("OHRRPGCE", config("OHRRPGCE", rpg, "ohrrpgce", "pad", name = rpg.name.dropLast(4)).apply {
                // the engine's own controls: arrow keys, Enter to confirm, Esc to cancel and open the menu
                put("pad_buttons", JSONArray()
                    .put(JSONObject().put("label", "OK").put("button", "A").put("icon", "ok"))
                    .put(JSONObject().put("label", "Cancel / Menu").put("button", "B").put("icon", "back")))
                put("pad_keys", JSONObject().put("A", "ENTER").put("B", "ESCAPE"))
                put("notes", "Not set up for PocketKiln: being tried on the OHRRPGCE player in the app.")
            })
        }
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

    /**
     * An iPhone app (its unpacked .app folder) PocketKiln has no config for: the iPhone recompiler takes 32-bit ARM
     * apps (old iPhone games, from a fat binary its last slice) that aren't encrypted by the App Store.
     */
    fun detectIos(app: File): Found {
        val plist = File(app, "Info.plist").takeIf { it.exists() }?.readBytes()
        val text = plist?.let { String(it, Charsets.ISO_8859_1) } ?: ""
        fun xml(key: String) = Regex("<key>$key</key>\\s*<string>([^<]*)</string>").find(text)?.groupValues?.get(1)
        val exe = xml("CFBundleExecutable")?.let { File(app, it) }?.takeIf { it.isFile }
            ?: File(app, app.name.removeSuffix(".app")).takeIf { it.isFile }
            ?: app.listFiles()?.filter { it.isFile && macho(it) != null }?.maxByOrNull { it.length() }
            ?: return Found("iPhone", null, "PocketKiln couldn't find the app's program in it.")
        val m = macho(exe) ?: return Found("iPhone", null, "${exe.name} isn't an iPhone program PocketKiln can read.")
        if (!m.arm32) return Found("iPhone (64-bit)", null, "It's a 64-bit iPhone app. PocketKiln runs older, 32-bit iPhone games.")
        if (m.encrypted) return Found("iPhone (${m.arch})", null,
            "This copy is encrypted by the App Store, so its code can't be read. It needs a decrypted copy of the app.")
        val sha = sha1(exe)
        val name = xml("CFBundleDisplayName") ?: xml("CFBundleName") ?: app.name.removeSuffix(".app")
        val engine = "iPhone (${m.arch})"
        return Found(engine, JSONObject()
            .put("id", "try-" + sha.take(12))
            .put("title", "$name (trying)")
            .put("platform", "iphone-armv6")
            .put("bundle_id", xml("CFBundleIdentifier") ?: "")
            .put("exe", exe.name)
            .put("sha1", sha)
            .put("tried", true)
            .put("engine", engine)
            .put("notes", "Not set up for PocketKiln: being tried on the iPhone recompiler."))
    }

    private class MachO(val arm32: Boolean, val arch: String, val encrypted: Boolean)
    /** A Mach-O program's slice the recompiler would take (a fat binary's last 32-bit ARM one, else its last),
     *  or null if it isn't one. Later games carry a 64-bit slice after the 32-bit one, which is the one used. */
    private fun macho(f: File): MachO? = runCatching {
        RandomAccessFile(f, "r").use { r ->
            fun le(at: Long): Int { r.seek(at); return Integer.reverseBytes(r.readInt()) }
            fun be(at: Long): Int { r.seek(at); return r.readInt() }
            var base = 0L
            if (be(0) == 0xCAFEBABE.toInt()) {
                val n = be(4)
                if (n < 1 || n > 16) return null
                var pick = n - 1
                for (k in n - 1 downTo 0) if (be(8 + 20L * k) == 12) { pick = k; break }   // CPU_TYPE_ARM
                base = be(8 + 20L * pick + 8).toLong() and 0xFFFFFFFFL
            }
            val magic = le(base)
            if (magic == 0xFEEDFACF.toInt()) return MachO(false, "arm64", false)
            if (magic != 0xFEEDFACE.toInt()) return null
            val cpu = le(base + 4)
            val sub = le(base + 8)
            if (cpu != 12) return MachO(false, "cpu $cpu", false)
            val arch = when (sub) { 6 -> "ARMv6"; 9 -> "ARMv7"; 11 -> "ARMv7s"; else -> "ARM" }
            // LC_ENCRYPTION_INFO with a nonzero cryptid: the App Store's encryption is still on
            var o = base + 28
            var encrypted = false
            for (k in 0 until le(base + 16)) {
                val cmd = le(o); val size = le(o + 4)
                if (cmd == 0x21 && le(o + 16) != 0) encrypted = true
                if (size <= 0) break
                o += size
            }
            MachO(true, arch, encrypted)
        }
    }.getOrNull()

    /** The Godot version PocketKiln's Godot engine runs. */
    private const val GODOT = "4.7"

    private fun config(engine: String, exe: File, platform: String, touch: String, modules: List<String> = emptyList(), requires: List<String> = emptyList(),
                       godot: String = "", name: String = exe.name.dropLast(4)): JSONObject {
        val sha = sha1(exe)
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
