package com.hcode91.pocketkiln

import android.app.Activity
import android.app.AlertDialog
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.view.Gravity
import android.widget.TextView
import java.io.File
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.widget.FrameLayout

/** Runs a recompiled game full screen with touch controls and gamepad support. */
class GameActivity : Activity() {

    private var touchButtons = 0
    private var touchLx = 0
    private var touchLy = 0
    private var touchRy = 0
    private var touchRx = 0
    private var touchLt = 0
    private var touchRt = 0
    private var padButtons = 0
    private var padLx = 0
    private var padLy = 0
    private var padRx = 0
    private var padRy = 0
    private var padLt = 0
    private var padRt = 0
    private lateinit var controls: View
    private var cfg: GameConfig? = null
    private var saveDir: File? = null
    private var popup: Achievements.Popup? = null
    private var trophy: TextView? = null
    private var listOpen = false

    // the player's control profile (ControlProfile.kt): own buttons, gestures, and remapped controller and keyboard input
    private lateinit var root: FrameLayout
    private var profile = ControlProfile(ControlProfile.DEFAULT_NAME)
    private val runner = ActionRunner({ root.width to root.height }) { push() }
    private lateinit var layer: ProfileLayer
    private lateinit var gestures: GestureWatcher
    private var menu: ControlsMenu? = null
    private var editBar: View? = null
    private var picking: View? = null
    private val heldMapped = HashSet<String>()   // remapped inputs held now ("key:<code>", "axis:...")
    private val keyboardDown = HashSet<Int>()     // keyboard keys passed to the game as they are
    private var pendingImport: ((String) -> Unit)? = null
    private var pendingExport: String? = null

