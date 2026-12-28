package com.hcode91.pocketkiln

import android.app.Activity
import android.app.Dialog
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Color
import android.graphics.ColorMatrix
import android.graphics.ColorMatrixColorFilter
import android.graphics.Typeface
import android.os.Handler
import android.os.Looper
import android.text.Html
import android.util.Log
import android.widget.ImageView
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
import java.net.HttpURLConnection
import java.net.URL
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

    // ---- pictures: downloaded once from Steam's public achievements page, then kept on the phone ----

    fun iconDir(c: Context, cfg: GameConfig) = File(c.filesDir, "achievement_icons/${cfg.id}")
    private fun iconFile(c: Context, cfg: GameConfig, i: Int) = File(iconDir(c, cfg), "$i.jpg")

    fun icon(c: Context, cfg: GameConfig, i: Int): Bitmap? =
        iconFile(c, cfg, i).takeIf { it.exists() }?.let { BitmapFactory.decodeFile(it.path) }

    private fun haveAllIcons(c: Context, cfg: GameConfig) = cfg.achievements.indices.all { iconFile(c, cfg, it).exists() }

    @Volatile private var fetching = false

    /** Downloads any missing pictures in the background; [done] runs on the main thread if anything new arrived. */
    fun fetchIcons(c: Context, cfg: GameConfig, done: () -> Unit) {
        if (cfg.steamApp == 0 || haveAllIcons(c, cfg) || fetching) return
        fetching = true
        val app = c.applicationContext
        Thread {
            var got = false
            runCatching {
                val page = get("https://steamcommunity.com/stats/${cfg.steamApp}/achievements/?l=english").toString(Charsets.UTF_8)
                // Every picture on the page is .../apps/<app>/<hash>.jpg; each achievement's name follows its picture.
                // Match names in the text between one picture and the next, so the exact markup doesn't matter.
                val urls = Regex("""https://[^"'\s<>]+/apps/${cfg.steamApp}/[0-9a-fA-F]{20,}\.(?:jpg|png)""").findAll(page).toList()
                fun key(t: String) = t.lowercase().filter { it.isLetterOrDigit() }
                val segs = urls.mapIndexed { k, m ->
                    val end = if (k + 1 < urls.size) urls[k + 1].range.first else minOf(page.length, m.range.last + 4000)
                    m.value to key(Html.fromHtml(page.substring(m.range.last + 1, end), Html.FROM_HTML_MODE_LEGACY).toString())
                }
                Log.i("PocketKiln", "achievement pictures: page ${page.length} bytes, ${urls.size} pictures found")
                iconDir(app, cfg).mkdirs()
                cfg.achievements.forEachIndexed { i, a ->
                    val f = iconFile(app, cfg, i)
                    if (f.exists()) return@forEachIndexed
                    val k = key(a.name)
                    // a segment that starts with the name is the best match; any that contains it will do
                    val url = segs.firstOrNull { it.second.startsWith(k) }?.first ?: segs.firstOrNull { it.second.contains(k) }?.first
                    if (url == null) { Log.i("PocketKiln", "achievement pictures: no match for ${a.name}"); return@forEachIndexed }
                    runCatching {
                        val bytes = get(url)
                        val tmp = File(f.path + ".tmp")
                        tmp.writeBytes(bytes)
                        if (BitmapFactory.decodeFile(tmp.path) != null && tmp.renameTo(f)) got = true else tmp.delete()
                    }.onFailure { Log.i("PocketKiln", "achievement pictures: ${a.name}: $it") }
                }
            }.onFailure { Log.i("PocketKiln", "achievement pictures: couldn't read Steam's page: $it") }
            fetching = false
            if (got) Handler(Looper.getMainLooper()).post(done)
        }.start()
    }

    private fun get(url: String): ByteArray {
        val conn = URL(url).openConnection() as HttpURLConnection
        conn.connectTimeout = 10000
        conn.readTimeout = 15000
        conn.setRequestProperty("User-Agent", "Mozilla/5.0 (Linux; Android) PocketKiln")
        conn.setRequestProperty("Cookie", "birthtime=0; lastagecheckage=1-0-1990; mature_content=1")
        try {
            if (conn.responseCode != 200) error("HTTP ${conn.responseCode}")
            return conn.inputStream.use { it.readBytes() }
        } finally {
            conn.disconnect()
        }
    }

    /** The picture for achievement [i] into [v]: full colour if unlocked, greyed out if not. False if there's none. */
    private fun setIcon(v: ImageView, cfg: GameConfig, i: Int, lit: Boolean): Boolean {
        val b = icon(v.context, cfg, i) ?: return false
        v.setImageBitmap(b)
        if (lit) { v.colorFilter = null; v.imageAlpha = 255 } else {
            v.colorFilter = ColorMatrixColorFilter(ColorMatrix().apply { setSaturation(0f) })
            v.imageAlpha = 110
        }
        return true
    }

    private fun iconView(c: Context, cfg: GameConfig, i: Int, lit: Boolean, sizeDp: Float, fallback: TextView): FrameLayout {
        val box = FrameLayout(c)
        val img = ImageView(c).apply { scaleType = ImageView.ScaleType.CENTER_CROP; tag = "icon$i" }
        box.addView(fallback, FrameLayout.LayoutParams(-1, -1))
        box.addView(img, FrameLayout.LayoutParams(-1, -1))
        if (setIcon(img, cfg, i, lit)) fallback.visibility = View.GONE
        box.layoutParams = LinearLayout.LayoutParams(dp(c, sizeDp).toInt(), dp(c, sizeDp).toInt())
        return box
    }

    private fun panel(c: Context, lit: Boolean) = GradientDrawable(
        GradientDrawable.Orientation.TOP_BOTTOM,
        if (lit) intArrayOf(BLUE_TOP, BLUE_BOTTOM) else intArrayOf(Color.rgb(70, 80, 105), Color.rgb(35, 40, 60)),
    ).apply {
        cornerRadius = dp(c, 14f)
        setStroke(dp(c, 2.5f).toInt(), if (lit) ORANGE else Color.argb(90, 255, 255, 255))
    }

    private fun gradeColour(g: String) = when (g) {
        "Platinum" -> Color.rgb(190, 225, 255); "Gold" -> GOLD; "Silver" -> Color.rgb(215, 220, 230); else -> Color.rgb(225, 150, 95)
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
            text = if (cfg.isPs3) "Trophies" else "Achievements"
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
        val icons = ArrayList<Triple<FrameLayout, Int, Boolean>>()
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
            val fallback = TextView(c).apply {
                text = if (lit) "★" else "🔒"
                textSize = 26f
                setTextColor(if (lit) GOLD else Color.argb(150, 255, 255, 255))
                gravity = Gravity.CENTER
            }
            val ic = iconView(c, cfg, i, lit, 56f, fallback)
            icons += Triple(ic, i, lit)
            row.addView(ic)
            row.addView(View(c), LinearLayout.LayoutParams(dp(c, 12f).toInt(), 1))
            val texts = LinearLayout(c).apply { orientation = LinearLayout.VERTICAL }
            texts.addView(TextView(c).apply {
                text = if (a.hidden && !lit) "Hidden trophy" else a.name
                setTextColor(if (lit) Color.WHITE else Color.argb(170, 255, 255, 255))
                textSize = 17f; setTypeface(typeface, Typeface.BOLD)
            })
            texts.addView(TextView(c).apply {
                text = if (a.hidden && !lit) "Unlock it to see what it is." else a.desc
                setTextColor(if (lit) Color.rgb(210, 230, 255) else Color.argb(130, 255, 255, 255))
                textSize = 14f
            })
            if (lit && t!! > 0) texts.addView(TextView(c).apply {
                text = "Unlocked ${fmt.format(Date(t * 1000))}"
                setTextColor(ORANGE); textSize = 12f
            })
            row.addView(texts, LinearLayout.LayoutParams(0, -2, 1f))
            if (a.grade.isNotEmpty()) row.addView(TextView(c).apply {
                text = a.grade
                textSize = 13f; setTypeface(typeface, Typeface.BOLD)
                setTextColor(gradeColour(a.grade)); alpha = if (lit) 1f else 0.6f
                setPadding(dp(c, 12f).toInt(), 0, dp(c, 4f).toInt(), 0)
            })
            list.addView(row, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(c, 10f).toInt() })
        }
        root.addView(ScrollView(c).apply { addView(list) }, LinearLayout.LayoutParams(-1, 0, 1f))
        dialog.setContentView(root)
        dialog.setOnDismissListener { onClose() }
        // pictures that arrive while the list is open drop straight in
        fetchIcons(c, cfg) {
            for ((box, i, lit) in icons) {
                val img = box.getChildAt(1) as ImageView
                if (setIcon(img, cfg, i, lit)) box.getChildAt(0).visibility = View.GONE
            }
        }
        dialog.window?.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        dialog.show()
    }

    /**
     * Shows "Achievement unlocked" with the achievement's name sliding down from the top of [host] for a
     * few seconds. Pop-ups that arrive together queue up.
     */
    class Popup(private val host: FrameLayout, private val cfg: GameConfig) {
        private val queue = ArrayDeque<Int>()
        private var showing = false

        fun show(i: Int) {
            if (i !in cfg.achievements.indices) return
            queue.addLast(i)
            if (!showing) next()
        }

        private fun next() {
            val i = queue.removeFirstOrNull() ?: run { showing = false; return }
            val a = cfg.achievements[i]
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
            box.addView(iconView(c, cfg, i, true, 52f, TextView(c).apply { text = "★"; textSize = 28f; setTextColor(GOLD); gravity = Gravity.CENTER }))
            box.addView(View(c), LinearLayout.LayoutParams(dp(c, 12f).toInt(), 1))
            val texts = LinearLayout(c).apply { orientation = LinearLayout.VERTICAL }
            texts.addView(TextView(c).apply {
                text = if (cfg.isPs3) "${a.grade} trophy unlocked".trim() else "Achievement unlocked"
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
