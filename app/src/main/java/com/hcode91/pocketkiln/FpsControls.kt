package com.hcode91.pocketkiln

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.text.InputType
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min

/**
 * Touch controls for PC games played with a keyboard and mouse ("fps" layout), mostly gestures:
 *  - left thumb: a movement stick fixed in the bottom left corner that holds W / A / S / D; only touches on it move
 *  - one finger elsewhere: drag to look (in menus, to move the pointer); a quick tap uses / interacts (in menus,
 *    clicks where you tap); press and hold opens the command menu, drag to an order and lift to give it
 *  - two fingers: tap to reload, double tap for the default team command, slide sideways to lean, pinch to zoom,
 *    flick up or down to crouch; in menus, slide up or down to scroll
 *  - three fingers: swipe sideways to switch team
 *  - a few buttons for what has to be held or reached quickly (Fire, Crouch, flashlight, map); dragging a finger
 *    that holds Fire also aims
 *  - Esc top centre, and "More" top right: a panel with all of the game's other keys, open until More is tapped again
 *  - a keyboard button left of Esc, for games whose config lists one ("keyboard"): opens the phone's keyboard to
 *    type names, each character sent as the key that types it on a US keyboard
 * Which keys all this sends comes from the game's config ("fps_buttons", "fps_more", "fps_gestures"), with SWAT 4's
 * as the default. Menus are told apart from gameplay by whether the game shows its mouse cursor.
 */
