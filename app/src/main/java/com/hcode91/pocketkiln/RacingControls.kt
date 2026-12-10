package com.hcode91.pocketkiln

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.view.MotionEvent
import android.view.View
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min

/**
 * Touch controls for racing games (the "racing" layout; GTR2). Menus are told apart from driving by whether the game
 * shows its mouse pointer (its menus do, the car doesn't):
 *  - in menus: tap to click where you tap, drag to move the pointer, two fingers up or down to scroll
 *  - driving: the left part of the screen steers: put a thumb down anywhere there and slide it left or right (how far
 *    from where it landed is how far the wheel turns). Throttle and Brake pedals bottom right, gear up and down above
 *    them, Esc top centre (the pit monitor and the game's menu), View top right (the next camera).
 * What it sends is a controller's: steering on the left stick's X, throttle up and brake down on its Y (the game's own
 * settings for an Xbox 360 pad, which the runtime's DirectInput controller is), A and B to shift up and down; Esc and
 * View are keys.
 */
class RacingControls(
    context: Context,
    private val onChange: (buttons: Int, lx: Int, ly: Int) -> Unit,
) : View(context) {
    private data class Btn(val bit: Int, val vk: Int, val label: String, val rgb: Int, var cx: Float = 0f, var cy: Float = 0f, var r: Float = 0f)

    private val shiftUp = Btn(0x1000, 0, "+", 0x2E7D32)       // A
    private val shiftDown = Btn(0x2000, 0, "−", 0xC62828)   // B
    private val esc = Btn(0, VK_ESCAPE, "Esc", 0x455A64)
    private val view = Btn(0, VK_SHIFT, "View", 0x455A64)
    private val buttons = listOf(shiftUp, shiftDown, esc, view)

    private val gas = RectF()
    private val brake = RectF()
    private var unit = 0f

    // driving state
    private var steerPointer = -1
    private var steerOx = 0f
    private var steerOy = 0f
    private var steer = 0f                  // -1 (left) .. 1 (right)
    private val held = HashMap<Int, Int>()  // pointer -> what it holds: PEDAL_GAS, PEDAL_BRAKE or a button index
    private val keysDown = HashSet<Int>()

    // menu state
    private var menuPointer = -1
    private var menuOx = 0f
    private var menuOy = 0f
    private var menuMoved = false
    private var menuFingers = 0
    private var scrollOy = 0f
    private var scrollRem = 0f

    private var menuShown = true
    private fun inMenu() = runCatching { Kiln.cursorShown() }.getOrDefault(true)

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rim = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; color = Color.argb(170, 255, 255, 255) }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(235, 255, 255, 255); textAlign = Paint.Align.CENTER; isFakeBoldText = true }
    private val ghost = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(45, 255, 255, 255) }
    private val knob = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(150, 255, 255, 255) }

    private fun tint(rgb: Int, alpha: Int) = Color.argb(alpha, (rgb shr 16) and 255, (rgb shr 8) and 255, rgb and 255)

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        unit = min(w, h) / 10f
        val pw = unit * 1.9f
        val ph = unit * 4.2f
        gas.set(w - unit * 0.6f - pw, h - unit * 0.6f - ph, w - unit * 0.6f, h - unit * 0.6f)
        brake.set(gas.left - unit * 0.5f - pw * 1.15f, gas.top + unit * 0.8f, gas.left - unit * 0.5f, gas.bottom)
        shiftUp.apply { r = unit * 0.7f; cx = gas.centerX(); cy = gas.top - unit * 1.3f }
        shiftDown.apply { r = unit * 0.7f; cx = brake.centerX(); cy = brake.top - unit * 1.3f }
        esc.apply { r = unit * 0.55f; cx = w / 2f; cy = unit * 0.8f }
        view.apply { r = unit * 0.6f; cx = w - unit * 1.2f; cy = unit * 1.1f }
    }

    override fun onDraw(canvas: Canvas) {
        menuShown = inMenu()
        if (menuShown) return   // menus: the screen is the control
        // steering: where the thumb went down and how far it has slid; a faint hint until then
        val sw = unit * STEER_UNITS
        if (steerPointer >= 0) {
            canvas.drawRoundRect(steerOx - sw, steerOy - unit * 0.35f, steerOx + sw, steerOy + unit * 0.35f, unit * 0.35f, unit * 0.35f, ghost)
            canvas.drawCircle(steerOx + steer * sw, steerOy, unit * 0.6f, knob)
        } else {
            val cy = height - unit * 1.6f
            canvas.drawRoundRect(unit * 0.8f, cy - unit * 0.35f, unit * 0.8f + sw * 2f, cy + unit * 0.35f, unit * 0.35f, unit * 0.35f, ghost)
        }
        val holding = held.values.toSet()
        drawPedal(canvas, gas, "GAS", 0x2E7D32, PEDAL_GAS in holding)
        drawPedal(canvas, brake, "BRAKE", 0xC62828, PEDAL_BRAKE in holding)
        for ((i, b) in buttons.withIndex()) {
            fillPaint.color = tint(b.rgb, if (i in holding) 230 else 140)
            canvas.drawCircle(b.cx, b.cy, b.r, fillPaint)
            rim.strokeWidth = b.r * 0.07f
            canvas.drawCircle(b.cx, b.cy, b.r - rim.strokeWidth / 2, rim)
            text.textSize = if (b.label.length > 1) b.r * 0.55f else b.r * 1.1f
            canvas.drawText(b.label, b.cx, b.cy + text.textSize * 0.36f, text)
        }
    }

    private fun drawPedal(canvas: Canvas, r: RectF, label: String, rgb: Int, down: Boolean) {
        fillPaint.color = tint(rgb, if (down) 230 else 130)
        canvas.drawRoundRect(r, unit * 0.3f, unit * 0.3f, fillPaint)
        rim.strokeWidth = unit * 0.06f
        canvas.drawRoundRect(r, unit * 0.3f, unit * 0.3f, rim)
        text.textSize = unit * 0.45f
        canvas.drawText(label, r.centerX(), r.centerY() + text.textSize * 0.36f, text)
    }

    // menus come and go without a touch: redraw (and let go of everything) when that changes
    private val menuWatch = object : Runnable {
        override fun run() {
            val m = inMenu()
            if (m != menuShown) { releaseAll(); invalidate() }
            postDelayed(this, 200)
        }
    }
    override fun onAttachedToWindow() { super.onAttachedToWindow(); post(menuWatch) }
    override fun onDetachedFromWindow() { removeCallbacks(menuWatch); releaseAll(); super.onDetachedFromWindow() }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        val i = e.actionIndex
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> down(e.getPointerId(i), e.getX(i), e.getY(i), e)
            MotionEvent.ACTION_MOVE -> for (k in 0 until e.pointerCount) move(e.getPointerId(k), e.getX(k), e.getY(k), e)
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> up(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_CANCEL -> releaseAll()
        }
        return true
    }

    private fun down(id: Int, x: Float, y: Float, e: MotionEvent) {
        if (inMenu()) {
            menuFingers = e.pointerCount
            if (menuFingers == 1) { menuPointer = id; menuOx = x; menuOy = y; menuMoved = false }
            else { menuPointer = -1; scrollOy = averageY(e); scrollRem = 0f }
            return
        }
        when {
            gas.contains(x, y) -> held[id] = PEDAL_GAS
            brake.contains(x, y) -> held[id] = PEDAL_BRAKE
            else -> {
                val b = buttons.indexOfFirst { hypot(x - it.cx, y - it.cy) <= it.r * 1.2f }
                if (b >= 0) held[id] = b
                else if (steerPointer < 0 && x < width * 0.55f) { steerPointer = id; steerOx = x; steerOy = y; steer = 0f }
            }
        }
        report()
    }

    private fun move(id: Int, x: Float, y: Float, e: MotionEvent) {
        if (inMenu()) {
            if (e.pointerCount >= 2) {   // two fingers up or down: the mouse wheel
                val ay = averageY(e)
                scrollRem += ay - scrollOy
                scrollOy = ay
                val step = unit * 0.6f
                while (abs(scrollRem) >= step) {
                    Kiln.mouseWheel(if (scrollRem > 0) 1 else -1)
                    scrollRem -= if (scrollRem > 0) step else -step
                }
                return
            }
            if (id == menuPointer && (menuMoved || hypot(x - menuOx, y - menuOy) > unit * 0.3f)) {
                menuMoved = true
                Kiln.mouseTo(x, y)
            }
            return
        }
        if (id == steerPointer) {
            steer = ((x - steerOx) / (unit * STEER_UNITS)).coerceIn(-1f, 1f)
            report()
            invalidate()
            return
        }
        // a finger can slide between the pedals
        val now = held[id]
        if (now == PEDAL_GAS || now == PEDAL_BRAKE) {
            val to = if (gas.contains(x, y)) PEDAL_GAS else if (brake.contains(x, y)) PEDAL_BRAKE else now
            if (to != now) { held[id] = to; report() }
        }
    }

    private fun up(id: Int, x: Float, y: Float) {
        if (inMenu()) {
            if (id == menuPointer && !menuMoved && menuFingers == 1) {   // a tap: click there
                Kiln.mouseTo(x, y)
                postDelayed({ Kiln.mouseButton(0, true) }, CLICK_DELAY_MS)
                postDelayed({ Kiln.mouseButton(0, false) }, CLICK_DELAY_MS + CLICK_MS)
            }
            if (id == menuPointer) menuPointer = -1
            return
        }
        if (id == steerPointer) { steerPointer = -1; steer = 0f }
        held.remove(id)
        report()
    }

    private fun averageY(e: MotionEvent): Float {
        var s = 0f
        for (k in 0 until e.pointerCount) s += e.getY(k)
        return s / e.pointerCount
    }

    private fun releaseAll() {
        held.clear()
        steerPointer = -1
        steer = 0f
        menuPointer = -1
        report()
    }

    private fun report() {
        val holding = held.values.toSet()
        var bits = 0
        val keys = HashSet<Int>()
        for ((i, b) in buttons.withIndex()) if (i in holding) { bits = bits or b.bit; if (b.vk != 0) keys.add(b.vk) }
        val throttle = PEDAL_GAS in holding
        val braking = PEDAL_BRAKE in holding
        val ly = if (braking) -32767 else if (throttle) 32767 else 0   // the brake wins when both are down
        onChange(bits, (steer * 32767).toInt(), ly)
        for (k in keysDown) if (k !in keys) Kiln.setKey(k, false)
        for (k in keys) if (k !in keysDown) Kiln.setKey(k, true)
        keysDown.clear()
        keysDown.addAll(keys)
        invalidate()
    }

    private companion object {
        const val PEDAL_GAS = 100
        const val PEDAL_BRAKE = 101
        const val STEER_UNITS = 2.6f   // full lock this many units (a tenth of the screen's short side) from the start
        const val VK_ESCAPE = 0x1B
        const val VK_SHIFT = 0x10
        const val CLICK_DELAY_MS = 50L   // after the pointer moves, so the game sees it there before the button
        const val CLICK_MS = 80L
    }
}
