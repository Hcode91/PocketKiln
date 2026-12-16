package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.content.Context
import android.text.InputType
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager

/**
 * Brings up the phone's keyboard for a PC game and sends what's typed to it, as a Windows keyboard would: each
 * character as WM_CHAR, Backspace and Enter as key taps (Kiln.typeText). An invisible view of its own takes the
 * keyboard's input; the keyboard is asked for plain characters (no word suggestions, so nothing waits to be composed).
 */
@SuppressLint("ViewConstructor")
class TypingView(context: Context) : View(context) {
    init {
        isFocusable = true
        isFocusableInTouchMode = true
    }

    override fun onCheckIsTextEditor() = true

    override fun onCreateInputConnection(out: EditorInfo): InputConnection {
        out.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
        out.imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_FULLSCREEN
        return object : BaseInputConnection(this, false) {
            override fun commitText(text: CharSequence, newCursorPosition: Int): Boolean { type(text); return true }
            override fun setComposingText(text: CharSequence, newCursorPosition: Int): Boolean = true
            override fun finishComposingText(): Boolean = true
            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                repeat(beforeLength.coerceIn(0, 64)) { tap(VK_BACK) }
                return true
            }
            override fun performEditorAction(actionCode: Int): Boolean { tap(VK_RETURN); return true }
            override fun sendKeyEvent(event: KeyEvent): Boolean {
                if (event.action != KeyEvent.ACTION_DOWN) return true
                when (event.keyCode) {
                    KeyEvent.KEYCODE_DEL -> tap(VK_BACK)
                    KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> tap(VK_RETURN)
                    KeyEvent.KEYCODE_TAB -> tap(VK_TAB)
                    else -> event.unicodeChar.takeIf { it != 0 }?.let { type(String(Character.toChars(it))) }
                }
                return true
            }
        }
    }

    private fun type(text: CharSequence) {
        for (ch in text) if (ch == '\n') tap(VK_RETURN) else Kiln.typeText(ch.code)
    }

    private fun tap(vk: Int) = Kiln.typeText(Kiln.TEXT_KEY or vk)

    fun show() {
        requestFocus()
        post { (context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager).showSoftInput(this, InputMethodManager.SHOW_IMPLICIT) }
    }

    fun hide() {
        (context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager).hideSoftInputFromWindow(windowToken, 0)
        clearFocus()
    }

    companion object {
        private const val VK_BACK = 0x08
        private const val VK_TAB = 0x09
        private const val VK_RETURN = 0x0D
    }
}
