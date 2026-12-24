package com.hcode91.pocketkiln

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.util.Log
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.webkit.ConsoleMessage
import android.webkit.JavascriptInterface
import android.webkit.PermissionRequest
import android.webkit.WebChromeClient
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import java.io.ByteArrayInputStream
import java.io.File
import java.io.FilterInputStream
import java.io.InputStream
import java.io.RandomAccessFile
import java.util.Locale

/**
 * A Wii U HTML5 game (made with the Nintendo Web Framework: 3Souls), run in a WebView in the ":wiiu" process, straight
 * from the game's folder (the title's content/app, with its update's files taking the place of the title's).
 *
 * The game's GamePad page and TV page each get a frame of assets/wiiu/host.html, and assets/wiiu/nwf.js, put at the
 * top of every page of the game as it's served, stands in for the console's "nwf" object: the GamePad's buttons and
 * sticks (the "pad" touch layout, or a real controller), its touch screen (touches on the GamePad frame), gyroscope
 * and accelerometer (the phone's), microphone and camera (the phone's, when allowed), rumble, the two screens.
 * The game keeps its saves in the page's localStorage; host.html mirrors that to localStorage.json in the game's save
 * folder, so Back Up Saves has them.
 */
class WiiuWebActivity : Activity() {
    companion object {
        const val EXTRA_GAME_ID = "gameId"
        const val EXTRA_GAME_FOLDER = "gameFolder"
        const val EXTRA_SAVE_DIR = "saveDir"
        /** In the app's files folder: the Wii U game running in the ":wiiu" process (its id, then the pid). */
        const val RUNNING_FILE = "running_wiiu"
        private const val HOST = "wiiu.pocketkiln.invalid"
        private const val REQ_MEDIA = 41

        /** The GamePad's button codes, by name (nwf.js has the same). */
        private val WIIU = mapOf(
            "A" to 0x8000, "B" to 0x4000, "X" to 0x2000, "Y" to 0x1000, "LEFT" to 0x0800, "RIGHT" to 0x0400, "UP" to 0x0200,
            "DOWN" to 0x0100, "ZL" to 0x0080, "ZR" to 0x0040, "L" to 0x0020, "R" to 0x0010, "PLUS" to 0x0008,
            "MINUS" to 0x0004, "HOME" to 0x0002, "R_STICK" to 0x20000, "L_STICK" to 0x40000)

        /** The pad layout's (and a real controller's) button bits, by name (as in PadControls). */
        private val PAD = mapOf(
            "UP" to 0x0001, "DOWN" to 0x0002, "LEFT" to 0x0004, "RIGHT" to 0x0008, "START" to 0x0010, "BACK" to 0x0020,
            "LS" to 0x0040, "RS" to 0x0080, "LB" to 0x0100, "RB" to 0x0200, "A" to 0x1000, "B" to 0x2000, "X" to 0x4000,
            "Y" to 0x8000, "LT" to 0x10000, "RT" to 0x20000)

        private val MIME = mapOf(
            "html" to "text/html", "htm" to "text/html", "js" to "application/javascript", "css" to "text/css",
            "json" to "application/json", "xml" to "text/xml", "png" to "image/png", "jpg" to "image/jpeg",
            "jpeg" to "image/jpeg", "gif" to "image/gif", "webp" to "image/webp", "ogg" to "audio/ogg", "mp3" to "audio/mpeg",
            "wav" to "audio/wav", "mp4" to "video/mp4", "webm" to "video/webm", "ttf" to "font/ttf", "otf" to "font/otf",
            "woff" to "font/woff", "woff2" to "font/woff2", "svg" to "image/svg+xml", "txt" to "text/plain")

        private const val INJECT = "<script src=\"/__kiln/nwf.js\"></script>"
    }

