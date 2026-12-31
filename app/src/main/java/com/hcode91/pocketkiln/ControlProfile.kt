package com.hcode91.pocketkiln

import android.content.Context
import android.view.KeyEvent
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * A control profile for a PC game: what the player has set up to play it with, on top of (or instead of) the game's
 * own touch layout. Several per game, one active; kept in files/controls/<game id>.json, and exported or imported as a
 * single profile file.
 *
 *  - [buttons]: on-screen buttons the player added, each bound to an action
 *  - [gestures]: two- and three-finger taps, two-finger swipes and pinches on the screen, each bound to an action
 *  - [physical]: controller buttons, triggers, stick directions and keyboard keys, each bound to an action in place of
 *    what it does by default
 *  - [layout]: how the game's own touch layout shows underneath: [LAYOUT_SHOWN], [LAYOUT_FADED] or [LAYOUT_HIDDEN]
 *
 * Positions are fractions of the screen (0..1 across and down), so a profile fits any phone.
 */
data class ControlProfile(
    val name: String,
    val layout: String = LAYOUT_SHOWN,
    val buttons: List<TouchButton> = emptyList(),
    val gestures: Map<String, Binding> = emptyMap(),
    val physical: Map<String, Binding> = emptyMap(),
) {
    /** An on-screen button: its centre ([x], [y], fractions of the screen), size in dp, shape, label and action. */
    data class TouchButton(
        val id: Long,
        val x: Float,
        val y: Float,
        val size: Int = 64,
        val round: Boolean = true,
        val label: String = "",
        val binding: Binding = Binding.None,
    )

    fun toJson(): JSONObject = JSONObject()
        .put("name", name)
        .put("layout", layout)
        .put("buttons", JSONArray().apply {
            buttons.forEach { b ->
                put(JSONObject().put("id", b.id).put("x", b.x.toDouble()).put("y", b.y.toDouble()).put("size", b.size)
                    .put("round", b.round).put("label", b.label).put("binding", b.binding.toJson()))
            }
        })
        .put("gestures", JSONObject().apply { gestures.forEach { (k, v) -> put(k, v.toJson()) } })
        .put("physical", JSONObject().apply { physical.forEach { (k, v) -> put(k, v.toJson()) } })

    companion object {
        const val LAYOUT_SHOWN = "shown"
        const val LAYOUT_FADED = "faded"
        const val LAYOUT_HIDDEN = "hidden"
        const val DEFAULT_NAME = "Default"

        fun fromJson(j: JSONObject) = ControlProfile(
            name = j.optString("name", DEFAULT_NAME).ifBlank { DEFAULT_NAME },
            layout = j.optString("layout", LAYOUT_SHOWN).takeIf { it in listOf(LAYOUT_SHOWN, LAYOUT_FADED, LAYOUT_HIDDEN) } ?: LAYOUT_SHOWN,
            buttons = j.optJSONArray("buttons")?.let { a ->
                (0 until a.length()).mapNotNull { k ->
                    val b = a.optJSONObject(k) ?: return@mapNotNull null
                    TouchButton(
                        id = b.optLong("id", k.toLong()),
                        x = b.optDouble("x", 0.5).toFloat().coerceIn(0f, 1f),
                        y = b.optDouble("y", 0.5).toFloat().coerceIn(0f, 1f),
                        size = b.optInt("size", 64).coerceIn(32, 200),
                        round = b.optBoolean("round", true),
                        label = b.optString("label").take(12),
                        binding = Binding.fromJson(b.optJSONObject("binding")),
                    )
                }
            } ?: emptyList(),
            gestures = j.optJSONObject("gestures")?.let { o ->
                o.keys().asSequence().filter { it in GESTURES }.associateWith { Binding.fromJson(o.optJSONObject(it)) }
                    .filterValues { it != Binding.None }
            } ?: emptyMap(),
            physical = j.optJSONObject("physical")?.let { o ->
                o.keys().asSequence().associateWith { Binding.fromJson(o.optJSONObject(it)) }.filterValues { it != Binding.None }
            } ?: emptyMap(),
        )

        /** The screen gestures that can be bound, and their names. */
        val GESTURES = linkedMapOf(
            "tap2" to "Two-finger tap",
            "tap3" to "Three-finger tap",
            "swipe2_up" to "Two-finger swipe up",
            "swipe2_down" to "Two-finger swipe down",
            "swipe2_left" to "Two-finger swipe left",
            "swipe2_right" to "Two-finger swipe right",
            "pinch_in" to "Pinch in",
            "pinch_out" to "Pinch out (spread)",
        )

        /** Controller inputs that aren't key presses: triggers and stick directions, read from the controller's axes. */
        val AXIS_INPUTS = linkedMapOf(
            "axis:lt" to "Left trigger (L2)",
            "axis:rt" to "Right trigger (R2)",
            "axis:ls_up" to "Left stick up", "axis:ls_down" to "Left stick down",
            "axis:ls_left" to "Left stick left", "axis:ls_right" to "Left stick right",
            "axis:rs_up" to "Right stick up", "axis:rs_down" to "Right stick down",
            "axis:rs_left" to "Right stick left", "axis:rs_right" to "Right stick right",
        )

        /** The name of a physical input: "key:<Android key code>" or one of [AXIS_INPUTS]. */
        fun inputName(input: String): String = AXIS_INPUTS[input] ?: input.removePrefix("key:").toIntOrNull()?.let { code ->
            PAD_KEY_NAMES[code] ?: KeyEvent.keyCodeToString(code).removePrefix("KEYCODE_").replace('_', ' ').lowercase()
                .replaceFirstChar { it.uppercase() }
        } ?: input

        private val PAD_KEY_NAMES = mapOf(
            KeyEvent.KEYCODE_BUTTON_A to "Controller A", KeyEvent.KEYCODE_BUTTON_B to "Controller B",
            KeyEvent.KEYCODE_BUTTON_X to "Controller X", KeyEvent.KEYCODE_BUTTON_Y to "Controller Y",
            KeyEvent.KEYCODE_BUTTON_L1 to "Controller LB (L1)", KeyEvent.KEYCODE_BUTTON_R1 to "Controller RB (R1)",
            KeyEvent.KEYCODE_BUTTON_L2 to "Controller L2", KeyEvent.KEYCODE_BUTTON_R2 to "Controller R2",
            KeyEvent.KEYCODE_BUTTON_THUMBL to "Left stick press", KeyEvent.KEYCODE_BUTTON_THUMBR to "Right stick press",
            KeyEvent.KEYCODE_BUTTON_START to "Controller Start", KeyEvent.KEYCODE_BUTTON_SELECT to "Controller Back / Select",
            KeyEvent.KEYCODE_DPAD_UP to "D-pad up", KeyEvent.KEYCODE_DPAD_DOWN to "D-pad down",
            KeyEvent.KEYCODE_DPAD_LEFT to "D-pad left", KeyEvent.KEYCODE_DPAD_RIGHT to "D-pad right",
        )
    }
}

