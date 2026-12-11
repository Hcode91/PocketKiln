package com.hcode91.pocketkiln

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.text.InputType
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.View
import android.view.WindowManager
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.hypot
import kotlin.math.min

/**
 * Touch controls for racing games (the "racing" layout; GTR2). Menus are told apart from driving by whether the game
 * shows its mouse pointer (its menus do, the car doesn't):
 *  - in menus: tap to click where you tap, drag to move the pointer, two fingers up or down to scroll; the keyboard
 *    button (right edge) opens the phone's keyboard for typing names, each character sent as its key
 *  - driving: steering is one of three ways, switched with the button top left (remembered):
 *      Wheel: a steering wheel on the left; put a thumb on it and turn it (it centres itself when let go)
 *      Tilt:  turn the phone like a steering wheel
 *      Slide: put a thumb down anywhere on the left and slide it left or right
 *    Throttle and Brake pedals bottom right (they press down while held), gear up and down above them, Esc top centre
 *    (the pit monitor and the game's menu), View top right (the next camera). Where there's no control, a tap is
 *    Enter and a slide up or down the Up and Down keys: the game's menus in the car (a Driving School lesson's "Try
 *    again / Replay / Return to Garage") are worked with those (its Menu Select, Menu Up and Menu Down).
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

    private val modeBtn = Btn(0, 0, "", 0x455A64)   // switches how steering works
    private var steerMode = context.getSharedPreferences("racing_controls", Context.MODE_PRIVATE).getInt("steer_mode", MODE_WHEEL)

    // the wheel: where it is, how far it's turned (radians, + clockwise), and how it's drawn (springs back when let go)
    private var wheelCx = 0f
    private var wheelCy = 0f
    private var wheelR = 0f
    private var wheelAngle = 0f
    private var wheelDrawn = 0f
    private var grabAngle = 0f
    private var lastWheelFrame = 0L
    private val wheelRim = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
    private val wheelFill = Paint(Paint.ANTI_ALIAS_FLAG)

    // tilt: the phone's gravity, turned into screen terms
    private val sensors = context.getSystemService(Context.SENSOR_SERVICE) as SensorManager
    private var tiltOn = false
    private var shownOnScreen = false   // attached and the window visible: the sensor runs only then
    private var tiltSteer = 0f
    private val tiltListener = object : SensorEventListener {
        override fun onSensorChanged(ev: SensorEvent) {
            @Suppress("DEPRECATION")
            val rot = (context.getSystemService(Context.WINDOW_SERVICE) as WindowManager).defaultDisplay.rotation
            val vx = ev.values[0]
            val vy = ev.values[1]
            // the "up" direction (what an accelerometer reads at rest) in the screen's own x (right) and y (up)
            val (sx, sy) = when (rot) {
                Surface.ROTATION_90 -> -vy to vx
                Surface.ROTATION_180 -> -vx to -vy
                Surface.ROTATION_270 -> vy to -vx
                else -> vx to vy
            }
            if (hypot(sx, sy) < 2f) return   // lying nearly flat: no wheel angle to read
            // turning the phone clockwise (steering right) leans "up" towards the screen's left
            var deg = Math.toDegrees(atan2(-sx, sy).toDouble()).toFloat()
            deg = if (abs(deg) < TILT_DEAD_DEG) 0f else deg - TILT_DEAD_DEG * Math.signum(deg)
            val v = (deg / (TILT_LOCK_DEG - TILT_DEAD_DEG)).coerceIn(-1f, 1f)
            if (abs(v - tiltSteer) < 0.004f) return
            tiltSteer = v
            if (steerMode == MODE_TILT && !menuShown) { steer = v; report() }
        }
        override fun onAccuracyChanged(s: Sensor?, a: Int) {}
    }
    private fun updateTilt() {
        val want = steerMode == MODE_TILT && shownOnScreen
        if (want == tiltOn) return
        tiltOn = want
        if (want) {
            val s = sensors.getDefaultSensor(Sensor.TYPE_GRAVITY) ?: sensors.getDefaultSensor(Sensor.TYPE_ACCELEROMETER)
            if (s != null) sensors.registerListener(tiltListener, s, SensorManager.SENSOR_DELAY_GAME)
        } else sensors.unregisterListener(tiltListener)
    }
    private fun nextSteerMode() {
        steerMode = (steerMode + 1) % 3
        context.getSharedPreferences("racing_controls", Context.MODE_PRIVATE).edit().putInt("steer_mode", steerMode).apply()
        steerPointer = -1
        wheelAngle = 0f
        steer = if (steerMode == MODE_TILT) tiltSteer else 0f
        updateTilt()
        report()
    }

    private val keyboardBtn = Btn(0, 0, "\u2328", 0x37474F)   // menus: opens the phone's keyboard
    private var typing = false   // the keyboard is open

    private val gas = RectF()
    private val brake = RectF()
    private var unit = 0f

    // driving state
    private var steerPointer = -1
    private var steerOx = 0f
    private var steerOy = 0f
    private var steer = 0f                  // -1 (left) .. 1 (right)
    private val freeTaps = HashMap<Int, FloatArray>()   // driving: fingers down where there's no control
    private val freeTapAt = HashMap<Int, Long>()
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
    private val ghostRim = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; color = Color.argb(70, 255, 255, 255) }
    private val ridge = Paint(Paint.ANTI_ALIAS_FLAG).apply { strokeCap = Paint.Cap.ROUND; color = Color.argb(90, 0, 0, 0) }
    private val pedalPath = android.graphics.Path()
    private var gasPos = 0f
    private var brakePos = 0f
    private var lastPedalFrame = 0L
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
        modeBtn.apply { r = unit * 0.6f; cx = unit * 1.2f; cy = unit * 1.1f }
        wheelR = unit * 2.3f
        wheelCx = unit * 0.7f + wheelR
        wheelCy = h - unit * 0.7f - wheelR
        keyboardBtn.apply { r = unit * 0.6f; cx = w - unit * 0.9f; cy = h * 0.45f }
    }

    override fun onDraw(canvas: Canvas) {
        menuShown = inMenu()
        if (menuShown) {   // menus: the screen is the control, plus the keyboard button
            fillPaint.color = tint(keyboardBtn.rgb, if (typing) 230 else 150)
            canvas.drawCircle(keyboardBtn.cx, keyboardBtn.cy, keyboardBtn.r, fillPaint)
            rim.strokeWidth = keyboardBtn.r * 0.07f
            canvas.drawCircle(keyboardBtn.cx, keyboardBtn.cy, keyboardBtn.r - rim.strokeWidth / 2, rim)
            text.textSize = keyboardBtn.r * 0.9f
            canvas.drawText(keyboardBtn.label, keyboardBtn.cx, keyboardBtn.cy + text.textSize * 0.36f, text)
            return
        }
        // steering
        val sw = unit * STEER_UNITS
        if (steerMode == MODE_WHEEL) {
            // held: the wheel is where the thumb turned it; let go: it springs back to the centre
            val now = System.nanoTime()
            if (steerPointer >= 0) wheelDrawn = wheelAngle
            else if (wheelDrawn != 0f) {
                val dt = if (lastWheelFrame == 0L) 16f else (now - lastWheelFrame) / 1e6f
                val step = WHEEL_LOCK * dt / WHEEL_RETURN_MS
                wheelDrawn = if (wheelDrawn > 0) maxOf(0f, wheelDrawn - step) else min(0f, wheelDrawn + step)
            }
            lastWheelFrame = if (steerPointer < 0 && wheelDrawn != 0f) now else 0L
            drawWheel(canvas, wheelCx, wheelCy, wheelR, wheelDrawn, if (steerPointer >= 0) 210 else 150)
            if (lastWheelFrame != 0L) postInvalidateOnAnimation()
        } else if (steerMode == MODE_TILT) {
            drawWheel(canvas, unit * 2.0f, height - unit * 2.0f, unit * 1.3f, steer * (PI.toFloat() / 2f), 110)
        } else if (steerPointer >= 0) {
            canvas.drawRoundRect(steerOx - sw, steerOy - unit * 0.35f, steerOx + sw, steerOy + unit * 0.35f, unit * 0.35f, unit * 0.35f, ghost)
            canvas.drawCircle(steerOx + steer * sw, steerOy, unit * 0.6f, knob)
        } else {
            val cy = height - unit * 1.6f
            canvas.drawRoundRect(unit * 0.8f, cy - unit * 0.35f, unit * 0.8f + sw * 2f, cy + unit * 0.35f, unit * 0.35f, unit * 0.35f, ghost)
        }
        drawBtn(canvas, modeBtn.copy(label = when (steerMode) { MODE_WHEEL -> "Wheel"; MODE_TILT -> "Tilt"; else -> "Slide" }), false)
        val holding = held.values.toSet()
        // the pedals travel down while held and spring back up: a short ease each way
        val now = System.nanoTime()
        val step = if (lastPedalFrame == 0L) 1f else ((now - lastPedalFrame) / 1e6f / PEDAL_TRAVEL_MS).coerceIn(0f, 1f)
        lastPedalFrame = now
        gasPos = travel(gasPos, if (PEDAL_GAS in holding) 1f else 0f, step)
        brakePos = travel(brakePos, if (PEDAL_BRAKE in holding) 1f else 0f, step)
        drawPedal(canvas, gas, "GAS", 0x2E7D32, gasPos)
        drawPedal(canvas, brake, "BRAKE", 0xC62828, brakePos)
        if (gasPos != (if (PEDAL_GAS in holding) 1f else 0f) || brakePos != (if (PEDAL_BRAKE in holding) 1f else 0f)) postInvalidateOnAnimation()
        else lastPedalFrame = 0L
        for ((i, b) in buttons.withIndex()) {
            fillPaint.color = tint(b.rgb, if (i in holding) 230 else 140)
            canvas.drawCircle(b.cx, b.cy, b.r, fillPaint)
            rim.strokeWidth = b.r * 0.07f
            canvas.drawCircle(b.cx, b.cy, b.r - rim.strokeWidth / 2, rim)
            text.textSize = if (b.label.length > 1) b.r * 0.55f else b.r * 1.1f
            canvas.drawText(b.label, b.cx, b.cy + text.textSize * 0.36f, text)
        }
    }

    private fun drawBtn(canvas: Canvas, b: Btn, down: Boolean) {
        fillPaint.color = tint(b.rgb, if (down) 230 else 140)
        canvas.drawCircle(b.cx, b.cy, b.r, fillPaint)
        rim.strokeWidth = b.r * 0.07f
        canvas.drawCircle(b.cx, b.cy, b.r - rim.strokeWidth / 2, rim)
        text.textSize = if (b.label.length > 1) b.r * 0.5f else b.r * 1.1f
        canvas.drawText(b.label, b.cx, b.cy + text.textSize * 0.36f, text)
    }

    // A steering wheel turned by a (radians, clockwise): rim, three spokes, hub and a mark at the top
    private fun drawWheel(canvas: Canvas, cx: Float, cy: Float, r: Float, a: Float, alpha: Int) {
        canvas.save()
        canvas.rotate(Math.toDegrees(a.toDouble()).toFloat(), cx, cy)
        val rimW = r * 0.17f
        wheelRim.strokeWidth = rimW
        wheelRim.color = Color.argb(alpha, 38, 38, 42)
        canvas.drawCircle(cx, cy, r - rimW / 2, wheelRim)
        wheelRim.strokeWidth = r * 0.03f
        wheelRim.color = Color.argb(alpha, 200, 200, 210)
        canvas.drawCircle(cx, cy, r - rimW / 2, wheelRim)   // a highlight along the rim
        wheelFill.color = Color.argb(alpha, 70, 70, 78)
        val sp = r * 0.09f
        canvas.drawRoundRect(cx - r + rimW * 0.6f, cy - sp, cx + r - rimW * 0.6f, cy + sp, sp, sp, wheelFill)   // left and right
        canvas.drawRoundRect(cx - sp, cy, cx + sp, cy + r - rimW * 0.6f, sp, sp, wheelFill)                        // down
        wheelFill.color = Color.argb(alpha, 55, 55, 62)
        canvas.drawCircle(cx, cy, r * 0.3f, wheelFill)
        wheelRim.strokeWidth = r * 0.03f
        wheelRim.color = Color.argb(alpha, 160, 160, 170)
        canvas.drawCircle(cx, cy, r * 0.3f, wheelRim)
        wheelFill.color = Color.argb(alpha, 230, 80, 40)   // the top mark: shows how far it's turned
        canvas.drawRoundRect(cx - r * 0.06f, cy - r, cx + r * 0.06f, cy - r + rimW, r * 0.03f, r * 0.03f, wheelFill)
        canvas.restore()
    }

    private fun travel(pos: Float, to: Float, step: Float) =
        if (to > pos) min(to, pos + step) else if (to < pos) maxOf(to, pos - step) else pos

    // A car pedal seen from the driver's seat, hinged at its foot: pressed (p = 1) its plate tips away, so it
    // looks shorter and narrower at the top and its grip ridges close up; the outline shows where it rests.
    private fun drawPedal(canvas: Canvas, r: RectF, label: String, rgb: Int, p: Float) {
        val e = p * p * (3f - 2f * p)   // smoothstep
        val hinge = r.bottom - unit * 0.25f
        val plateH = (hinge - r.top) * (1f - 0.38f * e)
        val top = hinge - plateH
        val inset = r.width() * 0.1f * e
        val corner = unit * 0.25f
        // where it rests, faint, so the travel shows
        ghostRim.strokeWidth = unit * 0.04f
        canvas.drawRoundRect(r.left, r.top, r.right, hinge, corner, corner, ghostRim)
        // the hinge bar
        fillPaint.color = Color.argb(170, 40, 40, 40)
        canvas.drawRoundRect(r.left + r.width() * 0.25f, hinge - unit * 0.05f, r.right - r.width() * 0.25f, r.bottom, unit * 0.1f, unit * 0.1f, fillPaint)
        // the plate: a trapezoid, its top edge further away the more it's pressed
        pedalPath.reset()
        pedalPath.moveTo(r.left + inset, top + corner)
        pedalPath.quadTo(r.left + inset, top, r.left + inset + corner, top)
        pedalPath.lineTo(r.right - inset - corner, top)
        pedalPath.quadTo(r.right - inset, top, r.right - inset, top + corner)
        pedalPath.lineTo(r.right, hinge - corner)
        pedalPath.quadTo(r.right, hinge, r.right - corner, hinge)
        pedalPath.lineTo(r.left + corner, hinge)
        pedalPath.quadTo(r.left, hinge, r.left, hinge - corner)
        pedalPath.close()
        val shade = 1f - 0.3f * e   // tipped away from the light
        val cr = (((rgb shr 16) and 255) * shade).toInt()
        val cg = (((rgb shr 8) and 255) * shade).toInt()
        val cb = ((rgb and 255) * shade).toInt()
        fillPaint.color = Color.argb((140 + 90 * e).toInt(), cr, cg, cb)
        canvas.drawPath(pedalPath, fillPaint)
        rim.strokeWidth = unit * 0.06f
        canvas.drawPath(pedalPath, rim)
        // grip ridges across the plate
        ridge.strokeWidth = unit * 0.07f
        val n = 5
        for (k in 1..n) {
            val f = k / (n + 1f)
            val y = hinge - (hinge - top) * f
            val ins = inset * f + r.width() * 0.16f
            canvas.drawLine(r.left + ins, y, r.right - ins, y, ridge)
        }
        text.textSize = unit * 0.42f
        val ty = top + (hinge - top) * 0.5f + text.textSize * 0.36f
        val bg = text.measureText(label) / 2f + unit * 0.12f
        fillPaint.color = Color.argb(150, 0, 0, 0)
        canvas.drawRoundRect(r.centerX() - bg, ty - text.textSize * 1.0f, r.centerX() + bg, ty + text.textSize * 0.3f, unit * 0.1f, unit * 0.1f, fillPaint)
        canvas.drawText(label, r.centerX(), ty, text)
    }

    // menus come and go without a touch: redraw (and let go of everything) when that changes
    private val menuWatch = object : Runnable {
        override fun run() {
            val m = inMenu()
            if (m != menuShown) { releaseAll(); if (!m) showKeyboard(false); invalidate() }
            postDelayed(this, 200)
        }
    }
    override fun onAttachedToWindow() { super.onAttachedToWindow(); post(menuWatch) }
    override fun onDetachedFromWindow() {
        removeCallbacks(menuWatch); releaseAll()
        shownOnScreen = false; updateTilt()
        super.onDetachedFromWindow()
    }
    override fun onWindowVisibilityChanged(visibility: Int) {
        super.onWindowVisibilityChanged(visibility)
        shownOnScreen = visibility == VISIBLE
        updateTilt()
    }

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
            if (e.pointerCount == 1 && hypot(x - keyboardBtn.cx, y - keyboardBtn.cy) <= keyboardBtn.r * 1.2f) {
                menuPointer = -1
                showKeyboard(!typing)
                return
            }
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
                else if (hypot(x - modeBtn.cx, y - modeBtn.cy) <= modeBtn.r * 1.2f) { nextSteerMode(); return }
                else if (steerPointer < 0 && x < width * 0.55f && steerMode == MODE_SLIDE) { steerPointer = id; steerOx = x; steerOy = y; steer = 0f }
                else if (steerPointer < 0 && steerMode == MODE_WHEEL && hypot(x - wheelCx, y - wheelCy) <= wheelR * 1.25f) {
                    steerPointer = id
                    grabAngle = atan2(y - wheelCy, x - wheelCx)
                    wheelAngle = wheelDrawn   // caught while still springing back
                    steer = (wheelAngle / WHEEL_LOCK).coerceIn(-1f, 1f)
                }
                // nothing here: the game's menus in the car (a Driving School lesson's "Try again / Replay / Return
                // to Garage") are worked with keys: slide up or down to move, tap to choose
                else { freeTaps[id] = floatArrayOf(x, y, y, 0f); freeTapAt[id] = e.eventTime }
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
        if (id == steerPointer && steerMode == MODE_WHEEL) {
            // turn by how far the thumb went round the wheel's centre (too near the centre gives no clear angle)
            if (hypot(x - wheelCx, y - wheelCy) < wheelR * 0.25f) return
            val a = atan2(y - wheelCy, x - wheelCx)
            var d = a - grabAngle
            if (d > PI) d -= (2 * PI).toFloat() else if (d < -PI) d += (2 * PI).toFloat()
            grabAngle = a
            wheelAngle = (wheelAngle + d).coerceIn(-WHEEL_LOCK, WHEEL_LOCK)
            steer = wheelAngle / WHEEL_LOCK
            report()
            return
        }
        if (id == steerPointer) {
            steer = ((x - steerOx) / (unit * STEER_UNITS)).coerceIn(-1f, 1f)
            report()
            invalidate()
            return
        }
        // a finger where there's no control: each short slide up or down is a Menu Up / Menu Down key press
        freeTaps[id]?.let { p0 ->
            val step = unit * 0.8f
            while (y - p0[2] <= -step) { p0[2] -= step; p0[3] = 1f; tapKey(VK_UP) }
            while (y - p0[2] >= step) { p0[2] += step; p0[3] = 1f; tapKey(VK_DOWN) }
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
        if (id == steerPointer) { steerPointer = -1; wheelAngle = 0f; steer = 0f }
        freeTaps.remove(id)?.let { p0 ->
            val t0 = freeTapAt.remove(id) ?: 0L
            // a tap (not a slide): Menu Select
            if (p0[3] == 0f && hypot(x - p0[0], y - p0[1]) <= unit * 0.4f && android.os.SystemClock.uptimeMillis() - t0 <= TAP_MS) tapKey(VK_RETURN)
        }
        held.remove(id)
        report()
    }

    private fun averageY(e: MotionEvent): Float {
        var s = 0f
        for (k in 0 until e.pointerCount) s += e.getY(k)
        return s / e.pointerCount
    }

    // ---- typing: the phone's keyboard, each character pressed as the key that types it on a US keyboard
    init { isFocusableInTouchMode = true }

    private fun showKeyboard(show: Boolean) {
        typing = show
        val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        if (show) { requestFocus(); imm.showSoftInput(this, 0) } else imm.hideSoftInputFromWindow(windowToken, 0)
        invalidate()
    }

    override fun onCheckIsTextEditor() = typing

    override fun onCreateInputConnection(info: EditorInfo): InputConnection {
        info.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS or InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
        info.imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_FLAG_NO_EXTRACT_UI
        return object : BaseInputConnection(this, false) {
            override fun commitText(t: CharSequence, newCursorPosition: Int): Boolean { for (ch in t) typeChar(ch); return true }
            override fun deleteSurroundingText(before: Int, after: Int): Boolean { repeat(maxOf(1, before)) { typeKey(VK_BACK, false) }; return true }
            override fun performEditorAction(action: Int): Boolean { typeKey(VK_RETURN, false); showKeyboard(false); return true }
            override fun sendKeyEvent(ev: KeyEvent): Boolean {
                if (ev.action == KeyEvent.ACTION_DOWN) when (ev.keyCode) {
                    KeyEvent.KEYCODE_DEL -> typeKey(VK_BACK, false)
                    KeyEvent.KEYCODE_ENTER -> { typeKey(VK_RETURN, false); showKeyboard(false) }
                    else -> ev.unicodeChar.takeIf { it > 0 }?.let { typeChar(it.toChar()) }
                }
                return true
            }
        }
    }

    // keys go out one after another, each held long enough for the game to see it in a frame
    private val typeQueue = ArrayDeque<Pair<Int, Boolean>>()   // key, with shift
    private var typeBusy = false
    private fun typeChar(ch: Char) {
        val shifted = "~!@#$%^&*()_+{}|:\"<>?"
        val plain = "`1234567890-=[]\\;',./"
        when {
            ch in 'a'..'z' -> typeKey(ch.uppercaseChar().code, false)
            ch in 'A'..'Z' -> typeKey(ch.code, true)
            ch in '0'..'9' -> typeKey(ch.code, false)
            ch == ' ' -> typeKey(0x20, false)
            ch == '\n' -> typeKey(VK_RETURN, false)
            ch in shifted -> typeKey(VK_OF[plain[shifted.indexOf(ch)]] ?: return, true)
            else -> typeKey(VK_OF[ch] ?: return, false)
        }
    }
    private fun typeKey(vk: Int, shift: Boolean) {
        typeQueue.addLast(vk to shift)
        if (!typeBusy) typeNext()
    }
    private fun typeNext() {
        val (vk, shift) = typeQueue.removeFirstOrNull() ?: run { typeBusy = false; return }
        typeBusy = true
        if (shift) Kiln.setKey(VK_SHIFT, true)
        Kiln.setKey(vk, true)
        postDelayed({
            Kiln.setKey(vk, false)
            if (shift) Kiln.setKey(VK_SHIFT, false)
            postDelayed({ typeNext() }, KEY_GAP_MS)
        }, KEY_HOLD_MS)
    }

    // a key pressed and let go (held long enough for a game that reads the keyboard once a frame to see it)
    private fun tapKey(vk: Int) {
        Kiln.setKey(vk, true)
        postDelayed({ Kiln.setKey(vk, false) }, KEY_HOLD_MS)
    }

    private fun releaseAll() {
        held.clear()
        freeTaps.clear()
        freeTapAt.clear()
        steerPointer = -1
        wheelAngle = 0f
        steer = if (steerMode == MODE_TILT && !inMenu()) tiltSteer else 0f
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
        const val PEDAL_TRAVEL_MS = 70f
        const val PEDAL_GAS = 100
        const val PEDAL_BRAKE = 101
        const val MODE_WHEEL = 0
        const val MODE_TILT = 1
        const val MODE_SLIDE = 2
        val WHEEL_LOCK = (PI * 0.75).toFloat()   // full lock: the wheel turned 135 degrees
        const val WHEEL_RETURN_MS = 140f         // from full lock back to the centre
        const val TILT_LOCK_DEG = 35f            // full lock: the phone turned this far
        const val TILT_DEAD_DEG = 2f             // held straight: a little wobble doesn't steer
        const val STEER_UNITS = 2.6f   // full lock this many units (a tenth of the screen's short side) from the start
        const val VK_ESCAPE = 0x1B
        const val VK_SHIFT = 0x10
        const val VK_UP = 0x26
        const val VK_DOWN = 0x28
        const val CLICK_DELAY_MS = 50L   // after the pointer moves, so the game sees it there before the button
        const val CLICK_MS = 80L
        const val TAP_MS = 400L   // driving: a touch where there's no control, let go within this, is Menu Select
        const val VK_BACK = 0x08
        const val VK_RETURN = 0x0D
        const val KEY_HOLD_MS = 60L
        const val KEY_GAP_MS = 40L
        // a US keyboard's punctuation keys
        val VK_OF = mapOf('`' to 0xC0, '-' to 0xBD, '=' to 0xBB, '[' to 0xDB, ']' to 0xDD, '\\' to 0xDC, ';' to 0xBA,
            '\'' to 0xDE, ',' to 0xBC, '.' to 0xBE, '/' to 0xBF,
            '1' to '1'.code, '2' to '2'.code, '3' to '3'.code, '4' to '4'.code, '5' to '5'.code, '6' to '6'.code,
            '7' to '7'.code, '8' to '8'.code, '9' to '9'.code, '0' to '0'.code)
    }
}
