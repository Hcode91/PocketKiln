package com.hcode91.pocketkiln

import android.app.Activity
import android.app.Dialog
import android.content.Context
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Achievements kept on the phone. The native side appends "<index> <unix time>" to achievements.txt in
 * the game's save folder whenever the game unlocks one; this reads that file and draws the list and the
 * unlock pop-up, styled after the game's own blue-and-orange menus.
 */
object Achievements {
    private val BLUE_TOP = Color.rgb(32, 110, 220)
    private val BLUE_BOTTOM = Color.rgb(10, 40, 130)
    private val ORANGE = Color.rgb(236, 152, 0)
    private val GOLD = Color.rgb(255, 214, 60)

    /** index -> unlock time (unix seconds) */
    fun unlocked(saveDir: File): Map<Int, Long> {
        val f = File(saveDir, "achievements.txt")
        if (!f.exists()) return emptyMap()
        val out = HashMap<Int, Long>()
        f.forEachLine { line ->
            val p = line.trim().split(" ")
            val i = p.getOrNull(0)?.toIntOrNull() ?: return@forEachLine
            if (i !in out) out[i] = p.getOrNull(1)?.toLongOrNull() ?: 0L
        }
        return out
    }

    private fun dp(c: Context, v: Float) = v * c.resources.displayMetrics.density

    private fun panel(c: Context, lit: Boolean) = GradientDrawable(
        GradientDrawable.Orientation.TOP_BOTTOM,
        if (lit) intArrayOf(BLUE_TOP, BLUE_BOTTOM) else intArrayOf(Color.rgb(70, 80, 105), Color.rgb(35, 40, 60)),
    ).apply {
        cornerRadius = dp(c, 14f)
        setStroke(dp(c, 2.5f).toInt(), if (lit) ORANGE else Color.argb(90, 255, 255, 255))
    }

    /** The full list: every achievement, unlocked ones bright with their date, locked ones dimmed. */
    fun showList(activity: Activity, cfg: GameConfig, saveDir: File, onClose: () -> Unit = {}) {
        val got = unlocked(saveDir)
        val c = activity
        val dialog = Dialog(c, android.R.style.Theme_Black_NoTitleBar_Fullscreen)
        val root = LinearLayout(c).apply {
            orientation = LinearLayout.VERTICAL
            background = GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, intArrayOf(Color.rgb(8, 30, 90), Color.rgb(4, 12, 40)))
            val pad = dp(c, 20f).toInt()
            setPadding(pad, pad, pad, pad)
        }
        val header = LinearLayout(c).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        header.addView(TextView(c).apply {
            text = "Achievements"
            setTextColor(Color.WHITE); textSize = 26f; setTypeface(typeface, Typeface.BOLD_ITALIC)
            setShadowLayer(6f, 0f, 3f, Color.BLACK)
        }, LinearLayout.LayoutParams(0, -2, 1f))
        header.addView(TextView(c).apply {
            text = "${got.size} / ${cfg.achievements.size}"
            setTextColor(GOLD); textSize = 22f; setTypeface(typeface, Typeface.BOLD)
        })
        header.addView(TextView(c).apply {
            text = "  ✕"
            setTextColor(Color.WHITE); textSize = 26f
            setPadding(dp(c, 16f).toInt(), 0, dp(c, 4f).toInt(), 0)
            setOnClickListener { dialog.dismiss() }
        })
        root.addView(header)
        root.addView(View(c).apply { setBackgroundColor(ORANGE) }, LinearLayout.LayoutParams(-1, dp(c, 3f).toInt()).apply {
            topMargin = dp(c, 8f).toInt(); bottomMargin = dp(c, 12f).toInt()
        })
        val list = LinearLayout(c).apply { orientation = LinearLayout.VERTICAL }
        val fmt = SimpleDateFormat("d MMM yyyy", Locale.UK)
        cfg.achievements.forEachIndexed { i, a ->
            val t = got[i]
            val lit = t != null
            val row = LinearLayout(c).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background = panel(c, lit)
                val p = dp(c, 12f).toInt()
                setPadding(p, p, p, p)
            }
            row.addView(TextView(c).apply {
                text = if (lit) "★" else "🔒"
                textSize = 26f
                setTextColor(if (lit) GOLD else Color.argb(150, 255, 255, 255))
                gravity = Gravity.CENTER
            }, LinearLayout.LayoutParams(dp(c, 48f).toInt(), -2))
            val texts = LinearLayout(c).apply { orientation = LinearLayout.VERTICAL }
            texts.addView(TextView(c).apply {
                text = a.name
                setTextColor(if (lit) Color.WHITE else Color.argb(170, 255, 255, 255))
                textSize = 17f; setTypeface(typeface, Typeface.BOLD)
            })
            texts.addView(TextView(c).apply {
                text = a.desc
                setTextColor(if (lit) Color.rgb(210, 230, 255) else Color.argb(130, 255, 255, 255))
                textSize = 14f
            })
            if (lit && t!! > 0) texts.addView(TextView(c).apply {
                text = "Unlocked ${fmt.format(Date(t * 1000))}"
                setTextColor(ORANGE); textSize = 12f
            })
            row.addView(texts, LinearLayout.LayoutParams(0, -2, 1f))
            list.addView(row, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(c, 10f).toInt() })
        }
        root.addView(ScrollView(c).apply { addView(list) }, LinearLayout.LayoutParams(-1, 0, 1f))
        dialog.setContentView(root)
        dialog.setOnDismissListener { onClose() }
        dialog.window?.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        dialog.show()
    }

    /**
     * Shows "Achievement unlocked" with the achievement's name sliding down from the top of [host] for a
     * few seconds. Pop-ups that arrive together queue up.
     */
    class Popup(private val host: FrameLayout) {
        private val queue = ArrayDeque<Achievement>()
        private var showing = false

        fun show(a: Achievement) {
            queue.addLast(a)
            if (!showing) next()
        }

        private fun next() {
            val a = queue.removeFirstOrNull() ?: run { showing = false; return }
            showing = true
            val c = host.context
            val box = LinearLayout(c).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background = panel(c, true)
                val p = dp(c, 12f).toInt()
                setPadding(p, p / 2 + 2, p * 2, p / 2 + 2)
                elevation = dp(c, 8f)
            }
            box.addView(TextView(c).apply { text = "★"; textSize = 28f; setTextColor(GOLD); setPadding(0, 0, dp(c, 10f).toInt(), 0) })
            val texts = LinearLayout(c).apply { orientation = LinearLayout.VERTICAL }
            texts.addView(TextView(c).apply {
                text = "Achievement unlocked"
                setTextColor(GOLD); textSize = 12f; setTypeface(typeface, Typeface.BOLD)
            })
            texts.addView(TextView(c).apply {
                text = a.name
                setTextColor(Color.WHITE); textSize = 17f; setTypeface(typeface, Typeface.BOLD)
                setShadowLayer(4f, 0f, 2f, Color.BLACK)
            })
            box.addView(texts)
            host.addView(box, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                gravity = Gravity.TOP or Gravity.CENTER_HORIZONTAL
                topMargin = dp(c, 16f).toInt()
            })
            box.translationY = -dp(c, 120f)
            box.animate().translationY(0f).setDuration(350).withEndAction {
                box.postDelayed({
                    box.animate().translationY(-dp(c, 120f)).setDuration(300).withEndAction {
                        host.removeView(box)
                        next()
                    }.start()
                }, 4000)
            }.start()
        }
    }
}