class FpsControls(
    context: Context,
    buttonSpec: List<Pair<String, String>> = emptyList(),
    moreSpec: List<Pair<String, String>> = emptyList(),
    private val gestureSpec: Map<String, String> = emptyMap(),
) : View(context) {
    /** key: a Windows virtual-key code, or one of the MOUSE_ / WHEEL_ / MORE codes */
    private class Btn(val label: String, val key: Int, val rgb: Int, var cx: Float = 0f, var cy: Float = 0f, var r: Float = 0f)

    private val wantsKeyboard = (buttonSpec + moreSpec).any { keyCode(it.second) == KEYBOARD }
    private val buttons: List<Btn> = (buttonSpec.ifEmpty { DEFAULT }).filter { keyCode(it.second) != KEYBOARD }
        .map { (label, key) -> Btn(label, keyCode(key), colourFor(key)) }
    private val esc = Btn("Esc", 0x1B, 0x8A8A8A)
    private val more: List<Btn> = (moreSpec.ifEmpty { DEFAULT_MORE }).filter { keyCode(it.second) != KEYBOARD }
        .map { (label, key) -> Btn(label, keyCode(key), 0x2E3A4A) }
    private val moreBtn = Btn("More", MORE, 0x8A8A8A)
    private val keyboardBtn = Btn("\u2328", KEYBOARD, 0x8A8A8A)
    private val all = buttons + esc + moreBtn + (if (wantsKeyboard) listOf(keyboardBtn) else emptyList())
    private var typing = false   // the phone's keyboard is open
    private var panelOpen = false
    private val panel = RectF()
    private val panelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(150, 10, 12, 16) }

    private fun gesture(name: String) = keyCode((DEFAULT_GESTURES + gestureSpec)[name] ?: "")
    private val keyTap = gesture("tap")
    private val keyHold = gesture("hold")
    private val keyTwoTap = gesture("two_tap")
    private val keyTwoDouble = gesture("two_double_tap")
    private val keyLeanL = gesture("lean_left")
    private val keyLeanR = gesture("lean_right")
    private val keyPinch = gesture("pinch")
    private val keyFlick = gesture("flick")
    private val keyThree = gesture("three_swipe")
    private val keyIntroTap = gesture("intro_tap")   // before the first menu (skips the logos and movies)

    private var unit = 0f
    private var stickR = 0f
    private var stickPointer = -1
    private var stickOx = 0f
    private var stickOy = 0f
    private var stickX = 0f
    private var stickY = 0f
    private val wasd = BooleanArray(4) // W A S D
    private var menuShown = false     // the menu state last drawn

    // fingers that aren't on a button or the stick: looking, and the gestures
    private class Finger(val x0: Float, val y0: Float, val t0: Long) { var x = x0; var y = y0; var lx = x0; var ly = y0 }
    private val free = LinkedHashMap<Int, Finger>()
    private var moved = false          // the single finger has dragged
    private var holdOpen = false       // press-and-hold opened the command menu
    private var group = 0              // the most fingers down at once in this touch
    private var groupStart = 0L
    private var g0x = 0f; private var g0y = 0f; private var g0d = 0f   // two/three fingers: start centre and spread
    private var groupActed = false     // the gesture did something (so lifting isn't a tap)
    private var leanKey = 0
    private var lastTwoTapAt = 0L
    private var scrollRem = 0f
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

    private val longPress = Runnable {
        // still one finger, not moved: in gameplay, open the command menu
        if (free.size == 1 && group == 1 && !moved && !inMenu()) {
            val f = free.values.first()
            if (isHere(keyHold)) clickHere(keyHold, f.x0, f.y0)   // a click where the finger is (nothing more on lifting)
            else { tapKey(keyHold); holdOpen = true }
            groupActed = true
            performHapticFeedback(android.view.HapticFeedbackConstants.LONG_PRESS)
        }
    }
    private val pendingTwoTap = Runnable { tapKey(keyTwoTap) }

    private fun inMenu() = runCatching { Kiln.cursorShown() }.getOrDefault(false)

    // menus come and go without a touch: redraw when that changes (the stick's resting circle hides in menus)
    private val menuWatch = object : Runnable {
        override fun run() {
            if (inMenu() != menuShown) invalidate()
            postDelayed(this, 300)
        }
    }
    override fun onAttachedToWindow() { super.onAttachedToWindow(); post(menuWatch) }
    override fun onDetachedFromWindow() { removeCallbacks(menuWatch); super.onDetachedFromWindow() }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        unit = min(w, h) / 10f
        stickR = unit * 1.5f
        stickOx = unit * 2.6f; stickOy = h - unit * 2.6f
        rim.strokeWidth = unit * 0.05f
        // the buttons fan out from the bottom right corner: the first (Fire) biggest, in the corner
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
        moreBtn.apply { r = unit * 0.5f; cx = w - unit * 1.0f; cy = unit * 0.8f }
        keyboardBtn.apply { r = unit * 0.5f; cx = w / 2f - unit * 1.4f; cy = unit * 0.8f }
        // the panel: rows of small buttons across the top, under Esc and More
        val cols = minOf(more.size, 8).coerceAtLeast(1)
        val rows = (more.size + cols - 1) / cols
        val r = unit * 0.5f
        val step = r * 2.5f
        val left = w / 2f - (cols - 1) * step / 2f
        val top = unit * 1.9f + r
        more.forEachIndexed { k, b ->
            b.r = r; b.cx = left + (k % cols) * step; b.cy = top + (k / cols) * step
        }
        panel.set(left - r * 1.4f, top - r * 1.4f, left + (cols - 1) * step + r * 1.4f, top + (rows - 1) * step + r * 1.4f)
    }

    override fun onDraw(canvas: Canvas) {
        menuShown = inMenu()
        if (!menuShown) {
            canvas.drawCircle(stickOx, stickOy, stickR, if (stickPointer >= 0) fill else ghost)
            canvas.drawCircle(stickOx + stickX * stickR, stickOy + stickY * stickR, stickR * 0.42f, if (stickPointer >= 0) knob else fill)
        }
        val down = held.values.toSet()
        if (panelOpen) canvas.drawRoundRect(panel, unit * 0.3f, unit * 0.3f, panelPaint)
        for (b in if (panelOpen) all + more else all) {
            btnFill.color = Color.argb(if (b in down || (b === keyboardBtn && typing)) 200 else 110, (b.rgb shr 16) and 255, (b.rgb shr 8) and 255, b.rgb and 255)
            canvas.drawCircle(b.cx, b.cy, b.r, btnFill)
            canvas.drawCircle(b.cx, b.cy, b.r, rim)
            text.textSize = min(b.r * 0.62f, unit * 0.42f)
            val tw = text.measureText(b.label)
            if (tw > b.r * 1.7f) text.textSize *= b.r * 1.7f / tw
            canvas.drawText(b.label, b.cx, b.cy + text.textSize * 0.36f, text)
        }
    }

    private fun hit(x: Float, y: Float): Btn? =
        (if (panelOpen) more + all else all).firstOrNull { hypot(x - it.cx, y - it.cy) <= it.r * 1.15f }

    /** Presses or lets go of a key or mouse button (a button's or a gesture's). */
    private fun press(key: Int, down: Boolean) {
        when (key) {
            0 -> {}
            MOUSE_L -> Kiln.mouseButton(0, down)
            MOUSE_R -> Kiln.mouseButton(1, down)
            MOUSE_M -> Kiln.mouseButton(2, down)
            WHEEL_UP -> if (down) Kiln.mouseWheel(1)
            WHEEL_DOWN -> if (down) Kiln.mouseWheel(-1)
            MORE -> if (down) panelOpen = !panelOpen
            KEYBOARD -> if (down) showKeyboard(!typing)
            else -> Kiln.setKey(key, down)
        }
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

    // the phone's back key closing the keyboard: the button lets go too
    override fun onKeyPreIme(keyCode: Int, event: KeyEvent): Boolean {
        if (typing && keyCode == KeyEvent.KEYCODE_BACK && event.action == KeyEvent.ACTION_UP) { typing = false; invalidate() }
        return super.onKeyPreIme(keyCode, event)
    }

    override fun onCreateInputConnection(info: EditorInfo): InputConnection {
        info.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS or InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
        info.imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_FLAG_NO_EXTRACT_UI
        return object : BaseInputConnection(this, false) {
            // What the keyboard is still composing (a keyboard that builds words, like Samsung's or Gboard's, sends
            // each letter as the composing word grows rather than committing it): the game gets each change as it
            // happens, letters typed and Backspace for any taken back, so the word is right before it's committed.
            private var composing = ""
            private fun toward(target: String) {
                var same = 0
                while (same < composing.length && same < target.length && composing[same] == target[same]) same++
                repeat(composing.length - same) { typeKey(VK_BACK, false) }
                for (ch in target.substring(same)) typeChar(ch)
                composing = target
            }
            override fun commitText(t: CharSequence, newCursorPosition: Int): Boolean {
                android.util.Log.i("PocketKiln", "keyboard: commit of ${t.length} characters (${composing.length} composing)")
                toward(t.toString()); composing = ""; return true
            }
            override fun setComposingText(t: CharSequence, newCursorPosition: Int): Boolean { toward(t.toString()); return true }
            override fun finishComposingText(): Boolean { composing = ""; return true }
            override fun deleteSurroundingText(before: Int, after: Int): Boolean {
                android.util.Log.i("PocketKiln", "keyboard: delete $before")
                repeat(maxOf(1, before)) { typeKey(VK_BACK, false) }; return true
            }
            override fun performEditorAction(action: Int): Boolean { typeKey(VK_RETURN, false); showKeyboard(false); return true }
            override fun sendKeyEvent(ev: KeyEvent): Boolean {
                if (ev.action == KeyEvent.ACTION_DOWN) android.util.Log.i("PocketKiln", "keyboard: key ${ev.keyCode}")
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

    private fun isHere(key: Int) = key == CLICK_HERE || key == RCLICK_HERE

    /** "click_here" / "rclick_here": the pointer goes to the finger, then the left or right button clicks there. */
    private fun clickHere(key: Int, x: Float, y: Float) {
        Kiln.mouseTo(x, y)
        tapKey(if (key == RCLICK_HERE) MOUSE_R else MOUSE_L)
    }

    /** A quick press and release, long enough for the game to see it in a frame. */
    private fun tapKey(key: Int) {
        if (key == 0) return
        press(key, true)
        postDelayed({ press(key, false) }, 70)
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

    private fun centre(): Pair<Float, Float> {
        var sx = 0f; var sy = 0f
        for (f in free.values) { sx += f.x; sy += f.y }
        return sx / free.size to sy / free.size
    }

    private fun spread(): Float {
        val f = free.values.toList()
        return if (f.size < 2) 0f else hypot(f[0].x - f[1].x, f[0].y - f[1].y)
    }

    private fun freeDown(id: Int, x: Float, y: Float, t: Long) {
        free[id] = Finger(x, y, t)
        if (free.size == 1) {
            group = 1; groupStart = t; moved = false; holdOpen = false; groupActed = false
            postDelayed(longPress, LONG_MS)
        } else {
            removeCallbacks(longPress)
            if (free.size > group) {
                group = free.size
                val (cx, cy) = centre()
                g0x = cx; g0y = cy; g0d = spread(); groupActed = false; scrollRem = 0f
            }
        }
    }

    private fun freeMove(ev: MotionEvent) {
        for (i in 0 until ev.pointerCount) free[ev.getPointerId(i)]?.let { it.x = ev.getX(i); it.y = ev.getY(i) }
        if (group == 1 && free.size == 1) {
            val f = free.values.first()
            if (!moved && hypot(f.x - f.x0, f.y - f.y0) > unit * 0.25f) { moved = true; removeCallbacks(longPress) }
            if (moved || holdOpen) moveMouse(f.x - f.lx, f.y - f.ly)
        } else if (group >= 2 && free.size >= 2) {
            val (cx, cy) = centre()
            val dx = cx - g0x; val dy = cy - g0y
            val menu = inMenu()
            if (group == 2 && menu) {
                // menus: two fingers up and down scroll
                scrollRem += (cy - centreLast().second)
                while (abs(scrollRem) > unit * 0.5f) {
                    Kiln.mouseWheel(if (scrollRem > 0) 1 else -1)
                    scrollRem -= if (scrollRem > 0) unit * 0.5f else -unit * 0.5f
                    groupActed = true
                }
            } else if (group == 2) {
                // sideways: lean, held while the fingers stay over
                val want = when {
                    dx < -unit * 0.6f && abs(dx) > abs(dy) -> keyLeanL
                    dx > unit * 0.6f && abs(dx) > abs(dy) -> keyLeanR
                    abs(dx) < unit * 0.3f -> 0
                    else -> leanKey
                }
                if (want != leanKey) {
                    if (leanKey != 0) press(leanKey, false)
                    if (want != 0) press(want, true)
                    leanKey = want
                    groupActed = true
                }
                // pinch: zoom (each pinch toggles it once)
                val d = spread()
                if (!groupActed && g0d > 0 && (d / g0d > 1.35f || d / g0d < 0.74f)) { tapKey(keyPinch); groupActed = true }
                // flick up or down: crouch
                if (!groupActed && abs(dy) > unit * 1.2f && abs(dy) > abs(dx) * 1.5f &&
                    ev.eventTime - groupStart < FLICK_MS) { tapKey(keyFlick); groupActed = true }
            } else if (group == 3 && !groupActed && abs(dx) > unit * 1.2f && abs(dx) > abs(dy)) {
                tapKey(keyThree); groupActed = true
            }
        }
        for (f in free.values) { f.lx = f.x; f.ly = f.y }
    }

    private fun centreLast(): Pair<Float, Float> {
        var sx = 0f; var sy = 0f
        for (f in free.values) { sx += f.lx; sy += f.ly }
        return sx / free.size to sy / free.size
    }

    private fun freeUp(id: Int, t: Long, cancel: Boolean) {
        val f = free.remove(id) ?: return
        if (free.isNotEmpty()) return
        // the last finger of the touch is up
        removeCallbacks(longPress)
        if (leanKey != 0) { press(leanKey, false); leanKey = 0 }
        if (cancel) { holdOpen = false; return }
        val quick = t - groupStart < TAP_MS
        when {
            group == 1 && holdOpen -> {   // give the order under the pointer
                tapKey(MOUSE_L)
                holdOpen = false
            }
            group == 1 && !moved && quick -> {
                if (keyIntroTap != 0 && !runCatching { Kiln.pointerSeen() }.getOrDefault(true)) {
                    tapKey(keyIntroTap)   // the logos and movies before the first menu
                } else if (inMenu()) {   // click where the finger is
                    Kiln.mouseTo(f.x0, f.y0)
                    tapKey(MOUSE_L)
                } else if (isHere(keyTap)) clickHere(keyTap, f.x0, f.y0)
                else if (!groupActed) tapKey(keyTap)
            }
            group == 2 && !groupActed && t - groupStart < TAP_MS * 2 && !inMenu() -> {
                if (t - lastTwoTapAt < DOUBLE_MS) {   // a double tap: the other command instead
                    removeCallbacks(pendingTwoTap)
                    tapKey(keyTwoDouble)
                    lastTwoTapAt = 0
                } else {
                    lastTwoTapAt = t
                    postDelayed(pendingTwoTap, DOUBLE_MS)
                }
            }
        }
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
                    press(b.key, true)
                } else if (stickPointer < 0 && !inMenu() && hypot(x - stickOx, y - stickOy) <= stickR * 1.3f) {
                    stickPointer = id; setStick(x, y)
                } else {
                    freeDown(id, x, y, ev.eventTime)
                }
                invalidate()
            }
            MotionEvent.ACTION_MOVE -> {
                for (i in 0 until ev.pointerCount) {
                    val id = ev.getPointerId(i)
                    val x = ev.getX(i); val y = ev.getY(i)
                    if (id == stickPointer) setStick(x, y)
                    else if (held[id]?.key == MOUSE_L) {   // aim while firing
                        heldLast[id]?.let { (lx, ly) -> moveMouse(x - lx, y - ly) }
                        heldLast[id] = x to y
                    }
                }
                if (free.isNotEmpty()) freeMove(ev)
                invalidate()
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                val cancel = ev.actionMasked == MotionEvent.ACTION_CANCEL
                val ids = if (cancel) (0 until ev.pointerCount).map { ev.getPointerId(it) } else listOf(ev.getPointerId(ev.actionIndex))
                for (id in ids) {
                    held.remove(id)?.let { press(it.key, false) }
                    heldLast.remove(id)
                    if (id == stickPointer) releaseStick()
                    freeUp(id, ev.eventTime, cancel)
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
        private const val MORE = -6
        /** Gestures only: click (left or right) where the finger is, for games played by clicking on things. */
        const val CLICK_HERE = -7
        const val RCLICK_HERE = -8
        /** A button that opens and closes the phone's keyboard, for typing names. */
        private const val KEYBOARD = -9
        private const val VK_BACK = 0x08
        private const val VK_RETURN = 0x0D
        private const val VK_SHIFT = 0x10
        private const val KEY_HOLD_MS = 60L
        private const val KEY_GAP_MS = 40L
        // a US keyboard's punctuation keys
        private val VK_OF = mapOf('`' to 0xC0, '-' to 0xBD, '=' to 0xBB, '[' to 0xDB, ']' to 0xDD, '\\' to 0xDC, ';' to 0xBA,
            '\'' to 0xDE, ',' to 0xBC, '.' to 0xBE, '/' to 0xBF,
            '1' to '1'.code, '2' to '2'.code, '3' to '3'.code, '4' to '4'.code, '5' to '5'.code, '6' to '6'.code,
            '7' to '7'.code, '8' to '8'.code, '9' to '9'.code, '0' to '0'.code)
        private const val DEAD = 0.35f
        private const val TAP_MS = 250L
        private const val LONG_MS = 450L
        private const val DOUBLE_MS = 320L
        private const val FLICK_MS = 400L
        private const val SENSITIVITY = 1.6f
        private val WASD = intArrayOf(0x57, 0x41, 0x53, 0x44)
        // SWAT 4 (its DefUser.ini): what has to be held or reached fast
        private val DEFAULT = listOf("Fire" to "mouse_l", "Crouch" to "C", "Light" to "V", "Map" to "M")
        // everything else, in the More panel: weapons and equipment (number keys; with the command menu open they
        // pick its items), the actions the gestures also do, zoom, walk, fire mode, team, command menu, cameras
        private val DEFAULT_MORE = listOf(
            "1" to "1", "2" to "2", "3" to "3", "4" to "4", "5" to "5", "6" to "6", "7" to "7", "8" to "8",
            "Use" to "F", "Reload" to "R", "Cmd" to "mouse_r", "Space" to "space", "Lean L" to "Q", "Lean R" to "E", "Zoom" to "Z", "Walk" to "shift",
            "Mode" to "X", "Next Wpn" to "0xBF", "Team" to "tab", "Back" to "backspace", "Scroll ▲" to "wheel_up", "Scroll ▼" to "wheel_down", "Red Cam" to "insert", "Blue Cam" to "home",
            "Cam Off" to "end", "9" to "9", "0" to "0",
        )
        private val DEFAULT_GESTURES = mapOf(
            "tap" to "F", "hold" to "mouse_r", "two_tap" to "R", "two_double_tap" to "space", "lean_left" to "Q",
            "lean_right" to "E", "pinch" to "Z", "flick" to "C", "three_swipe" to "tab",
        )

        /** "mouse_l", "mouse_r", "mouse_m", "wheel_up", "wheel_down", a letter or digit, a key name or "0x.." (0: none);
         *  for gestures also "click_here" and "rclick_here"; "keyboard" for the button that opens the phone's keyboard. */
        fun keyCode(k: String): Int = when (val s = k.trim().lowercase()) {
            "" -> 0
            "mouse_l" -> MOUSE_L
            "click_here" -> CLICK_HERE
            "rclick_here" -> RCLICK_HERE
            "keyboard" -> KEYBOARD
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
            "insert" -> 0x2D
            "delete" -> 0x2E
            "home" -> 0x24
            "end" -> 0x23
            "pageup" -> 0x21
            "pagedown" -> 0x22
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