/**
 * What an input does in the game. Touch actions ([Tap], [Hold], [Swipe], [Pinch]) happen at a point of the screen
 * (fractions); in a PC game a touch is the mouse there: a tap clicks, a two-finger tap right-clicks, a swipe drags with
 * the button held, a pinch scrolls the wheel there (zoom).
 */
sealed class Binding {
    object None : Binding()
    /** A controller button: one of [PAD_BUTTONS]. */
    data class Pad(val button: String) : Binding()
    /** A keyboard key: a Windows virtual-key code (see [Keys]). */
    data class Key(val vk: Int) : Binding()
    /** A mouse button: 0 left, 1 right, 2 middle. */
    data class Mouse(val button: Int) : Binding()
    /** The mouse wheel: +1 up, -1 down, a few clicks. */
    data class Wheel(val dir: Int) : Binding()
    /** A tap at a point, with one finger (a click) or two (a right-click). */
    data class Tap(val x: Float, val y: Float, val fingers: Int = 1) : Binding()
    /** A touch held at a point for as long as the input is held (the mouse button held there). */
    data class Hold(val x: Float, val y: Float) : Binding()
    /** A swipe from a point to another over [ms] milliseconds (a drag with the button held). */
    data class Swipe(val x: Float, val y: Float, val toX: Float, val toY: Float, val ms: Int = 250) : Binding()
    /** A pinch at a point: in (zoom out) or out (zoom in). */
    data class Pinch(val x: Float, val y: Float, val out: Boolean) : Binding()

