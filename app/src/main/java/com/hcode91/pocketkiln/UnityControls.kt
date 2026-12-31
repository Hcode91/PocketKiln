package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.app.Activity
import android.content.Intent
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.SystemClock
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import kotlin.math.abs
import kotlin.math.hypot

/**
 * Touch for the old Unity games PocketKiln plays itself (relic/UnityGameActivity): fingers on the picture go to the game
 * as they are; a game that was made for a controller only also gets its moves from the same fingers ([Layout], [Pad]); and
 * on top of either, the player's own control profile (on-screen buttons, gestures, remapped controllers), as every other
 * game has. [corona]: a Corona game, whose scenes aren't known. [gameStick]: the game was made for the GameStick, a TV box that only had a controller.
 */
class UnityControls(private val a: Activity, private val root: FrameLayout, private val picture: View, private val pkg: String, title: String, gameStick: Boolean, corona: Boolean, private val out: Engine) {
    /** The game's own input. */
    interface Engine {
        fun touch(action: Int, index: Int, ids: IntArray, xyPressure: FloatArray, time: Long)
        fun key(action: Int, code: Int, unicode: Int, time: Long)
        /** A button of the controller the fingers stand in for ([PAD_ID]). */
        fun padKey(action: Int, code: Int, time: Long)
        /** Where that controller's sticks and d-pad are, in the order of [PAD_AXES]. */
        fun padAxes(values: FloatArray, time: Long)
        /** Holds the game, or lets it go on (once no menu is open over it). */
        fun pause(paused: Boolean)
        fun fullScreen()
    }

    /**
     * What a controller-only game needs on touch. [menus]: the scenes that are menus; all others are played (none: every
     * scene is). [steer]: holding the left or right half of the screen is the arrow key held that way. [clear]: the part
     * of the picture (left, top, right, bottom as fractions) with the game's own touch buttons, where a finger doesn't
     * steer. [wide]: the widest picture the game draws whole; wider screens get bars beside it.
     */
    private class Layout(val menus: Set<Int>, val steer: Boolean, val clear: FloatArray?, val wide: Float, val hint: String, val pad: Pad? = null)

    /**
     * Fingers as a controller, for a game that knows nothing else. [left]: a finger on the left half is the left stick
     * ([STICK]), the d-pad ([DPAD]) or both, from wherever it lands. [right]: a finger on the right half (or anywhere, without a left stick) holds A ([FIRE]) or
     * is the right stick ([STICK]). [up]: the button held as well while that finger is pushed up. [menuTouch]: the menus
     * take touches; if not, a tap there is A and a swipe the d-pad. [touch]: the game gets the touches while playing too.
     * [buttons]: the rest, as on-screen buttons the player can move or remove.
     */
    private class Pad(val left: Int, val right: Int, val up: Int, val menuTouch: Boolean, val touch: Boolean, val buttons: List<ControlProfile.TouchButton>)

    private val moves = LAYOUTS[pkg] ?: if (gameStick && pkg !in TOUCH_GAMES) (if (corona) ANY_CORONA else ANY_GAMESTICK) else null
    /** The fingers' controller, unless a real one is connected. */
    private val pad get() = if (realPad) null else moves?.pad
    private var realPad = false
    val wantsPad get() = moves?.pad != null
    private val density = a.resources.displayMetrics.density
    private var scene = -1
    private val playing get() = moves != null && (moves.menus.isEmpty() || scene >= 0 && scene !in moves.menus)

    /** The picture's shape on a screen [w] by [h]: its width. */
    fun pictureWidth(w: Int, h: Int): Int = if (moves == null || w <= h * moves.wide) w else (h * moves.wide).toInt()

    // ---- what the profile's actions do in the game

    private var mouseX = 0f
    private var mouseY = 0f
    private var mouseDown = false
    private val keys = object : ActionRunner.Out {
        override fun setKey(vk: Int, down: Boolean) = Keys.codeFor(vk).let { if (it != 0) send(it, down) }
        override fun mouseTo(x: Float, y: Float) {
            mouseX = x - picture.left; mouseY = y - picture.top
            if (mouseDown) finger(MotionEvent.ACTION_MOVE)
        }
        override fun mouseButton(button: Int, down: Boolean) {
            if (button != 0 || down == mouseDown) return
            mouseDown = down
            finger(if (down) MotionEvent.ACTION_DOWN else MotionEvent.ACTION_UP)
        }
        override fun mouseWheel(dir: Int) {}
        private fun finger(action: Int) = out.touch(action, 0, intArrayOf(9), floatArrayOf(mouseX, mouseY, 1f), SystemClock.uptimeMillis())
    }
    private var padHeld = emptySet<Int>()
    private val runner: ActionRunner = ActionRunner({ root.width to root.height }, keys) { pad() }

