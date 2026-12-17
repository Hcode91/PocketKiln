package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.os.SystemClock
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import kotlin.math.atan2
import kotlin.math.hypot
import kotlin.math.min

/**
 * The "strategy" touch layout, for mouse-driven strategy games with a free camera (The Guild 2):
 *  - one finger: tap to click there (select, act, press buttons); drag to pan the camera (the right button held and
 *    the pointer moved, as the game pans); press and hold to right-click there (hold to inspect, lift to let go)
 *  - two fingers: pinch to zoom and twist to rotate (both buttons held and the pointer moved, as the game does),
 *    slide both up or down together to tilt the camera (the middle button)
 *  - a column of buttons on the right (the game's config "fps_buttons": pause, speed, Esc ...) and "Keys", which opens
 *    a panel with the game's other keys ("fps_more"), open until Keys is tapped again
 */
class StrategyControls(
    context: Context,
    buttonSpec: List<Pair<String, String>>,
    moreSpec: List<Pair<String, String>>,
) : View(context) {
    private class Btn(val label: String, val key: Int, val rect: RectF = RectF())

    private val buttons = buttonSpec.map { (l, k) -> Btn(l, FpsControls.keyCode(k)) }
    private val more = moreSpec.map { (l, k) -> Btn(l, FpsControls.keyCode(k)) }
    private val keysBtn = Btn("Keys", KEYS)
    private var panelOpen = false
    private val panel = RectF()

    private val slop = ViewConfiguration.get(context).scaledTouchSlop * 1.5f
    private var unit = 1f

    // fingers not on a button
    private class Finger(val x0: Float, val y0: Float) { var x = x0; var y = y0 }
    private val free = LinkedHashMap<Int, Finger>()
    private var mode = 0                     // NONE, TAP (undecided), PAN, HOLD, TWO
    private var downAt = 0L
    private var group = 0                    // the most free fingers down in this touch
    private var twoD0 = 0f; private var twoA0 = 0f; private var twoCy0 = 0f
    private var twoLastD = 0f; private var twoLastA = 0f; private var twoLastCy = 0f
    private var twoMode = 0                  // 0 undecided, 1 zoom/rotate (both buttons), 2 tilt (middle button)
    private val held = HashMap<Int, Btn>()   // pointer -> button

    private val fill = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rim = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; color = Color.argb(150, 255, 255, 255) }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(235, 255, 255, 255); textAlign = Paint.Align.CENTER; isFakeBoldText = true }
    private val panelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(160, 10, 12, 16) }

    private val holdRunnable = Runnable {
        if (mode == TAP && free.size == 1) {
            val f = free.values.first()
            mode = HOLD
            Kiln.mouseTo(f.x, f.y)
            Kiln.mouseButton(1, true)
            performHapticFeedback(android.view.HapticFeedbackConstants.LONG_PRESS)
        }
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        unit = min(w, h) / 10f
        // the column: top right, below the Paused button's corner
        val bw = 1.55f * unit; val bh = 0.78f * unit; val gap = 0.14f * unit
        var y = 1.05f * unit
        for (b in buttons + keysBtn) {
            b.rect.set(w - bw - 0.18f * unit, y, w - 0.18f * unit, y + bh)
            y += bh + gap
        }
        layoutPanel()
        text.textSize = 0.3f * unit
    }

    private fun layoutPanel() {
        if (width == 0) return
        val cols = 4
        val bw = 1.75f * unit; val bh = 0.78f * unit; val gap = 0.16f * unit
        val rows = (more.size + cols - 1) / cols
        val pw = cols * bw + (cols + 1) * gap; val ph = rows * bh + (rows + 1) * gap
        val left = width - 2.0f * unit - pw; val top = 1.05f * unit
        panel.set(left, top, left + pw, top + ph)
        more.forEachIndexed { i, b ->
            val cx = left + gap + (i % cols) * (bw + gap); val cy = top + gap + (i / cols) * (bh + gap)
            b.rect.set(cx, cy, cx + bw, cy + bh)
        }
    }

    override fun onDraw(canvas: Canvas) {
        for (b in buttons + keysBtn) drawBtn(canvas, b, if (b === keysBtn && panelOpen) Color.argb(150, 60, 110, 190) else Color.argb(90, 30, 34, 40))
        if (panelOpen) {
            canvas.drawRoundRect(panel, 0.2f * unit, 0.2f * unit, panelPaint)
            for (b in more) drawBtn(canvas, b, Color.argb(110, 46, 58, 74))
        }
    }
    private fun drawBtn(c: Canvas, b: Btn, colour: Int) {
        val down = held.values.any { it === b }
        fill.color = if (down) Color.argb(170, 255, 255, 255) else colour
        val r = 0.18f * unit
        c.drawRoundRect(b.rect, r, r, fill)
        c.drawRoundRect(b.rect, r, r, rim)
        c.drawText(b.label, b.rect.centerX(), b.rect.centerY() + text.textSize * 0.36f, text)
    }

    private fun buttonAt(x: Float, y: Float): Btn? {
        if (panelOpen) more.firstOrNull { it.rect.contains(x, y) }?.let { return it }
        return (buttons + keysBtn).firstOrNull { it.rect.contains(x, y) }
    }

    private fun press(b: Btn, down: Boolean) {
        when (b.key) {
            0 -> {}
            KEYS -> if (down) { panelOpen = !panelOpen }
            FpsControls.MOUSE_L -> Kiln.mouseButton(0, down)
            FpsControls.MOUSE_R -> Kiln.mouseButton(1, down)
            FpsControls.MOUSE_M -> Kiln.mouseButton(2, down)
            FpsControls.WHEEL_UP -> if (down) Kiln.mouseWheel(1)
            FpsControls.WHEEL_DOWN -> if (down) Kiln.mouseWheel(-1)
            KEYBOARD_KEY -> if (down) (context as? GameActivity)?.toggleKeyboard()
            else -> Kiln.setKey(b.key, down)
        }
        invalidate()
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = e.actionIndex
                val id = e.getPointerId(i)
                val x = e.getX(i); val y = e.getY(i)
                val b = buttonAt(x, y)
                if (b != null && free.isEmpty()) { held[id] = b; press(b, true); return true }
                if (panelOpen && free.isEmpty() && e.actionMasked == MotionEvent.ACTION_DOWN) { panelOpen = false; invalidate() }
                free[id] = Finger(x, y)
                group = maxOf(group, free.size)
                when (free.size) {
                    1 -> { mode = TAP; downAt = SystemClock.uptimeMillis(); postDelayed(holdRunnable, HOLD_MS) }
                    2 -> startTwo()
                    else -> {}
                }
            }
            MotionEvent.ACTION_MOVE -> {
                for (k in 0 until e.pointerCount) free[e.getPointerId(k)]?.let { it.x = e.getX(k); it.y = e.getY(k) }
                if (free.size == 1 && group == 1) {
                    val f = free.values.first()
                    when (mode) {
                        TAP -> if (hypot(f.x - f.x0, f.y - f.y0) > slop) {
                            removeCallbacks(holdRunnable)
                            mode = PAN
                            Kiln.mouseTo(f.x0, f.y0)
                            Kiln.mouseButton(1, true)   // the game pans with the right button held
                            Kiln.mouseTo(f.x, f.y)
                        }
                        PAN, HOLD -> Kiln.mouseTo(f.x, f.y)
                    }
                } else if (free.size == 2 && mode == TWO) moveTwo()
            }
            MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val id = e.getPointerId(e.actionIndex)
                held.remove(id)?.let { press(it, false); return true }
                val f = free.remove(id)
                if (f != null) {
                    if (mode == TWO && free.size < 2) endTwo()
                    if (free.isEmpty()) {
                        removeCallbacks(holdRunnable)
                        when (mode) {
                            TAP -> if (group == 1 && e.actionMasked != MotionEvent.ACTION_CANCEL) click(f.x0, f.y0)
                            PAN, HOLD -> { Kiln.mouseTo(f.x, f.y); Kiln.mouseButton(1, false) }
                        }
                        mode = NONE
                        group = 0
                    }
                }
            }
        }
        return true
    }

    private fun click(x: Float, y: Float) {
        Kiln.mouseTo(x, y)
        Kiln.mouseButton(0, true)
        postDelayed({ Kiln.mouseButton(0, false) }, CLICK_MS)
    }

    // ---- two fingers: zoom / rotate with both buttons, or tilt with the middle one
    private fun two(): Triple<Float, Float, Float> {
        val (a, b) = free.values.toList().let { it[0] to it[1] }
        return Triple(hypot(b.x - a.x, b.y - a.y), atan2(b.y - a.y, b.x - a.x), (a.y + b.y) / 2f)
    }
    private fun startTwo() {
        removeCallbacks(holdRunnable)
        if (mode == PAN || mode == HOLD) Kiln.mouseButton(1, false)
        mode = TWO
        twoMode = 0
        val (d, a, cy) = two()
        twoD0 = d; twoA0 = a; twoCy0 = cy
        twoLastD = d; twoLastA = a; twoLastCy = cy
    }
    private fun moveTwo() {
        val (d, a, cy) = two()
        if (twoMode == 0) {
            val spread = kotlin.math.abs(d - twoD0)
            var turn = a - twoA0
            if (turn > Math.PI) turn -= (2 * Math.PI).toFloat(); if (turn < -Math.PI) turn += (2 * Math.PI).toFloat()
            val slide = kotlin.math.abs(cy - twoCy0)
            if (spread > slop || kotlin.math.abs(turn) * twoD0 / 2f > slop) {
                twoMode = 1
                val c = centre()
                Kiln.mouseTo(c.first, c.second)
                Kiln.mouseButton(0, true); Kiln.mouseButton(1, true)
            } else if (slide > slop) {
                twoMode = 2
                val c = centre()
                Kiln.mouseTo(c.first, c.second)
                Kiln.mouseButton(2, true)
            } else return
            twoLastD = d; twoLastA = a; twoLastCy = cy
        }
        if (twoMode == 1) {
            // spreading zooms in (the pointer moved up), turning rotates (sideways)
            var turn = a - twoLastA
            if (turn > Math.PI) turn -= (2 * Math.PI).toFloat(); if (turn < -Math.PI) turn += (2 * Math.PI).toFloat()
            val dy = -(d - twoLastD) * ZOOM_GAIN
            val dx = turn * twoD0 * ROTATE_GAIN
            Kiln.mouseMove(dx.toInt(), dy.toInt())
        } else if (twoMode == 2) {
            Kiln.mouseMove(0, ((cy - twoLastCy) * TILT_GAIN).toInt())
        }
        twoLastD = d; twoLastA = a; twoLastCy = cy
    }
    private fun centre(): Pair<Float, Float> {
        val l = free.values.toList()
        return ((l[0].x + l[1].x) / 2f) to ((l[0].y + l[1].y) / 2f)
    }
    private fun endTwo() {
        when (twoMode) {
            1 -> { Kiln.mouseButton(0, false); Kiln.mouseButton(1, false) }
            2 -> Kiln.mouseButton(2, false)
        }
        twoMode = 0
        mode = NONE   // the finger left behind doesn't tap or pan
    }

    companion object {
        private const val NONE = 0
        private const val TAP = 1
        private const val PAN = 2
        private const val HOLD = 3
        private const val TWO = 4
        private const val KEYS = -100
        private val KEYBOARD_KEY = FpsControls.keyCode("keyboard")
        private const val HOLD_MS = 450L
        private const val CLICK_MS = 70L
        private const val ZOOM_GAIN = 1.2f
        private const val ROTATE_GAIN = 1.2f
        private const val TILT_GAIN = 1.0f
    }
}
