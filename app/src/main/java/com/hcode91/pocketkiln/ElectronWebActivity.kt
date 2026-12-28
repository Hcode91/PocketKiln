package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.app.Activity
import android.content.pm.ActivityInfo
import android.os.Bundle
import android.util.Log
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.webkit.ConsoleMessage
import android.webkit.JavascriptInterface
import android.webkit.WebChromeClient
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import org.json.JSONArray
import org.json.JSONObject
import java.io.ByteArrayInputStream
import java.io.File
import java.io.InputStream
import java.io.RandomAccessFile

/**
 * A desktop HTML5 game run in a web view in the ":web" process: one packaged with Electron (PokéPath TD), straight out
 * of its app.asar (from its Windows folder, or taken out of its Linux AppImage when it was added), or a Construct 3
 * game (Easy as Pi), from its website copied into the app (WebPackage).
 *
 * assets/web/kiln_web.js goes at the top of the game's page: it stands in for Electron's preload, turns touches into
 * a mouse (presses, drags and hover), puts the game's keyboard shortcuts on a small key bar, and mirrors the game's
 * localStorage (its saves; Construct's are in IndexedDB) to localStorage.json in the game's save folder, so Back Up
 * Saves has them. Back is Escape.
 *
 * A game played with keys rather than the mouse lists "pad_buttons" and which keys they press ("pad_keys"): it gets the
 * on-screen pad, whose left side is the arrow keys, and Back opens the pad's pause menu.
 */
class ElectronWebActivity : Activity() {
    companion object {
        const val EXTRA_GAME_ID = "gameId"
        const val EXTRA_ASAR = "asar"
        const val EXTRA_SAVE_DIR = "saveDir"
        /** In the app's files folder: the game running in the ":web" process (its id, then the pid). */
        const val RUNNING_FILE = "running_web"
        private const val HOST = "game.pocketkiln.invalid"

        private val MIME = mapOf(
            "html" to "text/html", "htm" to "text/html", "js" to "application/javascript", "mjs" to "application/javascript",
            "css" to "text/css", "json" to "application/json", "xml" to "text/xml", "png" to "image/png", "jpg" to "image/jpeg",
            "jpeg" to "image/jpeg", "gif" to "image/gif", "webp" to "image/webp", "ogg" to "audio/ogg", "mp3" to "audio/mpeg",
            "wav" to "audio/wav", "mp4" to "video/mp4", "webm" to "video/webm", "ttf" to "font/ttf", "otf" to "font/otf",
            "woff" to "font/woff", "woff2" to "font/woff2", "wasm" to "application/wasm", "svg" to "image/svg+xml", "txt" to "text/plain", "ico" to "image/x-icon")
    }

    /** An asar archive: a JSON index of the files, then their bytes. */
    private class Asar(val file: File) {
        val dataStart: Long
        val index: JSONObject
        init {
            RandomAccessFile(file, "r").use { r ->
                val h = ByteArray(16)
                r.readFully(h)
                fun le(o: Int) = (h[o].toLong() and 0xFF) or ((h[o + 1].toLong() and 0xFF) shl 8) or
                    ((h[o + 2].toLong() and 0xFF) shl 16) or ((h[o + 3].toLong() and 0xFF) shl 24)
                val json = ByteArray(le(12).toInt())
                r.readFully(json)
                index = JSONObject(String(json, Charsets.UTF_8))
                dataStart = 8 + le(4)
            }
        }
        /** (offset, size) of a file, or null. */
        fun find(path: String): Pair<Long, Long>? {
            var n = index
            for (part in path.split('/').filter { it.isNotEmpty() }) n = n.optJSONObject("files")?.optJSONObject(part) ?: return null
            if (n.has("files") || n.optBoolean("unpacked")) return null
            return (dataStart + n.getString("offset").toLong()) to n.getLong("size")
        }
    }

