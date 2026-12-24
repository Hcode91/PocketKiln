package com.hcode91.pocketkiln

import android.app.Activity
import android.os.Bundle
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.FrameLayout
import java.io.File
import kotlin.math.roundToInt

/** A PS Vita game built on this phone (GameBuilder.buildVita), on a SurfaceView, in a process of its own. The game
 * runs on the PS Vita player (libkilnvita.so, vita/runtime), which draws the Vita's 960x544 picture in the middle of
 * the screen. Controls: the game's buttons on screen (PadControls, with the Vita's symbols) and any controller;
 * a touch on the picture away from the buttons is the Vita's touch screen. */
class VitaGameActivity : Activity(), SurfaceHolder.Callback {
    private external fun nativeStart(library: String, eboot: String, game: String, save: String, log: String, renderer: String)
    private external fun nativeSurface(surface: Surface?)
    private external fun nativePause(paused: Boolean)
    private external fun nativePad(buttons: Int, lx: Int, ly: Int, rx: Int, ry: Int)
    private external fun nativeTouches(ids: IntArray, xs: FloatArray, ys: FloatArray, n: Int)

    private var started = false
    private var pad: PadControls? = null

    /** Back: the pause menu (the game waits while it, or the on-screen controls' editing, is up). */
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        val p = pad ?: return finish()
        if (started) nativePause(true)
        p.pauseMenu(this, quit = { finish() }, closed = { if (started) nativePause(false); hideBars() })
    }
    private lateinit var view: SurfaceView

    // the on-screen pad's state and a controller's, combined
    private var touchButtons = 0; private var touchLx = 128; private var touchLy = 128
    private var padButtons = 0
    private var padSticks = intArrayOf(128, 128, 128, 128)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        System.loadLibrary("kilnvita")
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        window.attributes.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        view = SurfaceView(this)
        view.holder.addCallback(this)
        view.setOnTouchListener { _, e -> touchScreen(e); true }
        val pad = PadControls(this, BUTTONS) { b, lx, ly, _, _, _, _ ->
            touchButtons = vitaBits(b)
            touchLx = stick(lx); touchLy = stick(-ly)
            sendPad()
        }
        // a touch that starts off the buttons is the Vita's screen, except at the bottom left, where the d-pad /
        // left stick appears under the thumb
        pad.passThrough = { x, y -> !(x < pad.width * 0.22f && y > pad.height * 0.4f) }
        pad.layoutKey = intent.getStringExtra("save")
        this.pad = pad
        setContentView(FrameLayout(this).apply {
            addView(view, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
            addView(pad, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        })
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
                intent.getStringExtra("save")!!, File(logDir, "game.log").path, intent.getStringExtra("renderer") ?: "opengl")
        }
    }
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = nativeSurface(holder.surface)
    override fun surfaceDestroyed(holder: SurfaceHolder) = nativeSurface(null)

    override fun onPause() { super.onPause(); if (started) nativePause(true) }
    override fun onResume() { super.onResume(); if (started) nativePause(false) }

    // ---------------------------------------------------------------- the touch screen
    private fun touchScreen(e: MotionEvent) {
        val n = e.pointerCount
        val ids = IntArray(n); val xs = FloatArray(n); val ys = FloatArray(n)
        var k = 0
        val lifted = if (e.actionMasked == MotionEvent.ACTION_POINTER_UP) e.actionIndex else -1
        if (e.actionMasked != MotionEvent.ACTION_UP && e.actionMasked != MotionEvent.ACTION_CANCEL) {
            for (i in 0 until n) {
                if (i == lifted) continue
                ids[k] = e.getPointerId(i); xs[k] = e.getX(i); ys[k] = e.getY(i); k++
            }
        }
        nativeTouches(ids, xs, ys, k)
    }

    // ---------------------------------------------------------------- controllers
    private fun sendPad() {
        val sticks = padSticks
        val lx = if (sticks[0] != 128) sticks[0] else touchLx
        val ly = if (sticks[1] != 128) sticks[1] else touchLy
        nativePad(touchButtons or padButtons, lx, ly, sticks[2], sticks[3])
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
        // a d-pad reported as a hat
        val hx = e.getAxisValue(MotionEvent.AXIS_HAT_X); val hy = e.getAxisValue(MotionEvent.AXIS_HAT_Y)
        var hat = 0
        if (hx < -0.5f) hat = hat or LEFT else if (hx > 0.5f) hat = hat or RIGHT
        if (hy < -0.5f) hat = hat or UP else if (hy > 0.5f) hat = hat or DOWN
        padButtons = (padButtons and (UP or DOWN or LEFT or RIGHT).inv()) or hat
        // L2 / R2 as the Vita's L and R too
        if (e.getAxisValue(MotionEvent.AXIS_LTRIGGER) > 0.5f) padButtons = padButtons or L
        if (e.getAxisValue(MotionEvent.AXIS_RTRIGGER) > 0.5f) padButtons = padButtons or R
        sendPad()
        return true
    }

    companion object {
        // SCE_CTRL_* bits
        const val SELECT = 0x0001; const val START = 0x0008
        const val UP = 0x0010; const val RIGHT = 0x0020; const val DOWN = 0x0040; const val LEFT = 0x0080
        const val L = 0x0100; const val R = 0x0200
        const val TRIANGLE = 0x1000; const val CIRCLE = 0x2000; const val CROSS = 0x4000; const val SQUARE = 0x8000

        /** The Vita's buttons on screen, where an Xbox pad has them (PadControls): Cross bottom, Circle right,
         *  Square left, Triangle top, L and R above them, Start and Select at the top. */
        private val BUTTONS = listOf(
            GameConfig.PadButton("Cross", "A", "ps_cross"),
            GameConfig.PadButton("Circle", "B", "ps_circle"),
            GameConfig.PadButton("Square", "X", "ps_square"),
            GameConfig.PadButton("Triangle", "Y", "ps_triangle"),
            GameConfig.PadButton("L", "LB", ""),
            GameConfig.PadButton("R", "RB", ""),
            GameConfig.PadButton("Start", "START", ""),
            GameConfig.PadButton("Select", "BACK", ""))

        /** PadControls' (Xbox) bits as the Vita's */
        private fun vitaBits(b: Int): Int {
            var v = 0
            if (b and PadControls.UP != 0) v = v or UP
            if (b and PadControls.DOWN != 0) v = v or DOWN
            if (b and PadControls.LEFT != 0) v = v or LEFT
            if (b and PadControls.RIGHT != 0) v = v or RIGHT
            if (b and 0x0010 != 0) v = v or START
            if (b and 0x0020 != 0) v = v or SELECT
            if (b and 0x0100 != 0) v = v or L
            if (b and 0x0200 != 0) v = v or R
            if (b and 0x1000 != 0) v = v or CROSS
            if (b and 0x2000 != 0) v = v or CIRCLE
            if (b and 0x4000 != 0) v = v or SQUARE
            if (b and 0x8000 != 0) v = v or TRIANGLE
            return v
        }
        /** -32767..32767 (Xbox) as 0..255 */
        private fun stick(v: Int) = (128 + v * 127 / 32767).coerceIn(0, 255)

        /** a controller's buttons: where they are on an Xbox-style pad, as the Vita's */
        private val KEYS = mapOf(
            KeyEvent.KEYCODE_BUTTON_A to CROSS, KeyEvent.KEYCODE_BUTTON_B to CIRCLE,
            KeyEvent.KEYCODE_BUTTON_X to SQUARE, KeyEvent.KEYCODE_BUTTON_Y to TRIANGLE,
            KeyEvent.KEYCODE_BUTTON_L1 to L, KeyEvent.KEYCODE_BUTTON_R1 to R,
            KeyEvent.KEYCODE_BUTTON_L2 to L, KeyEvent.KEYCODE_BUTTON_R2 to R,
            KeyEvent.KEYCODE_BUTTON_START to START, KeyEvent.KEYCODE_BUTTON_SELECT to SELECT,
            KeyEvent.KEYCODE_DPAD_UP to UP, KeyEvent.KEYCODE_DPAD_DOWN to DOWN,
            KeyEvent.KEYCODE_DPAD_LEFT to LEFT, KeyEvent.KEYCODE_DPAD_RIGHT to RIGHT)
    }
}
