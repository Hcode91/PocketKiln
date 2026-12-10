package com.hcode91.pocketkiln

import android.app.ActivityManager
import android.content.Context
import android.util.Log
import org.json.JSONObject
import java.io.File
import java.util.concurrent.Executors
import java.util.concurrent.Future
import java.util.concurrent.Semaphore
import java.util.concurrent.atomic.AtomicInteger

/**
 * Builds a game on the phone: the recompiler turns the game's code (a PC .exe or an iPhone app) into C, the bundled clang compiles
 * each file to ARM64 and lld links them into libkiln_game.so in the game's folder, next to build.json
 * (which runtime it was built for). Nothing leaves the phone.
 */
object GameBuilder {
    private const val TAG = "PocketKiln"
    const val LIB_NAME = "libkiln_game.so"

    /** The game's library, if it was built on this phone for the runtime in this version of the app. */
    fun builtLibrary(gameDir: File, win64: Boolean = false): File? {
        val lib = File(gameDir, LIB_NAME)
        val info = File(gameDir, "build.json")
        if (!lib.exists() || !info.exists()) return null
        val runtime = runCatching { JSONObject(info.readText()).getString("runtime") }.getOrNull()
        return if (runtime == (if (win64) Kiln.runtime64Id() else Kiln.runtimeId())) lib else null
    }

    /** The library for [cfg] built on this phone for this version of the app, if there is one. */
    fun builtFor(gameDir: File, cfg: GameConfig): File? =
        if (cfg.isIphone) builtIosLibrary(gameDir) else builtLibrary(gameDir, cfg.isWin64)

    /** A library built here exists but for an older runtime: the game needs building again. */
    fun needsRebuild(gameDir: File, cfg: GameConfig) = File(gameDir, LIB_NAME).exists() && builtFor(gameDir, cfg) == null

    class Failed(message: String) : Exception(message)

    @Volatile private var cancelled = false
    private val running = HashSet<Process>()

    /** Stops a build in progress: running compiles are ended and [build] throws "Cancelled". */
    fun cancel() {
        cancelled = true
        synchronized(running) { running.forEach { it.destroyForcibly() } }
    }

    private fun checkCancelled() { if (cancelled) throw Failed("Cancelled") }

