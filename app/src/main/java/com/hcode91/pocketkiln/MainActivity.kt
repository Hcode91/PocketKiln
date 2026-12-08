package com.hcode91.pocketkiln

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.graphics.Typeface
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.View
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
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
                            .putString("tree_${cfg.id}", dir.uri.toString()).apply()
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
            showReport(cfg, json)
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
            card.addView(row)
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
