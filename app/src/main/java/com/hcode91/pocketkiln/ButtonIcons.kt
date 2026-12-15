package com.hcode91.pocketkiln

import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF

/**
 * Symbols for on-screen buttons, drawn with paths in white so they read on any button colour: what a button does
 * rather than a controller letter. Shared by the touch layouts; a game's config names them ("icon" in "pad_buttons").
 *
 * jump, pistol, grab, target, bolt, pause, ok, back, whip, lamp, sword, hat, menu;
 * ps_cross, ps_circle, ps_square, ps_triangle: the PlayStation face-button shapes, for PS Vita games
 */
object ButtonIcons {
    private val ink = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.argb(235, 255, 255, 255) }
    private val pen = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(235, 255, 255, 255); style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND; strokeJoin = Paint.Join.ROUND
    }
    private val path = Path()
    private val box = RectF()

    /** Symbol [name] in white, centred on [x], [y], about ±0.5 [s] across; [lit] fills in a target's centre. */
    fun draw(c: Canvas, name: String, x: Float, y: Float, s: Float, lit: Boolean = false) {
        pen.strokeWidth = s * 0.11f
        fun line(x0: Float, y0: Float, x1: Float, y1: Float) = c.drawLine(x + x0 * s, y + y0 * s, x + x1 * s, y + y1 * s, pen)
        fun rect(l: Float, t: Float, r: Float, bt: Float, round: Float = 0.06f) {
            box.set(x + l * s, y + t * s, x + r * s, y + bt * s)
            c.drawRoundRect(box, round * s, round * s, ink)
        }
        path.reset()
        when (name) {
            "ps_cross" -> {   // the PlayStation face buttons, as outlines
                pen.strokeWidth = s * 0.1f; line(-0.28f, -0.28f, 0.28f, 0.28f); line(-0.28f, 0.28f, 0.28f, -0.28f)
            }
            "ps_circle" -> { pen.strokeWidth = s * 0.1f; c.drawCircle(x, y, 0.3f * s, pen) }
            "ps_square" -> {
                pen.strokeWidth = s * 0.1f
                box.set(x - 0.28f * s, y - 0.28f * s, x + 0.28f * s, y + 0.28f * s); c.drawRect(box, pen)
            }
            "ps_triangle" -> {
                pen.strokeWidth = s * 0.1f
                path.moveTo(x, y - 0.32f * s); path.lineTo(x + 0.32f * s, y + 0.24f * s); path.lineTo(x - 0.32f * s, y + 0.24f * s); path.close()
                c.drawPath(path, pen)
            }
            "ok" -> {   // OK: a tick
                path.moveTo(x - 0.36f * s, y + 0.02f * s); path.lineTo(x - 0.1f * s, y + 0.28f * s); path.lineTo(x + 0.38f * s, y - 0.26f * s)
                pen.strokeWidth = s * 0.14f; c.drawPath(path, pen)
            }
            "back" -> {   // Back: an arrow turning back
                path.moveTo(x + 0.34f * s, y + 0.3f * s); path.lineTo(x + 0.34f * s, y + 0.02f * s)
                path.quadTo(x + 0.34f * s, y - 0.16f * s, x + 0.14f * s, y - 0.16f * s); path.lineTo(x - 0.3f * s, y - 0.16f * s)
                pen.strokeWidth = s * 0.13f; c.drawPath(path, pen)
                path.reset()
                path.moveTo(x - 0.42f * s, y - 0.16f * s); path.lineTo(x - 0.16f * s, y - 0.38f * s); path.lineTo(x - 0.16f * s, y + 0.06f * s); path.close()
                c.drawPath(path, ink)
            }
            "jump" -> {   // two chevrons rising from the ground
                pen.strokeWidth = s * 0.13f
                for (dy in floatArrayOf(-0.3f, -0.04f)) {
                    path.reset()
                    path.moveTo(x - 0.28f * s, y + (dy + 0.2f) * s); path.lineTo(x, y + (dy - 0.08f) * s); path.lineTo(x + 0.28f * s, y + (dy + 0.2f) * s)
                    c.drawPath(path, pen)
                }
                pen.strokeWidth = s * 0.11f
                line(-0.34f, 0.38f, 0.34f, 0.38f)
            }
            "pistol" -> {   // a pistol, pointing right
                rect(-0.44f, -0.22f, 0.44f, -0.04f, 0.04f)                          // barrel and slide
                path.moveTo(x - 0.4f * s, y - 0.06f * s); path.lineTo(x - 0.12f * s, y - 0.06f * s)   // grip, raked back
                path.lineTo(x - 0.2f * s, y + 0.42f * s); path.lineTo(x - 0.46f * s, y + 0.42f * s); path.close()
                c.drawPath(path, ink)
                pen.strokeWidth = s * 0.07f
                path.reset()   // trigger guard
                path.moveTo(x - 0.12f * s, y - 0.04f * s); path.quadTo(x - 0.1f * s, y + 0.2f * s, x + 0.08f * s, y - 0.04f * s)
                c.drawPath(path, pen)
            }
            "grab" -> {   // a grabbing hand: palm, and fingers hooked like claws
                rect(-0.3f, 0f, 0.18f, 0.4f, 0.12f)
                pen.strokeWidth = s * 0.09f
                for ((fx, top) in listOf(-0.25f to -0.3f, -0.1f to -0.4f, 0.04f to -0.38f, 0.16f to -0.26f)) {
                    path.reset()
                    path.moveTo(x + fx * s, y + 0.04f * s); path.lineTo(x + fx * s, y + (top + 0.12f) * s)
                    path.quadTo(x + fx * s, y + top * s, x + (fx + 0.1f) * s, y + (top + 0.04f) * s)   // claw tip
                    c.drawPath(path, pen)
                }
                path.reset()   // thumb
                path.moveTo(x + 0.16f * s, y + 0.24f * s); path.quadTo(x + 0.42f * s, y + 0.16f * s, x + 0.42f * s, y - 0.04f * s)
                c.drawPath(path, pen)
            }
            "target" -> {   // a target: ring, sight marks, and a centre dot that fills in while locked on
                pen.strokeWidth = s * 0.08f
                c.drawCircle(x, y, 0.3f * s, pen)
                line(0f, -0.46f, 0f, -0.18f); line(0f, 0.18f, 0f, 0.46f); line(-0.46f, 0f, -0.18f, 0f); line(0.18f, 0f, 0.46f, 0f)
                if (lit) c.drawCircle(x, y, 0.1f * s, ink) else { pen.strokeWidth = s * 0.05f; c.drawCircle(x, y, 0.07f * s, pen) }
            }
            "bolt" -> {   // a lightning bolt: revving the sword's power
                path.moveTo(x + 0.08f * s, y - 0.46f * s); path.lineTo(x - 0.26f * s, y + 0.06f * s); path.lineTo(x - 0.02f * s, y + 0.06f * s)
                path.lineTo(x - 0.1f * s, y + 0.46f * s); path.lineTo(x + 0.26f * s, y - 0.08f * s); path.lineTo(x + 0.02f * s, y - 0.08f * s)
                path.close()
                c.drawPath(path, ink)
            }
            "pause" -> {   // two bars
                rect(-0.3f, -0.34f, -0.08f, 0.34f); rect(0.08f, -0.34f, 0.3f, 0.34f)
            }
            "whip" -> {   // a lock of hair swung in a curl
                pen.strokeWidth = s * 0.13f
                path.moveTo(x - 0.38f * s, y + 0.34f * s)
                path.cubicTo(x - 0.1f * s, y + 0.3f * s, x + 0.42f * s, y + 0.1f * s, x + 0.3f * s, y - 0.22f * s)
                path.cubicTo(x + 0.2f * s, y - 0.46f * s, x - 0.12f * s, y - 0.34f * s, x - 0.02f * s, y - 0.12f * s)
                c.drawPath(path, pen)
                c.drawCircle(x - 0.38f * s, y + 0.34f * s, 0.09f * s, ink)
            }
            "lamp" -> {   // a genie lamp: body, spout, handle and lid
                path.moveTo(x - 0.3f * s, y + 0.02f * s)
                path.quadTo(x - 0.28f * s, y + 0.28f * s, x, y + 0.28f * s)
                path.quadTo(x + 0.22f * s, y + 0.28f * s, x + 0.26f * s, y + 0.1f * s)
                path.lineTo(x + 0.46f * s, y - 0.08f * s); path.lineTo(x + 0.3f * s, y + 0.02f * s); path.close()
                c.drawPath(path, ink)
                rect(-0.16f, 0.28f, 0.16f, 0.38f, 0.04f)
                path.reset(); path.moveTo(x - 0.12f * s, y + 0.02f * s); path.quadTo(x, y - 0.16f * s, x + 0.12f * s, y + 0.02f * s); path.close()
                c.drawPath(path, ink)
                c.drawCircle(x, y - 0.14f * s, 0.06f * s, ink)
                pen.strokeWidth = s * 0.08f
                path.reset(); path.moveTo(x - 0.3f * s, y + 0.06f * s); path.quadTo(x - 0.5f * s, y + 0.08f * s, x - 0.32f * s, y + 0.22f * s)
                c.drawPath(path, pen)
            }
            "sword" -> {   // a curved scimitar pointing down-right, with its hilt
                path.moveTo(x - 0.22f * s, y - 0.3f * s)
                path.quadTo(x + 0.32f * s, y - 0.1f * s, x + 0.36f * s, y + 0.42f * s)
                path.quadTo(x + 0.14f * s, y + 0.06f * s, x - 0.3f * s, y - 0.18f * s); path.close()
                c.drawPath(path, ink)
                pen.strokeWidth = s * 0.1f
                line(-0.42f, -0.12f, -0.16f, -0.4f)   // guard
                pen.strokeWidth = s * 0.12f
                line(-0.3f, -0.28f, -0.42f, -0.42f)   // grip
            }
            "hat" -> {   // a pirate's tricorn hat
                path.moveTo(x - 0.46f * s, y + 0.06f * s)
                path.quadTo(x - 0.3f * s, y - 0.36f * s, x, y - 0.3f * s)
                path.quadTo(x + 0.3f * s, y - 0.36f * s, x + 0.46f * s, y + 0.06f * s)
                path.quadTo(x, y + 0.26f * s, x - 0.46f * s, y + 0.06f * s); path.close()
                c.drawPath(path, ink)
                pen.strokeWidth = s * 0.07f
                line(-0.4f, 0.12f, 0.4f, 0.12f)
            }
            "swap" -> {   // two arrows passing each other: swap the party leader
                pen.strokeWidth = s * 0.11f
                c.drawLine(x - 0.3f * s, y - 0.14f * s, x + 0.18f * s, y - 0.14f * s, pen)
                c.drawLine(x + 0.3f * s, y + 0.14f * s, x - 0.18f * s, y + 0.14f * s, pen)
                path.reset()
                path.moveTo(x + 0.4f * s, y - 0.14f * s); path.lineTo(x + 0.14f * s, y - 0.34f * s); path.lineTo(x + 0.14f * s, y + 0.06f * s); path.close()
                path.moveTo(x - 0.4f * s, y + 0.14f * s); path.lineTo(x - 0.14f * s, y - 0.06f * s); path.lineTo(x - 0.14f * s, y + 0.34f * s); path.close()
                c.drawPath(path, ink)
            }
            "menu" -> {   // a grid of four squares: the item and map screens
                rect(-0.3f, -0.3f, -0.04f, -0.04f); rect(0.04f, -0.3f, 0.3f, -0.04f)
                rect(-0.3f, 0.04f, -0.04f, 0.3f); rect(0.04f, 0.04f, 0.3f, 0.3f)
            }
        }
    }

}
