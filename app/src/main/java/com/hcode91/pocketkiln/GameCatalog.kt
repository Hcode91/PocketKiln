package com.hcode91.pocketkiln

import android.content.Context
import org.json.JSONObject

/** A supported game, loaded from the bundled game config files (no game data, just identification). */
data class GameConfig(
    val id: String,
    val title: String,
    /** Shown under another game's tile instead of its own (an expansion under its base game): that game's id. */
    val parent: String = "",
    /** Its name in the switch between a game and its expansions on the game page. */
    val variantName: String = "",
    val platform: String,
    val exe: String,
    val sha1: String,
    /** The supported version in words, for telling someone with another version which one they need. */
    val version: String = "",
    val notes: String,
    /** Under the game's Online play switch (empty: the game has none). */
    val onlineNote: String = "",
    /** id -> display name of the memory cheats the game config defines */
    val cheats: Map<String, String> = emptyMap(),
    /** The game's achievements, in the game's own order. */
    val achievements: List<Achievement> = emptyList(),
    /** Steam app id, for the achievement pictures on Steam's public achievements page (0 = none). */
    val steamApp: Int = 0,
    /** iPhone games: the app's bundle identifier, which is how an .ipa is recognised. */
    val bundleId: String = "",
    /** Touch control layout: "sadx" (floating stick, camera drag, Jump/Action/Whistle), "dpad" (d-pad, Confirm/Back),
     *  "native" (touch the game itself), "fps" (stick for W/A/S/D, drag for the mouse, buttons for keys) or "mouse"
     *  (a finger is the mouse: Unity games), "retail" (direct clicks and optional keyboard controls), "strategy" (tap to
     *  click, drag to pan, pinch and twist for the camera, buttons for keys: StrategyControls) or "point" (a finger is the
     *  mouse, with the same buttons: StrategyControls). */
    val touchLayout: String = "sadx",
    /** The "strategy" layout for a map seen from a fixed height ("flat_map"): arrow keys to scroll, a box with two fingers. */
    val flatMap: Boolean = false,
    /** Raised when a fix to this game's config changes what it builds into (e.g. a function the analyser missed):
     *  builds from before it offer "Rebuild for Improvements". */
    val buildRev: Int = 0,
    /** Other files the game folder must have (besides the exe), e.g. a GameMaker game's data.win. */
    val requires: List<String> = emptyList(),
    /** How the game is played on the phone, for its page: (what you do, what it does). */
    val controls: List<Pair<String, String>> = emptyList(),
    /** Touch prompts: the game's controller button prompt sprites, replaced while on touch. */
    val touchPrompts: List<String> = emptyList(),
    /** The sprite that shows the game's controls screen, covered by the touch controls while on touch. */
    val controlsScreen: String = "",
    /** SHA-1s of older versions of the exe that are still supported. */
    val otherSha1: List<String> = emptyList(),
    /** A game split over an exe and its own DLLs: the DLLs, read from the exe's folder when it's built. */
    val modules: List<String> = emptyList(),
    /** The game's own server program in its folder (Cube World's Server.exe), built and run beside it so friends
     *  can join: its config, as written for the native side ("server" in the game's config); empty if none. */
    val serverJson: String = "",
    /** DLLs the game needs that come inside a redistributable installer in its folder (see [Redist]). */
    val redist: List<Redist> = emptyList(),
    /** "fps" layout: the buttons, as (label, key): "mouse_l", "mouse_r", a letter, "space"... */
    val fpsButtons: List<Pair<String, String>> = emptyList(),
    /** "fps" layout: the keys in the More panel, the same way */
    val fpsMore: List<Pair<String, String>> = emptyList(),
    /** "touch_steer": steering buttons for the left thumb in the "point" layout (see StrategyControls). */
    val touchSteer: Boolean = false,
    /** "fps" layout: the keys the gestures send ("tap", "hold", "two_tap", "pinch"... see FpsControls) */
    val fpsGestures: Map<String, String> = emptyMap(),
    /** Godot games: the Godot version the game was made with ("4.7"); the exe's own data pack must be from it. */
    val godotVersion: String = "",
    /** A game PocketKiln hasn't been set up for, being tried on the recompiler for its kind (see GameDetect). */
    val tried: Boolean = false,
    /** What it was found to be made with, in words ("Unity (IL2CPP, 64-bit)"). */
    val engine: String = "",
    /** Where a PC game keeps its saves: the folder in its save folder on the phone, and on a PC (shown to the player). */
    val pcSaveFolder: String = "",
    val pcSaveWhere: String = "",
    /** The "pad" touch layout's buttons: the game's actions, each with its controller button and symbol. */
    val padButtons: List<PadButton> = emptyList(),
    /** The "pad" layout with an analog left stick (a third-person game's movement) instead of the d-pad. */
    val padStick: Boolean = false,
    /** The "pad" layout: a finger dragged on the right, off the buttons, turns the camera (the right stick). */
    val padCamera: Boolean = false,
    /** With [padCamera]: the drag moves the mouse instead (games that turn the camera with the mouse, as precisely
     *  as the finger moves), rather than pushing the right stick. */
    val padCameraMouse: Boolean = false,
    /** PS3: SPU code the recompiler doesn't find in the EBOOT by itself ("ea:size:ls" in hex, as the PS3 player's log
     *  names it: "SPU code to recompile"). */
    val spuImages: List<String> = emptyList(),
    /** The on-screen pad laid out for this game ("touch_pad", as TouchPad reads it); "": the console's own buttons. */
    val touchPadJson: String = "",
    /** A VR game played without a headset: the runtime stands in for one (k64_openvr.cpp), and touch moves the player. */
    val vr: Boolean = false,
    val vrSpots: String = "",      // where a tapped hand waits ("vr_spots")
    val registry: String = "",     // settings a game starts with ("registry"): key, name, number lines
    /** OHRRPGCE games: the key each controller button presses in the game ("A" to "ENTER": Android KEYCODE_ names). */
    val padKeys: Map<String, String> = emptyMap(),
    /** Electron (desktop HTML5) games: the keyboard shortcuts on the key bar, as [["label", "key"], ...] (DOM key names). */
    val webKeys: org.json.JSONArray = org.json.JSONArray(),
    /** Electron games: the file the game comes as, when its name has its version in it (a regex, matched without case):
     *  the Linux AppImage. Its app.asar is taken out of it when the game is added. */
    val exePattern: String = "",
    /** PC HTML5 games in Construct 3's Windows package (see WebPackage): the name in its package.json. */
    val webName: String = "",
    /** PS2 games: the executable the disc boots ("SLES_544.89"), the code overlays' archive on the disc (Yuke's
     *  BIN.PAC) and the overlays in it that aren't recompiled (the online ones). */
    val ps2Boot: String = "",
    val ps2Overlays: String = "",
    val ps2Skip: String = "",
    /** Windows games read from the keyboard: the key each "pad" layout button (and d-pad direction) presses
     *  ("A" to "g", "UP" to "w": names as for fps_buttons), alongside the controller state. */
    val padWinKeys: Map<String, Int> = emptyMap(),
    /** "Limit to 60 fps" starts on: a game that runs one step per frame shown and would run fast on a 120 Hz screen. */
    val limit60: Boolean = false,
    /** 64-bit PC games: the renderer Auto picks, "dxvk" for heavy 3D games, "opengl" (the default) for light ones */
    val rendererAuto: String = "opengl",
    /** RPG Maker games: 1 XP, 2 VX, 3 VX Ace (0: the player works it out). */
    val rgssVersion: Int = 0,
    /** Mods: folders a mod can come as on their own that live inside one of the game's folders, lower-case name ->
     *  that folder ("teams" -> "GameData": a GTR2 car mod packed as Teams/... goes into GameData/Teams/...). */
    val modFolders: Map<String, String> = emptyMap(),
    /** J2ME games: the phone screen the game was made for (its own pixels), and its phone's key codes ("siemens"). */
    val j2meScreen: Pair<Int, Int> = 176 to 208,
    val j2meKeys: String = "nokia",
    /** J2ME: a touch phone's build, played by touching its screen (taps go to the game as pointer events). */
    val j2meTouch: Boolean = false,
    /** J2ME: made for a sideways screen; the Landscape switch starts on. */
    val j2meLandscape: Boolean = false,
    /** J2ME games: the touch buttons beside the d-pad, each with the phone key it presses and the controller button
     *  that presses it too. */
    val j2meButtons: List<J2meButton> = emptyList(),
    /** Installed from an InstallShield 3 setup .exe ("is3_install"): where each of its groups goes, and its update. */
    val is3: Is3Install? = null,
    /** Mouse-driven PC games ("point" and "strategy" layouts) on a controller: what each button does by default
     *  ("gamepad" in the game's config: "a", "b", "x", "y", "lb", "rb", "lt", "rt", "start", "select", "l3", "r3" ->
     *  "mouse_l", "mouse_r" or a key as the fps buttons name them). The player's control profile can change any. */
    val gamepad: Map<String, String> = emptyMap(),
    /** The game's level select ("level_select" in its config: characters, their stages, and the memory writes that
     *  go there), as JSON; empty if it has none. */
    val levelSelectJson: String = "",
) {
    /** [groups]: "Group1=" / "Group2=Data" lines (each archive group's folder); [patchName]: the official update's
     *  installer, picked after the game's own one (empty: none); [keep]: lower-case patterns of files the update
     *  mustn't replace (its cut-down copies of the full entrance videos). */
    data class Is3Install(val groups: String, val patchName: String, val keep: String)
    /** A J2ME game's touch button: what it does ([label]), the phone key it presses ("ok", "soft_left", "soft_right",
     *  "up", "down", "left", "right", "0".."9", "*", "#"), where it sits ("main", "top_left", "top_right") and the
     *  controller button that presses it too (A, B, X, Y, LB, RB, START, BACK; empty for none). */
    data class J2meButton(val label: String, val key: String, val place: String, val pad: String)
    /** A J2ME (Java phone) game: its .jar converted to Android code and run on PocketKiln's J2ME runtime. */
    val isJ2me get() = platform == "j2me"
    /** An Xbox Live Indie Game (XNA): its C# program runs on the .NET runtime in the app with PocketKiln's own XNA. */
    val isXna get() = platform == "xna"
    /** Added from a single file rather than a game folder: an iPhone .ipa, a J2ME .jar or an Xbox 360 package. */
    val fromFile get() = isIphone || isJ2me || isXna
    /** Built from the game's folder (exe and DLLs) rather than a copy of the exe. */
    val hasModules get() = modules.isNotEmpty()
    val hasServer get() = serverJson.isNotEmpty()
    /** The game's server as a game of its own, for building it (see [serverJson]). */
    fun serverConfig(): GameConfig? {
        if (!hasServer) return null
        val sv = JSONObject(serverJson)
        return copy(id = sv.getString("id"), title = sv.getString("title"), exe = sv.getString("exe"), sha1 = "",
            modules = sv.optJSONArray("modules")?.let { a -> (0 until a.length()).map { a.getString(it) } } ?: emptyList(),
            serverJson = "", achievements = emptyList(), cheats = emptyMap())
    }
    /** Every supported version of the exe: [sha1] (the latest) first. */
    val sha1s get() = listOf(sha1) + otherSha1
    /** A button of the "pad" layout: what it does ([label]), its controller button (A, B, X, Y, LB, RB, LT, RT, START,
     *  BACK, LS, RS) and the symbol drawn on it (ButtonIcons; the label when empty). */
    data class PadButton(val label: String, val button: String, val icon: String,
                         /** In a layout of the game's own (TouchPad), or placed by "x", "y" and "size": where and how. Null: the usual place. */
                         val own: TouchPad.Own? = null)
    val isIphone get() = platform.startsWith("iphone")
    /** A PS Vita game: its decrypted eboot.elf recompiled, run from its own folder on the Vita player (libkilnvita.so). */
    val isVita get() = platform == "vita"
    /** A PS3 game: its decrypted EBOOT recompiled, run from its own folder (with PS3_GAME) on the PS3 player (libkilnps3.so). */
    val isPs3 get() = platform == "ps3"
    /** A PS2 game: recompiled from its disc image (an ISO), run on the PS2 player. */
    val isPs2 get() = platform == "ps2"
    /** A console game recompiled from its executable in its own folder (PS Vita, PS3): nothing analysed, no PC options. */
    val isConsole get() = isVita || isPs3 || isPs2
    /** A 64-bit Windows game, run on the 64-bit runtime. */
    val isWin64 get() = platform == "win64-x64"
    val isWin32 get() = platform == "win32-x86"
    /** A Godot game: its data pack, inside its exe, runs on Godot's own Android engine (nothing is compiled). */
    val isGodot get() = platform == "godot"
    /** An OHRRPGCE game: its .rpg file (the "exe") runs on the OHRRPGCE player built into the app (nothing is compiled). */
    val isOhr get() = platform == "ohrrpgce"
    /** An RPG Maker XP / VX / VX Ace game: runs from its own folder on mkxp-z, the RPG Maker player in the app. */
    val isRgss get() = platform == "rgss"
    /** A Wii U HTML5 game (Nintendo Web Framework): runs from its own folder in the Wii U web player in the app. */
    val isWiiuWeb get() = platform == "wiiu-nwf"
    /** A desktop HTML5 game packaged with Electron: runs out of its app.asar in the web player in the app. */
    val isElectron get() = platform == "electron"
    /** Runs as it is on a player in the app: nothing to build, no PC options or mods. */
    val isPlayerGame get() = isGodot || isOhr || isRgss || isWiiuWeb || isElectron || isXna
    /** The library section it's listed in: "pc", "pc64", "iphone", "wiiu", "vita", "ps3" or "web". */
    val section get() = when { isIphone -> "iphone"; isJ2me -> "j2me"; isWin64 -> "pc64"; isWiiuWeb -> "wiiu"; isVita -> "vita"; isPs3 -> "ps3"; isPs2 -> "ps2"; isElectron -> "web"; isXna -> "xna"; else -> "pc" }
}

