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
 *  - driving:
 *      steering, one of three ways switched with the button above it (remembered):
 *        Wheel: a steering wheel bottom left; put a thumb on it and turn it (it centres itself when let go)
 *        Tilt:  turn the phone like a steering wheel
 *        Slide: put a thumb down anywhere on the left and slide it left or right
 *      GAS and BRAKE pedals bottom right, pressed as far as where the thumb is on them (the top fifth is all the
 *      way), both at once if wanted; PANIC BRAKE is the brake all the way; + and - shift
 *      PIT panel top left: arrows for the game's menus in the car (the pit menu, a lesson's result), Pit Request,
 *      Speed Limiter; HUD panel top right: Headlights, the HUD/LCD display, Mirror, Camera; Esc top centre
 *      where there's no control: flick up or down to shift, tap for Enter (the menus' Select), two fingers slid
 *      left or right to look that way, a two-finger tap to look behind, three fingers swiped down for Esc
 * What it sends is a controller's (an Xbox 360 pad, which the runtime's DirectInput controller is): steering on the
 * left stick's X, throttle on its Y (up), the brake on the right stick's Y (down), A and B to shift up and down;
 * everything else is the key the game's controls use for it.
 */
class RacingControls(
    context: Context,
    private val onChange: (buttons: Int, lx: Int, ly: Int, ry: Int) -> Unit,
) : View(context) {
    // A button: round (r > 0) or a rectangle (box); held while a finger is on it
    private data class Btn(val bit: Int, val vk: Int, val label: String, val rgb: Int, var cx: Float = 0f, var cy: Float = 0f,
                           var r: Float = 0f, val box: RectF = RectF(), val icon: Int = 0) {
        fun hit(x: Float, y: Float) = if (r > 0f) hypot(x - cx, y - cy) <= r * 1.2f else box.contains(x, y)
    }

    private val shiftUp = Btn(0x1000, 0, "+", 0)       // A
    private val shiftDown = Btn(0x2000, 0, "−", 0)   // B
    private val esc = Btn(0, VK_ESCAPE, "", 0, icon = ICON_PAUSE)
    // the PIT panel: the menu keys (Menu Up / Down / Inc / Dec), Pit Request (Pit In Request), Speed Limiter
    private val padUp = Btn(0, VK_UP, "", 0, icon = ICON_UP)
    private val padDown = Btn(0, VK_DOWN, "", 0, icon = ICON_DOWN)
    private val padLeft = Btn(0, VK_LEFT, "", 0, icon = ICON_LEFT)
    private val padRight = Btn(0, VK_RIGHT, "", 0, icon = ICON_RIGHT)
    private val pitReq = Btn(0, VK_9, "", 0, icon = ICON_PIT)
    private val limiter = Btn(0, VK_L, "", 0, icon = ICON_LIMITER)
    // the HUD group: Headlights, Display Mode (the in-car display), Toggle Mirror, Change View
    private val lights = Btn(0, VK_H, "", 0, icon = ICON_HEADLIGHTS)
    private val hud = Btn(0, VK_SPACE, "", 0, icon = ICON_DISPLAY)
    private val mirror = Btn(0, VK_1, "", 0, icon = ICON_MIRROR)
    private val camera = Btn(0, VK_SHIFT, "", 0, icon = ICON_CAMERA)
    private val panic = Btn(0, 0, "", 0, icon = ICON_PANIC)
    private val buttons = listOf(shiftUp, shiftDown, esc, padUp, padDown, padLeft, padRight, pitReq, limiter, lights, hud, mirror, camera, panic)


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

    private val keyboardBtn = Btn(0, 0, "\u2328", 0)   // menus: opens the phone's keyboard
    private var typing = false   // the keyboard is open

    private val gas = RectF()
    private val brake = RectF()
    private var unit = 0f

    // driving state
    private var steerPointer = -1
    private var steerOx = 0f
    private var steerOy = 0f
    private var steer = 0f                  // -1 (left) .. 1 (right)
    private val freeTaps = HashMap<Int, FloatArray>()   // driving: fingers down where there's no control: x, y at the start
    private val freeTapAt = HashMap<Int, Long>()
    private var gesture = 0              // the most fingers down together where there's no control, since the first
    private var gestureDone = false      // what they did has been done (a look, a shift, Esc): the rest is ignored
    private var lookKey = 0              // the look key held by a two-finger slide
    private val held = HashMap<Int, Int>()  // pointer -> what it holds: PEDAL_GAS, PEDAL_BRAKE or a button index
    private val depth = HashMap<Int, Float>()   // pointer on a pedal -> how far it presses it, 0..1
    private var pulseBits = 0            // pad buttons pressed for a moment (a flick's shift)
    private val keysDown = HashSet<Int>()
    private val keyDownAt = HashMap<Int, Long>()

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
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = ICON; textAlign = Paint.Align.CENTER; isFakeBoldText = true }
    private val ghost = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(80, 22, 23, 25) }
    private val ridge = Paint(Paint.ANTI_ALIAS_FLAG).apply { strokeCap = Paint.Cap.ROUND; color = Color.argb(110, 8, 8, 9) }
    private val pedalPath = android.graphics.Path()
    private var gasPos = 0f
    private var brakePos = 0f
    private var lastPedalFrame = 0L
    private val knob = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(150, 70, 72, 76) }


    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        unit = min(w, h) / 10f
        // as in a car: the throttle narrow and tall, the brake wide and shorter
        val gw = unit * 1.6f
        val gh = unit * 4.4f
        gas.set(w - unit * 0.6f - gw, h - unit * 0.6f - gh, w - unit * 0.6f, h - unit * 0.6f)
        brake.set(gas.left - unit * 0.5f - unit * 2.4f, gas.top + unit * 1.3f, gas.left - unit * 0.5f, gas.bottom)
        shiftUp.apply { r = unit * 0.6f; cx = gas.centerX(); cy = gas.top - unit * 1.0f }
        shiftDown.apply { r = unit * 0.6f; cx = brake.centerX(); cy = brake.top - unit * 1.0f }
        esc.apply { r = unit * 0.55f; cx = w / 2f; cy = unit * 0.8f }
        wheelR = unit * 2.3f
        wheelCx = unit * 0.7f + wheelR
        wheelCy = h - unit * 0.7f - wheelR
        modeBtn.apply { r = unit * 0.5f; cx = wheelCx + wheelR + unit * 0.6f; cy = h - unit * 0.9f }   // beside the wheel
        // top left: the arrows, then Pit Request and Speed Limiter beside them
        val pcx = unit * 2.05f
        val pcy = unit * 3.3f   // below PocketKiln's frame-rate readout in the corner
        val pr = unit * 0.5f
        padUp.apply { r = pr; cx = pcx; cy = pcy - unit * 1.05f }
        padDown.apply { r = pr; cx = pcx; cy = pcy + unit * 1.05f }
        padLeft.apply { r = pr; cx = pcx - unit * 1.05f; cy = pcy }
        padRight.apply { r = pr; cx = pcx + unit * 1.05f; cy = pcy }
        pitReq.apply { r = unit * 0.6f; cx = unit * 7.6f; cy = unit * 1.1f }
        limiter.apply { r = unit * 0.6f; cx = unit * 9.0f; cy = unit * 1.1f }
        // top right: Headlights, HUD / LCD, Mirror, Camera in a row
        for ((k, b) in listOf(camera, mirror, hud, lights).withIndex()) b.apply { r = unit * 0.6f; cx = w - unit * 1.1f - k * unit * 1.45f; cy = unit * 1.1f }
        // PANIC BRAKE beside the brake pedal
        panic.apply { r = unit * 0.75f; cx = brake.left - unit * 1.2f; cy = h - unit * 1.45f }
        keyboardBtn.apply { r = unit * 0.6f; cx = w - unit * 0.9f; cy = h * 0.45f }
    }

    override fun onDraw(canvas: Canvas) {
        menuShown = inMenu()
        if (menuShown) {   // menus: the screen is the control, plus the keyboard button
            fillPaint.color = if (typing) BTN_DOWN else BTN_UP
            canvas.drawCircle(keyboardBtn.cx, keyboardBtn.cy, keyboardBtn.r, fillPaint)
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
        drawBtn(canvas, modeBtn.copy(icon = when (steerMode) { MODE_WHEEL -> ICON_WHEEL; MODE_TILT -> ICON_TILT; else -> ICON_SLIDE }), false)
        val holding = held.values.toSet()
        // the pedals travel down while held and spring back up: a short ease each way
        val now = System.nanoTime()
        val step = if (lastPedalFrame == 0L) 1f else ((now - lastPedalFrame) / 1e6f / PEDAL_TRAVEL_MS).coerceIn(0f, 1f)
        lastPedalFrame = now
        val gasTo = pedalAmount(PEDAL_GAS)
        val brakeTo = pedalAmount(PEDAL_BRAKE)
        gasPos = travel(gasPos, gasTo, step)
        brakePos = travel(brakePos, brakeTo, step)
        drawPedal(canvas, gas, gasPos)
        drawPedal(canvas, brake, brakePos)
        if (gasPos != gasTo || brakePos != brakeTo) postInvalidateOnAnimation()
        else lastPedalFrame = 0L
        for ((i, b) in buttons.withIndex()) drawBtn(canvas, b, i in holding)
    }

    // a control: a see-through dark disc (lighter while pressed), no border, with its symbol or label in light grey
    private fun drawBtn(canvas: Canvas, b: Btn, down: Boolean) {
        fillPaint.color = if (down) BTN_DOWN else BTN_UP
        canvas.drawCircle(b.cx, b.cy, b.r, fillPaint)
        if (b.icon != 0) drawIcon(canvas, b.icon, b.cx, b.cy, b.r * 0.55f)
        else {
            text.textSize = if (b.label.length > 1) b.r * 0.5f else b.r * 1.0f
            canvas.drawText(b.label, b.cx, b.cy + text.textSize * 0.36f, text)
        }
    }

    private val iconLine = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND; strokeJoin = Paint.Join.ROUND; color = ICON }
    private val iconFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = ICON }
    private val iconPath = android.graphics.Path()
    private val iconRect = RectF()

    // The symbol for what a control is, s = half its size
    private fun drawIcon(canvas: Canvas, icon: Int, cx: Float, cy: Float, s: Float) {
        iconLine.strokeWidth = s * 0.14f
        val p = iconPath
        p.reset()
        when (icon) {
            ICON_UP, ICON_DOWN, ICON_LEFT, ICON_RIGHT -> {   // a solid triangle pointing that way
                val a = s * 0.7f
                when (icon) {
                    ICON_UP -> { p.moveTo(cx, cy - a); p.lineTo(cx + a, cy + a * 0.6f); p.lineTo(cx - a, cy + a * 0.6f) }
                    ICON_DOWN -> { p.moveTo(cx, cy + a); p.lineTo(cx + a, cy - a * 0.6f); p.lineTo(cx - a, cy - a * 0.6f) }
                    ICON_LEFT -> { p.moveTo(cx - a, cy); p.lineTo(cx + a * 0.6f, cy - a); p.lineTo(cx + a * 0.6f, cy + a) }
                    else -> { p.moveTo(cx + a, cy); p.lineTo(cx - a * 0.6f, cy - a); p.lineTo(cx - a * 0.6f, cy + a) }
                }
                p.close()
                canvas.drawPath(p, iconFill)
            }
            ICON_PIT -> {   // a pit board: "PIT" on a sign on a post
                iconRect.set(cx - s, cy - s * 0.75f, cx + s, cy + s * 0.35f)
                canvas.drawRoundRect(iconRect, s * 0.15f, s * 0.15f, iconLine)
                canvas.drawLine(cx, cy + s * 0.35f, cx, cy + s * 0.95f, iconLine)
                text.textSize = s * 0.72f
                canvas.drawText("PIT", cx, cy - s * 0.2f + text.textSize * 0.36f, text)
            }
            ICON_LIMITER -> {   // a speedo dial with its needle held low and a bar across: the limiter's symbol
                iconRect.set(cx - s, cy - s * 0.85f, cx + s, cy + s * 1.15f)
                canvas.drawArc(iconRect, 150f, 240f, false, iconLine)
                val ang = Math.toRadians(215.0)
                canvas.drawLine(cx, cy + s * 0.15f, cx + (s * 0.75f * Math.cos(ang)).toFloat(), cy + s * 0.15f + (s * 0.75f * Math.sin(ang)).toFloat(), iconLine)
                canvas.drawCircle(cx, cy + s * 0.15f, s * 0.12f, iconFill)
                canvas.drawLine(cx - s * 0.55f, cy + s * 0.75f, cx + s * 0.55f, cy + s * 0.75f, iconLine)
            }
            ICON_HEADLIGHTS -> {   // the dashboard headlamp: a lamp facing left with its beams
                iconRect.set(cx - s * 0.2f, cy - s * 0.7f, cx + s * 1.0f, cy + s * 0.7f)
                p.moveTo(cx + s * 0.2f, cy - s * 0.7f)
                p.arcTo(iconRect, -90f, 180f)
                p.close()
                canvas.drawPath(p, iconLine)
                for (k in -1..1) {
                    val y = cy + k * s * 0.45f
                    canvas.drawLine(cx - s * 0.15f, y, cx - s * 0.95f, y + s * 0.18f, iconLine)
                }
            }
            ICON_DISPLAY -> {   // the display in the car: a screen with a rev bar and readouts
                iconRect.set(cx - s, cy - s * 0.65f, cx + s, cy + s * 0.65f)
                canvas.drawRoundRect(iconRect, s * 0.25f, s * 0.25f, iconLine)
                for (k in 0 until 4) {
                    val x = cx - s * 0.6f + k * s * 0.4f
                    canvas.drawLine(x, cy + s * 0.3f, x, cy + s * 0.3f - s * (0.15f + 0.13f * k), iconLine)
                }
            }
            ICON_MIRROR -> {   // a rear-view mirror on its stem
                canvas.drawLine(cx, cy - s * 0.95f, cx, cy - s * 0.45f, iconLine)
                iconRect.set(cx - s, cy - s * 0.45f, cx + s, cy + s * 0.5f)
                canvas.drawRoundRect(iconRect, s * 0.45f, s * 0.45f, iconLine)
            }
            ICON_CAMERA -> {   // a video camera
                iconRect.set(cx - s, cy - s * 0.5f, cx + s * 0.35f, cy + s * 0.5f)
                canvas.drawRoundRect(iconRect, s * 0.15f, s * 0.15f, iconLine)
                p.moveTo(cx + s * 0.4f, cy - s * 0.05f); p.lineTo(cx + s, cy - s * 0.45f); p.lineTo(cx + s, cy + s * 0.45f); p.lineTo(cx + s * 0.4f, cy + s * 0.05f)
                p.close()
                canvas.drawPath(p, iconFill)
            }
            ICON_PANIC -> {   // the brake warning light: (!) in a circle with the drum's arcs either side
                canvas.drawCircle(cx, cy, s * 0.6f, iconLine)
                iconRect.set(cx - s * 0.95f, cy - s * 0.85f, cx + s * 0.95f, cy + s * 0.85f)
                canvas.drawArc(iconRect, 135f, 90f, false, iconLine)
                canvas.drawArc(iconRect, -45f, 90f, false, iconLine)
                canvas.drawLine(cx, cy - s * 0.35f, cx, cy + s * 0.08f, iconLine)
                canvas.drawCircle(cx, cy + s * 0.3f, s * 0.08f, iconFill)
            }
            ICON_PAUSE -> {   // pause: Esc, the game's menu
                canvas.drawRoundRect(cx - s * 0.5f, cy - s * 0.6f, cx - s * 0.15f, cy + s * 0.6f, s * 0.08f, s * 0.08f, iconFill)
                canvas.drawRoundRect(cx + s * 0.15f, cy - s * 0.6f, cx + s * 0.5f, cy + s * 0.6f, s * 0.08f, s * 0.08f, iconFill)
            }
            ICON_TILT -> {   // a phone turned like a wheel
                canvas.save()
                canvas.rotate(-20f, cx, cy)
                iconRect.set(cx - s, cy - s * 0.5f, cx + s, cy + s * 0.5f)
                canvas.drawRoundRect(iconRect, s * 0.2f, s * 0.2f, iconLine)
                canvas.restore()
            }
            ICON_SLIDE -> {   // a thumb slid left or right
                canvas.drawLine(cx - s, cy, cx + s, cy, iconLine)
                p.moveTo(cx - s, cy); p.lineTo(cx - s * 0.55f, cy - s * 0.4f); p.moveTo(cx - s, cy); p.lineTo(cx - s * 0.55f, cy + s * 0.4f)
                p.moveTo(cx + s, cy); p.lineTo(cx + s * 0.55f, cy - s * 0.4f); p.moveTo(cx + s, cy); p.lineTo(cx + s * 0.55f, cy + s * 0.4f)
                canvas.drawPath(p, iconLine)
            }
            ICON_WHEEL -> {   // a small steering wheel
                canvas.drawCircle(cx, cy, s * 0.85f, iconLine)
                canvas.drawLine(cx - s * 0.85f, cy, cx + s * 0.85f, cy, iconLine)
                canvas.drawLine(cx, cy, cx, cy + s * 0.85f, iconLine)
                canvas.drawCircle(cx, cy, s * 0.22f, iconFill)
            }
        }
    }

    // how far a pedal is pressed: the furthest of the fingers on it (PANIC BRAKE is the brake all the way)
    private fun pedalAmount(pedal: Int): Float {
        var v = 0f
        for ((id, what) in held) {
            if (what == pedal) v = maxOf(v, depth[id] ?: 1f)
            if (pedal == PEDAL_BRAKE && what >= 0 && what < buttons.size && buttons[what] === panic) v = 1f
        }
        return v
    }

    // where a finger is on a pedal: its foot is a light press, the top fifth all the way
    private fun depthAt(r: RectF, y: Float): Float {
        val hinge = r.bottom - unit * 0.25f
        return ((hinge - y) / ((hinge - r.top) * 0.8f)).coerceIn(MIN_PRESS, 1f)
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
        wheelRim.color = Color.argb(alpha / 3, 200, 200, 210)
        canvas.drawCircle(cx, cy, r - rimW / 2, wheelRim)   // a faint sheen along the rim
        wheelFill.color = Color.argb(alpha, 70, 70, 78)
        val sp = r * 0.09f
        canvas.drawRoundRect(cx - r + rimW * 0.6f, cy - sp, cx + r - rimW * 0.6f, cy + sp, sp, sp, wheelFill)   // left and right
        canvas.drawRoundRect(cx - sp, cy, cx + sp, cy + r - rimW * 0.6f, sp, sp, wheelFill)                        // down
        wheelFill.color = Color.argb(alpha, 55, 55, 62)
        canvas.drawCircle(cx, cy, r * 0.3f, wheelFill)
        wheelFill.color = Color.argb(alpha, 230, 80, 40)   // the top mark: shows how far it's turned
        canvas.drawRoundRect(cx - r * 0.06f, cy - r, cx + r * 0.06f, cy - r + rimW, r * 0.03f, r * 0.03f, wheelFill)
        canvas.restore()
    }

    private fun travel(pos: Float, to: Float, step: Float) =
        if (to > pos) min(to, pos + step) else if (to < pos) maxOf(to, pos - step) else pos

    // A car pedal seen from the driver's seat, hinged at its foot: a dark metal plate with rubber grip ridges. Pressed
    // (p = 1) it tips away, so it looks shorter and narrower at the top and its ridges close up.
    private fun drawPedal(canvas: Canvas, r: RectF, p: Float) {
        val e = p * p * (3f - 2f * p)   // smoothstep
        val hinge = r.bottom - unit * 0.25f
        val plateH = (hinge - r.top) * (1f - 0.38f * e)
        val top = hinge - plateH
        val inset = r.width() * 0.1f * e
        val corner = unit * 0.25f
        // the arm it pivots on
        fillPaint.color = Color.argb(120, 20, 20, 22)
        canvas.drawRoundRect(r.left + r.width() * 0.3f, hinge - unit * 0.05f, r.right - r.width() * 0.3f, r.bottom, unit * 0.1f, unit * 0.1f, fillPaint)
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
        val g = (78 - 20 * e).toInt()   // darker as it tips away from the light
        fillPaint.color = Color.argb((140 + 50 * e).toInt(), g, g, g + 3)
        canvas.drawPath(pedalPath, fillPaint)
        // rubber grip ridges across the plate
        ridge.strokeWidth = unit * 0.11f
        val n = maxOf(4, (plateH / (unit * 0.55f)).toInt())
        for (k in 1..n) {
            val f = k / (n + 1f)
            val y = hinge - (hinge - top) * f
            val ins = inset * f + unit * 0.28f
            canvas.drawLine(r.left + ins, y, r.right - ins, y, ridge)
        }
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
            gas.contains(x, y) -> { held[id] = PEDAL_GAS; depth[id] = depthAt(gas, y) }
            brake.contains(x, y) -> { held[id] = PEDAL_BRAKE; depth[id] = depthAt(brake, y) }
            else -> {
                val b = buttons.indexOfFirst { it.hit(x, y) }
                if (b >= 0) held[id] = b
                else if (hypot(x - modeBtn.cx, y - modeBtn.cy) <= modeBtn.r * 1.2f) { nextSteerMode(); return }
                else if (steerPointer < 0 && x < width * 0.55f && steerMode == MODE_SLIDE) { steerPointer = id; steerOx = x; steerOy = y; steer = 0f }
                else if (steerPointer < 0 && steerMode == MODE_WHEEL && hypot(x - wheelCx, y - wheelCy) <= wheelR * 1.25f) {
                    steerPointer = id
                    grabAngle = atan2(y - wheelCy, x - wheelCx)
                    wheelAngle = wheelDrawn   // caught while still springing back
                    steer = (wheelAngle / WHEEL_LOCK).coerceIn(-1f, 1f)
                }
                // nothing here: gestures (a tap, a flick, two or three fingers)
                else {
                    if (freeTaps.isEmpty()) { gesture = 0; gestureDone = false }
                    freeTaps[id] = floatArrayOf(x, y)
                    freeTapAt[id] = e.eventTime
                    gesture = maxOf(gesture, freeTaps.size)
                }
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
        if (id in freeTaps) { freeMove(e); return }
        // a finger on a pedal presses it as far as where it is, and can slide across to the other
        val now = held[id]
        if (now == PEDAL_GAS || now == PEDAL_BRAKE) {
            val to = if (gas.contains(x, y)) PEDAL_GAS else if (brake.contains(x, y)) PEDAL_BRAKE else now
            held[id] = to
            depth[id] = depthAt(if (to == PEDAL_GAS) gas else brake, y)
            report()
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
        freeTaps[id]?.let { p0 -> freeUp(id, x - p0[0], y - p0[1]) }
        held.remove(id)
        depth.remove(id)
        report()
    }

    // ---- gestures where there's no control. One finger: a tap is Enter (the game's Menu Select), a flick up or down
    // shifts. Two: slid left or right they look that way for as long as they stay, a quick tap looks behind. Three:
    // swiped down, Esc.
    private fun freeMove(e: MotionEvent) {
        if (gesture < 2 || gestureDone && gesture != 2) return
        var dx = 0f
        var dy = 0f
        var n = 0
        for (k in 0 until e.pointerCount) {
            val p0 = freeTaps[e.getPointerId(k)] ?: continue
            dx += e.getX(k) - p0[0]; dy += e.getY(k) - p0[1]; n++
        }
        if (n == 0) return
        dx /= n; dy /= n
        if (gesture == 2) {
            val want = if (dx <= -LOOK_UNITS * unit) VK_LOOK_LEFT else if (dx >= LOOK_UNITS * unit) VK_LOOK_RIGHT else 0
            if (want != 0) gestureDone = true
            if (want != lookKey) { lookKey = want; report() }
        } else if (gesture >= 3 && dy >= SWIPE_UNITS * unit && !gestureDone) {
            gestureDone = true
            tapKey(VK_ESCAPE)
        }
    }

    private fun freeUp(id: Int, dx: Float, dy: Float) {
        val t0 = freeTapAt.remove(id) ?: 0L
        freeTaps.remove(id)
        val quick = android.os.SystemClock.uptimeMillis() - t0 <= TAP_MS
        if (gesture == 1) {
            if (quick && hypot(dx, dy) <= unit * 0.4f) tapKey(VK_RETURN)                      // tap: Menu Select
            else if (quick && abs(dy) >= FLICK_UNITS * unit && abs(dy) > 2f * abs(dx))          // flick: shift
                pulse(if (dy < 0) shiftUp.bit else shiftDown.bit)
        } else if (gesture == 2 && !gestureDone && quick && hypot(dx, dy) <= unit * 0.5f) {
            gestureDone = true                                                                  // two-finger tap: look behind
            Kiln.setKey(VK_LOOK_BACK, true)
            postDelayed({ Kiln.setKey(VK_LOOK_BACK, false) }, LOOK_BACK_MS)
        }
        if (freeTaps.isEmpty() && lookKey != 0) { lookKey = 0; report() }
    }

    // a pad button pressed for a moment
    private fun pulse(bit: Int) {
        pulseBits = pulseBits or bit
        report()
        postDelayed({ pulseBits = pulseBits and bit.inv(); report() }, KEY_HOLD_MS * 2)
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
        depth.clear()
        freeTaps.clear()
        freeTapAt.clear()
        lookKey = 0
        steerPointer = -1
        wheelAngle = 0f
        steer = if (steerMode == MODE_TILT && !inMenu()) tiltSteer else 0f
        menuPointer = -1
        report()
    }

    private fun report() {
        val holding = held.values.toSet()
        var bits = pulseBits
        val keys = HashSet<Int>()
        for ((i, b) in buttons.withIndex()) if (i in holding) { bits = bits or b.bit; if (b.vk != 0) keys.add(b.vk) }
        if (lookKey != 0) keys.add(lookKey)
        // throttle up the left stick, brake down the right one: each by how far its pedal is pressed, both at once
        val ly = (pedalAmount(PEDAL_GAS) * 32767).toInt()
        val ry = -(pedalAmount(PEDAL_BRAKE) * 32767).toInt()
        onChange(bits, (steer * 32767).toInt(), ly, ry)
        val now = android.os.SystemClock.uptimeMillis()
        for (k in keysDown) if (k !in keys) {
            // let go: but held at least long enough for the game to see it in a frame
            val left = KEY_HOLD_MS - (now - (keyDownAt[k] ?: 0L))
            if (left <= 0) Kiln.setKey(k, false)
            else postDelayed({ if (k !in keysDown) Kiln.setKey(k, false) }, left)
        }
        for (k in keys) if (k !in keysDown) { Kiln.setKey(k, true); keyDownAt[k] = now }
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
        const val VK_UP = 0x26      // the game's Menu Up
        const val VK_DOWN = 0x28    // Menu Down
        const val VK_LEFT = 0x25    // Menu Dec
        const val VK_RIGHT = 0x27   // Menu Inc
        const val VK_9 = 0x39       // Pit In Request
        const val VK_L = 0x4C       // Speed Limiter
        const val VK_H = 0x48       // Headlights
        const val VK_SPACE = 0x20   // Display Mode
        const val VK_1 = 0x31       // Toggle Mirror
        const val VK_LOOK_LEFT = 0x56    // V: Look Left
        const val VK_LOOK_RIGHT = 0x4E   // N: Look Right
        const val VK_LOOK_BACK = 0x42    // B: Rear Look
        const val LOOK_BACK_MS = 900L
        const val LOOK_UNITS = 1.0f    // two fingers slid this far look left or right
        const val SWIPE_UNITS = 1.5f   // three fingers swiped this far down: Esc
        const val FLICK_UNITS = 1.0f   // a quick slide this far up or down: shift
        const val MIN_PRESS = 0.08f    // the lightest press of a pedal
        // the look: see-through dark grey controls with light grey symbols
        val BTN_UP = Color.argb(105, 22, 23, 25)
        val BTN_DOWN = Color.argb(170, 70, 72, 76)
        val ICON = Color.argb(205, 215, 217, 220)
        const val ICON_UP = 1
        const val ICON_DOWN = 2
        const val ICON_LEFT = 3
        const val ICON_RIGHT = 4
        const val ICON_PIT = 5
        const val ICON_LIMITER = 6
        const val ICON_HEADLIGHTS = 7
        const val ICON_DISPLAY = 8
        const val ICON_MIRROR = 9
        const val ICON_CAMERA = 10
        const val ICON_PANIC = 11
        const val ICON_PAUSE = 12
        const val ICON_WHEEL = 13
        const val ICON_TILT = 14
        const val ICON_SLIDE = 15
        const val CLICK_DELAY_MS = 50L   // after the pointer moves, so the game sees it there before the button
        const val CLICK_MS = 80L
        const val TAP_MS = 400L   // driving: where there's no control, a touch let go within this is a tap or a flick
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
