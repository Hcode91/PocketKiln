package com.hcode91.pocketkiln

import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import android.os.Build
import android.os.PowerManager
import android.os.SystemClock
import android.util.Log
import org.json.JSONObject
import java.io.File
import java.security.MessageDigest
import java.util.concurrent.Executors
import java.util.concurrent.Future
import java.util.concurrent.Semaphore
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/**
 * Builds a game on the phone: the recompiler turns the game's code (a PC .exe or an iPhone app) into C, the bundled clang compiles
 * each file to ARM64 and lld links them into libkiln_game.so in the game's folder, next to build.json
 * (which runtime it was built for). Nothing leaves the phone.
 *
 * Compiled files are kept between builds (in files/build/<game>/obj), each with a fingerprint of everything that went
 * into it: its C, the headers it includes, the compiler, the flags and the runtime it was built for. A file is only
 * reused when its fingerprint matches, so a rebuild after an app update that didn't change the game's code just links,
 * and a paused or interrupted build carries on from the files it had finished.
 */
object GameBuilder {
    private const val TAG = "PocketKiln"
    const val LIB_NAME = "libkiln_game.so"

    /** The game's library, if it was built on this phone for the runtime in this version of the app. */
    fun builtLibrary(gameDir: File, win64: Boolean = false, beforeMemoryOrderOk: Boolean = false): File? {
        val lib = File(gameDir, LIB_NAME)
        val info = File(gameDir, "build.json")
        if (!lib.exists() || !info.exists()) return null
        val runtime = builtRuntime(gameDir) ?: return null
        if (runtime == (if (win64) Kiln.runtime64Id() else Kiln.runtimeId())) return lib
        return if (win64 && beforeMemoryOrderOk && runtime == Kiln.runtime64IdBeforeMemoryOrder()) lib else null
    }
    private fun builtRuntime(gameDir: File) = runCatching { JSONObject(File(gameDir, "build.json").readText()).getString("runtime") }.getOrNull()

    // A 64-bit game built before game code kept x86's memory order still runs as it did, except a game made of
    // several DLLs (Unity): those pass work between threads in ways that freeze without it, so they're rebuilt.
    private fun mayKeepBeforeMemoryOrder(cfg: GameConfig) = cfg.isWin64 && cfg.modules.isEmpty()

    /** The library for [cfg] built on this phone for this version of the app, if there is one. */
    fun builtFor(gameDir: File, cfg: GameConfig): File? =
        if (cfg.isJ2me) J2meBuilder.built(gameDir)
        else if (cfg.isIphone) builtIosLibrary(gameDir) else if (cfg.isVita) builtVitaLibrary(gameDir)
        else if (cfg.isPs3) builtPs3Library(gameDir)
        else if (cfg.isPs2) builtPs2Library(gameDir)
        else builtLibrary(gameDir, cfg.isWin64, mayKeepBeforeMemoryOrder(cfg))

    /**
     * DLLs the game carries inside its own data and unpacked when it ran (GameMaker 8's extensions): the runtime keeps
     * them in the save folder's kiln_unpacked and ends the game (kiln/runtime/rt_kernel32.cpp, keep_unpacked), and the
     * game is built again with them, as modules.
     */
    fun unpackedCode(gameDir: File): List<File> =
        File(gameDir, "save/kiln_unpacked").listFiles { f -> f.isFile && f.name.endsWith(".dll", true) }
            ?.sortedBy { it.name.lowercase() } ?: emptyList()
    private fun unpackedKey(gameDir: File) = unpackedCode(gameDir).joinToString(",") { "${it.name}:${it.length()}" }
    /** The game unpacked code that its build doesn't have yet: it has to be built again before it's played. */
    fun unpackedPending(gameDir: File): Boolean {
        val key = unpackedKey(gameDir)
        if (key.isEmpty()) return false
        val info = runCatching { JSONObject(File(gameDir, "build.json").readText()) }.getOrNull() ?: return false
        return info.optString("unpacked") != key
    }

    /** The game runs, but was built by an older recompiler: building it again would bring in the improvements. */
    fun canImprove(gameDir: File, cfg: GameConfig): Boolean {
        if (builtFor(gameDir, cfg) == null) return false
        // built before game code kept x86's memory order: building again brings that in
        if (cfg.isWin64 && builtRuntime(gameDir) != Kiln.runtime64Id()) return true
        val info = runCatching { JSONObject(File(gameDir, "build.json").readText()) }.getOrNull() ?: return false
        // the game's config has a fix that changes what it builds into
        if (info.optInt("game_rev", 0) < cfg.buildRev) return true
        val recomp = info.optString("recomp")
        // "v<n>": the recompiler version it was built with. Builds from before versions were kept (no value, or a
        // fingerprint) count as version 1.
        val built = if (recomp.startsWith("v")) recomp.drop(1).toIntOrNull() ?: 1 else 1
        return built < recompVersion(cfg)
    }

    /** The version of the recompiler that builds this game: the ARM one (iPhone and Vita games) or the PC one. */
    fun recompVersion(cfg: GameConfig) = if (cfg.isJ2me) J2meBuilder.VERSION else if (cfg.isPs3) PS3_RECOMP_VERSION
        else if (cfg.isPs2) PS2_RECOMP_VERSION
        else if (cfg.isIphone || cfg.isVita) BuildConfig.ARM_RECOMP_VERSION else BuildConfig.RECOMP_VERSION
    /** The PS3 recompiler's version (kiln/src/recomp_ppu.cpp): raised when what it writes changes. */
    const val PS3_RECOMP_VERSION = 8
    /** The PS2 recompiler's version (kiln/src/recomp_ee.cpp): raised when what it writes changes. */
    const val PS2_RECOMP_VERSION = 4