    /**
     * Runs the whole build of a PC game; [progress] gets a line of text and a percentage. Returns a short
     * summary, or throws [Failed] with a message for the player. Call off the main thread.
     */
    fun build(ctx: Context, cfg: GameConfig, gameDir: File, configFile: File, progress: (String, Int) -> Unit,
              exe: File = File(gameDir, cfg.exe)): String {
        if (!exe.exists()) throw Failed("The game's ${cfg.exe} is missing. Add the game folder again.")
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

    /** Builds a 64-bit Windows game: the same steps, with the x86-64 recompiler and the 64-bit runtime (also in libpocketkiln.so). */
    fun build64(ctx: Context, cfg: GameConfig, gameDir: File, exe: File, dataWin: File?, progress: (String, Int) -> Unit): String {
        if (!exe.exists()) throw Failed("The game's ${cfg.exe} is missing. Add the game folder again.")
        if (dataWin != null && !dataWin.exists()) throw Failed("The game's ${dataWin.name} is missing. Add the game folder again.")
        return buildWith(ctx, cfg, gameDir, progress,
            recompile = { gen ->
                Kiln.recompile64(exe.path, dataWin?.path ?: "", gen.path) { phase, done, total ->
                    val pct = if (total > 0) (done * 100 / total).toInt() else 0
                    progress(when {
                        phase == "bytecode" -> "Writing the game's scripts as C"
                        phase.startsWith("writ", true) -> "Writing it as C"
                        else -> "Reading the game's code"
                    }, 1 + pct / 12)
                }
            },
            flags = listOf("-mno-outline-atomics", "-nostdinc", "-DKILN_FREESTANDING"),
            hidden = { it.startsWith("k64_funcs_") || it.startsWith("gm_native_") },
            // the game's scripts as C: long chains of calls and branches, very slow to optimise for little gain
            optimise = { name -> if (name.startsWith("gm_native_") && name != "gm_native_table.c") "-O0" else "-O2" },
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
        val t0 = System.currentTimeMillis()
        val native = ctx.applicationInfo.nativeLibraryDir
        val clang = File(native, "libkilnclang.so")
        val lld = File(native, "libkilnlld.so")
        if (!clang.exists() || !lld.exists()) throw Failed("This copy of PocketKiln doesn't include the compiler.")

        val work = File(ctx.cacheDir, "build/${cfg.id}")
        work.deleteRecursively()
        val gen = File(work, "gen").apply { mkdirs() }
        val objDir = File(work, "obj").apply { mkdirs() }

        // 1. the game's code as C
        progress("Reading the game's code", 1)
        val err = recompile(gen)
        checkCancelled()
        if (err.isNotEmpty()) throw Failed(err)
        val sources = gen.listFiles { f -> f.name.endsWith(".c") }!!.sortedByDescending { it.length() }
        if (sources.isEmpty()) throw Failed("The recompiler produced no code.")

        // 2. compile: biggest files first, as many at once as cores and free memory allow
        val cores = Runtime.getRuntime().availableProcessors()
        val mem = ActivityManager.MemoryInfo().also { (ctx.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager).getMemoryInfo(it) }
        // a compile needs roughly 60x its C file in memory (900 MB for SADX's largest); budget from what's free
        val budgetMb = (mem.availMem / (1024 * 1024) * 3 / 4).toInt().coerceAtLeast(600)
        val memory = Semaphore(budgetMb)
        val pool = Executors.newFixedThreadPool(cores.coerceIn(1, 8))
        val done = AtomicInteger(0)
        val env = mapOf("LD_LIBRARY_PATH" to native, "TMPDIR" to work.path)
        Log.i(TAG, "build ${cfg.id}: ${sources.size} files, $cores cores, ${budgetMb} MB for compiling")
        progress("Compiling (0 of ${sources.size})", 10)
        val jobs: List<Future<File>> = sources.map { src ->
            pool.submit<File> {
                val need = (src.length() * (if (optimise(src.name) == "-O0") 10 else 60) / (1024 * 1024)).toInt().coerceIn(150, budgetMb)
                checkCancelled()
                memory.acquire(need)
                try {
                    checkCancelled()
                    val obj = File(objDir, src.name.removeSuffix(".c") + ".o")
                    val args = mutableListOf(clang.path, "--target=aarch64-linux-android26", optimise(src.name), "-fPIC")
                    if (hidden(src.name)) args += "-fvisibility=hidden"
                    args += flags
                    args += listOf("-w", "-I", gen.path, "-c", src.path, "-o", obj.path)
                    run(args, env, work, "Compiling ${src.name}")
                    val n = done.incrementAndGet()
                    progress("Compiling ($n of ${sources.size})", 10 + 85 * n / sources.size)
                    obj
                } finally {
                    memory.release(need)
                }
            }
        }
        val objs = try {
            jobs.map { j -> runCatching { j.get() }.getOrElse { e -> throw (e.cause as? Failed) ?: Failed(e.cause?.message ?: e.toString()) } }
        } catch (e: Failed) {
            if (cancelled) work.deleteRecursively()
            throw if (cancelled) Failed("Cancelled") else e
        } finally {
            pool.shutdownNow()
        }
        checkCancelled()

        // 3. link against the player
        progress("Linking", 96)
        val out = File(gameDir, "$LIB_NAME.new")
        val link = mutableListOf(lld.path, "-flavor", "gnu", "-shared", "-o", out.path, "-soname", LIB_NAME,
            "-z", "max-page-size=16384", "--hash-style=gnu")
        if (system) link += "--allow-shlib-undefined"
        link += objs.map { it.path }
        link += linkWith.map { File(native, it).path }
        if (system) listOf("/system/lib64/libm.so", "/system/lib64/libc.so").filter { File(it).exists() }.forEach { link += it }
        run(link, env, work, "Linking")
        if (!out.renameTo(File(gameDir, LIB_NAME))) throw Failed("Couldn't save the built game.")
        val secs = (System.currentTimeMillis() - t0) / 1000
        File(gameDir, "build.json").writeText(JSONObject()
            .put("runtime", runtime)
            .put("app", runCatching { ctx.packageManager.getPackageInfo(ctx.packageName, 0).versionName }.getOrNull() ?: "")
            .put("files", sources.size)
            .put("seconds", secs)
            .put("built", System.currentTimeMillis() / 1000)
            .toString(1))
        work.deleteRecursively()
        progress("Done", 100)
        Log.i(TAG, "build ${cfg.id}: done in ${secs}s")
        return "Built in ${secs / 60} min ${secs % 60} s."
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
            throw Failed("$what failed:\n${output.takeLast(1500).ifBlank { "exit code $code" }}")
        }
    }
}
