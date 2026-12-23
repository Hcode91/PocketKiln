package com.hcode91.pocketkiln

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.view.View

/**
 * The mouse pointer, for games played with a mouse when a controller's stick moves it (a finger needs none: it taps
 * where it wants). An arrow whose tip is the view's top left corner; GameActivity puts it where the pointer is.
 */
class PointerView(context: Context) : View(context) {
    private val d = resources.displayMetrics.density
    private val arrow = Path().apply {
        // (a desktop arrow, 16 by 22 units)
        moveTo(0f, 0f); lineTo(0f, 17f); lineTo(4.2f, 13.2f); lineTo(7.2f, 20.5f); lineTo(10f, 19.3f); lineTo(7f, 12.2f); lineTo(12.5f, 12.2f); close()
    }
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.WHITE; style = Paint.Style.FILL }
    private val edge = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.BLACK; style = Paint.Style.STROKE; strokeWidth = 1.3f; strokeJoin = Paint.Join.ROUND }

    init {
        isClickable = false
        isFocusable = false
        visibility = GONE
    }

    override fun onMeasure(w: Int, h: Int) = setMeasuredDimension((16 * d).toInt(), (24 * d).toInt())

    override fun onDraw(c: Canvas) {
        c.save()
        c.translate(d, d)
        c.scale(d, d)
        c.drawPath(arrow, fill)
        c.drawPath(arrow, edge)
        c.restore()
    }

    /** Shown with its tip at (x, y) of its parent. */
    fun showAt(x: Float, y: Float) {
        translationX = x - d
        translationY = y - d
        if (visibility != VISIBLE) visibility = VISIBLE
    }

    fun hide() { if (visibility != GONE) visibility = GONE }
}