    private fun send(code: Int, down: Boolean) = out.key(if (down) KeyEvent.ACTION_DOWN else KeyEvent.ACTION_UP, code, 0, SystemClock.uptimeMillis())

    private val sticks = FloatArray(PAD_AXES.size)
    private fun axis(axis: Int, v: Float) {
        val k = PAD_AXES.indexOf(axis)
        if (sticks[k] == v) return
        sticks[k] = v
        out.padAxes(sticks.clone(), SystemClock.uptimeMillis())
    }

    /** A button on the fingers' controller. Its d-pad is two axes, and also the keys Android makes of them. */
    private fun padKey(code: Int, down: Boolean) {
        when (code) {
            KeyEvent.KEYCODE_DPAD_LEFT, KeyEvent.KEYCODE_DPAD_RIGHT -> axis(MotionEvent.AXIS_HAT_X, if (!down) 0f else if (code == KeyEvent.KEYCODE_DPAD_LEFT) -1f else 1f)
            KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_DPAD_DOWN -> axis(MotionEvent.AXIS_HAT_Y, if (!down) 0f else if (code == KeyEvent.KEYCODE_DPAD_UP) -1f else 1f)
        }
        out.padKey(if (down) KeyEvent.ACTION_DOWN else KeyEvent.ACTION_UP, code, SystemClock.uptimeMillis())
    }
    /** Pressed and let go, long enough for a slow frame to see it. */
    private fun padPress(code: Int) {
        padKey(code, true)
        root.postDelayed({ padKey(code, false) }, 90)
    }

    private fun pad() {
        val now = HashSet<Int>()
        for ((name, bit) in Binding.PAD_BITS) if (runner.buttons and bit != 0) PAD_CODES[name]?.let { now += it }
        if (runner.lt > 0) now += KeyEvent.KEYCODE_BUTTON_L2
        if (runner.rt > 0) now += KeyEvent.KEYCODE_BUTTON_R2
        for (c in padHeld - now) if (pad != null) padKey(c, false) else send(c, false)
        for (c in now - padHeld) if (pad != null) padKey(c, true) else send(c, true)
        padHeld = now
    }

    // ---- fingers on the picture