    /** A library built here exists but for an older runtime: the game needs building again. */
    fun needsRebuild(gameDir: File, cfg: GameConfig) = File(gameDir, LIB_NAME).exists() && builtFor(gameDir, cfg) == null

    /** A build step failed; [exitCode] is the tool's exit code when a tool failed (128 + a signal when it crashed), else 0. */
    class Failed(message: String, val exitCode: Int = 0) : Exception(message)

    /** The compiler said so, or was killed or crashed (which is how running out often looks). */
    private fun outOfMemory(e: Failed) = e.exitCode >= 128 || "out of memory" in (e.message ?: "").lowercase()

    @Volatile private var cancelled = false
    @Volatile private var pausing = false
    private val running = HashSet<Process>()

    /** Stops a build in progress: running compiles are ended and [build] throws "Paused" (finished files are kept for
     *  the next build) or "Cancelled". */
    fun cancel(pause: Boolean = false) {
        pausing = pause
        cancelled = true
        synchronized(running) { running.forEach { it.destroyForcibly() } }
    }

    private fun checkCancelled() { if (cancelled) throw Failed(if (pausing) "Paused" else "Cancelled") }

    /** Where a game's build keeps its work: the generated C while building, and the compiled files between builds. */
    fun workDir(ctx: Context, id: String) = File(ctx.filesDir, "build/$id")

    /** How far a build that was paused or interrupted had got (percent), or null if none is waiting to carry on. */
    fun unfinished(ctx: Context, id: String, gameDir: File? = null): Int? {
        val f = File(workDir(ctx, id), "progress")
        if (!f.exists()) return null
        // a build that finished after this was written (0.11.1 wrote it again as it finished)
        val stamp = gameDir?.let { File(it, "build.json") }
        if (stamp != null && stamp.exists() && stamp.lastModified() >= f.lastModified() - 2000) { f.delete(); return null }
        return runCatching { f.readText().trim().toInt() }.getOrDefault(0)
    }

    /** Compiled files are kept from an earlier build. */
    fun hasKeptFiles(ctx: Context, id: String) = File(workDir(ctx, id), "obj").list()?.isNotEmpty() == true

    /** Throws away everything kept from earlier builds, so the next build starts from scratch. */
    fun clean(ctx: Context, id: String) {
        workDir(ctx, id).deleteRecursively()
        File(ctx.cacheDir, "build/$id").deleteRecursively()
    }

    /**
     * Runs the whole build of a PC game; [progress] gets a line of text and a percentage. Returns a short
     * summary, or throws [Failed] with a message for the player. Call off the main thread.
     */
    fun build(ctx: Context, cfg: GameConfig, gameDir: File, configFile: File, progress: (String, Int) -> Unit,
              exe: File = File(gameDir, cfg.exe)): String {
        if (!exe.exists()) throw Failed("The game's ${cfg.exe} is missing. Add the game folder again.")
        unpackRedist(cfg, gameRootOf(exe, cfg.exe, gameDir), gameDir, progress)
        return buildWith(ctx, cfg, gameDir, progress,
            recompile = { gen ->
                Kiln.recompile(exe.path, configFile.path, gen.path) { phase, done, total ->
                    val pct = if (total > 0) (done * 100 / total).toInt() else 0
                    progress(if (phase.startsWith("analys", true)) "Reading the game's code" else "Writing it as C", 1 + pct / 12)
                }
            },
            // atomics inline: the helper library clang would otherwise call isn't linked
            flags = listOf("-mno-outline-atomics", "-nostdinc", "-DKILN_FREESTANDING"),
            // game functions are hidden so calls between them bind directly; only the table is looked up
            // (a game split over DLLs: <module>_k_funcs_*.c too)
            hidden = { it.startsWith("k_funcs_") || it.contains("_k_funcs_") },
            // the runtime in libpocketkiln.so, and the system's libm for sin/cos
            linkWith = listOf("libpocketkiln.so"), system = true,
            runtime = Kiln.runtimeId())
    }

    /** The root of the game's own folder (where its files live), derived from [exe] and its relative path [relExe]. */
    private fun gameRootOf(exe: File, relExe: String, fallback: File): File {
        var cur: File? = exe
        repeat(relExe.split('/', '\\').count { it.isNotEmpty() }) { cur = cur?.parentFile }
        return cur ?: fallback
    }

    /** Finds a relative path under [root], matching segment names case-insensitively if the exact case isn't there. */
    private fun findFileIgnoreCase(root: File, rel: String): File {
        val exact = File(root, rel)
        if (exact.exists()) return exact
        var cur = root
        for (part in rel.split('/', '\\').filter { it.isNotEmpty() }) {
            val next = File(cur, part)
            cur = if (next.exists()) next else cur.listFiles()?.firstOrNull { it.name.equals(part, ignoreCase = true) } ?: return exact
        }
        return cur
    }

