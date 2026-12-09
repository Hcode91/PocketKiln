package com.hcode91.pocketkiln

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.graphics.Typeface
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.Environment
import android.provider.DocumentsContract
import android.provider.Settings
import android.view.View
import android.widget.Button
import android.widget.CheckBox
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import androidx.documentfile.provider.DocumentFile
import org.json.JSONObject
import java.io.File
import java.security.MessageDigest
import java.util.concurrent.Executors

class MainActivity : Activity() {

    private val io = Executors.newSingleThreadExecutor()
    private val ui = Handler(Looper.getMainLooper())
    private lateinit var catalog: List<GameConfig>
    private lateinit var library: LinearLayout
    private lateinit var status: TextView
    private lateinit var progress: ProgressBar

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        catalog = GameCatalog.load(this)
        library = findViewById(R.id.library)
        status = findViewById(R.id.status)
        progress = findViewById(R.id.progress)
        findViewById<Button>(R.id.add_game).setOnClickListener {
            startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_TREE)
        }
        findViewById<TextView>(R.id.supported).text =
            "Supported: " + catalog.joinToString { it.title }
        findViewById<Button>(R.id.share_log).setOnClickListener { LogReport.share(this, io) }
        findViewById<Button>(R.id.file_access).setOnClickListener {
            startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")))
        }
        refreshLibrary()
        if (savedInstanceState == null) launchFromIntent(intent)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        launchFromIntent(intent)
    }

    /** Starts a game asked for by another app or a link (see the manifest); unknown or missing games stay on the library. */
    private fun launchFromIntent(i: Intent?) {
        val id = when (i?.action) {
            "com.hcode91.pocketkiln.PLAY" -> i.getStringExtra("game_id")
            Intent.ACTION_VIEW -> i.data?.takeIf { it.scheme == "pocketkiln" && it.host == "play" }?.lastPathSegment
            else -> null
        } ?: return
        val cfg = catalog.firstOrNull { it.id == id }
        if (cfg == null || gameLibrary(cfg) == null) {
            Toast.makeText(this, "PocketKiln: \"$id\" isn't set up on this phone yet", Toast.LENGTH_LONG).show()
            return
        }
        play(cfg)
    }

    override fun onResume() {
        super.onResume()
        findViewById<Button>(R.id.file_access).visibility =
            if (Environment.isExternalStorageManager()) View.GONE else View.VISIBLE
        refreshLibrary()
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data ?: return
        if (requestCode != REQ_TREE || resultCode != RESULT_OK) return
        contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
        importGame(uri)
    }

    private fun gameDir(id: String) = File(filesDir, "games/$id").apply { mkdirs() }

    private fun importGame(tree: Uri) {
        val root = DocumentFile.fromTreeUri(this, tree) ?: return
        setBusy("Looking for a supported game…")
        io.execute {
            // the user may pick the game folder itself or its parent
            val candidates = listOf(root) + root.listFiles().filter { it.isDirectory }
            var matched: GameConfig? = null
            var lastHash: String? = null
            for (dir in candidates) {
                for (cfg in catalog) {
                    val exe = dir.findFile(cfg.exe) ?: continue
                    post("Checking ${cfg.exe}…")
                    val dest = File(gameDir(cfg.id), cfg.exe)
                    val hash = copyAndHash(exe.uri, dest)
                    lastHash = hash
                    if (hash == cfg.sha1) {
                        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                            .putString("tree_${cfg.id}", dir.uri.toString())
                            .putString("path_${cfg.id}", treePath(tree, dir) ?: "").apply()
                        matched = cfg
                        break
                    } else {
                        dest.delete()
                    }
                }
                if (matched != null) break
            }
            val m = matched
            if (m == null) {
                ui.post {
                    setIdle()
                    val msg = if (lastHash != null)
                        "Found the game, but this version isn't supported yet.\n\nSHA-1: $lastHash"
                    else
                        "No supported game executable found in that folder."
                    AlertDialog.Builder(this).setTitle("Not supported").setMessage(msg)
                        .setPositiveButton("OK", null).show()
                }
            } else {
                runAnalysis(m)
            }
        }
    }

    /** Filesystem path for a folder picked through the document tree (primary storage only). */
    private fun treePath(tree: Uri, dir: DocumentFile): String? {
        val id = runCatching { DocumentsContract.getDocumentId(dir.uri) }.getOrNull()
            ?: runCatching { DocumentsContract.getTreeDocumentId(tree) }.getOrNull() ?: return null
        val parts = id.split(":", limit = 2)
        if (parts.size != 2) return null
        val base = if (parts[0] == "primary") Environment.getExternalStorageDirectory().path else "/storage/${parts[0]}"
        return if (parts[1].isEmpty()) base else "$base/${parts[1]}"
    }

    /** Recompiled game library: a personal build bundled in the APK, or one compiled on this phone. */
    private fun gameLibrary(cfg: GameConfig): File? {
        val bundled = File(applicationInfo.nativeLibraryDir, "libkiln_${cfg.id.replace('-', '_')}.so")
        if (bundled.exists()) return bundled
        return GameBuilder.builtLibrary(gameDir(cfg.id))
    }

    /** The game's config, copied out of the app's assets for the native side. */
    private fun configFile(cfg: GameConfig): File {
        val f = File(gameDir(cfg.id), "game.json")
        assets.open(assets.list("")!!.first { name ->
            runCatching { JSONObject(assets.open(name).bufferedReader().readText()).getString("id") == cfg.id }.getOrDefault(false)
        }).use { input -> f.outputStream().use { input.copyTo(it) } }
        return f
    }

    private fun confirmBuild(cfg: GameConfig) {
        AlertDialog.Builder(this).setTitle("Build ${cfg.title}")
            .setMessage("PocketKiln will turn your copy of the game into native code for this phone. " +
                "It takes roughly 5 to 15 minutes and only needs doing once (and again after some PocketKiln updates).\n\n" +
                "Keep PocketKiln open while it builds.")
            .setPositiveButton("Build") { _, _ -> startBuild(cfg) }
            .setNegativeButton("Not now", null).show()
    }

    private fun startBuild(cfg: GameConfig) {
        setBusy("Getting ready to build…")
        window.addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        io.execute {
            val result = runCatching {
                GameBuilder.build(this, cfg, gameDir(cfg.id), configFile(cfg)) { text, pct -> post("$text · $pct%") }
            }
            ui.post {
                window.clearFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                setIdle()
                refreshLibrary()
                result.onSuccess { msg ->
                    AlertDialog.Builder(this).setTitle("${cfg.title} is ready").setMessage("$msg Tap Play to start.")
                        .setPositiveButton("Play") { _, _ -> play(cfg) }.setNegativeButton("Later", null).show()
                }.onFailure { e ->
                    AlertDialog.Builder(this).setTitle("Build failed")
                        .setMessage("${e.message}\n\nIf this keeps happening, tap Share log and send it.")
                        .setPositiveButton("OK", null).show()
                }
            }
        }
    }

    private fun play(cfg: GameConfig) {
        val lib = gameLibrary(cfg) ?: return
        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
        val path = getSharedPreferences(PREFS, MODE_PRIVATE).getString("path_${cfg.id}", "") ?: ""
        if (!Environment.isExternalStorageManager()) {
            AlertDialog.Builder(this).setTitle("File access needed")
                .setMessage("PocketKiln reads the game's files directly from your storage. Tap \"Allow file access\" first.")
                .setPositiveButton("OK", null).show()
            return
        }
        if (path.isEmpty() || !File(path, cfg.exe).exists()) {
            AlertDialog.Builder(this).setTitle("Game folder not found")
                .setMessage("Couldn't open the game folder at \"$path\". Add the game folder again (it must be on internal storage).")
                .setPositiveButton("OK", null).show()
            return
        }
        val cfgFile = configFile(cfg)
        startActivity(Intent(this, GameActivity::class.java)
            .putExtra("gameId", cfg.id)
            .putExtra("lib", lib.path)
            .putExtra("exe", File(path, cfg.exe).path)
            .putExtra("gameDir", path)
            .putExtra("saveDir", File(gameDir(cfg.id), "save").path)
            .putExtra("config", cfgFile.path)
            // A game already running keeps writing to its log, so only clear the log for a fresh start
            .putExtra("logDir", (if (GameActivity.running) File(filesDir, "logs") else LogReport.prepareRun(this, cfg.id)).path)
            .putExtra("cheats", cfg.cheats.keys.filter { prefs.getBoolean("cheat_${cfg.id}_$it", false) }.joinToString(","))
            .putExtra("perfOverlay", prefs.getBoolean("perf_${cfg.id}", true)))
    }

    private fun copyAndHash(src: Uri, dest: File): String {
        val md = MessageDigest.getInstance("SHA-1")
        contentResolver.openInputStream(src)!!.use { input ->
            dest.outputStream().use { out ->
                val buf = ByteArray(1 shl 20)
                while (true) {
                    val n = input.read(buf)
                    if (n < 0) break
                    md.update(buf, 0, n)
                    out.write(buf, 0, n)
                }
            }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    /** Must be called on the io thread. */
    private fun runAnalysis(cfg: GameConfig) {
        val dir = gameDir(cfg.id)
        post("Analysing ${cfg.title}…")
        val t0 = System.currentTimeMillis()
        val json = Kiln.analyse(File(dir, cfg.exe).path, dir.path) { phase, done, total ->
            post("Analysing: $phase $done/$total")
        }
        val secs = (System.currentTimeMillis() - t0) / 1000.0
        File(dir, "analysed_in.txt").writeText("%.2f".format(secs))
        ui.post {
            setIdle()
            refreshLibrary()
            if (gameLibrary(cfg) == null && !json.contains("\"error\"")) confirmBuild(cfg) else showReport(cfg, json)
        }
    }

    private fun refreshLibrary() {
        library.removeAllViews()
        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
        val added = catalog.filter { prefs.contains("tree_${it.id}") }
        if (added.isEmpty()) {
            library.addView(TextView(this).apply {
                text = "No games yet. Tap \"Add game folder\" and pick your game's install folder."
                setPadding(0, 24, 0, 24)
            })
            return
        }
        for (cfg in added) {
            val report = File(gameDir(cfg.id), "report.json")
            val card = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(32, 24, 32, 24)
                setBackgroundResource(R.drawable.card)
            }
            card.addView(TextView(this).apply {
                text = cfg.title
                textSize = 18f
                setTypeface(typeface, Typeface.BOLD)
            })
            val summary = if (report.exists()) runCatching {
                val j = JSONObject(report.readText())
                "Stage 1 (analysis) done · ${j.getInt("functions")} functions · ${j.getString("coverage_percent")}% code mapped"
            }.getOrDefault("Report unreadable") else "Not analysed yet"
            card.addView(TextView(this).apply { text = summary; setPadding(0, 8, 0, 8) })
            val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
            row.addView(Button(this).apply {
                text = "Analyse again"
                setOnClickListener { setBusy("Analysing…"); io.execute { runAnalysis(cfg) } }
            })
            if (report.exists()) row.addView(Button(this).apply {
                text = "View report"
                setOnClickListener { showReport(cfg, report.readText()) }
            })
            if (gameLibrary(cfg) != null) row.addView(Button(this).apply {
                text = "Play"
                setOnClickListener { play(cfg) }
            }) else row.addView(Button(this).apply {
                text = if (GameBuilder.needsRebuild(gameDir(cfg.id))) "Rebuild game" else "Build game"
                setOnClickListener { confirmBuild(cfg) }
            })
            card.addView(row)
            if (gameLibrary(cfg) == null && GameBuilder.needsRebuild(gameDir(cfg.id))) card.addView(TextView(this).apply {
                text = "PocketKiln was updated in a way that needs the game building again."
                setPadding(0, 8, 0, 0)
            })
            if (cfg.achievements.isNotEmpty()) {
                val save = File(gameDir(cfg.id), "save")
                card.addView(Button(this).apply {
                    text = "★ Achievements  ${Achievements.unlocked(save).size} / ${cfg.achievements.size}"
                    setOnClickListener { Achievements.showList(this@MainActivity, cfg, save) { refreshLibrary() } }
                })
            }
            if (gameLibrary(cfg) != null) {
                // testing options, remembered per game
                card.addView(CheckBox(this).apply {
                    text = "Show FPS and frame timing"
                    isChecked = prefs.getBoolean("perf_${cfg.id}", true)
                    setOnCheckedChangeListener { _, on -> prefs.edit().putBoolean("perf_${cfg.id}", on).apply() }
                })
                for ((id, name) in cfg.cheats) card.addView(CheckBox(this).apply {
                    text = "Cheat: $name"
                    isChecked = prefs.getBoolean("cheat_${cfg.id}_$id", false)
                    setOnCheckedChangeListener { _, on -> prefs.edit().putBoolean("cheat_${cfg.id}_$id", on).apply() }
                })
            }
            library.addView(card, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = 24 })
        }
    }

    private fun showReport(cfg: GameConfig, json: String) {
        val text = runCatching {
            val j = JSONObject(json)
            if (j.has("error")) "Error: ${j.getString("error")}" else buildString {
                appendLine("Functions: ${j.getInt("functions")}")
                appendLine("Code mapped: ${j.getString("coverage_percent")}%")
                appendLine("Instructions: ${j.getLong("instructions")}")
                appendLine("Switch tables: ${j.getInt("jump_tables")}")
                val isa = j.getJSONObject("isa")
                appendLine("x87 FPU instructions: ${isa.getLong("x87")}")
                appendLine("SSE/SSE2: ${isa.getLong("sse") + isa.getLong("sse2")}  MMX: ${isa.getLong("mmx")}")
                appendLine("Indirect calls: ${j.getLong("indirect_calls")}")
                appendLine("Indirect jumps (runtime dispatch): ${j.getLong("unresolved_jumps")}")
                appendLine("Windows API imports used: ${j.getJSONObject("imports_used").length()}")
                val t = File(gameDir(cfg.id), "analysed_in.txt")
                if (t.exists()) appendLine("Time: ${t.readText()}s")
            }
        }.getOrDefault(json)
        AlertDialog.Builder(this).setTitle(cfg.title).setMessage(text)
            .setPositiveButton("OK", null).show()
    }

    private fun post(msg: String) = ui.post { status.text = msg }

    private fun setBusy(msg: String) {
        status.text = msg
        progress.visibility = View.VISIBLE
        findViewById<Button>(R.id.add_game).isEnabled = false
    }

    private fun setIdle() {
        status.text = ""
        progress.visibility = View.GONE
        findViewById<Button>(R.id.add_game).isEnabled = true
    }

    companion object {
        private const val REQ_TREE = 1
        private const val PREFS = "library"
    }
}
