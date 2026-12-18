package com.hcode91.pocketkiln

import android.app.Activity
import android.app.AlertDialog
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.Typeface
import android.os.Bundle
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.widget.FrameLayout
import com.hcode91.pocketkiln.j2me.J2me
import com.hcode91.pocketkiln.j2me.Platform
import com.hcode91.pocketkiln.j2me.Runner
import dalvik.system.DexClassLoader
import java.io.File
import javax.microedition.lcdui.Canvas as MidpCanvas

/**
 * Plays a J2ME game: its converted classes (game.dex.jar) run on PocketKiln's J2ME runtime, in a process of its own
 * (":j2me"). Upright by default, like the phone it was made for: the game's screen across the top, as big as fits, and
 * the touch controls below it. In landscape (the game's Landscape switch) the screen is in the middle with the
 * controls either side.
 */
class J2meGameActivity : Activity(), Platform {
    private lateinit var surface: SurfaceView
    private lateinit var controls: J2meControls
    private var holder: SurfaceHolder? = null
    private val lock = Object()
    private var frame: Bitmap? = null
    private val paint = Paint(Paint.FILTER_BITMAP_FLAG)
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private var manifest: Map<String, String> = emptyMap()
    private lateinit var saves: File
    private lateinit var cfg: GameConfig
    private var keys: Map<String, Int> = emptyMap()
    private var wasPaused = false
    private val padHeld = HashSet<String>()
    private var landscape = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val id = intent.getStringExtra(EXTRA_GAME_ID) ?: return finish()
        cfg = GameCatalog.load(this).firstOrNull { it.id == id } ?: return finish()
        val dexJar = File(intent.getStringExtra(EXTRA_DEX_JAR) ?: return finish())
        saves = File(intent.getStringExtra(EXTRA_SAVE_DIR) ?: return finish()).apply { mkdirs() }
        manifest = J2meBuilder.manifest(File(dexJar.parentFile, J2meBuilder.JAR))
        keys = keyCodes(cfg.j2meKeys)
        landscape = intent.getBooleanExtra(EXTRA_LANDSCAPE, false)
        requestedOrientation = if (landscape) android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
            else android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT
        runCatching { File(filesDir, RUNNING_FILE).writeText("$id\n${android.os.Process.myPid()}\n") }