/** [api] is the Steam API name the game unlocks it by (64-bit games); the 32-bit runtime finds SADX's by position.
 *  [rule]: what has to be true in an XNA game (kiln/xna/Achievements.cs).
 *  [grade] and [hidden] (what it is stays a secret until it's unlocked): a PS3 trophy's (Trophies). */
data class Achievement(val name: String, val desc: String, val api: String = "", val rule: String = "", val grade: String = "", val hidden: Boolean = false)

object GameCatalog {
    fun load(context: Context): List<GameConfig> {
        val assets = context.assets
        val bundled = (assets.list("") ?: emptyArray())
            .filter { it.endsWith(".json") }
            .mapNotNull { name -> runCatching { parse(assets.open(name).bufferedReader().use { it.readText() }) }.getOrNull() }
        // games being tried: their own configs, made when they were added (a bundled one wins for the same exe)
        val tried = GameDetect.configs(context.filesDir)
            .mapNotNull { f -> runCatching { parse(f.readText()) }.getOrNull() }
            .filter { t -> bundled.none { t.sha1 in it.sha1s } }
        return (bundled + tried).map { if (it.isPs3) Trophies.with(context, it) else withSteamList(context, it) }.sortedBy { it.title }
    }

    /** A Steam game whose config has no achievement list: the list fetched from Steam with the player's account, if any. */
    private fun withSteamList(context: Context, cfg: GameConfig): GameConfig {
        if (cfg.achievements.isNotEmpty() || cfg.steamApp == 0) return cfg
        val f = SteamStats.listFile(context, cfg.steamApp)
        if (!f.exists()) return cfg
        val list = runCatching {
            f.readLines().filter { it.isNotBlank() }.map { l -> l.split('\t').let { p -> Achievement(p.getOrElse(1) { p[0] }, p.getOrElse(2) { "" }, p[0]) } }
        }.getOrNull() ?: return cfg
        return if (list.isEmpty()) cfg else cfg.copy(achievements = list)
    }

