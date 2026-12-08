package com.hcode91.pocketkiln

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.view.MotionEvent
import android.view.View
import kotlin.math.hypot
import kotlin.math.min

/**
 * On-screen controller drawn over the game: analog stick on the left, A/B/X/Y on the right,
 * Start at the top centre, LB/RB in the top corners. Reports XInput-style state.
 */
class TouchControls(context: Context, private val onChange: (Int, Int, Int) -> Unit) : View(context) {

    private data class Btn(val bit: Int, val label: String, var cx: Float = 0f, var cy: Float = 0f, var r: Float = 0f)

    private val buttons = listOf(
        Btn(0x1000, "A"), Btn(0x2000, "B"), Btn(0x4000, "X"), Btn(0x8000, "Y"),
        Btn(0x0010, "START"), Btn(0x0100, "LB"), Btn(0x0200, "RB"),
    )
    private var stickCx = 0f
    private var stickCy = 0f
    private var stickR = 0f
    private var stickPointer = -1
    private var stickX = 0f
    private var stickY = 0f
    private val held = HashMap<Int, Int>() // pointer id -> button bit

    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(70, 255, 255, 255) }
    private val pressed = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(140, 255, 255, 255) }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(200, 0, 0, 0); textAlign = Paint.Align.CENTER }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        val u = min(w, h) / 10f
        stickR = u * 1.6f
        stickCx = u * 2.6f
        stickCy = h - u * 2.6f
        val bx = w - u * 2.6f
        val by = h - u * 2.6f
        val r = u * 0.75f
        buttons[0].apply { cx = bx; cy = by + u * 1.3f; this.r = r }        // A bottom
        buttons[1].apply { cx = bx + u * 1.3f; cy = by; this.r = r }        // B right
        buttons[2].apply { cx = bx - u * 1.3f; cy = by; this.r = r }        // X left
        buttons[3].apply { cx = bx; cy = by - u * 1.3f; this.r = r }        // Y top
        buttons[4].apply { cx = w / 2f; cy = u * 0.9f; this.r = r * 0.8f }  // START
        buttons[5].apply { cx = u * 1.2f; cy = u * 0.9f; this.r = r * 0.8f }
        buttons[6].apply { cx = w - u * 1.2f; cy = u * 0.9f; this.r = r * 0.8f }
        text.textSize = u * 0.45f
    }

    override fun onDraw(canvas: Canvas) {
        canvas.drawCircle(stickCx, stickCy, stickR, fill)
        canvas.drawCircle(stickCx + stickX * stickR * 0.6f, stickCy + stickY * stickR * 0.6f, stickR * 0.45f, pressed)
        val mask = held.values.fold(0) { a, b -> a or b }
        for (b in buttons) {
            canvas.drawCircle(b.cx, b.cy, b.r, if (mask and b.bit != 0) pressed else fill)
            canvas.drawText(b.label, b.cx, b.cy + text.textSize / 3, text)
        }
    }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        val i = e.actionIndex
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> press(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_MOVE -> for (k in 0 until e.pointerCount) move(e.getPointerId(k), e.getX(k), e.getY(k))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> release(e.getPointerId(i))
            MotionEvent.ACTION_CANCEL -> { held.clear(); stickPointer = -1; stickX = 0f; stickY = 0f }
        }
        report()
        invalidate()
        return true
    }

    private fun press(id: Int, x: Float, y: Float) {
        if (hypot(x - stickCx, y - stickCy) < stickR * 1.4f) { stickPointer = id; move(id, x, y); return }
        for (b in buttons) if (hypot(x - b.cx, y - b.cy) < b.r * 1.3f) { held[id] = b.bit; return }
    }

    private fun move(id: Int, x: Float, y: Float) {
        if (id != stickPointer) return
        var dx = (x - stickCx) / stickR
        var dy = (y - stickCy) / stickR
        val len = hypot(dx, dy)
        if (len > 1f) { dx /= len; dy /= len }
        stickX = dx
        stickY = dy
    }

    private fun release(id: Int) {
        if (id == stickPointer) { stickPointer = -1; stickX = 0f; stickY = 0f }
        held.remove(id)
    }

    private fun report() {
        val mask = held.values.fold(0) { a, b -> a or b }
        onChange(mask, (stickX * 32767).toInt(), (-stickY * 32767).toInt())
    }
}
