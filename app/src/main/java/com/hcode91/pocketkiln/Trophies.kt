package com.hcode91.pocketkiln

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.RandomAccessFile

/**
 * A PS3 game's trophies: their names, descriptions and pictures, from the trophy set in the player's own copy
 * (PS3_GAME/TROPDIR/<set>/TROPHY.TRP), copied into the app's files once. The PS3 player keeps which are unlocked
 * (kiln/runtimeppc/ppu_trophy.cpp), each by its place in the set.
 */
object Trophies {
    class Trophy(val id: String, val name: String, val desc: String, val grade: String, val hidden: Boolean)

    private const val VERSION = 1

    private fun listFile(filesDir: File, id: String) = File(filesDir, "games/$id/trophies.json")

    /** The game's trophies as its achievements; [cfg] as it is until they've been read from its folder. */
    fun with(context: Context, cfg: GameConfig): GameConfig {
        val f = listFile(context.filesDir, cfg.id)
        if (!f.exists()) return cfg
        val list = runCatching {
            val a = JSONObject(f.readText()).getJSONArray("list")
            (0 until a.length()).map { k -> a.getJSONObject(k).let {
                Achievement(it.getString("name"), it.getString("desc"), grade = it.getString("grade"), hidden = it.getBoolean("hidden"))
            } }
        }.getOrNull() ?: return cfg
        return if (list.isEmpty()) cfg else cfg.copy(achievements = list)
    }

    /** Reads the trophies in [game] (the folder with PS3_GAME) if they haven't been. True if there are new ones to show. */
    fun read(context: Context, cfg: GameConfig, game: File): Boolean {
        val out = listFile(context.filesDir, cfg.id)
        if (runCatching { JSONObject(out.readText()).getInt("version") }.getOrDefault(0) == VERSION) return false
        val trp = File(game, "PS3_GAME/TROPDIR").listFiles()?.sortedBy { it.name }?.map { File(it, "TROPHY.TRP") }?.firstOrNull { it.isFile } ?: return false
        val pictures = Achievements.iconDir(context, cfg).apply { mkdirs() }
        val list = extract(trp) { i, bytes -> File(pictures, "$i.jpg").writeBytes(bytes) }
        if (list.isEmpty()) return false
        val a = JSONArray()
        for (t in list) a.put(JSONObject().put("name", t.name).put("desc", t.desc).put("grade", t.grade).put("hidden", t.hidden))
        out.parentFile?.mkdirs()
        val tmp = File(out.path + ".tmp")
        tmp.writeText(JSONObject().put("version", VERSION).put("list", a).toString())
        return tmp.renameTo(out)
    }

    /** The trophies in a TROPHY.TRP, in the set's order, and each one's picture (its place in the list, a PNG). */
    fun extract(trp: File, picture: (Int, ByteArray) -> Unit): List<Trophy> = RandomAccessFile(trp, "r").use { f ->
        val total = f.length()
        if (total < 64 || f.readInt() != 0xDCA24D00.toInt()) return emptyList()
        f.seek(16)
        val n = f.readInt(); val size = f.readInt()
        if (n !in 1..4096 || size !in 48..4096) return emptyList()
        val files = HashMap<String, Pair<Long, Long>>()
        val e = ByteArray(32)
        for (i in 0 until n) {
            val at = 64L + i.toLong() * size
            if (at + 48 > total) break
            f.seek(at); f.readFully(e)
            val off = f.readLong(); val len = f.readLong()
            if (off < 0 || len < 0 || len > (4 shl 20) || off > total - len) continue
            files[String(e, Charsets.ISO_8859_1).substringBefore('\u0000').uppercase()] = off to len
        }
        fun file(name: String): ByteArray? = files[name]?.let { (off, len) -> ByteArray(len.toInt()).also { f.seek(off); f.readFully(it) } }
        // the set's order is its TROPCONF.SFM's; the words are in English (TROP_01), or the set's own language without one
        val conf = String(file("TROPCONF.SFM") ?: return emptyList(), Charsets.UTF_8)
        val words = String(file("TROP_01.SFM") ?: file("TROP.SFM") ?: ByteArray(0), Charsets.UTF_8)
        fun attr(tag: String, name: String) = Regex("""\s$name="([^"]*)"""").find(tag)?.groupValues?.get(1) ?: ""
        val text = Regex("""<trophy\s([^>]*[^/])>(.*?)</trophy>""", RegexOption.DOT_MATCHES_ALL).findAll(words)
            .associate { attr(" " + it.groupValues[1], "id") to it.groupValues[2] }
        fun word(id: String, tag: String) = Regex("<$tag>(.*?)</$tag>", RegexOption.DOT_MATCHES_ALL).find(text[id] ?: "")?.groupValues?.get(1)?.let { plain(it.trim()) } ?: ""
        val list = Regex("""<trophy\s[^>]*>""").findAll(conf).take(128).map { m ->
            val id = attr(m.value, "id")
            Trophy(id, word(id, "name").ifEmpty { "Trophy $id" }, word(id, "detail"),
                when (attr(m.value, "ttype")) { "P" -> "Platinum"; "G" -> "Gold"; "S" -> "Silver"; else -> "Bronze" }, attr(m.value, "hidden") == "yes")
        }.toList()
        list.forEachIndexed { i, t -> file("TROP${t.id}.PNG")?.let { picture(i, it) } }
        list
    }

    private fun plain(s: String) = s.replace("&lt;", "<").replace("&gt;", ">").replace("&quot;", "\"").replace("&apos;", "'").replace("&amp;", "&")
}