    /** The GOG installer a game folder was installed from: an Inno Setup .exe in Download, Downloads or Documents (or
     *  a folder in them, or next to the game) whose game name is the folder's name, as installing names it. */
    private fun findGogInstaller(gameFolder: File): File? {
        val root = android.os.Environment.getExternalStorageDirectory()
        val dirs = listOf("Download", "Downloads", "Documents").map { File(root, it) } + listOfNotNull(gameFolder.parentFile)
        val candidates = dirs.flatMap { d ->
            (d.listFiles() ?: emptyArray()).flatMap { f -> if (f.isDirectory && f != gameFolder) (f.listFiles() ?: emptyArray()).toList() else listOf(f) }
        }.filter { it.isFile && it.extension.equals("exe", true) && it.length() > 1_000_000 }
        for (exe in candidates.sortedByDescending { it.name.startsWith("setup_", true) }) {
            val info = runCatching { Kiln.innoInfo(exe.path) }.getOrNull() ?: continue
            if (info.startsWith("!")) continue
            val title = info.split('\t')[0]
            val name = title.replace(Regex("[^A-Za-z0-9 ._-]"), "").trim()
            if (name.equals(gameFolder.name, true)) return exe
        }
        return null
    }

    /** Takes the DLLs the game needs out of the redistributable installer in its folder, unless they're there already. */
    private fun unpackRedist(cfg: GameConfig, gameFolder: File, fallbackDir: File, progress: (String, Int) -> Unit) {
        for (r in cfg.redist) {
            val to = findFileIgnoreCase(gameFolder, r.to)
            if (r.files.keys.all { findFileIgnoreCase(to, it).exists() }) continue
            progress("Getting ${r.files.keys.joinToString(" and ")} from ${File(r.installer).name}", 1)
            val candidates = listOfNotNull(gameFolder, gameFolder.parentFile, fallbackDir).distinct()
            val installer = candidates.map { findFileIgnoreCase(it, r.installer) }.firstOrNull { it.exists() }
                ?: findFileIgnoreCase(gameFolder, r.installer)
            android.util.Log.i("PocketKiln", "redist: gameFolder=${gameFolder.path} to=${to.path} installer=${installer.path} exists=${installer.exists()}")
            // installed before PocketKiln kept the installer's __redist files: they're taken from the game's own GOG
            // installer (in Download or wherever it was installed from), in seconds rather than a whole reinstall
            if (!installer.exists() && r.installer.startsWith("__redist/")) {
                val setup = findGogInstaller(gameFolder)
                if (setup != null) {
                    progress("Getting ${File(r.installer).name} from ${setup.name}", 1)
                    val e = Kiln.innoExtractFolder(setup.path, gameFolder.path, "__redist/")
                    android.util.Log.i("PocketKiln", "redist: from ${setup.path}: ${e.ifEmpty { "ok" }}")
                }
            }
            val installerNow = findFileIgnoreCase(gameFolder, r.installer)
            if (!installer.exists() && installerNow.exists()) {
                to.mkdirs()
                val names = r.files.keys.toTypedArray()
                val err = Kiln.redistExtract(installerNow.path, to.path, names.map { r.files.getValue(it).lowercase() }.toTypedArray(), names)
                if (err.isNotEmpty()) throw Failed("Couldn't get ${r.files.keys.joinToString(" and ")} from ${r.installer}: $err")
                continue
            }
            if (!installer.exists())
                throw Failed("The game needs ${r.files.keys.joinToString(" and ")}, from ${r.installer} in its folder, which is missing (looked at ${installer.path}). Put the game's GOG installer (and its .bin files) in Download and build again, or install the game again with it.")
            to.mkdirs()
            val names = r.files.keys.toTypedArray()
            val err = Kiln.redistExtract(installer.path, to.path, names.map { r.files.getValue(it).lowercase() }.toTypedArray(), names)
            if (err.isNotEmpty()) throw Failed("Couldn't get ${r.files.keys.joinToString(" and ")} from ${r.installer}: $err")
        }
    }

    // Game code's loads are acquires (k64_rt.h keeps x86's memory order): on a CPU with ARMv8.3's LDAPR they're much
    // cheaper than with the LDAR every ARMv8 CPU has, so the phone's own clang is told when this CPU has it
    private val rcpcFlags: List<String> by lazy {
        if (Regex("""\blrcpc\b""").containsMatchIn(runCatching { File("/proc/cpuinfo").readText() }.getOrDefault(""))) listOf("-march=armv8-a+rcpc")
        else emptyList()
    }

    /** A C file with one giant function in it (kiln/src/recomp64.cpp names them so). */
    private fun isGiant(name: String) = Regex("""k64_(.*_)?big_\d+\.c""").matches(name)

    /** Builds a 64-bit Windows game: the same steps, with the x86-64 recompiler and the 64-bit runtime (also in libpocketkiln.so). */
    fun build64(ctx: Context, cfg: GameConfig, gameDir: File, exe: File, dataWin: File?, progress: (String, Int) -> Unit): String {
        if (!exe.exists()) throw Failed("The game's ${cfg.exe} is missing. Add the game folder again.")
        if (dataWin != null && !dataWin.exists()) throw Failed("The game's ${dataWin.name} is missing. Add the game folder again.")
        return buildWith(ctx, cfg, gameDir, progress,
            recompile = { gen ->
                Kiln.recompile64(exe.path, dataWin?.path ?: "", gen.path, cfg.modules.toTypedArray()) { phase, done, total ->
                    val pct = if (total > 0) (done * 100 / total).toInt() else 0
                    progress(when {
                        phase == "bytecode" -> "Writing the game's scripts as C"
                        phase.startsWith("writ", true) -> "Writing it as C"
                        else -> "Reading the game's code"
                    }, 1 + pct / 12)
                }
            },
            flags = listOf("-mno-outline-atomics", "-nostdinc", "-DKILN_FREESTANDING") + rcpcFlags,
            // the recompiled functions (the exe's k64_funcs_NNN.c, a DLL's k64_<dll>_funcs_NNN.c) are only called from
            // the game library itself; its tables stay visible
            hidden = { it.startsWith("k64_funcs_") || (it.startsWith("k64_") && (it.contains("_funcs_") || isGiant(it))) || it.startsWith("gm_native_") },
            // the game's scripts as C: long chains of calls and branches, very slow to optimise for little gain
            // (and one giant function on its own takes gigabytes to optimise)
            optimise = { name -> if (name.startsWith("gm_native_") && name != "gm_native_table.c" || isGiant(name)) "-O0" else "-O2" },
            linkWith = listOf("libpocketkiln.so"), system = true,
            runtime = Kiln.runtime64Id())
    }