    /** Whether the action happens at a point of the screen (the editor asks for one). */
    val needsSpot get() = this is Tap || this is Hold || this is Swipe || this is Pinch

    fun describe(): String = when (this) {
        None -> "Nothing"
        is Pad -> "Controller ${PAD_BUTTONS[button] ?: button}"
        is Key -> "Key ${Keys.name(vk)}"
        is Mouse -> listOf("Left click", "Right click", "Middle click").getOrElse(button) { "Click" }
        is Wheel -> if (dir > 0) "Mouse wheel up" else "Mouse wheel down"
        is Tap -> (if (fingers == 2) "Two-finger tap" else "Tap") + " at ${spot(x, y)}"
        is Hold -> "Hold at ${spot(x, y)}"
        is Swipe -> "Swipe from ${spot(x, y)} to ${spot(toX, toY)}"
        is Pinch -> (if (out) "Pinch out (zoom in)" else "Pinch in (zoom out)") + " at ${spot(x, y)}"
    }

    fun toJson(): JSONObject = when (this) {
        None -> JSONObject().put("type", "none")
        is Pad -> JSONObject().put("type", "pad").put("button", button)
        is Key -> JSONObject().put("type", "key").put("vk", vk)
        is Mouse -> JSONObject().put("type", "mouse").put("button", button)
        is Wheel -> JSONObject().put("type", "wheel").put("dir", dir)
        is Tap -> JSONObject().put("type", "tap").put("x", x.toDouble()).put("y", y.toDouble()).put("fingers", fingers)
        is Hold -> JSONObject().put("type", "hold").put("x", x.toDouble()).put("y", y.toDouble())
        is Swipe -> JSONObject().put("type", "swipe").put("x", x.toDouble()).put("y", y.toDouble())
            .put("to_x", toX.toDouble()).put("to_y", toY.toDouble()).put("ms", ms)
        is Pinch -> JSONObject().put("type", "pinch").put("x", x.toDouble()).put("y", y.toDouble()).put("out", out)
    }

    companion object {
        /** The XInput buttons a binding can press, by name, and what they're called. */
        val PAD_BUTTONS = linkedMapOf(
            "A" to "A", "B" to "B", "X" to "X", "Y" to "Y", "LB" to "LB", "RB" to "RB", "LT" to "LT (left trigger)",
            "RT" to "RT (right trigger)", "START" to "Start", "BACK" to "Back", "LS" to "Left stick press",
            "RS" to "Right stick press", "UP" to "D-pad up", "DOWN" to "D-pad down", "LEFT" to "D-pad left",
            "RIGHT" to "D-pad right",
        )
        /** XInput's button bits (the triggers are analogue: LT and RT are handled apart). */
        val PAD_BITS = mapOf(
            "UP" to 0x0001, "DOWN" to 0x0002, "LEFT" to 0x0004, "RIGHT" to 0x0008, "START" to 0x0010, "BACK" to 0x0020,
            "LS" to 0x0040, "RS" to 0x0080, "LB" to 0x0100, "RB" to 0x0200, "A" to 0x1000, "B" to 0x2000, "X" to 0x4000,
            "Y" to 0x8000,
        )

        private fun spot(x: Float, y: Float) = "${(x * 100).toInt()}% across, ${(y * 100).toInt()}% down"
        private fun f(j: JSONObject, k: String, d: Double = 0.5) = j.optDouble(k, d).toFloat().coerceIn(0f, 1f)

        fun fromJson(j: JSONObject?): Binding {
            if (j == null) return None
            return when (j.optString("type")) {
                "pad" -> j.optString("button").takeIf { it in PAD_BUTTONS }?.let { Pad(it) } ?: None
                "key" -> j.optInt("vk", 0).takeIf { it in 1..254 }?.let { Key(it) } ?: None
                "mouse" -> Mouse(j.optInt("button", 0).coerceIn(0, 2))
                "wheel" -> Wheel(if (j.optInt("dir", 1) >= 0) 1 else -1)
                "tap" -> Tap(f(j, "x"), f(j, "y"), if (j.optInt("fingers", 1) == 2) 2 else 1)
                "hold" -> Hold(f(j, "x"), f(j, "y"))
                "swipe" -> Swipe(f(j, "x"), f(j, "y"), f(j, "to_x"), f(j, "to_y"), j.optInt("ms", 250).coerceIn(50, 2000))
                "pinch" -> Pinch(f(j, "x"), f(j, "y"), j.optBoolean("out"))
                else -> None
            }
        }
    }
}

