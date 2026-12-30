package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.RectF
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import kotlin.math.abs
import kotlin.math.hypot

/**
 * Carries out a profile's actions ([Binding]s) in the game: presses and releases, with presses of the same key or
 * button from several places (an on-screen button and a controller button, say) counted, so letting go of one doesn't
 * release the other. [viewSize] gives the game view's size in pixels, for actions at a point of the screen.
 */
class ActionRunner(private val viewSize: () -> Pair<Int, Int>, private val out: Out = KilnOut, private val padChanged: () -> Unit) {
    /** Where the actions go: the recompiled game ([KilnOut]), or another engine's own input. */
    interface Out {
        fun setKey(vk: Int, down: Boolean)
        fun mouseTo(x: Float, y: Float)
        fun mouseButton(button: Int, down: Boolean)
        fun mouseWheel(dir: Int)
    }
    object KilnOut : Out {
        override fun setKey(vk: Int, down: Boolean) = Kiln.setKey(vk, down)
        override fun mouseTo(x: Float, y: Float) = Kiln.mouseTo(x, y)
        override fun mouseButton(button: Int, down: Boolean) = Kiln.mouseButton(button, down)
        override fun mouseWheel(dir: Int) = Kiln.mouseWheel(dir)
    }


    private val main = Handler(Looper.getMainLooper())
    private val keyCount = IntArray(256)
    private val mouseCount = IntArray(3)
    private val padCount = HashMap<String, Int>()

    /** XInput button bits the profile holds down, and its trigger values, merged with the rest in GameActivity.push(). */
    var buttons = 0; private set
    var lt = 0; private set
    var rt = 0; private set

    private fun px(x: Float, y: Float) = viewSize().let { (w, h) -> x * w to y * h }

    fun press(b: Binding) {
        when (b) {
            Binding.None -> {}
            is Binding.Pad -> { padCount[b.button] = (padCount[b.button] ?: 0) + 1; pad() }
            is Binding.Key -> if (keyCount[b.vk]++ == 0) out.setKey(b.vk, true)
            is Binding.Mouse -> if (mouseCount[b.button]++ == 0) out.mouseButton(b.button, true)
            is Binding.Wheel -> out.mouseWheel(b.dir)
            is Binding.Tap -> {
                val (x, y) = px(b.x, b.y)
                val button = if (b.fingers == 2) 1 else 0
                out.mouseTo(x, y)
                out.mouseButton(button, true)
                main.postDelayed({ out.mouseButton(button, mouseCount[button] > 0) }, TAP_MS)
            }
            is Binding.Hold -> {
                val (x, y) = px(b.x, b.y)
                out.mouseTo(x, y)
                if (mouseCount[0]++ == 0) out.mouseButton(0, true)
            }
            is Binding.Swipe -> swipe(b)
            is Binding.Pinch -> {
                val (x, y) = px(b.x, b.y)
                out.mouseTo(x, y)
                // a pinch is the mouse wheel there, a click at a time so the game sees each one
                for (k in 0 until PINCH_CLICKS) main.postDelayed({ out.mouseWheel(if (b.out) 1 else -1) }, k * 40L)
            }
        }
    }

    fun release(b: Binding) {
        when (b) {
            is Binding.Pad -> { padCount[b.button] = ((padCount[b.button] ?: 0) - 1).coerceAtLeast(0); pad() }
            is Binding.Key -> if (keyCount[b.vk] > 0 && --keyCount[b.vk] == 0) out.setKey(b.vk, false)
            is Binding.Mouse -> if (mouseCount[b.button] > 0 && --mouseCount[b.button] == 0) out.mouseButton(b.button, false)
            is Binding.Hold -> if (mouseCount[0] > 0 && --mouseCount[0] == 0) out.mouseButton(0, false)
            else -> {} // taps, swipes, pinches and the wheel finish by themselves
        }
    }

