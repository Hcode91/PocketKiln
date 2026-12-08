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
 *  - right half: drag sideways to turn the camera (presses the game's Q / W camera keys; SADX
 *    ignores the controller triggers for this)
 *  - Jump (A), Action (B) and Whistle (S key) bottom right, a small Pause (Start) button top centre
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
    private val whistle = Btn(0x10000, "WHISTLE", vk = 0x53) // S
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
        if (stickPointer >= 0) {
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
                held.clear(); stickPointer = -1; camPointer = -1
                stickX = 0f; stickY = 0f; camX = 0f; camY = 0f
            }
        }
        report()
        invalidate()
        return true
    }

    private fun press(id: Int, x: Float, y: Float) {
        for (b in buttons) if (hypot(x - b.cx, y - b.cy) < b.r * 1.25f) { held[id] = b.bit; return }
        if (x < width / 2f) {
            if (stickPointer < 0) { stickPointer = id; stickOx = x; stickOy = y; stickX = 0f; stickY = 0f }
        } else if (camPointer < 0) {
            camPointer = id; camOx = x; camX = 0f; camY = 0f
        }
    }

    private fun move(id: Int, x: Float, y: Float) {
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
        if (id == stickPointer) { stickPointer = -1; stickX = 0f; stickY = 0f }
        if (id == camPointer) { camPointer = -1; camX = 0f; camY = 0f }
        held.remove(id)
    }

    private fun report() {
        val mask = held.values.fold(0) { a, b -> a or b }
        onChange(mask and 0xFFFF, (stickX * 32767).toInt(), (-stickY * 32767).toInt())
        val want = HashSet<Int>()
        for (b in buttons) if (b.vk != 0 && mask and b.bit != 0) want.add(b.vk)
        if (camX < 0f) want.add(0x51) // Q: camera left
        if (camX > 0f) want.add(0x57) // W: camera right
        for (k in keysDown) if (k !in want) onKey(k, false)
        for (k in want) if (k !in keysDown) onKey(k, true)
        keysDown = want
    }
}
