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
 *    "aiming" (there only while aiming) }]
 */
class TouchPad(val buttons: List<GameConfig.PadButton>, val aim: String, val aimTurn: Float, val doubleTap: String) {
    data class Own(val x: Float, val y: Float, val size: Float, val sub: String, val toggle: Boolean, val turns: Boolean, val aiming: Boolean)

    companion object {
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
                            b.optBoolean("toggle"), b.optBoolean("turns"), b.optBoolean("aiming")))
                }, j.optString("aim"), j.optDouble("aim_turn", 1.0).toFloat(), j.optString("double_tap"))
            }.onFailure { android.util.Log.w("PocketKiln", "touch_pad can't be read", it) }.getOrNull()
        }
    }
}