    /** Builds an iPhone game: the same steps, with the iPhone recompiler and player (libkilnios.so). */
    fun buildIos(ctx: Context, cfg: GameConfig, gameDir: File, exe: File, progress: (String, Int) -> Unit): String {
        if (!exe.exists()) throw Failed("The game's ${exe.name} is missing. Add the .ipa again.")
        return buildWith(ctx, cfg, gameDir, progress,
            recompile = { gen ->
                Kiln.iosRecompile(exe.path, gen.path) { phase, done, total ->
                    progress(if (phase == "writing") "Writing it as C" else "Reading the game's code",
                        if (phase == "writing" && total > 0) 4 + (done * 6 / total).toInt() else 2)
                }
            },
            // the same flags as PC builds, which work with the phone's clang (with -ffreestanding it crashed at once)
            flags = listOf("-mno-outline-atomics", "-nostdinc", "-DPPN_FREESTANDING"),
            hidden = { false },
            linkWith = listOf("libkilnios.so"), system = false,
            runtime = Kiln.iosRuntimeId())
    }

    /** Builds a PS Vita game: the same steps, with the Vita recompiler and player (libkilnvita.so). [eboot] is the
     *  game's decrypted executable (eboot.elf) in its folder. */
    fun buildVita(ctx: Context, cfg: GameConfig, gameDir: File, eboot: File, progress: (String, Int) -> Unit): String {
        if (!eboot.exists()) throw Failed("The game's ${eboot.name} is missing. Put the decrypted eboot.elf in the game folder.")
        return buildWith(ctx, cfg, gameDir, progress,
            recompile = { gen ->
                Kiln.vitaRecompile(eboot.path, gen.path) { phase, done, total ->
                    progress(if (phase == "writing") "Writing it as C" else "Reading the game's code",
                        if (phase == "writing" && total > 0) 4 + (done * 6 / total).toInt() else 2)
                }
            },
            flags = listOf("-mno-outline-atomics", "-nostdinc", "-DPPN_FREESTANDING"),
            hidden = { false },
            linkWith = listOf("libkilnvita.so"), system = false,
            runtime = Kiln.vitaRuntimeId())
    }

    /** Builds a PS3 game: the same steps, with the Cell PPU recompiler and the PS3 player (libkilnps3.so). [eboot]
     *  is the game's decrypted executable (EBOOT.elf) in its folder, beside PS3_GAME. */
    fun buildPs3(ctx: Context, cfg: GameConfig, gameDir: File, eboot: File, progress: (String, Int) -> Unit): String {
        if (!eboot.exists()) throw Failed("The game's ${eboot.name} is missing. Put the decrypted EBOOT (as ${eboot.name}) in the game's folder, beside PS3_GAME.")
        return buildWith(ctx, cfg, gameDir, progress,
            recompile = { gen ->
                Kiln.ps3Recompile(eboot.path, gen.path, cfg.spuImages.joinToString(",")) { phase, done, total ->
                    progress(if (phase == "writing") "Writing it as C" else "Reading the game's code",
                        if (phase == "writing" && total > 0) 4 + (done * 6 / total).toInt() else 2)
                }
            },
            flags = listOf("-mno-outline-atomics", "-nostdinc", "-DKILN_FREESTANDING"),
            hidden = { false },
            // the player, and the system's libm for exp2/log2
            linkWith = listOf("libkilnps3.so"), system = true,
            runtime = Kiln.ps3RuntimeId())
    }

    /** Builds a PS2 game from its disc image ([iso]): the Emotion Engine recompiler and the PS2 player (libkilnps2.so). */
    fun buildPs2(ctx: Context, cfg: GameConfig, gameDir: File, iso: File, progress: (String, Int) -> Unit): String {
        if (!iso.exists()) throw Failed("The game's disc image (${iso.name}) is missing. Add the game's folder again.")
        return buildWith(ctx, cfg, gameDir, progress,
            recompile = { gen ->
                Kiln.ps2Recompile(iso.path, gen.path, cfg.ps2Overlays, cfg.ps2Skip) { phase, done, total ->
                    progress(if (phase == "writing") "Writing it as C" else "Reading the game's code",
                        if (phase == "writing" && total > 0) 4 + (done * 6 / total).toInt() else 2)
                }
            },
            flags = listOf("-mno-outline-atomics", "-nostdinc", "-DKILN_FREESTANDING"),
            hidden = { false },
            linkWith = listOf("libkilnps2.so"), system = false,
            runtime = Kiln.ps2RuntimeId())
    }

