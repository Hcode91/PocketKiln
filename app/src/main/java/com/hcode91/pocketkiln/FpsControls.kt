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
 * Touch controls for PC games played with a keyboard and mouse ("fps" layout):
 *  - left half: a movement stick that appears where the thumb lands and holds W / A / S / D
 *  - right half: drag to move the mouse (look around, or move the cursor in menus); a quick tap clicks
 *  - buttons on the right hold the mouse buttons or keys while pressed; dragging a finger that holds
 *    Fire also moves the mouse, so you can aim while firing
 *  - Esc top centre
 * Which keys the buttons press comes from the game's config ("fps_buttons"), with SWAT 4's as the default.
 */
class FpsControls(
    context: Context,
    buttonSpec: List<Pair<String, String>> = emptyList(),
) : View(context) {
    /** key: a Windows virtual-key code, or MOUSE_L / MOUSE_R for the mouse buttons */
    private data class Btn(val label: String, val key: Int, val rgb: Int, var cx: Float = 0f, var cy: Float = 0f, var r: Float = 0f)

    private val buttons: List<Btn> = (buttonSpec.ifEmpty { DEFAULT }).map { (label, key) -> Btn(label, keyCode(key), colourFor(key)) }
    private val esc = Btn("Esc", 0x1B, 0x8A8A8A)
    private val all = buttons + esc

    private var unit = 0f
    private var stickR = 0f
    private var stickPointer = -1
    private var stickOx = 0f
    private var stickOy = 0f
    private var stickX = 0f
    private var stickY = 0f
    private val wasd = BooleanArray(4) // W A S D

    private var lookPointer = -1
    private var lookLx = 0f
    private var lookLy = 0f
    private var lookStartX = 0f
    private var lookStartY = 0f
    private var lookDownAt = 0L
    private var lookMoved = false
    private var remX = 0f
    private var remY = 0f

    private val held = HashMap<Int, Btn>() // pointer id -> button
    private val heldLast = HashMap<Int, Pair<Float, Float>>()

    private val ghost = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(40, 255, 255, 255) }
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(70, 255, 255, 255) }
    private val knob = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(150, 255, 255, 255) }
    private val btnFill = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rim = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; color = Color.argb(170, 255, 255, 255) }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(235, 255, 255, 255); textAlign = Paint.Align.CENTER; isFakeBoldText = true }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        unit = min(w, h) / 10f
        stickR = unit * 1.5f
        rim.strokeWidth = unit * 0.05f
        // a fan of buttons in the bottom right corner: the first (Fire) biggest, in the corner
        val spots = listOf(
            Triple(1.9f, 1.9f, 1.05f), Triple(4.3f, 1.3f, 0.75f), Triple(1.6f, 4.3f, 0.75f),
            Triple(3.8f, 3.5f, 0.65f), Triple(6.1f, 1.1f, 0.6f), Triple(1.3f, 6.2f, 0.6f),
            Triple(5.6f, 3.0f, 0.55f), Triple(3.4f, 5.6f, 0.55f),
        )
        buttons.forEachIndexed { k, b ->
            val s = spots[min(k, spots.size - 1)]
            b.r = unit * s.third; b.cx = w - unit * s.first; b.cy = h - unit * s.second
        }
        esc.apply { r = unit * 0.5f; cx = w / 2f; cy = unit * 0.8f }
    }

    override fun onDraw(canvas: Canvas) {
        if (stickPointer >= 0) {
            canvas.drawCircle(stickOx, stickOy, stickR, fill)
            canvas.drawCircle(stickOx + stickX * stickR, stickOy + stickY * stickR, stickR * 0.42f, knob)
        } else {
            canvas.drawCircle(unit * 2.6f, height - unit * 2.6f, stickR, ghost)
        }
        val down = held.values.toSet()
        for (b in all) {
            btnFill.color = Color.argb(if (b in down) 200 else 110, (b.rgb shr 16) and 255, (b.rgb shr 8) and 255, b.rgb and 255)
            canvas.drawCircle(b.cx, b.cy, b.r, btnFill)
            canvas.drawCircle(b.cx, b.cy, b.r, rim)
            text.textSize = min(b.r * 0.62f, unit * 0.42f)
            canvas.drawText(b.label, b.cx, b.cy + text.textSize * 0.36f, text)
        }
    }

    private fun hit(x: Float, y: Float): Btn? =
        all.firstOrNull { hypot(x - it.cx, y - it.cy) <= it.r * 1.15f }

    private fun press(b: Btn, down: Boolean) {
        when (b.key) {
            MOUSE_L -> Kiln.mouseButton(0, down)
            MOUSE_R -> Kiln.mouseButton(1, down)
            MOUSE_M -> Kiln.mouseButton(2, down)
            WHEEL_UP -> if (down) Kiln.mouseWheel(1)
            WHEEL_DOWN -> if (down) Kiln.mouseWheel(-1)
            else -> Kiln.setKey(b.key, down)
        }
    }

    private fun moveMouse(dx: Float, dy: Float) {
        val s = SENSITIVITY * 1000f / width.coerceAtLeast(1)
        remX += dx * s; remY += dy * s
        val ix = remX.toInt(); val iy = remY.toInt()
        if (ix != 0 || iy != 0) {
            remX -= ix; remY -= iy
            Kiln.mouseMove(ix, iy)
        }
    }

    private fun setStick(x: Float, y: Float) {
        var dx = (x - stickOx) / stickR
        var dy = (y - stickOy) / stickR
        val m = hypot(dx, dy)
        if (m > 1f) { dx /= m; dy /= m }
        stickX = dx; stickY = dy
        val want = booleanArrayOf(dy < -DEAD, dx < -DEAD, dy > DEAD, dx > DEAD)
        for (k in 0..3) if (want[k] != wasd[k]) { wasd[k] = want[k]; Kiln.setKey(WASD[k], want[k]) }
    }

    private fun releaseStick() {
        stickPointer = -1; stickX = 0f; stickY = 0f
        for (k in 0..3) if (wasd[k]) { wasd[k] = false; Kiln.setKey(WASD[k], false) }
    }

    override fun onTouchEvent(ev: MotionEvent): Boolean {
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = ev.actionIndex
                val id = ev.getPointerId(i)
                val x = ev.getX(i); val y = ev.getY(i)
                val b = hit(x, y)
                if (b != null) {
                    held[id] = b; heldLast[id] = x to y
                    press(b, true)
                } else if (x < width / 2f && stickPointer < 0) {
                    stickPointer = id; stickOx = x; stickOy = y; setStick(x, y)
                } else if (lookPointer < 0) {
                    lookPointer = id; lookLx = x; lookLy = y; lookStartX = x; lookStartY = y
                    lookDownAt = ev.eventTime; lookMoved = false
                }
                invalidate()
            }
            MotionEvent.ACTION_MOVE -> {
                for (i in 0 until ev.pointerCount) {
                    val id = ev.getPointerId(i)
                    val x = ev.getX(i); val y = ev.getY(i)
                    when {
                        id == stickPointer -> setStick(x, y)
                        id == lookPointer -> {
                            if (!lookMoved && hypot(x - lookStartX, y - lookStartY) > unit * 0.25f) lookMoved = true
                            moveMouse(x - lookLx, y - lookLy)
                            lookLx = x; lookLy = y
                        }
                        held[id]?.key == MOUSE_L -> {   // aim while firing
                            heldLast[id]?.let { (lx, ly) -> moveMouse(x - lx, y - ly) }
                            heldLast[id] = x to y
                        }
                    }
                }
                invalidate()
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                val cancel = ev.actionMasked == MotionEvent.ACTION_CANCEL
                val ids = if (cancel) (0 until ev.pointerCount).map { ev.getPointerId(it) } else listOf(ev.getPointerId(ev.actionIndex))
                for (id in ids) {
                    held.remove(id)?.let { press(it, false) }
                    heldLast.remove(id)
                    if (id == stickPointer) releaseStick()
                    if (id == lookPointer) {
                        lookPointer = -1
                        if (!cancel && !lookMoved && ev.eventTime - lookDownAt < TAP_MS) {
                            Kiln.mouseButton(0, true)
                            postDelayed({ Kiln.mouseButton(0, false) }, 60)
                        }
                    }
                }
                invalidate()
            }
        }
        return true
    }

    companion object {
        const val MOUSE_L = -1
        const val MOUSE_R = -2
        const val MOUSE_M = -3
        const val WHEEL_UP = -4
        const val WHEEL_DOWN = -5
        private const val DEAD = 0.35f
        private const val TAP_MS = 250L
        private const val SENSITIVITY = 1.6f
        private val WASD = intArrayOf(0x57, 0x41, 0x53, 0x44)
        // SWAT 4: Fire, Command (right button opens the command menu), Use / comply (F), Reload (R),
        // Crouch (C), default command (Space), lean left / right (Q / E)
        private val DEFAULT = listOf(
            "Fire" to "mouse_l", "Cmd" to "mouse_r", "Use" to "F", "Reload" to "R",
            "Space" to "space", "Crouch" to "C", "Lean L" to "Q", "Lean R" to "E",
        )

        /** "mouse_l", "mouse_r", "mouse_m", "wheel_up", "wheel_down", a letter or digit, or a key name. */
        fun keyCode(k: String): Int = when (val s = k.trim().lowercase()) {
            "mouse_l" -> MOUSE_L
            "mouse_r" -> MOUSE_R
            "mouse_m" -> MOUSE_M
            "wheel_up" -> WHEEL_UP
            "wheel_down" -> WHEEL_DOWN
            "space" -> 0x20
            "enter", "return" -> 0x0D
            "esc", "escape" -> 0x1B
            "tab" -> 0x09
            "shift" -> 0x10
            "ctrl", "control" -> 0x11
            "alt" -> 0x12
            "backspace" -> 0x08
            else -> if (s.length == 1 && (s[0].isLetterOrDigit())) s.uppercase()[0].code
                else if (s.length in 2..3 && s[0] == 'f') 0x6F + (s.drop(1).toIntOrNull() ?: 1)
                else s.removePrefix("0x").toIntOrNull(16) ?: 0
        }

        private fun colourFor(k: String) = when (k.trim().lowercase()) {
            "mouse_l" -> 0xD9262B
            "mouse_r" -> 0x1E5FE0
            else -> 0x3A3A3A
        }
    }
}