    private lateinit var web: WebView
    private var asar: Asar? = null
    private var folder: File? = null            // a game kept as plain files
    private var pad: PadControls? = null
    private val padKeys = LinkedHashMap<Int, String>()   // pad button bit -> the key it presses
    private var padBits = 0
    private var saveFile: File? = null
    private var keys = JSONArray()

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        runCatching { WebView.setDataDirectorySuffix("web") }
        super.onCreate(savedInstanceState)
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        val id = intent.getStringExtra(EXTRA_GAME_ID) ?: ""
        runCatching { File(filesDir, RUNNING_FILE).writeText("$id\n${android.os.Process.myPid()}\n") }
        val cfg = runCatching { GameCatalog.load(this).firstOrNull { it.id == id } }.getOrNull()
        keys = cfg?.webKeys ?: JSONArray()
        val game = File(intent.getStringExtra(EXTRA_ASAR) ?: "")
        folder = game.takeIf { it.isDirectory }
        if (folder == null) asar = runCatching { Asar(game) }
            .onFailure { Log.w("PocketKiln", "web game $id: can't read its app.asar: $it") }.getOrNull()
        saveFile = intent.getStringExtra(EXTRA_SAVE_DIR)?.let { File(it).apply { mkdirs() } }?.let { File(it, "localStorage.json") }
        Log.i("PocketKiln", "web game $id from ${game.path}")

        web = WebView(this)
        web.settings.apply {
            javaScriptEnabled = true
            domStorageEnabled = true
            mediaPlaybackRequiresUserGesture = false
            allowFileAccess = false
            allowContentAccess = false
            setSupportZoom(false)
            builtInZoomControls = false
        }
        web.setBackgroundColor(0xFF000000.toInt())
        web.isVerticalScrollBarEnabled = false
        web.isHorizontalScrollBarEnabled = false
        web.overScrollMode = WebView.OVER_SCROLL_NEVER
        web.addJavascriptInterface(Bridge(), "KilnHost")
        web.webViewClient = object : WebViewClient() {
            override fun shouldInterceptRequest(view: WebView, request: WebResourceRequest): WebResourceResponse? {
                if (request.url.host != HOST) return null
                return runCatching { serve(request) }.getOrElse { e ->
                    Log.w("PocketKiln", "web game: ${request.url.path}: $e")
                    WebResourceResponse("text/plain", "utf-8", 500, "Error", emptyMap(), ByteArrayInputStream(ByteArray(0)))
                }
            }
            // links out of the game (its Discord, its website) open in the phone's browser
            override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean {
                if (request.url.host == HOST) return false
                runCatching { startActivity(android.content.Intent(android.content.Intent.ACTION_VIEW, request.url)) }
                return true
            }
        }
        web.webChromeClient = object : WebChromeClient() {
            override fun onConsoleMessage(m: ConsoleMessage): Boolean {
                Log.i("PocketKiln", "web [${m.messageLevel().name.lowercase()}] ${m.message()} (${m.sourceId().substringAfterLast('/')}:${m.lineNumber()})")
                return true
            }
        }
        val root = FrameLayout(this)
        root.addView(web, ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        if (cfg != null && cfg.padButtons.isNotEmpty()) {
            for ((name, key) in cfg.padKeys) PadControls.bitOf(name).let { if (it != 0) padKeys[it] = key }
            for ((bit, key) in listOf(PadControls.UP to "ArrowUp", PadControls.DOWN to "ArrowDown", PadControls.LEFT to "ArrowLeft", PadControls.RIGHT to "ArrowRight"))
                padKeys.putIfAbsent(bit, key)
            pad = PadControls(this, cfg.padButtons, onTap = { _, _ -> }) { b, _, _, _, _, lt, rt ->
                pressed(b or (if (lt > 0) PadControls.LT_BIT else 0) or (if (rt > 0) PadControls.RT_BIT else 0))
            }.also {
                it.layoutKey = "web:$id"
                root.addView(it, ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
            }
        }
        setContentView(root)
        immersive()
        web.requestFocus()      // (a real controller's input goes to the page)
        web.loadUrl("https://$HOST/__kiln/start.html")
    }

    /** The pad's buttons changed: the keys they are go down or up in the page. */
    private fun pressed(bits: Int) {
        val changed = bits xor padBits
        padBits = bits
        val js = padKeys.entries.filter { changed and it.key != 0 }.joinToString("") { (bit, key) -> "kilnKey('$key',${bits and bit != 0});" }
        if (js.isNotEmpty()) web.evaluateJavascript(js, null)
    }

    private fun immersive() {
        window.decorView.windowInsetsController?.let {
            it.hide(WindowInsets.Type.systemBars())
            it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) immersive()
    }

    override fun onPause() {
        super.onPause()
        if (::web.isInitialized) web.evaluateJavascript("window.kilnFlush && kilnFlush()", null)
    }

    /** Back is the game's Escape (close what's open, or its menu); with the pad, its pause menu (the game waits). */
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        val p = pad
        if (p != null) {
            pressed(0)
            web.onPause()       // (to the page it's as if it were out of sight: Construct stops, sound too)
            p.pauseMenu(this, quit = { finish() }) { web.onResume(); web.requestFocus(); immersive() }
            return
        }
        web.evaluateJavascript("kilnKey('Escape',true);kilnKey('Escape',false)", null)
    }