    /** The game's library, if it was built on this phone for the PS2 player in this version of the app. */
    fun builtPs2Library(gameDir: File): File? {
        val lib = File(gameDir, LIB_NAME)
        val info = File(gameDir, "build.json")
        if (!lib.exists() || !info.exists()) return null
        val runtime = runCatching { JSONObject(info.readText()).getString("runtime") }.getOrNull()
        return if (runtime == Kiln.ps2RuntimeId()) lib else null
    }

    /** The game's library, if it was built on this phone for the PS3 player in this version of the app. */
    fun builtPs3Library(gameDir: File): File? {
        val lib = File(gameDir, LIB_NAME)
        val info = File(gameDir, "build.json")
        if (!lib.exists() || !info.exists()) return null
        val runtime = runCatching { JSONObject(info.readText()).getString("runtime") }.getOrNull()
        return if (runtime == Kiln.ps3RuntimeId()) lib else null
    }

    /** The game's library, if it was built on this phone for the PS Vita player in this version of the app. */
    fun builtVitaLibrary(gameDir: File): File? {
        val lib = File(gameDir, LIB_NAME)
        val info = File(gameDir, "build.json")
        if (!lib.exists() || !info.exists()) return null
        val runtime = runCatching { JSONObject(info.readText()).getString("runtime") }.getOrNull()
        return if (runtime == Kiln.vitaRuntimeId()) lib else null
    }

    /** The game's library, if it was built on this phone for the iPhone player in this version of the app. */
    fun builtIosLibrary(gameDir: File): File? {
        val lib = File(gameDir, LIB_NAME)
        val info = File(gameDir, "build.json")
        if (!lib.exists() || !info.exists()) return null
        val runtime = runCatching { JSONObject(info.readText()).getString("runtime") }.getOrNull()
        return if (runtime == Kiln.iosRuntimeId()) lib else null
    }

    private fun buildWith(
        ctx: Context, cfg: GameConfig, gameDir: File, progress: (String, Int) -> Unit,
        recompile: (File) -> String, flags: List<String>, hidden: (String) -> Boolean,
        linkWith: List<String>, system: Boolean, runtime: String,
        optimise: (String) -> String = { "-O2" },
    ): String {
        cancelled = false
        pausing = false
        val t0 = System.currentTimeMillis()
        val native = ctx.applicationInfo.nativeLibraryDir
        val clang = File(native, "libkilnclang.so")
        val lld = File(native, "libkilnlld.so")
        if (!clang.exists() || !lld.exists()) throw Failed("This copy of PocketKiln doesn't include the compiler.")

        File(ctx.cacheDir, "build/${cfg.id}").deleteRecursively()   // where builds used to work (the system may clear it)
        val work = workDir(ctx, cfg.id).apply { mkdirs() }
        val progressFile = File(work, "progress")
        progressFile.writeText((unfinished(ctx, cfg.id) ?: 0).toString())
        val gen = File(work, "gen").apply { deleteRecursively(); mkdirs() }
        val tmp = File(work, "tmp").apply { deleteRecursively(); mkdirs() }
        val objDir = File(work, "obj").apply { mkdirs() }
        objDir.listFiles { f -> f.name.endsWith(".tmp") }?.forEach { it.delete() }
        var lastPct = -1
        val report = { text: String, pct: Int ->
            progress(text, pct)
            if (pct / 5 != lastPct / 5) { lastPct = pct; runCatching { progressFile.writeText(pct.toString()) } }
        }
        try {
            val result = buildIn(ctx, cfg, gameDir, report, recompile, flags, hidden, linkWith, system, runtime, optimise,
                t0, native, clang, lld, work, gen, tmp, objDir)
            progressFile.delete()   // after the last progress report, which would write it again
            return result
        } catch (e: Failed) {
            if (cancelled && !pausing) workDir(ctx, cfg.id).deleteRecursively()
            throw e
        } finally {
            gen.deleteRecursively()   // the C is written again by each build: it's big, so it isn't kept
            tmp.deleteRecursively()
        }
    }

