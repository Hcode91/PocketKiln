package com.hcode91.pocketkiln

import android.animation.ValueAnimator
import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.BlurMaskFilter
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.SweepGradient
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.Gravity
import android.view.View
import android.view.animation.LinearInterpolator
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

/** PocketKiln's look: deep navy panels with a cyan accent. */
object Ui {
    val BG_TOP = Color.rgb(9, 14, 30)
    val BG_BOTTOM = Color.rgb(5, 8, 18)
    val PANEL = Color.rgb(17, 25, 48)
    val PANEL_HI = Color.rgb(24, 35, 66)
    val STROKE = Color.rgb(36, 50, 90)
    val ACCENT = Color.rgb(30, 200, 255)
    val ACCENT_DIM = Color.rgb(0, 150, 220)
    val TEXT = Color.WHITE
    val TEXT_DIM = Color.rgb(150, 163, 196)
    val GOOD = Color.rgb(46, 204, 113)
    val WARN = Color.rgb(255, 184, 48)

    fun dp(c: Context, v: Float) = (v * c.resources.displayMetrics.density)
    fun dpi(c: Context, v: Float) = dp(c, v).toInt()

    fun background() = GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, intArrayOf(BG_TOP, BG_BOTTOM))

    fun panel(c: Context, radius: Float = 16f, fill: Int = PANEL, stroke: Int = STROKE) = GradientDrawable().apply {
        setColor(fill)
        cornerRadius = dp(c, radius)
        setStroke(dpi(c, 1f), stroke)
    }

    private fun ripple(c: Context, base: GradientDrawable) =
        RippleDrawable(ColorStateList.valueOf(Color.argb(60, 255, 255, 255)), base, null)

    /** A full-width button: [primary] is filled cyan, otherwise an outlined dark one. */
    fun button(c: Context, label: String, icon: Int, primary: Boolean, onClick: () -> Unit) = LinearLayout(c).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER
        val h = dpi(c, 16f)
        setPadding(h, dpi(c, 14f), h, dpi(c, 14f))
        background = ripple(c, if (primary) GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT, intArrayOf(ACCENT, ACCENT_DIM)).apply {
            cornerRadius = dp(c, 12f)
        } else panel(c, 12f, PANEL_HI))
        if (icon != 0) addView(icon(c, icon, if (primary) Color.rgb(4, 20, 40) else TEXT, 20f), LinearLayout.LayoutParams(dpi(c, 20f), dpi(c, 20f)).apply {
            rightMargin = dpi(c, 10f)
        })
        addView(text(c, label, 15f, if (primary) Color.rgb(4, 20, 40) else TEXT, bold = true))
        isClickable = true
        setOnClickListener { onClick() }
    }

    fun icon(c: Context, res: Int, tint: Int, sizeDp: Float = 24f) = ImageView(c).apply {
        setImageResource(res)
        imageTintList = ColorStateList.valueOf(tint)
        layoutParams = LinearLayout.LayoutParams(dpi(c, sizeDp), dpi(c, sizeDp))
    }

    /** A round tappable icon. */
    fun iconButton(c: Context, res: Int, tint: Int = TEXT, onClick: () -> Unit) = ImageView(c).apply {
        setImageResource(res)
        imageTintList = ColorStateList.valueOf(tint)
        val p = dpi(c, 10f)
        setPadding(p, p, p, p)
        background = RippleDrawable(ColorStateList.valueOf(Color.argb(60, 255, 255, 255)), null,
            GradientDrawable().apply { shape = GradientDrawable.OVAL; setColor(Color.WHITE) })
        isClickable = true
        setOnClickListener { onClick() }
        layoutParams = LinearLayout.LayoutParams(dpi(c, 44f), dpi(c, 44f))
    }

    fun text(c: Context, s: String, sizeSp: Float, color: Int = TEXT, bold: Boolean = false) = TextView(c).apply {
        text = s
        textSize = sizeSp
        setTextColor(color)
        if (bold) typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
    }

    /** "Platform    Windows PC" rows on the build screen. */
    fun infoRow(c: Context, label: String, value: String) = LinearLayout(c).apply {
        orientation = LinearLayout.HORIZONTAL
        setPadding(dpi(c, 16f), dpi(c, 12f), dpi(c, 16f), dpi(c, 12f))
        addView(text(c, label, 14f, TEXT_DIM), LinearLayout.LayoutParams(0, -2, 1f))
        addView(text(c, value, 14f, TEXT))
    }

    fun divider(c: Context) = View(c).apply {
        setBackgroundColor(STROKE)
        layoutParams = LinearLayout.LayoutParams(-1, dpi(c, 1f))
    }
}

