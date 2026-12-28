package com.hcode91.pocketkiln

import org.json.JSONObject

/**
 * An on-screen pad laid out for one game ("touch_pad" in its config), for PadControls: buttons named after what they do
 * in it, where thumbs reach them, and what a touch screen needs that a pad doesn't. The config:
 *  - "aim": the button that aims (LB), "aim_turn": how much of a drag's turn is left while it's on (0.6: finer)
 *  - "double_tap": the button a double tap on the left side presses (LS: the stick pushed in)
 *  - "buttons": [{ "button", "label", "sub" (the pad's own name for it, small) or "icon" (its symbol), "x", "y" (tenths of
 *    the screen's short side, from the left and top; below 0 from the right and bottom), "size" (its radius, the same),
 *    "toggle" (a tap turns it on, another off), "turns" (a drag that starts on it turns the camera too),
 *    "aiming" (there only while aiming), "aim_icon" (the symbol while aiming, where the button does something else then),
 *    "hold" (another button pressed as well once it has been held a while, but not while aiming) }]
 *  - "glass": see-through rings with a symbol each and the pad's own name small under it, instead of named discs
 *  - gestures on the right side, off the buttons: "two_tap" (a tap with two fingers), "two_slide" ({ "up", "down", "left",
 *    "right" }: two fingers slid that way, the button held until they lift), "flick_up" and "flick_down" (a quick flick of
 *    one finger: buttons pressed one after the other and held together, "LB+A"), "flick_ms": how long the last is held
 *  - "rev": raised when the buttons are laid out anew (what the player had moved belongs to the old one)
 */
class TouchPad(val buttons: List<GameConfig.PadButton>, val aim: String, val aimTurn: Float, val doubleTap: String,
               val glass: Boolean, val twoTap: String, val twoSlide: Map<String, String>, val flickUp: String, val flickDown: String,
               val flickMs: Long, val rev: Int) {
    data class Own(val x: Float, val y: Float, val size: Float, val sub: String, val toggle: Boolean, val turns: Boolean, val aiming: Boolean,
                   val aimIcon: String, val hold: String)

    companion object {
        /** Where a button of the usual pad ("pad_buttons") goes, if its config says: "x", "y" and "size" as above. */
        fun place(b: JSONObject): Own? = if (!b.has("x")) null else
            Own(b.getDouble("x").toFloat(), b.getDouble("y").toFloat(), b.getDouble("size").toFloat(), "", false, false, false, "", "")

        /** Null if there is none (or it can't be read: the usual pad then). */
        fun parse(json: String?): TouchPad? {
            if (json.isNullOrEmpty()) return null
            return runCatching {
                val j = JSONObject(json)
                val a = j.getJSONArray("buttons")
                TouchPad((0 until a.length()).map { k ->
                    val b = a.getJSONObject(k)
                    GameConfig.PadButton(b.getString("label"), b.getString("button"), b.optString("icon"),
                        Own(b.getDouble("x").toFloat(), b.getDouble("y").toFloat(), b.getDouble("size").toFloat(), b.optString("sub"),
                            b.optBoolean("toggle"), b.optBoolean("turns"), b.optBoolean("aiming"),
                            b.optString("aim_icon"), b.optString("hold")))
                }, j.optString("aim"), j.optDouble("aim_turn", 1.0).toFloat(), j.optString("double_tap"), j.optBoolean("glass"), j.optString("two_tap"),
                    j.optJSONObject("two_slide")?.let { o -> o.keys().asSequence().associateWith { o.getString(it) } } ?: emptyMap(),
                    j.optString("flick_up"), j.optString("flick_down"), j.optLong("flick_ms", 150), j.optInt("rev", 1))
            }.onFailure { android.util.Log.w("PocketKiln", "touch_pad can't be read", it) }.getOrNull()
        }
    }
}