    /** Under the player's buttons, over the picture: every finger that isn't on a button. */
    @SuppressLint("ClickableViewAccessibility", "ViewConstructor")
    private inner class Area : View(a) {
        private val steering = LinkedHashMap<Int, Float>()  // fingers that steer, oldest first, and where they are
        private var held = 0

        override fun onTouchEvent(e: MotionEvent): Boolean {
            if (layer.editing) return true
            if (profile.gestures.isNotEmpty()) gestures.watch(e)
            if (profile.layout == ControlProfile.LAYOUT_HIDDEN) { release(); return true }
            pad?.let { p ->
                drive(p, e)
                if (!(if (playing) p.touch else p.menuTouch)) return true
            }
            steer(e)
            val n = e.pointerCount
            val v = FloatArray(n * 3)
            for (k in 0 until n) {
                v[k * 3] = e.getX(k) - picture.left
                v[k * 3 + 1] = e.getY(k) - picture.top
                v[k * 3 + 2] = e.getPressure(k)
            }
            out.touch(e.actionMasked, e.actionIndex, IntArray(n) { e.getPointerId(it) }, v, e.eventTime)
            return true
        }

        private fun steer(e: MotionEvent) {
            val l = moves ?: return
            if (!l.steer) return
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    if (e.actionMasked == MotionEvent.ACTION_DOWN) steering.clear()
                    val k = e.actionIndex
                    if (playing && !clear(l, e.getX(k), e.getY(k))) steering[e.getPointerId(k)] = e.getX(k)
                }
                MotionEvent.ACTION_MOVE -> for (k in 0 until e.pointerCount) {
                    val id = e.getPointerId(k)
                    if (id in steering) steering[id] = e.getX(k)
                }
                MotionEvent.ACTION_POINTER_UP -> steering.remove(e.getPointerId(e.actionIndex))
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> steering.clear()
            }
            // the newest finger decides, so a quick tap on the other side counters without letting go
            val x = steering.values.lastOrNull()
            hold(if (x == null) 0 else if (x < width / 2f) KeyEvent.KEYCODE_DPAD_LEFT else KeyEvent.KEYCODE_DPAD_RIGHT)
        }

        private fun clear(l: Layout, x: Float, y: Float): Boolean {
            val c = l.clear ?: return false
            val fx = (x - picture.left) / picture.width.coerceAtLeast(1)
            val fy = (y - picture.top) / picture.height.coerceAtLeast(1)
            return fx >= c[0] && fy >= c[1] && fx <= c[2] && fy <= c[3]
        }

        private fun hold(code: Int) {
            if (code == held) return
            if (held != 0) send(held, false)
            held = code
            if (code != 0) send(code, true)
        }

        // ---- the fingers as a controller

        private inner class Finger(val id: Int, val menu: Boolean, val left: Boolean, var x0: Float, var y0: Float) {
            var x = x0; var y = y0
            val since = SystemClock.uptimeMillis()
            var moved = false
            var up = false
        }
        private val fingers = ArrayList<Finger>()
        private var firing = false
        private val ring = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = 2 * density; color = Color.argb(70, 255, 255, 255) }
        private val knob = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(60, 255, 255, 255) }

        private fun isStick(p: Pad, f: Finger) = !f.menu && (f.left || p.right == STICK)

        private fun drive(p: Pad, e: MotionEvent) {
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    if (e.actionMasked == MotionEvent.ACTION_DOWN) letGo()
                    val k = e.actionIndex
                    val left = p.left != NONE && e.getX(k) < width / 2f
                    val f = Finger(e.getPointerId(k), !playing, left, e.getX(k), e.getY(k))
                    // one finger to a stick, and none where the game's menus take the touches themselves
                    if (!(f.menu && p.menuTouch) && !(isStick(p, f) && fingers.any { isStick(p, it) && it.left == left })) fingers += f
                }
                MotionEvent.ACTION_MOVE -> for (f in fingers) {
                    val k = e.findPointerIndex(f.id)
                    if (k >= 0) { f.x = e.getX(k); f.y = e.getY(k); moved(p, f) }
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                    val f = fingers.find { it.id == e.getPointerId(e.actionIndex) }
                    if (f != null) {
                        fingers.remove(f)
                        val tap = !f.moved && SystemClock.uptimeMillis() - f.since < 300
                        if (tap && (f.menu || p.right == STICK)) padPress(KeyEvent.KEYCODE_BUTTON_A)
                    }
                }
                MotionEvent.ACTION_CANCEL -> fingers.clear()
            }
            apply(p)
        }

        private fun moved(p: Pad, f: Finger) {
            val dx = f.x - f.x0
            val dy = f.y - f.y0
            if (hypot(dx, dy) > 14 * density) f.moved = true
            if (f.menu) {
                if (maxOf(abs(dx), abs(dy)) < 56 * density) return
                padPress(if (abs(dx) > abs(dy)) (if (dx < 0) KeyEvent.KEYCODE_DPAD_LEFT else KeyEvent.KEYCODE_DPAD_RIGHT)
                    else if (dy < 0) KeyEvent.KEYCODE_DPAD_UP else KeyEvent.KEYCODE_DPAD_DOWN)
                f.x0 = f.x; f.y0 = f.y  // going on moves on to the next one
            } else if (isStick(p, f)) {
                // the stick's middle comes along once the finger is past its edge, so turning back answers at once
                val r = REACH * density
                val d = hypot(dx, dy)
                if (d > r) { f.x0 = f.x - dx * r / d; f.y0 = f.y - dy * r / d }
            } else f.up = -dy > (if (f.up) 22 else 36) * density
        }

        /** What the fingers down now hold on the controller. */
        private fun apply(p: Pad) {
            val r = REACH * density
            val l = fingers.find { isStick(p, it) && it.left }
            val x = if (l == null) 0f else ((l.x - l.x0) / r).coerceIn(-1f, 1f)
            val y = if (l == null) 0f else ((l.y - l.y0) / r).coerceIn(-1f, 1f)
            if (p.left and STICK != 0) { axis(MotionEvent.AXIS_X, x); axis(MotionEvent.AXIS_Y, y) }
            if (p.left and DPAD != 0) {
                arrows(KeyEvent.KEYCODE_DPAD_LEFT, KeyEvent.KEYCODE_DPAD_RIGHT, if (abs(x) < 0.3f || abs(x) * 2 < abs(y)) 0 else if (x < 0) -1 else 1, 0)
                arrows(KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_DPAD_DOWN, if (abs(y) < 0.45f || abs(y) * 2 < abs(x)) 0 else if (y < 0) -1 else 1, 1)
            }
            if (p.right == STICK) {
                val s = fingers.find { isStick(p, it) && !it.left }
                axis(MotionEvent.AXIS_Z, if (s == null) 0f else ((s.x - s.x0) / r).coerceIn(-1f, 1f))
                axis(MotionEvent.AXIS_RZ, if (s == null) 0f else ((s.y - s.y0) / r).coerceIn(-1f, 1f))
            }
            val fire = p.right == FIRE && fingers.any { !it.menu && !it.left }
            if (fire != firing) { firing = fire; padKey(KeyEvent.KEYCODE_BUTTON_A, fire) }
            val push = p.up != 0 && fingers.any { it.up }
            if (push != pushing) { pushing = push; padKey(p.up, push) }
            invalidate()
        }
        private var pushing = false
        private val arrow = IntArray(2)
        private fun arrows(less: Int, more: Int, now: Int, k: Int) {
            val was = arrow[k]
            if (now == was) return
            arrow[k] = now
            if (was != 0) padKey(if (was < 0) less else more, false)
            if (now != 0) padKey(if (now < 0) less else more, true)
        }

        private fun letGo() {
            fingers.clear()
            if (pad != null) apply(pad!!)
        }

        override fun onDraw(c: Canvas) {
            val p = pad ?: return
            for (f in fingers) if (isStick(p, f)) {
                c.drawCircle(f.x0, f.y0, REACH * density, ring)
                c.drawCircle(f.x, f.y, REACH * density * 0.42f, knob)
            }
        }

        fun release() { steering.clear(); hold(0); letGo() }
    }

    private val area = Area()
    private var profile = ControlProfile(ControlProfile.DEFAULT_NAME)
    private val layer: ProfileLayer
    private val gestures = GestureWatcher(a) { g -> profile.gestures[g]?.let { runner.once(it) } }
    private var editBar: View? = null
    private var picking: SpotPicker? = null
    private var pendingExport: String? = null
    private var pendingImport: ((String) -> Unit)? = null

    /** The game's own pause button is on the controller: a small one on the screen while playing. */
    private val pauseButton = TextView(a).apply {
        text = "\u275A\u275A"
        contentDescription = "Pause"
        textSize = 15f
        gravity = Gravity.CENTER
        setTextColor(Color.argb(200, 255, 255, 255))
        background = GradientDrawable().apply { shape = GradientDrawable.OVAL; setColor(Color.argb(70, 0, 0, 0)) }
        visibility = View.GONE
        setOnClickListener { if (pad != null) padPress(KeyEvent.KEYCODE_BUTTON_START) else back() }
    }
    private var hint: TextView? = null

    init {
        val at = root.indexOfChild(picture) + 1
        root.addView(area, at, FrameLayout.LayoutParams(-1, -1))
        layer = ProfileLayer(a, runner, root, area)
        val s = (44 * density).toInt()
        root.addView(pauseButton, FrameLayout.LayoutParams(s, s, Gravity.TOP or Gravity.START).apply { topMargin = s / 4; leftMargin = s / 4 })
    }

    private val host = object : ControlsMenu.Host {
        override fun applied(p: ControlProfile) = applyProfile(p)
        override fun exportFile(name: String, text: String) {
            pendingExport = text
            @Suppress("DEPRECATION")
            a.startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("application/json")
                .putExtra(Intent.EXTRA_TITLE, name), REQ_EXPORT)
        }
        override fun importFile(got: (String) -> Unit) {
            pendingImport = got
            @Suppress("DEPRECATION")
            a.startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_IMPORT)
        }
        override val editButtons: (() -> Unit) get() = { startEditing() }
        override val pickSpot: ((Boolean, (FloatArray?) -> Unit) -> Unit) get() = { swipe, done -> pick(swipe, done) }
        override fun closed() = out.fullScreen()
    }
    private val menu = ControlsMenu(a, "unity-$pkg", title, host)

    init { moves?.pad?.let { ControlProfiles.seed(a, "unity-$pkg", ControlProfile(ControlProfile.DEFAULT_NAME, buttons = it.buttons)) } }
    init { applyProfile(ControlProfiles.active(a, "unity-$pkg")) }

    /** The Controls menu: profiles, on-screen buttons, controller mapping, gestures. */
    fun show() = menu.show()

    private fun applyProfile(p: ControlProfile) {
        runner.releaseAll()
        area.release()
        profile = p
        showButtons()
        showPause()
    }

    /** A game made for a controller only needs none of the buttons while a real one is there. */
    private fun showButtons() = layer.show(if (realPad && wantsPad && !layer.editing) profile.copy(buttons = emptyList()) else profile)

    /** Whether a real controller is connected: the fingers then leave the game to it. */
    fun realPad(there: Boolean) {
        if (there == realPad) return
        runner.releaseAll()
        area.release()
        realPad = there
        if (!layer.editing) showButtons()
    }

    private fun showPause() { pauseButton.visibility = if (playing && !layer.editing && profile.layout != ControlProfile.LAYOUT_HIDDEN) View.VISIBLE else View.GONE }

    /** The game moved to another scene. */
    fun scene(n: Int) {
        val was = playing
        scene = n
        area.release()
        showPause()
        if (playing && !was && moves != null && hint == null) {
            val t = TextView(a).apply {
                text = moves.hint
                textSize = 17f
                setTextColor(Color.WHITE)
                setShadowLayer(6f, 0f, 0f, Color.BLACK)
                val p = (12 * density).toInt()
                setPadding(p * 2, p, p * 2, p)
                background = GradientDrawable().apply { cornerRadius = 24 * density; setColor(Color.argb(150, 0, 0, 0)) }
            }
            hint = t
            root.addView(t, FrameLayout.LayoutParams(-2, -2, Gravity.CENTER_HORIZONTAL or Gravity.TOP).apply { topMargin = (56 * density).toInt() })
            t.animate().alpha(0f).setStartDelay(4000).setDuration(800).withEndAction { root.removeView(t) }.start()
        }
    }

    /** The game's Back: its pause menu, or the menu before this one. */
    fun back() {
        send(KeyEvent.KEYCODE_BACK, true)
        root.postDelayed({ send(KeyEvent.KEYCODE_BACK, false) }, 80)
    }

    fun releaseAll() { runner.releaseAll(); area.release() }

    // ---- remapped controllers and keyboards

    private val heldMapped = HashSet<String>()

    /** True when the profile has this key do something else. */
    fun key(e: KeyEvent): Boolean {
        val name = "key:${e.keyCode}"
        val bind = profile.physical[name] ?: return false
        if (e.action == KeyEvent.ACTION_DOWN) { if (e.repeatCount == 0 && heldMapped.add(name)) runner.press(bind) }
        else if (heldMapped.remove(name)) runner.release(bind)
        return true
    }

    /** True when the profile uses this controller's triggers or sticks for something else. */
    fun axes(e: MotionEvent): Boolean {
        val mapped = profile.physical.filterKeys { it.startsWith("axis:") }
        if (mapped.isEmpty()) return false
        val on = ControlProfileInput.held(e)
        for ((name, bind) in mapped) {
            if (name in on) { if (heldMapped.add(name)) runner.press(bind) }
            else if (heldMapped.remove(name)) runner.release(bind)
        }
        return on.any { it in mapped }
    }

    // ---- editing the on-screen buttons

    val editing get() = layer.editing || picking != null

    private fun startEditing() {
        if (layer.editing) return
        releaseAll()
        layer.editing = true
        showButtons()
        out.pause(true)
        showPause()
        fun chip(label: String, click: () -> Unit) = TextView(a).apply {
            text = label
            setTextColor(Color.WHITE); textSize = 15f; setTypeface(typeface, Typeface.BOLD)
            background = GradientDrawable().apply { cornerRadius = 20 * density; setColor(Color.argb(220, 30, 30, 36)); setStroke((2 * density).toInt(), Color.rgb(255, 196, 40)) }
            setPadding((16 * density).toInt(), (8 * density).toInt(), (16 * density).toInt(), (8 * density).toInt())
            setOnClickListener { click() }
        }
        val bar = LinearLayout(a).apply {
            gravity = Gravity.CENTER
            addView(chip("+ Add button") { menu.addButton() })
            addView(View(a), LinearLayout.LayoutParams((12 * density).toInt(), 1))
            addView(chip("Controls menu") { menu.show() })
            addView(View(a), LinearLayout.LayoutParams((12 * density).toInt(), 1))
            addView(chip("Done") { stopEditing() })
        }
        root.addView(bar, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.CENTER_HORIZONTAL).apply { topMargin = (14 * density).toInt() })
        editBar = bar
        layer.onEditTap = { b -> menu.buttonMenu(b) }
        layer.onMoved = { b -> menu.updateButton(b) }
    }

    private fun stopEditing() {
        if (!layer.editing) return
        editBar?.let { root.removeView(it) }
        editBar = null
        layer.editing = false
        applyProfile(profile)
        out.pause(false)
        out.fullScreen()
    }

    private fun pick(swipe: Boolean, done: (FloatArray?) -> Unit) {
        editBar?.visibility = View.GONE
        if (!layer.editing) out.pause(true)
        val v = SpotPicker(a, swipe) { f ->
            picking?.let { root.removeView(it) }
            picking = null
            editBar?.visibility = View.VISIBLE
            done(f)
            if (!layer.editing) out.pause(false)
        }
        picking = v
        root.addView(v, FrameLayout.LayoutParams(-1, -1))
        v.requestFocus()
    }

    /** Back while editing: true when it was used for that. */
    fun backPressed(): Boolean {
        picking?.let { it.onKeyDown(KeyEvent.KEYCODE_BACK, KeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_BACK)); return true }
        if (layer.editing) { stopEditing(); return true }
        return false
    }

    fun activityResult(request: Int, ok: Boolean, data: Intent?) {
        val uri = data?.data
        when (request) {
            REQ_EXPORT -> {
                val text = pendingExport; pendingExport = null
                if (!ok || uri == null || text == null) return
                val done = runCatching { a.contentResolver.openOutputStream(uri, "wt")!!.use { it.write(text.toByteArray()) } }.isSuccess
                Toast.makeText(a, if (done) "Profile exported" else "Couldn't save the file", Toast.LENGTH_SHORT).show()
            }
            REQ_IMPORT -> {
                val got = pendingImport; pendingImport = null
                if (!ok || uri == null || got == null) return
                val text = runCatching { a.contentResolver.openInputStream(uri)!!.use { it.readBytes().let { b -> b.copyOf(minOf(b.size, 1 shl 20)) }.decodeToString() } }.getOrNull()
                if (text == null) Toast.makeText(a, "Couldn't read the file", Toast.LENGTH_SHORT).show() else got(text)
            }
        }
    }

    companion object {
        /** The fingers' controller: its device number, and its sticks and d-pad. */
        const val PAD_ID = 100
        @JvmField val PAD_AXES = intArrayOf(MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ, MotionEvent.AXIS_HAT_X, MotionEvent.AXIS_HAT_Y)

        /** How far a stick goes from its middle, in dp. */
        private const val REACH = 56f
        private const val NONE = 0
        private const val FIRE = 1
        private const val STICK = 2
        private const val DPAD = 4

        private const val REQ_EXPORT = 7101
        private const val REQ_IMPORT = 7102

        private val PAD_CODES = mapOf(
            "UP" to KeyEvent.KEYCODE_DPAD_UP, "DOWN" to KeyEvent.KEYCODE_DPAD_DOWN, "LEFT" to KeyEvent.KEYCODE_DPAD_LEFT, "RIGHT" to KeyEvent.KEYCODE_DPAD_RIGHT,
            "START" to KeyEvent.KEYCODE_BUTTON_START, "BACK" to KeyEvent.KEYCODE_BUTTON_SELECT, "LS" to KeyEvent.KEYCODE_BUTTON_THUMBL, "RS" to KeyEvent.KEYCODE_BUTTON_THUMBR,
            "LB" to KeyEvent.KEYCODE_BUTTON_L1, "RB" to KeyEvent.KEYCODE_BUTTON_R1, "A" to KeyEvent.KEYCODE_BUTTON_A, "B" to KeyEvent.KEYCODE_BUTTON_B,
            "X" to KeyEvent.KEYCODE_BUTTON_X, "Y" to KeyEvent.KEYCODE_BUTTON_Y,
        )

        private fun button(id: Long, name: String, x: Float, y: Float, size: Int, label: String = name) =
            ControlProfile.TouchButton(id, x, y, size, true, label, Binding.Pad(name))

        /** Games whose TV-box version left out the touch controls their phone version had, or never had any. */
        private val LAYOUTS = mapOf(
            // 4-Color Taxi (GameStick): scenes 0 logo, 1 menus, 2.. levels; the wrench (repair) is the game's own button
            "net.ShadowBrain.FourColorTaxi" to Layout(setOf(0, 1), true, floatArrayOf(0.70f, 0.78f, 0.84f, 1f), 16f / 9f, "Hold the left or right side to steer"),
            // Falling Bird (GameStick): scenes 0, 1 logos, 2 title, 3 the game; one button, and left/right for its questions
            "com.oneleggedseagull.fallingbird" to Layout(setOf(0, 1, 2), false, null, WIDE, "Tap to flap. The arrows choose an answer, a tap takes it",
                Pad(NONE, FIRE, 0, false, false, listOf(button(1, "LEFT", 0.06f, 0.88f, 48, "\u25C0"), button(2, "RIGHT", 0.14f, 0.88f, 48, "\u25B6"), button(3, "B", 0.94f, 0.12f, 44)))),
            // Asteroid 2012 3D (GameStick): scenes 0 loading, 1 its menus and the game; R1 is the engine
            "com.mspacemedia.asteroid2012gs" to Layout(setOf(0), false, null, WIDE, "Left thumb flies, right thumb fires; push it up for the engine.\nB: secondary weapon   X: bomb   Y: hyperspace",
                Pad(STICK, FIRE, KeyEvent.KEYCODE_BUTTON_R1, false, false, listOf(button(1, "Y", 0.95f, 0.36f, 52), button(2, "X", 0.95f, 0.54f, 52), button(3, "B", 0.95f, 0.72f, 52)))),
            // Cube Defender (GameStick): scenes 0 logo, 6 menus, 7 tutorial, 1..5 levels; one stick moves, the other shoots
            "com.parkpossegames.cubedefender.gamestick" to Layout(setOf(0, 6), false, null, 16f / 9f, "Left thumb moves, right thumb shoots that way. A tap is A",
                Pad(STICK, STICK, 0, false, false, listOf(button(1, "B", 0.94f, 0.12f, 44)))),
            // Bloo Kid (GameStick, Corona): the d-pad walks and moves through the menus, A jumps (held: higher) and chooses
            "de.eiswuxe.blookid" to Layout(emptySet(), false, null, 16f / 9f, "Left thumb walks, right thumb jumps: hold for higher.\nIn menus the left thumb moves, a tap on the right chooses",
                Pad(DPAD, FIRE, 0, false, false, listOf(button(1, "B", 0.94f, 0.12f, 44)))),
            // Gridlock (GameStick): scenes 2 cover (takes taps), 3 the game: all four guns move together
            "com.ludometrics.gridlock" to Layout(setOf(0, 1, 2), false, null, WIDE, "Left thumb moves the guns, right thumb fires",
                Pad(STICK, FIRE, 0, true, false, listOf(button(1, "B", 0.94f, 0.12f, 44)))),
        )

        /** GameStick games with touch controls of their own. */
        private val TOUCH_GAMES = setOf("com.LunarPixelGames.beatdrift")

        /** Any other GameStick game: it gets the touches, and a controller on the screen. */
        private val ANY_GAMESTICK = Layout(emptySet(), false, null, WIDE, "This game was made for a controller. Left thumb: the stick",
            Pad(STICK, NONE, 0, true, true, listOf(button(1, "A", 0.90f, 0.86f, 56), button(2, "B", 0.96f, 0.68f, 56), button(3, "X", 0.84f, 0.68f, 56), button(4, "Y", 0.90f, 0.50f, 56))))
        /** The same for Corona, where many know the d-pad only (Android made one of the stick for them). */
        private val ANY_CORONA = Layout(emptySet(), false, null, WIDE, ANY_GAMESTICK.hint, Pad(STICK or DPAD, NONE, 0, true, true, ANY_GAMESTICK.pad!!.buttons))
        private const val WIDE = 99f
    }
}
