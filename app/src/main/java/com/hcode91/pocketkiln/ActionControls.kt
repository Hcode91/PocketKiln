package com.hcode91.pocketkiln

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.os.SystemClock
import android.view.MotionEvent
import android.view.View
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min

/**
 * The "action" touch layout (character action games like Devil May Cry 4), reported as an Xbox controller:
 *  - left side: a movement stick that appears where the thumb lands (pushed further = run)
 *  - right side, anywhere off the buttons: tap = melee (Y); flick up = launcher (lock-on + back + melee),
 *    flick right = lunge (lock-on + forward + melee), flick down = jump then an air attack
 *  - five buttons bottom right: Jump (A), Gun (X: tap fires, double-tap keeps it held to charge), Bringer / Style (B),
 *    Lock-On (RB: tap to stay locked on, tap again to let go; double-tap changes target, left stick click),
 *    Exceed (LT)
 *  - two fingers: drag = camera (right stick), tap = reset camera (right stick click), spread apart = Devil Trigger (LB)
 *  - three fingers swiped down = taunt (Back); swipe in from the left edge = next style (d-pad), from the right edge:
 *    up / down = switch weapons (RT / LT)
 *  - Pause (Start) top centre: the pause menu, and skips cutscenes
 *  - in menus (the game says when): tap = confirm (A), swipe = move the highlight (d-pad), two-finger tap = back (B)
 */