        val root = FrameLayout(this).apply { setBackgroundColor(Color.BLACK) }
        surface = SurfaceView(this)
        surface.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) { synchronized(lock) { holder = h }; start(dexJar) }
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) {
                synchronized(lock) { holder = h }
                if (started) gameRect(J2me.screenW * J2me.scale, J2me.screenH * J2me.scale).let { r -> controls.post { controls.setGame(r.width(), r.bottom) } }
                redraw()
            }
            override fun surfaceDestroyed(h: SurfaceHolder) { synchronized(lock) { holder = null } }
        })
        root.addView(surface)
        controls = J2meControls(this, cfg.j2meButtons, landscape, { k, down -> key(k, down) },
            if (cfg.j2meTouch) { type: Int, x: Float, y: Float -> touchGame(type, x, y) } else null)
        root.addView(controls, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        setContentView(root)
        hideSystemUi()
    }

    private var started = false

    private fun start(dexJar: File) {
        if (started) return
        started = true
        val (sw, sh) = cfg.j2meScreen
        // the biggest scale the smoothing can make that fits the game's part of the screen
        val area = gameArea()
        val fit = minOf(area.width() / sw, area.height() / sh)
        J2me.platform = this
        J2me.screenW = sw
        J2me.screenH = sh
        J2me.scale = J2me.pickScale(maxOf(1, fit))
        J2me.touch = cfg.j2meTouch
        J2me.filter = intent.getIntExtra(EXTRA_FILTER, com.hcode91.pocketkiln.j2me.Scaler.FILTER_SCALEX)
        MidpCanvas.codeUp = keys.getValue("up"); MidpCanvas.codeDown = keys.getValue("down")
        MidpCanvas.codeLeft = keys.getValue("left"); MidpCanvas.codeRight = keys.getValue("right")
        MidpCanvas.codeFire = keys.getValue("ok")
        MidpCanvas.codeSoftLeft = keys.getValue("soft_left"); MidpCanvas.codeSoftRight = keys.getValue("soft_right")
        gameRect(sw * J2me.scale, sh * J2me.scale).let { controls.setGame(it.width(), it.bottom) }
        val cls = Runner.midletClass(manifest["MIDlet-1"])
        if (cls == null) { crashed(IllegalStateException("The .jar's manifest doesn't say which class starts the game.")); return }
        val loader = DexClassLoader(dexJar.path, codeCacheDir.path, null, classLoader)
        Runner.start(loader, cls) { _, e -> crashed(e) }
    }

    private fun crashed(e: Throwable) {
        val text = android.util.Log.getStackTraceString(e)
        runCatching { File(File(filesDir, "logs").apply { mkdirs() }, "crash.txt").writeText("J2ME game stopped:\n$text") }
        runOnUiThread {
            if (isFinishing) return@runOnUiThread
            AlertDialog.Builder(this).setTitle("The game stopped")
                .setMessage("${e.javaClass.simpleName}: ${e.message ?: ""}\n\nShare the log from PocketKiln's menu to show what happened.")
                .setPositiveButton("Close") { _, _ -> exit() }
                .setCancelable(false).show()
        }
    }

    // ---- the game's screen ----

    /** The part of the screen the game's picture may fill: all of it in landscape (the controls go either side);
     *  upright, the top, leaving at least 38% of the height below for the controls. */
    private fun gameArea(): Rect {
        val m = resources.displayMetrics
        val long = maxOf(m.widthPixels, m.heightPixels); val short = minOf(m.widthPixels, m.heightPixels)
        val vw = surface.width.takeIf { it > 0 } ?: if (landscape) long else short
        val vh = surface.height.takeIf { it > 0 } ?: if (landscape) short else long
        return if (landscape) Rect(0, 0, vw, vh) else Rect(0, 0, vw, (vh * 0.62f).toInt())
    }

    /** A finger on the game's screen (the controls' pixels, which are the window's): to the game's pixels, kept inside
     *  its screen (a finger that slides off stays at the edge). */
    private var lastTouch = 0 to 0
    private fun touchGame(type: Int, x: Float, y: Float) {
        if (!started) return
        val r = gameRect(J2me.screenW * J2me.scale, J2me.screenH * J2me.scale)
        if (type == 0 && !r.contains(x.toInt(), y.toInt())) return
        if (x >= 0) {
            val gx = ((x - r.left) * J2me.screenW / r.width()).toInt().coerceIn(0, J2me.screenW - 1)
            val gy = ((y - r.top) * J2me.screenH / r.height()).toInt().coerceIn(0, J2me.screenH - 1)
            lastTouch = gx to gy
        }
        J2me.pointer(type, lastTouch.first, lastTouch.second)
    }

    /** Where a w x h frame goes: as big as fits in the game's part of the screen, centred across (and down, in landscape). */
    private fun gameRect(w: Int, h: Int): Rect {
        val a = gameArea()
        val k = minOf(a.width().toFloat() / w, a.height().toFloat() / h)
        val dw = (w * k).toInt(); val dh = (h * k).toInt()
        val x = a.left + (a.width() - dw) / 2
        val y = if (landscape) a.top + (a.height() - dh) / 2 else a.top
        return Rect(x, y, x + dw, y + dh)
    }

    override fun present(pixels: IntArray, w: Int, h: Int) {
        synchronized(lock) {
            val f = frame?.takeIf { it.width == w && it.height == h } ?: Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888).also { frame = it }
            f.setPixels(pixels, 0, w, 0, 0, w, h)
            draw()
        }
    }

    private fun redraw() { synchronized(lock) { draw() } }

    private fun draw() {
        val h = holder ?: return
        val f = frame
        val c: Canvas = runCatching { h.lockHardwareCanvas() }.getOrNull() ?: return
        try {
            c.drawColor(Color.BLACK)
            if (f != null) {
                // whole multiples are drawn pixel for pixel; anything else is filtered
                paint.isFilterBitmap = true
                c.drawBitmap(f, null, gameRect(f.width, f.height), paint)
            }
        } finally {
            h.unlockCanvasAndPost(c)
        }
    }

    // ---- fonts and pictures for the runtime ----

    override fun decodeImage(data: ByteArray, off: Int, len: Int, size: IntArray): IntArray? {
        val o = BitmapFactory.Options().apply { inScaled = false; inPremultiplied = false; inPreferredConfig = Bitmap.Config.ARGB_8888 }
        val b = BitmapFactory.decodeByteArray(data, off, len, o) ?: return null
        size[0] = b.width; size[1] = b.height
        val px = IntArray(b.width * b.height)
        b.getPixels(px, 0, b.width, 0, 0, b.width, b.height)
        b.recycle()
        return px
    }

    private fun typeface(style: Int) = Typeface.create(Typeface.SANS_SERIF,
        (if (style and 1 != 0) Typeface.BOLD else 0) or (if (style and 2 != 0) Typeface.ITALIC else 0))

    private fun font(px: Int, style: Int) = synchronized(textPaint) {
        textPaint.typeface = typeface(style); textPaint.textSize = px.toFloat(); textPaint
    }

    override fun fontMetrics(px: Int, style: Int, out: IntArray) = synchronized(textPaint) {
        val m = font(px, style).fontMetrics
        out[0] = kotlin.math.ceil(-m.ascent).toInt(); out[1] = kotlin.math.ceil(m.descent).toInt()
    }

    override fun measureText(s: String, px: Int, style: Int): Float = synchronized(textPaint) { font(px, style).measureText(s) }

    override fun renderText(s: String, px: Int, style: Int, out: IntArray): ByteArray = synchronized(textPaint) {
        val p = font(px, style)
        val m = p.fontMetrics
        val asc = kotlin.math.ceil(-m.ascent).toInt()
        val w = maxOf(1, kotlin.math.ceil(p.measureText(s)).toInt() + 1)
        val h = maxOf(1, asc + kotlin.math.ceil(m.descent).toInt())
        val b = Bitmap.createBitmap(w, h, Bitmap.Config.ALPHA_8)
        p.color = Color.WHITE
        Canvas(b).drawText(s, 0f, asc.toFloat(), p)
        val bytes = ByteArray(w * h)
        val buf = java.nio.ByteBuffer.allocate(b.rowBytes * h)
        b.copyPixelsToBuffer(buf)
        val raw = buf.array()
        for (y in 0 until h) System.arraycopy(raw, y * b.rowBytes, bytes, y * w, w)
        b.recycle()
        out[0] = w; out[1] = h; out[2] = asc
        bytes
    }

    override fun saveDir(): File = saves
    override fun appProperty(key: String): String? = manifest[key]
    override fun exit() { runOnUiThread { exitNow() } }

    private fun exitNow() {
        controls.releaseAll()
        synchronized(sounds) { for (t in sounds.values) runCatching { t.stop(); t.release() }; sounds.clear() }
        runCatching { File(filesDir, RUNNING_FILE).delete() }
        finish()
        android.os.Process.killProcess(android.os.Process.myPid())
    }

    // ---- forms (a game's name entry...) ----

    private var formDialog: AlertDialog? = null

    override fun showForm(form: com.hcode91.pocketkiln.j2me.FormView) {
        runOnUiThread {
            formDialog?.dismiss()
            val pad = (16 * resources.displayMetrics.density).toInt()
            val box = android.widget.LinearLayout(this).apply { orientation = android.widget.LinearLayout.VERTICAL; setPadding(pad, pad / 2, pad, 0) }
            val edits = ArrayList<android.widget.EditText>()
            for (part in form.parts) when (part) {
                is com.hcode91.pocketkiln.j2me.FormView.Picture -> box.addView(android.widget.ImageView(this).apply {
                    setImageBitmap(Bitmap.createBitmap(part.argb, part.w, part.h, Bitmap.Config.ARGB_8888))
                    adjustViewBounds = true
                    scaleType = android.widget.ImageView.ScaleType.FIT_CENTER
                })
                is com.hcode91.pocketkiln.j2me.FormView.Text -> box.addView(android.widget.TextView(this).apply {
                    text = listOfNotNull(part.label, part.text).joinToString("\n")
                })
                is com.hcode91.pocketkiln.j2me.FormView.Field -> {
                    part.label?.let { l -> box.addView(android.widget.TextView(this).apply { text = l }) }
                    val e = android.widget.EditText(this).apply {
                        setText(part.text)
                        setSelection(text.length)
                        isSingleLine = true
                        filters = arrayOf(android.text.InputFilter.LengthFilter(maxOf(1, part.maxSize)))
                        inputType = when {
                            part.numeric() -> android.text.InputType.TYPE_CLASS_NUMBER
                            part.password() -> android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD
                            else -> android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS
                        }
                    }
                    edits.add(e); box.addView(e)
                }
            }
            var picked = false
            fun pick(i: Int) {
                if (picked) return
                picked = true
                form.done?.done(edits.map { it.text.toString() }.toTypedArray(), i)
            }
            val b = AlertDialog.Builder(this).setView(android.widget.ScrollView(this).apply { addView(box) }).setCancelable(false)
            form.title?.let { b.setTitle(it) }
            // a phone shows two soft keys: the first command, then the second (more go in a list on a phone; here, the third button)
            val labels = form.commands.ifEmpty { listOf("OK") }
            b.setPositiveButton(labels[0]) { _, _ -> pick(if (form.commands.isEmpty()) -1 else 0) }
            if (labels.size > 1) b.setNegativeButton(labels[1]) { _, _ -> pick(1) }
            if (labels.size > 2) b.setNeutralButton(labels[2]) { _, _ -> pick(2) }
            formDialog = b.create().apply {
                setOnDismissListener { hideSystemUi() }
                window?.setSoftInputMode(android.view.WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE)
                show()
            }
            edits.firstOrNull()?.requestFocus()
        }
    }

    override fun hideForm() { runOnUiThread { formDialog?.dismiss(); formDialog = null } }

    // ---- sound (Nokia's Sound class: tones and ringtones as PCM) ----

    private val sounds = HashMap<Int, android.media.AudioTrack>()

    override fun playSound(id: Int, pcm: ShortArray, rate: Int, loops: Int) {
        if (pcm.isEmpty()) return
        synchronized(sounds) {
            sounds.remove(id)?.let { runCatching { it.stop() }; it.release() }
            val t = android.media.AudioTrack.Builder()
                .setAudioAttributes(android.media.AudioAttributes.Builder().setUsage(android.media.AudioAttributes.USAGE_GAME)
                    .setContentType(android.media.AudioAttributes.CONTENT_TYPE_SONIFICATION).build())
                .setAudioFormat(android.media.AudioFormat.Builder().setEncoding(android.media.AudioFormat.ENCODING_PCM_16BIT)
                    .setSampleRate(rate).setChannelMask(android.media.AudioFormat.CHANNEL_OUT_MONO).build())
                .setTransferMode(android.media.AudioTrack.MODE_STATIC)
                .setBufferSizeInBytes(pcm.size * 2)
                .build()
            t.write(pcm, 0, pcm.size)
            // loops: how many times it plays (0 forever)
            if (loops != 1) t.setLoopPoints(0, pcm.size, if (loops == 0) -1 else loops - 1)
            t.play()
            sounds[id] = t
        }
    }

    override fun stopSound(id: Int) {
        synchronized(sounds) { sounds.remove(id)?.let { runCatching { it.stop() }; it.release() } }
        synchronized(media) { media.remove(id)?.let { runCatching { it.stop() }; it.release() } }
    }

    // ---- media the phone plays itself (MIDI music, MP3, AMR): Android's MediaPlayer, which has a MIDI synthesizer ----

    private val media = HashMap<Int, android.media.MediaPlayer>()
    private val mediaPausedByApp = HashSet<Int>()

    override fun playMedia(id: Int, data: ByteArray, type: String, loops: Int, volume: Int): Long {
        if (data.isEmpty()) return -1
        val ext = when {
            type.contains("midi") || type.contains("mid") -> "mid"
            type.contains("mpeg") || type.contains("mp3") -> "mp3"
            type.contains("amr") -> "amr"
            type.contains("wav") -> "wav"
            else -> "bin"
        }
        return runCatching {
            val f = java.io.File(cacheDir, "j2me_media_$id.$ext")
            f.writeBytes(data)
            val p = android.media.MediaPlayer()
            p.setAudioAttributes(android.media.AudioAttributes.Builder().setUsage(android.media.AudioAttributes.USAGE_GAME)
                .setContentType(android.media.AudioAttributes.CONTENT_TYPE_MUSIC).build())
            p.setDataSource(f.path)
            p.prepare()
            val v = volume.coerceIn(0, 100) / 100f
            p.setVolume(v, v)
            // loops: how many times it plays (0 forever)
            if (loops == 0) p.isLooping = true
            else if (loops > 1) {
                var left = loops - 1
                p.setOnCompletionListener { mp -> if (left-- > 0) { mp.seekTo(0); mp.start() } }
            }
            synchronized(media) {
                media.remove(id)?.let { runCatching { it.stop() }; it.release() }
                media[id] = p
            }
            p.start()
            p.duration.toLong().takeIf { it > 0 }?.times(1000) ?: -1L
        }.getOrElse {
            android.util.Log.w("PocketKiln", "J2ME: can't play $type media: $it")
            -1L
        }
    }

    override fun setVolume(id: Int, volume: Int) {
        val v = volume.coerceIn(0, 100) / 100f
        synchronized(media) { media[id]?.setVolume(v, v) }
    }

    // ---- keys ----

    private fun key(name: String, down: Boolean) {
        val code = keys[name] ?: return
        J2me.key(code, down)
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        val k = physical(keyCode, event) ?: return super.onKeyDown(keyCode, event)
        if (event.repeatCount == 0 && padHeld.add("k$keyCode")) key(k, true)
        return true
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        val k = physical(keyCode, event) ?: return super.onKeyUp(keyCode, event)
        if (padHeld.remove("k$keyCode")) key(k, false)
        return true
    }

    /** A controller button or keyboard key as the phone key it presses (see the game's buttons for the controller). */
    private fun physical(code: Int, e: KeyEvent): String? {
        val pad = when (code) {
            KeyEvent.KEYCODE_BUTTON_A -> "A"; KeyEvent.KEYCODE_BUTTON_B -> "B"; KeyEvent.KEYCODE_BUTTON_X -> "X"
            KeyEvent.KEYCODE_BUTTON_Y -> "Y"; KeyEvent.KEYCODE_BUTTON_L1 -> "LB"; KeyEvent.KEYCODE_BUTTON_R1 -> "RB"
            KeyEvent.KEYCODE_BUTTON_START -> "START"; KeyEvent.KEYCODE_BUTTON_SELECT -> "BACK"
            else -> null
        }
        if (pad != null) return cfg.j2meButtons.firstOrNull { it.pad == pad }?.key
        return when (code) {
            KeyEvent.KEYCODE_DPAD_UP -> "up"; KeyEvent.KEYCODE_DPAD_DOWN -> "down"
            KeyEvent.KEYCODE_DPAD_LEFT -> "left"; KeyEvent.KEYCODE_DPAD_RIGHT -> "right"
            KeyEvent.KEYCODE_DPAD_CENTER, KeyEvent.KEYCODE_ENTER -> "ok"
            in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9 -> ('0' + (code - KeyEvent.KEYCODE_0)).toString()
            KeyEvent.KEYCODE_STAR -> "*"; KeyEvent.KEYCODE_POUND -> "#"
            KeyEvent.KEYCODE_F1 -> "soft_left"; KeyEvent.KEYCODE_F2 -> "soft_right"
            else -> null
        }
    }

    // the left stick and the hat as the d-pad
    override fun onGenericMotionEvent(e: MotionEvent): Boolean {
        if (e.source and InputDevice.SOURCE_JOYSTICK != InputDevice.SOURCE_JOYSTICK || e.action != MotionEvent.ACTION_MOVE)
            return super.onGenericMotionEvent(e)
        val x = e.getAxisValue(MotionEvent.AXIS_X).let { if (kotlin.math.abs(it) > 0.5f) it else e.getAxisValue(MotionEvent.AXIS_HAT_X) }
        val y = e.getAxisValue(MotionEvent.AXIS_Y).let { if (kotlin.math.abs(it) > 0.5f) it else e.getAxisValue(MotionEvent.AXIS_HAT_Y) }
        stick("left", x < -0.5f); stick("right", x > 0.5f); stick("up", y < -0.5f); stick("down", y > 0.5f)
        return true
    }

    private fun stick(dir: String, on: Boolean) {
        if (on && padHeld.add("s$dir")) key(dir, true) else if (!on && padHeld.remove("s$dir")) key(dir, false)
    }

    // ---- life cycle ----

    private fun hideSystemUi() {
        window.insetsController?.let {
            it.hide(WindowInsets.Type.systemBars())
            it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    override fun onPause() {
        controls.releaseAll()
        for (k in padHeld.toList()) { val name = k.drop(1); if (k[0] == 's') key(name, false) }
        padHeld.clear()
        if (started) { Runner.paused(true); wasPaused = true }
        synchronized(media) { for ((id, p) in media) if (runCatching { p.isPlaying }.getOrDefault(false)) { p.pause(); mediaPausedByApp.add(id) } }
        super.onPause()
    }

    override fun onResume() {
        super.onResume()
        hideSystemUi()
        if (wasPaused) { wasPaused = false; Runner.paused(false) }
        synchronized(media) { for (id in mediaPausedByApp) media[id]?.let { runCatching { it.start() } }; mediaPausedByApp.clear() }
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        AlertDialog.Builder(this)
            .setTitle("Quit the game?")
            .setMessage("The game saves at its own save points; anything since the last one is lost.")
            .setPositiveButton("Quit") { _, _ -> Runner.stop(); exitNow() }
            .setNegativeButton("Back to the game", null)
            .setOnDismissListener { hideSystemUi() }
            .show()
    }

    companion object {
        const val EXTRA_GAME_ID = "gameId"
        const val EXTRA_DEX_JAR = "dexJar"
        const val EXTRA_SAVE_DIR = "saveDir"
        const val EXTRA_FILTER = "filter"
        const val EXTRA_LANDSCAPE = "landscape"
        const val RUNNING_FILE = "running_j2me"

        /** The phone keys' codes for a phone maker's key set. */
        fun keyCodes(set: String): Map<String, Int> {
            val m = HashMap<String, Int>()
            for (c in '0'..'9') m[c.toString()] = c.code
            m["*"] = 42; m["#"] = 35
            when (set) {
                "siemens" -> { m["up"] = -59; m["down"] = -60; m["left"] = -61; m["right"] = -62; m["ok"] = -26; m["soft_left"] = -1; m["soft_right"] = -4 }
                "motorola" -> { m["up"] = -1; m["down"] = -6; m["left"] = -2; m["right"] = -5; m["ok"] = -20; m["soft_left"] = -21; m["soft_right"] = -22 }
                else -> { m["up"] = -1; m["down"] = -2; m["left"] = -3; m["right"] = -4; m["ok"] = -5; m["soft_left"] = -6; m["soft_right"] = -7 }
            }
            return m
        }
    }
}