/**
 * The build screen's progress ring: a dark track, a glowing cyan arc for [progress] (0..1) and a
 * slowly turning cube in the middle.
 */
class RingView(c: Context) : View(c) {
    var progress = 0f
        set(v) { field = v.coerceIn(0f, 1f); invalidate() }
    private var spin = 0f
    private val track = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; color = Ui.PANEL_HI }
    private val arc = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND }
    private val glow = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeCap = Paint.Cap.ROUND }
    private val face = Paint(Paint.ANTI_ALIAS_FLAG)
    private val edge = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE; color = Ui.ACCENT; strokeJoin = Paint.Join.ROUND
    }
    private val anim = ValueAnimator.ofFloat(0f, 360f).apply {
        duration = 9000
        repeatCount = ValueAnimator.INFINITE
        interpolator = LinearInterpolator()
        addUpdateListener { spin = it.animatedValue as Float; invalidate() }
    }

    init { setLayerType(LAYER_TYPE_SOFTWARE, null) }  // for the glow's blur

    override fun onAttachedToWindow() { super.onAttachedToWindow(); anim.start() }
    override fun onDetachedFromWindow() { anim.cancel(); super.onDetachedFromWindow() }

    override fun onDraw(canvas: Canvas) {
        val s = minOf(width, height).toFloat()
        val cx = width / 2f
        val cy = height / 2f
        val w = s * 0.055f
        val r = s / 2f - w * 1.6f
        val box = RectF(cx - r, cy - r, cx + r, cy + r)
        track.strokeWidth = w
        canvas.drawCircle(cx, cy, r, track)
        if (progress > 0f) {
            val sweep = SweepGradient(cx, cy, intArrayOf(Ui.ACCENT_DIM, Ui.ACCENT, Color.rgb(140, 235, 255)), floatArrayOf(0f, 0.6f, 1f))
            canvas.save()
            canvas.rotate(-90f, cx, cy)
            glow.strokeWidth = w * 1.8f
            glow.shader = sweep
            glow.alpha = 110
            glow.maskFilter = BlurMaskFilter(w * 1.2f, BlurMaskFilter.Blur.NORMAL)
            canvas.drawArc(box, 0f, 360f * progress, false, glow)
            arc.strokeWidth = w
            arc.shader = sweep
            canvas.drawArc(box, 0f, 360f * progress, false, arc)
            canvas.restore()
        }
        drawCube(canvas, cx, cy, r * 0.42f)
    }

    // An isometric cube turning about its vertical axis: three visible faces, lit from above.
    private fun drawCube(canvas: Canvas, cx: Float, cy: Float, size: Float) {
        val a = Math.toRadians(spin.toDouble())
        val top = -size * 0.55f
        val bottom = size * 0.75f
        val tilt = 0.5f
        fun pt(angle: Double, y: Float) = floatArrayOf(cx + (Math.cos(angle) * size).toFloat(), cy + y + (Math.sin(angle) * size * tilt).toFloat())
        val corners = (0 until 4).map { a + it * Math.PI / 2 + Math.PI / 4 }
        val upper = corners.map { pt(it, top) }
        val lower = corners.map { pt(it, bottom) }
        edge.strokeWidth = size * 0.06f
        // side faces facing the viewer (their middle is towards the bottom of the screen)
        for (i in 0 until 4) {
            val j = (i + 1) % 4
            val mid = (corners[i] + corners[j]) / 2
            if (Math.sin(mid) <= 0) continue
            val p = Path().apply {
                moveTo(upper[i][0], upper[i][1]); lineTo(upper[j][0], upper[j][1])
                lineTo(lower[j][0], lower[j][1]); lineTo(lower[i][0], lower[i][1]); close()
            }
            val light = (0.35 + 0.45 * Math.abs(Math.cos(mid))).toFloat()
            face.color = Color.argb((120 * light + 40).toInt(), 0, (140 + 80 * light).toInt(), 255)
            canvas.drawPath(p, face)
            canvas.drawPath(p, edge)
        }
        val lid = Path().apply {
            moveTo(upper[0][0], upper[0][1]); for (k in 1 until 4) lineTo(upper[k][0], upper[k][1]); close()
        }
        face.color = Color.argb(190, 120, 225, 255)
        canvas.drawPath(lid, face)
        canvas.drawPath(lid, edge)
    }
}

