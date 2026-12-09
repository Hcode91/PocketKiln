package com.hcode91.pocketkiln

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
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
 *
 * The "dpad" layout (games driven by a d-pad) is simpler: a fixed d-pad bottom left (eight directions, slide between
 * them), Confirm (A) and Back (B) bottom right, Pause (Start) top centre.
 *
 * The "native" layout draws nothing: you touch the game itself. A tap asks the game's runtime what's under the finger
 * (an arrow, an option, a menu line...) and presses what that takes; holding still holds Confirm, a two-finger tap is
 * Back, a swipe presses that direction. Pause is the phone's back gesture (see GameActivity).
 */
class TouchControls(
    context: Context,
    private val onChange: (buttons: Int, lx: Int, ly: Int) -> Unit,
    private val onKey: (vk: Int, down: Boolean) -> Unit,
    private val layout: String = "sadx",
) : View(context) {
    private val dpadMode = layout == "dpad"
    private val nativeMode = layout == "native"

    /** A pad button (bit) or, when vk != 0, a keyboard key. */
    private data class Btn(
        val bit: Int, val icon: Icon, val rgb: Int, val vk: Int = 0,
        var cx: Float = 0f, var cy: Float = 0f, var r: Float = 0f,
    )
    private enum class Icon { JUMP, ACTION, WHISTLE, PAUSE, CONFIRM, BACK }

    // Colours of the three playable leads: Sonic blue, Tails orange, Knuckles red, plus ring gold
    private val jump = Btn(0x1000, Icon.JUMP, 0x1E5FE0)
    private val action = Btn(0x2000, Icon.ACTION, 0xF39A1E)
    private val whistle = Btn(0x8000, Icon.WHISTLE, 0xD9262B)
    private val pause = Btn(0x0010, Icon.PAUSE, 0xF2C41C)
    // d-pad layout: Confirm and Back in the reds and magentas of NO-SKIN's menus
    private val confirm = Btn(0x1000, Icon.CONFIRM, 0xE0442A)
    private val back = Btn(0x2000, Icon.BACK, 0xB81FB8)
    private val buttons = if (dpadMode) listOf(confirm, back, pause) else listOf(jump, action, whistle, pause)
    private var dpadPointer = -1
    private var dpadBits = 0
    private var dpadCx = 0f
    private var dpadCy = 0f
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

    private val stickRgb = 0x1E5FE0
    private val ghost = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = tint(stickRgb, 45) }
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = tint(stickRgb, 80) }
    private val pressed = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(150, 255, 255, 255) }
    private val btnFill = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rim = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; color = Color.argb(170, 255, 255, 255) }
    private val glyph = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(235, 255, 255, 255) }
    private val glyphLine = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE; color = Color.argb(235, 255, 255, 255)
        strokeCap = Paint.Cap.ROUND; strokeJoin = Paint.Join.ROUND
    }
    private val path = Path()
    private val oval = RectF()

    private fun tint(rgb: Int, alpha: Int) = Color.argb(alpha, (rgb shr 16) and 255, (rgb shr 8) and 255, rgb and 255)

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        unit = min(w, h) / 10f
        stickR = unit * 1.5f
        jump.apply { r = unit * 1.05f; cx = w - unit * 1.9f; cy = h - unit * 1.9f }
        action.apply { r = unit * 0.75f; cx = jump.cx - unit * 2.4f; cy = h - unit * 1.3f }
        whistle.apply { r = unit * 0.6f; cx = jump.cx - unit * 0.3f; cy = jump.cy - unit * 2.3f }
        pause.apply { r = unit * 0.5f; cx = w / 2f; cy = unit * 0.8f }
        confirm.apply { r = unit * 0.95f; cx = w - unit * 1.7f; cy = h - unit * 2.4f }
        back.apply { r = unit * 0.8f; cx = confirm.cx - unit * 2.3f; cy = h - unit * 1.4f }
        dpadCx = unit * 2.7f; dpadCy = h - unit * 2.7f
    }

    override fun onDraw(canvas: Canvas) {
        if (nativeMode) return
        if (dpadMode) drawDpad(canvas)
        else if (menuMode) {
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
            val down = mask and b.bit != 0
            btnFill.color = tint(b.rgb, if (down) 230 else 140)
            canvas.drawCircle(b.cx, b.cy, b.r, btnFill)
            rim.strokeWidth = b.r * 0.07f
            canvas.drawCircle(b.cx, b.cy, b.r - rim.strokeWidth / 2, rim)
            drawIcon(canvas, b)
        }
    }

    /** A plus-shaped d-pad; the pressed directions light up. */
    private fun drawDpad(canvas: Canvas) {
        val arm = stickR * 0.95f   // centre to the end of an arm
        val half = stickR * 0.33f  // half the arm's width
        val base = tint(0x2A2A33, 150)
        btnFill.color = base
        oval.set(dpadCx - half, dpadCy - arm, dpadCx + half, dpadCy + arm)
        canvas.drawRoundRect(oval, half * 0.4f, half * 0.4f, btnFill)
        oval.set(dpadCx - arm, dpadCy - half, dpadCx + arm, dpadCy + half)
        canvas.drawRoundRect(oval, half * 0.4f, half * 0.4f, btnFill)
        // lit arms
        btnFill.color = tint(0xE0442A, 200)
        if (dpadBits and 0x1 != 0) { oval.set(dpadCx - half, dpadCy - arm, dpadCx + half, dpadCy - half); canvas.drawRoundRect(oval, half * 0.4f, half * 0.4f, btnFill) }
        if (dpadBits and 0x2 != 0) { oval.set(dpadCx - half, dpadCy + half, dpadCx + half, dpadCy + arm); canvas.drawRoundRect(oval, half * 0.4f, half * 0.4f, btnFill) }
        if (dpadBits and 0x4 != 0) { oval.set(dpadCx - arm, dpadCy - half, dpadCx - half, dpadCy + half); canvas.drawRoundRect(oval, half * 0.4f, half * 0.4f, btnFill) }
        if (dpadBits and 0x8 != 0) { oval.set(dpadCx + half, dpadCy - half, dpadCx + arm, dpadCy + half); canvas.drawRoundRect(oval, half * 0.4f, half * 0.4f, btnFill) }
        // small arrowheads on each arm
        val t = half * 0.55f
        val d = arm - half * 0.9f
        for ((dx, dy) in listOf(0f to -1f, 0f to 1f, -1f to 0f, 1f to 0f)) {
            val tx = dpadCx + dx * (d + t * 0.5f)
            val ty = dpadCy + dy * (d + t * 0.5f)
            path.reset()
            path.moveTo(tx, ty)
            path.lineTo(tx - dx * t - dy * t, ty - dy * t - dx * t)
            path.lineTo(tx - dx * t + dy * t, ty - dy * t + dx * t)
            path.close()
            canvas.drawPath(path, glyph)
        }
        rim.strokeWidth = half * 0.12f
    }

    /** Which d-pad directions a finger at (x, y) presses: eight directions around the centre. */
    private fun dpadAt(x: Float, y: Float): Int {
        val dx = x - dpadCx
        val dy = y - dpadCy
        if (hypot(dx, dy) < stickR * 0.22f) return 0
        val a = Math.toDegrees(kotlin.math.atan2(-dy.toDouble(), dx.toDouble())).let { if (it < 0) it + 360 else it }
        val sector = ((a + 22.5) / 45).toInt() % 8   // 0 right, 1 up-right, 2 up, ... 7 down-right
        return when (sector) {
            0 -> 0x8; 1 -> 0x8 or 0x1; 2 -> 0x1; 3 -> 0x1 or 0x4
            4 -> 0x4; 5 -> 0x4 or 0x2; 6 -> 0x2; else -> 0x2 or 0x8
        }
    }

    /** Simple white symbols: an up arrow to jump, a curling spin arrow for action, a whistle, pause bars. */
    private fun drawIcon(canvas: Canvas, b: Btn) {
        val s = b.r * 0.5f   // icon half-size
        val x = b.cx
        val y = b.cy
        path.reset()
        when (b.icon) {
            Icon.JUMP -> {
                path.moveTo(x, y - s)
                path.lineTo(x + s * 0.85f, y - s * 0.05f)
                path.lineTo(x + s * 0.32f, y - s * 0.05f)
                path.lineTo(x + s * 0.32f, y + s * 0.9f)
                path.lineTo(x - s * 0.32f, y + s * 0.9f)
                path.lineTo(x - s * 0.32f, y - s * 0.05f)
                path.lineTo(x - s * 0.85f, y - s * 0.05f)
                path.close()
                canvas.drawPath(path, glyph)
            }
            Icon.ACTION -> {
                // three-quarter circle with an arrowhead: a spin
                glyphLine.strokeWidth = s * 0.28f
                val rr = s * 0.78f
                oval.set(x - rr, y - rr, x + rr, y + rr)
                canvas.drawArc(oval, -60f, 280f, false, glyphLine)
                val a = Math.toRadians(-60.0)
                val ex = x + rr * Math.cos(a).toFloat()
                val ey = y + rr * Math.sin(a).toFloat()
                val h = s * 0.45f
                path.moveTo(ex + h * 0.9f, ey + h * 0.15f)
                path.lineTo(ex - h * 0.35f, ey - h * 0.85f)
                path.lineTo(ex - h * 0.55f, ey + h * 0.75f)
                path.close()
                canvas.drawPath(path, glyph)
            }
            Icon.WHISTLE -> {
                // round body with a mouthpiece to the left and sound lines to the upper right
                val br = s * 0.52f
                val bx = x + s * 0.1f
                val by = y + s * 0.25f
                canvas.drawCircle(bx, by, br, glyph)
                oval.set(x - s * 0.95f, by - br, bx, by - br * 0.25f)
                canvas.drawRoundRect(oval, br * 0.2f, br * 0.2f, glyph)
                glyphLine.strokeWidth = s * 0.14f
                canvas.drawLine(x + s * 0.55f, y - s * 0.45f, x + s * 0.8f, y - s * 0.75f, glyphLine)
                canvas.drawLine(x + s * 0.72f, y - s * 0.15f, x + s * 1.0f, y - s * 0.28f, glyphLine)
                canvas.drawLine(x + s * 0.25f, y - s * 0.6f, x + s * 0.32f, y - s * 0.95f, glyphLine)
            }
            Icon.CONFIRM -> {
                glyphLine.strokeWidth = s * 0.3f
                path.moveTo(x - s * 0.7f, y + s * 0.02f)
                path.lineTo(x - s * 0.18f, y + s * 0.55f)
                path.lineTo(x + s * 0.75f, y - s * 0.5f)
                canvas.drawPath(path, glyphLine)
            }
            Icon.BACK -> {
                // a hooked arrow turning back to the left
                glyphLine.strokeWidth = s * 0.26f
                val rr = s * 0.55f
                oval.set(x - rr * 0.6f, y - rr, x + rr * 1.4f, y + rr)
                canvas.drawArc(oval, -90f, 180f, false, glyphLine)
                canvas.drawLine(x + rr * 0.4f, y + rr, x - rr * 0.3f, y + rr, glyphLine)
                val h = s * 0.42f
                path.moveTo(x - rr * 0.3f - h * 1.1f, y - rr)
                path.lineTo(x - rr * 0.3f + h * 0.2f, y - rr - h * 0.85f)
                path.lineTo(x - rr * 0.3f + h * 0.2f, y - rr + h * 0.85f)
                path.close()
                canvas.drawPath(path, glyph)
                canvas.drawLine(x - rr * 0.3f, y - rr, x + rr * 0.4f, y - rr, glyphLine)
            }
            Icon.PAUSE -> {
                val bw = s * 0.28f
                val bh = s * 0.75f
                oval.set(x - s * 0.5f, y - bh, x - s * 0.5f + bw, y + bh)
                canvas.drawRoundRect(oval, bw * 0.3f, bw * 0.3f, glyph)
                oval.set(x + s * 0.5f - bw, y - bh, x + s * 0.5f, y + bh)
                canvas.drawRoundRect(oval, bw * 0.3f, bw * 0.3f, glyph)
            }
        }
    }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        if (nativeMode) return nativeTouch(e)
        val i = e.actionIndex
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> press(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_MOVE -> for (k in 0 until e.pointerCount) move(e.getPointerId(k), e.getX(k), e.getY(k))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> release(e.getPointerId(i))
            MotionEvent.ACTION_CANCEL -> {
                dpadPointer = -1; dpadBits = 0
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
            if (!dpadMode && !nativeMode && stickPointer < 0 && camPointer < 0 && menuPointer < 0) {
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
        if (dpadMode) {
            if (x < width / 2f && dpadPointer < 0) { dpadPointer = id; dpadBits = dpadAt(x, y) }
            return
        }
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
        if (id == dpadPointer) { dpadBits = dpadAt(x, y); return }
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
        if (id == dpadPointer) { dpadPointer = -1; dpadBits = 0; return }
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

    // ---- native touch: the game itself is the control ----
    private var downX = 0f
    private var downY = 0f
    private var downAt = 0L
    private var fingers = 0
    private var twoFinger = false
    private var holding = false
    private var swiped = false
    private val holdA = Runnable {
        if (fingers == 1 && !twoFinger && !swiped) { holding = true; sequenceBits = 0x1000; report() }
    }
    private var sequenceBits = 0
    private val queue = ArrayDeque<Int>()
    private val nextPress: Runnable = object : Runnable {
        override fun run() {
            if (sequenceBits != 0 && !holding) { sequenceBits = 0; report(); postDelayed(this, PRESS_MS); return }
            val b = queue.removeFirstOrNull() ?: return
            sequenceBits = b
            report()
            postDelayed(this, PRESS_MS)
        }
    }

    /** Presses one after another, each held long enough for the game to see it. */
    private fun play(keys: String) {
        for (ch in keys) {
            queue.addLast(when (ch) { 'L' -> 0x0004; 'R' -> 0x0008; 'U' -> 0x0001; 'D' -> 0x0002; 'B' -> 0x2000; 'S' -> 0x0010; else -> 0x1000 })
        }
        removeCallbacks(nextPress)
        post(nextPress)
    }

    /** The phone's back gesture: the game's pause menu. */
    fun pause() = play("S")

    private fun nativeTouch(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                fingers = 1; twoFinger = false; holding = false; swiped = false
                downX = e.x; downY = e.y; downAt = android.os.SystemClock.uptimeMillis()
                postDelayed(holdA, HOLD_MS)
            }
            MotionEvent.ACTION_POINTER_DOWN -> { fingers = e.pointerCount; if (fingers == 2) twoFinger = true; removeCallbacks(holdA) }
            MotionEvent.ACTION_MOVE -> {
                val dx = e.x - downX
                val dy = e.y - downY
                if (!swiped && !holding && !twoFinger && hypot(dx, dy) > minOf(width, height) / 10f) {
                    swiped = true
                    removeCallbacks(holdA)
                    play(if (abs(dx) > abs(dy)) (if (dx > 0) "R" else "L") else (if (dy > 0) "D" else "U"))
                }
            }
            MotionEvent.ACTION_POINTER_UP -> fingers = e.pointerCount - 1
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                removeCallbacks(holdA)
                val quick = android.os.SystemClock.uptimeMillis() - downAt < HOLD_MS
                when {
                    holding -> { holding = false; sequenceBits = 0; report() }
                    e.actionMasked == MotionEvent.ACTION_CANCEL -> Unit
                    twoFinger -> play("B")
                    !swiped && quick -> play(Kiln.touchTap64(downX, downY))
                }
                fingers = 0
            }
        }
        return true
    }

    private fun report() {
        val mask = held.values.fold(0) { a, b -> a or b } or pulseBits or dpadBits or sequenceBits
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
        const val PRESS_MS = 70L   // one press in a tap's sequence, and the gap after it
        const val HOLD_MS = 400L   // a touch held this long holds Confirm
    }
}