    /** The config file of a game: bundled with the app, or (a game being tried) in the app's files. */
    fun configText(context: Context, cfg: GameConfig): String {
        if (cfg.tried) return java.io.File(GameDetect.dir(context.filesDir), cfg.id + ".json").readText()
        val assets = context.assets
        return assets.list("")!!.first { name ->
            name.endsWith(".json") && runCatching { JSONObject(assets.open(name).bufferedReader().use { it.readText() }).getString("id") == cfg.id }.getOrDefault(false)
        }.let { assets.open(it).bufferedReader().use { r -> r.readText() } }
    }

    private fun parse(text: String): GameConfig? {
        val j = JSONObject(text)
        // games still being brought up on the desktop runner aren't listed in the app yet
        if (j.optBoolean("in_progress")) return null
        return GameConfig(
            id = j.getString("id"),
            title = j.getString("title"),
            parent = j.optString("parent"),
            variantName = j.optString("variant_name"),
            platform = j.getString("platform"),
            exe = j.getString("exe"),
            sha1 = j.getString("sha1").lowercase(),
            version = j.optString("version"),
            notes = j.optString("notes"),
            onlineNote = j.optJSONObject("online_play")?.optString("note").orEmpty(),
            cheats = j.optJSONObject("cheats")?.let { o ->
                o.keys().asSequence().associateWith { k -> o.getJSONObject(k).optString("name", k) }
            } ?: emptyMap(),
            achievements = j.optJSONObject("achievements")?.optJSONArray("list")?.let { a ->
                (0 until a.length()).map { k -> a.getJSONObject(k).let { Achievement(it.getString("name"), it.optString("desc"), it.optString("api"), it.optString("rule")) } }
            } ?: emptyList(),
            bundleId = j.optString("bundle_id"),
            touchLayout = j.optString("touch_layout", "sadx"),
            flatMap = j.optBoolean("flat_map", false),
            rendererAuto = j.optString("renderer_auto", "opengl"),
            buildRev = j.optInt("build_rev", 0),
            requires = j.optJSONArray("requires")?.let { a -> (0 until a.length()).map { a.getString(it) } } ?: emptyList(),
            controls = j.optJSONArray("controls")?.let { a ->
                (0 until a.length()).map { k -> a.getJSONObject(k).let { it.getString("do") to it.getString("does") } }
            } ?: emptyList(),
            touchPrompts = j.optJSONObject("touch_ui")?.optJSONArray("prompts")?.let { a -> (0 until a.length()).map { a.getString(it) } }
                ?: emptyList(),
            controlsScreen = j.optJSONObject("touch_ui")?.optString("controls_screen") ?: "",
            otherSha1 = j.optJSONArray("other_versions")?.let { a ->
                (0 until a.length()).map { k -> a.getJSONObject(k).getString("sha1").lowercase() }
            } ?: emptyList(),
            modules = j.optJSONArray("modules")?.let { a -> (0 until a.length()).map { a.getString(it) } } ?: emptyList(),
            is3 = j.optJSONObject("is3_install")?.let { o ->
                val g = o.optJSONObject("groups")
                GameConfig.Is3Install(g?.keys()?.asSequence()?.joinToString("\n") { "$it=${g.getString(it)}" } ?: "",
                    o.optString("patch", ""),
                    o.optJSONArray("keep")?.let { a -> (0 until a.length()).joinToString("\n") { a.getString(it).lowercase() } } ?: "")
            },
            serverJson = j.optJSONObject("server")?.let { sv ->
                // the server's own config: its exe and DLLs, with the game's DLL aliases and real sockets
                JSONObject().put("id", j.getString("id") + "-server").put("title", j.getString("title") + " server")
                    .put("platform", j.getString("platform")).put("exe", sv.getString("exe"))
                    .put("modules", sv.optJSONArray("modules") ?: org.json.JSONArray())
                    .apply { j.optJSONObject("module_aliases")?.let { put("module_aliases", it) } }
                    .put("ws2_sockets", true).put("port", sv.optInt("port", 0)).toString()
            } ?: "",
            redist = j.optJSONArray("redist")?.let { a ->
                (0 until a.length()).map { k ->
                    val r = a.getJSONObject(k)
                    val f = r.getJSONObject("files")
                    Redist(r.getString("installer"), r.optString("to", ""), f.keys().asSequence().associateWith { f.getString(it) })
                }
            } ?: emptyList(),
            fpsButtons = j.optJSONArray("fps_buttons")?.let { a ->
                (0 until a.length()).map { k -> a.getJSONObject(k).let { it.getString("label") to it.getString("key") } }
            } ?: emptyList(),
            fpsGestures = j.optJSONObject("fps_gestures")?.let { o ->
                o.keys().asSequence().associateWith { o.getString(it) }
            } ?: emptyMap(),
            touchSteer = j.optBoolean("touch_steer", false),
            fpsMore = j.optJSONArray("fps_more")?.let { a ->
                (0 until a.length()).map { k -> a.getJSONObject(k).let { it.getString("label") to it.getString("key") } }
            } ?: emptyList(),
            godotVersion = j.optString("godot_version"),
            steamApp = j.optInt("steam_app", 0).takeIf { it != 0 } ?: j.optJSONObject("achievements")?.optInt("steam_app", 0) ?: 0,
            tried = j.optBoolean("tried"),
            engine = j.optString("engine"),
            pcSaveFolder = j.optJSONObject("pc_saves")?.optString("folder") ?: "",
            pcSaveWhere = j.optJSONObject("pc_saves")?.optString("where") ?: "",
            limit60 = j.optBoolean("limit_60fps"),
            rgssVersion = j.optInt("rgss_version"),
            modFolders = j.optJSONObject("mod_folders")?.let { o ->
                o.keys().asSequence().associate { it.lowercase() to o.getString(it) }
            } ?: emptyMap(),
            levelSelectJson = j.optJSONObject("level_select")?.toString() ?: "",
            gamepad = j.optJSONObject("gamepad")?.let { o -> o.keys().asSequence().associate { it.lowercase() to o.getString(it) } } ?: emptyMap(),
            padKeys = j.optJSONObject("pad_keys")?.let { o -> o.keys().asSequence().associateWith { o.getString(it) } } ?: emptyMap(),
            webKeys = j.optJSONArray("web_keys") ?: org.json.JSONArray(),
            exePattern = j.optString("exe_pattern"),
            webName = j.optString("web_name"),
            ps2Boot = j.optJSONObject("ps2")?.optString("boot") ?: "",
            ps2Overlays = j.optJSONObject("ps2")?.optString("overlays") ?: "",
            ps2Skip = j.optJSONObject("ps2")?.optJSONArray("skip_overlays")?.let { a -> (0 until a.length()).joinToString(",") { a.getString(it) } } ?: "",
            padWinKeys = j.optJSONObject("pad_win_keys")?.let { o ->
                o.keys().asSequence().associateWith { FpsControls.keyCode(o.getString(it)) }.filterValues { it in 1..0xFF }
            } ?: emptyMap(),
            j2meScreen = j.optJSONObject("j2me")?.optJSONArray("screen")?.let { it.getInt(0) to it.getInt(1) } ?: (176 to 208),
            j2meKeys = j.optJSONObject("j2me")?.optString("keys", "nokia") ?: "nokia",
            j2meTouch = j.optJSONObject("j2me")?.optBoolean("touch", false) ?: false,
            j2meLandscape = j.optJSONObject("j2me")?.optBoolean("landscape", false) ?: false,
            j2meButtons = j.optJSONObject("j2me")?.optJSONArray("buttons")?.let { a ->
                (0 until a.length()).map { k -> a.getJSONObject(k).let {
                    GameConfig.J2meButton(it.getString("label"), it.getString("key"), it.optString("place", "main"), it.optString("pad"))
                } }
            } ?: emptyList(),
            padButtons = j.optJSONArray("pad_buttons")?.let { a ->
                (0 until a.length()).map { k -> a.getJSONObject(k).let { GameConfig.PadButton(it.optString("label"), it.optString("button"), it.optString("icon"), TouchPad.place(it)) } }
            } ?: emptyList(),
            padStick = j.optBoolean("pad_stick", false),
            padCamera = j.optBoolean("pad_camera", false),
            padCameraMouse = j.optBoolean("pad_camera_mouse", false),
            vr = j.optBoolean("vr"),
            vrSpots = j.optString("vr_spots"),
            registry = j.optJSONArray("registry")?.let { a -> (0 until a.length()).joinToString("\n") { k ->
                a.getJSONArray(k).let { "${it.getString(0)}\t${it.getString(1)}\t${it.getInt(2)}" } } } ?: "",
            touchPadJson = j.optJSONObject("touch_pad")?.toString() ?: "",
            spuImages = j.optJSONArray("spu_images")?.let { a -> (0 until a.length()).map { a.getString(it) } } ?: emptyList(),
        )
    }
}

/**
 * DLLs a game needs that aren't in its folder as they are, but inside a redistributable installer that came with it
 * (the Visual C++ 2005 runtime in a GOG game's __redist folder): [installer] and [to] are relative to the game folder,
 * [files] maps each DLL's name to its SHA-1. They're taken out before the game is built.
 */
data class Redist(val installer: String, val to: String, val files: Map<String, String>)