/** Keyboard keys: Windows virtual-key codes, their names, and the Android key codes a physical keyboard sends. */
object Keys {
    /** The keys a binding can press, in the order they're offered. */
    val ALL: List<Pair<Int, String>> = buildList {
        for (c in 'A'..'Z') add(c.code to c.toString())
        for (c in '0'..'9') add(c.code to c.toString())
        addAll(listOf(
            0x0D to "Enter", 0x1B to "Esc", 0x20 to "Space", 0x09 to "Tab", 0x08 to "Backspace",
            0x10 to "Shift", 0x11 to "Ctrl", 0x12 to "Alt", 0x14 to "Caps Lock",
            0x26 to "Up", 0x28 to "Down", 0x25 to "Left", 0x27 to "Right",
            0x2D to "Insert", 0x2E to "Delete", 0x24 to "Home", 0x23 to "End", 0x21 to "Page Up", 0x22 to "Page Down",
            0xBC to ",", 0xBE to ".", 0xBF to "/", 0xBA to ";", 0xDE to "'", 0xDB to "[", 0xDD to "]", 0xDC to "\\",
            0xBD to "-", 0xBB to "=", 0xC0 to "`",
        ))
        for (n in 1..12) add((0x6F + n) to "F$n")
        for (n in 0..9) add((0x60 + n) to "Numpad $n")
    }
    private val NAMES = ALL.toMap()
    fun name(vk: Int) = NAMES[vk] ?: "0x%02X".format(vk)

    /** The Windows key a physical keyboard's key is, or 0 (not a keyboard key: a controller button, volume, back). */
    fun vkFor(code: Int): Int = when (code) {
        in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z -> 'A'.code + (code - KeyEvent.KEYCODE_A)
        in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9 -> '0'.code + (code - KeyEvent.KEYCODE_0)
        in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12 -> 0x70 + (code - KeyEvent.KEYCODE_F1)
        in KeyEvent.KEYCODE_NUMPAD_0..KeyEvent.KEYCODE_NUMPAD_9 -> 0x60 + (code - KeyEvent.KEYCODE_NUMPAD_0)
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> 0x0D
        KeyEvent.KEYCODE_ESCAPE -> 0x1B
        KeyEvent.KEYCODE_SPACE -> 0x20
        KeyEvent.KEYCODE_TAB -> 0x09
        KeyEvent.KEYCODE_DEL -> 0x08
        KeyEvent.KEYCODE_FORWARD_DEL -> 0x2E
        KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_SHIFT_RIGHT -> 0x10
        KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_CTRL_RIGHT -> 0x11
        KeyEvent.KEYCODE_ALT_LEFT, KeyEvent.KEYCODE_ALT_RIGHT -> 0x12
        KeyEvent.KEYCODE_CAPS_LOCK -> 0x14
        KeyEvent.KEYCODE_DPAD_UP -> 0x26
        KeyEvent.KEYCODE_DPAD_DOWN -> 0x28
        KeyEvent.KEYCODE_DPAD_LEFT -> 0x25
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0x27
        KeyEvent.KEYCODE_INSERT -> 0x2D
        KeyEvent.KEYCODE_MOVE_HOME -> 0x24
        KeyEvent.KEYCODE_MOVE_END -> 0x23
        KeyEvent.KEYCODE_PAGE_UP -> 0x21
        KeyEvent.KEYCODE_PAGE_DOWN -> 0x22
        KeyEvent.KEYCODE_COMMA -> 0xBC
        KeyEvent.KEYCODE_PERIOD -> 0xBE
        KeyEvent.KEYCODE_SLASH -> 0xBF
        KeyEvent.KEYCODE_SEMICOLON -> 0xBA
        KeyEvent.KEYCODE_APOSTROPHE -> 0xDE
        KeyEvent.KEYCODE_LEFT_BRACKET -> 0xDB
        KeyEvent.KEYCODE_RIGHT_BRACKET -> 0xDD
        KeyEvent.KEYCODE_BACKSLASH -> 0xDC
        KeyEvent.KEYCODE_MINUS -> 0xBD
        KeyEvent.KEYCODE_EQUALS -> 0xBB
        KeyEvent.KEYCODE_GRAVE -> 0xC0
        else -> 0
    }