    private lateinit var web: WebView
    private lateinit var pad: PadControls
    /** The game's content/app folders, the update's first. */
    private var roots = emptyList<File>()
    private var saveFile: File? = null
    /** Pad button bit -> what it does: a GamePad button's name, or SCREENS / BLOW. */
    private val padMap = HashMap<Int, String>()
    private var touchBits = 0
    private var realBits = 0
    private var realLx = 0f; private var realLy = 0f; private var realRx = 0f; private var realRy = 0f
    private var touchLx = 0f; private var touchLy = 0f
    private var sentMask = -1
    private var sentSticks = ""
    private var blowing = false
    private var gpRect: android.graphics.RectF? = null
    private var pendingPermission: PermissionRequest? = null

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        // the WebView's data (the game's localStorage) is this process's own
        runCatching { WebView.setDataDirectorySuffix("wiiu") }
        super.onCreate(savedInstanceState)
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        val id = intent.getStringExtra(EXTRA_GAME_ID) ?: ""
        runCatching { File(filesDir, RUNNING_FILE).writeText("$id\n${android.os.Process.myPid()}\n") }
        val cfg = runCatching { GameCatalog.load(this).firstOrNull { it.id == id } }.getOrNull()
        roots = contentFolders(File(intent.getStringExtra(EXTRA_GAME_FOLDER) ?: ""))
        saveFile = intent.getStringExtra(EXTRA_SAVE_DIR)?.let { File(it).apply { mkdirs() } }?.let { File(it, "localStorage.json") }
        for ((button, does) in cfg?.padKeys ?: emptyMap()) PAD[button.uppercase()]?.let { padMap[it] = does.uppercase() }
        for (d in listOf("UP", "DOWN", "LEFT", "RIGHT")) padMap.putIfAbsent(PAD.getValue(d), d)
        Log.i("PocketKiln", "Wii U game $id from ${roots.joinToString { it.path }}")

