package com.hcode91.pocketkiln

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.view.MotionEvent
import android.view.View
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min

/**
 * Touch controls made for phones rather than a drawn controller:
 *  - left half: a movement stick that appears wherever the thumb lands
 *  - right half: drag sideways to turn the camera (holds LB / RB, the Steam version's camera
 *    buttons; it ignores the triggers)
 *  - Jump (A), Action (B) and Whistle (Y) bottom right, a small Pause (Start) button top centre
 *  - on title screens, menus and movies (when the game says so): tap a menu item to pick it (anywhere
 *    else confirms, like A), swipe to move the menu cursor, two-finger tap to go back (B)
 * Reports XInput-style state (buttons, left stick) through onChange and keyboard keys through onKey.
 */
class TouchControls(
    context: Context,
    private val onChange: (buttons: Int, lx: Int, ly: Int) -> Unit,
    private val onKey: (vk: Int, down: Boolean) -> Unit,
) : View(context) {

    /** A pad button (bit) or, when vk != 0, a keyboard key. */
    private data class Btn(val bit: Int, val label: String, val vk: Int = 0, var cx: Float = 0f, var cy: Float = 0f, var r: Float = 0f)

    private val jump = Btn(0x1000, "JUMP")
    private val action = Btn(0x2000, "ACTION")
    private val whistle = Btn(0x8000, "WHISTLE")
    private val pause = Btn(0x0010, "II")
    private val buttons = listOf(jump, action, whistle, pause)
    private var keysDown = HashSet<Int>()
    private val held = HashMap<Int, Int>() // pointer id -> button bit

    // movement stick (floating)
    private var unit = 0f
    private var stickR = 0f
    private var stickPointer = -1
    private var stickOx = 0f
    private var stickOy = 0f
    private var stickX = 0f
    private var stickY = 0f

    // camera drag
    private var camPointer = -1
    private var camOx = 0f
    private var camX = 0f
    private var camY = 0f

    // menu gestures: a short A / B press or a stick flick, released after PULSE_MS
    private var menuPointer = -1
    private var menuOx = 0f
    private var menuOy = 0f
    private var menuDownAt = 0L
    private var menuSwiped = false
    private var menuFingers = 0
    private var menuMaxFingers = 0
    private var pulseBits = 0
    private var pulseLx = 0f
    private var pulseLy = 0f
    private val endPulse = Runnable { pulseBits = 0; pulseLx = 0f; pulseLy = 0f; report() }

    private fun pulse(bits: Int, lx: Float = 0f, ly: Float = 0f) {
        removeCallbacks(endPulse)
        pulseBits = bits; pulseLx = lx; pulseLy = ly
        report()
        postDelayed(endPulse, PULSE_MS)
    }

    private val ghost = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(35, 255, 255, 255) }
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(70, 255, 255, 255) }
    private val pressed = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(140, 255, 255, 255) }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(210, 255, 255, 255); textAlign = Paint.Align.CENTER; isFakeBoldText = true
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        unit = min(w, h) / 10f
        stickR = unit * 1.5f
        jump.apply { r = unit * 1.05f; cx = w - unit * 1.9f; cy = h - unit * 1.9f }
        action.apply { r = unit * 0.75f; cx = jump.cx - unit * 2.4f; cy = h - unit * 1.3f }
        whistle.apply { r = unit * 0.6f; cx = jump.cx - unit * 0.3f; cy = jump.cy - unit * 2.3f }
        pause.apply { r = unit * 0.5f; cx = w / 2f; cy = unit * 0.8f }
        text.textSize = unit * 0.38f
    }

    override fun onDraw(canvas: Canvas) {
        if (menuMode) {
            // no stick hint in menus: the whole screen is the control
        } else if (stickPointer >= 0) {
            canvas.drawCircle(stickOx, stickOy, stickR, fill)
            canvas.drawCircle(stickOx + stickX * stickR, stickOy + stickY * stickR, stickR * 0.42f, pressed)
        } else {
            // faint hint of where the stick lives until the thumb goes down
            canvas.drawCircle(unit * 2.6f, height - unit * 2.6f, stickR, ghost)
        }
        val mask = held.values.fold(0) { a, b -> a or b }
        for (b in buttons) {
            canvas.drawCircle(b.cx, b.cy, b.r, if (mask and b.bit != 0) pressed else fill)
            text.textSize = unit * (if (b.label.length > 5) 0.3f else 0.38f)
            canvas.drawText(b.label, b.cx, b.cy + text.textSize / 3, text)
        }
    }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        val i = e.actionIndex
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> press(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_MOVE -> for (k in 0 until e.pointerCount) move(e.getPointerId(k), e.getX(k), e.getY(k))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> release(e.getPointerId(i))
            MotionEvent.ACTION_CANCEL -> {
                held.clear(); stickPointer = -1; camPointer = -1; menuPointer = -1; menuFingers = 0
                stickX = 0f; stickY = 0f; camX = 0f; camY = 0f
            }
        }
        report()
        invalidate()
        return true
    }

    /** Whether the game is on a title screen, menu or movie; checked when a finger goes down and a few times a second. */
    private var menuMode = false

    // Keeps menuMode current while no finger is down, so the stick hint disappears in menus and
    // the stick and camera never take a touch meant for a menu.
    private val pollMode = object : Runnable {
        override fun run() {
            if (stickPointer < 0 && camPointer < 0 && menuPointer < 0) {
                val m = Kiln.inMenu() == 1
                if (m != menuMode) { menuMode = m; invalidate() }
            }
            postDelayed(this, 250)
        }
    }

    override fun onAttachedToWindow() { super.onAttachedToWindow(); post(pollMode) }
    override fun onDetachedFromWindow() { removeCallbacks(pollMode); removeCallbacks(endPulse); super.onDetachedFromWindow() }

    private fun press(id: Int, x: Float, y: Float) {
        for (b in buttons) if (hypot(x - b.cx, y - b.cy) < b.r * 1.25f) { held[id] = b.bit; return }
        if (stickPointer < 0 && camPointer < 0 && menuPointer < 0) menuMode = Kiln.inMenu() == 1
        if (menuMode) {
            menuFingers++
            if (menuPointer < 0) menuMaxFingers = 0
            menuMaxFingers = maxOf(menuMaxFingers, menuFingers)
            if (menuPointer < 0) {
                menuPointer = id; menuOx = x; menuOy = y; menuSwiped = false
                menuDownAt = android.os.SystemClock.uptimeMillis()
            }
            return
        }
        if (x < width / 2f) {
            if (stickPointer < 0) { stickPointer = id; stickOx = x; stickOy = y; stickX = 0f; stickY = 0f }
        } else if (camPointer < 0) {
            camPointer = id; camOx = x; camX = 0f; camY = 0f
        }
    }

    private fun move(id: Int, x: Float, y: Float) {
        if (id == menuPointer) {
            // each swipe step of about one stick-width flicks the stick once in that direction
            val dx = x - menuOx
            val dy = y - menuOy
            val step = unit * 0.9f
            if (hypot(dx, dy) > step) {
                menuSwiped = true
                if (abs(dx) > abs(dy)) pulse(0, if (dx > 0) 1f else -1f, 0f) else pulse(0, 0f, if (dy > 0) 1f else -1f)
                menuOx = x; menuOy = y
            }
            return
        }
        if (id == stickPointer) {
            var dx = (x - stickOx) / stickR
            var dy = (y - stickOy) / stickR
            val len = hypot(dx, dy)
            if (len > 1f) {
                dx /= len; dy /= len
                // let the stick follow a thumb that keeps going, so it never feels stuck at the edge
                stickOx = x - dx * stickR; stickOy = y - dy * stickR
            }
            stickX = dx; stickY = dy
        } else if (id == camPointer) {
            // sideways distance from where the finger went down sets the turning speed
            var dx = (x - camOx) / (unit * 1.5f)
            if (dx > 1f) { camOx = x - unit * 1.5f; dx = 1f }
            if (dx < -1f) { camOx = x + unit * 1.5f; dx = -1f }
            camX = if (abs(dx) < 0.25f) 0f else dx
        }
    }

    private fun release(id: Int) {
        if (menuMode && menuFingers > 0) {
            if (id == menuPointer) {
                val quick = android.os.SystemClock.uptimeMillis() - menuDownAt < TAP_MS
                if (!menuSwiped && quick) {
                    when {
                        menuMaxFingers >= 2 -> pulse(0x2000) // B
                        Kiln.menuTap(menuOx, menuOy) -> Unit  // on an item: the game is steered to it
                        else -> pulse(0x1000) // A
                    }
                }
                menuPointer = -1
            }
            menuFingers--
            if (menuFingers <= 0) { menuFingers = 0; menuPointer = -1 }
            held.remove(id)
            return
        }
        if (id == stickPointer) { stickPointer = -1; stickX = 0f; stickY = 0f }
        if (id == camPointer) { camPointer = -1; camX = 0f; camY = 0f }
        held.remove(id)
    }

    private fun report() {
        val mask = held.values.fold(0) { a, b -> a or b } or pulseBits
        val cam = (if (camX < 0f) 0x0100 else 0) or (if (camX > 0f) 0x0200 else 0) // LB left, RB right
        val sx = if (pulseLx != 0f || pulseLy != 0f) pulseLx else stickX
        val sy = if (pulseLx != 0f || pulseLy != 0f) pulseLy else stickY
        onChange((mask and 0xFFFF) or cam, (sx * 32767).toInt(), (-sy * 32767).toInt())
        val want = HashSet<Int>()
        for (b in buttons) if (b.vk != 0 && mask and b.bit != 0) want.add(b.vk)
        for (k in keysDown) if (k !in want) onKey(k, false)
        for (k in want) if (k !in keysDown) onKey(k, true)
        keysDown = want
    }

    private companion object {
        const val PULSE_MS = 150L
        const val TAP_MS = 350L
    }
}