    private fun buildIn(
        ctx: Context, cfg: GameConfig, gameDir: File, progress: (String, Int) -> Unit,
        recompile: (File) -> String, flags: List<String>, hidden: (String) -> Boolean,
        linkWith: List<String>, system: Boolean, runtime: String, optimise: (String) -> String,
        t0: Long, native: String, clang: File, lld: File, work: File, gen: File, tmp: File, objDir: File,
    ): String {
        // 1. the game's code as C
        progress("Reading the game's code", 1)
        val err = recompile(gen)
        checkCancelled()
        if (err.isNotEmpty()) throw Failed(err)
        val sources = gen.listFiles { f -> f.name.endsWith(".c") }!!.sortedByDescending { it.length() }
        if (sources.isEmpty()) throw Failed("The recompiler produced no code.")

        // 2. compile: biggest files first, as many at once as cores, free memory and the phone's temperature allow,
        //    reusing files compiled by an earlier build when nothing that went into them has changed
        val cores = Runtime.getRuntime().availableProcessors()
        val maxJobs = cores.coerceIn(1, 8)
        val mem = ActivityManager.MemoryInfo().also { (ctx.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager).getMemoryInfo(it) }
        // a compile needs roughly 60x its C file in memory (900 MB for SADX's largest); budget from what's free
        val budgetMb = (mem.availMem / (1024 * 1024) * 3 / 4).toInt().coerceAtLeast(600)
        val memory = Semaphore(budgetMb)
        val pool = Executors.newFixedThreadPool(maxJobs)
        val done = AtomicInteger(0)
        val kept = AtomicInteger(0)
        val env = mapOf("LD_LIBRARY_PATH" to native, "TMPDIR" to tmp.path)
        val thermal = Thermal(ctx, maxJobs)
        Log.i(TAG, "build ${cfg.id}: ${sources.size} files, $cores cores, ${budgetMb} MB for compiling")
        progress("Checking what's already compiled", 10)
        val compilerId = compilerId(ctx, clang)
        val headers = HeaderHashes(gen)
        val status = {
            val n = done.get()
            val k = kept.get()
            val warm = thermal.note()
            progress("Compiling ($n of ${sources.size}${if (k > 0) ", $k kept from before" else ""})$warm", 10 + 85 * n / sources.size)
        }
        // the temperature is checked every second, and the progress line with it (not only as files finish)
        val ticker = Thread {
            try { while (true) { Thread.sleep(1000); thermal.refresh(); status() } } catch (_: InterruptedException) {}
        }.apply { isDaemon = true; start() }
        val jobs: List<Future<File>> = sources.map { src ->
            pool.submit<File> {
                checkCancelled()
                val obj = File(objDir, src.name.removeSuffix(".c") + ".o")
                val fpFile = File(objDir, src.name.removeSuffix(".c") + ".fp")
                val args = mutableListOf(clang.path, "--target=aarch64-linux-android26", optimise(src.name), "-fPIC")
                if (hidden(src.name)) args += "-fvisibility=hidden"
                args += flags
                // what went into this file: itself, the headers it includes (not the player's other ones: a change to the
                // SPU's leaves the PS3's main code as it is), the compiler and its flags. The player as a whole counts only
                // for a file with a header that isn't here to look at.
                val from = headers.forSource(src)
                val fp = sha1Hex(listOf(if (from.isEmpty() || ":-" in from) runtime else "", compilerId, args.drop(1).joinToString(" "), fileHash(src), from).joinToString("\n"))
                if (obj.exists() && fpFile.exists() && runCatching { fpFile.readText() }.getOrNull() == fp) {
                    kept.incrementAndGet()
                    done.incrementAndGet()
                    status()
                    return@submit obj
                }
                fpFile.delete()   // no fingerprint unless the new file is complete
                val need = (src.length() * (if (isGiant(src.name)) 120 else if (optimise(src.name) == "-O0") 10 else 60) / (1024 * 1024)).toInt().coerceIn(150, budgetMb)
                thermal.enter { checkCancelled(); status() }
                try {
                    val part = File(objDir, obj.name + ".tmp")
                    val rest = listOf("-w", "-I", gen.path, "-c", src.path, "-o", part.path)
                    val compile = { mb: Int, a: List<String> ->
                        memory.acquire(mb)
                        try { checkCancelled(); run(a + rest, env, tmp, "Compiling ${src.name}") } finally { memory.release(mb) }
                    }
                    try {
                        compile(need, args)
                    } catch (e: Failed) {
                        if (cancelled || !outOfMemory(e)) throw e
                        // again with nothing else compiling, then without optimising
                        Log.w(TAG, "build: ${src.name} ran out of memory or crashed (${e.exitCode}), trying it alone")
                        try {
                            compile(budgetMb, args)
                        } catch (e: Failed) {
                            if (cancelled || !outOfMemory(e) || "-O2" !in args) throw e
                            Log.w(TAG, "build: ${src.name} doesn't fit in memory, compiling it without optimising")
                            compile(budgetMb, args.map { if (it == "-O2") "-O0" else it })
                        }
                    }
                    if (!part.renameTo(obj)) throw Failed("Couldn't save ${obj.name}.")
                    val fpPart = File(objDir, fpFile.name + ".tmp")
                    fpPart.writeText(fp)
                    fpPart.renameTo(fpFile)
                    done.incrementAndGet()
                    status()
                    obj
                } finally {
                    thermal.leave()
                }
            }
        }
        val objs = try {
            jobs.map { j -> runCatching { j.get() }.getOrElse { e -> throw (e.cause as? Failed) ?: Failed(e.cause?.message ?: e.toString()) } }
        } catch (e: Failed) {
            throw if (cancelled) Failed(if (pausing) "Paused" else "Cancelled") else e
        } finally {
            ticker.interrupt()
            pool.shutdownNow()
        }
        checkCancelled()
        // files from an older build that this one no longer has
        val current = sources.map { it.name.removeSuffix(".c") }.toSet()
        objDir.listFiles()?.forEach { f -> if (f.name.substringBeforeLast('.') !in current) f.delete() }

        // 3. link against the player
        progress("Linking", 96)
        val out = File(gameDir, "$LIB_NAME.new")
        val link = mutableListOf(lld.path, "-flavor", "gnu", "-shared", "-o", out.path, "-soname", LIB_NAME,
            "-z", "max-page-size=16384", "--hash-style=gnu")
        if (system) link += "--allow-shlib-undefined"
        link += objs.map { it.path }
        link += linkWith.map { File(native, it).path }
        if (system) listOf("/system/lib64/libm.so", "/system/lib64/libc.so").filter { File(it).exists() }.forEach { link += it }
        try {
            run(link, env, tmp, "Linking")
        } catch (e: Failed) {
            // lld crashed (killed by a signal: 128 + its number) rather than reporting a problem with the game's files:
            // seen once on PvZ Replanted's ~900-file link, a bad pointer in one of its worker threads. Linking again on
            // one thread avoids its threaded passes; slower, but only after a crash.
            if (e.exitCode < 128) throw e
            Log.w(TAG, "build: lld crashed (${e.exitCode}), linking again on one thread")
            progress("Linking again (one thread)", 97)
            out.delete()
            run(link + "--threads=1", env, tmp, "Linking")
        }
        if (!out.renameTo(File(gameDir, LIB_NAME))) throw Failed("Couldn't save the built game.")
        val secs = (System.currentTimeMillis() - t0) / 1000
        File(gameDir, "build.json").writeText(JSONObject()
            .put("runtime", runtime)
            .put("recomp", "v${recompVersion(cfg)}")
            .put("game_rev", cfg.buildRev)
            .put("unpacked", unpackedKey(gameDir))
            .put("app", runCatching { ctx.packageManager.getPackageInfo(ctx.packageName, 0).versionName }.getOrNull() ?: "")
            .put("files", sources.size)
            .put("kept", kept.get())
            .put("seconds", secs)
            .put("built", System.currentTimeMillis() / 1000)
            .toString(1))
        File(work, "progress").delete()
        progress("Done", 100)
        Log.i(TAG, "build ${cfg.id}: done in ${secs}s (${kept.get()} of ${sources.size} files kept from before)")
        return "Built in ${secs / 60} min ${secs % 60} s." +
            if (kept.get() > 0) " ${kept.get()} of ${sources.size} files were already compiled." else ""
    }

