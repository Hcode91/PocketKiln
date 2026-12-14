package com.hcode91.pocketkiln

import android.app.Activity
import android.app.AlertDialog
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.view.Gravity
import android.widget.TextView
import java.io.File
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.widget.FrameLayout

/** Runs a recompiled game full screen with touch controls and gamepad support. */
class GameActivity : Activity() {

    private var touchButtons = 0
    private var touchLx = 0
    private var touchLy = 0
    private var touchRy = 0
    private var touchRx = 0
    private var touchLt = 0
    private var touchRt = 0
    private var padButtons = 0
    private var padLx = 0
    private var padLy = 0
    private var padRx = 0
    private var padRy = 0
    private var padLt = 0
    private var padRt = 0
    private lateinit var controls: View
    private var cfg: GameConfig? = null
    private var saveDir: File? = null
    private var popup: Achievements.Popup? = null
    private var trophy: TextView? = null
    private var listOpen = false

    // Unlock pop-ups, and the Achievements button that shows while the game's pause menu is open
    private val tick = object : Runnable {
        override fun run() {
            val c = cfg
            if (c != null && c.achievements.isNotEmpty()) {
                while (true) {
                    val i = Kiln.pollAchievement()
                    if (i < 0) break
                    popup?.show(i)
                }
                trophy?.visibility = if (Kiln.isPaused() && !listOpen) View.VISIBLE else View.GONE
            }
            trophy?.postDelayed(this, 250)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val root = FrameLayout(this)
        val surface = SurfaceView(this)
        val limit60 = intent.getBooleanExtra("limit60", false)
        Kiln.setFrameLimit(if (limit60) 60 else 0)
        Kiln.setPerfFlags(intent.getIntExtra("perfFlags", 0))
        // with "Limit to 60 fps" the screen is asked to run at 60 Hz too, so the frames are evenly spaced
        fun rate(h: SurfaceHolder) {
            if (limit60 && android.os.Build.VERSION.SDK_INT >= 30)
                runCatching { h.surface.setFrameRate(60f, android.view.Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE) }
        }
        surface.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) { rate(h); Kiln.setSurface(h.surface) }
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) { rate(h); Kiln.setSurface(h.surface) }
            override fun surfaceDestroyed(h: SurfaceHolder) = Kiln.setSurface(null)
        })
        cfg = intent.getStringExtra("gameId")?.let { id -> GameCatalog.load(this).firstOrNull { it.id == id } }
        controls = if (cfg?.touchLayout == "fps") FpsControls(this, cfg?.fpsButtons ?: emptyList(), cfg?.fpsMore ?: emptyList(), cfg?.fpsGestures ?: emptyMap())
        else if (cfg?.touchLayout == "retail") RetailControls(this)
        else if (cfg?.touchLayout == "mouse") MouseControls(this)
        else if (cfg?.touchLayout == "action") ActionControls(this) { b, x, y, rx, ry, lt, rt ->
            touchButtons = b; touchLx = x; touchLy = y; touchRx = rx; touchRy = ry; touchLt = lt; touchRt = rt; push()
        }
        else if (cfg?.touchLayout == "pad") PadControls(this, cfg?.padButtons ?: emptyList(), null) { b, x, y, rx, ry, lt, rt ->
            touchButtons = b; touchLx = x; touchLy = y; touchRx = rx; touchRy = ry; touchLt = lt; touchRt = rt; push()
        }
        else if (cfg?.touchLayout == "racing") RacingControls(this) { b, x, y, ry -> touchButtons = b; touchLx = x; touchLy = y; touchRy = ry; push() }
        else TouchControls(this, { b, x, y -> touchButtons = b; touchLx = x; touchLy = y; push() },
            { vk, down -> Kiln.setKey(vk, down) }, cfg?.touchLayout ?: "sadx")
        root.addView(surface)
        root.addView(controls)
        saveDir = intent.getStringExtra("saveDir")?.let { File(it) }
        popup = cfg?.let { c ->
            Achievements.fetchIcons(this, c) {}  // so the first unlock pop-up already has its picture
            Achievements.Popup(root, c)
        }
        val d = resources.displayMetrics.density
        trophy = TextView(this).apply {
            text = "★  Achievements"
            setTextColor(Color.WHITE); textSize = 16f; setTypeface(typeface, Typeface.BOLD)
            background = GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, intArrayOf(Color.rgb(32, 110, 220), Color.rgb(10, 40, 130))).apply {
                cornerRadius = 22 * d
                setStroke((2.5f * d).toInt(), Color.rgb(236, 152, 0))
            }
            setPadding((18 * d).toInt(), (9 * d).toInt(), (18 * d).toInt(), (9 * d).toInt())
            visibility = View.GONE
            setOnClickListener {
                val c = cfg ?: return@setOnClickListener
                val s = saveDir ?: return@setOnClickListener
                listOpen = true
                visibility = View.GONE
                Achievements.showList(this@GameActivity, c, s) { listOpen = false; hideSystemUi() }
            }
        }
        root.addView(trophy, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT).apply {
            gravity = Gravity.TOP or Gravity.END
            topMargin = (16 * d).toInt(); rightMargin = (24 * d).toInt()
        })
        trophy?.post(tick)
        setContentView(root)
        hideSystemUi()

        if (savedInstanceState == null && !started) {
            started = true
            val i = intent
            // which game this process runs, for the library (another process)
            runCatching { File(filesDir, RUNNING_FILE).writeText("${i.getStringExtra("gameId") ?: ""}\n${android.os.Process.myPid()}\n") }
            val win64 = i.getBooleanExtra("win64", false)
            cfg?.achievements?.takeIf { it.isNotEmpty() && it.all { a -> a.api.isNotEmpty() } }?.let { list ->
                val names = list.map { it.api }.toTypedArray()
                if (win64) Kiln.setAchievements64(names) else Kiln.setAchievements(names)
            }
            cfg?.takeIf { win64 && it.touchLayout == "native" && (it.touchPrompts.isNotEmpty() || it.controlsScreen.isNotEmpty()) }?.let { c ->
                Kiln.setTouchUi64(c.touchPrompts.toTypedArray(), c.controlsScreen, c.controls.map { "${it.first}\t${it.second}" }.toTypedArray())
                setTouchMode(true)
            }
            if (win64) Kiln.startGame64(
                i.getStringExtra("lib")!!, i.getStringExtra("exe")!!, i.getStringExtra("gameDir")!!,
                i.getStringExtra("saveDir")!!, i.getStringExtra("logDir") ?: "", (cfg?.modules ?: emptyList()).toTypedArray(),
            ) else Kiln.startGame(
                i.getStringExtra("lib")!!, i.getStringExtra("exe")!!, i.getStringExtra("gameDir")!!,
                i.getStringExtra("saveDir")!!, i.getStringExtra("config") ?: "",
                i.getStringExtra("logDir") ?: "",
                i.getStringExtra("cheats") ?: "", i.getBooleanExtra("perfOverlay", true),
            )
        }
    }

    private fun hideSystemUi() {
        window.insetsController?.let {
            it.hide(WindowInsets.Type.systemBars())
            it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    override fun onResume() { super.onResume(); Kiln.setPaused(false); hideSystemUi() }

    // The back gesture asks whether to quit. With touch on the game itself there's no Pause button, so there the first
    // back opens the game's pause menu and a second one within 2 seconds asks whether to quit.
    private var lastBack = 0L
    private var quitting = false
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        if (quitting) return
        val now = android.os.SystemClock.uptimeMillis()
        if (cfg?.touchLayout == "native" && now - lastBack > 2000) {
            lastBack = now
            (controls as TouchControls).pause()
            return
        }
        lastBack = 0L
        AlertDialog.Builder(this)
            .setTitle("Quit the game?")
            .setPositiveButton("Quit") { _, _ -> quitGame() }
            .setNegativeButton("Back to the game", null)
            .setNeutralButton("Capture a frame") { _, _ -> captureFrame() }
            .setOnDismissListener { hideSystemUi() }
            .show()
    }

    // For finding graphics problems: the game's next frame is recorded draw by draw (a log, a small picture of each
    // step and the shaders as this phone compiled them), then zipped and offered to share. Direct3D 10 games only.
    private var capturing = false
    private fun captureFrame() {
        if (capturing) return
        capturing = true
        val dir = File(File(filesDir, "logs"), "capture")
        dir.deleteRecursively()
        Kiln.captureFrame(dir.path)
        android.widget.Toast.makeText(this, "Capturing a frame…", android.widget.Toast.LENGTH_SHORT).show()
        Thread {
            val done = File(dir, "done.txt")
            val until = android.os.SystemClock.uptimeMillis() + 60_000
            while (!done.exists() && android.os.SystemClock.uptimeMillis() < until) Thread.sleep(250)
            if (!done.exists()) {
                runOnUiThread {
                    capturing = false
                    android.widget.Toast.makeText(this, "Couldn't capture a frame (only Direct3D 10 games can be)", android.widget.Toast.LENGTH_LONG).show()
                }
                return@Thread
            }
            val stamp = java.text.SimpleDateFormat("yyyyMMdd-HHmmss", java.util.Locale.UK).format(java.util.Date())
            val outDir = File(cacheDir, "share").apply { mkdirs() }
            outDir.listFiles()?.filter { it.name.startsWith("PocketKiln-capture-") }?.forEach { it.delete() }
            val zip = File(outDir, "PocketKiln-capture-$stamp.zip")
            val ok = runCatching {
                java.util.zip.ZipOutputStream(zip.outputStream().buffered()).use { z ->
                    dir.listFiles()?.sortedBy { it.name }?.forEach { f ->
                        z.putNextEntry(java.util.zip.ZipEntry(f.name))
                        f.inputStream().use { it.copyTo(z) }
                        z.closeEntry()
                    }
                }
            }.isSuccess
            runOnUiThread {
                capturing = false
                if (!ok) {
                    android.widget.Toast.makeText(this, "Couldn't zip the capture", android.widget.Toast.LENGTH_LONG).show()
                    return@runOnUiThread
                }
                val uri = androidx.core.content.FileProvider.getUriForFile(this, "$packageName.logs", zip)
                val send = android.content.Intent(android.content.Intent.ACTION_SEND).apply {
                    type = "application/zip"
                    putExtra(android.content.Intent.EXTRA_STREAM, uri)
                    putExtra(android.content.Intent.EXTRA_SUBJECT, zip.name)
                    clipData = android.content.ClipData.newRawUri(zip.name, uri)
                    addFlags(android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION)
                }
                startActivity(android.content.Intent.createChooser(send, "Share the frame capture"))
            }
        }.start()
    }

    // The game is asked to quit, as closing its window does on a PC, so it can save. Many games never finish
    // shutting down here, so after 3 seconds the game's process (its own) ends either way and frees its memory.
    private fun quitGame() {
        if (quitting) return
        quitting = true
        val d = resources.displayMetrics.density
        (window.decorView as? FrameLayout)?.addView(TextView(this).apply {
            text = "Quitting…"
            setTextColor(Color.WHITE); textSize = 18f
            setBackgroundColor(Color.argb(200, 0, 0, 0))
            gravity = Gravity.CENTER
            setPadding(0, (8 * d).toInt(), 0, (8 * d).toInt())
        }, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        Kiln.quit()
        window.decorView.postDelayed({
            runCatching { File(filesDir, RUNNING_FILE).delete() }
            finish()
            android.os.Process.killProcess(android.os.Process.myPid())
        }, 3000)
    }
    override fun onPause() {
        (controls as? RetailControls)?.reset()
        Kiln.setPaused(true)
        super.onPause()
    }

    private fun push() {
        val lx = if (padLx != 0 || padLy != 0) padLx else touchLx
        val ly = if (padLx != 0 || padLy != 0) padLy else touchLy
        val rx = if (padRx != 0 || padRy != 0) padRx else touchRx
        val ry = if (padRx != 0 || padRy != 0) padRy else touchRy
        Kiln.setPad(touchButtons or padButtons, lx, ly, rx, ry, maxOf(padLt, touchLt), maxOf(padRt, touchRt))
    }

    // a controller hides the touch controls; touching the screen brings them back
    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        if (ev.actionMasked == MotionEvent.ACTION_DOWN && controls.visibility != View.VISIBLE) controls.visibility = View.VISIBLE
        if (ev.actionMasked == MotionEvent.ACTION_DOWN) setTouchMode(true)
        return super.dispatchTouchEvent(ev)
    }

    // 64-bit games: the game's button prompts show as touch while the player is on touch, as buttons on a controller
    private var touchMode: Boolean? = null
    private fun setTouchMode(on: Boolean) {
        if (touchMode == on || intent?.getBooleanExtra("win64", false) != true) return
        touchMode = on
        Kiln.setTouchMode64(on)
    }

    // ---- physical controllers ----
    private fun bitFor(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_BUTTON_A -> 0x1000
        KeyEvent.KEYCODE_BUTTON_B -> 0x2000
        KeyEvent.KEYCODE_BUTTON_X -> 0x4000
        KeyEvent.KEYCODE_BUTTON_Y -> 0x8000
        KeyEvent.KEYCODE_BUTTON_START -> 0x0010
        KeyEvent.KEYCODE_BUTTON_SELECT -> 0x0020
        KeyEvent.KEYCODE_BUTTON_L1 -> 0x0100
        KeyEvent.KEYCODE_BUTTON_R1 -> 0x0200
        KeyEvent.KEYCODE_BUTTON_THUMBL -> 0x0040
        KeyEvent.KEYCODE_BUTTON_THUMBR -> 0x0080
        KeyEvent.KEYCODE_DPAD_UP -> 0x0001
        KeyEvent.KEYCODE_DPAD_DOWN -> 0x0002
        KeyEvent.KEYCODE_DPAD_LEFT -> 0x0004
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0x0008
        else -> 0
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        val b = bitFor(keyCode)
        if (b != 0) { padButtons = padButtons or b; push(); setTouchMode(false); return true }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        val b = bitFor(keyCode)
        if (b != 0) { padButtons = padButtons and b.inv(); push(); return true }
        return super.onKeyUp(keyCode, event)
    }

    override fun onGenericMotionEvent(e: MotionEvent): Boolean {
        if (e.source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK && e.action == MotionEvent.ACTION_MOVE) {
            fun ax(a: Int) = e.getAxisValue(a)
            padLx = (ax(MotionEvent.AXIS_X) * 32767).toInt()
            padLy = (-ax(MotionEvent.AXIS_Y) * 32767).toInt()
            padRx = (ax(MotionEvent.AXIS_Z) * 32767).toInt()
            padRy = (-ax(MotionEvent.AXIS_RZ) * 32767).toInt()
            padLt = (maxOf(ax(MotionEvent.AXIS_LTRIGGER), ax(MotionEvent.AXIS_BRAKE)) * 255).toInt()
            padRt = (maxOf(ax(MotionEvent.AXIS_RTRIGGER), ax(MotionEvent.AXIS_GAS)) * 255).toInt()
            val hx = ax(MotionEvent.AXIS_HAT_X)
            val hy = ax(MotionEvent.AXIS_HAT_Y)
            padButtons = (padButtons and 0x000F.inv()) or
                (if (hy < -0.5f) 0x0001 else 0) or (if (hy > 0.5f) 0x0002 else 0) or
                (if (hx < -0.5f) 0x0004 else 0) or (if (hx > 0.5f) 0x0008 else 0)
            if (controls.visibility == View.VISIBLE) (controls as? RetailControls)?.reset()
            controls.visibility = View.GONE // a controller is in use: hide the touch overlay
            push()
            setTouchMode(false)
            return true
        }
        return super.onGenericMotionEvent(e)
    }

    companion object {
        // the native game runs once per process
        private var started = false
        /** In the app's files: the id of the game running in the game process, and that process's pid. */
        const val RUNNING_FILE = "running_game"
    }
}