    /** A press and release, for gestures (which are over by the time they're recognised). */
    fun once(b: Binding) {
        press(b)
        if (b is Binding.Pad || b is Binding.Key || b is Binding.Mouse || b is Binding.Hold) main.postDelayed({ release(b) }, TAP_MS)
    }

    /** Lets go of everything (leaving the game, switching profile). */
    fun releaseAll() {
        main.removeCallbacksAndMessages(null)
        for (vk in 0 until 256) if (keyCount[vk] > 0) { keyCount[vk] = 0; out.setKey(vk, false) }
        for (m in 0 until 3) if (mouseCount[m] > 0) { mouseCount[m] = 0; out.mouseButton(m, false) }
        padCount.clear()
        pad()
    }

    private fun pad() {
        var bits = 0
        for ((name, n) in padCount) if (n > 0) bits = bits or (Binding.PAD_BITS[name] ?: 0)
        buttons = bits
        lt = if ((padCount["LT"] ?: 0) > 0) 255 else 0
        rt = if ((padCount["RT"] ?: 0) > 0) 255 else 0
        padChanged()
    }

    private fun swipe(b: Binding.Swipe) {
        val (x0, y0) = px(b.x, b.y)
        val (x1, y1) = px(b.toX, b.toY)
        val steps = (b.ms / STEP_MS).toInt().coerceAtLeast(2)
        out.mouseTo(x0, y0)
        out.mouseButton(0, true)
        for (k in 1..steps) main.postDelayed({
            val t = k.toFloat() / steps
            out.mouseTo(x0 + (x1 - x0) * t, y0 + (y1 - y0) * t)
            if (k == steps) main.postDelayed({ out.mouseButton(0, mouseCount[0] > 0) }, STEP_MS)
        }, k * STEP_MS)
    }

    companion object {
        /** About three frames: long enough for a game that reads the mouse once a frame to see a click. */
        const val TAP_MS = 60L
        private const val STEP_MS = 16L
        private const val PINCH_CLICKS = 3
    }
}

/**
 * The player's own on-screen buttons, over the game's layout. Each is a view of its own put straight into the game's
 * screen ([screen], just above [below]), not in a full-screen layer: a layer holding one finger would be handed every
 * other finger too, taking them from the layout underneath. In edit mode they're dragged to move and tapped to change.
 */
class ProfileLayer(private val context: Context, private val runner: ActionRunner, private val screen: FrameLayout, private val below: View) {
    private val density = context.resources.displayMetrics.density
    private val views = ArrayList<ButtonView>()
    var editing = false
        set(v) { field = v; views.forEach { it.invalidate() } }
    /** In edit mode: a button was tapped (to change it) or moved (to save). */
    var onEditTap: (ControlProfile.TouchButton) -> Unit = {}
    var onMoved: (ControlProfile.TouchButton) -> Unit = {}

    init {
        screen.addOnLayoutChangeListener { _, l, t, r, b, ol, ot, or_, ob ->
            if (r - l != or_ - ol || b - t != ob - ot) screen.post { views.forEach { it.place() } }
        }
    }

    fun show(p: ControlProfile) {
        views.forEach { it.letGo(); screen.removeView(it) }
        views.clear()
        val at = screen.indexOfChild(below) + 1
        for ((k, b) in p.buttons.withIndex()) {
            val v = ButtonView(b)
            views += v
            screen.addView(v, at + k, FrameLayout.LayoutParams(0, 0))
            v.place()
        }
        screen.post { views.forEach { it.place() } }
    }

