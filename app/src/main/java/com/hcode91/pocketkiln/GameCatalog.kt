package com.hcode91.pocketkiln

import android.content.Context
import org.json.JSONObject

/** A supported game, loaded from the bundled game config files (no game data, just identification). */
data class GameConfig(
    val id: String,
    val title: String,
    val platform: String,
    val exe: String,
    val sha1: String,
    val notes: String,
    /** id -> display name of the memory cheats the game config defines */
    val cheats: Map<String, String> = emptyMap(),
    /** The game's achievements, in the game's own order. */
    val achievements: List<Achievement> = emptyList(),
    /** Steam app id, for the achievement pictures on Steam's public achievements page (0 = none). */
    val steamApp: Int = 0,
    /** iPhone games: the app's bundle identifier, which is how an .ipa is recognised. */
    val bundleId: String = "",
) {
    val isIphone get() = platform.startsWith("iphone")
}

data class Achievement(val name: String, val desc: String)

object GameCatalog {
    fun load(context: Context): List<GameConfig> {
        val assets = context.assets
        return (assets.list("") ?: emptyArray())
            .filter { it.endsWith(".json") }
            .mapNotNull { name ->
                runCatching {
                    val j = JSONObject(assets.open(name).bufferedReader().use { it.readText() })
                    GameConfig(
                        id = j.getString("id"),
                        title = j.getString("title"),
                        platform = j.getString("platform"),
                        exe = j.getString("exe"),
                        sha1 = j.getString("sha1").lowercase(),
                        notes = j.optString("notes"),
                        cheats = j.optJSONObject("cheats")?.let { o ->
                            o.keys().asSequence().associateWith { k -> o.getJSONObject(k).optString("name", k) }
                        } ?: emptyMap(),
                        achievements = j.optJSONObject("achievements")?.optJSONArray("list")?.let { a ->
                            (0 until a.length()).map { k -> a.getJSONObject(k).let { Achievement(it.getString("name"), it.optString("desc")) } }
                        } ?: emptyList(),
                        bundleId = j.optString("bundle_id"),
                        steamApp = j.optInt("steam_app", 0).takeIf { it != 0 } ?: j.optJSONObject("achievements")?.optInt("steam_app", 0) ?: 0,
                    )
                }.getOrNull()
            }
            .sortedBy { it.title }
    }
}
