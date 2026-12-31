package com.hcode91.pocketkiln

import android.app.Activity
import com.hcode91.pocketkiln.relic.RelicLibrary
import android.app.ActivityManager
import android.app.AlertDialog
import android.app.Dialog
import android.content.Intent
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Outline
import android.graphics.drawable.ColorDrawable
import android.graphics.drawable.GradientDrawable
import android.net.Uri
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.Looper
import android.provider.DocumentsContract
import android.provider.Settings
import android.text.Editable
import android.text.TextUtils
import android.text.TextWatcher
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.ViewOutlineProvider
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import android.widget.Toast
import androidx.documentfile.provider.DocumentFile
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.security.MessageDigest
import java.util.concurrent.Executors
import java.util.zip.ZipInputStream

/** The library: a grid of supported games, a sheet per game, and the build screen. */
class MainActivity : Activity() {

    private val io = Executors.newSingleThreadExecutor()
    private val ui = Handler(Looper.getMainLooper())
    private lateinit var catalog: List<GameConfig>
    private lateinit var grid: LinearLayout
    private lateinit var countLabel: TextView
    private lateinit var busyBar: LinearLayout
    private lateinit var busyText: TextView
    private lateinit var accessBanner: View
    private lateinit var searchBox: EditText
    private var filter = ""
    private var sheet: Dialog? = null
    private var buildScreen: BuildScreen? = null
    private lateinit var platformIcon: ImageView
    private lateinit var platformLabel: TextView
    /** The platform the library shows: PC games or iPhone games. */
    private var section: String
        get() = getSharedPreferences(PREFS, MODE_PRIVATE).getString("platform", "pc") ?: "pc"
        set(v) { getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("platform", v).apply() }
    private val iphone get() = section == "iphone"
    /** OUYA and other old 32-bit Android games (from PocketRelic): converted copies installed as their own apps. */
    private val androidGames get() = section == "android"
    private lateinit var relic: RelicLibrary
    /** The conversion being shown (a converted game's install), and the game it installs once handed to Android. */
    private var convertScreen: BuildScreen? = null
    private var convertStarted = 0L
    private var convertPackage: String? = null
    private val relicRefresh = object : android.content.BroadcastReceiver() {
        override fun onReceive(c: android.content.Context, i: Intent) {
            val error = i.getStringExtra(com.hcode91.pocketkiln.relic.InstallReceiver.EXTRA_ERROR)
            if (error != null) { convertPackage = null; convertScreen?.failed(error) } else relicInstallChanged()
            if (androidGames) refreshLibrary()
        }
    }
    // games with a tile of their own: an expansion is shown under its base game
    private val shown get() = catalog.filter { it.section == section && !underAnother(it) }
    private fun underAnother(cfg: GameConfig) = cfg.parent.isNotEmpty() && catalog.any { it.id == cfg.parent }

    /** A game and the versions shown under its tile (its expansions): the base game first. */
    private fun variants(cfg: GameConfig): List<GameConfig> {
        val root = if (underAnother(cfg)) catalog.first { it.id == cfg.parent } else cfg
        return listOf(root) + catalog.filter { it.parent == root.id }
    }

    /** The version last picked on a game's page (the base game until another is picked). */
    private fun pickedVariant(cfg: GameConfig): GameConfig {
        val id = getSharedPreferences(PREFS, MODE_PRIVATE).getString("variant_${cfg.id}", null)
        return variants(cfg).firstOrNull { it.id == id } ?: cfg
    }
    private fun sectionName(s: String) = when (s) { "iphone" -> "iPhone"; "pc64" -> "Windows PC (64-bit)"; "wiiu" -> "Wii U"; "web" -> "PC HTML5 games"; "ps2" -> "PS2"; "vita" -> "PS Vita"; "ps3" -> "PS3"; "android" -> "OUYA / Android"; "j2me" -> "J2ME (Java phones)"; "xna" -> "Xbox Live Indie Games"; else -> "Windows PC" }

