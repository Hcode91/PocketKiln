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
 *  - one finger: tap to click there (select, act, press buttons); drag to move the camera over the map (the game's
 *    camera keys, W A S D, held while the finger moves: the map follows the finger, as far as it goes); press and
 *    hold to right-click there (hold to inspect, lift to let go)
 *  - two fingers: pinch to zoom and twist to rotate (both buttons held and the pointer moved, as the game does),
 *    slide both up or down together to tilt the camera (the middle button)
 *  - a column of buttons on the right (the game's config "fps_buttons": pause, speed, Esc ...) and "Keys", which opens
 *    a panel with the game's other keys ("fps_more"), open until Keys is tapped again
 */
class StrategyControls(
    context: Context,
    buttonSpec: List<Pair<String, String>>,
    moreSpec: List<Pair<String, String>>,
    /** The "point" layout (Avernum 3): a finger is the mouse with the left button held (tap to click, hold or drag
     *  to keep walking towards it), with the same buttons; no camera gestures. */
    private val point: Boolean = false,
    /** A game seen from a fixed height (Magic & Mayhem): one finger dragged holds the left button (to draw a box round
     *  your creatures, or carry things), and two fingers dragged scroll the map with the arrow keys. */
    private val flat: Boolean = false,
    /** Steering for the left thumb (Sunless Sea): faster and slower, with left and right between them, on W A S D.
     *  Sized for the empty strip a 16:9 game leaves beside its picture on a phone. */
    private val steer: Boolean = false,
) : View(context) {
    private val keyLeft = if (flat) 0x25 else VK_A
    private val keyUp = if (flat) 0x26 else VK_W
    private val keyRight = if (flat) 0x27 else VK_D
    private val keyDown = if (flat) 0x28 else VK_S
    private var pointId = -1
    private var pointDownAt = 0L
    private val pointRelease = Runnable { Kiln.mouseButton(0, false) }
    private class Btn(val label: String, val key: Int, val rect: RectF = RectF())

    private val buttons = buttonSpec.map { (l, k) -> Btn(l, FpsControls.keyCode(k)) }
    private val more = moreSpec.map { (l, k) -> Btn(l, FpsControls.keyCode(k)) }
    private val keysBtn = Btn("Keys", KEYS)
    private val steering = if (steer) listOf(Btn("▲", VK_W), Btn("◀", VK_A), Btn("▶", VK_D), Btn("▼", VK_S)) else emptyList()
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
        if (steer) {   // bottom left
            val sw = 1.8f * unit; val g = 0.1f * unit; val left = 0.06f * unit
            val rowsH = floatArrayOf(1.0f * unit, 1.5f * unit, 1.0f * unit)
            var top = h - 0.45f * unit - rowsH.sum() - 2 * g
            steering[0].rect.set(left, top, left + sw, top + rowsH[0]); top += rowsH[0] + g
            steering[1].rect.set(left, top, left + (sw - g) / 2, top + rowsH[1])
            steering[2].rect.set(left + (sw + g) / 2, top, left + sw, top + rowsH[1]); top += rowsH[1] + g
            steering[3].rect.set(left, top, left + sw, top + rowsH[2])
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
        if (steer) {
            val was = text.textSize
            text.textSize = 0.5f * unit
            for (b in steering) drawBtn(canvas, b, Color.argb(80, 30, 34, 40))
            text.textSize = was
        }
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
        return (buttons + keysBtn + steering).firstOrNull { it.rect.contains(x, y) }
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
                if (point) {
                    if (pointId < 0) {
                        removeCallbacks(pointRelease)
                        pointId = id
                        pointDownAt = SystemClock.uptimeMillis()
                        Kiln.mouseTo(x, y)
                        Kiln.mouseButton(0, true)
                    }
                    return true
                }
                free[id] = Finger(x, y)
                group = maxOf(group, free.size)
                when (free.size) {
                    1 -> { mode = TAP; downAt = SystemClock.uptimeMillis(); postDelayed(holdRunnable, HOLD_MS) }
                    2 -> startTwo()
                    else -> {}
                }
            }
            MotionEvent.ACTION_MOVE -> {
                if (steer) for (k in 0 until e.pointerCount) {   // a thumb slides from one steering button to another
                    val now = held[e.getPointerId(k)] ?: continue
                    if (now !in steering) continue
                    val to = steering.firstOrNull { it.rect.contains(e.getX(k), e.getY(k)) } ?: continue
                    if (to !== now) { press(now, false); held[e.getPointerId(k)] = to; press(to, true) }
                }
                if (point) {
                    val i = e.findPointerIndex(pointId)
                    if (i >= 0) Kiln.mouseTo(e.getX(i), e.getY(i))
                    return true
                }
                for (k in 0 until e.pointerCount) free[e.getPointerId(k)]?.let { it.x = e.getX(k); it.y = e.getY(k) }
                if (free.size == 1 && group == 1) {
                    val f = free.values.first()
                    when (mode) {
                        TAP -> if (hypot(f.x - f.x0, f.y - f.y0) > slop) {
                            removeCallbacks(holdRunnable)
                            if (flat) {   // the button goes down where the finger did, and the pointer moves on once the game has seen it
                                mode = DRAG
                                Kiln.mouseTo(f.x0, f.y0)
                                Kiln.mouseButton(0, true)
                                dragAt = SystemClock.uptimeMillis()
                                postDelayed(dragFollow, DRAG_MS)
                                return true
                            }
                            mode = PAN
                            panX = f.x0; panY = f.y0
                            panStep(f.x, f.y)
                        }
                        PAN -> panStep(f.x, f.y)
                        HOLD -> Kiln.mouseTo(f.x, f.y)
                        DRAG -> if (SystemClock.uptimeMillis() - dragAt >= DRAG_MS) Kiln.mouseTo(f.x, f.y)
                    }
                } else if (free.size == 2 && mode == TWO) moveTwo()
            }
            MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val id = e.getPointerId(e.actionIndex)
                held.remove(id)?.let { press(it, false); return true }
                if (point) {
                    if (id == pointId) {
                        pointId = -1
                        Kiln.mouseTo(e.getX(e.actionIndex), e.getY(e.actionIndex))
                        val left = CLICK_MS - (SystemClock.uptimeMillis() - pointDownAt)
                        if (left > 0) postDelayed(pointRelease, left) else Kiln.mouseButton(0, false)
                    }
                    return true
                }
                val f = free.remove(id)
                if (f != null) {
                    if (mode == TWO && free.size < 2) endTwo()
                    if (free.isEmpty()) {
                        removeCallbacks(holdRunnable)
                        when (mode) {
                            TAP -> if (group == 1 && e.actionMasked != MotionEvent.ACTION_CANCEL) click(f.x0, f.y0)
                            PAN -> panKeys(0, 0)
                            HOLD -> { Kiln.mouseTo(f.x, f.y); Kiln.mouseButton(1, false) }
                            DRAG -> endDrag(f.x, f.y)
                        }
                        mode = NONE
                        group = 0
                    }
                }
            }
        }
        return true
    }

    // ---- one-finger drag: the camera keys held in the direction that makes the map follow the finger
    private var panX = 0f; private var panY = 0f
    private var panH = 0; private var panV = 0   // -1 / 0 / 1: the keys held now (left/right, up/down)
    private val panStop = Runnable { panKeys(0, 0) }
    private fun panStep(x: Float, y: Float) {
        val dx = x - panX; val dy = y - panY
        val d = hypot(dx, dy)
        if (d < PAN_STEP * unit) return
        panX = x; panY = y
        // the finger left: the view goes right (D), and so on; diagonals hold two keys
        val h = if (kotlin.math.abs(dx) > 0.38f * d) (if (dx < 0) 1 else -1) else 0
        val v = if (kotlin.math.abs(dy) > 0.38f * d) (if (dy < 0) 1 else -1) else 0
        panKeys(h, v)
        removeCallbacks(panStop)
        postDelayed(panStop, PAN_REST_MS)   // the finger stopped: so does the camera
    }
    private fun panKeys(h: Int, v: Int) {
        if (h != panH) {
            if (panH == 1) Kiln.setKey(keyRight, false); if (panH == -1) Kiln.setKey(keyLeft, false)
            if (h == 1) Kiln.setKey(keyRight, true); if (h == -1) Kiln.setKey(keyLeft, true)
            panH = h
        }
        if (v != panV) {
            if (panV == 1) Kiln.setKey(keyDown, false); if (panV == -1) Kiln.setKey(keyUp, false)
            if (v == 1) Kiln.setKey(keyDown, true); if (v == -1) Kiln.setKey(keyUp, true)
            panV = v
        }
        if (h == 0 && v == 0) removeCallbacks(panStop)
    }

    private fun click(x: Float, y: Float) {
        Kiln.mouseTo(x, y)
        Kiln.mouseButton(0, true)
        postDelayed({ Kiln.mouseButton(0, false) }, CLICK_MS)
    }

    // ---- the flat layout's one-finger drag
    private var dragAt = 0L
    private val dragFollow = Runnable { if (mode == DRAG) free.values.firstOrNull()?.let { Kiln.mouseTo(it.x, it.y) } }
    private fun endDrag(x: Float, y: Float) {
        removeCallbacks(dragFollow)
        // (a quick flick: the game still gets to see it go down, move and come up, in that order)
        val wait = DRAG_MS - (SystemClock.uptimeMillis() - dragAt)
        postDelayed({ Kiln.mouseTo(x, y) }, maxOf(0L, wait))
        postDelayed({ Kiln.mouseButton(0, false) }, maxOf(0L, wait) + DRAG_MS)
    }

    // ---- two fingers: zoom / rotate with both buttons, or tilt with the middle one
    private fun two(): Triple<Float, Float, Float> {
        val (a, b) = free.values.toList().let { it[0] to it[1] }
        return Triple(hypot(b.x - a.x, b.y - a.y), atan2(b.y - a.y, b.x - a.x), (a.y + b.y) / 2f)
    }
    private fun startTwo() {
        removeCallbacks(holdRunnable)
        if (mode == PAN) panKeys(0, 0)
        if (mode == HOLD) Kiln.mouseButton(1, false)
        if (mode == DRAG) { removeCallbacks(dragFollow); Kiln.mouseButton(0, false) }
        mode = TWO
        twoMode = 0
        val (d, a, cy) = two()
        twoD0 = d; twoA0 = a; twoCy0 = cy
        twoLastD = d; twoLastA = a; twoLastCy = cy
        centre().let { panX = it.first; panY = it.second }
    }
    private fun moveTwo() {
        if (flat) { centre().let { panStep(it.first, it.second) }; return }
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
        if (flat) panKeys(0, 0)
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
        private const val DRAG_MS = 180L         // the flat layout's drag: the pointer rests where it began this long
        private const val DRAG = 5
        private const val ZOOM_GAIN = 1.2f
        private const val ROTATE_GAIN = 1.2f
        private const val TILT_GAIN = 1.0f
        private const val PAN_STEP = 0.08f       // of a tenth of the screen's short side: finger travel per direction check
        private const val PAN_REST_MS = 140L
        private const val VK_W = 0x57; private const val VK_A = 0x41; private const val VK_S = 0x53; private const val VK_D = 0x44
    }
}
