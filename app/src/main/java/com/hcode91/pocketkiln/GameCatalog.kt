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
)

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
                    )
                }.getOrNull()
            }
            .sortedBy { it.title }
    }
}