    /**
     * Limits how many compiles run at once by the battery's temperature: all of them while it's cool, fewer as it
     * heats up. The battery is what a long build harms (it wears faster the longer it's kept warm), so it decides;
     * Android's thermal status still caps it when the phone itself is severely hot. Phones that don't report a
     * battery temperature fall back to Android's thermal headroom forecast. The limit drops at once and comes back up
     * one compile at a time, so it doesn't swing back and forth.
     */
    private class Thermal(private val ctx: Context, private val maxJobs: Int) {
        private val pm = ctx.getSystemService(PowerManager::class.java)
        var batteryC = Float.NaN   // last battery temperature read (°C), for the progress line
            private set

        /** The battery's temperature in °C (Android reports tenths of a degree), or NaN if not reported. */
        private fun batteryTemp(): Float {
            val i: Intent? = runCatching { ctx.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED)) }.getOrNull()
            val t = i?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, Int.MIN_VALUE) ?: Int.MIN_VALUE
            return if (t == Int.MIN_VALUE || t <= 0) Float.NaN else t / 10f
        }
        private val lock = ReentrantLock()
        private val changed = lock.newCondition()
        private var active = 0
        private var waiting = 0
        private var limit = maxJobs
        private var lastCheck = 0L
        private var lastRaise = 0L

        private fun target(): Int {
            val status = pm?.currentThermalStatus ?: PowerManager.THERMAL_STATUS_NONE
            val byStatus = when (status) {
                PowerManager.THERMAL_STATUS_NONE, PowerManager.THERMAL_STATUS_LIGHT -> maxJobs
                PowerManager.THERMAL_STATUS_MODERATE -> maxOf(2, maxJobs / 2)
                PowerManager.THERMAL_STATUS_SEVERE -> minOf(2, maxJobs)
                else -> 1
            }
            batteryC = batteryTemp()
            if (!batteryC.isNaN()) {
                // kept under about 40 °C: batteries age noticeably faster above that
                val byBattery = when {
                    batteryC < 37f -> maxJobs
                    batteryC < 39f -> maxOf(2, maxJobs * 3 / 4)
                    batteryC < 41f -> maxOf(2, maxJobs / 2)
                    batteryC < 43f -> maxOf(1, maxJobs / 4)
                    else -> 1
                }
                return if (status >= PowerManager.THERMAL_STATUS_SEVERE) minOf(byBattery, byStatus) else byBattery
            }
            val headroom = if (Build.VERSION.SDK_INT >= 30) runCatching { pm?.getThermalHeadroom(10) }.getOrNull() ?: Float.NaN else Float.NaN
            if (headroom.isNaN()) return byStatus
            val byHeadroom = when {
                headroom < 0.75f -> maxJobs
                headroom < 0.85f -> maxOf(2, maxJobs * 3 / 4)
                headroom < 0.95f -> maxOf(2, maxJobs / 2)
                headroom < 1.0f -> maxOf(1, maxJobs / 4)
                else -> 1
            }
            // the forecast decides, but never above what a severe or critical status allows
            return if (status >= PowerManager.THERMAL_STATUS_SEVERE) minOf(byHeadroom, byStatus) else byHeadroom
        }

        /** Looks at the temperature again (at most once a second: Android rations the forecast). */
        fun refresh() = lock.withLock {
            val now = SystemClock.elapsedRealtime()
            if (now - lastCheck < 1000) return@withLock
            lastCheck = now
            val t = target()
            if (t < limit) limit = t
            else if (t > limit && now - lastRaise >= 2000) { limit++; lastRaise = now; changed.signalAll() }
        }

        /** For the progress line: said only while the temperature is actually holding compiles back. */
        fun note(): String = lock.withLock {
            if (limit < maxJobs && waiting > 0) {
                val t = if (batteryC.isNaN()) "phone is warm" else "battery %.0f °C".format(batteryC)
                " · $t: $limit of $maxJobs at once"
            } else ""
        }

        /** Waits for a free slot; [waitingFor] runs about once a second meanwhile (and may throw to give up). */
        fun enter(waitingFor: () -> Unit) = lock.withLock {
            refresh()
            var held = false     // counted as waiting only while it really waits
            try {
                while (active >= limit) {
                    if (!held) { held = true; waiting++ }
                    changed.await(1, TimeUnit.SECONDS)
                    refresh()
                    waitingFor()
                }
            } finally {
                if (held) waiting--
            }
            active++
        }

        fun leave() = lock.withLock { active--; changed.signalAll() }
    }

    /** Fingerprints of the generated headers, each including the headers it includes in turn. */
    private class HeaderHashes(private val dir: File) {
        private val memo = HashMap<String, String>()
        private val include = Regex("^\\s*#\\s*include\\s*\"([^\"]+)\"", RegexOption.MULTILINE)

        private fun includes(text: String) = include.findAll(text).map { it.groupValues[1] }.toList()

        @Synchronized private fun header(name: String, seen: MutableSet<String>): String {
            memo[name]?.let { return it }
            val f = File(dir, name)
            if (!f.exists() || !seen.add(name)) return "$name:-"
            val text = f.readText()
            val under = includes(text).sorted().joinToString("\n") { header(it, seen) }
            val h = sha1Hex(name + "\n" + text + "\n" + under) + if (":-" in under) ":-" else ""
            memo[name] = h
            return h
        }

        /** The headers a source file includes, as one fingerprint. */
        fun forSource(src: File): String {
            val names = src.bufferedReader().useLines { lines ->
                lines.take(200).mapNotNull { include.find(it)?.groupValues?.get(1) }.toList()
            }
            return names.sorted().joinToString(",") { header(it, HashSet()) }
        }
    }

    /** The compiler as it is in this copy of the app: clang itself, the sizes of its libraries (LLVM...) and the package
     *  versions they came from, so a different compiler never reuses files the old one made. */
    private fun compilerId(ctx: Context, clang: File): String {
        val libs = clang.parentFile?.listFiles { f -> f.name.startsWith("libtx_") }?.sortedBy { it.name }
            ?.joinToString(",") { "${it.name}:${it.length()}" } ?: ""
        val versions = runCatching { ctx.assets.open("licenses/toolchain_versions.txt").bufferedReader().readText() }.getOrDefault("")
        return sha1Hex(fileHash(clang) + "\n" + libs + "\n" + versions)
    }

    private fun sha1Hex(s: String) = MessageDigest.getInstance("SHA-1").digest(s.toByteArray()).joinToString("") { "%02x".format(it) }

    private fun fileHash(f: File): String {
        val md = MessageDigest.getInstance("SHA-1")
        f.inputStream().use { input ->
            val buf = ByteArray(1 shl 16)
            while (true) {
                val n = input.read(buf)
                if (n < 0) break
                md.update(buf, 0, n)
            }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    @Volatile private var diagnosed = false

    /** A compiler that dies with no output: run it a few simpler ways and log what each does (once per app run). */
    private fun diagnose(args: List<String>, env: Map<String, String>, dir: File) {
        synchronized(this) { if (diagnosed) return; diagnosed = true }
        val exe = args[0]
        val tiny = File(dir, "kiln_probe.c").apply { writeText("int kiln_probe(int x) { return x * 2; }\n") }
        val src = args.indexOf("-c").let { if (it >= 0) args[it + 1] else "" }
        val probes = listOf(
            "version" to listOf(exe, "--version"),
            "driver only" to (args + "-###"),
            "tiny file" to listOf(exe, "--target=aarch64-linux-android26", "-O2", "-fPIC", "-c", tiny.path, "-o", File(dir, "kiln_probe.o").path),
            "same file at -O0" to args.map { if (it == "-O2") "-O0" else it },
        )
        for ((name, cmd) in probes) {
            val r = runCatching {
                val pb = ProcessBuilder(cmd).directory(dir).redirectErrorStream(true)
                pb.environment().putAll(env)
                val p = pb.start()
                val out = p.inputStream.bufferedReader().readText()
                "exit ${p.waitFor()}: ${out.takeLast(1500)}"
            }.getOrElse { "couldn't run: $it" }
            Log.e(TAG, "build: diagnose [$name] $r")
        }
        Log.e(TAG, "build: diagnose source ${File(src).length()} bytes; env ${env}; free memory ${Runtime.getRuntime().freeMemory() shr 20} MB")
        // the installed copies of the compiler: a damaged or cut-short library crashes it at start
        File(exe).parentFile?.listFiles()?.sortedBy { it.name }?.forEach { f ->
            Log.e(TAG, "build: diagnose file ${f.name} ${f.length()} bytes")
        }
        val fs = android.os.StatFs(dir.path)
        Log.e(TAG, "build: diagnose free storage ${fs.availableBytes shr 20} MB")
    }

    private fun run(args: List<String>, env: Map<String, String>, dir: File, what: String) {
        val pb = ProcessBuilder(args).directory(dir).redirectErrorStream(true)
        pb.environment().putAll(env)
        checkCancelled()
        val p = pb.start()
        synchronized(running) { running.add(p) }
        val output = try { p.inputStream.bufferedReader().readText() } catch (e: java.io.IOException) { "" }
        val code = p.waitFor()
        synchronized(running) { running.remove(p) }
        checkCancelled()
        if (code != 0) {
            Log.e(TAG, "build: $what failed ($code): ${output.takeLast(3000)}")
            if (output.isBlank()) {
                Log.e(TAG, "build: command was: ${args.joinToString(" ")}")
                diagnose(args, env, dir)
            }
            throw Failed("$what failed:\n${output.takeLast(1500).ifBlank { "exit code $code" }}", code)
        }
    }
}