    private inner class ButtonView(var b: ControlProfile.TouchButton) : View(context) {
        private val fill = Paint(Paint.ANTI_ALIAS_FLAG)
        private val edge = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = 2 * density }
        private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.WHITE; textAlign = Paint.Align.CENTER; isFakeBoldText = true }
        private val rect = RectF()
        private var down = false
        private var dragFrom: Pair<Float, Float>? = null
        private var moved = false

        fun place() {
            val s = (b.size * density).toInt()
            val pw = screen.width.takeIf { it > 0 } ?: return
            val ph = screen.height.takeIf { it > 0 } ?: return
            layoutParams = FrameLayout.LayoutParams(s, s).apply {
                leftMargin = (b.x * pw - s / 2f).toInt().coerceIn(0, (pw - s).coerceAtLeast(0))
                topMargin = (b.y * ph - s / 2f).toInt().coerceIn(0, (ph - s).coerceAtLeast(0))
            }
        }

        fun letGo() { if (down) { down = false; runner.release(b.binding) } }

        override fun onDraw(c: Canvas) {
            val inset = 2 * density
            rect.set(inset, inset, width - inset, height - inset)
            fill.color = if (down) Color.argb(150, 255, 255, 255) else Color.argb(70, 255, 255, 255)
            edge.color = if (editing) Color.rgb(255, 196, 40) else Color.argb(170, 255, 255, 255)
            edge.pathEffect = if (editing) DashPathEffect(floatArrayOf(8 * density, 5 * density), 0f) else null
            val r = if (b.round) width / 2f else 12 * density
            c.drawRoundRect(rect, r, r, fill)
            c.drawRoundRect(rect, r, r, edge)
            val label = b.label.ifEmpty { if (editing) "?" else "" }
            if (label.isNotEmpty()) {
                text.textSize = (if (label.length <= 2) 0.36f else if (label.length <= 5) 0.24f else 0.17f) * width
                c.drawText(label, width / 2f, height / 2f - (text.ascent() + text.descent()) / 2f, text)
            }
        }

        @SuppressLint("ClickableViewAccessibility")
        override fun onTouchEvent(e: MotionEvent): Boolean {
            if (editing) return edit(e)
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN -> { down = true; runner.press(b.binding); invalidate() }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> { letGo(); invalidate() }
            }
            return true
        }

        private fun edit(e: MotionEvent): Boolean {
            val p = screen
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN -> { dragFrom = e.rawX to e.rawY; moved = false }
                MotionEvent.ACTION_MOVE -> {
                    val (fx, fy) = dragFrom ?: return true
                    if (!moved && hypot(e.rawX - fx, e.rawY - fy) < 10 * density) return true
                    moved = true
                    val loc = IntArray(2).also { p.getLocationOnScreen(it) }
                    b = b.copy(
                        x = ((e.rawX - loc[0]) / p.width).coerceIn(0f, 1f),
                        y = ((e.rawY - loc[1]) / p.height).coerceIn(0f, 1f),
                    )
                    place()
                }
                MotionEvent.ACTION_UP -> if (moved) onMoved(b) else onEditTap(b)
            }
            return true
        }
    }
}

/**
 * Recognises the profile's screen gestures from every touch on the game (watched, not taken: the layout underneath
 * still gets them): two- and three-finger taps, two-finger swipes, and pinches.
 */
class GestureWatcher(context: Context, private val fire: (String) -> Unit) {
    private val density = context.resources.displayMetrics.density
    private var start = 0L
    private var most = 0
    private var x0 = 0f; private var y0 = 0f; private var gap0 = 0f
    private var x1 = 0f; private var y1 = 0f; private var gap1 = 0f
    private var twoSeen = false

