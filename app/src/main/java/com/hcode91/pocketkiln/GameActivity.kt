package com.hcode91.pocketkiln

import android.app.Activity
import android.os.Bundle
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
    private lateinit var controls: TouchControls

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val root = FrameLayout(this)
        val surface = SurfaceView(this)
        surface.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) = Kiln.setSurface(h.surface)
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) = Kiln.setSurface(h.surface)
            override fun surfaceDestroyed(h: SurfaceHolder) = Kiln.setSurface(null)
        })
        controls = TouchControls(this) { b, x, y, rx, _, lt, rt ->
            touchButtons = b; touchLx = x; touchLy = y; touchRx = rx; touchLt = lt; touchRt = rt; push()
        }
        root.addView(surface)
        root.addView(controls)
        setContentView(root)
        hideSystemUi()

        if (savedInstanceState == null && !started) {
            started = true
            val i = intent
            Kiln.startGame(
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
    override fun onPause() { Kiln.setPaused(true); super.onPause() }

    private fun push() {
        val lx = if (padLx != 0 || padLy != 0) padLx else touchLx
        val ly = if (padLx != 0 || padLy != 0) padLy else touchLy
        val rx = if (padRx != 0 || padRy != 0) padRx else touchRx
        Kiln.setPad(touchButtons or padButtons, lx, ly, rx, padRy, maxOf(padLt, touchLt), maxOf(padRt, touchRt))
    }

    // a controller hides the touch controls; touching the screen brings them back
    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        if (ev.actionMasked == MotionEvent.ACTION_DOWN && controls.visibility != View.VISIBLE) controls.visibility = View.VISIBLE
        return super.dispatchTouchEvent(ev)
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
        if (b != 0) { padButtons = padButtons or b; push(); return true }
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
            controls.visibility = View.GONE // a controller is in use: hide the touch overlay
            push()
            return true
        }
        return super.onGenericMotionEvent(e)
    }

    companion object {
        // the native game runs once per process
        private var started = false
    }
}
