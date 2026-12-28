package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.view.MotionEvent
import android.view.View
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min

/**
 * The "pad" touch layout: an on-screen controller made from a game's own controls, reported as an Xbox controller.
 * A game's config lists its buttons ("pad_buttons": what each does, which controller button it is, and a symbol),
 * so the buttons on screen are the game's actions and nothing else:
 *  - left side: a d-pad that appears where the thumb lands (slide to move, eight directions; also the left stick)
 *  - face buttons (A, B, X, Y) bottom right in the controller's diamond, shoulder buttons above them, Start and Back
 *    small at the top; a finger can slide from one button to another
 *  - a tap anywhere else is a mouse click there, for games whose menus take the pointer (menu items, on-screen
 *    buttons), and a swipe on the left moves the menu cursor with the d-pad
 *  - with [stick] (third-person games): the left side is an analog stick instead (how far it's pushed is how fast),
 *    and d-pad buttons a game lists sit as a small cross above it
 *  - with [camera]: a finger dragged on the right, off the buttons, turns the camera (the right stick, as fast as the
 *    finger moves)
 */
class PadControls(
    context: Context,
    private val buttons: List<GameConfig.PadButton>,
    /** A tap off the buttons, where it landed (screen pixels); null: a mouse click in the game (Kiln). */
    private val onTap: ((x: Float, y: Float) -> Unit)? = null,
    private val stick: Boolean = false,
    private val camera: Boolean = false,
    /** The camera drag moves the mouse (Kiln.mouseMove) rather than pushing the right stick. */
    private val cameraMouse: Boolean = false,
    /**
     * Above 0: a camera drag is a distance to turn, not a speed. The right stick is held over until the camera has
     * turned as far as the finger went, however quick the swipe was; this is how far the game's stick has to go
     * before the camera moves at all (its dead zone, 0..1), so slow drags turn it too.
     */
    private val cameraDead: Float = 0f,
    /** The game's own layout, which [buttons] are from. */
    private val touch: TouchPad? = null,
    private val onChange: (buttons: Int, lx: Int, ly: Int, rx: Int, ry: Int, lt: Int, rt: Int) -> Unit,
) : View(context) {
    private class Btn(val def: GameConfig.PadButton, val bit: Int, val rgb: Int, var cx: Float = 0f, var cy: Float = 0f, var r: Float = 0f,
                      var r0: Float = 0f)   // (r0: its size before the player's own)

    private val btns = buttons.mapNotNull { b ->
        val bit = BITS[b.button.uppercase()] ?: return@mapNotNull null
        Btn(b, bit, COLOURS[b.button.uppercase()] ?: 0x808090)
    }

    /** Touches that start here, off the buttons, aren't the pad's: they go to the view underneath. */
    var passThrough: ((x: Float, y: Float) -> Boolean)? = null

    private var unit = 0f
    private var stickR = 0f

    // ---- a game's own layout (touch) ----
    private var on = 0                               // buttons a tap has turned on (Own.toggle)
    private val aimBit = BITS[touch?.aim?.uppercase()] ?: 0
    private val doubleBit = BITS[touch?.doubleTap?.uppercase()] ?: 0
    private val aiming get() = on and aimBit != 0
    private val until = HashMap<Int, Long>()         // a button let go of, still pressed until then: a short tap could fall
                                                     // between two of the game's looks at its pad (20 to 30 a second)
    private val downAt = HashMap<Int, Long>()        // finger -> when it went down on its button
    private var leftTapAt = 0L                       // the last tap on the left side
    private var doubleId = -1                        // the finger whose double tap holds doubleBit
    private var slack = 0f                           // a drag that starts on a button: this far before it turns the camera
    // the gestures on the right side, off the buttons
    private var camFree = false                      // the camera finger isn't on a button
    private var camDownAt = 0L; private var camX0 = 0f; private var camY0 = 0f
    private class Two(val a: Int, val b: Int, val at: Long, val ax: Float, val ay: Float, val bx: Float, val by: Float) {
        var axNow = ax; var ayNow = ay; var bxNow = bx; var byNow = by; var bit = 0; var bitAt = 0L
    }
    private var two: Two? = null
    private var played = 0                           // what a flick presses, now
    private val play = ArrayList<Runnable>()
    private fun bitsOf(s: String?) = s?.split('+')?.mapNotNull { BITS[it.trim().uppercase()] } ?: emptyList()
    private fun stopPlaying() { play.forEach { removeCallbacks(it) }; play.clear(); played = 0 }
    /** Each of [bits] pressed a little after the one before, all held until the last has been for [ms]. */
    private fun play(bits: List<Int>, ms: Long) {
        stopPlaying()
        for ((k, b) in bits.withIndex()) {
            if (k == 0) { played = b; continue }
            Runnable { played = played or b; report(); invalidate() }.let { play += it; postDelayed(it, k * SHORTEST_MS) }
        }
        Runnable { stopPlaying(); report(); invalidate() }.let { play += it; postDelayed(it, (bits.size - 1) * SHORTEST_MS + ms) }
    }
    private fun allUp() { on = 0; until.clear(); downAt.clear(); doubleId = -1; leftTapAt = 0L; two = null; stopPlaying() }
    private fun linger(bit: Int, since: Long) {
        val t = since + SHORTEST_MS; val now = android.os.SystemClock.uptimeMillis()
        if (touch == null || bit == 0 || t <= now) return
        until[bit] = t
        postDelayed({ report(); invalidate() }, t - now + 1)
    }

    // pointer -> the button it's on (null: off the buttons)
    private val held = HashMap<Int, Btn?>()
    private var stickId = -1
    private var stickOx = 0f; private var stickOy = 0f
    private var stickX = 0f; private var stickY = 0f
    // a finger off the controls that may be a tap (a mouse click): where and when it went down
    private class Tap(val x: Float, val y: Float, val at: Long, var moved: Boolean = false)
    private val taps = HashMap<Int, Tap>()
    // the camera finger: where it was at the last report, and the right stick it gives
    private var camId = -1
    private var camLx = 0f; private var camLy = 0f
    private var camRx = 0f; private var camRy = 0f
    private var camAt = 0L
    private var owedX = 0f; private var owedY = 0f   // with cameraDead: the drag not turned yet, in units
    private var owedAt = 0L                          // when the turning was last worked out (0: not turning)
    private var camMx = 0f; private var camMy = 0f   // mouse movement not sent yet (under a count)

    // ---- the player's own layout: where they have put each button and how big (edit mode), kept for the game ----
    /** The name the layout is kept under (the game). Null: the buttons can't be rearranged. */
    var layoutKey: String? = null
        set(v) { field = v; loadLayout(); if (width > 0) place(width, height) }
    /** Edit mode: buttons are dragged to move them, and made bigger or smaller; nothing goes to the game. */
    var editing = false
        private set
    /** Edit mode ended (Done, or stopEditing). */
    var onEditDone: () -> Unit = {}
    private val custom = HashMap<String, FloatArray>()   // button -> x and y (fractions of the screen), size (times its own)
    private var chosen: Btn? = null
    private var dragId = -1
    private var dragDx = 0f; private var dragDy = 0f
    private val bar = ArrayList<Pair<String, android.graphics.RectF>>()
    // the d-pad's four buttons are one thing in the editor: moved and resized together, and taken off or put back
    private val dpad get() = btns.filter { inDpad(it) }
    private fun inDpad(b: Btn) = touch == null && b.bit and (UP or DOWN or LEFT or RIGHT) != 0   // (in a game's own layout: each by itself)
    private val dpadOff get() = custom.containsKey(DPAD_OFF)
    private fun shown(b: Btn) = !(inDpad(b) && dpadOff) && (b.def.own?.aiming != true || aiming || editing)

    private fun prefs() = context.getSharedPreferences("pad_layouts", Context.MODE_PRIVATE)
    private fun loadLayout() {
        custom.clear()
        val key = layoutKey ?: return
        runCatching {
            val j = org.json.JSONObject(prefs().getString(key, "{}") ?: "{}")
            for (name in j.keys()) {
                val a = j.getJSONArray(name)
                custom[name] = floatArrayOf(a.getDouble(0).toFloat(), a.getDouble(1).toFloat(), a.getDouble(2).toFloat())
            }
        }
    }
    private fun saveLayout() {
        val key = layoutKey ?: return
        val j = org.json.JSONObject()
        for ((name, v) in custom) j.put(name, org.json.JSONArray().put(v[0].toDouble()).put(v[1].toDouble()).put(v[2].toDouble()))
        prefs().edit().putString(key, j.toString()).apply()
    }
    private fun keep(b: Btn) {
        if (width <= 0 || height <= 0 || b.r0 <= 0f) return
        custom[b.def.button.uppercase()] = floatArrayOf(b.cx / width, b.cy / height, b.r / b.r0)
    }
    fun startEditing() {
        if (layoutKey == null || editing) return
        held.clear(); taps.clear(); stickId = -1; stickX = 0f; stickY = 0f; camId = -1; camRx = 0f; camRy = 0f; stopTurning(); allUp()
        report()
        editing = true; chosen = null; dragId = -1
        invalidate()
    }
    fun stopEditing() {
        if (!editing) return
        editing = false; chosen = null; dragId = -1
        saveLayout()
        invalidate()
        onEditDone()
    }
    /** Every button back where the game's layout has it. */
    fun resetLayout() {
        custom.clear()
        saveLayout()
        if (width > 0) place(width, height)
        invalidate()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) = place(w, h)

    private fun place(w: Int, h: Int) {
        unit = min(w, h) / 10f
        stickR = unit * 1.5f
        val fx = w - unit * 2.6f; val fy = h - unit * 2.4f   // centre of the face buttons
        val d = unit * 1.3f
        for (b in btns) {
            when (b.def.button.uppercase()) {
                "A" -> { b.cx = fx; b.cy = fy + d; b.r = unit * 0.85f }
                "B" -> { b.cx = fx + d; b.cy = fy; b.r = unit * 0.8f }
                "X" -> { b.cx = fx - d; b.cy = fy; b.r = unit * 0.8f }
                "Y" -> { b.cx = fx; b.cy = fy - d; b.r = unit * 0.8f }
                "LB" -> { b.cx = fx - unit * 2.9f; b.cy = fy - unit * 1.9f; b.r = unit * 0.72f }
                "RB" -> { b.cx = fx - unit * 1.2f; b.cy = fy - unit * 2.9f; b.r = unit * 0.72f }
                "LT" -> { b.cx = fx - unit * 4.4f; b.cy = fy - unit * 1.0f; b.r = unit * 0.65f }
                "RT" -> { b.cx = fx + unit * 0.6f; b.cy = fy - unit * 4.2f; b.r = unit * 0.65f }
                "START" -> { b.cx = w / 2f + unit * 0.8f; b.cy = unit * 0.8f; b.r = unit * 0.5f }
                "BACK" -> { b.cx = w / 2f - unit * 0.8f; b.cy = unit * 0.8f; b.r = unit * 0.5f }
                "LS" -> { b.cx = unit * 1.0f; b.cy = unit * 0.9f; b.r = unit * 0.55f }
                "RS" -> { b.cx = w - unit * 1.0f; b.cy = unit * 0.9f; b.r = unit * 0.55f }
                // the d-pad as buttons (with the analog stick): a small cross above the stick
                "UP" -> { b.cx = unit * 1.9f; b.cy = h - unit * 6.2f; b.r = unit * 0.5f }
                "DOWN" -> { b.cx = unit * 1.9f; b.cy = h - unit * 4.8f; b.r = unit * 0.5f }
                "LEFT" -> { b.cx = unit * 1.2f; b.cy = h - unit * 5.5f; b.r = unit * 0.5f }
                "RIGHT" -> { b.cx = unit * 2.6f; b.cy = h - unit * 5.5f; b.r = unit * 0.5f }
                else -> {}
            }
            b.def.own?.let { o ->
                b.r = o.size * unit
                b.cx = if (o.x < 0) w + o.x * unit else o.x * unit
                b.cy = if (o.y < 0) h + o.y * unit else o.y * unit
            }
            b.r0 = b.r
            custom[b.def.button.uppercase()]?.let { c ->
                b.r = b.r0 * c[2].coerceIn(0.5f, 2.2f)
                b.cx = (c[0] * w).coerceIn(b.r * 0.5f, w - b.r * 0.5f)
                b.cy = (c[1] * h).coerceIn(b.r * 0.5f, h - b.r * 0.5f)
            }
        }
        // edit mode's bar
        bar.clear()
        val names = listOfNotNull("Smaller", "Bigger", if (dpad.isNotEmpty()) "D-pad" else null, "Reset", "Done")
        val bw = unit * 2.1f; val bh = unit * 0.95f; val gap = unit * 0.2f
        val x0 = (w - (bw * names.size + gap * (names.size - 1))) / 2f; val y0 = (if (touch != null) unit * 2.75f else h / 2f) - bh / 2f   // (a game's own layout reaches further in: above it)
        for ((k, n) in names.withIndex()) bar += n to android.graphics.RectF(x0 + k * (bw + gap), y0, x0 + k * (bw + gap) + bw, y0 + bh)
    }

    private val fill = Paint(Paint.ANTI_ALIAS_FLAG)
    private val rim = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; color = Color.argb(170, 255, 255, 255) }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(235, 255, 255, 255); textAlign = Paint.Align.CENTER; isFakeBoldText = true }
    private fun tint(rgb: Int, a: Int) = Color.argb(a, (rgb shr 16) and 255, (rgb shr 8) and 255, rgb and 255)

    private fun drawEditing(canvas: Canvas) {
        canvas.drawColor(Color.argb(110, 0, 0, 0))
        text.textSize = unit * 0.36f
        canvas.drawText("Drag a button to move it. Tap one, then Smaller or Bigger, to resize it.", width / 2f, (bar.firstOrNull()?.second?.centerY() ?: (height / 2f)) - unit * 0.85f, text)
        for ((name, r) in bar) {
            val off = (name == "Smaller" || name == "Bigger") && chosen == null
            fill.color = Color.argb(if (off) 90 else 220, 40, 44, 56)
            canvas.drawRoundRect(r, unit * 0.2f, unit * 0.2f, fill)
            rim.strokeWidth = unit * 0.04f
            canvas.drawRoundRect(r, unit * 0.2f, unit * 0.2f, rim)
            text.textSize = unit * 0.38f
            text.alpha = if (off) 110 else 235
            val shownName = if (name == "D-pad") (if (dpadOff) "Add d-pad" else "No d-pad") else name
            canvas.drawText(shownName, r.centerX(), r.centerY() + text.textSize * 0.35f, text)
            text.alpha = 235
        }
        chosen?.let { c ->
            rim.strokeWidth = unit * 0.07f
            rim.color = Color.argb(255, 255, 214, 64)
            for (b in if (inDpad(c)) dpad else listOf(c)) canvas.drawCircle(b.cx, b.cy, b.r + unit * 0.12f, rim)
            rim.color = Color.argb(170, 255, 255, 255)
        }
    }

    private fun editTouch(e: MotionEvent) {
        val i = e.actionIndex
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val x = e.getX(i); val y = e.getY(i)
                val hit = bar.firstOrNull { it.second.contains(x, y) }?.first
                when (hit) {
                    "Done" -> { stopEditing(); return }
                    "Reset" -> { chosen = null; resetLayout() }
                    "D-pad" -> {
                        if (dpadOff) custom.remove(DPAD_OFF) else custom[DPAD_OFF] = floatArrayOf(1f, 0f, 0f)
                        chosen = null
                        saveLayout()
                    }
                    "Smaller", "Bigger" -> chosen?.let { c ->
                        val group = if (inDpad(c)) dpad else listOf(c)
                        val was = c.r / c.r0
                        val now = (was * if (hit == "Bigger") 1.1f else 1f / 1.1f).coerceIn(0.5f, 2.2f)
                        // (the d-pad grows about its middle: its buttons move apart as they get bigger)
                        val mx = group.map { it.cx }.average().toFloat(); val my = group.map { it.cy }.average().toFloat()
                        for (b in group) {
                            b.cx = mx + (b.cx - mx) * now / was; b.cy = my + (b.cy - my) * now / was
                            b.r = b.r0 * now
                            keep(b)
                        }
                        saveLayout()
                    }
                    else -> {
                        val b = buttonAt(x, y)
                        chosen = b
                        if (b != null) { dragId = e.getPointerId(i); dragDx = b.cx - x; dragDy = b.cy - y }
                    }
                }
            }
            MotionEvent.ACTION_MOVE -> chosen?.let { c ->
                val k = e.findPointerIndex(dragId)
                if (k >= 0) {
                    val group = if (inDpad(c)) dpad else listOf(c)
                    // as far as the finger went, but no button of the group off the screen
                    var dx = e.getX(k) + dragDx - c.cx; var dy = e.getY(k) + dragDy - c.cy
                    for (b in group) {
                        dx = dx.coerceIn(b.r * 0.5f - b.cx, width - b.r * 0.5f - b.cx)
                        dy = dy.coerceIn(b.r * 0.5f - b.cy, height - b.r * 0.5f - b.cy)
                    }
                    for (b in group) { b.cx += dx; b.cy += dy; keep(b) }
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> { if (dragId >= 0) saveLayout(); dragId = -1 }
        }
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        if (editing) drawEditing(canvas)
        val down = pressed()
        for (b in btns) {
            if (!shown(b)) continue
            if (touch?.glass == true) { drawGlass(canvas, b, down and b.bit != 0); continue }
            fill.color = tint(b.rgb, if (down and b.bit != 0) 230 else 120)
            canvas.drawCircle(b.cx, b.cy, b.r, fill)
            rim.strokeWidth = b.r * 0.07f
            if (on and b.bit != 0) { rim.strokeWidth *= 1.6f; rim.color = Color.argb(255, 255, 214, 64) }   // (left on by a tap)
            canvas.drawCircle(b.cx, b.cy, b.r - rim.strokeWidth / 2, rim)
            rim.color = Color.argb(170, 255, 255, 255)
            val own = b.def.own
            if (own != null) {
                // what it does, as big as fits, and the pad's own button small under it (the game's prompts name that)
                text.textSize = b.r * 0.44f
                val wide = text.measureText(b.def.label)
                if (wide > b.r * 1.66f) text.textSize *= b.r * 1.66f / wide
                canvas.drawText(b.def.label, b.cx, b.cy + text.textSize * 0.1f, text)
                if (b.def.icon.isNotEmpty()) ButtonIcons.draw(canvas, b.def.icon, b.cx, b.cy + b.r * 0.48f, b.r * 0.42f)
                else {
                    text.textSize = b.r * 0.3f; text.alpha = 170
                    canvas.drawText(own.sub, b.cx, b.cy + b.r * 0.58f, text)
                    text.alpha = 235
                }
            } else if (b.def.icon.isNotEmpty()) ButtonIcons.draw(canvas, b.def.icon, b.cx, b.cy, b.r)
            else {
                text.textSize = b.r * if (b.def.label.length > 5) 0.36f else 0.46f
                canvas.drawText(b.def.label.uppercase(), b.cx, b.cy + text.textSize * 0.35f, text)
            }
        }
        if (touch?.glass == true) {
            // the stick: two thin rings, brighter under the thumb
            val held = stickId >= 0
            val x = if (held) stickOx else unit * 2.6f; val y = if (held) stickOy else height - unit * 2.6f
            fill.color = tint(GLASS_DARK, if (held) 60 else 34); canvas.drawCircle(x, y, stickR, fill)
            rim.color = tint(GLASS, if (held) 150 else 62); rim.strokeWidth = unit * 0.03f
            canvas.drawCircle(x, y, stickR, rim); canvas.drawCircle(x, y, stickR * 0.82f, rim)
            fill.color = tint(GLASS, if (held) 110 else 34); canvas.drawCircle(x + stickX * stickR, y + stickY * stickR, stickR * 0.4f, fill)
            canvas.drawCircle(x + stickX * stickR, y + stickY * stickR, stickR * 0.4f, rim)
            rim.color = Color.argb(170, 255, 255, 255)
        } else if (stickId >= 0) {
            fill.color = tint(0x2B6FD6, 70)
            canvas.drawCircle(stickOx, stickOy, stickR, fill)
            fill.color = Color.argb(140, 255, 255, 255)
            canvas.drawCircle(stickOx + stickX * stickR, stickOy + stickY * stickR, stickR * 0.42f, fill)
        } else {
            fill.color = tint(0x2B6FD6, 40)
            canvas.drawCircle(unit * 2.6f, height - unit * 2.6f, stickR, fill)
        }
    }

    // a button as a see-through ring (touch.glass): faint until it's pressed, gold where a tap has left it on
    private fun drawGlass(canvas: Canvas, b: Btn, pressed: Boolean) {
        val own = b.def.own ?: return
        val left = on and b.bit != 0
        val rgb = if (left) GLASS_ON else GLASS
        fill.color = tint(GLASS_DARK, 92); canvas.drawCircle(b.cx, b.cy, b.r, fill)
        if (pressed) { fill.color = tint(rgb, if (left) 46 else 90); canvas.drawCircle(b.cx, b.cy, b.r, fill) }
        rim.color = tint(rgb, if (pressed) 220 else 100); rim.strokeWidth = b.r * 0.045f
        canvas.drawCircle(b.cx, b.cy, b.r - rim.strokeWidth / 2, rim)
        rim.color = tint(rgb, if (pressed) 110 else 42); rim.strokeWidth = b.r * 0.025f
        canvas.drawCircle(b.cx, b.cy, b.r * 0.87f, rim)
        rim.color = Color.argb(170, 255, 255, 255)
        val a = if (pressed) 250 else 150
        ButtonIcons.draw(canvas, if (aiming && own.aimIcon.isNotEmpty()) own.aimIcon else b.def.icon, b.cx, b.cy - b.r * 0.12f, b.r * 0.92f, left,
            tint(if (left) 0xFFE9B0 else 0xD6EEFF, a))
        // the pad's own button, small: the game's prompts name it
        val sy = b.cy + b.r * 0.62f
        if (own.sub.startsWith("ps_")) ButtonIcons.draw(canvas, own.sub, b.cx, sy, b.r * 0.32f, false, tint(0xD6EEFF, a - 20))
        else {
            text.textSize = b.r * 0.25f; text.color = tint(0xD6EEFF, a - 20)
            canvas.drawText(own.sub, b.cx, sy + b.r * 0.09f, text)
            text.color = Color.argb(235, 255, 255, 255)
        }
        if (editing) {
            text.textSize = unit * 0.27f
            canvas.drawText(b.def.label, b.cx, b.cy + b.r + unit * 0.25f, text)
        }
    }

    private fun buttonAt(x: Float, y: Float): Btn? =
        btns.filter { shown(it) && hypot(x - it.cx, y - it.cy) <= it.r * 1.25f }.minByOrNull { hypot(x - it.cx, y - it.cy) }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        if (editing) { editTouch(e); return true }
        val i = e.actionIndex
        // (each finger comes here on its own, as its own ACTION_DOWN: the layout splits touches between views)
        if (e.actionMasked == MotionEvent.ACTION_DOWN && buttonAt(e.getX(i), e.getY(i)) == null &&
            passThrough?.invoke(e.getX(i), e.getY(i)) == true) return false
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> down(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_MOVE -> for (k in 0 until e.pointerCount) move(e.getPointerId(k), e.getX(k), e.getY(k))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> up(e.getPointerId(i), e.getX(i), e.getY(i))
            MotionEvent.ACTION_CANCEL -> { held.clear(); taps.clear(); stickId = -1; stickX = 0f; stickY = 0f; camId = -1; camRx = 0f; camRy = 0f; stopTurning(); allUp() }
        }
        report()
        invalidate()
        return true
    }

    private fun down(id: Int, x: Float, y: Float) {
        val b = buttonAt(x, y)
        if (b != null) {
            held[id] = b
            val own = b.def.own ?: return
            downAt[id] = android.os.SystemClock.uptimeMillis()
            if (own.toggle) { on = on xor b.bit; held[id] = null; if (b.bit == aimBit && !aiming) on = 0 }   // (what goes with aiming goes too)
            if (own.hold.isNotEmpty()) postDelayed({ report(); invalidate() }, HOLD_MS + 1)
            // (the game's menus: aiming isn't left on under them)
            if (b.bit == BITS["START"] || b.bit == BITS["BACK"]) on = 0
            if (own.turns && camera && camId < 0) { camId = id; camLx = x; camLy = y; camRx = 0f; camRy = 0f; slack = unit * 0.15f; camFree = false; stopTurning() }
            return
        }
        held[id] = null
        val at = android.os.SystemClock.uptimeMillis()
        if (touch != null && two != null && x >= width * 0.45f) return   // (a third finger)
        if (touch != null && x >= width * 0.45f && camId >= 0 && camFree && at - camDownAt < 250 && hypot(camLx - camX0, camLy - camY0) < unit * 0.6f &&
            (touch.twoTap.isNotEmpty() || touch.twoSlide.isNotEmpty())) {
            two = Two(camId, id, at, camLx, camLy, x, y)
            camId = -1; stopTurning()
            return
        }
        if (x >= width * 0.45f && camId < 0) { slack = 0f; camFree = true; camDownAt = at; camX0 = x; camY0 = y }
        if (doubleBit != 0 && x < width * 0.45f) {
            if (doubleId < 0 && android.os.SystemClock.uptimeMillis() - leftTapAt < 300) { doubleId = id; downAt[id] = android.os.SystemClock.uptimeMillis() }
            leftTapAt = 0L
        }
        taps[id] = Tap(x, y, android.os.SystemClock.uptimeMillis())
        if (x < width * 0.45f && stickId < 0) { stickId = id; stickOx = x; stickOy = y; stickX = 0f; stickY = 0f }
        else if (camera && x >= width * 0.45f && camId < 0) { camId = id; camLx = x; camLy = y; camRx = 0f; camRy = 0f; camMx = 0f; camMy = 0f; camAt = android.os.SystemClock.uptimeMillis(); stopTurning() }
    }

    private fun move(id: Int, x: Float, y: Float) {
        taps[id]?.let { t -> if (hypot(x - t.x, y - t.y) > unit * 0.35f) t.moved = true }
        two?.let { w ->
            if (id == w.a) { w.axNow = x; w.ayNow = y } else if (id == w.b) { w.bxNow = x; w.byNow = y } else return@let
            val dx = (w.axNow - w.ax + w.bxNow - w.bx) / 2; val dy = (w.ayNow - w.ay + w.byNow - w.by) / 2
            if (w.bit == 0 && hypot(dx, dy) > unit) {
                val way = if (abs(dx) > abs(dy)) (if (dx > 0) "right" else "left") else if (dy > 0) "down" else "up"
                w.bit = bitsOf(touch?.twoSlide?.get(way)).firstOrNull() ?: 0
                w.bitAt = android.os.SystemClock.uptimeMillis()
            }
            return
        }
        if (id == stickId) {
            var dx = (x - stickOx) / stickR; var dy = (y - stickOy) / stickR
            val m = hypot(dx, dy)
            if (m > 1f) { dx /= m; dy /= m }
            stickX = dx; stickY = dy
            return
        }
        if (id == camId && cameraMouse) {
            // the mouse moves with the finger, 1:1 in distance: no stick dead zone, no steps, it stops when the finger does
            camMx += (x - camLx) * MOUSE_PER_UNIT / unit; camMy += (y - camLy) * MOUSE_PER_UNIT / unit
            camLx = x; camLy = y
            val ix = camMx.toInt(); val iy = camMy.toInt()
            if (ix != 0 || iy != 0) { Kiln.mouseMove(ix, iy); camMx -= ix; camMy -= iy }
            return
        }
        if (id == camId && cameraDead > 0f) {
            if (slack > 0f) {
                if (hypot(x - camLx, y - camLy) < slack) return
                slack = 0f; camLx = x; camLy = y   // (from here on)
                return
            }
            // straight up or down, fast, and just begun: maybe a flick. It turns the camera only once it's clear it isn't one
            if (camFree && maybeFlick(x, y)) return
            val fine = if (aiming) touch!!.aimTurn else 1f
            val dx = (x - camLx) / unit * fine; val dy = (y - camLy) / unit * fine
            camLx = x; camLy = y
            if (dx * owedX < 0) owedX = 0f   // (the other way: at once, not after what was left)
            if (dy * owedY < 0) owedY = 0f
            owedX = (owedX + dx).coerceIn(-OWED_MOST, OWED_MOST); owedY = (owedY + dy).coerceIn(-OWED_MOST, OWED_MOST)
            if (owedAt == 0L && hypot(owedX, owedY) > OWED_LEAST) { owedAt = android.os.SystemClock.uptimeMillis(); turnOn(16f) }
            return
        }
        if (id == camId) {
            // the right stick from how fast the finger moves: a full push for a unit's drag in 1/30 s
            val now = android.os.SystemClock.uptimeMillis()
            val dt = (now - camAt).coerceAtLeast(8).toFloat()
            val k = 33f / dt / (unit * 0.9f)
            camRx = ((x - camLx) * k).coerceIn(-1f, 1f); camRy = ((y - camLy) * k).coerceIn(-1f, 1f)
            camLx = x; camLy = y; camAt = now
            removeCallbacks(camStop); postDelayed(camStop, 60)
            return
        }
        if (held.containsKey(id) && held[id] != null) {   // slide from button to button
            val b = buttonAt(x, y)
            if (b != null && b.def.own?.toggle != true) held[id] = b
        }
    }

    private fun maybeFlick(x: Float, y: Float) = touch != null && (touch.flickUp.isNotEmpty() || touch.flickDown.isNotEmpty()) &&
        android.os.SystemClock.uptimeMillis() - camDownAt <= FLICK_MS && abs(y - camY0) > unit * 0.4f && abs(y - camY0) > 3 * abs(x - camX0)

    private fun up(id: Int, x: Float, y: Float) {
        two?.let { w ->
            if (id != w.a && id != w.b) return@let
            val now = android.os.SystemClock.uptimeMillis()
            if (w.bit != 0) linger(w.bit, w.bitAt)
            else if (now - w.at < 350) bitsOf(touch?.twoTap).firstOrNull()?.let { linger(it, now) }
            two = null
            held.remove(id); taps.remove(id)
            return
        }
        if (id == camId && camFree && maybeFlick(x, y)) {
            if (abs(y - camY0) > unit * 1.5f) {
                stopTurning()
                val b = bitsOf(if (y < camY0) touch!!.flickUp else touch!!.flickDown)
                if (b.isNotEmpty()) play(b, touch.flickMs)
            } else { camDownAt = 0L; move(id, x, y) }   // (too short for one: a turn after all)
        }
        val was = held.remove(id)
        val t = taps.remove(id)
        val since = downAt.remove(id)
        if (was != null && since != null) linger(was.bit, since)
        if (id == doubleId) { doubleId = -1; if (since != null) linger(doubleBit, since) }
        else if (doubleBit != 0 && t != null && t.x < width * 0.45f && !t.moved && android.os.SystemClock.uptimeMillis() - t.at < 250)
            leftTapAt = android.os.SystemClock.uptimeMillis()
        if (id == stickId) { stickId = -1; stickX = 0f; stickY = 0f }
        if (id == camId) { camId = -1; if (cameraDead <= 0f) { camRx = 0f; camRy = 0f } }   // (a swipe's turn is finished)
        // a short touch that didn't move: a click there
        if (t != null && !t.moved && android.os.SystemClock.uptimeMillis() - t.at < 350) {
            onTap?.let { it(t.x, t.y); return }
            if (touch != null) return   // (a console's game: there is no pointer)
            Kiln.mouseTo(t.x, t.y)
            Kiln.mouseButton(0, true)
            postDelayed({ Kiln.mouseButton(0, false) }, 70)
        }
    }

    // with cameraDead: the stick for what's left to turn, held for [ms]; fully over while there's much, less near the end
    private fun turnOn(ms: Float) {
        val m = hypot(owedX, owedY)
        if (m < OWED_LEAST) { stopTurning(); return }
        val p = (m / (TURN_UNITS * 0.1f)).coerceAtMost(1f)
        val push = (cameraDead + (1f - cameraDead) * p) / m
        camRx = owedX * push; camRy = owedY * push
        val left = (1f - TURN_UNITS * p * ms / 1000f / m).coerceAtLeast(0f)
        owedX *= left; owedY *= left
        removeCallbacks(turnMore); postOnAnimation(turnMore)
    }
    private val turnMore = Runnable {
        val now = android.os.SystemClock.uptimeMillis()
        val ms = (now - owedAt).coerceIn(1, 50).toFloat()
        owedAt = now
        turnOn(ms)
        report()
    }
    private fun stopTurning() {
        if (cameraDead <= 0f) return
        owedX = 0f; owedY = 0f; owedAt = 0L; camRx = 0f; camRy = 0f
        removeCallbacks(turnMore)
    }

    // the finger stopped moving: the camera stops turning
    private val camStop = Runnable { camRx = 0f; camRy = 0f; report() }

    private fun pressed(): Int {
        var bits = held.values.fold(on) { acc, b -> acc or (b?.bit ?: 0) }
        bits = bits or played or (two?.bit ?: 0)
        if (touch != null && !aiming) for ((id, b) in held) {
            val more = b?.def?.own?.hold ?: continue
            if (more.isNotEmpty() && android.os.SystemClock.uptimeMillis() - (downAt[id] ?: continue) >= HOLD_MS) bits = bits or (BITS[more.uppercase()] ?: 0)
        }
        if (doubleId >= 0) bits = bits or doubleBit
        if (until.isNotEmpty()) {
            val now = android.os.SystemClock.uptimeMillis()
            until.values.removeAll { it <= now }
            for (b in until.keys) bits = bits or b
        }
        return bits
    }

    private fun report() {
        var bits = pressed()
        var lx = 0; var ly = 0
        val dead = 0.3f
        val rx = (camRx * 32767).toInt(); val ry = (-camRy * 32767).toInt()
        if (stick) {
            // analog: a small dead zone, then the push scaled up to full
            val m = hypot(stickX, stickY)
            if (stickId >= 0 && m > 0.12f) {
                val s = ((m - 0.12f) / 0.88f).coerceAtMost(1f) / m
                lx = (stickX * s * 32767).toInt(); ly = (-stickY * s * 32767).toInt()
            }
        } else if (stickId >= 0 && hypot(stickX, stickY) > dead) {
            // eight directions, as a d-pad, and the stick pushed fully that way
            val ax = abs(stickX); val ay = abs(stickY)
            if (ax > ay * 0.5f) bits = bits or if (stickX > 0) RIGHT else LEFT
            if (ay > ax * 0.5f) bits = bits or if (stickY > 0) DOWN else UP
            lx = if (bits and RIGHT != 0) 32767 else if (bits and LEFT != 0) -32767 else 0
            ly = if (bits and UP != 0) 32767 else if (bits and DOWN != 0) -32767 else 0
        }
        val lt = if (bits and LT_BIT != 0) 255 else 0
        val rt = if (bits and RT_BIT != 0) 255 else 0
        onChange(bits and 0xFFFF, lx, ly, rx, ry, lt, rt)
    }

    /**
     * The menu a player's Back opens over a game played with this pad: back to the game, rearranging the on-screen
     * buttons, putting them back, and leaving. [closed] runs when the menu (and any editing) is over.
     */
    fun pauseMenu(activity: android.app.Activity, quit: () -> Unit, extra: Pair<String, () -> Unit>? = null, closed: () -> Unit) {
        if (editing) { stopEditing(); return }
        val items = mutableListOf<Pair<String, () -> Unit>>("Back to the game" to {})
        var toEdit = false
        if (layoutKey != null) {
            items += "Edit on-screen controls" to { toEdit = true; onEditDone = closed; startEditing() }
            if (custom.isNotEmpty()) items += "Reset on-screen controls" to { resetLayout() }
        }
        // (a screen of the game's own player: the game stays paused, and it calls closed itself)
        extra?.let { (name, open) -> items += name to { toEdit = true; open() } }
        items += "Quit" to quit
        android.app.AlertDialog.Builder(activity)
            .setTitle("Paused")
            .setItems(items.map { it.first }.toTypedArray()) { _, k -> items[k].second() }
            .setOnDismissListener { if (!toEdit) closed() }
            .show()
    }

    companion object {
        const val UP = 0x0001; const val DOWN = 0x0002; const val LEFT = 0x0004; const val RIGHT = 0x0008
        const val LT_BIT = 0x10000; const val RT_BIT = 0x20000
        private const val DPAD_OFF = "_DPAD_OFF"   // (in a kept layout: the d-pad taken off)
        private const val GLASS = 0x7CC8FF; private const val GLASS_ON = 0xFFC24A; private const val GLASS_DARK = 0x07131F
        private const val FLICK_MS = 160L          // a flick is over by then
        private const val HOLD_MS = 350L           // "hold": how long until the other button goes down too
        private const val SHORTEST_MS = 110L       // in a game's own layout: the shortest press the game is given
        // with cameraDead: units of drag turned in a second with the stick fully over; the most and least left to turn
        private const val TURN_UNITS = 11f
        private const val OWED_MOST = 9f
        private const val OWED_LEAST = 0.03f
        /** Mouse counts for a drag of one unit (a tenth of the screen's short side), with "pad_camera_mouse" */
        const val MOUSE_PER_UNIT = 120f
        /** A button's bit in the state reported (as named in "pad_buttons"), 0 if unknown. */
        fun bitOf(name: String): Int = BITS[name.uppercase()] ?: 0
        private val BITS = mapOf(
            "UP" to UP, "DOWN" to DOWN, "LEFT" to LEFT, "RIGHT" to RIGHT, "START" to 0x0010, "BACK" to 0x0020,
            "LS" to 0x0040, "RS" to 0x0080, "LB" to 0x0100, "RB" to 0x0200, "A" to 0x1000, "B" to 0x2000, "X" to 0x4000,
            "Y" to 0x8000, "LT" to LT_BIT, "RT" to RT_BIT)
        private val COLOURS = mapOf(
            "A" to 0x2E9E4A, "B" to 0xC8322E, "X" to 0x2B6FD6, "Y" to 0xD8B020, "LB" to 0x9A9AA8, "RB" to 0x9A9AA8,
            "LT" to 0x8A8A98, "RT" to 0x8A8A98, "UP" to 0x5A5A6A, "DOWN" to 0x5A5A6A, "LEFT" to 0x5A5A6A, "RIGHT" to 0x5A5A6A, "START" to 0xD8B020, "BACK" to 0x707080, "LS" to 0x707080, "RS" to 0x707080)
    }
}