    private fun serve(request: WebResourceRequest): WebResourceResponse {
        val path = android.net.Uri.decode(request.url.path ?: "/")
        val empty = { code: Int, why: String -> WebResourceResponse("text/plain", "utf-8", code, why, emptyMap(), ByteArrayInputStream(ByteArray(0))) }
        if (path.startsWith("/__kiln/")) {
            val name = path.removePrefix("/__kiln/")
            if (name.contains("..")) return empty(404, "Not Found")
            return WebResourceResponse(MIME[name.substringAfterLast('.', "")] ?: "application/octet-stream", "utf-8", 200, "OK",
                mapOf("Cache-Control" to "no-cache"), assets.open("web/$name"))
        }
        val rel = path.trimStart('/').ifEmpty { "index.html" }
        if (rel.split('/').any { it == ".." }) return empty(404, "Not Found")
        val f = folder?.let { File(it, rel) }
        val source: File
        val off: Long
        val size: Long
        if (f != null) {
            if (!f.isFile) { Log.w("PocketKiln", "web game: not in the game: $rel"); return empty(404, "Not Found") }
            source = f; off = 0; size = f.length()
        } else {
            val a = asar ?: return empty(500, "No game")
            val at = a.find(rel) ?: run { Log.w("PocketKiln", "web game: not in app.asar: $rel"); return empty(404, "Not Found") }
            source = a.file; off = at.first; size = at.second
        }
        val ext = rel.substringAfterLast('.', "").lowercase()
        val mime = MIME[ext] ?: "application/octet-stream"
        if (ext == "html" || ext == "htm") {
            val bytes = ByteArray(size.toInt())
            RandomAccessFile(source, "r").use { it.seek(off); it.readFully(bytes) }
            var text = String(bytes, Charsets.UTF_8)
            // the game's keys for the key bar, then the page script, before any of the page's own scripts
            val inject = "<script>window.KilnKeys=$keys;</script><script src=\"/__kiln/kiln_web.js\"></script>"
            val head = text.indexOf("<head>", ignoreCase = true)
            text = if (head >= 0) text.substring(0, head + 6) + inject + text.substring(head + 6) else inject + text
            return WebResourceResponse(mime, "utf-8", 200, "OK", mapOf("Cache-Control" to "no-cache"), ByteArrayInputStream(text.toByteArray()))
        }
        val raf = RandomAccessFile(source, "r").apply { seek(off) }
        val stream = object : InputStream() {
            var left = size
            override fun read(): Int = if (left <= 0) -1 else raf.read().also { if (it >= 0) left-- }
            override fun read(buf: ByteArray, o: Int, n: Int): Int {
                if (left <= 0) return -1
                val r = raf.read(buf, o, minOf(n.toLong(), left).toInt())
                if (r > 0) left -= r
                return r
            }
            override fun close() = raf.close()
        }
        return WebResourceResponse(mime, null, 200, "OK", mapOf("Content-Length" to size.toString()), stream.buffered(65536))
    }

    private inner class Bridge {
        @JavascriptInterface fun saveStorage(json: String) {
            val f = saveFile ?: return
            runCatching { val tmp = File(f.path + ".tmp"); tmp.writeText(json); tmp.renameTo(f); seen.writeText(stamp(f)) }
        }
        /** Whether the save file has been changed since the game last wrote it: saves were imported. */
        @JavascriptInterface fun importedStorage(): Boolean {
            val f = saveFile?.takeIf { it.isFile } ?: return false
            return runCatching { seen.isFile && seen.readText() != stamp(f).also { seen.writeText(it) } }.getOrDefault(false)
        }
        private val seen = File(filesDir, "web_seen_${intent.getStringExtra(EXTRA_GAME_ID)}")
        private fun stamp(f: File) = "${f.length()} ${f.lastModified()}"
        @JavascriptInterface fun loadStorage(): String = saveFile?.takeIf { it.isFile }?.let { runCatching { it.readText() }.getOrNull() } ?: ""
    }
}
