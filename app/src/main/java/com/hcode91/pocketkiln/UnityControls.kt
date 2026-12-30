package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.app.Activity
import android.content.Intent
import android.graphics.Color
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

/**
 * Touch for the old Unity games PocketKiln plays itself (relic/UnityGameActivity): fingers on the picture go to the game
 * as they are; a game that was made for a controller only also gets its moves from the same fingers ([Layout]); and on top
 * of either, the player's own control profile (on-screen buttons, gestures, remapped controllers), as every other game has.
 */
class UnityControls(private val a: Activity, private val root: FrameLayout, private val picture: View, private val pkg: String, title: String, private val out: Engine) {
    /** The game's own input. */
    interface Engine {
        fun touch(action: Int, index: Int, ids: IntArray, xyPressure: FloatArray, time: Long)
        fun key(action: Int, code: Int, unicode: Int, time: Long)
        /** Holds the game, or lets it go on (once no menu is open over it). */
        fun pause(paused: Boolean)
        fun fullScreen()
    }

    /**
     * What a controller-only game needs on touch. [firstLevel]: scenes from this number on are played, those before are
     * menus. [steer]: holding the left or right half of the screen is the stick held that way. [clear]: the part of the
     * picture (left, top, right, bottom as fractions) with the game's own touch buttons, where a finger doesn't steer.
     * [wide]: the widest picture the game draws whole; wider screens get bars beside it.
     */
    private class Layout(val firstLevel: Int, val steer: Boolean, val clear: FloatArray?, val wide: Float, val hint: String)

    private val moves = LAYOUTS[pkg]
    private val density = a.resources.displayMetrics.density
    private var scene = -1
    private val playing get() = moves != null && scene >= moves.firstLevel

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

    private fun pad() {
        val now = HashSet<Int>()
        for ((name, bit) in Binding.PAD_BITS) if (runner.buttons and bit != 0) PAD_CODES[name]?.let { now += it }
        if (runner.lt > 0) now += KeyEvent.KEYCODE_BUTTON_L2
        if (runner.rt > 0) now += KeyEvent.KEYCODE_BUTTON_R2
        for (c in padHeld - now) send(c, false)
        for (c in now - padHeld) send(c, true)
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

        fun release() { steering.clear(); hold(0) }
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
        setOnClickListener { back() }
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

    init { applyProfile(ControlProfiles.active(a, "unity-$pkg")) }

    /** The Controls menu: profiles, on-screen buttons, controller mapping, gestures. */
    fun show() = menu.show()

    private fun applyProfile(p: ControlProfile) {
        runner.releaseAll()
        area.release()
        profile = p
        layer.show(p)
        showPause()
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

    private companion object {
        const val REQ_EXPORT = 7101
        const val REQ_IMPORT = 7102

        val PAD_CODES = mapOf(
            "UP" to KeyEvent.KEYCODE_DPAD_UP, "DOWN" to KeyEvent.KEYCODE_DPAD_DOWN, "LEFT" to KeyEvent.KEYCODE_DPAD_LEFT, "RIGHT" to KeyEvent.KEYCODE_DPAD_RIGHT,
            "START" to KeyEvent.KEYCODE_BUTTON_START, "BACK" to KeyEvent.KEYCODE_BUTTON_SELECT, "LS" to KeyEvent.KEYCODE_BUTTON_THUMBL, "RS" to KeyEvent.KEYCODE_BUTTON_THUMBR,
            "LB" to KeyEvent.KEYCODE_BUTTON_L1, "RB" to KeyEvent.KEYCODE_BUTTON_R1, "A" to KeyEvent.KEYCODE_BUTTON_A, "B" to KeyEvent.KEYCODE_BUTTON_B,
            "X" to KeyEvent.KEYCODE_BUTTON_X, "Y" to KeyEvent.KEYCODE_BUTTON_Y,
        )

        /** Games whose TV-box version left out the touch controls their phone version had. */
        val LAYOUTS = mapOf(
            // 4-Color Taxi (GameStick): scenes 0 logo, 1 menus, 2.. levels; the wrench (repair) is the game's own button
            "net.ShadowBrain.FourColorTaxi" to Layout(2, true, floatArrayOf(0.70f, 0.78f, 0.84f, 1f), 16f / 9f, "Hold the left or right side to steer"),
        )
    }
}