/**
 * Game covers: the game's portrait library picture from Steam's public store images, downloaded once
 * and kept in app storage (none are bundled with the app).
 */
object Covers {
    private val busy = HashSet<String>()

    fun file(c: Context, id: String) = File(c.filesDir, "covers/$id.jpg")

    /** A cover made from the game's own icon (from its .exe): used when there's no box art. */
    fun iconFile(c: Context, id: String) = File(c.filesDir, "covers/$id-icon.png")

    fun get(c: Context, id: String): Bitmap? =
        (file(c, id).takeIf { it.exists() } ?: iconFile(c, id).takeIf { it.exists() })?.let { BitmapFactory.decodeFile(it.path) }

    /** Makes the icon cover from a PC game's .exe if it doesn't exist yet; [done] runs on the main thread if it made one. */
    fun fromExe(c: Context, cfg: GameConfig, exe: File, done: () -> Unit) {
        if (cfg.isIphone || !exe.exists() || iconFile(c, cfg.id).exists()) return
        if (cfg.isVita) {   // a Vita game has its own icon (sce_sys/icon0.png, 128x128) beside its eboot
            val png = File(exe.parentFile, "sce_sys/icon0.png")
            if (png.exists() && runCatching { png.copyTo(iconFile(c, cfg.id), overwrite = true) }.isSuccess)
                android.os.Handler(android.os.Looper.getMainLooper()).post(done)
            return
        }
        synchronized(busy) { if (!busy.add(cfg.id + "#icon")) return }
        val app = c.applicationContext
        Thread {
            val made = runCatching {
                val icon = ExeIcon.largest(exe) ?: return@runCatching false
                val f = iconFile(app, cfg.id)
                f.parentFile?.mkdirs()
                val tmp = File(f.path + ".tmp")
                tmp.outputStream().use { ExeIcon.cover(icon).compress(Bitmap.CompressFormat.PNG, 100, it) }
                tmp.renameTo(f)
            }.onFailure { Log.i("PocketKiln", "icon for ${cfg.id}: $it") }.getOrDefault(false)
            synchronized(busy) { busy.remove(cfg.id + "#icon") }
            if (made) Handler(Looper.getMainLooper()).post(done)
        }.start()
    }

    /** Downloads the cover if it's missing; [done] runs on the main thread once it's there. */
    fun fetch(c: Context, cfg: GameConfig, done: () -> Unit) {
        if (cfg.steamApp == 0 || file(c, cfg.id).exists()) return
        synchronized(busy) { if (!busy.add(cfg.id)) return }
        val app = c.applicationContext
        Thread {
            val urls = listOf(
                "https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/${cfg.steamApp}/library_600x900.jpg",
                "https://cdn.cloudflare.steamstatic.com/steam/apps/${cfg.steamApp}/library_600x900.jpg",
            )
            var ok = false
            for (u in urls) {
                ok = runCatching {
                    val conn = URL(u).openConnection() as HttpURLConnection
                    conn.connectTimeout = 10000
                    conn.readTimeout = 15000
                    try {
                        if (conn.responseCode != 200) error("HTTP ${conn.responseCode}")
                        val bytes = conn.inputStream.use { it.readBytes() }
                        val f = file(app, cfg.id)
                        f.parentFile?.mkdirs()
                        val tmp = File(f.path + ".tmp")
                        tmp.writeBytes(bytes)
                        BitmapFactory.decodeFile(tmp.path) != null && tmp.renameTo(f)
                    } finally {
                        conn.disconnect()
                    }
                }.onFailure { Log.i("PocketKiln", "cover for ${cfg.id}: $u: $it") }.getOrDefault(false)
                if (ok) break
            }
            synchronized(busy) { busy.remove(cfg.id) }
            if (ok) Handler(Looper.getMainLooper()).post(done)
        }.start()
    }
}
