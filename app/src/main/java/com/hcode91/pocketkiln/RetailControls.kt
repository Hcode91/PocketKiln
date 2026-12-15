package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import kotlin.math.hypot
import kotlin.math.min

/** King of Retail starts in direct mouse mode. Show the keyboard controls for walking and placement. */
class RetailControls(context: Context) : View(context) {
    private companion object {
        const val TOGGLE = -10
        const val STICK = -11
        const val POINTER = -12
        const val WHEEL_UP = -13
        const val WHEEL_DOWN = -14
        const val LEFT = 1
        const val RIGHT = 2
    }

    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.CENTER
        isFakeBoldText = true
    }
    private val toggle = RectF()
    private class Button(val label: String, val key: Int, val x: Float, val y: Float, val radius: Float)
    // Distances from the lower right in tenths of the screen's short side.
    private val buttons = listOf(
        Button("E", 'E'.code, 1.5f, 1.55f, .94f),
        Button("R", 'R'.code, 3.55f, 1.25f, .78f),
        Button("RMB", RIGHT, 1.32f, 3.62f, .78f),
        Button("Shift", 0x10, 3.35f, 3.22f, .79f),
        Button("−", WHEEL_DOWN, 3.32f, 5.15f, .72f),
        Button("+", WHEEL_UP, 1.35f, 5.52f, .72f),
        Button("Esc", 0x1b, 1.35f, 8.87f, .72f)
    )
    private var unit = 1f
    private var expanded = false
    private val held = mutableMapOf<Int, Int>()
    private val slop = ViewConfiguration.get(context).scaledTouchSlop
    private var startX = 0f
    private var startY = 0f
    private var dragged = false
    private var panning = false
    private var stickX = 0f
    private var stickY = 0f
    private val directions = "WASD"
    private val moving = BooleanArray(4)

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        reset()
        unit = min(w, h) / 10f
        toggle.set(w * .5f - 1.45f * unit, .12f * unit, w * .5f + 1.45f * unit, 1.18f * unit)
    }

    private fun label(canvas: Canvas, s: String, x: Float, y: Float, size: Float) {
        paint.style = Paint.Style.FILL
        paint.color = Color.WHITE
        paint.textSize = size * unit
        canvas.drawText(s, x, y - (paint.ascent() + paint.descent()) / 2, paint)
    }

    private fun circle(canvas: Canvas, x: Float, y: Float, radius: Float, active: Boolean) {
        paint.style = Paint.Style.FILL
        paint.color = if (active) Color.argb(192, 34, 123, 188) else Color.argb(115, 12, 22, 34)
        canvas.drawCircle(x, y, radius, paint)
        paint.style = Paint.Style.STROKE
        paint.strokeWidth = unit * .04f
        paint.color = Color.argb(170, 255, 255, 255)
        canvas.drawCircle(x, y, radius, paint)
    }

    override fun onDraw(canvas: Canvas) {
        paint.style = Paint.Style.FILL
        paint.color = Color.argb(145, 12, 22, 34)
        canvas.drawRoundRect(toggle, unit, unit, paint)
        label(canvas, if (expanded) "Hide" else "Controls", toggle.centerX(), toggle.centerY(), .39f)
        if (!expanded) return
        val x = unit * 2.25f
        val y = height - x
        circle(canvas, x, y, unit * 1.58f, false)
        circle(canvas, x + stickX * unit, y + stickY * unit, unit * .63f, held.containsValue(STICK))
        for (b in buttons) {
            val bx = width - unit * b.x
            val by = height - unit * b.y
            circle(canvas, bx, by, b.radius * unit, held.containsValue(b.key))
            label(canvas, b.label, bx, by, if (b.label.length > 1) .39f else .69f)
        }
    }

    private fun key(vk: Int, down: Boolean) = Kiln.windowInput64(vk, if (down) 1 else 0, 0, 0)
    private fun cursor(x: Float, y: Float) = Kiln.windowInput64(0, 0,
        x.toInt().coerceIn(0, width - 1), y.toInt().coerceIn(0, height - 1))

    private fun stick(dx: Float, dy: Float) {
        val scale = maxOf(unit, hypot(dx, dy))
        stickX = dx / scale
        stickY = dy / scale
        for (i in moving.indices) {
            val down = when (i) {
                0 -> stickY < -.35f
                1 -> stickX < -.35f
                2 -> stickY > .35f
                else -> stickX > .35f
            }
            if (down != moving[i]) key(directions[i].code, down)
            moving[i] = down
        }
    }

    private fun down(id: Int, x: Float, y: Float) {
        if (toggle.contains(x, y)) {
            reset()
            expanded = !expanded
            held[id] = TOGGLE
            return
        }
        if (expanded) {
            val dx = x - 2.25f * unit
            val dy = y - (height - 2.25f * unit)
            if (hypot(dx, dy) <= 1.8f * unit) {
                if (!held.containsValue(STICK)) {
                    held[id] = STICK
                    stick(dx, dy)
                }
                return
            }
            for (b in buttons) {
                if (hypot(x - (width - b.x * unit), y - (height - b.y * unit)) > b.radius * unit) continue
                if (held.containsValue(b.key)) return
                held[id] = b.key
                when (b.key) {
                    WHEEL_UP, WHEEL_DOWN -> Kiln.windowInput64(-1, if (b.key == WHEEL_UP) 1 else -1, 0, 0)
                    else -> key(b.key, true)
                }
                return
            }
        }
        if (held.containsValue(POINTER)) return
        held[id] = POINTER
        startX = x
        startY = y
        dragged = false
        cursor(x, y)
        if (!expanded) key(LEFT, true)
    }

    private fun move(id: Int, x: Float, y: Float) {
        when (held[id]) {
            STICK -> stick(x - unit * 2.25f, y - (height - unit * 2.25f))
            POINTER -> {
                if (hypot(x - startX, y - startY) > slop) dragged = true
                if (dragged) {
                    // Android navigation gestures can make the outermost pixel hard to reach.
                    val edge = if (expanded) unit * .2f else 0f
                    val px = if (x < edge) 0f else if (x >= width - edge) width - 1f else x
                    val py = if (y < edge) 0f else if (y >= height - edge) height - 1f else y
                    panning = expanded && (px <= 0 || px >= width - 1 || py <= 0 || py >= height - 1)
                    cursor(px, py)
                }
            }
        }
    }

    private fun release(id: Int, cancel: Boolean) {
        when (val k = held.remove(id) ?: return) {
            STICK -> stick(0f, 0f)
            POINTER -> {
                if (!expanded) key(LEFT, false)
                else if (panning) {
                    cursor(width / 2f, height / 2f)
                    panning = false
                } else if (!cancel && !dragged) {
                    cursor(startX, startY)
                    key(LEFT, true)
                    key(LEFT, false)
                }
            }
            else -> if (k > 0) key(k, false)
        }
    }

    fun reset() {
        for (id in held.keys.toList()) release(id, true)
        invalidate()
    }

    override fun onWindowFocusChanged(hasWindowFocus: Boolean) {
        super.onWindowFocusChanged(hasWindowFocus)
        if (!hasWindowFocus) reset()
    }

    override fun onDetachedFromWindow() {
        reset()
        super.onDetachedFromWindow()
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        if (width <= 0 || height <= 0) return false
        val i = e.actionIndex
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> down(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_MOVE -> for (n in 0 until e.pointerCount) move(e.getPointerId(n), e.getX(n), e.getY(n))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                move(e.getPointerId(i), e.getX(i), e.getY(i))
                release(e.getPointerId(i), false)
            }
            MotionEvent.ACTION_CANCEL -> reset()
        }
        invalidate()
        return true
    }
}