class ActionControls(
    context: Context,
    private val onChange: (buttons: Int, lx: Int, ly: Int, rx: Int, ry: Int, lt: Int, rt: Int) -> Unit,
) : View(context) {
    private class Btn(val bit: Int, val label: String, val rgb: Int, var cx: Float = 0f, var cy: Float = 0f, var r: Float = 0f)

    private val jump = Btn(A, "JUMP", 0x2E9E4A)
    private val gun = Btn(X, "GUN", 0x2B6FD6)
    private val bringer = Btn(B, "BRINGER", 0xC8322E)
    private val lock = Btn(RB, "LOCK", 0x9A9AA8)
    private val exceed = Btn(LT_BIT, "EXCEED", 0xE08A1C)
    private val pause = Btn(START, "II", 0xD8B020)
    private val buttons = listOf(jump, gun, bringer, lock, exceed, pause)

    private var unit = 0f
    private var stickR = 0f

    // pointer -> what it's doing
    private val held = HashMap<Int, Btn>()
    private var stickId = -1
    private var stickOx = 0f; private var stickOy = 0f
    private var stickX = 0f; private var stickY = 0f

    // a right-side finger off the buttons: tap or flick (decided when it lifts or moves far enough)
    private var gestId = -1
    private var gestOx = 0f; private var gestOy = 0f
    private var gestAt = 0L
    private var gestDone = false
    private var edge = 0   // -1 started at the left edge, 1 at the right edge

    // several fingers off the controls
    private val free = HashMap<Int, FloatArray>()   // id -> start x, y, current x, y
    private var maxFree = 0
    private var multiAt = 0L
    private var multiDone = false
    private var startSpread = 0f
    private var camX = 0f; private var camY = 0f

    // latched states
    private var lockOn = false
    private var lastLockTap = 0L
    private var gunHeld = false
    private var lastGunTap = 0L
    private var style = 0

    // presses played one after another (combos, taps), each with its stick position
    private class Step(val bits: Int, val lx: Float, val ly: Float, val ms: Long)
    private val steps = ArrayDeque<Step>()
    private var stepBits = 0
    private var stepLx = 0f; private var stepLy = 0f
    private var stepStick = false
    private val nextStep: Runnable = object : Runnable {
        override fun run() {
            val s = steps.removeFirstOrNull()
            if (s == null) { stepBits = 0; stepStick = false; report(); return }
            stepBits = s.bits; stepLx = s.lx; stepLy = s.ly; stepStick = s.lx != 0f || s.ly != 0f
            report()
            postDelayed(this, s.ms)
        }
    }
    private fun play(vararg s: Step) {
        removeCallbacks(nextStep)
        steps.clear(); steps.addAll(s)
        post(nextStep)
    }
    private fun tap(bits: Int) = play(Step(bits, 0f, 0f, PRESS_MS), Step(0, 0f, 0f, 1))

    /** Whether the game is in a menu (or a popup); checked when a finger goes down and a few times a second. */
    private var menuMode = false
    private val poll = object : Runnable {
        override fun run() {
            if (held.isEmpty() && stickId < 0 && free.isEmpty()) {
                val m = Kiln.inMenu() == 1
                if (m != menuMode) { menuMode = m; invalidate() }
            }
            postDelayed(this, 250)
        }
    }
    override fun onAttachedToWindow() { super.onAttachedToWindow(); post(poll) }
    override fun onDetachedFromWindow() { removeCallbacks(poll); removeCallbacks(nextStep); super.onDetachedFromWindow() }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        unit = min(w, h) / 10f
        stickR = unit * 1.5f
        jump.apply { r = unit * 1.0f; cx = w - unit * 1.7f; cy = h - unit * 1.6f }
        gun.apply { r = unit * 0.85f; cx = jump.cx - unit * 2.3f; cy = h - unit * 1.2f }
        bringer.apply { r = unit * 0.85f; cx = gun.cx - unit * 0.3f; cy = gun.cy - unit * 2.2f }
        lock.apply { r = unit * 0.8f; cx = jump.cx + unit * 0.1f; cy = jump.cy - unit * 2.4f }
        exceed.apply { r = unit * 0.7f; cx = lock.cx - unit * 0.3f; cy = lock.cy - unit * 2.1f }
        pause.apply { r = unit * 0.5f; cx = w / 2f; cy = unit * 0.8f }
    }

    private val fill = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rim = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; color = Color.argb(170, 255, 255, 255) }
    private fun tint(rgb: Int, a: Int) = Color.argb(a, (rgb shr 16) and 255, (rgb shr 8) and 255, rgb and 255)

    // ---------------------------------------------------------------- button symbols, drawn in white at each button's size
    private val ink = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(235, 255, 255, 255) }
    private val pen = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(235, 255, 255, 255); style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND; strokeJoin = Paint.Join.ROUND
    }
    private val path = Path()
    private val box = RectF()

    private fun icon(c: Canvas, b: Btn) {
        val s = b.r   // drawn in a square of about ±0.5 r around the centre
        val x = b.cx; val y = b.cy
        pen.strokeWidth = s * 0.11f
        fun line(x0: Float, y0: Float, x1: Float, y1: Float) = c.drawLine(x + x0 * s, y + y0 * s, x + x1 * s, y + y1 * s, pen)
        fun rect(l: Float, t: Float, r: Float, bt: Float, round: Float = 0.06f) {
            box.set(x + l * s, y + t * s, x + r * s, y + bt * s)
            c.drawRoundRect(box, round * s, round * s, ink)
        }
        path.reset()
        when {
            menuMode && b === jump -> {   // OK: a tick
                path.moveTo(x - 0.36f * s, y + 0.02f * s); path.lineTo(x - 0.1f * s, y + 0.28f * s); path.lineTo(x + 0.38f * s, y - 0.26f * s)
                pen.strokeWidth = s * 0.14f; c.drawPath(path, pen)
            }
            menuMode && b === bringer -> {   // Back: an arrow turning back
                path.moveTo(x + 0.34f * s, y + 0.3f * s); path.lineTo(x + 0.34f * s, y + 0.02f * s)
                path.quadTo(x + 0.34f * s, y - 0.16f * s, x + 0.14f * s, y - 0.16f * s); path.lineTo(x - 0.3f * s, y - 0.16f * s)
                pen.strokeWidth = s * 0.13f; c.drawPath(path, pen)
                path.reset()
                path.moveTo(x - 0.42f * s, y - 0.16f * s); path.lineTo(x - 0.16f * s, y - 0.38f * s); path.lineTo(x - 0.16f * s, y + 0.06f * s); path.close()
                c.drawPath(path, ink)
            }
            b === jump -> {   // two chevrons rising from the ground
                pen.strokeWidth = s * 0.13f
                for (dy in floatArrayOf(-0.3f, -0.04f)) {
                    path.reset()
                    path.moveTo(x - 0.28f * s, y + (dy + 0.2f) * s); path.lineTo(x, y + (dy - 0.08f) * s); path.lineTo(x + 0.28f * s, y + (dy + 0.2f) * s)
                    c.drawPath(path, pen)
                }
                pen.strokeWidth = s * 0.11f
                line(-0.34f, 0.38f, 0.34f, 0.38f)
            }
            b === gun -> {   // a pistol, pointing right
                rect(-0.44f, -0.22f, 0.44f, -0.04f, 0.04f)                          // barrel and slide
                path.moveTo(x - 0.4f * s, y - 0.06f * s); path.lineTo(x - 0.12f * s, y - 0.06f * s)   // grip, raked back
                path.lineTo(x - 0.2f * s, y + 0.42f * s); path.lineTo(x - 0.46f * s, y + 0.42f * s); path.close()
                c.drawPath(path, ink)
                pen.strokeWidth = s * 0.07f
                path.reset()   // trigger guard
                path.moveTo(x - 0.12f * s, y - 0.04f * s); path.quadTo(x - 0.1f * s, y + 0.2f * s, x + 0.08f * s, y - 0.04f * s)
                c.drawPath(path, pen)
            }
            b === bringer -> {   // a grabbing hand: palm, and fingers hooked like claws
                rect(-0.3f, 0f, 0.18f, 0.4f, 0.12f)
                pen.strokeWidth = s * 0.09f
                for ((fx, top) in listOf(-0.25f to -0.3f, -0.1f to -0.4f, 0.04f to -0.38f, 0.16f to -0.26f)) {
                    path.reset()
                    path.moveTo(x + fx * s, y + 0.04f * s); path.lineTo(x + fx * s, y + (top + 0.12f) * s)
                    path.quadTo(x + fx * s, y + top * s, x + (fx + 0.1f) * s, y + (top + 0.04f) * s)   // claw tip
                    c.drawPath(path, pen)
                }
                path.reset()   // thumb
                path.moveTo(x + 0.16f * s, y + 0.24f * s); path.quadTo(x + 0.42f * s, y + 0.16f * s, x + 0.42f * s, y - 0.04f * s)
                c.drawPath(path, pen)
            }
            b === lock -> {   // a target: ring, sight marks, and a centre dot that fills in while locked on
                pen.strokeWidth = s * 0.08f
                c.drawCircle(x, y, 0.3f * s, pen)
                line(0f, -0.46f, 0f, -0.18f); line(0f, 0.18f, 0f, 0.46f); line(-0.46f, 0f, -0.18f, 0f); line(0.18f, 0f, 0.46f, 0f)
                if (lockOn) c.drawCircle(x, y, 0.1f * s, ink) else { pen.strokeWidth = s * 0.05f; c.drawCircle(x, y, 0.07f * s, pen) }
            }
            b === exceed -> {   // a lightning bolt: revving the sword's power
                path.moveTo(x + 0.08f * s, y - 0.46f * s); path.lineTo(x - 0.26f * s, y + 0.06f * s); path.lineTo(x - 0.02f * s, y + 0.06f * s)
                path.lineTo(x - 0.1f * s, y + 0.46f * s); path.lineTo(x + 0.26f * s, y - 0.08f * s); path.lineTo(x + 0.02f * s, y - 0.08f * s)
                path.close()
                c.drawPath(path, ink)
            }
            b === pause -> {   // two bars
                rect(-0.3f, -0.34f, -0.08f, 0.34f); rect(0.08f, -0.34f, 0.3f, 0.34f)
            }
        }
    }

    override fun onDraw(canvas: Canvas) {
        val down = currentBits()
        for (b in buttons) {
            if (menuMode && b !== pause && b !== jump && b !== bringer) continue   // menus: Pause, Confirm and Back only
            val on = down and b.bit != 0 || (b === lock && lockOn) || (b === gun && gunHeld)
            fill.color = tint(b.rgb, if (on) 230 else 120)
            canvas.drawCircle(b.cx, b.cy, b.r, fill)
            rim.strokeWidth = b.r * if ((b === lock && lockOn) || (b === gun && gunHeld)) 0.16f else 0.07f
            canvas.drawCircle(b.cx, b.cy, b.r - rim.strokeWidth / 2, rim)
            icon(canvas, b)
        }
        if (menuMode) return
        if (stickId >= 0) {
            fill.color = tint(0x2B6FD6, 70)
            canvas.drawCircle(stickOx, stickOy, stickR, fill)
            fill.color = Color.argb(140, 255, 255, 255)
            canvas.drawCircle(stickOx + stickX * stickR, stickOy + stickY * stickR, stickR * 0.42f, fill)
        } else {
            fill.color = tint(0x2B6FD6, 40)
            canvas.drawCircle(unit * 2.6f, height - unit * 2.6f, stickR, fill)
        }
    }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        val i = e.actionIndex
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> down(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_MOVE -> for (k in 0 until e.pointerCount) move(e.getPointerId(k), e.getX(k), e.getY(k))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> up(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_CANCEL -> {
                held.clear(); free.clear(); stickId = -1; gestId = -1; stickX = 0f; stickY = 0f; camX = 0f; camY = 0f
            }
        }
        report()
        invalidate()
        return true
    }

    private fun down(id: Int, x: Float, y: Float) {
        if (held.isEmpty() && stickId < 0 && free.isEmpty()) menuMode = Kiln.inMenu() == 1
        for (b in buttons) {
            if (menuMode && b !== pause && b !== jump && b !== bringer) continue
            if (hypot(x - b.cx, y - b.cy) < b.r * 1.2f) { pressButton(id, b); return }
        }
        if (!menuMode && x < width * 0.45f && stickId < 0 && x > width * EDGE) {
            stickId = id; stickOx = x; stickOy = y; stickX = 0f; stickY = 0f
            return
        }
        // a free finger: a tap / flick / edge swipe, or one of several (camera, pinch, three-finger swipe)
        free[id] = floatArrayOf(x, y, x, y)
        if (free.size == 1) {
            gestId = id; gestOx = x; gestOy = y; gestAt = SystemClock.uptimeMillis(); gestDone = false
            edge = if (x < width * EDGE) -1 else if (x > width * (1 - EDGE)) 1 else 0
            maxFree = 1; multiDone = false
        } else {
            gestId = -1   // no longer a single-finger gesture
            maxFree = maxOf(maxFree, free.size)
            if (free.size == 2) {
                multiAt = SystemClock.uptimeMillis(); multiDone = false
                startSpread = spread()
                val c = centre(); camOx = c[0]; camOy = c[1]
            }
        }
    }
    private var camOx = 0f; private var camOy = 0f

    private fun pressButton(id: Int, b: Btn) {
        val now = SystemClock.uptimeMillis()
        when {
            b === lock && !menuMode -> {
                if (now - lastLockTap < DOUBLE_MS) { lockOn = !lockOn; tap(LS) }   // double-tap: undo the toggle, change target
                else lockOn = !lockOn
                lastLockTap = now
            }
            b === gun -> {
                if (now - lastGunTap < DOUBLE_MS) gunHeld = !gunHeld   // double-tap: keep it held (charging)
                else if (gunHeld) gunHeld = false
                lastGunTap = now
                held[id] = b
            }
            else -> held[id] = b
        }
    }

    private fun spread(): Float {
        val p = free.values.toList()
        return if (p.size < 2) 0f else hypot(p[0][2] - p[1][2], p[0][3] - p[1][3])
    }
    private fun centre(): FloatArray {
        val p = free.values.toList()
        return floatArrayOf(p.map { it[2] }.average().toFloat(), p.map { it[3] }.average().toFloat())
    }

    private fun move(id: Int, x: Float, y: Float) {
        if (id == stickId) {
            var dx = (x - stickOx) / stickR
            var dy = (y - stickOy) / stickR
            val len = hypot(dx, dy)
            if (len > 1f) { dx /= len; dy /= len; stickOx = x - dx * stickR; stickOy = y - dy * stickR }
            stickX = dx; stickY = dy
            return
        }
        val f = free[id] ?: return
        f[2] = x; f[3] = y
        if (id == gestId && !gestDone) {
            val dx = x - gestOx
            val dy = y - gestOy
            if (hypot(dx, dy) > unit * FLICK_UNITS) {
                gestDone = true
                if (menuMode) menuFlick(dx, dy)
                else if (edge != 0 && abs(dx) > abs(dy) * 0.5f) edgeSwipe(dx, dy)
                else flick(dx, dy)
            }
            return
        }
        if (free.size == 2 && !menuMode && !multiDone) {
            if (spread() - startSpread > unit * 2f) { multiDone = true; camX = 0f; camY = 0f; tap(LB); return }   // spread: Devil Trigger
            val c = centre()
            camX = ((c[0] - camOx) / (unit * 1.5f)).coerceIn(-1f, 1f)
            camY = ((c[1] - camOy) / (unit * 1.5f)).coerceIn(-1f, 1f)
            if (abs(camX) < 0.15f) camX = 0f
            if (abs(camY) < 0.15f) camY = 0f
        } else if (free.size >= 3 && !multiDone) {
            val down = free.values.all { it[3] - it[1] > unit * 1.5f }
            if (down) { multiDone = true; camX = 0f; camY = 0f; tap(BACK) }   // three fingers down: taunt
        }
    }

    private fun up(id: Int, x: Float, y: Float) {
        if (id == stickId) { stickId = -1; stickX = 0f; stickY = 0f; return }
        held.remove(id)?.let { return }
        val f = free.remove(id) ?: return
        val quick = SystemClock.uptimeMillis() - gestAt < TAP_MS
        if (id == gestId) {
            gestId = -1
            if (!gestDone && quick) {
                if (menuMode) tap(A) else tap(Y)
            }
        }
        if (free.isEmpty()) {
            if (maxFree == 2 && !multiDone && SystemClock.uptimeMillis() - multiAt < TAP_MS && camX == 0f && camY == 0f && hypot(f[2] - f[0], f[3] - f[1]) < unit) {
                tap(if (menuMode) B else RS)   // two-finger tap: back in menus, reset the camera in play
            }
            camX = 0f; camY = 0f; maxFree = 0
        }
    }

    /** A flick on the right side: a move made of lock-on, a stick direction and melee. */
    private fun flick(dx: Float, dy: Float) {
        val keep = if (lockOn) RB else 0
        when {
            abs(dy) > abs(dx) && dy < 0 -> play(   // up: launcher (lock-on + back + melee)
                Step(RB, 0f, 1f, 60), Step(RB or Y, 0f, 1f, PRESS_MS), Step(keep, 0f, 0f, 1))
            abs(dx) >= abs(dy) && dx > 0 -> play(  // right: lunge (lock-on + forward + melee)
                Step(RB, 0f, -1f, 60), Step(RB or Y, 0f, -1f, PRESS_MS), Step(keep, 0f, 0f, 1))
            abs(dy) > abs(dx) && dy > 0 -> play(   // down: jump, then an air attack
                Step(A, 0f, 0f, PRESS_MS), Step(0, 0f, 0f, 120), Step(Y, 0f, 0f, PRESS_MS), Step(0, 0f, 0f, 1))
            else -> tap(Y)
        }
    }

    /** In from the left edge: next style (Trickster, Swordmaster, Gunslinger, Royal Guard); right edge: weapons. */
    private fun edgeSwipe(dx: Float, dy: Float) {
        if (edge < 0 && dx > 0) {
            style = (style + 1) % 4
            tap(intArrayOf(UP, RIGHT, LEFT, DOWN)[style])
        } else if (edge > 0 && dx < 0) {
            tap(if (dy < 0) RT_BIT else LT_BIT)
        } else flick(dx, dy)
    }

    /** In menus a swipe moves the highlight one step (with the d-pad: DMC4's menus ignore a quick stick push). */
    private fun menuFlick(dx: Float, dy: Float) {
        tap(if (abs(dx) > abs(dy)) (if (dx > 0) RIGHT else LEFT) else (if (dy > 0) DOWN else UP))
        gestOx += dx; gestOy += dy
        gestDone = false   // keep swiping for more steps
    }

    private fun currentBits(): Int {
        var b = held.values.fold(0) { a, x -> a or x.bit } or stepBits
        if (lockOn && !menuMode) b = b or RB
        if (gunHeld && !menuMode) b = b or X
        return b
    }

    private fun report() {
        val b = currentBits()
        val sx = if (stepStick) stepLx else stickX
        val sy = if (stepStick) stepLy else stickY
        val lt = if (b and LT_BIT != 0) 255 else 0
        val rt = if (b and RT_BIT != 0) 255 else 0
        onChange(b and 0xFFFF, (sx * 32767).toInt(), (-sy * 32767).toInt(), (camX * 32767).toInt(), (-camY * 32767).toInt(), lt, rt)
    }

    private companion object {
        // XInput button bits; the triggers are carried in bits above the 16 XInput ones and sent as trigger values
        const val UP = 0x0001; const val DOWN = 0x0002; const val LEFT = 0x0004; const val RIGHT = 0x0008
        const val START = 0x0010; const val BACK = 0x0020; const val LS = 0x0040; const val RS = 0x0080
        const val LB = 0x0100; const val RB = 0x0200; const val A = 0x1000; const val B = 0x2000; const val X = 0x4000; const val Y = 0x8000
        const val LT_BIT = 0x10000; const val RT_BIT = 0x20000
        const val PRESS_MS = 70L
        const val TAP_MS = 300L
        const val DOUBLE_MS = 300L
        const val FLICK_UNITS = 1.1f
        const val EDGE = 0.04f
    }
}