    /** The Android key code of a Windows key, or 0. */
    fun codeFor(vk: Int): Int = CODES[vk] ?: 0
    private val CODES: Map<Int, Int> by lazy {
        val m = HashMap<Int, Int>()
        for (code in 1..KeyEvent.getMaxKeyCode()) { val vk = vkFor(code); if (vk != 0) m.putIfAbsent(vk, code) }
        m
    }

    /** Whether a key event comes from a keyboard (not a controller): the d-pad keys of a controller stay controller. */
    fun fromKeyboard(e: KeyEvent) = e.source and android.view.InputDevice.SOURCE_KEYBOARD == android.view.InputDevice.SOURCE_KEYBOARD &&
        e.source and android.view.InputDevice.SOURCE_GAMEPAD != android.view.InputDevice.SOURCE_GAMEPAD &&
        e.source and android.view.InputDevice.SOURCE_DPAD != android.view.InputDevice.SOURCE_DPAD &&
        e.device?.keyboardType == android.view.InputDevice.KEYBOARD_TYPE_ALPHABETIC
}

/** A game's profiles: files/controls/<game id>.json holds them all and which one is in use. */
object ControlProfiles {
    private fun file(c: Context, gameId: String) = File(File(c.filesDir, "controls"), "$gameId.json")

    /** The game's profiles (at least "Default", the game's own layout unchanged) and the active one's name. */
    fun load(c: Context, gameId: String): Pair<List<ControlProfile>, String> {
        val j = runCatching { JSONObject(file(c, gameId).readText()) }.getOrNull()
        val list = j?.optJSONArray("profiles")?.let { a ->
            (0 until a.length()).mapNotNull { k -> a.optJSONObject(k)?.let { runCatching { ControlProfile.fromJson(it) }.getOrNull() } }
        }?.distinctBy { it.name }.orEmpty().ifEmpty { listOf(ControlProfile(ControlProfile.DEFAULT_NAME)) }
        val active = j?.optString("active")?.takeIf { n -> list.any { it.name == n } } ?: list[0].name
        return list to active
    }

    fun save(c: Context, gameId: String, profiles: List<ControlProfile>, active: String) {
        val f = file(c, gameId)
        f.parentFile?.mkdirs()
        val tmp = File(f.path + ".tmp")
        tmp.writeText(JSONObject().put("active", active)
            .put("profiles", JSONArray().apply { profiles.forEach { put(it.toJson()) } }).toString(1))
        tmp.renameTo(f)
    }

    /** The profile the game plays with. */
    fun active(c: Context, gameId: String): ControlProfile = load(c, gameId).let { (l, a) -> l.first { it.name == a } }

    /** What a game starts with, until the player has changed anything of its controls. */
    fun seed(c: Context, gameId: String, p: ControlProfile) { if (!file(c, gameId).exists()) save(c, gameId, listOf(p), p.name) }

    fun setActive(c: Context, gameId: String, name: String) {
        val (l, _) = load(c, gameId)
        if (l.any { it.name == name }) save(c, gameId, l, name)
    }

    /** A profile as an export file's text: it and the game it was made for. */
    fun export(gameId: String, gameTitle: String, p: ControlProfile): String =
        JSONObject().put("pocketkiln_controls", 1).put("game", gameId).put("game_title", gameTitle).put("profile", p.toJson()).toString(1)

    /** A profile from an export file's text, and the game id it was made for; null if it isn't one. */
    fun import(text: String): Pair<ControlProfile, String>? = runCatching {
        val j = JSONObject(text)
        if (j.optInt("pocketkiln_controls") != 1) return null
        ControlProfile.fromJson(j.getJSONObject("profile")) to j.optString("game")
    }.getOrNull()

    /** [name], or "name 2", "name 3"... if a profile has that name already. */
    fun freeName(list: List<ControlProfile>, name: String): String {
        val base = name.trim().ifEmpty { "Profile" }.take(30)
        if (list.none { it.name == base }) return base
        var n = 2
        while (list.any { it.name == "$base $n" }) n++
        return "$base $n"
    }
}
