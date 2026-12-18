package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.view.MotionEvent
import android.view.View
import kotlin.math.atan2
import kotlin.math.hypot

/**
 * Touch controls for a J2ME game: an 8-way d-pad on the left, the game's buttons on the right ([buttons] placed
 * "main"), and the soft keys and other keys in a row ("top_left", "top_right"). Upright, they're all below the game's
 * screen, the row of keys first; in [landscape] they're either side of it, the row along the top. [key] gets the phone
 * key's name ("up", "ok", "soft_left", "5"...).
 */
@SuppressLint("ViewConstructor")
class J2meControls(
    context: Context,
    private val buttons: List<GameConfig.J2meButton>,
    private val landscape: Boolean,
    private val key: (String, Boolean) -> Unit,
    /** A touch phone's game: a finger that doesn't start on a button touches the game's screen (0 down, 1 move, 2 up;
     *  this view's pixels). Null: such fingers do nothing. */
    private val touch: ((Int, Float, Float) -> Unit)? = null,
) : View(context) {
    private var touchId = -1   // the finger touching the game's screen
    private val d = resources.displayMetrics.density
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG)
    private val edge = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = 2 * d }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.WHITE; textAlign = Paint.Align.CENTER; isFakeBoldText = true }

    private class Spot(val b: GameConfig.J2meButton, val r: RectF, val round: Boolean)
    private var spots = listOf<Spot>()
    private var padX = 0f
    private var padY = 0f
    private var padR = 0f

    /** Which keys each finger holds (a d-pad finger can hold two: a diagonal). */
    private val held = HashMap<Int, Set<String>>()
    private val down = HashMap<String, Int>()

    private var gameWidth = 0
    private var gameBottom = 0

    /** Where the game's picture is: [width] wide in the middle (landscape), or down to [bottom] (upright). */
    fun setGame(width: Int, bottom: Int) {
        gameWidth = width
        gameBottom = bottom
        layoutControls()
        invalidate()
    }

    override fun onSizeChanged(w: Int, h: Int, ow: Int, oh: Int) { layoutControls() }

    private fun layoutControls() {
        val w = width.toFloat(); val h = height.toFloat()
        if (w <= 0 || h <= 0) return
        if (!landscape) { layoutUpright(w, h); return }
        val side = ((w - gameWidth) / 2).coerceAtLeast(150 * d)
        padR = (side * 0.36f).coerceAtMost(h * 0.28f).coerceAtMost(110 * d)
        padX = side / 2
        padY = h - padR - 30 * d
        val list = mutableListOf<Spot>()
        // the main buttons: the first is big, the rest around it
        val main = buttons.filter { it.place == "main" }
        if (main.isNotEmpty()) {
            val big = padR * 0.62f
            val cx = w - side / 2 + 10 * d
            val cy = h - big - 34 * d
            list += Spot(main[0], RectF(cx - big, cy - big, cx + big, cy + big), true)
            val small = big * 0.68f
            // the others to the left of it and above it
            val offsets = listOf(-1.05f to 0.3f, -0.35f to -1.05f, -1.5f to -0.75f, 0.6f to -1.25f)
            main.drop(1).forEachIndexed { i, b ->
                val (ox, oy) = offsets.getOrElse(i) { -1.05f - 0.7f * i to -0.3f }
                val dist = big + small + 10 * d
                val x = cx + ox * dist
                val y = cy + oy * dist
                list += Spot(b, RectF(x - small, y - small, x + small, y + small), true)
            }
        }
        fun row(place: String, left: Boolean) {
            val bw = (side - 36 * d) / 2
            val bh = 44 * d
            buttons.filter { it.place == place }.forEachIndexed { i, b ->
                val x0 = if (left) 14 * d + i * (bw + 8 * d) else w - 14 * d - (i + 1) * bw - i * 8 * d
                list += Spot(b, RectF(x0, 18 * d, x0 + bw, 18 * d + bh), false)
            }
        }
        row("top_left", true)
        row("top_right", false)
        spots = list
    }

    /** Upright: the row of keys under the game's picture, then the d-pad and the main buttons below it. */
    private fun layoutUpright(w: Float, h: Float) {
        val list = mutableListOf<Spot>()
        val rowTop = gameBottom + 12 * d
        val bh = 44 * d
        val left = buttons.filter { it.place == "top_left" }
        val right = buttons.filter { it.place == "top_right" }
        val n = maxOf(1, left.size + right.size)
        val bw = ((w - 28 * d - (n - 1) * 8 * d) / n).coerceAtMost(130 * d)
        left.forEachIndexed { i, b -> val x0 = 14 * d + i * (bw + 8 * d); list += Spot(b, RectF(x0, rowTop, x0 + bw, rowTop + bh), false) }
        right.forEachIndexed { i, b ->
            val x1 = w - 14 * d - (right.size - 1 - i) * (bw + 8 * d)
            list += Spot(b, RectF(x1 - bw, rowTop, x1, rowTop + bh), false)
        }
        val top = rowTop + bh + 16 * d
        val room = (h - top - 24 * d).coerceAtLeast(120 * d)
        padR = minOf(w * 0.2f, room * 0.42f, 110 * d)
        padX = 20 * d + padR * 1.1f
        padY = top + room / 2 + padR * 0.15f
        val main = buttons.filter { it.place == "main" }
        if (main.isNotEmpty()) {
            val big = padR * 0.58f
            val small = big * 0.68f
            val cx = w - 24 * d - big
            val cy = padY + big * 0.35f
            list += Spot(main[0], RectF(cx - big, cy - big, cx + big, cy + big), true)
            val offsets = listOf(-1.05f to 0.25f, -0.4f to -1.05f, -1.45f to -0.8f, 0.45f to -1.3f)
            main.drop(1).forEachIndexed { i, b ->
                val (ox, oy) = offsets.getOrElse(i) { -1.05f - 0.7f * i to -0.3f }
                val dist = big + small + 8 * d
                val x = cx + ox * dist
                val y = cy + oy * dist
                list += Spot(b, RectF(x - small, y - small, x + small, y + small), true)
            }
        }
        spots = list
    }

    override fun onDraw(c: Canvas) {
        // the d-pad
        fill.color = Color.argb(50, 255, 255, 255)
        edge.color = Color.argb(140, 255, 255, 255)
        c.drawCircle(padX, padY, padR, fill)
        c.drawCircle(padX, padY, padR, edge)
        val dirs = listOf("up" to (0f to -1f), "down" to (0f to 1f), "left" to (-1f to 0f), "right" to (1f to 0f))
        for ((name, v) in dirs) {
            val on = (down[name] ?: 0) > 0
            fill.color = if (on) Color.argb(200, 255, 196, 40) else Color.argb(150, 255, 255, 255)
            val x = padX + v.first * padR * 0.62f; val y = padY + v.second * padR * 0.62f
            val s = padR * 0.2f
            val p = android.graphics.Path()
            // a triangle pointing the way
            p.moveTo(x + v.first * s, y + v.second * s)
            p.lineTo(x - v.first * s * 0.6f + v.second * s, y - v.second * s * 0.6f + v.first * s)
            p.lineTo(x - v.first * s * 0.6f - v.second * s, y - v.second * s * 0.6f - v.first * s)
            p.close()
            c.drawPath(p, fill)
        }
        for (s in spots) {
            val on = (down[s.b.key] ?: 0) > 0
            fill.color = if (on) Color.argb(150, 255, 196, 40) else Color.argb(60, 255, 255, 255)
            val r = if (s.round) s.r.width() / 2 else 12 * d
            c.drawRoundRect(s.r, r, r, fill)
            c.drawRoundRect(s.r, r, r, edge)
            text.textSize = if (s.round) (s.r.width() * 0.2f).coerceAtMost(18 * d) else 14 * d
            c.drawText(s.b.label, s.r.centerX(), s.r.centerY() - (text.ascent() + text.descent()) / 2, text)
        }
    }

    private fun keysAt(x: Float, y: Float): Set<String> {
        // a button first (one near the d-pad keeps its own edge), then the d-pad and a little around it: 8 ways
        for (s in spots) {
            val slack = 10 * d
            if (x >= s.r.left - slack && x <= s.r.right + slack && y >= s.r.top - slack && y <= s.r.bottom + slack) return setOf(s.b.key)
        }
        val dx = x - padX; val dy = y - padY
        if (hypot(dx, dy) <= padR * 1.35f) {
            if (hypot(dx, dy) < padR * 0.18f) return emptySet()
            val a = Math.toDegrees(atan2(-dy.toDouble(), dx.toDouble())).let { if (it < 0) it + 360 else it }
            val set = HashSet<String>()
            if (a < 67.5 || a >= 292.5) set += "right"
            if (a in 22.5..157.5) set += "up"
            if (a in 112.5..247.5) set += "left"
            if (a in 202.5..337.5) set += "down"
            return set
        }
        return emptySet()
    }

    private fun set(pointer: Int, keys: Set<String>) {
        val was = held[pointer] ?: emptySet()
        if (was == keys) return
        for (k in was - keys) release(k)
        for (k in keys - was) press(k)
        if (keys.isEmpty()) held.remove(pointer) else held[pointer] = keys
        invalidate()
    }

    private fun press(k: String) { val n = (down[k] ?: 0) + 1; down[k] = n; if (n == 1) key(k, true) }
    private fun release(k: String) { val n = (down[k] ?: 0) - 1; if (n <= 0) { down.remove(k); key(k, false) } else down[k] = n }

    /** Lets go of everything (the app paused). */
    fun releaseAll() {
        for (p in held.keys.toList()) set(p, emptySet())
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = e.actionIndex
                val keys = keysAt(e.getX(i), e.getY(i))
                if (keys.isEmpty() && touch != null && touchId < 0) {
                    touchId = e.getPointerId(i)
                    touch.invoke(0, e.getX(i), e.getY(i))
                } else set(e.getPointerId(i), keys)
            }
            MotionEvent.ACTION_MOVE -> for (i in 0 until e.pointerCount) {
                val id = e.getPointerId(i)
                if (id == touchId) { touch?.invoke(1, e.getX(i), e.getY(i)); continue }
                val was = held[id] ?: continue
                // a finger on the d-pad slides between directions; one on a button stays on it
                if (was.any { it in DIRS } && was.none { it !in DIRS }) {
                    val now = keysAt(e.getX(i), e.getY(i))
                    set(id, if (now.all { it in DIRS }) now else emptySet())
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val i = e.actionIndex
                if (e.getPointerId(i) == touchId) { touch?.invoke(2, e.getX(i), e.getY(i)); touchId = -1 }
                else set(e.getPointerId(i), emptySet())
            }
            MotionEvent.ACTION_CANCEL -> {
                if (touchId >= 0) { touch?.invoke(2, -1f, -1f); touchId = -1 }
                releaseAll()
            }
        }
        return true
    }

    companion object {
        private val DIRS = setOf("up", "down", "left", "right")
    }
}
