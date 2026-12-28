package com.hcode91.pocketkiln

import android.app.Activity
import android.os.Bundle
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.FrameLayout
import java.io.File
import kotlin.math.roundToInt

/** A PS3 game built on this phone (GameBuilder.buildPs3), on a SurfaceView, in a process of its own. The game runs on
 * the PS3 player (libkilnps3.so: kiln/runtimeppc), which shows each frame the game flips (1280x720) scaled to the
 * screen. Controls: the DualShock 3's buttons on screen (PadControls with the PlayStation symbols: the left stick
 * under the left thumb, a swipe on the right half for the right stick) and any controller. */
class Ps3GameActivity : Activity(), SurfaceHolder.Callback {
    private external fun nativeStart(library: String, eboot: String, game: String, save: String, log: String)
    private external fun nativeSurface(surface: android.view.Surface?)
    private external fun nativePause(paused: Boolean)
    private external fun nativePollTrophy(): Int
    private external fun nativePad(buttons: Int, lx: Int, ly: Int, rx: Int, ry: Int)

    private var started = false
    private var pad: PadControls? = null

    /** Back: the pause menu (the game waits while it, or the on-screen controls' editing, is up). */
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        val p = pad ?: return finish()
        if (started) nativePause(true)
        val closed = { if (started) nativePause(false); hideBars() }
        val c = cfg?.takeIf { it.achievements.isNotEmpty() }
        val save = intent.getStringExtra("save")
        val trophies = if (c == null || save == null) null else "Trophies" to { Achievements.showList(this, c, File(save), closed) }
        p.pauseMenu(this, quit = { finish() }, extra = trophies, closed = closed)
    }
    private lateinit var view: SurfaceView

    // the game's trophies: a pop-up as each is unlocked
    private var cfg: GameConfig? = null
    private var popup: Achievements.Popup? = null
    private val tick = object : Runnable {
        override fun run() {
            if (started) while (true) { val i = nativePollTrophy(); if (i < 0) break; popup?.show(i) }
            view.postDelayed(this, 250)
        }
    }

    // the on-screen pad's state and a controller's, combined
    private var touchButtons = 0
    private var touchSticks = intArrayOf(128, 128, 128, 128)
    private var padButtons = 0
    private var padSticks = intArrayOf(128, 128, 128, 128)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        System.loadLibrary("kilnps3")
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        window.attributes.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        view = SurfaceView(this)
        view.holder.addCallback(this)
        // (the game's own layout if its config has one, else the DualShock 3's buttons)
        val touch = TouchPad.parse(intent.getStringExtra("touchPad"))
        val pad = PadControls(this, touch?.buttons ?: BUTTONS, stick = true, camera = true, cameraDead = 0.44f, touch = touch) { b, lx, ly, rx, ry, _, _ ->
            touchButtons = ps3Bits(b)
            touchSticks = intArrayOf(stick(lx), stick(-ly), stick(rx), stick(-ry))
            sendPad()
        }
        // (what the player has moved in one layout doesn't fit the other: each keeps its own)
        pad.layoutKey = intent.getStringExtra("save")?.let { if (touch != null) "$it#touch${touch.rev}" else it }
        this.pad = pad
        val root = FrameLayout(this).apply {
            setBackgroundColor(android.graphics.Color.BLACK)
            addView(view, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT, android.view.Gravity.CENTER))
            addView(pad, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        }
        // the picture keeps the PS3's 16:9, centred
        root.addOnLayoutChangeListener { _, l, t, r, b, _, _, _, _ ->
            val w = r - l; val h = b - t
            if (w <= 0 || h <= 0) return@addOnLayoutChangeListener
            val pw = minOf(w, h * 16 / 9); val ph = pw * 9 / 16
            val lp = view.layoutParams as FrameLayout.LayoutParams
            if (lp.width != pw || lp.height != ph) {
                lp.width = pw; lp.height = ph
                view.post { view.layoutParams = lp }
            }
        }
        setContentView(root)
        cfg = intent.getStringExtra("gameId")?.let { id -> GameCatalog.load(this).firstOrNull { it.id == id } }
        popup = cfg?.let { Achievements.Popup(root, it) }
        view.post(tick)
        hideBars()
    }

    private fun hideBars() {
        window.insetsController?.let {
            it.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
            it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideBars()
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        nativeSurface(holder.surface)
        if (!started) {
            started = true
            val logDir = File(intent.getStringExtra("logDir") ?: filesDir.path).apply { mkdirs() }
            nativeStart(intent.getStringExtra("library")!!, intent.getStringExtra("eboot")!!, intent.getStringExtra("game")!!,
                intent.getStringExtra("save")!!, File(logDir, "game.log").path)
        }
    }
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = nativeSurface(holder.surface)
    override fun surfaceDestroyed(holder: SurfaceHolder) = nativeSurface(null)

    override fun onPause() { super.onPause(); if (started) nativePause(true) }
    override fun onResume() { super.onResume(); if (started) nativePause(false) }

    // ---------------------------------------------------------------- controllers
    private fun sendPad() {
        val s = IntArray(4) { if (padSticks[it] != 128) padSticks[it] else touchSticks[it] }
        nativePad(touchButtons or padButtons, s[0], s[1], s[2], s[3])
    }

    private fun isPad(e: KeyEvent) = e.source and (InputDevice.SOURCE_GAMEPAD or InputDevice.SOURCE_JOYSTICK or InputDevice.SOURCE_DPAD) != 0

    override fun dispatchKeyEvent(e: KeyEvent): Boolean {
        val bit = KEYS[e.keyCode]
        if (bit == null || !isPad(e)) return super.dispatchKeyEvent(e)
        if (e.action == KeyEvent.ACTION_DOWN) padButtons = padButtons or bit
        else if (e.action == KeyEvent.ACTION_UP) padButtons = padButtons and bit.inv()
        sendPad()
        return true
    }

    override fun onGenericMotionEvent(e: MotionEvent): Boolean {
        if (e.source and InputDevice.SOURCE_JOYSTICK == 0 || e.action != MotionEvent.ACTION_MOVE) return super.onGenericMotionEvent(e)
        fun axis(a: Int) = (128 + e.getAxisValue(a) * 127f).roundToInt().coerceIn(0, 255)
        padSticks = intArrayOf(axis(MotionEvent.AXIS_X), axis(MotionEvent.AXIS_Y), axis(MotionEvent.AXIS_Z), axis(MotionEvent.AXIS_RZ))
        // a d-pad reported as a hat, and the triggers as L2 / R2
        val hx = e.getAxisValue(MotionEvent.AXIS_HAT_X); val hy = e.getAxisValue(MotionEvent.AXIS_HAT_Y)
        var b = padButtons and (UP or DOWN or LEFT or RIGHT or L2 or R2).inv()
        if (hx < -0.5f) b = b or LEFT else if (hx > 0.5f) b = b or RIGHT
        if (hy < -0.5f) b = b or UP else if (hy > 0.5f) b = b or DOWN
        if (e.getAxisValue(MotionEvent.AXIS_LTRIGGER) > 0.5f || e.getAxisValue(MotionEvent.AXIS_BRAKE) > 0.5f) b = b or L2
        if (e.getAxisValue(MotionEvent.AXIS_RTRIGGER) > 0.5f || e.getAxisValue(MotionEvent.AXIS_GAS) > 0.5f) b = b or R2
        padButtons = b
        sendPad()
        return true
    }

    companion object {
        // CELL_PAD buttons: digital1 (high byte) | digital2 (low byte)
        const val SELECT = 0x0100; const val L3 = 0x0200; const val R3 = 0x0400; const val START = 0x0800
        const val UP = 0x1000; const val RIGHT = 0x2000; const val DOWN = 0x4000; const val LEFT = 0x8000
        const val L2 = 0x0001; const val R2 = 0x0002; const val L1 = 0x0004; const val R1 = 0x0008
        const val TRIANGLE = 0x0010; const val CIRCLE = 0x0020; const val CROSS = 0x0040; const val SQUARE = 0x0080

        /** The DualShock 3's buttons on screen, where an Xbox pad has them (PadControls): Cross bottom, Circle right,
         *  Square left, Triangle top; L1 / R1 and L2 / R2 above them; Start and Select at the top; L3 and R3; the d-pad. */
        private val BUTTONS = listOf(
            GameConfig.PadButton("Cross", "A", "ps_cross"),
            GameConfig.PadButton("Circle", "B", "ps_circle"),
            GameConfig.PadButton("Square", "X", "ps_square"),
            GameConfig.PadButton("Triangle", "Y", "ps_triangle"),
            GameConfig.PadButton("L1", "LB", ""),
            GameConfig.PadButton("R1", "RB", ""),
            GameConfig.PadButton("L2", "LT", ""),
            GameConfig.PadButton("R2", "RT", ""),
            GameConfig.PadButton("L3", "LS", ""),
            GameConfig.PadButton("R3", "RS", ""),
            GameConfig.PadButton("Start", "START", ""),
            GameConfig.PadButton("Select", "BACK", ""),
            // the d-pad, a small cross above the stick (the editor moves it, or takes it off)
            GameConfig.PadButton("\u25B2", "UP", ""),
            GameConfig.PadButton("\u25BC", "DOWN", ""),
            GameConfig.PadButton("\u25C0", "LEFT", ""),
            GameConfig.PadButton("\u25B6", "RIGHT", ""))

        /** PadControls' (Xbox) bits as the PS3's */
        private fun ps3Bits(b: Int): Int {
            var v = 0
            if (b and PadControls.UP != 0) v = v or UP
            if (b and PadControls.DOWN != 0) v = v or DOWN
            if (b and PadControls.LEFT != 0) v = v or LEFT
            if (b and PadControls.RIGHT != 0) v = v or RIGHT
            if (b and 0x0010 != 0) v = v or START
            if (b and 0x0020 != 0) v = v or SELECT
            if (b and 0x0040 != 0) v = v or L3
            if (b and 0x0080 != 0) v = v or R3
            if (b and 0x0100 != 0) v = v or L1
            if (b and 0x0200 != 0) v = v or R1
            if (b and PadControls.LT_BIT != 0) v = v or L2
            if (b and PadControls.RT_BIT != 0) v = v or R2
            if (b and 0x1000 != 0) v = v or CROSS
            if (b and 0x2000 != 0) v = v or CIRCLE
            if (b and 0x4000 != 0) v = v or SQUARE
            if (b and 0x8000 != 0) v = v or TRIANGLE
            return v
        }
        /** -32767..32767 (Xbox) as 0..255 */
        private fun stick(v: Int) = (128 + v * 127 / 32767).coerceIn(0, 255)

        /** a controller's buttons: where they are on an Xbox-style pad, as the PS3's */
        private val KEYS = mapOf(
            KeyEvent.KEYCODE_BUTTON_A to CROSS, KeyEvent.KEYCODE_BUTTON_B to CIRCLE,
            KeyEvent.KEYCODE_BUTTON_X to SQUARE, KeyEvent.KEYCODE_BUTTON_Y to TRIANGLE,
            KeyEvent.KEYCODE_BUTTON_L1 to L1, KeyEvent.KEYCODE_BUTTON_R1 to R1,
            KeyEvent.KEYCODE_BUTTON_L2 to L2, KeyEvent.KEYCODE_BUTTON_R2 to R2,
            KeyEvent.KEYCODE_BUTTON_THUMBL to L3, KeyEvent.KEYCODE_BUTTON_THUMBR to R3,
            KeyEvent.KEYCODE_BUTTON_START to START, KeyEvent.KEYCODE_BUTTON_SELECT to SELECT,
            KeyEvent.KEYCODE_DPAD_UP to UP, KeyEvent.KEYCODE_DPAD_DOWN to DOWN,
            KeyEvent.KEYCODE_DPAD_LEFT to LEFT, KeyEvent.KEYCODE_DPAD_RIGHT to RIGHT)
    }
}