    fun watch(e: MotionEvent) {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> { start = SystemClock.uptimeMillis(); most = 1; twoSeen = false }
            MotionEvent.ACTION_POINTER_DOWN -> {
                most = maxOf(most, e.pointerCount)
                if (e.pointerCount == 2 && !twoSeen) {
                    twoSeen = true
                    centre(e).let { (x, y, g) -> x0 = x; y0 = y; gap0 = g; x1 = x; y1 = y; gap1 = g }
                }
            }
            MotionEvent.ACTION_MOVE -> if (twoSeen && e.pointerCount >= 2) centre(e).let { (x, y, g) -> x1 = x; y1 = y; gap1 = g }
            MotionEvent.ACTION_UP -> {
                val quick = SystemClock.uptimeMillis() - start < TAP_MAX_MS
                val far = FAR_DP * density
                when {
                    most >= 3 -> if (quick) fire("tap3")
                    most == 2 -> {
                        val dg = gap1 - gap0
                        val dx = x1 - x0
                        val dy = y1 - y0
                        when {
                            abs(dg) > far && abs(dg) > hypot(dx, dy) -> fire(if (dg > 0) "pinch_out" else "pinch_in")
                            hypot(dx, dy) > far -> fire(
                                if (abs(dx) > abs(dy)) (if (dx > 0) "swipe2_right" else "swipe2_left")
                                else (if (dy > 0) "swipe2_down" else "swipe2_up"))
                            quick && hypot(dx, dy) < far / 3 -> fire("tap2")
                        }
                    }
                }
                most = 0; twoSeen = false
            }
            MotionEvent.ACTION_CANCEL -> { most = 0; twoSeen = false }
        }
    }

    private fun centre(e: MotionEvent): Triple<Float, Float, Float> {
        val ax = e.getX(0); val ay = e.getY(0); val bx = e.getX(1); val by = e.getY(1)
        return Triple((ax + bx) / 2, (ay + by) / 2, hypot(ax - bx, ay - by))
    }

    companion object {
        private const val TAP_MAX_MS = 300L
        private const val FAR_DP = 70f
    }
}

/**
 * A full-screen layer for choosing where a touch action happens: a tap marks a point; for a swipe, a drag from where
 * it starts to where it ends. [done] gets fractions of the screen (x, y, and for a swipe the end too), or null if the
 * player backed out.
 */
@SuppressLint("ViewConstructor")
class SpotPicker(context: Context, private val swipe: Boolean, private val done: (FloatArray?) -> Unit) : View(context) {
    private val density = resources.displayMetrics.density
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.rgb(255, 196, 40); strokeWidth = 4 * density }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.WHITE; textSize = 18 * density; textAlign = Paint.Align.CENTER; isFakeBoldText = true }
    private var a: Pair<Float, Float>? = null
    private var b: Pair<Float, Float>? = null

    init { isFocusable = true; isFocusableInTouchMode = true }

    override fun onDraw(c: Canvas) {
        c.drawColor(Color.argb(90, 0, 0, 0))
        c.drawText(if (swipe) "Drag from where the swipe starts to where it ends" else "Tap the spot", width / 2f, 48 * density, text)
        c.drawText("(Back to cancel)", width / 2f, 74 * density, text.apply { textSize = 13 * density })
        text.textSize = 18 * density
        a?.let { (x, y) -> c.drawCircle(x, y, 14 * density, paint) }
        val s = a; val t = b
        if (s != null && t != null) { c.drawLine(s.first, s.second, t.first, t.second, paint); c.drawCircle(t.first, t.second, 8 * density, paint) }
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> { a = e.x to e.y; b = null }
            MotionEvent.ACTION_MOVE -> if (swipe) b = e.x to e.y
            MotionEvent.ACTION_UP -> {
                val s = a ?: return true
                val t = b
                if (swipe && (t == null || hypot(t.first - s.first, t.second - s.second) < 30 * density)) { a = null; b = null; invalidate(); return true }
                done(if (swipe && t != null) floatArrayOf(s.first / width, s.second / height, t.first / width, t.second / height)
                    else floatArrayOf(s.first / width, s.second / height))
                return true
            }
        }
        invalidate()
        return true
    }

    override fun onKeyDown(keyCode: Int, event: android.view.KeyEvent): Boolean {
        if (keyCode == android.view.KeyEvent.KEYCODE_BACK) { done(null); return true }
        return super.onKeyDown(keyCode, event)
    }
}