    // Unlock pop-ups, and the Achievements button that shows while the game's pause menu is open
    private val tick = object : Runnable {
        override fun run() {
            val c = cfg
            if (c != null && c.achievements.isNotEmpty()) {
                while (true) {
                    val i = Kiln.pollAchievement()
                    if (i < 0) break
                    popup?.show(i)
                }
                trophy?.visibility = if (Kiln.isPaused() && !listOpen) View.VISIBLE else View.GONE
            }
            trophy?.postDelayed(this, 250)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        root = FrameLayout(this)
        val surface = SurfaceView(this)
        val limit60 = intent.getBooleanExtra("limit60", false)
        Kiln.setFrameLimit(if (limit60) 60 else 0)
        Kiln.setPerfFlags(intent.getIntExtra("perfFlags", 0))
        // with "Limit to 60 fps" the screen is asked to run at 60 Hz too, so the frames are evenly spaced
        fun rate(h: SurfaceHolder) {
            if (limit60 && android.os.Build.VERSION.SDK_INT >= 30)
                runCatching { h.surface.setFrameRate(60f, android.view.Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE) }
        }
        surface.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) { rate(h); Kiln.setSurface(h.surface) }
            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) { rate(h); Kiln.setSurface(h.surface) }
            override fun surfaceDestroyed(h: SurfaceHolder) = Kiln.setSurface(null)
        })
        cfg = intent.getStringExtra("gameId")?.let { id -> GameCatalog.load(this).firstOrNull { it.id == id } }
        controls = if (cfg?.touchLayout == "fps") FpsControls(this, cfg?.fpsButtons ?: emptyList(), cfg?.fpsMore ?: emptyList(), cfg?.fpsGestures ?: emptyMap())
        else if (cfg?.touchLayout == "retail") RetailControls(this)
        else if (cfg?.touchLayout == "strategy") StrategyControls(this, cfg?.fpsButtons ?: emptyList(), cfg?.fpsMore ?: emptyList(), flat = cfg?.flatMap == true)
        else if (cfg?.touchLayout == "point") StrategyControls(this, cfg?.fpsButtons ?: emptyList(), cfg?.fpsMore ?: emptyList(), point = true, steer = cfg?.touchSteer == true)
        else if (cfg?.touchLayout == "mouse") MouseControls(this)
        else if (cfg?.touchLayout == "action") ActionControls(this) { b, x, y, rx, ry, lt, rt ->
            touchButtons = b; touchLx = x; touchLy = y; touchRx = rx; touchRy = ry; touchLt = lt; touchRt = rt; push()
        }
        else if (cfg?.vr == true) vrControls()
        else if (cfg?.touchLayout == "pad") PadControls(this, cfg?.padButtons ?: emptyList(), null, cfg?.padStick == true, cfg?.padCamera == true, cfg?.padCameraMouse == true) { b, x, y, rx, ry, lt, rt ->
            touchButtons = b; touchLx = x; touchLy = y; touchRx = rx; touchRy = ry; touchLt = lt; touchRt = rt; push()
            padKeysChanged(b or (if (lt > 0) PadControls.LT_BIT else 0) or (if (rt > 0) PadControls.RT_BIT else 0))
        }
        else if (cfg?.touchLayout == "racing") RacingControls(this) { b, x, y, ry -> touchButtons = b; touchLx = x; touchLy = y; touchRy = ry; push() }
        else TouchControls(this, { b, x, y -> touchButtons = b; touchLx = x; touchLy = y; push() },
            { vk, down -> Kiln.setKey(vk, down) }, cfg?.touchLayout ?: "sadx")
        root.addView(surface)
        root.addView(controls)
        root.addView(pointerView, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT))
        // the phone's keyboard, for typing into the game (a name, a save's title): from the Paused menu, and a button
        // of its own in the mouse layout (games played by tapping, which are the ones that ask for text)
        typing = TypingView(this)
        root.addView(typing, FrameLayout.LayoutParams(1, 1))
        if (cfg?.touchLayout == "mouse") {
            val d = resources.displayMetrics.density
            val key = TextView(this).apply {
                text = "⌨"
                textSize = 20f
                setTextColor(Color.WHITE)
                gravity = Gravity.CENTER
                background = GradientDrawable().apply { cornerRadius = 22 * d; setColor(Color.argb(110, 20, 20, 24)) }
                alpha = 0.7f
                setOnClickListener { toggleKeyboard() }
            }
            root.addView(key, FrameLayout.LayoutParams((44 * d).toInt(), (44 * d).toInt()).apply {
                gravity = Gravity.TOP or Gravity.END; topMargin = (10 * d).toInt(); rightMargin = (10 * d).toInt()
            })
        }
        layer = ProfileLayer(this, runner, root, controls)
        gestures = GestureWatcher(this) { g -> profile.gestures[g]?.let { runner.once(it) } }
        intent.getStringExtra("gameId")?.let { id ->
            menu = ControlsMenu(this, id, cfg?.title ?: id, menuHost)
            applyProfile(ControlProfiles.active(this, id))
        }
        saveDir = intent.getStringExtra("saveDir")?.let { File(it) }
        popup = cfg?.let { c ->
            Achievements.fetchIcons(this, c) {}  // so the first unlock pop-up already has its picture
            Achievements.Popup(root, c)
        }
        val d = resources.displayMetrics.density
        trophy = TextView(this).apply {
            text = "★  Achievements"
            setTextColor(Color.WHITE); textSize = 16f; setTypeface(typeface, Typeface.BOLD)
            background = GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, intArrayOf(Color.rgb(32, 110, 220), Color.rgb(10, 40, 130))).apply {
                cornerRadius = 22 * d
                setStroke((2.5f * d).toInt(), Color.rgb(236, 152, 0))
            }
            setPadding((18 * d).toInt(), (9 * d).toInt(), (18 * d).toInt(), (9 * d).toInt())
            visibility = View.GONE
            setOnClickListener {
                val c = cfg ?: return@setOnClickListener
                val s = saveDir ?: return@setOnClickListener
                listOpen = true
                visibility = View.GONE
                Achievements.showList(this@GameActivity, c, s) { listOpen = false; hideSystemUi() }
            }
        }
        root.addView(trophy, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT).apply {
            gravity = Gravity.TOP or Gravity.END
            topMargin = (16 * d).toInt(); rightMargin = (24 * d).toInt()
        })
        trophy?.post(tick)
        setContentView(root)
        hideSystemUi()

        if (savedInstanceState == null && !started) {
            started = true
            val i = intent
            // which game this process runs, for the library (another process)
            runCatching { File(filesDir, RUNNING_FILE).writeText("${i.getStringExtra("gameId") ?: ""}\n${android.os.Process.myPid()}\n") }
            val win64 = i.getBooleanExtra("win64", false)
            cfg?.achievements?.takeIf { it.isNotEmpty() && it.all { a -> a.api.isNotEmpty() } }?.let { list ->
                val names = list.map { it.api }.toTypedArray()
                if (win64) Kiln.setAchievements64(names) else Kiln.setAchievements(names)
            }
            cfg?.takeIf { win64 && it.touchLayout == "native" && (it.touchPrompts.isNotEmpty() || it.controlsScreen.isNotEmpty()) }?.let { c ->
                Kiln.setTouchUi64(c.touchPrompts.toTypedArray(), c.controlsScreen, c.controls.map { "${it.first}\t${it.second}" }.toTypedArray())
                setTouchMode(true)
            }
            if (i.hasExtra("renderer")) {
                // the renderer (k64_dxvk.cpp / rt_dxvk9.cpp read these): DXVK, its Vulkan driver, and where DXVK keeps its
                // log and caches
                val renderer = i.getStringExtra("renderer") ?: "opengl"
                runCatching {
                    android.system.Os.setenv("KILN_RENDERER", renderer, true)
                    val drvDir = i.getStringExtra("vulkanDriverDir") ?: ""
                    val drvName = i.getStringExtra("vulkanDriverName") ?: ""
                    if (drvDir.isNotEmpty() && drvName.isNotEmpty()) {
                        android.system.Os.setenv("KILN_VK_DRIVER_DIR", drvDir, true)
                        android.system.Os.setenv("KILN_VK_DRIVER_NAME", drvName, true)
                    } else {
                        android.system.Os.unsetenv("KILN_VK_DRIVER_DIR")
                        android.system.Os.unsetenv("KILN_VK_DRIVER_NAME")
                    }
                    // libadrenotools' hook libraries are packaged beside PocketKiln's own
                    android.system.Os.setenv("KILN_NATIVE_LIB_DIR", applicationInfo.nativeLibraryDir, true)
                    i.getStringExtra("logDir")?.takeIf { it.isNotEmpty() }?.let { android.system.Os.setenv("DXVK_LOG_PATH", it, true) }
                    i.getStringExtra("saveDir")?.let { s ->
                        val cache = File(File(s).parentFile, "dxvk_cache").apply { mkdirs() }
                        android.system.Os.setenv("DXVK_STATE_CACHE_PATH", cache.path, true)
                    }
                    android.system.Os.setenv("DXVK_LOG_LEVEL", "info", true)
                }
            }
            cfg?.registry?.takeIf { it.isNotEmpty() }?.let { android.system.Os.setenv("KILN_REGISTRY", it, true) }
            if (cfg?.vr == true) {
                // the stand-in headset's picture: the screen's shape, seen as wide as it is in the player's hands and more
                val m = windowManager.currentWindowMetrics.bounds
                val wide = maxOf(m.width(), m.height()).toFloat() / minOf(m.width(), m.height())
                val h = 720; val w = (h * wide).toInt() and 1.inv()
                android.system.Os.setenv("KILN_VR", "1", true)
                android.system.Os.setenv("KILN_VR_SPOTS", cfg?.vrSpots ?: "", true)
                android.system.Os.setenv("KILN_VR_VIEW", "$w,$h,${0.62f * wide},0.62", true)
            }
            if (i.getBooleanExtra("xna", false)) Kiln.startXna(
                applicationInfo.nativeLibraryDir, i.getStringExtra("dotnet")!!, i.getStringExtra("exe")!!, File(i.getStringExtra("exe")!!).parent!!,
                i.getStringExtra("saveDir")!!, i.getStringExtra("logDir") ?: "", i.getBooleanExtra("trial", false),
                (cfg?.achievements ?: emptyList()).map { it.rule }.toTypedArray(),
            ) else if (win64) Kiln.startGame64(
                i.getStringExtra("lib")!!, i.getStringExtra("exe")!!, i.getStringExtra("gameDir")!!,
                i.getStringExtra("saveDir")!!, i.getStringExtra("logDir") ?: "", (cfg?.modules ?: emptyList()).toTypedArray(),
            ) else Kiln.setCheatTable(i.getStringExtra("cheatTable") ?: "").let { Kiln.startGame(
                i.getStringExtra("lib")!!, i.getStringExtra("exe")!!, i.getStringExtra("gameDir")!!,
                i.getStringExtra("saveDir")!!, i.getStringExtra("config") ?: "",
                i.getStringExtra("logDir") ?: "",
                i.getStringExtra("cheats") ?: "", i.getBooleanExtra("perfOverlay", true),
            ) }
        }
    }

    /** A VR game's touch controls: its own pad ("touch_pad"), a drag to look around, and a tap to reach out to that point. */
    private fun vrControls(): View {
        val touch = TouchPad.parse(cfg?.touchPadJson)
        lateinit var pad: PadControls
        pad = PadControls(this, touch?.buttons ?: emptyList(), onTap = { x, y -> Kiln.vrTap64(x / pad.width * 2 - 1, y / pad.height * 2 - 1) },
            stick = true, camera = true, cameraMouse = true, touch = touch) { b, x, y, rx, ry, lt, rt ->
            touchButtons = b; touchLx = x; touchLy = y; touchRx = rx; touchRy = ry; touchLt = lt; touchRt = rt; push()
        }
        pad.layoutKey = "vr:${cfg?.id}#touch${touch?.rev ?: 0}"
        return pad
    }

    private lateinit var typing: TypingView
    private var typingShown = false

    internal fun toggleKeyboard() {
        // shown or not as the keyboard really is (it can also be closed with Back)
        val open = window.decorView.rootWindowInsets?.isVisible(WindowInsets.Type.ime()) ?: typingShown
        typingShown = !open
        if (typingShown) typing.show() else { typing.hide(); hideSystemUi() }
    }

    private fun hideSystemUi() {
        window.insetsController?.let {
            it.hide(WindowInsets.Type.systemBars())
            it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
    }

    override fun onResume() { super.onResume(); Kiln.setPaused(layer.editing); hideSystemUi() }

    // ---- control profiles ----

    private fun applyProfile(p: ControlProfile) {
        runner.releaseAll()
        heldMapped.clear()
        profile = p
        layer.show(p)
        controls.alpha = if (layer.editing || p.layout == ControlProfile.LAYOUT_FADED) 0.3f else 1f
        if (p.layout == ControlProfile.LAYOUT_HIDDEN) {
            (controls as? RetailControls)?.reset()
            controls.visibility = View.GONE
        } else if (!layer.editing) controls.visibility = View.VISIBLE
    }

    private val menuHost = object : ControlsMenu.Host {
        override fun applied(p: ControlProfile) = applyProfile(p)
        override fun exportFile(name: String, text: String) {
            pendingExport = text
            @Suppress("DEPRECATION")
            startActivityForResult(android.content.Intent(android.content.Intent.ACTION_CREATE_DOCUMENT)
                .addCategory(android.content.Intent.CATEGORY_OPENABLE).setType("application/json")
                .putExtra(android.content.Intent.EXTRA_TITLE, name), REQ_EXPORT)
        }
        override fun importFile(got: (String) -> Unit) {
            pendingImport = got
            @Suppress("DEPRECATION")
            startActivityForResult(android.content.Intent(android.content.Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(android.content.Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_IMPORT)
        }
        override val editButtons: (() -> Unit) get() = { startEditing() }
        override val pickSpot: ((Boolean, (FloatArray?) -> Unit) -> Unit) get() = { swipe, done -> pickSpot(swipe, done) }
        override fun closed() = hideSystemUi()
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: android.content.Intent?) {
        @Suppress("DEPRECATION")
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        when (requestCode) {
            REQ_EXPORT -> {
                val text = pendingExport; pendingExport = null
                if (resultCode != RESULT_OK || uri == null || text == null) return
                val ok = runCatching { contentResolver.openOutputStream(uri, "wt")!!.use { it.write(text.toByteArray()) } }.isSuccess
                android.widget.Toast.makeText(this, if (ok) "Profile exported" else "Couldn't save the file", android.widget.Toast.LENGTH_SHORT).show()
            }
            REQ_IMPORT -> {
                val got = pendingImport; pendingImport = null
                if (resultCode != RESULT_OK || uri == null || got == null) return
                val text = runCatching { contentResolver.openInputStream(uri)!!.use { it.readBytes().let { b -> b.copyOf(minOf(b.size, 1 shl 20)) }.decodeToString() } }.getOrNull()
                if (text == null) android.widget.Toast.makeText(this, "Couldn't read the file", android.widget.Toast.LENGTH_SHORT).show() else got(text)
            }
        }
    }

    // On-screen button edit mode: the game pauses, the player's buttons get dashed outlines; drag one to move it, tap it
    // to change it, and the bar at the top adds buttons or finishes.
    private fun startEditing() {
        if (layer.editing) return
        runner.releaseAll()
        layer.editing = true
        Kiln.setPaused(true)
        if (profile.layout != ControlProfile.LAYOUT_HIDDEN) controls.visibility = View.VISIBLE
        controls.alpha = 0.3f
        val d = resources.displayMetrics.density
        fun chip(label: String, click: () -> Unit) = TextView(this).apply {
            text = label
            setTextColor(Color.WHITE); textSize = 15f; setTypeface(typeface, Typeface.BOLD)
            background = GradientDrawable().apply { cornerRadius = 20 * d; setColor(Color.argb(220, 30, 30, 36)); setStroke((2 * d).toInt(), Color.rgb(255, 196, 40)) }
            setPadding((16 * d).toInt(), (8 * d).toInt(), (16 * d).toInt(), (8 * d).toInt())
            setOnClickListener { click() }
        }
        val bar = android.widget.LinearLayout(this).apply {
            orientation = android.widget.LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            addView(chip("+ Add button") { menu?.addButton() })
            addView(View(context), android.widget.LinearLayout.LayoutParams((12 * d).toInt(), 1))
            addView(chip("Controls menu") { menu?.show() })
            addView(View(context), android.widget.LinearLayout.LayoutParams((12 * d).toInt(), 1))
            addView(chip("Done") { stopEditing() })
        }
        root.addView(bar, FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT).apply {
            gravity = Gravity.TOP or Gravity.CENTER_HORIZONTAL; topMargin = (14 * d).toInt()
        })
        editBar = bar
        layer.onEditTap = { b -> menu?.buttonMenu(b) }
        layer.onMoved = { b -> menu?.updateButton(b) }
        android.widget.Toast.makeText(this, "Drag your buttons to move them, tap one to change it", android.widget.Toast.LENGTH_LONG).show()
    }

    private fun stopEditing() {
        editBar?.let { root.removeView(it) }
        editBar = null
        layer.editing = false
        applyProfile(profile)
        Kiln.setPaused(false)
        hideSystemUi()
    }

    private fun pickSpot(swipe: Boolean, done: (FloatArray?) -> Unit) {
        val wasPaused = layer.editing
        Kiln.setPaused(true)
        editBar?.visibility = View.GONE
        val v = SpotPicker(this, swipe) { f ->
            picking?.let { root.removeView(it) }
            picking = null
            editBar?.visibility = View.VISIBLE
            if (!wasPaused) Kiln.setPaused(false)
            hideSystemUi()
            done(f)
        }
        picking = v
        root.addView(v, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        v.requestFocus()
    }

    // The back gesture asks whether to quit. With touch on the game itself there's no Pause button, so there the first
    // back opens the game's pause menu and a second one within 2 seconds asks whether to quit.
    private var lastBack = 0L
    private var quitting = false
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        if (quitting) return
        if (picking != null) { (picking as SpotPicker).onKeyDown(KeyEvent.KEYCODE_BACK, KeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_BACK)); return }
        if (layer.editing) { stopEditing(); return }
        val now = android.os.SystemClock.uptimeMillis()
        if (cfg?.touchLayout == "native" && now - lastBack > 2000) {
            lastBack = now
            (controls as TouchControls).pause()
            return
        }
        lastBack = 0L
        val items = mutableListOf<Pair<String, () -> Unit>>("Back to the game" to {})
        menu?.let { m -> items += "Controls (${profile.name})" to { m.show() } }
        if (!cfg?.levelSelectJson.isNullOrEmpty()) items += "Level select" to { levelSelect() }
        if (!intent.getStringExtra("cheatTable").isNullOrEmpty()) items += "Cheats (Cheat Engine table)" to { cheatTableMenu() }
        items += "Keyboard (type into the game)" to { toggleKeyboard() }
        items += "Capture a frame" to { captureFrame() }
        if (cfg?.isWin64 == true) items += "Stuck? Write what the game is doing to the log" to {
            Thread { Kiln.reportThreads64() }.start()
            android.widget.Toast.makeText(this, "Written to the log: share it from PocketKiln's menu", android.widget.Toast.LENGTH_LONG).show()
        }
        items += "Quit" to { quitGame() }
        AlertDialog.Builder(this)
            .setTitle("Paused")
            .setItems(items.map { it.first }.toTypedArray()) { _, k -> items[k].second() }
            .setOnDismissListener { hideSystemUi() }
            .show()
    }

    // The imported Cheat Engine table: each value with what it is now; tap one to set it, or to hold it (written again
    // every frame, Cheat Engine's "freeze"). Groups are headings; script entries are listed but applied at build time.
    private fun cheatTableMenu() {
        val arr = try { org.json.JSONArray(Kiln.cheatTableJson()) } catch (e: Exception) { return }
        if (arr.length() == 0) {
            AlertDialog.Builder(this).setTitle("Cheats").setMessage("The table didn't load: the game's log says why.")
                .setPositiveButton("OK", null).setOnDismissListener { hideSystemUi() }.show()
            return
        }
        val rows = (0 until arr.length()).map { arr.getJSONObject(it) }
        val labels = rows.map { e ->
            val pad = "\u2003".repeat(e.optInt("depth"))
            val name = e.optString("name").ifEmpty { "(no name)" }
            when (e.optString("type")) {
                "group" -> "$pad\u25B8 $name"
                "script" -> "$pad$name  \u2014 script, not applied yet"
                else -> {
                    val v = e.optString("value")
                    val dd = e.optJSONArray("dropdown")
                    val shown = (0 until (dd?.length() ?: 0)).map { dd!!.getJSONArray(it) }.firstOrNull { it.optString(0).equals(v, true) }?.optString(1) ?: v
                    val note = e.optString("note").takeIf { it.isNotEmpty() && v == "??" }?.let { "  ($it)" } ?: ""
                    "$pad$name = $shown${if (e.optBoolean("held")) "  \uD83D\uDD12" else ""}$note"
                }
            }
        }
        AlertDialog.Builder(this)
            .setTitle("Cheats")
            .setItems(labels.toTypedArray()) { _, k ->
                val e = rows[k]
                if (e.optString("type") == "group" || e.optString("type") == "script" || e.optString("value") == "??") { cheatTableMenu(); return@setItems }
                cheatEdit(e)
            }
            .setNegativeButton("Close", null)
            .setNeutralButton("Refresh") { _, _ -> cheatTableMenu() }
            .setOnDismissListener { hideSystemUi() }
            .show()
    }

    private fun cheatEdit(e: org.json.JSONObject) {
        val idx = e.optInt("i")
        val held = e.optBoolean("held")
        val done = { msg: String -> if (msg.isNotEmpty()) android.widget.Toast.makeText(this, msg, android.widget.Toast.LENGTH_LONG).show(); cheatTableMenu() }
        val dd = e.optJSONArray("dropdown")
        if (dd != null && dd.length() > 0) {
            val opts = (0 until dd.length()).map { dd.getJSONArray(it) }
            val names = opts.map { it.optString(1) } + listOf(if (held) "Stop holding it" else "Hold it as it is")
            AlertDialog.Builder(this).setTitle(e.optString("name"))
                .setItems(names.toTypedArray()) { _, w ->
                    done(if (w < opts.size) Kiln.cheatTableSet(idx, opts[w].optString(0), -1) else Kiln.cheatTableSet(idx, "", if (held) 0 else 1))
                }
                .setNegativeButton("Back") { _, _ -> cheatTableMenu() }
                .setOnDismissListener { hideSystemUi() }.show()
            return
        }
        val input = android.widget.EditText(this).apply {
            setText(e.optString("value"))
            setSelectAllOnFocus(true)
            isSingleLine = true
            inputType = when (e.optString("type")) {
                "Float", "Double" -> android.text.InputType.TYPE_CLASS_NUMBER or android.text.InputType.TYPE_NUMBER_FLAG_DECIMAL or android.text.InputType.TYPE_NUMBER_FLAG_SIGNED
                "Byte", "2 Bytes", "4 Bytes", "8 Bytes", "Binary" -> android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                else -> android.text.InputType.TYPE_CLASS_TEXT
            }
        }
        val box = android.widget.FrameLayout(this).apply { setPadding(48, 16, 48, 0); addView(input) }
        AlertDialog.Builder(this).setTitle("${e.optString("name")} (${e.optString("type")})")
            .setView(box)
            .setPositiveButton("Set") { _, _ -> done(Kiln.cheatTableSet(idx, input.text.toString(), -1)) }
            .setNeutralButton(if (held) "Stop holding" else "Set and hold") { _, _ ->
                done(if (held) Kiln.cheatTableSet(idx, "", 0) else Kiln.cheatTableSet(idx, input.text.toString(), 1))
            }
            .setNegativeButton("Back") { _, _ -> cheatTableMenu() }
            .setOnDismissListener { hideSystemUi() }.show()
    }

    // A game's level select (its config's "level_select"): pick a character, then a stage; the game goes there once
    // it's being played (not in a menu or cutscene), by writing its next level and asking it to change level.
    private fun levelSelect() {
        val ls = try { org.json.JSONObject(cfg?.levelSelectJson ?: return) } catch (e: Exception) { return }
        val chars = ls.optJSONArray("characters") ?: return
        val names = (0 until chars.length()).map { chars.getJSONObject(it).optString("name") }
        AlertDialog.Builder(this)
            .setTitle("Level select: who?")
            .setItems(names.toTypedArray()) { _, ci ->
                val ch = chars.getJSONObject(ci)
                val stages = ch.optJSONArray("stages") ?: return@setItems
                val stageNames = (0 until stages.length()).map { stages.getJSONObject(it).optString("name") }
                AlertDialog.Builder(this)
                    .setTitle("${ch.optString("name")}: where?")
                    .setItems(stageNames.toTypedArray()) { _, si ->
                        val st = stages.getJSONObject(si)
                        val writes = ls.optString("set")
                            .replace("{character}", ch.optInt("value").toString())
                            .replace("{level}", st.optInt("level").toString())
                            .replace("{act}", st.optInt("act").toString())
                            .replace("{mode}", st.optInt("mode").toString())
                        Kiln.warp(writes, ls.optString("when"))
                        android.widget.Toast.makeText(this, "Going to ${st.optString("name")} as ${ch.optString("name")} (once you're playing, not in a menu or cutscene)", android.widget.Toast.LENGTH_LONG).show()
                    }
                    .setOnDismissListener { hideSystemUi() }
                    .show()
            }
            .setOnDismissListener { hideSystemUi() }
            .show()
    }

    // For finding graphics problems: the game's next frame is recorded draw by draw (a log, a small picture of each
    // step and the shaders as this phone compiled them), then zipped and offered to share. Direct3D 10 games only.
    private var capturing = false
    private fun captureFrame() {
        if (capturing) return
        capturing = true
        val dir = File(File(filesDir, "logs"), "capture")
        dir.deleteRecursively()
        Kiln.captureFrame(dir.path)
        android.widget.Toast.makeText(this, "Capturing a frame…", android.widget.Toast.LENGTH_SHORT).show()
        Thread {
            val done = File(dir, "done.txt")
            val until = android.os.SystemClock.uptimeMillis() + 60_000
            while (!done.exists() && android.os.SystemClock.uptimeMillis() < until) Thread.sleep(250)
            if (!done.exists()) {
                runOnUiThread {
                    capturing = false
                    android.widget.Toast.makeText(this, "Couldn't capture a frame (only Direct3D 10 games can be)", android.widget.Toast.LENGTH_LONG).show()
                }
                return@Thread
            }
            val stamp = java.text.SimpleDateFormat("yyyyMMdd-HHmmss", java.util.Locale.UK).format(java.util.Date())
            val outDir = File(cacheDir, "share").apply { mkdirs() }
            outDir.listFiles()?.filter { it.name.startsWith("PocketKiln-capture-") }?.forEach { it.delete() }
            val zip = File(outDir, "PocketKiln-capture-$stamp.zip")
            val ok = runCatching {
                java.util.zip.ZipOutputStream(zip.outputStream().buffered()).use { z ->
                    dir.listFiles()?.sortedBy { it.name }?.forEach { f ->
                        z.putNextEntry(java.util.zip.ZipEntry(f.name))
                        f.inputStream().use { it.copyTo(z) }
                        z.closeEntry()
                    }
                }
            }.isSuccess
            runOnUiThread {
                capturing = false
                if (!ok) {
                    android.widget.Toast.makeText(this, "Couldn't zip the capture", android.widget.Toast.LENGTH_LONG).show()
                    return@runOnUiThread
                }
                val uri = androidx.core.content.FileProvider.getUriForFile(this, "$packageName.logs", zip)
                val send = android.content.Intent(android.content.Intent.ACTION_SEND).apply {
                    type = "application/zip"
                    putExtra(android.content.Intent.EXTRA_STREAM, uri)
                    putExtra(android.content.Intent.EXTRA_SUBJECT, zip.name)
                    clipData = android.content.ClipData.newRawUri(zip.name, uri)
                    addFlags(android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION)
                }
                startActivity(android.content.Intent.createChooser(send, "Share the frame capture"))
            }
        }.start()
    }

    // The game is asked to quit, as closing its window does on a PC, so it can save. Many games never finish
    // shutting down here, so after 3 seconds the game's process (its own) ends either way and frees its memory.
    private fun quitGame() {
        if (quitting) return
        quitting = true
        val d = resources.displayMetrics.density
        (window.decorView as? FrameLayout)?.addView(TextView(this).apply {
            text = "Quitting…"
            setTextColor(Color.WHITE); textSize = 18f
            setBackgroundColor(Color.argb(200, 0, 0, 0))
            gravity = Gravity.CENTER
            setPadding(0, (8 * d).toInt(), 0, (8 * d).toInt())
        }, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        Kiln.quit()
        window.decorView.postDelayed({
            runCatching { File(filesDir, RUNNING_FILE).delete() }
            finish()
            android.os.Process.killProcess(android.os.Process.myPid())
        }, 3000)
    }
    override fun onPause() {
        (controls as? RetailControls)?.reset()
        runner.releaseAll()
        heldMapped.clear()
        for (code in keyboardDown) Kiln.setKey(Keys.vkFor(code), false)
        keyboardDown.clear()
        Kiln.setPaused(true)
        super.onPause()
    }

    /** The keys a Windows game's "pad" buttons press (pad_win_keys): pressed and released as the buttons change. */
    private var padKeyBits = 0
    private fun padKeysChanged(bits: Int) {
        val keys = cfg?.padWinKeys ?: return
        if (keys.isEmpty()) return
        val changed = bits xor padKeyBits
        padKeyBits = bits
        if (changed == 0) return
        for ((name, vk) in keys) {
            val bit = PadControls.bitOf(name)
            if (bit != 0 && changed and bit != 0) Kiln.setKey(vk, bits and bit != 0)
        }
    }

    private fun push() {
        val lx = if (padLx != 0 || padLy != 0) padLx else touchLx
        val ly = if (padLx != 0 || padLy != 0) padLy else touchLy
        val rx = if (padRx != 0 || padRy != 0) padRx else touchRx
        val ry = if (padRx != 0 || padRy != 0) padRy else touchRy
        Kiln.setPad(touchButtons or padButtons or runner.buttons, lx, ly, rx, ry,
            maxOf(padLt, touchLt, runner.lt), maxOf(padRt, touchRt, runner.rt))
    }

    // a controller hides the touch controls; touching the screen brings them back
    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        if (picking == null && !layer.editing && profile.gestures.isNotEmpty()) gestures.watch(ev)
        if (ev.actionMasked == MotionEvent.ACTION_DOWN && controls.visibility != View.VISIBLE &&
            profile.layout != ControlProfile.LAYOUT_HIDDEN) controls.visibility = View.VISIBLE
        if (ev.actionMasked == MotionEvent.ACTION_DOWN) setTouchMode(true)
        // a finger is its own pointer: the drawn one goes, and a stick carries on from where the finger was
        if (mouseGame && (ev.actionMasked == MotionEvent.ACTION_DOWN || ev.actionMasked == MotionEvent.ACTION_MOVE)) {
            pointerX = ev.x; pointerY = ev.y
            pointerView.hide()
        }
        return super.dispatchTouchEvent(ev)
    }

    // 64-bit games: the game's button prompts show as touch while the player is on touch, as buttons on a controller
    private var touchMode: Boolean? = null
    private fun setTouchMode(on: Boolean) {
        if (touchMode == on || intent?.getBooleanExtra("win64", false) != true) return
        touchMode = on
        Kiln.setTouchMode64(on)
    }

    // ---- physical controllers ----
    private fun bitFor(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_BUTTON_A -> 0x1000
        KeyEvent.KEYCODE_BUTTON_B -> 0x2000
        KeyEvent.KEYCODE_BUTTON_X -> 0x4000
        KeyEvent.KEYCODE_BUTTON_Y -> 0x8000
        KeyEvent.KEYCODE_BUTTON_START -> 0x0010
        KeyEvent.KEYCODE_BUTTON_SELECT -> 0x0020
        KeyEvent.KEYCODE_BUTTON_L1 -> 0x0100
        KeyEvent.KEYCODE_BUTTON_R1 -> 0x0200
        KeyEvent.KEYCODE_BUTTON_THUMBL -> 0x0040
        KeyEvent.KEYCODE_BUTTON_THUMBR -> 0x0080
        KeyEvent.KEYCODE_DPAD_UP -> 0x0001
        KeyEvent.KEYCODE_DPAD_DOWN -> 0x0002
        KeyEvent.KEYCODE_DPAD_LEFT -> 0x0004
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0x0008
        else -> 0
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        // a remapped button or key does what the profile says instead
        profile.physical["key:$keyCode"]?.let { bind ->
            if (event.repeatCount == 0 && heldMapped.add("key:$keyCode")) runner.press(bind)
            return true
        }
        // a mouse-driven game on a controller: the button's default action
        padDefault("key:$keyCode")?.let { bind ->
            if (event.repeatCount == 0 && heldMapped.add("key:$keyCode")) runner.press(bind)
            return true
        }
        // a keyboard's keys reach the game as the PC keys they are
        if (Keys.fromKeyboard(event)) {
            val vk = Keys.vkFor(keyCode)
            if (vk != 0) { if (keyboardDown.add(keyCode)) Kiln.setKey(vk, true); return true }
        }
        val b = bitFor(keyCode)
        if (b != 0) { padButtons = padButtons or b; push(); setTouchMode(false); return true }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (heldMapped.remove("key:$keyCode")) { (profile.physical["key:$keyCode"] ?: padDefault("key:$keyCode"))?.let { runner.release(it) }; return true }
        if (profile.physical.containsKey("key:$keyCode")) return true
        if (keyboardDown.remove(keyCode)) { Kiln.setKey(Keys.vkFor(keyCode), false); return true }
        val b = bitFor(keyCode)
        if (b != 0) { padButtons = padButtons and b.inv(); push(); return true }
        return super.onKeyUp(keyCode, event)
    }

    override fun onGenericMotionEvent(e: MotionEvent): Boolean {
        if (e.source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK && e.action == MotionEvent.ACTION_MOVE) {
            fun ax(a: Int) = e.getAxisValue(a)
            padLx = (ax(MotionEvent.AXIS_X) * 32767).toInt()
            padLy = (-ax(MotionEvent.AXIS_Y) * 32767).toInt()
            padRx = (ax(MotionEvent.AXIS_Z) * 32767).toInt()
            padRy = (-ax(MotionEvent.AXIS_RZ) * 32767).toInt()
            padLt = (maxOf(ax(MotionEvent.AXIS_LTRIGGER), ax(MotionEvent.AXIS_BRAKE)) * 255).toInt()
            padRt = (maxOf(ax(MotionEvent.AXIS_RTRIGGER), ax(MotionEvent.AXIS_GAS)) * 255).toInt()
            val hx = ax(MotionEvent.AXIS_HAT_X)
            val hy = ax(MotionEvent.AXIS_HAT_Y)
            padButtons = (padButtons and 0x000F.inv()) or
                (if (hy < -0.5f) 0x0001 else 0) or (if (hy > 0.5f) 0x0002 else 0) or
                (if (hx < -0.5f) 0x0004 else 0) or (if (hx > 0.5f) 0x0008 else 0)
            mapAxes(e)
            if (mouseGame) mouseGamePad(e)
            if (controls.visibility == View.VISIBLE) (controls as? RetailControls)?.reset()
            controls.visibility = View.GONE // a controller is in use: hide the touch overlay
            push()
            setTouchMode(false)
            return true
        }
        return super.onGenericMotionEvent(e)
    }

    // ---- mouse-driven games (windowed PC games: Avernum, With Authority!...) on a controller ----
    // The sticks move the pointer, the d-pad is the arrow keys, A clicks, and the other buttons do what the game's
    // config says ("gamepad"), all of which the player's control profile can change.
    private val mouseGame get() = cfg?.touchLayout == "point" || cfg?.touchLayout == "strategy"
    private val padDefaults: Map<String, Binding> by lazy {
        val m = HashMap<String, Binding>()
        if (!mouseGame) return@lazy m
        fun bind(s: String): Binding = when (s.trim().lowercase()) {
            "mouse_l" -> Binding.Mouse(0)
            "mouse_r" -> Binding.Mouse(1)
            "mouse_m" -> Binding.Mouse(2)
            "" -> Binding.None
            else -> FpsControls.keyCode(s).let { if (it in 1..255) Binding.Key(it) else Binding.None }
        }
        val names = mapOf("a" to KeyEvent.KEYCODE_BUTTON_A, "b" to KeyEvent.KEYCODE_BUTTON_B, "x" to KeyEvent.KEYCODE_BUTTON_X,
            "y" to KeyEvent.KEYCODE_BUTTON_Y, "lb" to KeyEvent.KEYCODE_BUTTON_L1, "rb" to KeyEvent.KEYCODE_BUTTON_R1,
            "lt" to KeyEvent.KEYCODE_BUTTON_L2, "rt" to KeyEvent.KEYCODE_BUTTON_R2, "start" to KeyEvent.KEYCODE_BUTTON_START,
            "select" to KeyEvent.KEYCODE_BUTTON_SELECT, "l3" to KeyEvent.KEYCODE_BUTTON_THUMBL, "r3" to KeyEvent.KEYCODE_BUTTON_THUMBR)
        val defaults = mapOf("a" to "mouse_l", "b" to "mouse_r", "start" to "esc", "l3" to "mouse_l", "r3" to "mouse_r")
        for ((n, code) in names) {
            val what = cfg?.gamepad?.get(n) ?: defaults[n] ?: continue
            m["key:$code"] = bind(what)
            if (n == "lt") m["axis:lt"] = bind(what)
            if (n == "rt") m["axis:rt"] = bind(what)
        }
        m["key:${KeyEvent.KEYCODE_DPAD_UP}"] = Binding.Key(0x26)
        m["key:${KeyEvent.KEYCODE_DPAD_DOWN}"] = Binding.Key(0x28)
        m["key:${KeyEvent.KEYCODE_DPAD_LEFT}"] = Binding.Key(0x25)
        m["key:${KeyEvent.KEYCODE_DPAD_RIGHT}"] = Binding.Key(0x27)
        m
    }
    /** The default for a controller input in a mouse-driven game, unless the player's profile maps it. */
    private fun padDefault(input: String): Binding? =
        if (profile.physical.containsKey(input)) null else padDefaults[input]?.takeIf { it != Binding.None }

    private var stickX = 0f
    private var stickY = 0f
    private var pointerTicking = false
    // where the pointer is, in the screen's pixels (as a finger's place is), and its picture: a stick moves an arrow
    // the player can see (issue #5: it used to move the game's pointer unseen, which most of these games don't draw)
    private var pointerX = Float.NaN
    private var pointerY = Float.NaN
    private val pointerView by lazy { PointerView(this) }
    /** The game's "Show a mouse pointer when using a controller" option. */
    private val pointerWanted by lazy {
        getSharedPreferences(MainActivity.PREFS, MODE_PRIVATE).getBoolean("pointer_${cfg?.id}", false)
    }
    private val pointerTick = object : Runnable {
        override fun run() {
            val dead = 0.18f
            fun curve(v: Float): Float = if (kotlin.math.abs(v) < dead) 0f else {
                val t = (kotlin.math.abs(v) - dead) / (1 - dead)
                kotlin.math.sign(v) * t * t
            }
            val mx = curve(stickX)
            val my = curve(stickY)
            if (root.width > 0 && root.height > 0 && (mx != 0f || my != 0f)) {
                if (pointerX.isNaN()) { pointerX = root.width / 2f; pointerY = root.height / 2f }
                val speed = root.height * 0.023f   // a tick's move at full tilt: the screen's height in about 0.7 s
                pointerX = (pointerX + mx * speed).coerceIn(0f, root.width - 1f)
                pointerY = (pointerY + my * speed).coerceIn(0f, root.height - 1f)
                Kiln.mouseTo(pointerX, pointerY)
                if (!pointerWanted || Kiln.pointerSeen()) pointerView.hide() else pointerView.showAt(pointerX, pointerY)   // (a game that draws its own has no need of ours)
            }
            if (mx != 0f || my != 0f) root.postDelayed(this, 16) else pointerTicking = false
        }
    }
    private fun mouseGamePad(e: MotionEvent) {
        // both sticks move the pointer (whichever is pushed further)
        val lx = e.getAxisValue(MotionEvent.AXIS_X)
        val ly = e.getAxisValue(MotionEvent.AXIS_Y)
        val rx = e.getAxisValue(MotionEvent.AXIS_Z)
        val ry = e.getAxisValue(MotionEvent.AXIS_RZ)
        if (lx * lx + ly * ly >= rx * rx + ry * ry) { stickX = lx; stickY = ly } else { stickX = rx; stickY = ry }
        if (!pointerTicking && (kotlin.math.abs(stickX) > 0.18f || kotlin.math.abs(stickY) > 0.18f)) {
            pointerTicking = true
            root.post(pointerTick)
        }
        // a d-pad that comes as a hat: the arrow keys; triggers as axes: their defaults
        val hx = e.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hy = e.getAxisValue(MotionEvent.AXIS_HAT_Y)
        fun hold(input: String, on: Boolean) {
            val bind = padDefault(input) ?: return
            if (on && heldMapped.add("def:$input")) runner.press(bind)
            else if (!on && heldMapped.remove("def:$input")) runner.release(bind)
        }
        hold("key:${KeyEvent.KEYCODE_DPAD_UP}", hy < -0.5f)
        hold("key:${KeyEvent.KEYCODE_DPAD_DOWN}", hy > 0.5f)
        hold("key:${KeyEvent.KEYCODE_DPAD_LEFT}", hx < -0.5f)
        hold("key:${KeyEvent.KEYCODE_DPAD_RIGHT}", hx > 0.5f)
        hold("axis:lt", maxOf(e.getAxisValue(MotionEvent.AXIS_LTRIGGER), e.getAxisValue(MotionEvent.AXIS_BRAKE)) > 0.5f)
        hold("axis:rt", maxOf(e.getAxisValue(MotionEvent.AXIS_RTRIGGER), e.getAxisValue(MotionEvent.AXIS_GAS)) > 0.5f)
    }

    // Remapped triggers and stick directions: pressed past half way, they do what the profile says, and their own
    // half of the axis stops reaching the game.
    private fun mapAxes(e: MotionEvent) {
        val mapped = profile.physical.keys.filter { it.startsWith("axis:") }
        if (mapped.isEmpty()) return
        val now = ControlProfileInput.held(e)
        for (input in mapped) {
            val bind = profile.physical.getValue(input)
            val on = input in now
            if (on && heldMapped.add(input)) runner.press(bind)
            else if (!on && heldMapped.remove(input)) runner.release(bind)
            when (input) {
                "axis:lt" -> padLt = 0
                "axis:rt" -> padRt = 0
                "axis:ls_up" -> if (padLy > 0) padLy = 0
                "axis:ls_down" -> if (padLy < 0) padLy = 0
                "axis:ls_left" -> if (padLx < 0) padLx = 0
                "axis:ls_right" -> if (padLx > 0) padLx = 0
                "axis:rs_up" -> if (padRy > 0) padRy = 0
                "axis:rs_down" -> if (padRy < 0) padRy = 0
                "axis:rs_left" -> if (padRx < 0) padRx = 0
                "axis:rs_right" -> if (padRx > 0) padRx = 0
            }
        }
    }

    companion object {
        private const val REQ_EXPORT = 7201
        private const val REQ_IMPORT = 7202
        // the native game runs once per process
        private var started = false
        /** In the app's files: the id of the game running in the game process, and that process's pid. */
        const val RUNNING_FILE = "running_game"
    }
}
