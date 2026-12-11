package com.hcode91.pocketkiln

import android.annotation.SuppressLint
import android.content.Context
import android.os.SystemClock
import android.view.MotionEvent
import android.view.View

/**
 * The "mouse" touch layout (Unity games): nothing is drawn, and a finger is the mouse. Touching puts the cursor where
 * the finger is and holds the left button; dragging moves it; lifting lets go. A tap is held long enough for the game
 * to see the click (it reads the mouse once a frame).
 */
class MouseControls(context: Context) : View(context) {
    private var pointer = -1
    private var downAt = 0L
    private val release = Runnable { Kiln.mouseButton(0, false) }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                removeCallbacks(release)
                pointer = e.getPointerId(0)
                downAt = SystemClock.uptimeMillis()
                Kiln.mouseTo(e.x, e.y)
                Kiln.mouseButton(0, true)
            }
            MotionEvent.ACTION_MOVE -> {
                val i = e.findPointerIndex(pointer)
                if (i >= 0) Kiln.mouseTo(e.getX(i), e.getY(i))
            }
            MotionEvent.ACTION_POINTER_UP -> if (e.getPointerId(e.actionIndex) == pointer) up(e.getX(e.actionIndex), e.getY(e.actionIndex))
            MotionEvent.ACTION_UP -> if (pointer >= 0) up(e.x, e.y)
            MotionEvent.ACTION_CANCEL -> if (pointer >= 0) { pointer = -1; Kiln.mouseButton(0, false) }
        }
        return true
    }

    private fun up(x: Float, y: Float) {
        pointer = -1
        Kiln.mouseTo(x, y)
        val held = SystemClock.uptimeMillis() - downAt
        if (held >= MIN_HOLD_MS) Kiln.mouseButton(0, false) else postDelayed(release, MIN_HOLD_MS - held)
    }

    companion object {
        /** About three frames: a quick tap's press and release would otherwise fall between two of the game's reads. */
        private const val MIN_HOLD_MS = 60L
    }
}