    private fun dp(v: Float) = Ui.dpi(this, v)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        catalog = GameCatalog.load(this)
        relic = RelicLibrary(this, relicHost)
        registerReceiver(relicRefresh, android.content.IntentFilter(RelicLibrary.ACTION_REFRESH), RECEIVER_NOT_EXPORTED)
        window.statusBarColor = Ui.BG_TOP
        window.navigationBarColor = Ui.BG_BOTTOM
        setContentView(buildLayout())
        refreshLibrary()
        backup = BackupScreens(this, io) { bottomSheet(it) }
        if (savedInstanceState == null) launchFromIntent(intent)
    }

    private lateinit var backup: BackupScreens

    // ---------------------------------------------------------------- layout

    private fun buildLayout(): View {
        val root = FrameLayout(this).apply { background = Ui.background(); fitsSystemWindows = true }
        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(16f), dp(8f), dp(16f), dp(96f))
        }

        // top bar: menu, logo, search
        val bar = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        bar.addView(Ui.iconButton(this, R.drawable.ic_menu) { showMenu() })
        val logo = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER }
        logo.addView(Ui.icon(this, R.drawable.ic_cube, Ui.ACCENT, 28f))
        logo.addView(Ui.text(this, "PocketKiln", 20f, Ui.TEXT, bold = true).apply { setPadding(dp(8f), 0, 0, 0) })
        bar.addView(logo, LinearLayout.LayoutParams(0, -2, 1f))
        bar.addView(Ui.iconButton(this, R.drawable.ic_search) { toggleSearch() })
        col.addView(bar, LinearLayout.LayoutParams(-1, dp(56f)))

        searchBox = EditText(this).apply {
            hint = "Search games"
            setHintTextColor(Ui.TEXT_DIM)
            setTextColor(Ui.TEXT)
            textSize = 15f
            isSingleLine = true
            background = Ui.panel(this@MainActivity, 12f)
            setPadding(dp(14f), dp(12f), dp(14f), dp(12f))
            visibility = View.GONE
            addTextChangedListener(object : TextWatcher {
                override fun beforeTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
                override fun onTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
                override fun afterTextChanged(s: Editable?) { filter = s?.toString().orEmpty(); refreshLibrary() }
            })
        }
        col.addView(searchBox, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(12f) })

        accessBanner = banner(R.drawable.ic_warning, Ui.WARN,
            "PocketKiln reads your game's files directly. Allow file access first.", "Allow") {
            startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")))
        }
        col.addView(accessBanner, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(12f) })

        busyText = Ui.text(this, "", 14f, Ui.TEXT)
        busyBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = Ui.panel(this@MainActivity, 12f)
            setPadding(dp(14f), dp(12f), dp(14f), dp(12f))
            addView(ProgressBar(this@MainActivity).apply { indeterminateTintList = ColorStateList.valueOf(Ui.ACCENT) },
                LinearLayout.LayoutParams(dp(22f), dp(22f)).apply { rightMargin = dp(12f) })
            addView(busyText, LinearLayout.LayoutParams(0, -2, 1f))
            visibility = View.GONE
        }
        col.addView(busyBar, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(12f) })

        // platform selector
        platformIcon = Ui.icon(this, R.drawable.ic_pc, Ui.ACCENT, 22f)
        platformLabel = Ui.text(this, "Windows PC", 15f, Ui.TEXT, bold = true).apply { setPadding(dp(12f), 0, 0, 0) }
        val platform = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = Ui.panel(this@MainActivity, 12f)
            setPadding(dp(14f), dp(12f), dp(10f), dp(12f))
            addView(platformIcon)
            addView(platformLabel, LinearLayout.LayoutParams(0, -2, 1f))
            addView(Ui.icon(this@MainActivity, R.drawable.ic_expand, Ui.TEXT_DIM, 22f))
            isClickable = true
            setOnClickListener { showPlatforms() }
        }
        col.addView(platform, LinearLayout.LayoutParams(-1, -2))
        countLabel = Ui.text(this, "", 13f, Ui.TEXT_DIM).apply { setPadding(dp(2f), dp(10f), 0, dp(10f)) }
        col.addView(countLabel)

        grid = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        col.addView(grid)

        root.addView(ScrollView(this).apply { addView(col); isFillViewport = true })

        // add-game button
        val fab = ImageView(this).apply {
            setImageResource(R.drawable.ic_add)
            imageTintList = ColorStateList.valueOf(Color.rgb(4, 20, 40))
            val p = dp(16f)
            setPadding(p, p, p, p)
            background = GradientDrawable().apply { shape = GradientDrawable.OVAL; setColor(Ui.ACCENT) }
            elevation = Ui.dp(this@MainActivity, 8f)
            contentDescription = "Add game"
            setOnClickListener { pickGame() }
        }
        root.addView(fab, FrameLayout.LayoutParams(dp(60f), dp(60f), Gravity.BOTTOM or Gravity.END).apply {
            setMargins(0, 0, dp(22f), dp(28f))
        })
        return root
    }

    private fun banner(icon: Int, tint: Int, msg: String, action: String, onClick: () -> Unit) = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        background = Ui.panel(this@MainActivity, 12f)
        setPadding(dp(14f), dp(12f), dp(10f), dp(12f))
        addView(Ui.icon(this@MainActivity, icon, tint, 22f))
        addView(Ui.text(this@MainActivity, msg, 13f, Ui.TEXT).apply { setPadding(dp(12f), 0, dp(8f), 0) }, LinearLayout.LayoutParams(0, -2, 1f))
        addView(Ui.text(this@MainActivity, action, 14f, Ui.ACCENT, bold = true).apply {
            setPadding(dp(10f), dp(8f), dp(10f), dp(8f))
            setOnClickListener { onClick() }
        })
    }

    private fun toggleSearch() {
        val show = searchBox.visibility != View.VISIBLE
        searchBox.visibility = if (show) View.VISIBLE else View.GONE
        val imm = getSystemService(INPUT_METHOD_SERVICE) as InputMethodManager
        if (show) { searchBox.requestFocus(); imm.showSoftInput(searchBox, 0) } else {
            searchBox.setText("")
            imm.hideSoftInputFromWindow(searchBox.windowToken, 0)
        }
    }

    // ---------------------------------------------------------------- library grid

    private enum class State { NOT_ADDED, BUILD, REBUILD, READY, BUILDING, PAUSED }

    private fun state(cfg: GameConfig): State {
        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
        return when {
            !prefs.contains("tree_${cfg.id}") -> State.NOT_ADDED
            // a Godot game runs as it is once its exe is copied in: nothing to build
            cfg.isGodot -> if (godotExe(cfg).exists()) State.READY else State.NOT_ADDED
            // an OHRRPGCE game runs on the player in the app once its .rpg is copied in: nothing to build
            cfg.isOhr -> if (godotExe(cfg).exists()) State.READY else State.NOT_ADDED
            // an RPG Maker game runs from its own folder on the RPG Maker player in the app: nothing to build
            cfg.isRgss -> if (gameFolder(cfg)?.let { File(it, cfg.exe).exists() } == true) State.READY else State.NOT_ADDED
            // a Wii U web game runs from its own folder in the Wii U web player in the app: nothing to build
            cfg.isWiiuWeb -> if (gameFolder(cfg)?.let { File(it, cfg.exe).exists() } == true) State.READY else State.NOT_ADDED
            // an Electron game runs out of its app.asar (kept in the app when it came in an AppImage): nothing to build
            cfg.isElectron -> if (electronAsar(cfg) != null) State.READY else State.NOT_ADDED
            // an XNA indie game runs on the .NET runtime in the app once its package is unpacked: nothing to build
            cfg.isXna -> if (File(xnaDir(cfg), cfg.exe).isFile) State.READY else State.NOT_ADDED
            BuildManager.isBuilding(cfg.id) -> State.BUILDING
            GameBuilder.unfinished(this, cfg.id, gameDir(cfg.id)) != null -> State.PAUSED
            gameLibrary(cfg) != null -> State.READY
            GameBuilder.needsRebuild(gameDir(cfg.id), cfg) -> State.REBUILD
            else -> State.BUILD
        }
    }

    private fun name(cfg: GameConfig) = cfg.title.substringBefore(" (").trim()
    private fun edition(cfg: GameConfig) = cfg.title.substringAfter("(", "").substringBefore(")").ifBlank { if (cfg.isIphone) "iPhone" else if (cfg.isVita) "PS Vita" else if (cfg.isPs3) "PS3" else if (cfg.isPs2) "PS2" else if (cfg.isXna) "Xbox indie" else if (cfg.isJ2me) "J2ME" else "PC" }
    private fun platformName(cfg: GameConfig) = sectionName(cfg.section)

    private fun stateText(s: State) = when (s) {
        State.NOT_ADDED -> "Not added"
        State.BUILD -> "Ready to build"
        State.REBUILD -> "Needs rebuilding"
        State.READY -> "Ready to play"
        State.BUILDING -> "Building…"
        State.PAUSED -> "Build paused"
    }

    private fun refreshLibrary() {
        grid.removeAllViews()
        platformIcon.setImageResource(when (section) { "iphone", "j2me" -> R.drawable.ic_phone; "wiiu", "vita", "ps2", "ps3", "android", "xna" -> R.drawable.ic_console; else -> R.drawable.ic_pc })
        platformLabel.text = sectionName(section)
        if (androidGames) { refreshAndroidLibrary(); return }
        val list = shown
        val games = list.filter { filter.isBlank() || it.title.contains(filter, ignoreCase = true) }
        countLabel.text = "${list.size} ${if (list.size == 1) "game" else "games"} supported"
        games.chunked(2).forEach { pair ->
            val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
            pair.forEachIndexed { i, cfg ->
                row.addView(tile(cfg), LinearLayout.LayoutParams(0, -2, 1f).apply { if (i == 0) rightMargin = dp(12f) })
            }
            if (pair.size == 1) row.addView(View(this), LinearLayout.LayoutParams(0, 0, 1f))
            grid.addView(row, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(16f) })
        }
        if (games.isEmpty()) grid.addView(Ui.text(this, "No games match \"$filter\".", 14f, Ui.TEXT_DIM))
        for (cfg in list.flatMap { variants(it) }) {
            Covers.fetch(this, cfg) { refreshLibrary() }
            // the game's own icon, from the copy of its .exe kept when the folder was added
            if (!cfg.fromFile && getSharedPreferences(PREFS, MODE_PRIVATE).contains("tree_${cfg.id}"))
                Covers.fromExe(this, cfg, File(gameDir(cfg.id), cfg.exe)) { refreshLibrary() }
        }
    }

    /** The cover in a rounded frame (2:3 for PC box art, square for an iPhone game's artwork), or a placeholder. */
    private fun cover(cfg: GameConfig, radius: Float): FrameLayout {
        val square = cfg.isIphone
        val frame = object : FrameLayout(this) {
            override fun onMeasure(w: Int, h: Int) {
                val width = MeasureSpec.getSize(w)
                super.onMeasure(w, MeasureSpec.makeMeasureSpec(if (square) width else width * 3 / 2, MeasureSpec.EXACTLY))
            }
        }
        frame.background = GradientDrawable(GradientDrawable.Orientation.TL_BR, intArrayOf(Ui.PANEL_HI, Ui.PANEL)).apply {
            cornerRadius = Ui.dp(this@MainActivity, radius)
        }
        frame.outlineProvider = object : ViewOutlineProvider() {
            override fun getOutline(v: View, o: Outline) = o.setRoundRect(0, 0, v.width, v.height, Ui.dp(this@MainActivity, radius))
        }
        frame.clipToOutline = true
        val bmp = Covers.get(this, cfg.id)
        if (bmp != null) {
            frame.addView(ImageView(this).apply { setImageBitmap(bmp); scaleType = ImageView.ScaleType.CENTER_CROP }, FrameLayout.LayoutParams(-1, -1))
        } else {
            frame.addView(LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER
                setPadding(dp(8f), 0, dp(8f), 0)
                addView(Ui.icon(this@MainActivity, R.drawable.ic_cube, Ui.ACCENT, 40f))
                addView(Ui.text(this@MainActivity, name(cfg), 13f, Ui.TEXT_DIM).apply { gravity = Gravity.CENTER; setPadding(0, dp(8f), 0, 0) })
            }, FrameLayout.LayoutParams(-1, -1))
        }
        return frame
    }

    private fun tile(cfg: GameConfig): View {
        // a game with expansions: the tile shows the version last picked on its page
        val v = pickedVariant(cfg)
        val s = state(v)
        val t = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            isClickable = true
            setOnClickListener { showSheet(v) }
        }
        val c = cover(cfg, 14f)
        // status chip on the cover
        val (chipText, chipColor) = when (s) {
            State.READY -> if (GameBuilder.canImprove(gameDir(v.id), v)) "Update" to Ui.ACCENT else "Ready" to Ui.GOOD
            State.BUILD -> "Build" to Ui.ACCENT
            State.REBUILD -> "Rebuild" to Ui.WARN
            State.NOT_ADDED -> "Add" to Ui.TEXT_DIM
            State.BUILDING -> "Building" to Ui.ACCENT
            State.PAUSED -> "Paused" to Ui.WARN
        }
        c.addView(Ui.text(this, chipText, 11f, chipColor, bold = true).apply {
            background = Ui.panel(this@MainActivity, 10f, Color.argb(200, 8, 12, 26), chipColor)
            setPadding(dp(8f), dp(3f), dp(8f), dp(3f))
        }, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.START).apply { setMargins(dp(8f), dp(8f), 0, 0) })
        if (s == State.NOT_ADDED) c.alpha = 0.55f
        t.addView(c, LinearLayout.LayoutParams(-1, -2))
        t.addView(Ui.text(this, name(cfg), 14f, Ui.TEXT, bold = true).apply {
            maxLines = 1; ellipsize = TextUtils.TruncateAt.END; setPadding(dp(2f), dp(8f), 0, 0)
        })
        t.addView(Ui.text(this, "${edition(cfg)} · ${stateText(s)}", 12f, Ui.TEXT_DIM).apply {
            maxLines = 1; ellipsize = TextUtils.TruncateAt.END; setPadding(dp(2f), dp(2f), 0, 0)
        })
        return t
    }

    // ---------------------------------------------------------------- OUYA / Android games (from PocketRelic)

    /** The OUYA / Android section: a tile for each converted game on this phone (they're installed as their own apps). */
    private fun refreshAndroidLibrary() {
        val list = relic.games()
        val games = list.filter { filter.isBlank() || it.label.toString().contains(filter, ignoreCase = true) }
        countLabel.text = "${list.size} ${if (list.size == 1) "game" else "games"} added"
        games.chunked(2).forEach { pair ->
            val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
            pair.forEachIndexed { i, g ->
                row.addView(androidTile(g), LinearLayout.LayoutParams(0, -2, 1f).apply { if (i == 0) rightMargin = dp(12f) })
            }
            if (pair.size == 1) row.addView(View(this), LinearLayout.LayoutParams(0, 0, 1f))
            grid.addView(row, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(16f) })
        }
        if (list.isEmpty()) grid.addView(Ui.text(this, "No OUYA / Android games yet. Tap + and pick a game's original .apk: PocketKiln converts it " +
            "so it installs and runs on this phone. A Bluetooth controller works best: most OUYA games were made for one.", 14f, Ui.TEXT_DIM))
        else if (games.isEmpty()) grid.addView(Ui.text(this, "No games match \"$filter\".", 14f, Ui.TEXT_DIM))
    }

    /** A game's OUYA tile art (or its TV banner) in a rounded frame of the OUYA tile's shape, else its icon. */
    private fun androidCover(g: RelicLibrary.Game, radius: Float): FrameLayout {
        val frame = object : FrameLayout(this) {
            override fun onMeasure(w: Int, h: Int) {
                val width = MeasureSpec.getSize(w)
                super.onMeasure(w, MeasureSpec.makeMeasureSpec(width * 412 / 732, MeasureSpec.EXACTLY))
            }
        }
        frame.background = GradientDrawable(GradientDrawable.Orientation.TL_BR, intArrayOf(Ui.PANEL_HI, Ui.PANEL)).apply {
            cornerRadius = Ui.dp(this@MainActivity, radius)
        }
        frame.outlineProvider = object : ViewOutlineProvider() {
            override fun getOutline(v: View, o: Outline) = o.setRoundRect(0, 0, v.width, v.height, Ui.dp(this@MainActivity, radius))
        }
        frame.clipToOutline = true
        if (g.tile != null) frame.addView(ImageView(this).apply { setImageDrawable(g.tile); scaleType = ImageView.ScaleType.CENTER_CROP },
            FrameLayout.LayoutParams(-1, -1))
        else frame.addView(ImageView(this).apply { setImageDrawable(g.icon); scaleType = ImageView.ScaleType.FIT_CENTER },
            FrameLayout.LayoutParams(-1, -1).apply { val m = dp(18f); setMargins(m, m, m, m) })
        return frame
    }

    private fun androidTile(g: RelicLibrary.Game): View {
        val t = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            isClickable = true
            setOnClickListener { showAndroidSheet(g) }
            setOnLongClickListener { showAndroidSheet(g); true }
        }
        val c = androidCover(g, 14f)
        c.addView(Ui.text(this, "Ready", 11f, Ui.GOOD, bold = true).apply {
            background = Ui.panel(this@MainActivity, 10f, Color.argb(200, 8, 12, 26), Ui.GOOD)
            setPadding(dp(8f), dp(3f), dp(8f), dp(3f))
        }, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.START).apply { setMargins(dp(8f), dp(8f), 0, 0) })
        t.addView(c, LinearLayout.LayoutParams(-1, -2))
        t.addView(Ui.text(this, g.label.toString(), 14f, Ui.TEXT, bold = true).apply {
            maxLines = 1; ellipsize = TextUtils.TruncateAt.END; setPadding(dp(2f), dp(8f), 0, 0)
        })
        t.addView(Ui.text(this, "OUYA / Android · Ready to play", 12f, Ui.TEXT_DIM).apply {
            maxLines = 1; ellipsize = TextUtils.TruncateAt.END; setPadding(dp(2f), dp(2f), 0, 0)
        })
        return t
    }

    /** A game's page: Play, then its options (saves, logs, OBB data, the GameMaker engine, removing it). */
    private fun showAndroidSheet(g: RelicLibrary.Game) {
        sheet?.dismiss()
        val p = sheetPanel()
        val d = bottomSheet(ScrollView(this).apply { addView(p) })
        val head = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        head.addView(androidCover(g, 10f), LinearLayout.LayoutParams(dp(124f), -2))
        val info = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(dp(16f), dp(4f), dp(4f), 0) }
        info.addView(Ui.text(this, g.label.toString(), 19f, Ui.TEXT, bold = true))
        info.addView(Ui.text(this, "OUYA / Android · ${g.pkg}", 13f, Ui.TEXT_DIM).apply { setPadding(0, dp(4f), 0, 0); maxLines = 2; ellipsize = TextUtils.TruncateAt.END })
        info.addView(LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(12f), 0, 0)
            addView(Ui.icon(this@MainActivity, R.drawable.ic_check_circle, Ui.GOOD, 18f))
            addView(Ui.text(this@MainActivity, "Ready to play", 14f, Ui.GOOD, bold = true).apply { setPadding(dp(6f), 0, 0, 0) })
        })
        head.addView(info, LinearLayout.LayoutParams(0, -2, 1f))
        head.addView(Ui.iconButton(this, R.drawable.ic_close, Ui.TEXT_DIM) { d.dismiss() })
        p.addView(head)

        val gap = { LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(12f) } }
        p.addView(Ui.button(this, "Play", R.drawable.ic_play, true) { d.dismiss(); relic.launch(g) },
            LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(20f) })
        if (g.apk != null) {   // kept and run inside PocketKiln: not an installed app, so none of the options for those
            p.addView(Ui.text(this, "Runs inside PocketKiln: this phone can't install 32-bit games.", 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(8f), dp(4f), 0) })
            p.addView(Ui.text(this, "This game", 13f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(20f), 0, 0) })
            if (relic.hasAchievements(g)) p.addView(Ui.button(this, "Achievements", R.drawable.ic_info, false) { d.dismiss(); relic.showAchievements(g) }, gap())
            p.addView(Ui.button(this, "Game log", R.drawable.ic_report, false) { d.dismiss(); relic.openGlobalLog() }, gap())
            p.addView(Ui.button(this, "Remove", R.drawable.ic_close, false) { d.dismiss(); relic.uninstall(g) }, gap())
            sheet = d
            d.show()
            return
        }
        p.addView(Ui.text(this, "Saves", 13f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(20f), 0, 0) })
        p.addView(Ui.button(this, "Back up saves", R.drawable.ic_download, false) { d.dismiss(); relic.backupSaves(g) }, gap())
        p.addView(Ui.button(this, "Restore saves", R.drawable.ic_folder, false) { d.dismiss(); relic.restoreSaves(g) }, gap())
        p.addView(Ui.button(this, "Add OBB data file (Shizuku)", R.drawable.ic_add, false) { d.dismiss(); relic.pickObb(g) }, gap())
        p.addView(Ui.text(this, "Problems", 13f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(20f), 0, 0) })
        p.addView(Ui.button(this, "Save game log", R.drawable.ic_share, false) { d.dismiss(); relic.saveLog(g) }, gap())
        p.addView(Ui.button(this, "Capture log", R.drawable.ic_report, false) { d.dismiss(); relic.captureLog(g) }, gap())
        p.addView(Ui.button(this, "Report a problem", R.drawable.ic_report, false) { d.dismiss(); relic.report(g) }, gap())
        p.addView(Ui.text(this, "GameMaker engine (beta)", 13f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(20f), 0, 0) })
        p.addView(Ui.text(this, "Runs a GameMaker game's 32-bit engine inside PocketKiln, with touch controls, instead of the installed copy.",
            12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(4f), dp(4f), 0) })
        p.addView(Ui.button(this, "Play with GameMaker engine", R.drawable.ic_play, false) { d.dismiss(); relic.playWithEngine(g) }, gap())
        p.addView(Ui.button(this, "Engine test (developer)", R.drawable.ic_build, false) { d.dismiss(); relic.engineTest(g) }, gap())
        p.addView(Ui.text(this, "This game", 13f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(20f), 0, 0) })
        p.addView(Ui.button(this, "App info", R.drawable.ic_info, false) { d.dismiss(); relic.appInfo(g) }, gap())
        p.addView(Ui.button(this, "Uninstall", R.drawable.ic_close, false) { d.dismiss(); relic.uninstall(g) }, gap())
        sheet = d
        d.show()
    }

    /** What RelicLibrary shows on this screen: the busy line, and the build screen while a game is converted. */
    private val relicHost = object : RelicLibrary.Host {
        override fun refresh() { if (androidGames) refreshLibrary() }
        override fun busy(message: String?) { if (message == null) setIdle() else setBusy(message) }
        override fun converting(step: String, percent: Int) {
            val screen = convertScreen ?: BuildScreen(this@MainActivity, "OUYA / Android game", "OUYA / Android (32-bit)",
                onPause = {}, onPlay = { convertPackage?.let { pkg -> relic.find(pkg)?.let { relic.launch(it) } } },
                onShareLog = { LogReport.share(this@MainActivity, io) }, conversion = true).also {
                    convertScreen = it
                    convertStarted = System.currentTimeMillis()
                    convertPackage = null
                    it.setOnDismissListener { _ -> convertScreen = null }
                    it.show()
                }
            screen.update(step, percent)
        }
        override fun conversionEnded(packageName: String?, error: String?) {
            val screen = convertScreen
            if (error != null) { screen?.failed(error) ?: Toast.makeText(this@MainActivity, error, Toast.LENGTH_LONG).show(); return }
            convertPackage = packageName
            screen?.update("Waiting for Android to install it: confirm the install prompt", 97)
            relicInstallChanged()
        }
    }

    /** After an install (or on coming back): whether the converted game being added is installed now. */
    private fun relicInstallChanged() {
        val screen = convertScreen ?: return
        val pkg = convertPackage ?: return
        if (relic.installedSince(pkg, convertStarted)) {
            convertPackage = pkg
            screen.finished("Installed on this phone. It's in the OUYA / Android library.")
            if (androidGames) refreshLibrary()
        }
    }

    // ---------------------------------------------------------------- game sheet

    private fun bottomSheet(content: View): Dialog {
        val d = Dialog(this)
        d.setContentView(content)
        // Newer Android draws a sheet behind the navigation bar, which covered the last rows of a long sheet with no way
        // to scroll them into view: the panel is padded by the bar's height, so everything ends above it.
        val panel = (content as? ScrollView)?.getChildAt(0) ?: content
        val ownBottom = panel.paddingBottom
        content.setOnApplyWindowInsetsListener { _, insets ->
            val bars = if (android.os.Build.VERSION.SDK_INT >= 30)
                insets.getInsets(android.view.WindowInsets.Type.systemBars() or android.view.WindowInsets.Type.displayCutout()).bottom
            else @Suppress("DEPRECATION") insets.systemWindowInsetBottom
            panel.setPadding(panel.paddingLeft, panel.paddingTop, panel.paddingRight, ownBottom + bars)
            insets
        }
        d.window?.apply {
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            setLayout(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
            setGravity(Gravity.BOTTOM)
            setDimAmount(0.6f)
        }
        return d
    }

    private fun sheetPanel() = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        background = GradientDrawable().apply {
            setColor(Ui.PANEL)
            val r = Ui.dp(this@MainActivity, 24f)
            cornerRadii = floatArrayOf(r, r, r, r, 0f, 0f, 0f, 0f)
            setStroke(dp(1f), Ui.STROKE)
        }
        setPadding(dp(20f), dp(12f), dp(20f), dp(28f))
        // grab handle
        addView(View(this@MainActivity).apply { background = Ui.panel(this@MainActivity, 3f, Ui.STROKE, Ui.STROKE) },
            LinearLayout.LayoutParams(dp(40f), dp(5f)).apply { gravity = Gravity.CENTER_HORIZONTAL; bottomMargin = dp(12f) })
    }

    private fun showSheet(cfg: GameConfig) {
        sheet?.dismiss()
        val s = state(cfg)
        val p = sheetPanel()
        val d = bottomSheet(ScrollView(this).apply { addView(p) })

        val head = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        head.addView(cover(cfg, 10f), LinearLayout.LayoutParams(dp(76f), -2))
        val info = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(dp(16f), dp(4f), dp(4f), 0) }
        info.addView(Ui.text(this, name(cfg), 19f, Ui.TEXT, bold = true))
        info.addView(Ui.text(this, "${edition(cfg)} · ${platformName(cfg)}", 13f, Ui.TEXT_DIM).apply { setPadding(0, dp(4f), 0, 0) })
        val (statusIcon, statusColor) = when (s) {
            State.READY -> R.drawable.ic_check_circle to Ui.GOOD
            State.BUILD -> R.drawable.ic_check_circle to Ui.ACCENT
            State.REBUILD -> R.drawable.ic_warning to Ui.WARN
            State.NOT_ADDED -> R.drawable.ic_info to Ui.TEXT_DIM
            State.BUILDING -> R.drawable.ic_build to Ui.ACCENT
            State.PAUSED -> R.drawable.ic_warning to Ui.WARN
        }
        info.addView(LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(12f), 0, 0)
            addView(Ui.icon(this@MainActivity, statusIcon, statusColor, 18f))
            addView(Ui.text(this@MainActivity, stateText(s), 14f, statusColor, bold = true).apply { setPadding(dp(6f), 0, 0, 0) })
        })
        if (s == State.REBUILD) info.addView(Ui.text(this, "PocketKiln was updated in a way that needs the game building again.", 12f, Ui.TEXT_DIM).apply {
            setPadding(0, dp(6f), 0, 0)
        })
        if (cfg.isIphone && s != State.NOT_ADDED) {
            val sha = getSharedPreferences(PREFS, MODE_PRIVATE).getString("sha1_${cfg.id}", cfg.sha1)
            if (sha != cfg.sha1) info.addView(Ui.text(this, "Your copy is a different version from the one tested. It may still work.", 12f, Ui.TEXT_DIM).apply {
                setPadding(0, dp(6f), 0, 0)
            })
        }
        head.addView(info, LinearLayout.LayoutParams(0, -2, 1f))
        head.addView(Ui.iconButton(this, R.drawable.ic_close, Ui.TEXT_DIM) { d.dismiss() })
        p.addView(head)
        if (cfg.tried) p.addView(Ui.text(this, "Trying it: PocketKiln hasn't been set up for this game. It's made with ${cfg.engine.ifEmpty { "an engine PocketKiln knows" }}, " +
            "so it's built with that recompiler; it may not build, start or play properly. Share the log after building or playing, " +
            "to show what works and what's missing.", 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(14f), dp(4f), 0) })

        // a game and its expansions: a switch between them (each is built and played on its own)
        val vs = variants(cfg)
        if (vs.size > 1) {
            val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
            vs.forEachIndexed { i, v ->
                val on = v.id == cfg.id
                row.addView(Ui.text(this, v.variantName.ifEmpty { v.title }, 14f, if (on) Ui.ACCENT else Ui.TEXT_DIM, bold = on).apply {
                    gravity = Gravity.CENTER
                    maxLines = 1; ellipsize = TextUtils.TruncateAt.END
                    background = Ui.panel(this@MainActivity, 12f, if (on) Ui.PANEL_HI else Ui.PANEL, if (on) Ui.ACCENT else Ui.STROKE)
                    setPadding(dp(10f), dp(10f), dp(10f), dp(10f))
                    isClickable = true
                    setOnClickListener {
                        if (on) return@setOnClickListener
                        getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("variant_${vs[0].id}", v.id).apply()
                        refreshLibrary()
                        showSheet(v)
                    }
                }, LinearLayout.LayoutParams(0, -2, 1f).apply { if (i < vs.size - 1) rightMargin = dp(10f) })
            }
            p.addView(row, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(18f) })
        }

        val gap = { LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(12f) } }
        val first = LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(20f) }
        when (s) {
            State.NOT_ADDED -> {
                p.addView(Ui.button(this, if (cfg.isIphone) "Add .ipa" else if (cfg.isJ2me) "Add .jar" else if (cfg.isXna) "Add Game File" else "Add Game Folder", R.drawable.ic_folder, true) {
                    d.dismiss(); pickGame(cfg.isIphone, cfg.isJ2me, cfg.isXna, cfg.isElectron)
                }, first)
                // a game that's on Steam: straight from the player's own Steam account
                if (cfg.steamApp != 0 && !cfg.isIphone) {
                    p.addView(Ui.button(this, "Download from Steam", R.drawable.ic_download, false) {
                        d.dismiss(); downloadFromSteam(cfg)
                    }, gap())
                    p.addView(Ui.text(this, if (SteamAccount.accountName(this) != null) "Downloads it from your Steam account (${SteamAccount.accountName(this)}), which must own it."
                        else "Sign in to your Steam account first (it must own the game).", 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(8f), dp(4f), 0) })
                }
            }
            State.BUILD, State.REBUILD -> {
                p.addView(Ui.button(this, if (s == State.REBUILD) "Rebuild Game" else "Build Game", R.drawable.ic_build, true) {
                    d.dismiss(); startBuild(cfg)
                }, first)
                p.addView(Ui.text(this, "Turns your copy into native code for this phone. It takes several minutes, only needs doing once, and your phone will likely get warm while it builds.",
                    12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(8f), dp(4f), 0) })
            }
            State.READY -> {
                p.addView(Ui.button(this, "Play", R.drawable.ic_play, true) { d.dismiss(); play(cfg) }, first)
                p.addView(Ui.button(this, "Add to Home Screen", R.drawable.ic_add, false) { pinShortcut(cfg) }, gap())
                if (!cfg.isIphone && !cfg.isConsole && (!cfg.isPlayerGame || cfg.isXna)) {
                    val (profiles, active) = ControlProfiles.load(this, cfg.id)
                    p.addView(Ui.button(this, if (profiles.size > 1) "Controls: $active" else "Control Profiles", R.drawable.ic_build, false) {
                        ControlsMenu(this, cfg.id, cfg.title, controlsHost).show()
                    }, gap())
                }
                if (GameBuilder.canImprove(gameDir(cfg.id), cfg)) {
                    p.addView(Ui.text(this, "This version of PocketKiln compiles games better than the one that built this game. " +
                        "Rebuilding is optional: the game still plays as it is. Parts that come out the same are kept, so it can be quick.",
                        12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(12f), dp(4f), 0) })
                    p.addView(Ui.button(this, "Rebuild for Improvements", R.drawable.ic_build, false) {
                        if (BuildManager.busy) { busyAlert(); return@button }
                        d.dismiss(); startBuild(cfg)
                    }, gap())
                }
            }
            State.BUILDING -> {
                p.addView(Ui.button(this, "View Build", R.drawable.ic_build, true) { d.dismiss(); showBuildScreen(cfg) }, first)
                p.addView(Ui.text(this, "Building in the background (${BuildManager.current?.pct ?: 0}%). The notification shows how it's going.",
                    12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(8f), dp(4f), 0) })
            }
            State.PAUSED -> {
                p.addView(Ui.button(this, "Resume Build", R.drawable.ic_build, true) { d.dismiss(); startBuild(cfg) }, first)
                p.addView(Ui.text(this, "Stopped at ${GameBuilder.unfinished(this, cfg.id) ?: 0}%. The parts already compiled are kept, so it carries on from there.",
                    12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(8f), dp(4f), 0) })
                if (gameLibrary(cfg) != null) p.addView(Ui.button(this, "Play (earlier build)", R.drawable.ic_play, false) { d.dismiss(); play(cfg) }, gap())
            }
        }
        // start again without anything kept from earlier builds, in case a kept file is ever to blame for a problem
        if (!cfg.isPlayerGame && s != State.NOT_ADDED && s != State.BUILDING && (GameBuilder.hasKeptFiles(this, cfg.id) || s == State.READY)) {
            p.addView(Ui.button(this, "Clean Rebuild", R.drawable.ic_build, false) {
                AlertDialog.Builder(this).setTitle("Clean rebuild?")
                    .setMessage("This throws away the compiled parts kept from earlier builds and builds the whole game again from scratch. " +
                        "It takes as long as the first build. Only needed if something seems wrong with the game.")
                    .setPositiveButton("Rebuild") { _, _ ->
                        if (BuildManager.busy) { busyAlert(); return@setPositiveButton }
                        d.dismiss(); GameBuilder.clean(this, cfg.id); startBuild(cfg)
                    }
                    .setNegativeButton("Cancel", null).show()
            }, gap())
        }
        if (s != State.NOT_ADDED) p.addView(Ui.button(this, if (cfg.isIphone) "Change .ipa" else if (cfg.isJ2me) "Change .jar" else if (cfg.isXna) "Change Game File" else "Change Game Folder", R.drawable.ic_folder, false) {
            d.dismiss(); pickGame(cfg.isIphone, cfg.isJ2me, cfg.isXna, cfg.isElectron)
        }, gap())

        if (s != State.NOT_ADDED) {
            val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
            if (cfg.achievements.isNotEmpty()) {
                val save = File(gameDir(cfg.id), "save")
                row.addView(Ui.button(this, "${Achievements.unlocked(save).size}/${cfg.achievements.size}", R.drawable.ic_star, false) {
                    Achievements.showList(this, cfg, save) { refreshLibrary() }
                }, LinearLayout.LayoutParams(0, -2, 1f).apply { rightMargin = dp(12f) })
            }
            val report = File(gameDir(cfg.id), "report.json")
            if (report.exists()) row.addView(Ui.button(this, "Report", R.drawable.ic_report, false) { showReport(cfg, report.readText()) },
                LinearLayout.LayoutParams(0, -2, 1f))
            if (row.childCount > 0) p.addView(row, gap())
            if (savesMovable(cfg)) {
                val saves = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
                saves.addView(Ui.button(this, "Back Up Saves", R.drawable.ic_share, false) { pickSaveBackup(cfg) },
                    LinearLayout.LayoutParams(0, -2, 1f).apply { rightMargin = dp(12f) })
                saves.addView(Ui.button(this, "Import Saves", R.drawable.ic_download, false) { d.dismiss(); pickSaveImport(cfg) },
                    LinearLayout.LayoutParams(0, -2, 1f))
                p.addView(saves, gap())
            }
        }
        // a game being tried: its log (the last build's and the last run's), and taking it out again
        if (cfg.tried) {
            p.addView(Ui.button(this, "Share Log", R.drawable.ic_report, false) { LogReport.share(this, io) }, gap())
            p.addView(Ui.text(this, "The log has the last build and the last time a game was played: share it straight after the one you want to show.",
                12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(8f), dp(4f), 0) })
            p.addView(Ui.button(this, "Stop Trying It", R.drawable.ic_close, false) {
                AlertDialog.Builder(this).setTitle("Stop trying ${name(cfg)}?")
                    .setMessage("This takes it out of the library and deletes its build. The game's own folder is left as it is.")
                    .setPositiveButton("Remove") { _, _ -> d.dismiss(); removeTried(cfg) }
                    .setNegativeButton("Cancel", null).show()
            }, gap())
        }

        // mods: each switched on and off here; off puts the game's original files back
        val folder = gameFolder(cfg)
        if (!cfg.fromFile && !cfg.isConsole && !cfg.isPlayerGame && s != State.NOT_ADDED && folder != null) {
            p.addView(Ui.text(this, "MODS", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            val mods = Mods.list(filesDir, cfg, folder)
            if (mods.isEmpty()) p.addView(Ui.text(this, "No mods yet. Add one from its .zip, .7z or folder.", 13f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(4f), dp(4f), dp(4f)) })
            for (m in mods) p.addView(LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(toggle(m.name + if (m.folder != null) " (own folder)" else "", m.on) { v ->
                    d.dismiss(); switchMod(cfg, m.name, v)
                }, LinearLayout.LayoutParams(0, -2, 1f))
                addView(Ui.iconButton(this@MainActivity, R.drawable.ic_close, Ui.TEXT_DIM) {
                    AlertDialog.Builder(this@MainActivity).setTitle("Remove ${m.name}?")
                        .setMessage(if (m.folder != null) "This deletes its folder (${m.folder}) from the game folder." else "It's switched off first, putting the original files back.")
                        .setPositiveButton("Remove") { _, _ ->
                            d.dismiss()
                            setBusy("Removing ${m.name}…")
                            io.execute {
                                val msg = runCatching { Mods.remove(filesDir, cfg, folder, m.name) }.getOrElse { it.message }
                                ui.post { setIdle(); msg?.let { t -> AlertDialog.Builder(this@MainActivity).setMessage(t).setPositiveButton("OK", null).show() }; showSheet(cfg) }
                            }
                        }.setNegativeButton("Cancel", null).show()
                })
            })
            p.addView(Ui.button(this, "Add Mod", R.drawable.ic_folder, false) { d.dismiss(); pickMod(cfg) }, gap())
            if (mods.any { it.on }) p.addView(Ui.text(this, "Mods take effect the next time the game starts. Switching one off puts the original files back.", 12f, Ui.TEXT_DIM).apply {
                setPadding(dp(4f), dp(8f), dp(4f), 0)
            })
        }

        // how it's played on the phone
        if (cfg.controls.isNotEmpty()) {
            p.addView(Ui.text(this, "CONTROLS", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            for ((what, does) in cfg.controls) p.addView(LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                setPadding(dp(4f), dp(6f), dp(4f), dp(6f))
                addView(Ui.text(this@MainActivity, what, 14f, Ui.TEXT, bold = true), LinearLayout.LayoutParams(0, -2, 0.42f))
                addView(Ui.text(this@MainActivity, does, 14f, Ui.TEXT_DIM).apply { setPadding(dp(12f), 0, 0, 0) },
                    LinearLayout.LayoutParams(0, -2, 0.58f))
            })
        }

        // Vita games: texture mods (VitaTextures.kt): textures out as PNGs, changed ones back in, in the player in place of the game's
        val vitaFolder = if (cfg.isVita) gameFolder(cfg) else null
        if (s == State.READY && vitaFolder != null) {
            p.addView(Ui.text(this, "TEXTURE MODS", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            p.addView(Ui.text(this, "Extract saves the game's textures as PNGs in ${vitaFolder.name}/${VitaTextures.MODS}/textures. Edit any of them " +
                "(keep the same size), then Build Texture Mod. The game uses the changed ones the next time it starts.", 12f, Ui.TEXT_DIM).apply {
                setPadding(dp(4f), 0, dp(4f), dp(6f))
            })
            p.addView(Ui.button(this, "Extract Textures", R.drawable.ic_download, false) {
                val input = android.widget.EditText(this).apply { hint = "e.g. character_select, MAR_SK_02_B, VNK2 (blank: everything)"; setSingleLine() }
                AlertDialog.Builder(this).setTitle("Extract which textures?")
                    .setMessage("Only models and screens whose path has this in it (character_select is the character select screen). Everything is around 16,000 pictures and several GB.")
                    .setView(input)
                    .setPositiveButton("Extract") { _, _ ->
                        val filter = input.text.toString()
                        d.dismiss()
                        setBusy("Extracting textures…")
                        io.execute {
                            val r = runCatching { VitaTextures.extract(vitaFolder, filter) { n, t -> ui.post { setBusy("Extracting textures… $n of $t models") } } }
                            ui.post {
                                setIdle()
                                AlertDialog.Builder(this).setTitle("Textures")
                                    .setMessage(r.fold({ "${it.done} textures saved in ${vitaFolder.name}/${VitaTextures.MODS}/textures" +
                                        (if (it.skipped > 0) " (${it.skipped} in formats it can't do yet were left out)." else ".") +
                                        (if (it.note.isNotEmpty()) "\n\n${it.note}" else "") },
                                        { "Couldn't extract: ${it.message}" }))
                                    .setPositiveButton("OK", null).show()
                            }
                        }
                    }.setNegativeButton("Cancel", null).show()
            }, gap())
            p.addView(Ui.button(this, "Build Texture Mod", R.drawable.ic_build, false) {
                d.dismiss()
                setBusy("Building the texture mod…")
                io.execute {
                    val r = runCatching { VitaTextures.build(vitaFolder) { n, t -> ui.post { setBusy("Building the texture mod… $n of $t files") } } }
                    ui.post {
                        setIdle()
                        AlertDialog.Builder(this).setTitle("Texture mod")
                            .setMessage(r.fold({ (if (it.done == 0 && it.note.isEmpty()) "No changed textures found." else "${it.done} changed textures are in the mod.") +
                                (if (it.skipped > 0) "\n\n${it.skipped} left out:\n${it.note}" else if (it.note.isNotEmpty() && it.done == 0) "\n\n${it.note}" else "") },
                                { "Couldn't build it: ${it.message}" }))
                            .setPositiveButton("OK", null).show()
                    }
                }
            }, gap())
            if (VitaTextures.active(vitaFolder)) p.addView(Ui.button(this, "Remove Texture Mod", R.drawable.ic_close, false) {
                AlertDialog.Builder(this).setTitle("Remove the texture mod?")
                    .setMessage("The game goes back to its own textures. Your edited PNGs are kept.")
                    .setPositiveButton("Remove") { _, _ -> VitaTextures.remove(vitaFolder); d.dismiss(); showSheet(cfg) }
                    .setNegativeButton("Cancel", null).show()
            }, gap())
        }
        // Vita games: downloadable content (VitaDlc.kt), from a .zip with the decrypted item folders
        if (s == State.READY && cfg.isVita) {
            p.addView(Ui.text(this, "DOWNLOADABLE CONTENT", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            val items = VitaDlc.list(saveDir(cfg))
            p.addView(Ui.text(this, if (items.isEmpty()) "None added. Add a .zip with the DLC's decrypted folders (named like 00DLC00200000000, each with its sce_sys folder)."
                else "The game sees these the next time it starts:", 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
            for (it in items) {
                p.addView(Ui.button(this, "${it.title}  (${it.dir})", R.drawable.ic_close, false) {
                    AlertDialog.Builder(this).setTitle("Remove ${it.title}?")
                        .setMessage("The game won't see this DLC any more. Anything you unlocked with it may go missing from your save.")
                        .setPositiveButton("Remove") { _, _ -> VitaDlc.remove(saveDir(cfg), it.dir); d.dismiss(); showSheet(cfg) }
                        .setNegativeButton("Cancel", null).show()
                }, gap())
            }
            p.addView(Ui.button(this, "Add DLC (.zip)", R.drawable.ic_download, false) {
                dlcTarget = cfg
                d.dismiss()
                startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_VITA_DLC)
            }, gap())
        }
        // Vita games: which of the two renderers draws them
        if (s == State.READY && cfg.isVita) {
            val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
            p.addView(Ui.text(this, "GRAPHICS", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            p.addView(toggle("Use Vulkan (instead of OpenGL)", prefs.getBoolean("vulkan_${cfg.id}", false)) {
                prefs.edit().putBoolean("vulkan_${cfg.id}", it).apply()
            })
            p.addView(Ui.text(this, "A second renderer, newer than OpenGL. It takes effect the next time the game starts, and builds its shaders again the first time.", 12f, Ui.TEXT_DIM).apply {
                setPadding(dp(4f), 0, dp(4f), dp(6f))
            })
        }
        // iPhone games: textures enlarged with xBRZ, and (OpenGL ES 2 games) drawing at a higher resolution
        if (s == State.READY && cfg.isIphone) {
            val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
            p.addView(Ui.text(this, "GRAPHICS", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            val texNames = listOf("Off", "2x (xBRZ)", "3x (xBRZ)", "4x (xBRZ)")
            val curTex = prefs.getInt("ios_tex_upscale_${cfg.id}", 1).coerceIn(1, 4)
            p.addView(Ui.button(this, "Texture upscaling: ${texNames[curTex - 1]}", R.drawable.ic_build, false) {
                AlertDialog.Builder(this).setTitle("Texture upscaling")
                    .setSingleChoiceItems(texNames.toTypedArray(), curTex - 1) { dd, which ->
                        prefs.edit().putInt("ios_tex_upscale_${cfg.id}", which + 1).apply()
                        dd.dismiss(); d.dismiss(); showSheet(cfg)
                    }.setNegativeButton("Cancel", null).show()
            }, gap())
            p.addView(Ui.text(this, "The game's pictures are enlarged with xBRZ when it loads them (as emulators do), so edges and " +
                "curves stay smooth instead of blocky. Needs more memory; 2x is usually enough. Takes effect the next time the game starts.",
                12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
            val resNames = listOf("Original", "2x", "3x", "4x")
            val curRes = prefs.getInt("ios_render_scale_${cfg.id}", 1).coerceIn(1, 4)
            p.addView(Ui.button(this, "Render resolution: ${resNames[curRes - 1]}", R.drawable.ic_build, false) {
                AlertDialog.Builder(this).setTitle("Render resolution")
                    .setSingleChoiceItems(resNames.toTypedArray(), curRes - 1) { dd, which ->
                        prefs.edit().putInt("ios_render_scale_${cfg.id}", which + 1).apply()
                        dd.dismiss(); d.dismiss(); showSheet(cfg)
                    }.setNegativeButton("Cancel", null).show()
            }, gap())
            p.addView(Ui.text(this, "The game draws its 3D at this many times the iPhone's resolution, then it's fitted to your screen: " +
                "sharper edges and finer detail, at a cost in speed. Only for games made for OpenGL ES 2 (newer ones, such as " +
                "Gangstar Vegas); older games keep the original. Takes effect the next time the game starts.",
                12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
        }
        // a game with a server of its own (Cube World): build it once, then start and stop it for friends to join
        if (s == State.READY && cfg.hasServer) {
            val scfg = cfg.serverConfig()!!
            p.addView(Ui.text(this, "SERVER", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            val built = GameBuilder.builtFor(gameDir(scfg.id), scfg) != null
            val up = ServerService.running(this)?.first == cfg.id
            when {
                !built -> p.addView(Ui.button(this, "Build the server", R.drawable.ic_build, false) {
                    d.dismiss(); startServerBuild(cfg)
                }, gap())
                up -> p.addView(Ui.button(this, "Stop the server", R.drawable.ic_build, false) {
                    startService(Intent(this, ServerService::class.java).setAction(ServerService.ACTION_STOP))
                    d.dismiss(); ui.postDelayed({ showSheet(cfg) }, 600)
                }, gap())
                else -> p.addView(Ui.button(this, "Start the server", R.drawable.ic_build, false) {
                    startServer(cfg); d.dismiss(); ui.postDelayed({ showSheet(cfg) }, 800)
                }, gap())
            }
            val where = ServerService.addresses(this)
            p.addView(Ui.text(this, (if (!built) "The game's own server, built once (like the game) so you can host games for friends. " else "") +
                "While it runs (with a notification you can stop it from), play the game and use Connect to Server with 127.0.0.1. " +
                "Friends on the same Wi-Fi connect to " + (where.firstOrNull { "Wi-Fi" in it }?.substringBefore(" ") ?: "this phone's Wi-Fi address") +
                ". For friends anywhere else, install a private network app such as Tailscale or ZeroTier on both sides and give them " +
                "this phone's address on it" + (where.firstOrNull { "private network" in it }?.let { " (${it.substringBefore(" ")})" } ?: "") +
                ". Mobile data alone can't be reached by others.", 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
        }
        // J2ME games: how the pictures are enlarged
        if (s == State.READY && cfg.isJ2me) {
            val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
            p.addView(Ui.text(this, "GRAPHICS", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            val filters = listOf("Off (original pixels)", "Scale2x / Scale3x", "xBRZ", "HQx", "Smooth (bilinear)")
            val curFilter = j2meFilter(prefs, cfg.id)
            p.addView(Ui.button(this, "Upscaling filter: ${filters[curFilter]}", R.drawable.ic_build, false) {
                AlertDialog.Builder(this).setTitle("Upscaling filter")
                    .setSingleChoiceItems(filters.toTypedArray(), curFilter) { dd, which ->
                        prefs.edit().putInt("j2me_filter_${cfg.id}", which).apply()
                        dd.dismiss(); d.dismiss(); showSheet(cfg)
                    }.setNegativeButton("Cancel", null).show()
            }, gap())
            p.addView(Ui.text(this, "The game is drawn several times bigger, with text and lines sharp at full detail; the filter is how its " +
                "pictures are enlarged. Scale2x / Scale3x rounds off staircase edges; xBRZ gives smooth curves and clean diagonals " +
                "(as in PPSSPP and RetroArch); HQx blends edges more softly; Smooth blurs like a scaled photo; Off keeps the original " +
                "pixels. Takes effect the next time the game starts.", 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
            p.addView(toggle("Landscape", prefs.getBoolean("j2me_landscape_${cfg.id}", cfg.j2meLandscape)) {
                prefs.edit().putBoolean("j2me_landscape_${cfg.id}", it).apply()
            })
            p.addView(Ui.text(this, "Off, the game plays upright like the phone it was made for: its screen across the top, as big as fits, and " +
                "the controls below. On, it plays sideways, with the screen in the middle and the controls either side.",
                12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
        }
        // PC games: OpenGL ES (PocketKiln's own Direct3D) or DXVK (Direct3D 11, or Direct3D 9 for 32-bit games, on Vulkan),
        // and which Vulkan driver
        if (s == State.READY && (cfg.isWin64 || cfg.isWin32)) {
            val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
            p.addView(Ui.text(this, "GRAPHICS", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            val choices = listOf("auto", "opengl", "dxvk")
            val auto = if (autoDxvk(cfg)) "DXVK" else "OpenGL ES"
            val labels = listOf("Auto ($auto)", "OpenGL ES", "DXVK (Vulkan)")
            val cur = prefs.getString("renderer_${cfg.id}", "auto") ?: "auto"
            p.addView(Ui.button(this, "Renderer: ${labels[choices.indexOf(cur).coerceAtLeast(0)]}", R.drawable.ic_build, false) {
                AlertDialog.Builder(this).setTitle("Renderer")
                    .setSingleChoiceItems(labels.toTypedArray(), choices.indexOf(cur).coerceAtLeast(0)) { dd, which ->
                        prefs.edit().putString("renderer_${cfg.id}", choices[which]).apply()
                        dd.dismiss(); d.dismiss(); showSheet(cfg)
                    }.setNegativeButton("Cancel", null).show()
            }, gap())
            p.addView(Ui.text(this, "Auto picks DXVK for demanding 3D games and OpenGL ES for lighter ones. DXVK runs " +
                (if (cfg.isWin64) "Direct3D 11" else "Direct3D 9 (32-bit games drawing with an older Direct3D keep OpenGL ES)") + " on " +
                "Vulkan, and needs a driver with the features it uses: if the phone's own driver lacks them, the game uses OpenGL ES " +
                "and says so in its log. A Turnip driver (such as PocketTurnip) usually has them." +
                (if (!Gpu.dxvkLikely) " This phone has a ${Gpu.kind.label} GPU, whose Vulkan driver has no BC (DXT) compressed textures, " +
                    "which DXVK needs for nearly every PC game: Auto uses OpenGL ES, which decodes them itself, unless a Vulkan driver is picked below." else ""),
                12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
            // custom drivers: Turnip or Qualcomm's own on Adreno, MaliSX2 (a Mesa-based driver on Arm's kernel driver) on Mali
            run {
            val drivers = VulkanDriver.list(this)
            val using = VulkanDriver.forGame(this, prefs, cfg.id)
            p.addView(Ui.button(this, "Vulkan driver: ${using?.label ?: "the phone's own"}", R.drawable.ic_build, false) {
                val labels = listOf("The phone's own driver") + drivers.map { it.label }
                val at = if (using == null) 0 else drivers.indexOfFirst { it.id == using.id } + 1
                AlertDialog.Builder(this).setTitle("Vulkan driver for DXVK")
                    .setSingleChoiceItems(labels.toTypedArray(), at) { dd, which ->
                        prefs.edit().putString("vkdrv_${cfg.id}", if (which == 0) "" else drivers[which - 1].id).apply()
                        dd.dismiss(); d.dismiss(); showSheet(cfg)
                    }.setNegativeButton("Cancel", null).show()
            }, gap())
            p.addView(Ui.button(this, "Add a Vulkan driver (.zip or .so)", R.drawable.ic_download, false) {
                driverTarget = cfg
                d.dismiss()
                startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_VK_DRIVER)
            }, gap())
            if (drivers.isNotEmpty()) {
                p.addView(Ui.button(this, "Remove a Vulkan driver", R.drawable.ic_close, false) {
                    AlertDialog.Builder(this).setTitle("Remove a Vulkan driver")
                        .setItems(drivers.map { it.label }.toTypedArray()) { _, which ->
                            VulkanDriver.remove(this, drivers[which].id); d.dismiss(); showSheet(cfg)
                        }.setNegativeButton("Cancel", null).show()
                }, gap())
            }
            p.addView(Ui.text(this, "Drivers are shared by all games, and each game picks its own. Turnip builds (such as PocketTurnip) " +
                "and Qualcomm's own Adreno drivers work, in the driver package format emulators use (a .zip with meta.json) or as a " +
                "bare .so. The game's log says which driver loaded, and what's missing if DXVK can't use it." +
                when (Gpu.kind) {
                    Gpu.Kind.MALI -> " This phone has a Mali GPU: Turnip and Qualcomm's drivers are made for Adreno and won't load here, " +
                        "but MaliSX2 (a Mali driver from the ARMSX2 project, in the same .zip format) can be tried. It's young and made " +
                        "for emulators, so DXVK may not find everything it needs; the log says, and the game then uses OpenGL ES."
                    Gpu.Kind.ADRENO, Gpu.Kind.OTHER -> ""
                    else -> " Turnip and Qualcomm's drivers are made for Adreno GPUs, and this phone has a ${Gpu.kind.label} GPU, " +
                        "so they won't load: the phone's own driver is used if one is picked."
                },
                12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
            }
        }
        if (s == State.READY && !cfg.fromFile && !cfg.isConsole && !cfg.isWin64 && !cfg.isPlayerGame) {
            val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
            p.addView(Ui.text(this, "OPTIONS", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            p.addView(toggle("Show FPS and frame timing", prefs.getBoolean("perf_${cfg.id}", true)) {
                prefs.edit().putBoolean("perf_${cfg.id}", it).apply()
            })
            // for games that run too fast on a 120 Hz screen (they were made for 60 Hz monitors)
            p.addView(toggle("Limit to 60 fps", prefs.getBoolean("fps60_${cfg.id}", cfg.limit60)) {
                prefs.edit().putBoolean("fps60_${cfg.id}", it).apply()
            })
            // games played with a mouse: an arrow to see where a controller's stick has put the pointer (issue #5)
            if (cfg.touchLayout == "point" || cfg.touchLayout == "strategy") {
                p.addView(toggle("Show a mouse pointer when using a controller", prefs.getBoolean("pointer_${cfg.id}", false)) {
                    prefs.edit().putBoolean("pointer_${cfg.id}", it).apply()
                })
            }
            if (cfg.onlineNote.isNotEmpty()) {
                p.addView(toggle("Online play", prefs.getBoolean(onlineKey(cfg), false)) {
                    prefs.edit().putBoolean(onlineKey(cfg), it).apply()
                })
                p.addView(Ui.text(this, cfg.onlineNote, 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
            }
            for ((id, label) in cfg.cheats) p.addView(toggle("Cheat: $label", prefs.getBoolean("cheat_${cfg.id}_$id", false)) {
                prefs.edit().putBoolean("cheat_${cfg.id}_$id", it).apply()
            })
            // a Cheat Engine table made for the Windows game: its values are shown in the in-game menu (Cheats)
            val ct = cheatTableFile(cfg)
            p.addView(Ui.button(this, if (ct.exists()) "Replace Cheat Engine table (.CT)" else "Import Cheat Engine table (.CT)", R.drawable.ic_download, false) {
                cheatTarget = cfg
                d.dismiss()
                startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_CHEAT_TABLE)
            }, gap())
            if (ct.exists()) {
                p.addView(Ui.button(this, "Remove Cheat Engine table", R.drawable.ic_close, false) {
                    ct.delete(); d.dismiss(); showSheet(cfg)
                }, gap())
                p.addView(Ui.text(this, "In the game, open the menu and pick Cheats to set or hold its values. Its scripts " +
                    "(Auto Assembler) aren't applied yet.", 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
            }
        }
        // pre-launch graphics settings for The Witcher (stored in kiln_registry.txt before the game reads HKCU)
        if (s == State.READY && cfg.id == "witcher-ee-gog") {
            val key = "hkcu\\software\\cd projekt red\\witcher\\settings"
            val reg = readRegistry(cfg)
            val curPreset = when (reg[key to "settings"]) {
                "0" -> "Low"
                "1" -> "Medium"
                "2" -> "High"
                "3" -> "Custom"
                else -> "Default"
            }
            val curW = reg[key to "videomodewidth"]
            val curH = reg[key to "videomodeheight"]
            val curRes = if (curW != null && curH != null) "${curW}×${curH}" else "Default"
            val envOn = reg[key to "environmenteffectsenabled"] != "0"
            p.addView(Ui.text(this, "GRAPHICS (BEFORE LAUNCH)", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            p.addView(Ui.text(this, "Applied when the game starts. Try Low quality if gameplay runs slowly or has issues.", 12f, Ui.TEXT_DIM).apply {
                setPadding(dp(4f), 0, dp(4f), dp(6f))
            })
            p.addView(Ui.button(this, "Graphics Quality: $curPreset", R.drawable.ic_menu, false) {
                val labels = arrayOf("Low (fastest)", "Medium", "High")
                val presets = arrayOf(
                    mapOf("settings" to "0", "anisotropicfiltering" to "1", "antialiasingmode" to "0"),
                    mapOf("settings" to "1", "anisotropicfiltering" to "4", "antialiasingmode" to "0"),
                    mapOf("settings" to "2", "anisotropicfiltering" to "8", "antialiasingmode" to "0")
                )
                AlertDialog.Builder(this).setTitle("Graphics Quality").setItems(labels) { _, which ->
                    writeRegistry(cfg, key, presets[which])
                    d.dismiss(); showSheet(cfg)
                }.show()
            }, gap())
            p.addView(Ui.button(this, "Resolution: $curRes", R.drawable.ic_menu, false) {
                val labels = arrayOf("800×600 (fastest)", "960×540", "1280×720")
                val sizes = arrayOf("800" to "600", "960" to "540", "1280" to "720")
                AlertDialog.Builder(this).setTitle("Resolution").setItems(labels) { _, which ->
                    val (w, h) = sizes[which]
                    writeRegistry(cfg, key, mapOf("videomodewidth" to w, "videomodeheight" to h))
                    d.dismiss(); showSheet(cfg)
                }.show()
            }, gap())
            p.addView(toggle("Environment effects (blur & fog)", envOn) { v ->
                writeRegistry(cfg, key, mapOf("environmenteffectsenabled" to if (v) "1" else "0"))
            })
        }
        // switches to try one at a time if a game runs slowly or won't draw properly; all off unless turned on
        if (s == State.READY && !cfg.fromFile && !cfg.isConsole && !cfg.isPlayerGame) {
            val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
            p.addView(Ui.text(this, "PERFORMANCE (TESTING)", 12f, Ui.TEXT_DIM, bold = true).apply { setPadding(dp(4f), dp(22f), 0, dp(4f)) })
            p.addView(Ui.text(this, "Try these one at a time and restart the game after each. Turn one off again if it makes no difference or something looks wrong. The Mali ones are only worth trying if the game doesn't run properly as it is.", 12f, Ui.TEXT_DIM).apply {
                setPadding(dp(4f), 0, dp(4f), dp(6f))
            })
            for (sw in PERF_SWITCHES) {
                p.addView(toggle(sw.label, perfOn(prefs, cfg, sw.bit)) {
                    prefs.edit().putBoolean(perfKey(cfg, sw.bit), it).apply()
                })
                p.addView(Ui.text(this, sw.about, 12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), 0, dp(4f), dp(6f)) })
            }
        }
        sheet = d
        d.setOnDismissListener { if (sheet === d) sheet = null }
        d.show()
    }

    /** Pins a home-screen shortcut that launches this game directly via MainActivity.launchFromIntent. */
    private fun pinShortcut(cfg: GameConfig) {
        val sm = getSystemService(android.content.pm.ShortcutManager::class.java)
        if (sm == null || !sm.isRequestPinShortcutSupported) {
            Toast.makeText(this, "Your home screen doesn't support app shortcuts", Toast.LENGTH_LONG).show()
            return
        }
        val intent = Intent(this, MainActivity::class.java)
            .setAction("com.hcode91.pocketkiln.PLAY")
            .putExtra("game_id", cfg.id)
        val bmp = Covers.get(this, cfg.id)
        val icon = if (bmp != null) android.graphics.drawable.Icon.createWithAdaptiveBitmap(squareIcon(bmp))
                   else android.graphics.drawable.Icon.createWithResource(this, R.mipmap.ic_launcher)
        val label = name(cfg)
        val info = android.content.pm.ShortcutInfo.Builder(this, "play_${cfg.id}")
            .setShortLabel(label.take(25))
            .setLongLabel(label)
            .setIcon(icon)
            .setIntent(intent)
            .build()
        sm.requestPinShortcut(info, null)
    }

    /** Center-crops a game's cover/icon bitmap into a 192x192 square for an adaptive launcher shortcut icon. */
    private fun squareIcon(src: android.graphics.Bitmap): android.graphics.Bitmap {
        val side = minOf(src.width, src.height)
        val x = (src.width - side) / 2
        val y = (src.height - side) / 2
        val out = android.graphics.Bitmap.createBitmap(192, 192, android.graphics.Bitmap.Config.ARGB_8888)
        android.graphics.Canvas(out).drawBitmap(src, android.graphics.Rect(x, y, x + side, y + side), android.graphics.Rect(0, 0, 192, 192),
            android.graphics.Paint(android.graphics.Paint.FILTER_BITMAP_FLAG))
        return out
    }

    /** Reads saved HKCU values from a game's kiln_registry.txt (key\tname\tvalue per line). */
    private fun readRegistry(cfg: GameConfig): LinkedHashMap<Pair<String, String>, String> {
        val out = LinkedHashMap<Pair<String, String>, String>()
        val f = File(saveDir(cfg), "kiln_registry.txt")
        if (!f.exists()) return out
        runCatching {
            f.forEachLine { line ->
                val parts = line.split('\t', limit = 3)
                if (parts.size == 3) out[parts[0] to parts[1]] = parts[2]
            }
        }
        return out
    }

    /** Updates specific HKCU values in a game's kiln_registry.txt, keeping everything else untouched. */
    private fun writeRegistry(cfg: GameConfig, key: String, updates: Map<String, String>) {
        val map = readRegistry(cfg)
        val k = key.lowercase()
        for ((n, v) in updates) map[k to n.lowercase()] = v
        val dir = saveDir(cfg)
        dir.mkdirs()
        val f = File(dir, "kiln_registry.txt")
        val tmp = File(dir, "kiln_registry.txt.tmp")
        tmp.writeText(buildString {
            for ((kn, v) in map) append(kn.first).append('\t').append(kn.second).append('\t').append(v).append('\n')
        })
        tmp.renameTo(f)
    }

    /** One of the per-game performance switches (the bits are kiln/runtime/perf_flags.h's). */
    private class PerfSwitch(val bit: Int, val label: String, val about: String)

    private fun perfKey(cfg: GameConfig, bit: Int) = "perfsw_${bit}_${cfg.id}"

    /** The switches turned on for a game, as the bitmask the runtime reads. */
    private fun perfFlags(cfg: GameConfig): Int {
        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
        return PERF_SWITCHES.filter { perfOn(prefs, cfg, it.bit) }.fold(0) { f, sw -> f or (1 shl sw.bit) }
    }

    /** A switch's setting: the player's, else on for the tile-based GPU help on a Mali or PowerVR phone. */
    private fun perfOn(prefs: android.content.SharedPreferences, cfg: GameConfig, bit: Int): Boolean =
        prefs.getBoolean(perfKey(cfg, bit), bit == 4 && Gpu.isTiled)

    /** The Online play switch: one for a game and its expansions. */
    private fun onlineKey(cfg: GameConfig) = "online_${cfg.parent.ifEmpty { cfg.id }}"

    /** A J2ME game's upscaling filter (j2me.Scaler's FILTER_ values); the old Smooth graphics switch, off, was "Off". */
    private fun j2meFilter(prefs: android.content.SharedPreferences, id: String): Int =
        prefs.getInt("j2me_filter_$id", if (prefs.getBoolean("j2me_smooth_$id", true)) 1 else 0).coerceIn(0, 4)

    private fun toggle(label: String, on: Boolean, changed: (Boolean) -> Unit) = Switch(this).apply {
        text = label
        textSize = 15f
        setTextColor(Ui.TEXT)
        isChecked = on
        thumbTintList = ColorStateList(arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()), intArrayOf(Ui.ACCENT, Ui.TEXT_DIM))
        trackTintList = ColorStateList(arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf()), intArrayOf(Ui.ACCENT_DIM, Ui.STROKE))
        setPadding(dp(4f), dp(10f), dp(4f), dp(10f))
        setOnCheckedChangeListener { _, v -> changed(v) }
    }

    // ---------------------------------------------------------------- menus

    private fun menuItem(icon: Int, label: String, onClick: () -> Unit) = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(dp(8f), dp(14f), dp(8f), dp(14f))
        addView(Ui.icon(this@MainActivity, icon, Ui.ACCENT, 22f))
        addView(Ui.text(this@MainActivity, label, 16f, Ui.TEXT).apply { setPadding(dp(16f), 0, 0, 0) })
        isClickable = true
        setOnClickListener { onClick() }
    }

    private fun showMenu() {
        val p = sheetPanel()
        val d = bottomSheet(p)
        if (androidGames) {
            p.addView(menuItem(R.drawable.ic_add, "Add game (.apk)") { d.dismiss(); relic.pickApk() })
            p.addView(menuItem(R.drawable.ic_download, "DISCOVER: the OUYA store") { d.dismiss(); relic.openStore() })
            p.addView(menuItem(R.drawable.ic_console, "Virtual controller test") { d.dismiss(); relic.openVirtualPadTest() })
            p.addView(menuItem(R.drawable.ic_report, "Global game log") { d.dismiss(); relic.openGlobalLog() })
            p.addView(menuItem(R.drawable.ic_share, "Share log") { d.dismiss(); LogReport.share(this, io) })
            if (AppBackup.OFFERED) p.addView(menuItem(R.drawable.ic_download, "Back up or import everything") { d.dismiss(); backup.show(sheetPanel()) })
            p.addView(menuItem(R.drawable.ic_info, "OUYA / Android licences") { d.dismiss(); relic.showLicences() })
            p.addView(menuItem(R.drawable.ic_info, "About PocketKiln") { d.dismiss(); showAbout() })
            d.show()
            return
        }
        p.addView(menuItem(R.drawable.ic_folder, if (iphone) "Add iPhone game (.ipa)" else if (section == "web") "Add game (.zip or folder)" else "Add game folder") { d.dismiss(); pickGame() })
        if (!iphone && section != "wiiu") p.addView(menuItem(R.drawable.ic_folder, "Install from an installer (.exe) or CD image") { d.dismiss(); pickInstaller() })
        p.addView(menuItem(R.drawable.ic_account, SteamAccount.accountName(this)?.let { "Steam account: $it" } ?: "Sign in to Steam") { d.dismiss(); showSteamAccount() })
        if (AppBackup.OFFERED) p.addView(menuItem(R.drawable.ic_download, "Back up or import everything") { d.dismiss(); backup.show(sheetPanel()) })
        p.addView(menuItem(R.drawable.ic_share, "Share log") { d.dismiss(); LogReport.share(this, io) })
        if (!Environment.isExternalStorageManager()) p.addView(menuItem(R.drawable.ic_warning, "Allow file access") {
            d.dismiss()
            startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")))
        })
        p.addView(menuItem(R.drawable.ic_info, "About PocketKiln") { d.dismiss(); showAbout() })
        d.show()
    }

    private fun showAbout() {
        val version = runCatching { packageManager.getPackageInfo(packageName, 0).versionName }.getOrNull() ?: ""
        AlertDialog.Builder(this).setTitle("PocketKiln $version")
            .setMessage("Turns PC and iPhone games you own into native Android code, on your phone.\n\n" +
                "No game files or game code come with the app: games are built from your own copy and stay on this phone.\n\n" +
                "Not affiliated with SEGA, Valve, Apple or any game publisher.\n\n" +
                "Open source (MIT): github.com/Hcode91/PocketKiln\n" +
                "Includes clang and lld (LLVM, Apache-2.0 with LLVM exception), Zydis (MIT), OpenAL Soft (LGPL) and " +
                "other open-source components: see Licences.")
            .setNeutralButton("Licences") { _, _ -> showLicences() }
            .setPositiveButton("OK", null).show()
    }

    // The notices and full licence texts packaged in assets/licenses/ (see app/build.gradle.kts)
    private fun showLicences() {
        val files = (assets.list("licenses") ?: emptyArray()).sortedWith(compareBy<String>({ it != "NOTICES.md" }, { it.lowercase() }))
        if (files.isEmpty()) { AlertDialog.Builder(this).setMessage("No licence files in this build.").setPositiveButton("OK", null).show(); return }
        AlertDialog.Builder(this).setTitle("Licences")
            .setItems(files.map { it.removeSuffix(".txt").removeSuffix(".md") }.toTypedArray()) { _, i -> showLicenceText(files[i]) }
            .setPositiveButton("Close", null).show()
    }

    private fun showLicenceText(name: String) {
        val body = runCatching { assets.open("licenses/$name").bufferedReader().use { it.readText() } }.getOrElse { "Couldn't open $name" }
        val tv = TextView(this).apply {
            text = body
            textSize = 12f
            setTextIsSelectable(true)
            typeface = android.graphics.Typeface.MONOSPACE
            setPadding(dp(16f), dp(8f), dp(16f), dp(8f))
        }
        AlertDialog.Builder(this).setTitle(name).setView(android.widget.ScrollView(this).apply { addView(tv) })
            .setNegativeButton("Back") { _, _ -> showLicences() }
            .setPositiveButton("Close", null).show()
    }

    private fun showPlatforms() {
        val p = sheetPanel()
        val d = bottomSheet(ScrollView(this).apply { addView(p) })   // more platforms than fit on a screen: it scrolls
        p.addView(Ui.text(this, "Platform", 18f, Ui.TEXT, bold = true).apply { setPadding(dp(8f), 0, 0, dp(8f)) })
        fun row(icon: Int, label: String, sub: String, key: String) = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(8f), dp(14f), dp(8f), dp(14f))
            addView(Ui.icon(this@MainActivity, icon, Ui.ACCENT, 22f))
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(16f), 0, 0, 0)
                addView(Ui.text(this@MainActivity, label, 16f, Ui.TEXT))
                addView(Ui.text(this@MainActivity, sub, 12f, Ui.TEXT_DIM))
            }, LinearLayout.LayoutParams(0, -2, 1f))
            if (section == key) addView(Ui.icon(this@MainActivity, R.drawable.ic_check_circle, Ui.ACCENT, 20f))
            isClickable = true
            setOnClickListener { d.dismiss(); section = key; refreshLibrary() }
        }
        fun count(key: String) = catalog.count { it.section == key && !underAnother(it) }.let { n -> "$n ${if (n == 1) "game" else "games"}" }
        p.addView(row(R.drawable.ic_pc, "Windows PC (32-bit)", "${count("pc")} · from your game folder", "pc"))
        p.addView(row(R.drawable.ic_pc, "Windows PC (64-bit)", "${count("pc64")} · from your game folder", "pc64"))
        p.addView(row(R.drawable.ic_phone, "iPhone (32-bit ARM)", "${count("iphone")} · from your .ipa files", "iphone"))
        p.addView(row(R.drawable.ic_console, "Wii U (HTML5 games)", "${count("wiiu")} · from your game's dump folder", "wiiu"))
        p.addView(row(R.drawable.ic_pc, "PC HTML5 games", "${count("web")} · from your game's .zip or folder (its Linux .AppImage or Windows version)", "web"))
        p.addView(row(R.drawable.ic_console, "PS2", "${count("ps2")} · from your game's disc image (.iso)", "ps2"))
        p.addView(row(R.drawable.ic_console, "PS3", "${count("ps3")} · from your game's disc folder (with a decrypted EBOOT.elf)", "ps3"))
        p.addView(row(R.drawable.ic_console, "PS Vita", "${count("vita")} · from your game's folder (decrypted eboot.elf)", "vita"))
        p.addView(row(R.drawable.ic_phone, "J2ME (Java phones)", "${count("j2me")} · from your game's .jar", "j2me"))
        p.addView(row(R.drawable.ic_console, "Xbox Live Indie Games (XNA)", "${count("xna")} · from your game's Xbox 360 package (or its .zip)", "xna"))
        // OUYA and other old 32-bit Android games (from PocketRelic): converted, not recompiled
        val androidCount = relic.games().size.let { n -> "$n ${if (n == 1) "game" else "games"}" }
        p.addView(row(R.drawable.ic_console, "OUYA / Android / Quest VR", "$androidCount · from your game's original .apk", "android"))
        p.addView(Ui.text(this, "More platforms are on the way.", 13f, Ui.TEXT_DIM).apply { setPadding(dp(8f), dp(6f), 0, 0) })
        d.show()
    }

    // ---------------------------------------------------------------- build

    private fun startBuild(cfg: GameConfig) {
        if (BuildManager.busy) {
            if (BuildManager.current?.id == cfg.id) showBuildScreen(cfg) else busyAlert()
            return
        }
        askForNotifications()
        // everything the build needs, worked out now: it runs in the background service, after this screen may be gone
        val app = applicationContext
        val dir = gameDir(cfg.id)
        val task: ((String, Int) -> Unit) -> String = when {
            cfg.isIphone -> { val exe = iosExe(cfg); { progress -> GameBuilder.buildIos(app, cfg, dir, exe, progress) } }
            // a J2ME game: its .jar's classes converted to Android code
            cfg.isJ2me -> { progress -> J2meBuilder.build(cfg, dir, progress) }
            // a PS Vita game: its decrypted eboot.elf, read from its folder
            cfg.isPs3 -> { val eboot = gameFolderExe(cfg); { progress -> GameBuilder.buildPs3(app, cfg, dir, eboot, progress) } }
            // a PS2 game: recompiled from its disc image, read in its folder
            cfg.isPs2 -> { val iso = ps2Disc(cfg); { progress -> GameBuilder.buildPs2(app, cfg, dir, iso, progress) } }
            cfg.isVita -> { val eboot = gameFolderExe(cfg); { progress -> GameBuilder.buildVita(app, cfg, dir, eboot, progress) } }
            // a game split over an exe and DLLs (Unity) is read from its folder, where the DLLs are
            cfg.isWin64 -> { val exe = if (cfg.hasModules) gameFolderExe(cfg) else File(dir, cfg.exe); val data = gameMakerData(cfg); { progress -> GameBuilder.build64(app, cfg, dir, exe, data, progress) } }
            cfg.hasModules -> { val c = configFile(cfg); val exe = gameFolderExe(cfg); { progress -> GameBuilder.build(app, cfg, dir, c, progress, exe) } }
            else -> { val c = configFile(cfg); { progress -> GameBuilder.build(app, cfg, dir, c, progress) } }
        }
        if (BuildManager.start(app, cfg.id, name(cfg), task)) showBuildScreen(cfg)
    }

    /** Builds a game's server (see [GameConfig.serverJson]) from the game's own folder, as a build of its own. */
    private fun startServerBuild(cfg: GameConfig) {
        val scfg = cfg.serverConfig() ?: return
        if (BuildManager.busy) { busyAlert(); return }
        askForNotifications()
        val app = applicationContext
        val dir = gameDir(scfg.id)
        val conf = File(dir, "game.json").apply { writeText(cfg.serverJson) }
        val folder = getSharedPreferences(PREFS, MODE_PRIVATE).getString("path_${cfg.id}", "") ?: ""
        val exe = File(folder, scfg.exe)
        if (!exe.exists()) {
            AlertDialog.Builder(this).setTitle("Server not found")
                .setMessage("${scfg.exe} isn't in the game's folder. Add the whole game folder again, with ${scfg.exe} in it.")
                .setPositiveButton("OK", null).show()
            return
        }
        val task: ((String, Int) -> Unit) -> String = { progress -> GameBuilder.build(app, scfg, dir, conf, progress, exe) }
        // Play on the finished build starts the server (the game is played from its own page)
        if (BuildManager.start(app, scfg.id, name(scfg), task)) showBuildScreen(scfg) { startServer(cfg); showSheet(cfg) }
    }

    /** Starts a game's built server in the background (ServerService, a process of its own). */
    private fun startServer(cfg: GameConfig) {
        val scfg = cfg.serverConfig() ?: return
        val lib = GameBuilder.builtFor(gameDir(scfg.id), scfg) ?: return
        val folder = getSharedPreferences(PREFS, MODE_PRIVATE).getString("path_${cfg.id}", "") ?: ""
        val conf = File(gameDir(scfg.id), "game.json").apply { writeText(cfg.serverJson) }
        askForNotifications()
        startForegroundService(Intent(this, ServerService::class.java)
            .putExtra("id", cfg.id)
            .putExtra("title", name(scfg))
            .putExtra("port", JSONObject(cfg.serverJson).optInt("port", 0))
            .putExtra("lib", lib.path)
            .putExtra("exe", File(folder, scfg.exe).path)
            .putExtra("gameDir", folder)
            .putExtra("saveDir", File(gameDir(scfg.id), "save").path)
            .putExtra("config", conf.path))
    }

    /** The build screen for the build that's running (or just finished); closing it leaves the build running. */
    private fun showBuildScreen(cfg: GameConfig, onPlay: () -> Unit = { play(cfg) }) {
        if (buildScreen != null) return
        val screen = BuildScreen(this, name(cfg), platformName(cfg), onPause = { BuildManager.pause() }, onPlay = onPlay,
            onShareLog = { LogReport.share(this, io) })
        buildScreen = screen
        val listener: (BuildManager.Status) -> Unit = { st -> if (st.id == cfg.id) screen.showStatus(st) }
        BuildManager.listen(listener)
        screen.setOnDismissListener { BuildManager.unlisten(listener); buildScreen = null; refreshLibrary() }
        screen.show()
        BuildManager.current?.takeIf { it.id == cfg.id }?.let { screen.showStatus(it) }
    }

    private fun busyAlert() {
        BuildManager.current?.takeIf { it.job != BuildManager.Job.BUILD }?.let {
            AlertDialog.Builder(this).setTitle(it.title).setMessage("Wait for it to finish before building a game.")
                .setPositiveButton("OK", null).show()
            return
        }
        AlertDialog.Builder(this).setTitle("Another game is building")
            .setMessage("${BuildManager.current?.title ?: "A game"} is building. Wait for it to finish, or pause it, before building another.")
            .setPositiveButton("OK", null).show()
    }

    /** Finished builds and their progress are shown as notifications; ask once (Android 13+). */
    private fun askForNotifications() {
        if (android.os.Build.VERSION.SDK_INT < 33) return
        if (checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) == android.content.pm.PackageManager.PERMISSION_GRANTED) return
        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
        if (prefs.getBoolean("asked_notifications", false)) return
        prefs.edit().putBoolean("asked_notifications", true).apply()
        requestPermissions(arrayOf(android.Manifest.permission.POST_NOTIFICATIONS), REQ_NOTIFY)
    }

    // the library follows builds that start, finish or pause while it's open
    private val buildWatcher: (BuildManager.Status) -> Unit = { st ->
        if (st.state != BuildManager.State.RUNNING && buildScreen == null) refreshLibrary()
    }

    // ---------------------------------------------------------------- adding a game

    private fun pickFolder() = startActivityForResult(
        Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).putExtra("android.content.extra.SHOW_ADVANCED", true), REQ_TREE)

    private fun pickGame(forIphone: Boolean = iphone, forJar: Boolean = section == "j2me", forXna: Boolean = section == "xna", forWeb: Boolean = section == "web") {
        if (androidGames) { relic.pickApk(); return }
        if (forXna) {
            startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_XNA)
            return
        }
        if (forWeb) {   // as downloaded, or unpacked
            AlertDialog.Builder(this).setTitle("Add a PC HTML5 game")
                .setItems(arrayOf("A .zip, as downloaded", "A folder (unpacked, or with an .AppImage in it)")) { _, k ->
                    if (k == 0) startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_WEB_ZIP)
                    else pickFolder()
                }.show()
            return
        }
        if (forJar) {
            startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_JAR)
            return
        }
        if (!forIphone) { pickFolder(); return }
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_IPA)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        launchFromIntent(intent)
    }

    /** Starts a game asked for by another app or a link (see the manifest); unknown or missing games stay on the library. */
    private fun launchFromIntent(i: Intent?) {
        if (AppBackup.waiting(this)) return   // an import has to go in first: a game started now would save into what it replaces
        // a game the OUYA store downloaded: convert and install it
        if (i?.action == RelicLibrary.ACTION_IMPORT_STORE) {
            val apk = i.getStringExtra("apk")
            i.action = null
            if (!androidGames) { section = "android"; refreshLibrary() }
            relic.importFromStore(apk)
            return
        }
        val id = when (i?.action) {
            "com.hcode91.pocketkiln.PLAY" -> i.getStringExtra("game_id")
            Intent.ACTION_VIEW -> i.data?.takeIf { it.scheme == "pocketkiln" && it.host == "play" }?.lastPathSegment
            else -> null
        } ?: return
        val cfg = catalog.firstOrNull { it.id == id }
        // not one of the built games: an OUYA / Android game is started by its package name (or name) from that library
        if (cfg == null) {
            relic.find(id)?.let { relic.launch(it); return }
            Toast.makeText(this, "PocketKiln: \"$id\" isn't set up on this phone yet", Toast.LENGTH_LONG).show()
            return
        }
        if (state(cfg) != State.READY) {
            Toast.makeText(this, "PocketKiln: \"$id\" isn't set up on this phone yet", Toast.LENGTH_LONG).show()
            return
        }
        play(cfg)
    }

    /** PS3 games' trophies, read from their folders the first time they can be (a game added before there were any too). */
    private fun readTrophies() {
        if (!Environment.isExternalStorageManager()) return
        val games = catalog.filter { it.isPs3 && it.achievements.isEmpty() }.mapNotNull { c -> gameFolder(c)?.let { c to it } }
        if (games.isEmpty()) return
        io.execute {
            val new = games.count { (c, dir) -> runCatching { Trophies.read(this, c, dir) }.getOrDefault(false) }
            if (new > 0) ui.post { catalog = GameCatalog.load(this); if (buildScreen == null) refreshLibrary() }
        }
    }

    override fun onResume() {
        super.onResume()
        accessBanner.visibility = if (Environment.isExternalStorageManager()) View.GONE else View.VISIBLE
        BuildManager.listen(buildWatcher)
        backup.resumed()
        readTrophies()
        if (buildScreen == null) refreshLibrary()
        playedPc?.let { playedPc = null; if (!BuildManager.busy) askToBuildUnpacked(it) }
        pushSteamStats()
        relic.resumed()
        relicInstallChanged()
    }

    override fun onDestroy() {
        runCatching { unregisterReceiver(relicRefresh) }
        super.onDestroy()
    }

    override fun onPause() {
        BuildManager.unlisten(buildWatcher)
        backup.paused()
        super.onPause()
    }

    @Deprecated("Deprecated in Java")
    // control profiles from the game's page (ControlsMenu): export and import go through the system file picker
    private var controlsExport: String? = null
    private var controlsImport: ((String) -> Unit)? = null
    private val controlsHost = object : ControlsMenu.Host {
        override fun applied(p: ControlProfile) {}
        override fun exportFile(name: String, text: String) {
            controlsExport = text
            startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                .setType("application/json").putExtra(Intent.EXTRA_TITLE, name), REQ_CONTROLS_EXPORT)
        }
        override fun importFile(got: (String) -> Unit) {
            controlsImport = got
            startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_CONTROLS_IMPORT)
        }
    }

    private fun controlsResult(requestCode: Int, resultCode: Int, data: Intent?) {
        val uri = data?.data
        if (requestCode == REQ_CONTROLS_EXPORT) {
            val text = controlsExport; controlsExport = null
            if (resultCode != RESULT_OK || uri == null || text == null) return
            val ok = runCatching { contentResolver.openOutputStream(uri, "wt")!!.use { it.write(text.toByteArray()) } }.isSuccess
            Toast.makeText(this, if (ok) "Profile exported" else "Couldn't save the file", Toast.LENGTH_SHORT).show()
        } else {
            val got = controlsImport; controlsImport = null
            if (resultCode != RESULT_OK || uri == null || got == null) return
            val text = runCatching { contentResolver.openInputStream(uri)!!.use { it.readBytes().let { b -> b.copyOf(minOf(b.size, 1 shl 20)) }.decodeToString() } }.getOrNull()
            if (text == null) Toast.makeText(this, "Couldn't read the file", Toast.LENGTH_SHORT).show() else got(text)
        }
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (RelicLibrary.ownsRequest(requestCode)) { relic.onActivityResult(requestCode, resultCode, data); return }
        if (requestCode == REQ_GOG && (resultCode != RESULT_OK || data?.data == null)) {
            // the update's installer wasn't picked: the game is added as it is (its page says it needs the update)
            pendingPatch?.let { (dir, _) -> pendingPatch = null; addInstalledFolder(dir) }
            return
        }
        if (requestCode == REQ_CONTROLS_EXPORT || requestCode == REQ_CONTROLS_IMPORT) { controlsResult(requestCode, resultCode, data); return }
        if (requestCode == REQ_SAVE_PC && resultCode == RESULT_OK && data != null) {
            val uris = data.clipData?.let { cd -> (0 until cd.itemCount).map { cd.getItemAt(it).uri } } ?: listOfNotNull(data.data)
            importPcSaves(uris)
            return
        }
        val uri = data?.data ?: return
        if (resultCode != RESULT_OK) return
        if (backup.picked(requestCode, uri)) return
        when (requestCode) {
            REQ_TREE -> {
                contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
                importGame(uri)
            }
            REQ_IPA -> importIpa(uri)
            REQ_JAR -> importJar(uri)
            REQ_XNA -> importXna(uri)
            REQ_WEB_ZIP -> importWebZip(uri)
            REQ_VITA_DLC -> dlcTarget?.let { installVitaDlc(it, uri) }
            REQ_VK_DRIVER -> {
                val r = runCatching { VulkanDriver.install(this, uri) }
                AlertDialog.Builder(this).setTitle("Vulkan driver")
                    .setMessage(r.fold({ "Added ${it.label}." + (driverTarget?.let { _ -> " This game uses it now; other games pick theirs on their page." } ?: "") },
                        { "Couldn't add it: ${it.message}" }))
                    .setPositiveButton("OK") { _, _ -> driverTarget?.let { showSheet(it) } }.show()
                r.getOrNull()?.let { drv -> driverTarget?.let { t -> getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("vkdrv_${t.id}", drv.id).apply() } }
            }
            REQ_CHEAT_TABLE -> cheatTarget?.let { t ->
                val r = runCatching {
                    val bytes = contentResolver.openInputStream(uri)!!.use { it.readBytes() }
                    val head = String(bytes, 0, minOf(bytes.size, 4096), Charsets.UTF_8)
                    require(head.contains("<CheatTable")) { "that isn't a Cheat Engine table (.CT). A .CETRAINER or .exe trainer can't be used." }
                    val f = cheatTableFile(t)
                    f.parentFile?.mkdirs()
                    f.writeBytes(bytes)
                    Regex("<CheatEntry>").findAll(String(bytes, Charsets.UTF_8)).count()
                }
                AlertDialog.Builder(this).setTitle("Cheat Engine table")
                    .setMessage(r.fold({ "Imported ($it entries). In the game, open the menu and pick Cheats." }, { "Couldn't import it: ${it.message}" }))
                    .setPositiveButton("OK") { _, _ -> showSheet(t) }.show()
            }
            REQ_GOG -> installFromGog(uri)
            REQ_MOD_FILE -> documentPath(uri)?.let { addMod(File(it)) } ?: modPickFailed()
            REQ_MOD_DIR -> DocumentFile.fromTreeUri(this, uri)?.let { treePath(uri, it) }?.takeIf { it.isNotEmpty() }?.let { addMod(File(it)) } ?: modPickFailed()
            REQ_SAVE_BACKUP -> backupSaves(uri)
            REQ_SAVE_IMPORT -> importSaves(uri)
        }
    }

    // ---------------------------------------------------------------- PC games' renderer

    private var driverTarget: GameConfig? = null
    private var cheatTarget: GameConfig? = null
    private fun cheatTableFile(cfg: GameConfig) = File(gameDir(cfg.id), "cheats/table.CT")

    /** Auto's pick: DXVK for games that want it, when the phone's driver likely has what DXVK needs or a driver of
     *  the player's own is picked for the game (the runtime checks it and falls back to OpenGL ES, logged). */
    private fun autoDxvk(cfg: GameConfig): Boolean = cfg.rendererAuto == "dxvk" &&
        (Gpu.dxvkLikely || VulkanDriver.forGame(this, getSharedPreferences(PREFS, MODE_PRIVATE), cfg.id) != null)

    /** "dxvk" or "opengl": the game page's choice, or for Auto the game's catalogue default. */
    private fun rendererFor(cfg: GameConfig): String {
        if (!cfg.isWin64 && !cfg.isWin32) return "opengl"
        val p = getSharedPreferences(PREFS, MODE_PRIVATE).getString("renderer_${cfg.id}", "auto") ?: "auto"
        // Auto: DXVK only where the GPU's Vulkan driver has what it needs (not Mali or PowerVR: no BC textures)
        return if (p == "auto") (if (autoDxvk(cfg)) "dxvk" else "opengl") else p
    }

    // ---------------------------------------------------------------- Vita games' downloadable content

    private var dlcTarget: GameConfig? = null

    private fun installVitaDlc(cfg: GameConfig, uri: Uri) {
        setBusy("Adding DLC…")
        io.execute {
            val r = runCatching { VitaDlc.installZip(this, uri, saveDir(cfg).apply { mkdirs() }) }
            ui.post {
                setIdle()
                val msg = r.fold({ (installed, skipped) ->
                    val other = installed.map { it.titleId }.filter { it.isNotEmpty() && !cfg.version.contains(it) }.distinct()
                    (if (installed.isEmpty()) "No DLC folders found in that file." else "Added:\n" + installed.joinToString("\n") { "• ${it.title}" }) +
                        (if (skipped.isNotEmpty()) "\n\nLeft out (not add-on content): ${skipped.joinToString()}" else "") +
                        (if (other.isNotEmpty()) "\n\nThis DLC is for ${other.joinToString()}. If that isn't your copy's version, the game may not show it." else "")
                }, { "Couldn't add the DLC: ${it.message}" })
                AlertDialog.Builder(this).setTitle("DLC").setMessage(msg).setPositiveButton("OK") { _, _ -> showSheet(cfg) }.show()
            }
        }
    }

    // ---------------------------------------------------------------- saves: back up to a .zip, import one, or bring in a PC's save files

    private var saveTarget: GameConfig? = null

    /** Whether saves can be backed up and imported: a PC game whose saves are in its save folder. */
    private fun savesMovable(cfg: GameConfig) = !cfg.isGodot && !cfg.isIphone && !cfg.isRgss   // RPG Maker games save in their own folder

    private fun saveDir(cfg: GameConfig) = File(gameDir(cfg.id), "save")

    private fun gameRunningAlert(cfg: GameConfig): Boolean {
        if (runningPcGame()?.first != cfg.id && !(cfg.isOhr && ohrRunning(cfg))) return false
        AlertDialog.Builder(this).setTitle("${name(cfg)} is running")
            .setMessage("Quit the game first (the back gesture in the game), so it isn't writing its saves while they're changed.")
            .setPositiveButton("OK", null).show()
        return true
    }

    /** Whether this OHRRPGCE game is running in the ":ohr" process. */
    private fun ohrRunning(cfg: GameConfig): Boolean {
        val lines = runCatching { File(filesDir, OhrGameActivity.RUNNING_FILE).readLines() }.getOrNull() ?: return false
        val pid = lines.getOrNull(1)?.toIntOrNull() ?: return false
        val am = getSystemService(ACTIVITY_SERVICE) as ActivityManager
        return lines.getOrNull(0) == cfg.id && am.runningAppProcesses?.any { it.pid == pid && it.processName.endsWith(":ohr") } == true
    }

    private fun pickSaveBackup(cfg: GameConfig) {
        if (!SaveBackup.hasSaves(saveDir(cfg))) {
            AlertDialog.Builder(this).setTitle("No saves yet").setMessage("${name(cfg)} hasn't saved anything on this phone yet.")
                .setPositiveButton("OK", null).show()
            return
        }
        saveTarget = cfg
        startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("application/zip")
            .putExtra(Intent.EXTRA_TITLE, SaveBackup.fileName(cfg)), REQ_SAVE_BACKUP)
    }

    private fun pickSaveImport(cfg: GameConfig) {
        if (gameRunningAlert(cfg)) return
        saveTarget = cfg
        val fromBackup = { startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_SAVE_IMPORT) }
        if (cfg.pcSaveFolder.isEmpty()) { fromBackup(); return }
        AlertDialog.Builder(this).setTitle("Import saves")
            .setItems(arrayOf("A PocketKiln save backup (.zip)", "Save files copied from a PC")) { _, which ->
                if (which == 0) fromBackup()
                else AlertDialog.Builder(this).setTitle("Save files from a PC")
                    .setMessage("On the PC they're in ${cfg.pcSaveWhere.ifEmpty { "the game's save folder" }}. Copy them to the phone, then pick them " +
                        "(you can pick several). Saves with the same name on the phone are kept as \"<name>.before-import\".")
                    .setPositiveButton("Pick Files") { _, _ ->
                        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                            .putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true), REQ_SAVE_PC)
                    }
                    .setNegativeButton("Cancel", null).show()
            }.show()
    }

    private fun backupSaves(uri: android.net.Uri) {
        val cfg = saveTarget ?: return
        setBusy("Backing up the saves…")
        io.execute {
            val r = runCatching { SaveBackup.backup(this, cfg, saveDir(cfg), uri) }
            ui.post {
                setIdle()
                r.onSuccess { n -> Toast.makeText(this, "${name(cfg)}: $n save files backed up", Toast.LENGTH_SHORT).show() }
                    .onFailure { AlertDialog.Builder(this).setTitle("Couldn't back up").setMessage(it.message ?: it.javaClass.simpleName).setPositiveButton("OK", null).show() }
            }
        }
    }

    private fun importSaves(uri: android.net.Uri) {
        val cfg = saveTarget ?: return
        if (gameRunningAlert(cfg)) return
        val game = runCatching { SaveBackup.backupGame(this, uri) }.getOrNull()
        if (game != cfg.id) {
            val other = game?.let { id -> GameCatalog.load(this).firstOrNull { it.id == id }?.let { name(it) } ?: id }
            AlertDialog.Builder(this).setTitle("Not a save backup of ${name(cfg)}")
                .setMessage(if (other != null) "That's a save backup of $other. Import it from that game's page." else "Pick a .zip made with Back Up Saves.")
                .setPositiveButton("OK", null).show()
            return
        }
        AlertDialog.Builder(this).setTitle("Replace the saves?")
            .setMessage("The saves on this phone are replaced by the backup's. What's there now is kept first, as a backup in PocketKiln's own files.")
            .setPositiveButton("Replace") { _, _ ->
                setBusy("Importing the saves…")
                io.execute {
                    val r = runCatching { SaveBackup.import(this, cfg, saveDir(cfg), uri) }
                    ui.post {
                        setIdle()
                        r.onSuccess { n -> Toast.makeText(this, "${name(cfg)}: $n save files imported", Toast.LENGTH_SHORT).show(); refreshLibrary() }
                            .onFailure { AlertDialog.Builder(this).setTitle("Couldn't import").setMessage(it.message ?: it.javaClass.simpleName).setPositiveButton("OK", null).show() }
                    }
                }
            }
            .setNegativeButton("Cancel", null).show()
    }

    private fun importPcSaves(uris: List<android.net.Uri>) {
        val cfg = saveTarget ?: return
        if (uris.isEmpty() || gameRunningAlert(cfg)) return
        setBusy("Importing the saves…")
        io.execute {
            val r = runCatching { SaveBackup.importPcFiles(this, cfg, saveDir(cfg), uris) }
            ui.post {
                setIdle()
                r.onSuccess { names ->
                    AlertDialog.Builder(this).setTitle(if (names.isEmpty()) "Nothing imported" else "Saves imported")
                        .setMessage(if (names.isEmpty()) "None of those could be read." else names.joinToString("\n"))
                        .setPositiveButton("OK", null).show()
                }.onFailure { AlertDialog.Builder(this).setTitle("Couldn't import").setMessage(it.message ?: it.javaClass.simpleName).setPositiveButton("OK", null).show() }
            }
        }
    }

    // ---------------------------------------------------------------- mods

    private var modTarget: GameConfig? = null

    private fun gameFolder(cfg: GameConfig): File? =
        getSharedPreferences(PREFS, MODE_PRIVATE).getString("path_${cfg.id}", "")?.takeIf { it.isNotEmpty() }?.let { File(it) }?.takeIf { it.isDirectory }

    private fun modPickFailed() = AlertDialog.Builder(this).setTitle("Can't open that")
        .setMessage("Pick the mod from the phone's own storage (for example Downloads).").setPositiveButton("OK", null).show()

    private fun pickMod(cfg: GameConfig) {
        modTarget = cfg
        AlertDialog.Builder(this).setTitle("Add a mod")
            .setItems(arrayOf("From a .zip or .7z file", "From a folder")) { _, which ->
                if (which == 0) startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_MOD_FILE)
                else startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_MOD_DIR)
            }.show()
    }

    private fun addMod(src: File) {
        val cfg = modTarget ?: return
        val dir = gameFolder(cfg) ?: return
        setBusy("Adding the mod…")
        io.execute {
            val r = runCatching { Mods.add(filesDir, cfg, dir, src) { post(it) } }
            ui.post {
                setIdle()
                r.onSuccess { (name, skipped) ->
                    val note = if (skipped > 0) "\n\n$skipped program file(s) (.exe/.dll) in it were left out: PocketKiln builds the game's code from the original, so mods that replace it can't be used." else ""
                    AlertDialog.Builder(this).setTitle("Mod added").setMessage("$name is added. Switch it on under Mods on the game's page.$note")
                        .setPositiveButton("OK", null).show()
                    showSheet(cfg)
                }.onFailure { e ->
                    AlertDialog.Builder(this).setTitle("Couldn't add the mod").setMessage(e.message ?: e.toString()).setPositiveButton("OK", null).show()
                }
            }
        }
    }

    /** Switches a mod on or off; a running game is closed first (mods change files it has open). */
    private fun switchMod(cfg: GameConfig, name: String, on: Boolean) {
        val dir = gameFolder(cfg) ?: return
        val running = runningPcGame()
        val apply = {
            setBusy(if (on) "Switching $name on…" else "Putting the original files back…")
            io.execute {
                val msg = runCatching { Mods.set(filesDir, cfg, dir, name, on) }.getOrElse { it.message ?: it.toString() }
                ui.post {
                    setIdle()
                    msg?.let { AlertDialog.Builder(this).setTitle("Mods").setMessage(it).setPositiveButton("OK", null).show() }
                    showSheet(cfg)
                }
            }
        }
        if (running != null && running.first == cfg.id) {
            AlertDialog.Builder(this).setTitle("${cfg.title} is running")
                .setMessage("Close it to ${if (on) "switch on" else "switch off"} $name? Anything not saved will be lost.")
                .setPositiveButton("Close it") { _, _ ->
                    android.os.Process.killProcess(running.second)
                    File(filesDir, GameActivity.RUNNING_FILE).delete()
                    whenGone(running.second) { apply() }
                }
                .setNegativeButton("Cancel") { _, _ -> showSheet(cfg) }.show()
        } else apply()
    }

    private fun gameDir(id: String) = File(filesDir, "games/$id").apply { mkdirs() }

    /** Games recognised by their files but in a version PocketKiln doesn't support: which version is needed. */
    private fun showWrongVersion(wrong: List<Pair<GameConfig, String>>, extra: String = "") {
        val msg = wrong.distinctBy { it.first.id }.joinToString("\n\n") { (cfg, hash) ->
            "This is ${cfg.title}, but a different version from the one PocketKiln supports.\n\n" +
                "You need ${cfg.version.ifEmpty { "the version listed on the game's page" }}.\n\nYour copy's SHA-1: $hash"
        } + if (extra.isNotEmpty()) "\n\n$extra" else ""
        AlertDialog.Builder(this).setTitle("Different version").setMessage(msg).setPositiveButton("OK", null).show()
    }

    private fun importGame(tree: Uri) {
        val root = DocumentFile.fromTreeUri(this, tree) ?: return
        setBusy("Looking for a supported game…")
        io.execute {
            // the user may pick the game folder itself or its parent
            val candidates = listOf(root) + root.listFiles().filter { it.isDirectory }
            // every supported game in the folder (a game and its expansion can share one), and the ones found in
            // another version
            val found = mutableListOf<GameConfig>()
            val wrong = mutableListOf<Pair<GameConfig, String>>()
            for (dir in candidates) {
                for (cfg in catalog.filter { !it.fromFile }) {
                    if (cfg.isPs2) {
                        // its disc image: any .iso in the folder whose SYSTEM.CNF boots the game's executable
                        val base = treePath(tree, dir) ?: continue
                        val iso = dir.listFiles().filter { f -> f.isFile && (f.name ?: "").lowercase().endsWith(".iso") }
                            .firstOrNull { f -> post("Checking ${f.name}…"); Kiln.ps2DiscBoot(File(base, f.name!!).path).equals(cfg.ps2Boot, ignoreCase = true) }
                            ?: continue
                        getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("tree_${cfg.id}", dir.uri.toString())
                            .putString("path_${cfg.id}", base).putString("disc_${cfg.id}", iso.name).apply()
                        found += cfg
                        continue
                    }
                    if (cfg.webName.isNotEmpty()) {
                        // Construct 3's Windows package: the website beside the .exe, copied into the app
                        val www = dir.findFile("www")?.takeIf { it.isDirectory } ?: continue
                        val name = dir.findFile("package.json")?.let { f -> contentResolver.openInputStream(f.uri)?.use { it.readBytes().toString(Charsets.UTF_8) } }
                        if (WebPackage.nameIn(name ?: "") != cfg.webName) continue
                        post("Copying the game…")
                        val out = File(gameDir(cfg.id), "www.new")
                        val ok = runCatching {
                            out.deleteRecursively()   // (what an add that was cut short left)
                            copyFolder(www, out)
                            putWeb(cfg, out)
                        }.onFailure { e -> ui.post { setIdle(); AlertDialog.Builder(this).setTitle("Can't add this game").setMessage("${e.message}").setPositiveButton("OK", null).show() } }.isSuccess
                        if (!ok) return@execute
                        getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("tree_${cfg.id}", dir.uri.toString())
                            .putString("path_${cfg.id}", gameDir(cfg.id).path).apply()
                        found += cfg
                        continue
                    }
                    if (cfg.isElectron) {
                        // its Windows folder (resources/app.asar, played from there) or its Linux AppImage (whose
                        // app.asar is taken out into the app now: the AppImage is a compressed image)
                        val inPlace = findPath(dir, cfg.exe)
                        val image = if (inPlace == null && cfg.exePattern.isNotEmpty())
                            dir.listFiles().firstOrNull { f -> f.isFile && Regex(cfg.exePattern, RegexOption.IGNORE_CASE).matches(f.name ?: "") } else null
                        if (inPlace == null && image == null) continue
                        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
                        if (image != null) {
                            val ok = runCatching { extractAsar(cfg, image.uri) }.onFailure { e ->
                                ui.post { setIdle(); AlertDialog.Builder(this).setTitle("Can't read ${image.name}")
                                    .setMessage("${e.message}").setPositiveButton("OK", null).show() }
                            }.isSuccess
                            if (!ok) return@execute
                        } else {
                            File(gameDir(cfg.id), "app.asar").delete()
                        }
                        prefs.edit().putString("tree_${cfg.id}", dir.uri.toString())
                            .putString("path_${cfg.id}", treePath(tree, dir) ?: "").apply()
                        found += cfg
                        continue
                    }
                    val exe = findPath(dir, cfg.exe) ?: continue
                    post("Checking ${cfg.exe.substringAfterLast('/')}…")
                    val dest = File(gameDir(cfg.id), cfg.exe).apply { parentFile?.mkdirs() }
                    val hash = copyAndHash(exe.uri, dest)
                    // a Godot game: any version of the exe whose data pack is from the Godot version it runs on
                    // an OHRRPGCE game: any version of its .rpg (the player upgrades older games as it loads them)
                    if (hash in cfg.sha1s || (cfg.isGodot && GodotPack.madeWith(dest, cfg.godotVersion)) || cfg.isOhr || cfg.isWiiuWeb) {
                        // other files the game needs from its folder (a GameMaker game's data.win)
                        val missing = cfg.requires.filter { findPath(dir, it) == null }
                        if (missing.isNotEmpty()) {
                            dest.delete()
                            ui.post {
                                setIdle()
                                AlertDialog.Builder(this).setTitle("Files missing")
                                    .setMessage("Found ${cfg.exe}, but the folder doesn't have ${missing.joinToString(", ")}. Pick the game's whole folder.")
                                    .setPositiveButton("OK", null).show()
                            }
                            return@execute
                        }
                        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
                        if (cfg.isWin64) {
                            // a 64-bit game is built from its exe and data.win: if either changed (a game update), the
                            // build made from the old ones must go
                            val files = (listOf(hash) + cfg.requires.map { r ->
                                post("Checking $r…")
                                hashOf(findPath(dir, r)!!.uri)
                            }).joinToString(",")
                            if (prefs.getString("files_${cfg.id}", null) != files) {
                                File(gameDir(cfg.id), GameBuilder.LIB_NAME).delete()
                                File(gameDir(cfg.id), "build.json").delete()
                            }
                            prefs.edit().putString("files_${cfg.id}", files).apply()
                        }
                        prefs.edit()
                            .putString("tree_${cfg.id}", dir.uri.toString())
                            .putString("path_${cfg.id}", treePath(tree, dir) ?: "").apply()
                        found += cfg
                    } else {
                        dest.delete()
                        wrong += cfg to hash
                    }
                }
                if (found.isNotEmpty()) break
            }
            val m = found.firstOrNull()
            if (m == null && wrong.isEmpty()) {
                // not a game PocketKiln knows: what it's made with, and whether it can be tried
                val dirs = candidates.mapNotNull { d -> treePath(tree, d)?.let { File(it) to d.uri.toString() } }
                offerTry(dirs, "No supported game found in that folder.")
            } else if (m == null) {
                ui.post { setIdle(); showWrongVersion(wrong) }
            } else if (m.isWin64 || m.hasModules || m.isPlayerGame || m.isConsole) {
                // these recompilers read the game when it's built; nothing to analyse first
                ui.post { setIdle(); section = m.section; refreshLibrary(); showSheet(m); if (m.isPs3) readTrophies() }
            } else {
                runAnalysis(m)
            }
        }
    }

    /**
     * A folder with a game PocketKiln hasn't been set up for (on the io thread): if one of its recompilers could have
     * a go, offers to try it; otherwise says what it's made with and why it can't yet. [dirs]: (folder, tree uri).
     */
    private fun offerTry(dirs: List<Pair<File, String>>, notFound: String) {
        post("Looking at what the game is made with…")
        val hit = dirs.firstNotNullOfOrNull { (f, uri) -> runCatching { GameDetect.detect(f) }.getOrNull()?.let { Triple(f, uri, it) } }
        ui.post {
            setIdle()
            if (hit == null) {
                AlertDialog.Builder(this).setTitle("Not supported").setMessage(notFound).setPositiveButton("OK", null).show()
                return@post
            }
            val (dir, uri, found) = hit
            val cfgJson = found.config
            if (cfgJson == null) {
                AlertDialog.Builder(this).setTitle("Not supported yet").setMessage("This looks like a ${found.engine} game. ${found.why}")
                    .setPositiveButton("OK", null).show()
                return@post
            }
            AlertDialog.Builder(this).setTitle("Try this game?")
                .setMessage("PocketKiln hasn't been set up for ${cfgJson.getString("exe")}, but it looks like a ${found.engine} game, " +
                    "which PocketKiln can recompile. You can try building and playing it: it may not build, start or play properly. " +
                    "Its page has a Share Log button, for what worked and what's missing.")
                .setPositiveButton("Try It") { _, _ -> addTried(dir, uri, cfgJson) }
                .setNegativeButton("Cancel", null).show()
        }
    }

    /** Adds a game being tried, as a game folder is added. */
    private fun addTried(dir: File, uri: String, json: JSONObject) {
        setBusy("Adding ${json.getString("exe")}…")
        io.execute {
            GameDetect.save(filesDir, json)
            catalog = GameCatalog.load(this)
            val cfg = catalog.firstOrNull { it.id == json.getString("id") }
            if (cfg == null) { ui.post { setIdle() }; return@execute }
            File(dir, cfg.exe).copyTo(File(gameDir(cfg.id), cfg.exe).apply { parentFile?.mkdirs() }, overwrite = true)
            getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                .putString("tree_${cfg.id}", uri)
                .putString("path_${cfg.id}", dir.path).apply()
            if (cfg.isWin64 || cfg.hasModules || cfg.isPlayerGame || cfg.isConsole) ui.post { setIdle(); section = cfg.section; refreshLibrary(); showSheet(cfg) }
            else { ui.post { section = cfg.section }; runAnalysis(cfg) }
        }
    }

    /** An .ipa not on the list that can be tried: its app, unpacked and set aside until the player says yes. */
    private class TryIpa(val found: GameDetect.Found, val json: JSONObject, val app: File, val uri: String) : Exception("try")

    private fun addTriedIpa(t: TryIpa) {
        GameDetect.save(filesDir, t.json)
        catalog = GameCatalog.load(this)
        val cfg = catalog.firstOrNull { it.id == t.json.getString("id") } ?: return
        val dir = gameDir(cfg.id)
        dir.listFiles()?.filter { it.name.endsWith(".app") }?.forEach { it.deleteRecursively() }
        File(t.app.parentFile, "iTunesArtwork").takeIf { it.exists() }?.let { art ->
            val f = Covers.file(this, cfg.id)
            f.parentFile?.mkdirs()
            if (android.graphics.BitmapFactory.decodeFile(art.path) != null) art.copyTo(f, overwrite = true)
        }
        t.app.renameTo(File(dir, t.app.name))
        File(filesDir, "games/.tried-ipa").deleteRecursively()
        getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("tree_${cfg.id}", t.uri).putString("sha1_${cfg.id}", cfg.sha1).apply()
        section = "iphone"
        refreshLibrary()
        showSheet(cfg)
    }

    /** Forgets a game being tried: its config, build and settings (its own folder is left alone). */
    private fun removeTried(cfg: GameConfig) {
        GameDetect.remove(filesDir, cfg.id)
        File(filesDir, "games/${cfg.id}").deleteRecursively()
        getSharedPreferences(PREFS, MODE_PRIVATE).edit().remove("tree_${cfg.id}").remove("path_${cfg.id}").remove("files_${cfg.id}")
            .remove("sha1_${cfg.id}").apply()
        catalog = GameCatalog.load(this)
        refreshLibrary()
    }

    /** A file or folder below [dir] by a relative path ("Content/System/x.exe"), matching names without regard to case. */
    private fun findPath(dir: DocumentFile, rel: String): DocumentFile? {
        var cur = dir
        for (part in rel.split('/').filter { it.isNotEmpty() }) {
            cur = cur.findFile(part) ?: cur.listFiles().firstOrNull { it.name.equals(part, ignoreCase = true) } ?: return null
        }
        return cur
    }

    /** The exe in the game's own folder (a game split over DLLs is built from there). */
    private fun gameFolderExe(cfg: GameConfig): File {
        val path = getSharedPreferences(PREFS, MODE_PRIVATE).getString("path_${cfg.id}", "") ?: ""
        return File(path, cfg.exe)
    }

    // ---------------------------------------------------------------- GOG installers

    private fun pickInstaller() =
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_GOG)

    /** Resolves a SAF document/tree ID to a direct filesystem path across internal storage, SD cards, and USB drives. */
    private fun resolveStoragePath(id: String): String? {
        if (id.startsWith("raw:")) return id.removePrefix("raw:")
        val parts = id.split(":", limit = 2)
        if (parts.size != 2) return null
        val volId = parts[0]
        val rel = parts[1].trimStart('/')
        val base = when {
            volId.equals("primary", ignoreCase = true) -> Environment.getExternalStorageDirectory().path
            volId.equals("home", ignoreCase = true) ->
                Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOCUMENTS).path
            else -> {
                var dir: String? = null
                if (android.os.Build.VERSION.SDK_INT >= 30) {
                    val sm = getSystemService(android.os.storage.StorageManager::class.java)
                    dir = sm?.storageVolumes?.firstOrNull {
                        it.uuid != null && it.uuid.equals(volId, ignoreCase = true)
                    }?.directory?.path
                }
                dir ?: listOf("/storage/$volId", "/mnt/media_rw/$volId")
                    .firstOrNull { File(it).isDirectory }
                    ?: "/storage/$volId"
            }
        }
        return if (rel.isEmpty()) base else "$base/$rel"
    }

    /** Filesystem path of a picked file on internal or external storage, which the installer reader opens directly. */
    private fun documentPath(uri: Uri): String? {
        val id = runCatching { DocumentsContract.getDocumentId(uri) }.getOrNull()
        id?.let { resolveStoragePath(it) }?.takeIf { File(it).canRead() }?.let { return it }
        // Picked through "Downloads", "Recent" or a gallery, the document's ID is a number in the phone's media
        // list, not a place ("msf:1234"). The file is still an ordinary one on storage: the system says where when
        // it is opened (the open file's own path).
        return runCatching {
            contentResolver.openFileDescriptor(uri, "r")?.use { fd ->
                android.system.Os.readlink("/proc/self/fd/${fd.fd}")
            }
        }.getOrNull()?.let { path ->
            // (shared storage can come back by its other names: all the same files)
            listOf(path, path.replaceFirst(Regex("^/mnt/user/\\d+/"), "/storage/"), path.replaceFirst(Regex("^/data/media/(\\d+)/"), "/storage/emulated/$1/"))
                .firstOrNull { it.startsWith("/") && File(it).canRead() }
        }
    }

    /**
     * Installs a game from its GOG offline installer (setup .exe, with any .bin parts beside it): the game's files are
     * unpacked into PocketKiln/<game> on the phone's storage, then the game is recognised there as when a folder is added.
     */
    private fun installFromGog(uri: Uri) {
        if (!Environment.isExternalStorageManager()) {
            AlertDialog.Builder(this).setTitle("File access needed")
                .setMessage("PocketKiln reads the installer and writes the game's files directly on your storage. Tap \"Allow\" on the banner first, then try again.")
                .setPositiveButton("OK", null).show()
            return
        }
        val setup = documentPath(uri)?.let { File(it) }?.takeIf { it.canRead() }
        if (setup == null) {
            AlertDialog.Builder(this).setTitle("Can't open the installer")
                .setMessage("Pick the installer from the phone's own storage (for example Downloads), with its .bin files in the same folder.")
                .setPositiveButton("OK", null).show()
            return
        }
        if (pendingPatch == null && setup.extension.lowercase() in setOf("ccd", "cue", "iso")) { installDisc(setup); return }
        setBusy("Reading the installer…")
        io.execute {
            pendingPatch?.let { (dir, cfg) -> pendingPatch = null; installIs3(setup, dir, cfg, patch = true); return@execute }
            val info = Kiln.innoInfo(setup.path)
            if (info.startsWith("!") && !Kiln.is3List(setup.path).startsWith("!")) { installIs3(setup, null, null, patch = false); return@execute }
            if (info.startsWith("!")) {
                ui.post { setIdle(); AlertDialog.Builder(this).setTitle("Not supported").setMessage(info.substring(1)).setPositiveButton("OK", null).show() }
                return@execute
            }
            val f = info.split('\t')
            val title = f[0].ifBlank { setup.nameWithoutExtension }
            val bytes = f.getOrNull(3)?.toLongOrNull() ?: 0L
            val folderName = title.replace(Regex("[^A-Za-z0-9 ._-]"), "").trim().ifEmpty { "Game" }
            val out = File(Environment.getExternalStorageDirectory(), "PocketKiln/$folderName")
            val free = Environment.getExternalStorageDirectory().usableSpace
            if (bytes > free) {
                ui.post {
                    setIdle()
                    AlertDialog.Builder(this).setTitle("Not enough space")
                        .setMessage("$title needs %.1f GB free, and the phone has %.1f GB.".format(bytes / 1e9, free / 1e9))
                        .setPositiveButton("OK", null).show()
                }
                return@execute
            }
            post("Installing $title…")
            val t0 = System.currentTimeMillis()
            var lastUi = 0L
            val err = Kiln.innoExtract(setup.path, out.path) { _, done, total ->
                val now = System.currentTimeMillis()
                if (now - lastUi > 250) {
                    lastUi = now
                    val pct = if (total > 0) (done * 100 / total).toInt() else 0
                    post("Installing $title… $pct%")
                }
            }
            if (err.isNotEmpty()) {
                ui.post { setIdle(); AlertDialog.Builder(this).setTitle("Install failed").setMessage(err).setPositiveButton("OK", null).show() }
                return@execute
            }
            android.util.Log.i("PocketKiln", "installed $title from the GOG installer in ${(System.currentTimeMillis() - t0) / 1000}s")
            ui.post { setIdle(); addInstalledFolder(out) }
        }
    }

    /** A game's CD image (.ccd + .img, .cue + .bin, .iso): the disc's files go into a folder of their own, with its
     *  music tracks (cdda.bin, cdda.toc) for games that play them from the CD. */
    private fun installDisc(image: File) {
        val name = image.nameWithoutExtension.replace(Regex("[^A-Za-z0-9 ._-]"), " ").replace(Regex("\\s+"), " ").trim().ifEmpty { "CD" }
        val out = File(Environment.getExternalStorageDirectory(), "PocketKiln/$name")
        val need = image.parentFile?.listFiles()?.filter { it.nameWithoutExtension == image.nameWithoutExtension }?.sumOf { it.length() } ?: 0L
        val free = Environment.getExternalStorageDirectory().usableSpace
        if (need > free) {
            AlertDialog.Builder(this).setTitle("Not enough space")
                .setMessage("The disc needs about %.1f GB free, and the phone has %.1f GB.".format(need / 1e9, free / 1e9))
                .setPositiveButton("OK", null).show()
            return
        }
        setBusy("Copying the disc…")
        io.execute {
            var lastUi = 0L
            val err = Kiln.discExtract(image.path, out.path) { _, done, total ->
                val now = System.currentTimeMillis()
                if (now - lastUi > 250) {
                    lastUi = now
                    post("Copying the disc… ${if (total > 0) (done * 100 / total).toInt() else 0}%")
                }
            }
            if (err.isNotEmpty()) {
                ui.post { setIdle(); AlertDialog.Builder(this).setTitle("Can't read the disc").setMessage(err).setPositiveButton("OK", null).show() }
                return@execute
            }
            android.util.Log.i("PocketKiln", "copied the disc ${image.name} to $out")
            ui.post { setIdle(); addInstalledFolder(out) }
        }
    }

    /** An installer picked for its update: the folder the game went into, and the game. */
    private var pendingPatch: Pair<File, GameConfig>? = null

    /**
     * Installs a game from an InstallShield 3 setup .exe (games from around 2000), on the io thread. The game is
     * recognised by its exe among the installer's files, and its config says which folder each of the installer's
     * groups goes into. A game with an official update then asks for the update's installer, which goes over it
     * ([patch]: this is that one, into [into]).
     */
    private fun installIs3(setup: File, into: File?, known: GameConfig?, patch: Boolean) {
        val list = Kiln.is3List(setup.path)
        if (list.startsWith("!")) {
            ui.post { setIdle(); AlertDialog.Builder(this).setTitle("Not supported").setMessage(list.substring(1)).setPositiveButton("OK", null).show() }
            return
        }
        val lines = list.split('\n')
        val bytes = lines[0].split('\t').getOrNull(1)?.toLongOrNull() ?: 0L
        val names = lines.drop(1).map { it.substringAfter('\t').lowercase() }.toSet()
        val cfg = known ?: catalog.firstOrNull { it.is3 != null && it.exe.substringAfterLast('/').lowercase() in names }
        val title = cfg?.title ?: setup.nameWithoutExtension.substringBefore('_')
        val out = into ?: File(Environment.getExternalStorageDirectory(),
            "PocketKiln/" + title.replace(Regex("[^A-Za-z0-9 ._-]"), "").trim().ifEmpty { "Game" })
        val free = Environment.getExternalStorageDirectory().usableSpace
        if (bytes > free) {
            ui.post {
                setIdle()
                AlertDialog.Builder(this).setTitle("Not enough space")
                    .setMessage("$title needs %.1f GB free, and the phone has %.1f GB.".format(bytes / 1e9, free / 1e9))
                    .setPositiveButton("OK", null).show()
            }
            return
        }
        val what = if (patch) "$title's update" else title
        post("Installing $what…")
        var lastUi = 0L
        val err = Kiln.is3Extract(setup.path, out.path, cfg?.is3?.groups ?: "", if (patch) cfg?.is3?.keep ?: "" else "") { _, done, total ->
            val now = System.currentTimeMillis()
            if (now - lastUi > 250) {
                lastUi = now
                post("Installing $what… ${if (total > 0) (done * 100 / total).toInt() else 0}%")
            }
        }
        if (err.isNotEmpty()) {
            ui.post { setIdle(); AlertDialog.Builder(this).setTitle("Install failed").setMessage(err).setPositiveButton("OK", null).show() }
            return
        }
        val patchName = cfg?.is3?.patchName ?: ""
        if (!patch && cfg != null && patchName.isNotEmpty()) {
            ui.post {
                setIdle()
                AlertDialog.Builder(this).setTitle("Now the update")
                    .setMessage("$title is installed. PocketKiln runs it with its official update, so pick the update's installer next ($patchName).")
                    .setPositiveButton("Pick the Update") { _, _ -> pendingPatch = out to cfg; pickInstaller() }
                    .setNegativeButton("Later") { _, _ -> addInstalledFolder(out) }
                    .setCancelable(false).show()
            }
            return
        }
        ui.post { setIdle(); addInstalledFolder(out) }
    }

    /** Adds a game from a folder PocketKiln unpacked itself (same checks as a picked folder). */
    private fun addInstalledFolder(dir: File) {
        setBusy("Looking for a supported game…")
        io.execute {
            // every supported game in the folder (a game and its expansion can share one)
            val found = mutableListOf<GameConfig>()
            val wrong = mutableListOf<Pair<GameConfig, String>>()
            for (cfg in catalog.filter { !it.fromFile }) {
                val exe = File(dir, cfg.exe).takeIf { it.isFile } ?: continue
                post("Checking ${exe.name}…")
                val dest = File(gameDir(cfg.id), cfg.exe).apply { parentFile?.mkdirs() }
                val hash = copyAndHash(Uri.fromFile(exe), dest)
                if (hash !in cfg.sha1s) { dest.delete(); wrong += cfg to hash; continue }
                getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .putString("tree_${cfg.id}", Uri.fromFile(dir).toString())
                    .putString("path_${cfg.id}", dir.path).apply()
                found += cfg
            }
            val m = found.firstOrNull()
            if (m == null && wrong.isEmpty()) {
                offerTry(listOf(dir to Uri.fromFile(dir).toString()), "The game was installed to ${dir.path}, but it isn't one PocketKiln supports yet.")
                return@execute
            }
            ui.post {
                setIdle()
                if (m == null) {
                    showWrongVersion(wrong, "It was installed to ${dir.path}.")
                } else {
                    section = m.section
                    refreshLibrary()
                    showSheet(m)
                }
            }
            if (m != null && !m.isWin64 && !m.hasModules && !m.isConsole) runAnalysis(m)
        }
    }

    // ---------------------------------------------------------------- Steam

    /** The player's Steam account: signed in (and signing out), or the ways to sign in. */
    private fun showSteamAccount(then: (() -> Unit)? = null) {
        val p = sheetPanel()
        val d = bottomSheet(p)
        p.addView(Ui.text(this, "Steam", 20f, Ui.TEXT, bold = true))
        val account = SteamAccount.accountName(this)
        if (account != null) {
            p.addView(Ui.text(this, "Signed in as $account. Games on Steam can be downloaded from their page.", 14f, Ui.TEXT_DIM).apply { setPadding(0, dp(8f), 0, 0) })
            p.addView(Ui.button(this, "Download Another Steam Game", R.drawable.ic_download, true) { d.dismiss(); askSteamApp() },
                LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(18f) })
            p.addView(Ui.text(this, "For a game PocketKiln doesn't support yet: its files are downloaded to look at, by its Steam app ID or store link.",
                12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(8f), dp(4f), 0) })
            p.addView(Ui.button(this, "Sign Out", R.drawable.ic_account, false) {
                AlertDialog.Builder(this).setTitle("Sign out of Steam?")
                    .setMessage("Games already downloaded stay. Downloading needs signing in again.")
                    .setPositiveButton("Sign Out") { _, _ -> io.execute { SteamAccount.signOut(applicationContext) }; d.dismiss() }
                    .setNegativeButton("Cancel", null).show()
            }, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(12f) })
            d.show()
            return
        }
        fun field(hint: String, password: Boolean) = EditText(this).apply {
            this.hint = hint
            setHintTextColor(Ui.TEXT_DIM)
            setTextColor(Ui.TEXT)
            textSize = 15f
            isSingleLine = true
            inputType = if (password) android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD
                else android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
            background = Ui.panel(this@MainActivity, 12f)
            setPadding(dp(14f), dp(12f), dp(14f), dp(12f))
        }
        val user = field("Steam account name", false)
        val pass = field("Password", true)
        val lp = { LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(12f) } }
        p.addView(Ui.text(this, "Sign in to download games you own on Steam.", 14f, Ui.TEXT_DIM).apply { setPadding(0, dp(8f), 0, 0) })
        p.addView(user, lp())
        p.addView(pass, lp())
        p.addView(Ui.button(this, "Sign In", R.drawable.ic_account, true) {
            val u = user.text.toString().trim()
            val pw = pass.text.toString()
            if (u.isEmpty() || pw.isEmpty()) return@button
            d.dismiss()
            steamSignIn("Signing in to Steam…", then) { prompts -> SteamAccount.signInWithPassword(applicationContext, u, pw, prompts) }
        }, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(18f) })
        p.addView(Ui.button(this, "Sign In with a QR Code", R.drawable.ic_phone, false) {
            d.dismiss()
            steamSignIn("Starting QR sign-in…", then) { prompts -> SteamAccount.signInWithQr(applicationContext, prompts) }
        }, lp())
        p.addView(Ui.text(this, "Your password only goes to Steam. PocketKiln keeps Steam's sign-in token, encrypted on this phone, so you stay signed in; signing out forgets it.",
            12f, Ui.TEXT_DIM).apply { setPadding(dp(4f), dp(12f), dp(4f), 0) })
        d.show()
    }

    /** Runs a sign-in off the main thread, answering Steam Guard and QR prompts here; then [then], if any. */
    private fun steamSignIn(busy: String, then: (() -> Unit)?, signIn: (SteamAccount.Prompts) -> String) {
        setBusy(busy)
        var qrDialog: AlertDialog? = null
        var qrImage: android.widget.ImageView? = null
        val prompts = object : SteamAccount.Prompts {
            override fun code(email: String?, previousWasWrong: Boolean): String? {
                val latch = java.util.concurrent.CountDownLatch(1)
                var answer: String? = null
                ui.post {
                    val edit = EditText(this@MainActivity).apply {
                        isSingleLine = true
                        inputType = android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS
                        hint = "Code"
                    }
                    val where = if (email == null) "the Steam app on your phone (Steam Guard)" else "the email Steam sent to $email"
                    AlertDialog.Builder(this@MainActivity).setTitle(if (previousWasWrong) "That code was wrong" else "Steam Guard code")
                        .setMessage("Enter the code from $where.")
                        .setView(FrameLayout(this@MainActivity).apply { setPadding(dp(20f), 0, dp(20f), 0); addView(edit) })
                        .setCancelable(false)
                        .setPositiveButton("OK") { _, _ -> answer = edit.text.toString().trim(); latch.countDown() }
                        .setNegativeButton("Cancel") { _, _ -> latch.countDown() }
                        .show()
                }
                latch.await()
                if (answer != null) post("Signing in to Steam…")
                return answer?.takeIf { it.isNotEmpty() }
            }
            override fun approveOnPhone() { post("Approve the sign-in in the Steam app on your phone…") }
            override fun qr(url: String) {
                ui.post {
                    val bmp = qrBitmap(url, dp(260f))
                    qrImage?.setImageBitmap(bmp)?.also { return@post }
                    setIdle()
                    val img = android.widget.ImageView(this@MainActivity).apply { setImageBitmap(bmp); setPadding(0, dp(12f), 0, 0) }
                    qrImage = img
                    qrDialog = AlertDialog.Builder(this@MainActivity).setTitle("Scan with the Steam app")
                        .setMessage("In the Steam app on your phone or another device: Steam Guard, then the QR scanner.")
                        .setView(img)
                        .setNegativeButton("Cancel") { _, _ -> io.execute { SteamAccount.cancel() } }
                        .setCancelable(false)
                        .show()
                }
            }
        }
        io.execute {
            val r = runCatching { signIn(prompts) }
            ui.post {
                qrDialog?.dismiss()
                setIdle()
                r.onSuccess { name ->
                    Toast.makeText(this, "Signed in to Steam as $name", Toast.LENGTH_SHORT).show()
                    refreshLibrary()
                    then?.invoke()
                }.onFailure { e ->
                    AlertDialog.Builder(this).setTitle("Couldn't sign in").setMessage(e.message ?: e.toString()).setPositiveButton("OK", null).show()
                }
            }
        }
    }

    /** A QR code as a bitmap, black on white, [size] pixels square. */
    private fun qrBitmap(text: String, size: Int): android.graphics.Bitmap {
        val m = com.google.zxing.qrcode.QRCodeWriter().encode(text, com.google.zxing.BarcodeFormat.QR_CODE, size, size,
            mapOf(com.google.zxing.EncodeHintType.MARGIN to 2))
        val px = IntArray(m.width * m.height) { i -> if (m.get(i % m.width, i / m.width)) 0xFF000000.toInt() else 0xFFFFFFFF.toInt() }
        return android.graphics.Bitmap.createBitmap(px, m.width, m.height, android.graphics.Bitmap.Config.ARGB_8888)
    }

    /** Any game on the player's Steam account, by its app ID or store link (store.steampowered.com/app/<id>/...). */
    private fun askSteamApp() {
        val edit = EditText(this).apply { isSingleLine = true; hint = "862570 or a store link" }
        AlertDialog.Builder(this).setTitle("Download a Steam game")
            .setMessage("Its Steam app ID, or its Steam store page's link.")
            .setView(FrameLayout(this).apply { setPadding(dp(20f), 0, dp(20f), 0); addView(edit) })
            .setPositiveButton("Download") { _, _ ->
                val t = edit.text.toString().trim()
                val id = (Regex("/app/(\\d+)").find(t)?.groupValues?.get(1) ?: t.takeIf { it.all(Char::isDigit) })?.toIntOrNull()
                if (id == null || id <= 0) {
                    AlertDialog.Builder(this).setTitle("Not an app ID").setMessage("That isn't a Steam app ID or store link.").setPositiveButton("OK", null).show()
                } else {
                    val known = catalog.firstOrNull { it.steamApp == id && !it.isIphone }
                    if (known != null) downloadFromSteam(known) else downloadSteamApp(id, "Steam app $id", null, "app-$id")
                }
            }
            .setNegativeButton("Cancel", null).show()
    }

    /** Downloads a game from the player's Steam account into PocketKiln/Steam/<name>, then adds it like any folder. */
    private fun downloadFromSteam(cfg: GameConfig) =
        downloadSteamApp(cfg.steamApp, name(cfg), cfg.isWin64, name(cfg).replace(Regex("[^A-Za-z0-9 ._-]"), "").trim().ifEmpty { "Game" })

    private fun downloadSteamApp(appId: Int, title: String, win64: Boolean?, folder: String) {
        if (SteamAccount.accountName(this) == null) { showSteamAccount { downloadSteamApp(appId, title, win64, folder) }; return }
        if (!Environment.isExternalStorageManager()) {
            AlertDialog.Builder(this).setTitle("File access needed")
                .setMessage("PocketKiln writes the game's files directly on your storage. Tap \"Allow\" on the banner first, then try again.")
                .setPositiveButton("OK", null).show()
            return
        }
        val out = File(Environment.getExternalStorageDirectory(), "PocketKiln/Steam/$folder")
        setBusy("Signing in to Steam…")
        window.addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        io.execute {
            val t0 = System.currentTimeMillis()
            var lastUi = 0L
            val r = runCatching {
                post("Downloading $title from Steam…")
                SteamAccount.download(applicationContext, appId, win64, out) { pct ->
                    val now = System.currentTimeMillis()
                    if (now - lastUi > 250) { lastUi = now; post("Downloading $title from Steam… $pct%") }
                }
            }
            ui.post {
                window.clearFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                setIdle()
                r.onSuccess {
                    android.util.Log.i("PocketKiln", "downloaded $title (Steam app $appId) in ${(System.currentTimeMillis() - t0) / 1000}s")
                    addInstalledFolder(out)   // a game PocketKiln doesn't know is offered to be tried
                }.onFailure { e ->
                    android.util.Log.w("PocketKiln", "Steam download of $title failed", e)
                    AlertDialog.Builder(this).setTitle("Download failed")
                        .setMessage((e.message ?: e.toString()) + "\n\nWhat was downloaded is kept in ${out.path}; downloading again carries on from there.")
                        .setPositiveButton("OK", null).show()
                }
            }
        }
    }

    /** The game's .app folder, unpacked from the .ipa when it was added. */
    private fun iosApp(cfg: GameConfig): File? = gameDir(cfg.id).listFiles()?.firstOrNull { it.isDirectory && it.name.endsWith(".app") }

    private fun iosExe(cfg: GameConfig) = File(iosApp(cfg) ?: File(gameDir(cfg.id), "missing.app"), cfg.exe)

    /**
     * Adds an iPhone game: unpacks the .ipa's app into the game's folder (it stays on this phone) and
     * recognises it by its bundle identifier. The app's iTunes artwork becomes the cover.
     */
    private fun xnaDir(cfg: GameConfig) = File(gameDir(cfg.id), "xna")

    /** Adds an XNA indie game from its Xbox 360 package (or a .zip with it inside): unpacked into the game's folder. */
    private fun importXna(uri: Uri) {
        setBusy("Unpacking the game…")
        io.execute {
            val picked = File(filesDir, "games/.import.xbox")
            val inner = File(filesDir, "games/.import.package")
            val out = File(filesDir, "games/.import.xna")
            val result = runCatching {
                picked.parentFile?.mkdirs()
                contentResolver.openInputStream(uri)!!.use { i -> picked.outputStream().use { i.copyTo(it) } }
                out.deleteRecursively()
                out.mkdirs()
                val g = XnaPackage.unpack(XnaPackage.find(picked, inner), out)
                val hash = sha1(File(out, g.exe))
                val cfg = catalog.filter { it.isXna }.firstOrNull { hash in it.sha1s && it.exe.equals(g.exe, true) }
                    ?: error("${g.title.ifEmpty { "This" }} is an XNA indie game, but not one PocketKiln has been set up for yet.\n\n${g.exe.substringAfterLast('/')}\nSHA-1: $hash")
                val dir = xnaDir(cfg)
                dir.deleteRecursively()
                if (!out.renameTo(dir)) error("Couldn't move the game into place.")
                getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("tree_${cfg.id}", uri.toString()).putString("path_${cfg.id}", dir.path)
                    .putBoolean("trial_${cfg.id}", g.trial).apply()
                cfg
            }
            picked.delete(); inner.delete(); out.deleteRecursively()
            ui.post {
                setIdle()
                result.onSuccess { cfg -> section = "xna"; refreshLibrary(); showSheet(cfg) }
                    .onFailure { e ->
                        AlertDialog.Builder(this).setTitle("Can't add this game").setMessage(e.message ?: e.toString())
                            .setPositiveButton("OK", null).show()
                    }
            }
        }
    }

    private fun playXna(cfg: GameConfig) {
        setBusy("Starting…")
        io.execute {
            val libs = runCatching { XnaPackage.libraries(this) }.getOrNull()
            ui.post {
                setIdle()
                if (libs == null) {
                    AlertDialog.Builder(this).setTitle("Can't start this game")
                        .setMessage("This copy of PocketKiln was built without the .NET runtime XNA games need, or there's no room left on the phone to unpack it.")
                        .setPositiveButton("OK", null).show()
                    return@post
                }
                saveDir(cfg).mkdirs()
                startPc(cfg, File(""), xnaDir(cfg).path, getSharedPreferences(PREFS, MODE_PRIVATE))
            }
        }
    }

    /** Adds a J2ME game from its .jar: recognised by its SHA-1, copied into the game's folder to be built. */
    private fun importJar(uri: Uri) {
        setBusy("Checking the .jar…")
        io.execute {
            val tmp = File(filesDir, "games/.import.jar")
            val result = runCatching {
                tmp.parentFile?.mkdirs()
                val hash = copyAndHash(uri, tmp)
                val cfg = catalog.filter { it.isJ2me }.firstOrNull { hash in it.sha1s } ?: run {
                    val name = J2meBuilder.manifest(tmp)["MIDlet-Name"]
                    val same = name?.let { n -> catalog.filter { it.isJ2me }.firstOrNull { c -> name(c).equals(n, true) || c.title.startsWith(n, true) } }
                    if (same != null) error("This is ${same.title}, but a different build from the one PocketKiln supports. J2ME games came in a " +
                        "different build for each phone, with its own screen size and keys.\n\nYou need ${same.version.ifEmpty { "the build listed on the game's page" }}." +
                        "\n\nYour copy's SHA-1: $hash")
                    if (name == null) error("That file isn't a J2ME game (.jar) PocketKiln knows.")
                    // not on the list: it can be added as the player's own, kept on this phone (see addOwnJar)
                    val own = File(filesDir, "games/.own.jar")
                    own.delete()
                    if (!tmp.renameTo(own)) error("Couldn't keep the .jar.")
                    throw OwnJar(own, uri, hash, J2meBuilder.manifest(own))
                }
                val dir = gameDir(cfg.id)
                val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
                // a different .jar needs converting again
                if (prefs.getString("sha1_${cfg.id}", null) != hash) {
                    File(dir, J2meBuilder.OUT).let { it.setWritable(true); it.delete() }
                    File(dir, "build.json").delete()
                }
                val dest = File(dir, J2meBuilder.JAR)
                dest.delete()
                if (!tmp.renameTo(dest)) error("Couldn't move the game into place.")
                prefs.edit().putString("tree_${cfg.id}", uri.toString()).putString("sha1_${cfg.id}", hash).apply()
                cfg
            }
            tmp.delete()
            ui.post {
                setIdle()
                result.onSuccess { cfg -> section = "j2me"; refreshLibrary(); showSheet(cfg) }
                    .onFailure { e ->
                        if (e is OwnJar) { offerOwnJar(e); return@onFailure }
                        AlertDialog.Builder(this).setTitle("Can't add this game").setMessage(e.message ?: e.toString())
                            .setPositiveButton("OK", null).show()
                    }
            }
        }
    }

    /** A J2ME game that isn't on PocketKiln's list, kept until the player decides whether to add it as their own. */
    private class OwnJar(val jar: File, val uri: Uri, val hash: String, val manifest: Map<String, String>) : Exception()

    /**
     * A J2ME game that isn't on the list, added as the player's own: its config is made here and kept on this phone
     * only (with the games being tried), never in PocketKiln's list. The player picks the screen size it was made for
     * (a guess from its manifest first); the controls are a phone's keys: the d-pad, 5, 1, 3, 7 and 9, the soft keys,
     * star, 0 and hash. A touch phone's build (no keypad, sideways) also gets taps on its screen.
     */
    private fun offerOwnJar(o: OwnJar) {
        val name = o.manifest["MIDlet-Name"] ?: "J2ME game"
        val sideways = o.manifest["Nokia-MIDlet-App-Orientation"].equals("landscape", true)
        val noKeypad = o.manifest["Nokia-MIDlet-On-Screen-Keypad"].equals("no", true)
        val sizes = mutableListOf(640 to 360, 360 to 640, 480 to 800, 800 to 480, 240 to 400, 400 to 240, 320 to 240,
            240 to 320, 176 to 220, 176 to 208, 132 to 176, 128 to 160, 128 to 128)
        val guess = when {
            noKeypad && sideways -> 640 to 360
            noKeypad -> 360 to 640
            sideways -> 320 to 240
            else -> 240 to 320
        }
        sizes.remove(guess); sizes.add(0, guess)
        val labels = sizes.map { sz -> "${sz.first} x ${sz.second}" + if (sz == guess) "  (its manifest suggests this)" else "" }.toTypedArray()
        var pick = 0
        AlertDialog.Builder(this).setTitle("Add $name as your own game?")
            .setSingleChoiceItems(labels, 0) { _, i -> pick = i }
            .setPositiveButton("Add") { _, _ -> addOwnJar(o, name, sizes[pick], touch = noKeypad || sizes[pick].first >= 360 || sizes[pick].second >= 360) }
            .setNegativeButton("Cancel") { _, _ -> o.jar.delete() }
            .setOnCancelListener { o.jar.delete() }
            .show()
        Toast.makeText(this, "$name isn't on PocketKiln's list. Pick the screen size its build was made for: it stays on this phone only.", Toast.LENGTH_LONG).show()
    }

    private fun addOwnJar(o: OwnJar, name: String, size: Pair<Int, Int>, touch: Boolean) {
        setBusy("Adding $name…")
        io.execute {
            val id = "j2me-own-" + o.hash.take(10)
            fun btn(label: String, key: String, place: String, pad: String = "") =
                JSONObject().put("label", label).put("key", key).put("place", place).put("pad", pad)
            val buttons = JSONArray().put(btn("5", "5", "main", "A")).put(btn("1", "1", "main", "X")).put(btn("3", "3", "main", "B"))
                .put(btn("7", "7", "main", "LB")).put(btn("9", "9", "main", "RB"))
                .put(btn("Left soft", "soft_left", "top_left", "START")).put(btn("*", "*", "top_left", "LT"))
                .put(btn("Right soft", "soft_right", "top_right", "BACK")).put(btn("0", "0", "top_right", "Y")).put(btn("#", "#", "top_right", "RT"))
            val json = JSONObject()
                .put("id", id).put("title", "$name (J2ME)").put("platform", "j2me").put("exe", J2meBuilder.JAR).put("sha1", o.hash)
                .put("tried", true)
                .put("version", "your own build" + (o.manifest["MIDlet-Version"]?.let { " (version $it)" } ?: "") + ", ${size.first}x${size.second}")
                .put("notes", "Added by you: it isn't on PocketKiln's list, so its screen size and keys were set when you added it, " +
                    "and it stays on this phone only. The on-screen keys are a phone's: the d-pad, 5, 1, 3, 7, 9, the soft keys, star, 0 and hash" +
                    (if (touch) "; you can also tap the game's screen." else "."))
                .put("j2me", JSONObject().put("screen", JSONArray().put(size.first).put(size.second)).put("keys", "nokia")
                    .put("touch", touch).put("landscape", size.first > size.second).put("buttons", buttons))
                .put("controls", JSONArray()
                    .put(JSONObject().put("do", "D-pad").put("does", "The phone's d-pad (games that use 2, 4, 6 and 8 take it too)"))
                    .put(JSONObject().put("do", "5, 1, 3, 7, 9, *, 0, #").put("does", "The phone's keys, as the game's help describes them"))
                    .put(JSONObject().put("do", "Soft keys").put("does", "The keys under the phone's screen: menus, pause, back"))
                    .apply { if (touch) put(JSONObject().put("do", "Tap the game").put("does", "Touches its screen, as on a touch phone")) })
            GameDetect.save(filesDir, json)
            catalog = GameCatalog.load(this)
            val cfg = catalog.firstOrNull { it.id == id }
            val ok = cfg != null && run {
                val dir = gameDir(id)
                dir.mkdirs()
                File(dir, J2meBuilder.OUT).let { it.setWritable(true); it.delete() }
                File(dir, "build.json").delete()
                val dest = File(dir, J2meBuilder.JAR)
                dest.delete()
                o.jar.renameTo(dest)
            }
            if (ok) getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("tree_$id", o.uri.toString()).putString("sha1_$id", o.hash).apply()
            o.jar.delete()
            ui.post {
                setIdle()
                if (ok && cfg != null) { section = "j2me"; refreshLibrary(); showSheet(cfg) }
                else AlertDialog.Builder(this).setTitle("Can't add this game").setMessage("Couldn't keep its .jar.").setPositiveButton("OK", null).show()
            }
        }
    }

    private fun importIpa(uri: Uri) {
        setBusy("Unpacking the .ipa…")
        io.execute {
            val tmp = File(filesDir, "games/.import").apply { deleteRecursively(); mkdirs() }
            var untestedNote: String? = null
            val result = runCatching {
                var count = 0
                ZipInputStream(contentResolver.openInputStream(uri)!!.buffered(1 shl 16)).use { zip ->
                    val root = tmp.canonicalPath + File.separator
                    while (true) {
                        val e = zip.nextEntry ?: break
                        val out = File(tmp, e.name)
                        if (!out.canonicalPath.startsWith(root)) continue     // no paths outside the folder
                        if (e.isDirectory) { out.mkdirs(); continue }
                        out.parentFile?.mkdirs()
                        out.outputStream().use { zip.copyTo(it, 1 shl 16) }
                        if (++count % 200 == 0) post("Unpacking the .ipa… ($count files)")
                    }
                }
                val app = File(tmp, "Payload").listFiles()?.firstOrNull { it.isDirectory && it.name.endsWith(".app") }
                    ?: error("That file isn't an iPhone app (.ipa): it has no Payload folder.")
                val plist = File(app, "Info.plist").takeIf { it.exists() }?.readBytes() ?: error("The app has no Info.plist.")
                // binary and XML plists both hold the identifier as plain text
                val text = String(plist, Charsets.ISO_8859_1)
                val cfg = catalog.filter { it.isIphone }.firstOrNull { c ->
                    File(app, c.exe).exists() && text.contains(c.bundleId) && (!c.tried || sha1(File(app, c.exe)) in c.sha1s)
                } ?: run {
                    // not on the list: whether the iPhone recompiler could have a go
                    val found = GameDetect.detectIos(app)
                    val json = found.config ?: error("This game isn't on PocketKiln's list of iPhone games, and it can't be tried: ${found.why}")
                    val staged = File(filesDir, "games/.tried-ipa").apply { deleteRecursively(); mkdirs() }
                    if (!app.renameTo(File(staged, app.name))) error("Couldn't move the game into place.")
                    File(tmp, "iTunesArtwork").takeIf { it.exists() }?.copyTo(File(staged, "iTunesArtwork"))
                    throw TryIpa(found, json, File(staged, app.name), uri.toString())
                }
                post("Checking ${name(cfg)}…")
                val sha = sha1(File(app, cfg.exe))
                // another version is let through (iPhone games have nothing version-specific in their configs), with a note
                if (sha !in cfg.sha1s) untestedNote = "This is a different version of ${cfg.title} from the one tested " +
                    "(${cfg.version.ifEmpty { "see the game's page" }}). It will probably work, but if it doesn't, that version is the one to try."
                val dir = gameDir(cfg.id)
                val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
                dir.listFiles()?.filter { it.name.endsWith(".app") }?.forEach { it.deleteRecursively() }
                // a different executable needs building again
                if (prefs.getString("sha1_${cfg.id}", null) != sha) {
                    File(dir, GameBuilder.LIB_NAME).delete()
                    File(dir, "build.json").delete()
                }
                if (!app.renameTo(File(dir, app.name))) error("Couldn't move the game into place.")
                File(tmp, "iTunesArtwork").takeIf { it.exists() }?.let { art ->
                    val f = Covers.file(this, cfg.id)
                    f.parentFile?.mkdirs()
                    if (android.graphics.BitmapFactory.decodeFile(art.path) != null) art.copyTo(f, overwrite = true)
                }
                prefs.edit().putString("tree_${cfg.id}", uri.toString()).putString("sha1_${cfg.id}", sha).apply()
                cfg
            }
            tmp.deleteRecursively()
            ui.post {
                setIdle()
                result.onSuccess { cfg ->
                    section = "iphone"; refreshLibrary(); showSheet(cfg)
                    untestedNote?.let { AlertDialog.Builder(this).setTitle("Untested version").setMessage(it).setPositiveButton("OK", null).show() }
                }
                    .onFailure { e ->
                        if (e is TryIpa) {
                            AlertDialog.Builder(this).setTitle("Try this game?")
                                .setMessage("This iPhone game isn't on PocketKiln's list, but it's a ${e.found.engine} app, which the iPhone recompiler " +
                                    "can take. You can try building and playing it: it may not build, start or play properly. Its page has a " +
                                    "Share Log button, for what worked and what's missing.")
                                .setPositiveButton("Try It") { _, _ -> addTriedIpa(e) }
                                .setNegativeButton("Cancel") { _, _ -> File(filesDir, "games/.tried-ipa").deleteRecursively() }
                                .setCancelable(false).show()
                            return@onFailure
                        }
                        AlertDialog.Builder(this).setTitle("Can't add this game").setMessage(e.message ?: e.toString())
                            .setPositiveButton("OK", null).show()
                    }
            }
        }
    }

    private fun sha1(f: File): String {
        val md = MessageDigest.getInstance("SHA-1")
        f.inputStream().use { input ->
            val buf = ByteArray(1 shl 20)
            while (true) { val n = input.read(buf); if (n < 0) break; md.update(buf, 0, n) }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    /** Filesystem path for a folder picked through the document tree (internal or external storage). */
    private fun treePath(tree: Uri, dir: DocumentFile): String? {
        val id = runCatching { DocumentsContract.getDocumentId(dir.uri) }.getOrNull()
            ?: runCatching { DocumentsContract.getTreeDocumentId(tree) }.getOrNull() ?: return null
        return resolveStoragePath(id)
    }

    /** Recompiled game library: a personal build bundled in the APK, or one compiled on this phone. */
    private fun gameLibrary(cfg: GameConfig): File? {
        if (cfg.isIphone) return GameBuilder.builtIosLibrary(gameDir(cfg.id))
        if (cfg.isVita) return GameBuilder.builtVitaLibrary(gameDir(cfg.id))
        if (cfg.isPs3) return GameBuilder.builtPs3Library(gameDir(cfg.id))
        if (cfg.isPs2) return GameBuilder.builtPs2Library(gameDir(cfg.id))
        if (cfg.isJ2me) return J2meBuilder.built(gameDir(cfg.id))
        val bundled = File(applicationInfo.nativeLibraryDir, "libkiln_${cfg.id.replace('-', '_')}.so")
        if (bundled.exists()) return bundled
        return GameBuilder.builtFor(gameDir(cfg.id), cfg)
    }

    /** A GameMaker game's data.win, read from the game folder when the game is built (its scripts become C too). */
    private fun gameMakerData(cfg: GameConfig): File? {
        if ("data.win" !in cfg.requires) return null
        val path = getSharedPreferences(PREFS, MODE_PRIVATE).getString("path_${cfg.id}", "") ?: ""
        return File(path, "data.win")
    }

    /** The game's config, copied out of the app's assets for the native side. */
    private fun configFile(cfg: GameConfig): File {
        val f = File(gameDir(cfg.id), "game.json")
        var text = GameCatalog.configText(this, cfg)
        // code the game unpacked when it ran: more modules, by full path (after the game folder's own)
        val unpacked = GameBuilder.unpackedCode(gameDir(cfg.id))
        if (unpacked.isNotEmpty() && !cfg.isWin64) runCatching {
            val j = JSONObject(text)
            val mods = j.optJSONArray("modules") ?: JSONArray().also { j.put("modules", it) }
            val have = (0 until mods.length()).map { mods.getString(it).substringAfterLast('/').lowercase() }
            unpacked.filter { it.name.lowercase() !in have }.forEach { mods.put(it.path) }
            text = j.toString()
        }
        f.writeText(text)
        return f
    }

    /** The PC game last started from here: when the player is back, it may have unpacked code that has to be built in. */
    private var playedPc: GameConfig? = null

    /**
     * A game that unpacked more of its own code when it ran ends itself, and has to be built again with that code
     * before it plays. Asks to; true when it asked.
     */
    private fun askToBuildUnpacked(cfg: GameConfig): Boolean {
        if (cfg.isWin64 || !GameBuilder.unpackedPending(gameDir(cfg.id))) return false
        val names = GameBuilder.unpackedCode(gameDir(cfg.id)).joinToString(", ") { it.name }
        AlertDialog.Builder(this).setTitle("One more build needed")
            .setMessage("${cfg.title} keeps some of its code packed inside its data and unpacked it when it started ($names). " +
                "It has to be built once more with that code included. Most of the first build is kept, so this one is quicker.")
            .setPositiveButton("Build") { _, _ -> startBuild(cfg) }
            .setNegativeButton("Not now", null).show()
        return true
    }

    private fun play(cfg: GameConfig) {
        if (cfg.isGodot) { playGodot(cfg); return }
        if (cfg.isOhr) { playOhr(cfg); return }
        if (cfg.isRgss) { playRgss(cfg); return }
        if (cfg.isWiiuWeb) { playWiiu(cfg); return }
        if (cfg.isElectron) { playElectron(cfg); return }
        if (cfg.isJ2me) { playJ2me(cfg); return }
        if (cfg.isXna) { playXna(cfg); return }
        val lib = gameLibrary(cfg) ?: return
        if (cfg.isIphone) {
            val app = iosApp(cfg) ?: return
            startActivity(Intent(this, IosGameActivity::class.java)
                .putExtra("library", lib.path)
                .putExtra("exe", File(app, cfg.exe).path)
                .putExtra("bundle", app.path)
                .putExtra("docs", File(gameDir(cfg.id), "Documents").path)
                .putExtra("texUpscale", getSharedPreferences(PREFS, MODE_PRIVATE).getInt("ios_tex_upscale_${cfg.id}", 1))
                .putExtra("renderScale", getSharedPreferences(PREFS, MODE_PRIVATE).getInt("ios_render_scale_${cfg.id}", 1))
                .putExtra("logDir", LogReport.prepareRun(this, cfg.id).path))
            return
        }
        if (cfg.isPs2) {
            // the PS2 player has a process of its own (Ps2GameActivity) and reads the game's disc image where it is
            val iso = ps2Disc(cfg)
            if (!Environment.isExternalStorageManager() || !iso.isFile) {
                AlertDialog.Builder(this).setTitle("Disc image not found")
                    .setMessage("Couldn't open ${iso.path}. Make sure file access is allowed and the storage is connected, or add the game's folder again.")
                    .setPositiveButton("OK", null).show()
                return
            }
            startActivity(Intent(this, Ps2GameActivity::class.java)
                .putExtra("library", lib.path)
                .putExtra("disc", iso.path)
                .putExtra("save", saveDir(cfg).apply { mkdirs() }.path)
                .putExtra("logDir", LogReport.prepareRun(this, cfg.id).path))
            return
        }
        if (askToBuildUnpacked(cfg)) return
        playedPc = cfg
        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
        var path = prefs.getString("path_${cfg.id}", "") ?: ""
        if (!Environment.isExternalStorageManager()) {
            AlertDialog.Builder(this).setTitle("File access needed")
                .setMessage("PocketKiln reads the game's files directly from your storage. Tap \"Allow\" on the banner first.")
                .setPositiveButton("OK", null).show()
            return
        }
        if (path.isEmpty() || !File(path, cfg.exe).exists()) {
            val treeStr = prefs.getString("tree_${cfg.id}", null)
            val resolved = treeStr?.let { s ->
                val u = Uri.parse(s)
                val docId = runCatching { DocumentsContract.getDocumentId(u) }.getOrNull()
                    ?: runCatching { DocumentsContract.getTreeDocumentId(u) }.getOrNull()
                docId?.let { resolveStoragePath(it) }
            }
            if (!resolved.isNullOrEmpty() && File(resolved, cfg.exe).exists()) {
                path = resolved
                prefs.edit().putString("path_${cfg.id}", path).apply()
            }
        }
        if (path.isEmpty() || !File(path, cfg.exe).exists()) {
            AlertDialog.Builder(this).setTitle("Game folder not found")
                .setMessage("Couldn't open the game folder at \"$path\". Make sure the storage (or SD card / USB drive) is connected and file access is allowed, or add the game folder again.")
                .setPositiveButton("OK", null).show()
            return
        }
        if (cfg.isPs3) {
            // the PS3 player has a process of its own (Ps3GameActivity)
            startActivity(Intent(this, Ps3GameActivity::class.java)
                .putExtra("library", lib.path)
                .putExtra("gameId", cfg.id)
                .putExtra("eboot", File(path, cfg.exe).path)
                .putExtra("game", path)
                .putExtra("save", saveDir(cfg).apply { mkdirs() }.path)
                .putExtra("touchPad", cfg.touchPadJson)
                .putExtra("logDir", LogReport.prepareRun(this, cfg.id).path))
            return
        }
        if (cfg.isVita) {
            // the shaders the game is known to use, built before it draws (vita/runtime: the shader list)
            runCatching {
                assets.open("${cfg.id}.shaders.txt").use { inp ->
                    File(saveDir(cfg).parentFile, "shader_cache").apply { mkdirs() }.resolve("shipped_list.txt").outputStream().use { inp.copyTo(it) }
                }
            }
            // the Vita player has a process of its own (VitaGameActivity)
            startActivity(Intent(this, VitaGameActivity::class.java)
                .putExtra("library", lib.path)
                .putExtra("eboot", File(path, cfg.exe).path)
                .putExtra("game", path)
                .putExtra("save", saveDir(cfg).apply { mkdirs() }.path)
                .putExtra("logDir", LogReport.prepareRun(this, cfg.id).path)
                .putExtra("renderer", if (prefs.getBoolean("vulkan_${cfg.id}", false)) "vulkan" else "opengl"))
            return
        }
        startPc(cfg, lib, path, prefs)
    }

    /** Starts a game in the game process, asking first if another one is running there. */
    private fun startPc(cfg: GameConfig, lib: File, path: String, prefs: android.content.SharedPreferences) {
        val running = runningPcGame()
        if (running != null && running.first != cfg.id) {
            // one PC game at a time: the other one has to close first
            val other = GameCatalog.load(this).firstOrNull { it.id == running.first }?.title ?: "Another game"
            AlertDialog.Builder(this).setTitle("$other is still running")
                .setMessage("Close it and start ${cfg.title}? Anything not saved in $other will be lost.")
                .setPositiveButton("Close and start") { _, _ ->
                    android.os.Process.killProcess(running.second)
                    File(filesDir, GameActivity.RUNNING_FILE).delete()
                    whenGone(running.second) { withSteamStats(cfg) { launchPc(cfg, lib, path, prefs, fresh = true) } }
                }
                .setNegativeButton("Cancel", null).show()
            return
        }
        if (running == null) withSteamStats(cfg) { launchPc(cfg, lib, path, prefs, fresh = true) }
        else launchPc(cfg, lib, path, prefs, fresh = false)
    }

    // A Steam game, with the player signed in to Steam: cloud saves and anything unlocked on the phone and not sent yet
    // go to Steam, then Steam's cloud saves, achievements and stats come into the save folder, before the game starts. Steam gets a few seconds;
    // offline (or slow) the game starts anyway with what's on the phone.
    private fun withSteamStats(cfg: GameConfig, go: () -> Unit) {
        if (!SteamCloud.applies(cfg) || SteamAccount.accountName(this) == null) { go(); return }
        val save = File(gameDir(cfg.id), "save")
        val dlg = AlertDialog.Builder(this).setMessage("Getting your Steam achievements and cloud saves…").setCancelable(false).show()
        // 0 waiting for Steam, 1 writing what Steam sent (the game starts right after), 2 started without it
        val state = java.util.concurrent.atomic.AtomicInteger(0)
        var started = false
        val start = {
            if (!started) {
                started = true
                runCatching { dlg.dismiss() }
                go()
            }
        }
        Thread {
            // cloud saves first: they must be in place before the game reads them
            runCatching {
                if (SteamCloud.pending(this, cfg, save)) SteamCloud.push(this, cfg, save)
                SteamCloud.pull(this, cfg, save) { state.get() == 0 }
            }.onFailure { SteamStats.note(this, "${cfg.title}, cloud saves before playing: ${it.message ?: it.javaClass.simpleName}") }
            val r = runCatching {
                if (SteamStats.pending(this, cfg, save)) SteamStats.push(this, cfg, save)
                SteamStats.pull(this, cfg, save) { state.compareAndSet(0, 1) }
            }
            if (r.isSuccess && state.get() == 1) SteamStats.markSynced(this, cfg, save)
            r.exceptionOrNull()?.let { SteamStats.note(this, "${cfg.title}, before playing: ${it.message ?: it.javaClass.simpleName}") }
            if (state.get() == 2) SteamStats.note(this, "${cfg.title}: started without waiting longer for Steam")
            runOnUiThread { start() }
        }.start()
        window.decorView.postDelayed({ if (state.compareAndSet(0, 2)) start() }, 20000)
    }

    // After playing: cloud saves the game changed, and achievements and stats it unlocked or raised, go to Steam (in the background)
    @Volatile private var steamPushing = false
    private fun pushSteamStats() {
        if (steamPushing || SteamAccount.accountName(this) == null) return
        val games = GameCatalog.load(this).filter { g ->
            val save = File(gameDir(g.id), "save")
            SteamCloud.applies(g) && (SteamStats.pending(this, g, save) || SteamCloud.pending(this, g, save))
        }
        if (games.isEmpty()) return
        steamPushing = true
        Thread {
            for (g in games) {
                val save = File(gameDir(g.id), "save")
                if (SteamCloud.pending(this, g, save)) runCatching { SteamCloud.push(this, g, save) }
                    .onSuccess { n -> if (n > 0) runOnUiThread { Toast.makeText(this, "${g.title}: saves sent to Steam Cloud", Toast.LENGTH_SHORT).show() } }
                    .onFailure { SteamStats.note(this, "${g.title}, cloud saves after playing: ${it.message ?: it.javaClass.simpleName}") }
                if (!SteamStats.pending(this, g, save)) continue
                val r = runCatching { SteamStats.push(this, g, save) }
                r.onSuccess { n ->
                    SteamStats.markSynced(this, g, save)
                    if (n > 0) runOnUiThread { Toast.makeText(this, "${g.title}: progress sent to Steam", Toast.LENGTH_SHORT).show() }
                }.onFailure { SteamStats.note(this, "${g.title}, after playing: ${it.message ?: it.javaClass.simpleName}") }
            }
            steamPushing = false
        }.start()
    }

    /** A Godot game's exe (Godot reads the data pack at its end), or an OHRRPGCE game's .rpg, copied in when its folder was added. */
    private fun godotExe(cfg: GameConfig) = File(gameDir(cfg.id), cfg.exe)

    /** Starts a Godot game on the Godot engine, in the ":godot" process (another Godot game running there closes first). */
    private fun playGodot(cfg: GameConfig) {
        val lines = runCatching { File(filesDir, GodotGameActivity.RUNNING_FILE).readLines() }.getOrNull()
        val otherId = lines?.getOrNull(0)
        val pid = lines?.getOrNull(1)?.toIntOrNull()
        val am = getSystemService(ACTIVITY_SERVICE) as ActivityManager
        val alive = pid != null && am.runningAppProcesses?.any { it.pid == pid && it.processName.endsWith(":godot") } == true
        if (alive && otherId != cfg.id) {
            // Godot runs one game per process: the other one has to close first
            val other = GameCatalog.load(this).firstOrNull { it.id == otherId }?.title ?: "Another game"
            AlertDialog.Builder(this).setTitle("$other is still running")
                .setMessage("Close it and start ${cfg.title}? Anything not saved in $other will be lost.")
                .setPositiveButton("Close and start") { _, _ ->
                    val p = pid ?: return@setPositiveButton
                    android.os.Process.killProcess(p)
                    File(filesDir, GodotGameActivity.RUNNING_FILE).delete()
                    whenGone(p) { launchGodot(cfg, fresh = true) }
                }
                .setNegativeButton("Cancel", null).show()
            return
        }
        launchGodot(cfg, fresh = !alive)
    }

    private fun launchGodot(cfg: GameConfig, fresh: Boolean) {
        val logDir = if (fresh) LogReport.prepareRun(this, cfg.id) else File(filesDir, "logs")
        val args = arrayOf("--main-pack", godotExe(cfg).path, "--log-file", File(logDir, "game.log").path)
        startActivity(Intent(this, GodotGameActivity::class.java)
            .putExtra(GodotGameActivity.EXTRA_GAME_ID, cfg.id)
            .putExtra(org.godotengine.godot.GodotActivity.EXTRA_COMMAND_LINE_PARAMS, args))
    }

    /** Starts an OHRRPGCE game on the player in the app, in the ":ohr" process. */
    private fun playOhr(cfg: GameConfig) = playInProcess(cfg, OhrGameActivity.RUNNING_FILE, ":ohr") {
        startActivity(Intent(this, OhrGameActivity::class.java)
            .putExtra(OhrGameActivity.EXTRA_GAME_ID, cfg.id)
            .putExtra(OhrGameActivity.EXTRA_RPG, godotExe(cfg).path)
            .putExtra(OhrGameActivity.EXTRA_SAVE_DIR, saveDir(cfg).path))
    }

    /** Starts a J2ME game on PocketKiln's J2ME runtime, in the ":j2me" process. */
    private fun playJ2me(cfg: GameConfig) {
        val built = J2meBuilder.built(gameDir(cfg.id)) ?: return
        playInProcess(cfg, J2meGameActivity.RUNNING_FILE, ":j2me") {
            startActivity(Intent(this, J2meGameActivity::class.java)
                .putExtra(J2meGameActivity.EXTRA_GAME_ID, cfg.id)
                .putExtra(J2meGameActivity.EXTRA_DEX_JAR, built.path)
                .putExtra(J2meGameActivity.EXTRA_SAVE_DIR, saveDir(cfg).path)
                .putExtra(J2meGameActivity.EXTRA_FILTER, j2meFilter(getSharedPreferences(PREFS, MODE_PRIVATE), cfg.id))
                .putExtra(J2meGameActivity.EXTRA_LANDSCAPE, getSharedPreferences(PREFS, MODE_PRIVATE).getBoolean("j2me_landscape_${cfg.id}", cfg.j2meLandscape)))
        }
    }

    /** Starts an RPG Maker game on mkxp-z, the RPG Maker player in the app, in the ":rgss" process, from its folder. */
    private fun playRgss(cfg: GameConfig) {
        val folder = gameFolder(cfg) ?: run {
            AlertDialog.Builder(this).setTitle("Game folder not found")
                .setMessage("${name(cfg)} plays from its own folder, which isn't where it was when it was added. Add the game's folder again.")
                .setPositiveButton("OK", null).show()
            return
        }
        playInProcess(cfg, RgssGameActivity.RUNNING_FILE, ":rgss") {
            startActivity(Intent(this, RgssGameActivity::class.java)
                .putExtra(RgssGameActivity.EXTRA_GAME_ID, cfg.id)
                .putExtra(RgssGameActivity.EXTRA_GAME_FOLDER, folder.path))
        }
    }

    /** A PS2 game's disc image, in the folder it was added from. */
    private fun ps2Disc(cfg: GameConfig): File {
        val prefs = getSharedPreferences(PREFS, MODE_PRIVATE)
        return File(prefs.getString("path_${cfg.id}", "") ?: "", prefs.getString("disc_${cfg.id}", "") ?: "")
    }

    /** An Electron game's app.asar: taken out of its AppImage into the app, or in its Windows folder. */
    private fun electronAsar(cfg: GameConfig): File? =
        if (cfg.webName.isNotEmpty()) File(gameDir(cfg.id), "www").takeIf { File(it, "index.html").isFile } else
        File(gameDir(cfg.id), "app.asar").takeIf { it.isFile } ?: gameFolder(cfg)?.let { File(it, cfg.exe) }?.takeIf { it.isFile }

    /** The website just copied to [fresh] becomes the game's (in place of one there from before). */
    private fun putWeb(cfg: GameConfig, fresh: File) {
        if (!File(fresh, "index.html").isFile) throw java.io.IOException("There's no index.html in it.")
        val www = File(gameDir(cfg.id), "www")
        www.deleteRecursively()
        if (!fresh.renameTo(www)) throw java.io.IOException("Couldn't move the game into place.")
    }
    private fun copyFolder(from: DocumentFile, to: File) {
        to.mkdirs()
        for (f in from.listFiles()) {
            val name = f.name ?: continue
            if (f.isDirectory) copyFolder(f, File(to, name))
            else contentResolver.openInputStream(f.uri)!!.use { WebPackage.put(to, name, it) }
        }
    }
    /** A PC HTML5 game in the .zip it's downloaded as. */
    private fun importWebZip(uri: Uri) {
        setBusy("Unpacking the game…")
        io.execute {
            val picked = File(filesDir, "games/.import.webzip")
            val result = runCatching {
                picked.parentFile?.mkdirs()
                contentResolver.openInputStream(uri)!!.use { i -> picked.outputStream().use { i.copyTo(it) } }
                val name = runCatching { WebPackage.nameOf(picked) }.getOrElse { error("That isn't a .zip PocketKiln can read.") }
                    ?: error("There's no HTML5 game in that .zip (a www folder with index.html, and package.json beside it).")
                val cfg = catalog.firstOrNull { it.webName.isNotEmpty() && it.webName == name }
                    ?: error("\"$name\" is an HTML5 game, but not one PocketKiln has been set up for yet.")
                val out = File(gameDir(cfg.id), "www.new")
                out.deleteRecursively()
                WebPackage.unpack(picked, out)
                putWeb(cfg, out)
                getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString("tree_${cfg.id}", uri.toString()).putString("path_${cfg.id}", gameDir(cfg.id).path).apply()
                cfg
            }
            picked.delete()
            ui.post {
                setIdle()
                result.onSuccess { cfg -> section = "web"; refreshLibrary(); showSheet(cfg) }
                    .onFailure { e -> AlertDialog.Builder(this).setTitle("Can't add this game").setMessage(e.message ?: e.toString()).setPositiveButton("OK", null).show() }
            }
        }
    }

    /** Takes app.asar out of an Electron game's Linux AppImage (on the io thread) into the game's folder in the app. */
    private fun extractAsar(cfg: GameConfig, uri: Uri) {
        val pfd = contentResolver.openFileDescriptor(uri, "r") ?: throw java.io.IOException("can't open it")
        pfd.use {
            java.io.FileInputStream(it.fileDescriptor).channel.use { ch ->
                val fs = SquashFs(ch, SquashFs.appImageOffset(ch))
                val out = File(gameDir(cfg.id), "app.asar")
                if (!fs.extract("resources/app.asar", out) { done, total ->
                        if (total > 0) post("Taking the game out of its AppImage… ${done * 100 / total}%")
                    }) throw java.io.IOException("it has no resources/app.asar (is it an Electron game's AppImage?)")
            }
        }
    }

    /** Starts an Electron game in the web player in the app, in the ":web" process, out of its app.asar. */
    private fun playElectron(cfg: GameConfig) {
        val asar = electronAsar(cfg) ?: run {
            AlertDialog.Builder(this).setTitle("Game not found")
                .setMessage("${name(cfg)} isn't where it was when it was added. Add the game's folder again.")
                .setPositiveButton("OK", null).show()
            return
        }
        playInProcess(cfg, ElectronWebActivity.RUNNING_FILE, ":web") {
            startActivity(Intent(this, ElectronWebActivity::class.java)
                .putExtra(ElectronWebActivity.EXTRA_GAME_ID, cfg.id)
                .putExtra(ElectronWebActivity.EXTRA_ASAR, asar.path)
                .putExtra(ElectronWebActivity.EXTRA_SAVE_DIR, saveDir(cfg).path))
        }
    }

    /** Starts a Wii U web game in the Wii U web player in the app, in the ":wiiu" process, from its folder. */
    private fun playWiiu(cfg: GameConfig) {
        val folder = gameFolder(cfg) ?: run {
            AlertDialog.Builder(this).setTitle("Game folder not found")
                .setMessage("${name(cfg)} plays from its own folder, which isn't where it was when it was added. Add the game's folder again.")
                .setPositiveButton("OK", null).show()
            return
        }
        playInProcess(cfg, WiiuWebActivity.RUNNING_FILE, ":wiiu") {
            startActivity(Intent(this, WiiuWebActivity::class.java)
                .putExtra(WiiuWebActivity.EXTRA_GAME_ID, cfg.id)
                .putExtra(WiiuWebActivity.EXTRA_GAME_FOLDER, folder.path)
                .putExtra(WiiuWebActivity.EXTRA_SAVE_DIR, saveDir(cfg).path))
        }
    }

    /**
     * Starts a game on an engine that runs once per process ([process], whose running game is in [runningFile]):
     * another game running there closes first, after asking.
     */
    private fun playInProcess(cfg: GameConfig, runningFile: String, process: String, launch: () -> Unit) {
        val lines = runCatching { File(filesDir, runningFile).readLines() }.getOrNull()
        val otherId = lines?.getOrNull(0)
        val pid = lines?.getOrNull(1)?.toIntOrNull()
        val am = getSystemService(ACTIVITY_SERVICE) as ActivityManager
        val alive = pid != null && am.runningAppProcesses?.any { it.pid == pid && it.processName.endsWith(process) } == true
        if (alive && otherId != cfg.id) {
            val other = GameCatalog.load(this).firstOrNull { it.id == otherId }?.title ?: "Another game"
            AlertDialog.Builder(this).setTitle("$other is still running")
                .setMessage("Close it and start ${cfg.title}? Anything not saved in $other will be lost.")
                .setPositiveButton("Close and start") { _, _ ->
                    val p = pid ?: return@setPositiveButton
                    android.os.Process.killProcess(p)
                    File(filesDir, runningFile).delete()
                    whenGone(p) { launch() }
                }
                .setNegativeButton("Cancel", null).show()
            return
        }
        if (!alive) LogReport.prepareRun(this, cfg.id)
        launch()
    }

    /** The PC game running in the game process, if that process is alive: its id and the process's pid. */
    private fun runningPcGame(): Pair<String, Int>? {
        val lines = runCatching { File(filesDir, GameActivity.RUNNING_FILE).readLines() }.getOrNull() ?: return null
        val id = lines.getOrNull(0)?.takeIf { it.isNotEmpty() } ?: return null
        val pid = lines.getOrNull(1)?.toIntOrNull() ?: return null
        val am = getSystemService(ACTIVITY_SERVICE) as ActivityManager
        val alive = am.runningAppProcesses?.any { it.pid == pid && it.processName.endsWith(":game") } == true
        return if (alive) id to pid else null
    }

    /** Runs [then] once the process [pid] has gone (checked every 100 ms, for up to 3 s). */
    private fun whenGone(pid: Int, then: () -> Unit) {
        val am = getSystemService(ACTIVITY_SERVICE) as ActivityManager
        val h = Handler(Looper.getMainLooper())
        var tries = 0
        val check = object : Runnable {
            override fun run() {
                val alive = am.runningAppProcesses?.any { it.pid == pid } == true
                if (alive && ++tries < 30) h.postDelayed(this, 100) else then()
            }
        }
        h.postDelayed(check, 100)
    }

    /** Opens the game screen; [fresh]: the game isn't running yet (so its log starts afresh). */
    private fun launchPc(cfg: GameConfig, lib: File, path: String, prefs: android.content.SharedPreferences, fresh: Boolean) {
        val cfgFile = configFile(cfg)
        runCatching {
            val j = JSONObject(cfgFile.readText())
            // a folder mod that's on: the game starts inside it
            Mods.workDir(filesDir, cfg, File(path))?.let { w -> j.put("work_dir", w) }
            // Online play: the settings files online servers check are left as the game has them
            if (cfg.onlineNote.isNotEmpty() && prefs.getBoolean(onlineKey(cfg), false)) j.put("online", true)
            cfgFile.writeText(j.toString())
        }
        startActivity(Intent(this, GameActivity::class.java)
            .putExtra("gameId", cfg.id)
            .putExtra("win64", cfg.isWin64)
            .putExtra("xna", cfg.isXna)
            .putExtra("trial", prefs.getBoolean("trial_${cfg.id}", false))
            .putExtra("dotnet", File(filesDir, "dotnet").path)
            .putExtra("lib", lib.path)
            .putExtra("exe", File(path, cfg.exe).path)
            .putExtra("gameDir", path)
            .putExtra("saveDir", File(gameDir(cfg.id), "save").path)
            .putExtra("config", cfgFile.path)
            // A game already running keeps writing to its log, so only clear the log for a fresh start
            .putExtra("logDir", (if (!fresh) File(filesDir, "logs") else LogReport.prepareRun(this, cfg.id)).path)
            .putExtra("cheatTable", cheatTableFile(cfg).takeIf { it.exists() && !cfg.isWin64 }?.path ?: "")
            .putExtra("cheats", cfg.cheats.keys.filter { prefs.getBoolean("cheat_${cfg.id}_$it", false) }.joinToString(","))
            .putExtra("perfOverlay", prefs.getBoolean("perf_${cfg.id}", true))
            .putExtra("limit60", !cfg.isWin64 && prefs.getBoolean("fps60_${cfg.id}", cfg.limit60))
            .putExtra("renderer", rendererFor(cfg))
            .putExtra("vulkanDriverDir", VulkanDriver.forGame(this, prefs, cfg.id)?.dir?.path ?: "")
            .putExtra("vulkanDriverName", VulkanDriver.forGame(this, prefs, cfg.id)?.library ?: "")
            .putExtra("perfFlags", perfFlags(cfg)))
    }

    private fun hashOf(src: Uri): String {
        val md = MessageDigest.getInstance("SHA-1")
        contentResolver.openInputStream(src)!!.use { input ->
            val buf = ByteArray(1 shl 20)
            while (true) { val n = input.read(buf); if (n < 0) break; md.update(buf, 0, n) }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    private fun copyAndHash(src: Uri, dest: File): String {
        val md = MessageDigest.getInstance("SHA-1")
        contentResolver.openInputStream(src)!!.use { input ->
            dest.outputStream().use { out ->
                val buf = ByteArray(1 shl 20)
                while (true) {
                    val n = input.read(buf)
                    if (n < 0) break
                    md.update(buf, 0, n)
                    out.write(buf, 0, n)
                }
            }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    /** Must be called on the io thread. */
    private fun runAnalysis(cfg: GameConfig) {
        val dir = gameDir(cfg.id)
        post("Reading ${name(cfg)}…")
        val t0 = System.currentTimeMillis()
        val json = Kiln.analyse(File(dir, cfg.exe).path, dir.path) { phase, done, total ->
            post("Reading ${name(cfg)}: $phase $done/$total")
        }
        val secs = (System.currentTimeMillis() - t0) / 1000.0
        File(dir, "analysed_in.txt").writeText("%.2f".format(secs))
        ui.post {
            setIdle()
            refreshLibrary()
            if (json.contains("\"error\"")) showReport(cfg, json) else showSheet(cfg)
        }
    }

    private fun showReport(cfg: GameConfig, json: String) {
        val text = runCatching {
            val j = JSONObject(json)
            if (j.has("error")) "Error: ${j.getString("error")}" else buildString {
                appendLine("Functions: ${j.getInt("functions")}")
                appendLine("Code mapped: ${j.getString("coverage_percent")}%")
                appendLine("Instructions: ${j.getLong("instructions")}")
                appendLine("Switch tables: ${j.getInt("jump_tables")}")
                val isa = j.getJSONObject("isa")
                appendLine("x87 FPU instructions: ${isa.getLong("x87")}")
                appendLine("SSE/SSE2: ${isa.getLong("sse") + isa.getLong("sse2")}  MMX: ${isa.getLong("mmx")}")
                appendLine("Indirect calls: ${j.getLong("indirect_calls")}")
                appendLine("Indirect jumps (runtime dispatch): ${j.getLong("unresolved_jumps")}")
                appendLine("Windows API imports used: ${j.getJSONObject("imports_used").length()}")
                val t = File(gameDir(cfg.id), "analysed_in.txt")
                if (t.exists()) appendLine("Time: ${t.readText()}s")
            }
        }.getOrDefault(json)
        AlertDialog.Builder(this).setTitle(name(cfg)).setMessage(text)
            .setPositiveButton("OK", null).show()
    }

    private fun post(msg: String) = ui.post { busyText.text = msg }

    private fun setBusy(msg: String) {
        busyText.text = msg
        busyBar.visibility = View.VISIBLE
    }

    private fun setIdle() {
        busyText.text = ""
        busyBar.visibility = View.GONE
    }

    companion object {
        /** The per-game performance switches, in the order shown (the bits are kiln/runtime/perf_flags.h's). */
        private val PERF_SWITCHES = listOf(
            PerfSwitch(0, "Skip Flush calls", "Direct3D 10/11 games: the GPU gets its work in one go at the end of each frame instead of whenever the game asks."),
            PerfSwitch(3, "Skip repeated GL state calls", "Direct3D 10/11 games: settings that haven't changed since the last draw aren't sent again. Less work for the CPU."),
            PerfSwitch(2, "Streamed vertex data in one buffer", "Direct3D 10 games: changing vertex data is written straight into one buffer the GPU reads, instead of a new buffer each draw. Needs GL_EXT_buffer_storage."),
            PerfSwitch(5, "DXT textures to the GPU compressed", "Direct3D 9 games: compressed textures stay compressed, so loading is quicker and they take less memory. Only on GPUs with S3TC (most Adreno, not Mali)."),
            PerfSwitch(7, "Medium precision pixel shaders", "Pixel shaders use 16-bit maths, which many phone GPUs run about twice as fast. Can show banding, flicker or wrong colours in some games."),
            PerfSwitch(6, "Half-size big textures", "Direct3D 9 games: textures of 1024 pixels or more are kept at half size. Blurrier, but uses less memory and bandwidth."),
            PerfSwitch(1, "Skip reading pixels back", "Direct3D 10/11 games: when the game asks to read what the GPU drew (brightness adaptation, some screenshots), it gets its last copy instead. Can make lighting or save pictures wrong."),
            PerfSwitch(4, "Mali / tile-based GPU help", "Tells the GPU old depth and colour don't need keeping when the game clears them or the frame is shown, and clears in the same pass as the drawing. Mainly helps Mali and PowerVR GPUs."),
        )
        private const val REQ_TREE = 1
        private const val REQ_IPA = 2
        private const val REQ_GOG = 3
        private const val REQ_NOTIFY = 4
        private const val REQ_MOD_FILE = 5
        private const val REQ_MOD_DIR = 6
        private const val REQ_SAVE_BACKUP = 7
        private const val REQ_SAVE_IMPORT = 8
        private const val REQ_SAVE_PC = 9
        private const val REQ_CONTROLS_EXPORT = 10
        private const val REQ_CONTROLS_IMPORT = 11
        private const val REQ_JAR = 12
        private const val REQ_XNA = 15
        private const val REQ_WEB_ZIP = 16
        private const val REQ_VITA_DLC = 13
        private const val REQ_VK_DRIVER = 14
        private const val REQ_CHEAT_TABLE = 61
        const val PREFS = "library"
    }
}

/**
 * The build screen: the progress ring with the turning cube, a progress bar, what's being built and
 * where it goes, and Cancel (which becomes Play when the build is done).
 */
class BuildScreen(
    private val activity: Activity,
    private val game: String,
    private val platform: String,
    private val onPause: () -> Unit,
    private val onPlay: () -> Unit,
    private val onShareLog: () -> Unit,
    /** Converting an OUYA / Android game rather than building: no pausing, quicker, and it makes an installable copy. */
    private val conversion: Boolean = false,
) : Dialog(activity, android.R.style.Theme_DeviceDefault_NoActionBar) {
    private fun dp(v: Float) = Ui.dpi(activity, v)
    private val ring = RingView(activity)
    private val title = Ui.text(activity, if (conversion) "Converting game…" else "Building game…", 20f, Ui.TEXT, bold = true).apply { gravity = Gravity.CENTER }
    private val step = Ui.text(activity, "Getting ready", 13f, Ui.TEXT_DIM).apply { gravity = Gravity.CENTER }
    private val percent = Ui.text(activity, "0%", 14f, Ui.TEXT, bold = true)
    private val barFill = View(activity).apply { background = GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT, intArrayOf(Ui.ACCENT_DIM, Ui.ACCENT)).apply { cornerRadius = Ui.dp(activity, 4f) } }
    private val barTrack = FrameLayout(activity).apply { background = Ui.panel(activity, 4f, Ui.PANEL_HI, Ui.PANEL_HI); addView(barFill, FrameLayout.LayoutParams(0, -1)) }
    private val actions = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    private var running = true

    init {
        val root = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            background = Ui.background()
            fitsSystemWindows = true
            setPadding(dp(16f), dp(8f), dp(16f), dp(24f))
        }
        val bar = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        bar.addView(Ui.iconButton(activity, R.drawable.ic_back) { askClose() })
        bar.addView(Ui.text(activity, if (conversion) "Convert" else "Build", 19f, Ui.TEXT, bold = true).apply { setPadding(dp(8f), 0, 0, 0) }, LinearLayout.LayoutParams(0, -2, 1f))
        bar.addView(Ui.iconButton(activity, R.drawable.ic_close, Ui.ACCENT) { askClose() })
        root.addView(bar, LinearLayout.LayoutParams(-1, dp(56f)))

        val body = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL; gravity = Gravity.CENTER_HORIZONTAL }
        body.addView(ring, LinearLayout.LayoutParams(dp(230f), dp(230f)).apply { topMargin = dp(12f); bottomMargin = dp(16f) })
        body.addView(title, LinearLayout.LayoutParams(-1, -2))
        body.addView(Ui.text(activity, game, 14f, Ui.TEXT_DIM).apply { gravity = Gravity.CENTER; setPadding(0, dp(4f), 0, dp(20f)) }, LinearLayout.LayoutParams(-1, -2))
        val progressRow = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        progressRow.addView(barTrack, LinearLayout.LayoutParams(0, dp(8f), 1f).apply { rightMargin = dp(12f) })
        progressRow.addView(percent)
        body.addView(progressRow, LinearLayout.LayoutParams(-1, -2))
        body.addView(step, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(10f) })
        if (!conversion) body.addView(Ui.text(activity, "You can leave this screen or the app: it keeps building, and the notification shows how it's going.", 12f, Ui.TEXT_DIM).apply { gravity = Gravity.CENTER; setPadding(0, dp(4f), 0, 0) },
            LinearLayout.LayoutParams(-1, -2))
        // building uses every core for minutes: say so before anyone worries
        if (!conversion) body.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = Ui.panel(activity, 12f)
            setPadding(dp(14f), dp(12f), dp(14f), dp(12f))
            addView(Ui.icon(activity, R.drawable.ic_warning, Ui.WARN, 20f))
            addView(Ui.text(activity, "Your phone will probably get warm or hot while it builds, and use some battery. That's normal. " +
                "It's best to plug in and leave the phone somewhere it can cool. If it gets hot, PocketKiln builds more slowly.", 12f, Ui.TEXT).apply { setPadding(dp(12f), 0, 0, 0) },
                LinearLayout.LayoutParams(0, -2, 1f))
        }, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(16f) })

        val card = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL; background = Ui.panel(activity, 14f) }
        card.addView(Ui.infoRow(activity, "Platform", platform))
        card.addView(Ui.divider(activity))
        card.addView(Ui.infoRow(activity, "Game", game))
        card.addView(Ui.divider(activity))
        card.addView(Ui.infoRow(activity, "Output", if (conversion) "A converted copy, installed as its own app" else "Native ARM64, on this phone"))
        body.addView(card, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(24f) })
        body.addView(actions, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(20f) })
        showRunningActions()

        root.addView(ScrollView(activity).apply { addView(body) }, LinearLayout.LayoutParams(-1, 0, 1f))
        setContentView(root)
        setCancelable(false)
        window?.apply {
            addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            statusBarColor = Ui.BG_TOP
            navigationBarColor = Ui.BG_BOTTOM
        }
        setOnKeyListener { _, keyCode, e ->
            if (keyCode == android.view.KeyEvent.KEYCODE_BACK && e.action == android.view.KeyEvent.ACTION_UP) { askClose(); true } else false
        }
    }

    private fun showRunningActions() {
        actions.removeAllViews()
        if (conversion) { actions.addView(Ui.button(activity, "Hide", 0, false) { dismiss() }); return }
        actions.addView(Ui.button(activity, "Build in Background", 0, true) { dismiss() })
        actions.addView(Ui.button(activity, "Pause", 0, false) { onPause() }, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(12f) })
    }

    /** Shows where the build is: progress while it runs, or how it ended. */
    fun showStatus(st: BuildManager.Status) {
        when (st.state) {
            BuildManager.State.RUNNING -> update(st.text, st.pct)
            BuildManager.State.PAUSING -> {
                step.text = "Pausing…"
                actions.removeAllViews()
            }
            BuildManager.State.DONE -> if (running) finished(st.message)
            BuildManager.State.FAILED -> if (running) failed(st.message)
            BuildManager.State.PAUSED -> if (running) paused()
            BuildManager.State.CANCELLED -> dismiss()
        }
    }

    fun paused() {
        running = false
        title.text = "Build paused"
        step.text = "The parts already compiled are kept. Tap Resume Build on the game's page to carry on."
        actions.removeAllViews()
        actions.addView(Ui.button(activity, "Close", 0, true) { dismiss() })
    }

    fun update(text: String, pct: Int) {
        if (!running) return
        step.text = text
        percent.text = "$pct%"
        ring.progress = pct / 100f
        barTrack.post { barFill.layoutParams = barFill.layoutParams.apply { width = barTrack.width * pct / 100 }; barFill.requestLayout() }
    }

    fun finished(summary: String) {
        update("Done", 100)
        running = false
        title.text = if (conversion) "Game added" else "Ready to play"
        step.text = summary
        actions.removeAllViews()
        actions.addView(Ui.button(activity, "Play", R.drawable.ic_play, true) { dismiss(); onPlay() })
        actions.addView(Ui.button(activity, "Back to library", 0, false) { dismiss() }, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(12f) })
    }

    fun failed(message: String) {
        running = false
        title.text = if (conversion) "Couldn't add the game" else "Build failed"
        step.text = message.take(600)
        step.setTextColor(Ui.WARN)
        actions.removeAllViews()
        actions.addView(Ui.button(activity, "Share log", R.drawable.ic_share, true) { onShareLog() })
        actions.addView(Ui.button(activity, "Close", 0, false) { dismiss() }, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(12f) })
    }

    // closing the screen leaves the build running in the background
    private fun askClose() = dismiss()

}