        web = WebView(this)
        web.settings.apply {
            javaScriptEnabled = true
            domStorageEnabled = true
            mediaPlaybackRequiresUserGesture = false
            allowFileAccess = false
            allowContentAccess = false
            loadWithOverviewMode = false
            useWideViewPort = false
            setSupportZoom(false)
            // the Wii U's browser, so the game's engine takes the console's paths and not a phone browser's
            userAgentString = "Mozilla/5.0 (Nintendo WiiU) AppleWebKit/536.30 (KHTML, like Gecko) NWF/4.0.0.13.EU"
        }
        web.setBackgroundColor(0xFF000000.toInt())
        web.isVerticalScrollBarEnabled = false
        web.isHorizontalScrollBarEnabled = false
        web.addJavascriptInterface(Bridge(), "KilnHost")
        web.webViewClient = object : WebViewClient() {
            override fun shouldInterceptRequest(view: WebView, request: WebResourceRequest): WebResourceResponse? {
                if (request.url.host != HOST) return null
                return runCatching { serve(request) }.getOrElse { e ->
                    Log.w("PocketKiln", "Wii U: ${request.url.path}: $e")
                    WebResourceResponse("text/plain", "utf-8", 500, "Error", emptyMap(), ByteArrayInputStream(ByteArray(0)))
                }
            }
            override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest) = request.url.host != HOST
        }
        web.webChromeClient = object : WebChromeClient() {
            override fun onConsoleMessage(m: ConsoleMessage): Boolean {
                val where = m.sourceId().substringAfterLast('/')
                Log.i("PocketKiln", "Wii U [${m.messageLevel().name.lowercase()}] ${m.message()} ($where:${m.lineNumber()})")
                return true
            }
            override fun onPermissionRequest(request: PermissionRequest) = runOnUiThread { askMedia(request) }
        }

        pad = PadControls(this, cfg?.padButtons ?: emptyList(), onTap = { _, _ -> }) { b, lx, ly, _, _, lt, rt ->
            touchBits = b or (if (lt > 0) PAD.getValue("LT") else 0) or (if (rt > 0) PAD.getValue("RT") else 0)
            touchLx = lx / 32767f; touchLy = ly / 32767f
            send()
        }
        // touches on the GamePad's screen (off the buttons) go to the game's GamePad page
        pad.passThrough = { x, y -> gpRect?.contains(x, y) == true }
        pad.layoutKey = "wiiu:$id"

        val root = FrameLayout(this)
        root.addView(web, ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        root.addView(pad, ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        setContentView(root)
        immersive()
        web.loadUrl("https://$HOST/__kiln/host.html")
    }

    /** The title's content/app (and an update's) under the folder the game was added from; the update's first. */
    private fun contentFolders(folder: File): List<File> {
        val found = mutableListOf<File>()
        File(folder, "content/app").takeIf { it.isDirectory }?.let { found += it }
        folder.listFiles()?.filter { it.isDirectory }?.sortedBy { it.name.lowercase() }?.forEach { d ->
            File(d, "content/app").takeIf { it.isDirectory }?.let { found += it }
        }
        // an update's title id has 0005000e where the game's has 00050000
        return found.sortedBy { if (it.parentFile?.parentFile?.name?.lowercase()?.startsWith("0005000e") == true) 0 else 1 }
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

    // ------------------------------------------------------------------------------------------- serving the game

    private fun serve(request: WebResourceRequest): WebResourceResponse {
        val path = request.url.path ?: "/"
        val notFound = { WebResourceResponse("text/plain", "utf-8", 404, "Not Found", emptyMap(), ByteArrayInputStream(ByteArray(0))) }
        if (path.startsWith("/__kiln/")) {
            val name = path.removePrefix("/__kiln/")
            if (name.contains("..")) return notFound()
            val ext = name.substringAfterLast('.', "").lowercase()
            return WebResourceResponse(MIME[ext] ?: "application/octet-stream", "utf-8", 200, "OK",
                mapOf("Cache-Control" to "no-cache"), assets.open("wiiu/$name"))
        }
        val rel = android.net.Uri.decode(path).trimStart('/').ifEmpty { "index.html" }
        if (rel.split('/').any { it == ".." }) return notFound()
        val file = roots.asSequence().map { File(it, rel) }.firstOrNull { it.isFile }
            ?: run { Log.w("PocketKiln", "Wii U: not in the game's folders: $rel"); return notFound() }
        val ext = file.name.substringAfterLast('.', "").lowercase()
        val mime = MIME[ext] ?: "application/octet-stream"
        if (ext == "html" || ext == "htm") {
            // nwf.js first, before any of the page's own scripts
            var text = file.readText()
            val head = text.indexOf("<head>", ignoreCase = true)
            text = if (head >= 0) text.substring(0, head + 6) + INJECT + text.substring(head + 6) else INJECT + text
            return WebResourceResponse(mime, "utf-8", 200, "OK", mapOf("Cache-Control" to "no-cache"),
                ByteArrayInputStream(text.toByteArray()))
        }
        val size = file.length()
        val range = request.requestHeaders.entries.firstOrNull { it.key.equals("Range", true) }?.value
        val m = range?.let { Regex("bytes=(\\d*)-(\\d*)").find(it) }
        if (m != null && size > 0) {
            // videos are read a piece at a time
            val (a, b) = m.destructured
            var start = a.toLongOrNull() ?: (size - (b.toLongOrNull() ?: size))
            var end = if (a.isEmpty()) size - 1 else (b.toLongOrNull() ?: (size - 1))
            start = start.coerceIn(0, size - 1); end = end.coerceIn(start, size - 1)
            val raf = RandomAccessFile(file, "r").apply { seek(start) }
            val len = end - start + 1
            val stream = object : InputStream() {
                var left = len
                override fun read(): Int = if (left <= 0) -1 else raf.read().also { if (it >= 0) left-- }
                override fun read(buf: ByteArray, off: Int, n: Int): Int {
                    if (left <= 0) return -1
                    val r = raf.read(buf, off, minOf(n.toLong(), left).toInt())
                    if (r > 0) left -= r
                    return r
                }
                override fun close() = raf.close()
            }
            return WebResourceResponse(mime, null, 206, "Partial Content", mapOf(
                "Content-Range" to "bytes $start-$end/$size", "Content-Length" to len.toString(),
                "Accept-Ranges" to "bytes"), stream)
        }
        return WebResourceResponse(mime, null, 200, "OK", mapOf("Accept-Ranges" to "bytes",
            "Content-Length" to size.toString()), object : FilterInputStream(file.inputStream().buffered(65536)) {})
    }

    // ------------------------------------------------------------------------------------------- the page's calls

    private inner class Bridge {
        @JavascriptInterface fun vibrate(ms: Int) = runOnUiThread { rumble(ms) }

        /** Where the GamePad's screen is on the page (CSS pixels): touches there go to it. */
        @JavascriptInterface fun touchRect(x: Double, y: Double, w: Double, h: Double) = runOnUiThread {
            val d = resources.displayMetrics.density
            gpRect = if (w <= 0 || h <= 0) null else android.graphics.RectF((x * d).toFloat(), (y * d).toFloat(), ((x + w) * d).toFloat(), ((y + h) * d).toFloat())
        }

        @JavascriptInterface fun saveStorage(json: String) {
            val f = saveFile ?: return
            runCatching { val tmp = File(f.path + ".tmp"); tmp.writeText(json); tmp.renameTo(f) }
        }

        @JavascriptInterface fun loadStorage(): String = saveFile?.takeIf { it.isFile }?.let { runCatching { it.readText() }.getOrNull() } ?: ""

        @JavascriptInterface fun log(msg: String) { Log.i("PocketKiln", "Wii U: $msg") }

        @JavascriptInterface fun language(): String = Locale.getDefault().language
    }

    private fun rumble(ms: Int) {
        val v = if (Build.VERSION.SDK_INT >= 31) (getSystemService(VIBRATOR_MANAGER_SERVICE) as VibratorManager).defaultVibrator
        else @Suppress("DEPRECATION") (getSystemService(VIBRATOR_SERVICE) as Vibrator)
        if (ms <= 0) v.cancel() else v.vibrate(VibrationEffect.createOneShot(ms.coerceAtMost(3000).toLong(), VibrationEffect.DEFAULT_AMPLITUDE))
    }

    /** The microphone and camera, when the game opens them: the phone's, if allowed. */
    private fun askMedia(request: PermissionRequest) {
        val want = request.resources.mapNotNull {
            when (it) {
                PermissionRequest.RESOURCE_AUDIO_CAPTURE -> Manifest.permission.RECORD_AUDIO
                PermissionRequest.RESOURCE_VIDEO_CAPTURE -> Manifest.permission.CAMERA
                else -> null
            }
        }
        val missing = want.filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isEmpty()) { request.grant(request.resources); return }
        pendingPermission?.deny()
        pendingPermission = request
        requestPermissions(missing.toTypedArray(), REQ_MEDIA)
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode != REQ_MEDIA) return
        val r = pendingPermission ?: return
        pendingPermission = null
        val ok = r.resources.filter {
            val p = when (it) {
                PermissionRequest.RESOURCE_AUDIO_CAPTURE -> Manifest.permission.RECORD_AUDIO
                PermissionRequest.RESOURCE_VIDEO_CAPTURE -> Manifest.permission.CAMERA
                else -> return@filter false
            }
            checkSelfPermission(p) == PackageManager.PERMISSION_GRANTED
        }
        if (ok.isEmpty()) r.deny() else r.grant(ok.toTypedArray())
    }

    // ------------------------------------------------------------------------------------------- controller

    /** Sends the GamePad's state (the on-screen buttons and a real controller together) to the page. */
    private fun send() {
        val bits = touchBits or realBits
        var mask = 0
        var screens = false
        var blow = false
        for ((bit, does) in padMap) {
            if (bits and bit == 0) continue
            when (does) {
                "SCREENS" -> screens = true
                "BLOW" -> blow = true
                else -> mask = mask or (WIIU[does] ?: 0)
            }
        }
        if (screens && padScreensWas == false) web.evaluateJavascript("kilnLayout()", null)
        padScreensWas = screens
        if (blow != blowing) { blowing = blow; web.evaluateJavascript("kilnBlow(${if (blow) 1 else 0})", null) }
        // the left stick: a real one, else the on-screen stick (the game's stick Y is negative upward)
        val lx = if (realLx != 0f || realLy != 0f) realLx else touchLx
        val ly = if (realLx != 0f || realLy != 0f) realLy else -touchLy
        val sticks = String.format(Locale.US, "%.3f,%.3f,%.3f,%.3f", lx, ly, realRx, realRy)
        if (mask == sentMask && sticks == sentSticks) return
        sentMask = mask; sentSticks = sticks
        web.evaluateJavascript("kilnPad($mask,$sticks)", null)
    }
    private var padScreensWas = false

    private fun keyBit(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_BUTTON_A -> PAD.getValue("A")
        KeyEvent.KEYCODE_BUTTON_B -> PAD.getValue("B")
        KeyEvent.KEYCODE_BUTTON_X -> PAD.getValue("X")
        KeyEvent.KEYCODE_BUTTON_Y -> PAD.getValue("Y")
        KeyEvent.KEYCODE_BUTTON_L1 -> PAD.getValue("LB")
        KeyEvent.KEYCODE_BUTTON_R1 -> PAD.getValue("RB")
        KeyEvent.KEYCODE_BUTTON_L2 -> PAD.getValue("LT")
        KeyEvent.KEYCODE_BUTTON_R2 -> PAD.getValue("RT")
        KeyEvent.KEYCODE_BUTTON_START -> PAD.getValue("START")
        KeyEvent.KEYCODE_BUTTON_SELECT -> PAD.getValue("BACK")
        KeyEvent.KEYCODE_BUTTON_THUMBL -> PAD.getValue("LS")
        KeyEvent.KEYCODE_BUTTON_THUMBR -> PAD.getValue("RS")
        KeyEvent.KEYCODE_DPAD_UP -> PAD.getValue("UP")
        KeyEvent.KEYCODE_DPAD_DOWN -> PAD.getValue("DOWN")
        KeyEvent.KEYCODE_DPAD_LEFT -> PAD.getValue("LEFT")
        KeyEvent.KEYCODE_DPAD_RIGHT -> PAD.getValue("RIGHT")
        else -> 0
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        val bit = keyBit(event.keyCode)
        if (bit != 0 && (event.source and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD ||
                event.source and InputDevice.SOURCE_DPAD == InputDevice.SOURCE_DPAD ||
                event.source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK)) {
            if (event.action == KeyEvent.ACTION_DOWN) realBits = realBits or bit
            else if (event.action == KeyEvent.ACTION_UP) realBits = realBits and bit.inv()
            send()
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(e: MotionEvent): Boolean {
        if (e.source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK && e.action == MotionEvent.ACTION_MOVE) {
            fun axis(a: Int) = e.getAxisValue(a).let { if (kotlin.math.abs(it) < 0.15f) 0f else it }
            realLx = axis(MotionEvent.AXIS_X); realLy = axis(MotionEvent.AXIS_Y)
            realRx = axis(MotionEvent.AXIS_Z); realRy = axis(MotionEvent.AXIS_RZ)
            val hx = e.getAxisValue(MotionEvent.AXIS_HAT_X); val hy = e.getAxisValue(MotionEvent.AXIS_HAT_Y)
            val lt = maxOf(e.getAxisValue(MotionEvent.AXIS_LTRIGGER), e.getAxisValue(MotionEvent.AXIS_BRAKE))
            val rt = maxOf(e.getAxisValue(MotionEvent.AXIS_RTRIGGER), e.getAxisValue(MotionEvent.AXIS_GAS))
            var b = realBits and (PAD.getValue("UP") or PAD.getValue("DOWN") or PAD.getValue("LEFT") or PAD.getValue("RIGHT") or
                PAD.getValue("LT") or PAD.getValue("RT")).inv()
            // the hat and the stick both move as the d-pad (the game walks with the d-pad)
            if (hx < -0.5f || realLx < -0.5f) b = b or PAD.getValue("LEFT")
            if (hx > 0.5f || realLx > 0.5f) b = b or PAD.getValue("RIGHT")
            if (hy < -0.5f || realLy < -0.5f) b = b or PAD.getValue("UP")
            if (hy > 0.5f || realLy > 0.5f) b = b or PAD.getValue("DOWN")
            if (lt > 0.4f) b = b or PAD.getValue("LT")
            if (rt > 0.4f) b = b or PAD.getValue("RT")
            realBits = b
            send()
            return true
        }
        return super.dispatchGenericMotionEvent(e)
    }

    // ------------------------------------------------------------------------------------------- lifecycle

    override fun onPause() {
        web.evaluateJavascript("window.kilnSave && kilnSave()", null)
        touchBits = 0; realBits = 0; send()
        web.onPause()
        web.pauseTimers()
        super.onPause()
    }

    override fun onResume() {
        super.onResume()
        web.resumeTimers()
        web.onResume()
        immersive()
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        pad.pauseMenu(this, quit = { web.evaluateJavascript("window.kilnSave && kilnSave()") { finish() } }, closed = { immersive() })
    }

    override fun onDestroy() {
        runCatching { (web.parent as? ViewGroup)?.removeView(web); web.destroy() }
        super.onDestroy()
        runCatching { File(filesDir, RUNNING_FILE).delete() }
        // the next game starts in a fresh process
        android.os.Process.killProcess(android.os.Process.myPid())
    }
}
