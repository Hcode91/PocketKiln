package com.hcode91.pocketkiln

import android.content.Context
import `in`.dragonbra.javasteam.base.ClientMsgProtobuf
import `in`.dragonbra.javasteam.enums.EMsg
import `in`.dragonbra.javasteam.enums.EResult
import `in`.dragonbra.javasteam.protobufs.steamclient.SteammessagesClientserverUserstats.CMsgClientStoreUserStats2
import `in`.dragonbra.javasteam.steam.handlers.steamuserstats.SteamUserStats
import `in`.dragonbra.javasteam.steam.steamclient.SteamClient
import `in`.dragonbra.javasteam.types.KeyValue
import java.io.File
import java.util.concurrent.TimeUnit

/**
 * A Steam game's achievements and stats, kept in step with the player's own Steam account (the one signed in for
 * downloads).
 *
 * Before a game starts, what Steam has is merged into the game's save folder: unlocked achievements and stats
 * (taking the larger value) into steam_stats.txt, which the game reads through the steam_api64.dll stand-in, and the
 * unlocks into achievements.txt for PocketKiln's own list. The game's achievement list (names, descriptions) is kept
 * in the app's files for games whose config doesn't list them.
 *
 * Afterwards, what the game unlocked or raised on the phone is sent to Steam (never lowered or taken away), and
 * Steam is asked again to check what it kept.
 *
 * Every call here blocks: run them off the main thread.
 */
object SteamStats {
    /** An achievement: [bit] of stat [statId]. */
    class Ach(val statId: Int, val bit: Int, val api: String, val name: String, val desc: String,
              val progressStat: String = "", val progressMax: String = "")
    /** A plain stat the game reads and writes by [name]. */
    class Stat(val id: Int, val name: String, val isFloat: Boolean)

    private class Snapshot(val crc: Int, val values: Map<Int, Int>, val achs: List<Ach>, val stats: List<Stat>, val times: Map<String, Long>) {
        fun unlocked(a: Ach) = (values[a.statId] ?: 0) ushr a.bit and 1 == 1
    }

    /** The game's achievement list from Steam, kept for configs that don't have one: api, name, description per line. */
    fun listFile(ctx: Context, appId: Int) = File(ctx.filesDir, "steam_achievements/$appId.tsv")

    private fun text(kv: KeyValue?): String {
        if (kv == null) return ""
        if (kv.children.isNotEmpty()) return kv["english"].value ?: kv.children.firstNotNullOfOrNull { it.value } ?: ""
        return kv.value ?: ""
    }

    private fun fetch(client: SteamClient, appId: Int): Snapshot {
        val h = client.getHandler(SteamUserStats::class.java) ?: throw SteamAccount.Failed("Steam stats aren't available.")
        val me = client.steamID ?: throw SteamAccount.Failed("Not signed in to Steam.")
        val cb = h.getUserStats(appId, me).toFuture().get(20, TimeUnit.SECONDS)
        if (cb.result != EResult.OK) throw SteamAccount.Failed("Steam didn't send this game's achievements (${cb.result}).")
        val values = HashMap<Int, Int>()
        cb.stats.forEach { values[it.statId] = it.statValue }
        val times = HashMap<Int, List<Int>>()
        cb.achievementBlocks.forEach { b ->
            times[b.achievementId] = b.unlockTime
            var v = values[b.achievementId] ?: 0
            b.unlockTime.forEachIndexed { i, t -> if (t != 0 && i < 32) v = v or (1 shl i) }
            values[b.achievementId] = v
        }
        var root = cb.schemaKeyValues
        if (root["stats"].children.isEmpty()) root = root.children.firstOrNull { it["stats"].children.isNotEmpty() } ?: root
        val achs = ArrayList<Ach>()
        val stats = ArrayList<Stat>()
        val unlockTimes = HashMap<String, Long>()
        for (s in root["stats"].children) {
            val id = s.name?.toIntOrNull() ?: continue
            val type = (s["type"].value ?: s["type_int"].value ?: "").uppercase()
            val bits = s["bits"].children
            if (bits.isNotEmpty()) {
                for (b in bits) {
                    val bit = b.name?.toIntOrNull() ?: continue
                    val api = b["name"].value ?: continue
                    val d = b["display"]
                    // unlocked by Steam itself once a stat reaches a value
                    val pr = b["progress"]
                    achs += Ach(id, bit, api, text(d["name"]).ifEmpty { api }, text(d["desc"]),
                        pr["value"]["operand1"].value ?: "", pr["max_val"].value ?: "")
                    times[id]?.getOrNull(bit)?.takeIf { it != 0 }?.let { unlockTimes[api] = it.toLong() and 0xffffffffL }
                }
            } else {
                val name = s["name"].value ?: continue
                stats += Stat(id, name, type == "2" || type == "3" || type == "FLOAT" || type == "AVGRATE")
            }
        }
        achs.sortWith(compareBy({ it.statId }, { it.bit }))
        val snap = Snapshot(cb.crcStats, values, achs, stats, unlockTimes)
        note(client, "app $appId: ${cb.result}, ${cb.stats.size} stats (${cb.stats.joinToString { "${it.statId}=${it.statValue}" }}), " +
            "${cb.achievementBlocks.size} achievement blocks (${cb.achievementBlocks.joinToString { b -> "${b.achievementId}: ${b.unlockTime.count { it != 0 }} unlocked" }}), " +
            "schema: ${achs.size} achievements, ${stats.size} stats (${stats.joinToString { "${it.id} ${it.name}" }})")
        achs.forEach { a ->
            note(client, "  ${a.api} (stat ${a.statId} bit ${a.bit}${if (a.progressStat.isNotEmpty()) ", at ${a.progressStat} >= ${a.progressMax}" else ""}): " +
                if (snap.unlocked(a)) "unlocked" else "locked")
        }
        return snap
    }

    private fun readStats(save: File): MutableMap<String, String> {
        val m = LinkedHashMap<String, String>()
        runCatching {
            File(save, "steam_stats.txt").forEachLine { l ->
                val t = l.indexOf('\t')
                if (t > 0) m[l.substring(0, t)] = l.substring(t + 1)
            }
        }
        return m
    }

    private fun statValue(st: Stat, raw: Int): String =
        if (st.isFloat) java.lang.Float.intBitsToFloat(raw).toString() else raw.toString()
    private fun localRaw(st: Stat, v: String): Int? =
        if (st.isFloat) v.toFloatOrNull()?.let { java.lang.Float.floatToIntBits(it) } else v.toLongOrNull()?.toInt()
    private fun greater(st: Stat, a: Int, b: Int) =
        if (st.isFloat) java.lang.Float.intBitsToFloat(a) > java.lang.Float.intBitsToFloat(b) else a > b

    /** The api names of the game's achievements, in PocketKiln's list order. */
    private fun order(ctx: Context, cfg: GameConfig, snap: Snapshot): List<String> =
        if (cfg.achievements.isNotEmpty() && cfg.achievements.all { it.api.isNotEmpty() }) cfg.achievements.map { it.api }
        else snap.achs.map { it.api }

    /**
     * Before the game starts: Steam's achievements and stats into the save folder [save]. Returns how many
     * achievements Steam has unlocked for this account. Nothing is written once [stillWanted] is false.
     */
    fun pull(ctx: Context, cfg: GameConfig, save: File, stillWanted: () -> Boolean = { true }): Int = SteamAccount.withSession(ctx.also { logFile(it) }) { client ->
        val snap = fetch(client, cfg.steamApp)
        // the game started without waiting any longer: its files are its own now
        if (!stillWanted()) return@withSession 0
        save.mkdirs()
        // the list, for PocketKiln's achievements screen and pop-ups
        if (snap.achs.isNotEmpty()) {
            val f = listFile(ctx, cfg.steamApp)
            f.parentFile?.mkdirs()
            f.writeText(snap.achs.joinToString("") { a ->
                listOf(a.api, a.name, a.desc).joinToString("\t") { it.replace('\t', ' ').replace('\n', ' ') } + "\n"
            })
        }
        // achievements Steam unlocks from a stat, for the game's runtime to unlock the same way
        File(save, "steam_progress.txt").writeText(snap.achs.filter { it.progressStat.isNotEmpty() && it.progressMax.isNotEmpty() }
            .joinToString("") { "${it.api}\t${it.progressStat}\t${it.progressMax}\n" })
        val local = readStats(save)
        var got = 0
        for (a in snap.achs) if (snap.unlocked(a)) { local["ach:${a.api}"] = "1"; got++ }
        for (st in snap.stats) {
            val steam = snap.values[st.id] ?: continue
            val mine = local[st.name]?.let { localRaw(st, it) }
            if (mine == null || greater(st, steam, mine)) local[st.name] = statValue(st, steam)
        }
        val tmp = File(save, "steam_stats.txt.tmp")
        tmp.writeText(local.entries.joinToString("") { "${it.key}\t${it.value}\n" })
        tmp.renameTo(File(save, "steam_stats.txt"))
        // unlocks PocketKiln's list doesn't have yet
        val names = order(ctx, cfg, snap)
        val have = Achievements.unlocked(save).keys
        val add = StringBuilder()
        names.forEachIndexed { i, api ->
            val a = snap.achs.firstOrNull { it.api == api } ?: return@forEachIndexed
            if (i !in have && snap.unlocked(a)) add.append("$i ${snap.times[api] ?: (System.currentTimeMillis() / 1000)}\n")
        }
        if (add.isNotEmpty()) File(save, "achievements.txt").appendText(add.toString())
        note(client, "before playing: $got unlocked on Steam, ${add.lines().count { it.isNotBlank() }} new in PocketKiln's list; " +
            "stats now ${snap.stats.joinToString { "${it.name}=${local[it.name] ?: "-"}" }}")
        got
    }

    /**
     * After playing: what the game unlocked or raised in [save] that Steam doesn't have yet is sent to Steam.
     * Returns how many achievements and stats Steam kept, or 0 when there was nothing new.
     */
    fun push(ctx: Context, cfg: GameConfig, save: File): Int = SteamAccount.withSession(ctx.also { logFile(it) }) { client ->
        val snap = fetch(client, cfg.steamApp)
        val local = readStats(save)
        val names = order(ctx, cfg, snap)
        val unlockedHere = HashSet<String>()
        local.keys.filter { it.startsWith("ach:") }.forEach { unlockedHere += it.substring(4) }
        Achievements.unlocked(save).keys.forEach { i -> names.getOrNull(i)?.let { unlockedHere += it } }
        val want = HashMap(snap.values)
        for (a in snap.achs) if (a.api in unlockedHere && !snap.unlocked(a)) want[a.statId] = (want[a.statId] ?: 0) or (1 shl a.bit)
        for (st in snap.stats) {
            val mine = local[st.name]?.let { localRaw(st, it) } ?: continue
            val steam = snap.values[st.id] ?: 0
            if (greater(st, mine, steam)) want[st.id] = mine
        }
        val changed = want.filter { (id, v) -> snap.values[id] != v }
        if (changed.isEmpty()) { note(client, "after playing: nothing new for Steam"); return@withSession 0 }
        note(client, "after playing: sending ${changed.entries.joinToString { "stat ${it.key}: ${snap.values[it.key] ?: 0} -> ${it.value}" }}")
        val msg = ClientMsgProtobuf<CMsgClientStoreUserStats2.Builder>(CMsgClientStoreUserStats2::class.java, EMsg.ClientStoreUserStats2)
        msg.sourceJobID = client.getNextJobID()
        val me = client.steamID!!.convertToUInt64()
        msg.body.setGameId(cfg.steamApp.toLong()).setSettorSteamId(me).setSetteeSteamId(me)
            .setCrcStats(snap.crc).setExplicitReset(false)
        changed.forEach { (id, v) -> msg.body.addStatsBuilder().setStatId(id).setStatValue(v) }
        client.send(msg)
        // what Steam kept
        Thread.sleep(2000)
        val after = fetch(client, cfg.steamApp)
        val kept = changed.count { (id, v) -> after.values[id] == v }
        note(client, "Steam kept $kept of ${changed.size}")
        kept
    }

    // ---------------------------------------------------------------- the log (in Share Log)

    private var logFile: File? = null
    /** The file what happens here is written to, kept to its last 300 lines. */
    fun logFile(ctx: Context) = File(ctx.filesDir, "logs/steam.txt").also { logFile = it }
    private fun note(@Suppress("UNUSED_PARAMETER") client: SteamClient?, msg: String) { logFile?.let { write(it, msg) } }
    /** A line for the Steam log. */
    fun note(ctx: Context, msg: String) = write(logFile(ctx), msg)
    @Synchronized private fun write(f: File, msg: String) {
        runCatching {
            f.parentFile?.mkdirs()
            val stamp = java.text.SimpleDateFormat("MM-dd HH:mm:ss", java.util.Locale.UK).format(java.util.Date())
            val lines = (if (f.exists()) f.readLines() else emptyList()) + "$stamp $msg"
            f.writeText(lines.takeLast(300).joinToString("\n", postfix = "\n"))
        }
    }

    // ---------------------------------------------------------------- when to send

    private fun stamp(save: File) = maxOf(File(save, "steam_stats.txt").lastModified(), File(save, "achievements.txt").lastModified())

    /** Whether the game's save folder changed since its achievements were last sent (or fetched). */
    fun pending(ctx: Context, cfg: GameConfig, save: File): Boolean {
        val s = stamp(save)
        return s > 0 && s != ctx.getSharedPreferences("steam_stats", Context.MODE_PRIVATE).getLong(cfg.id, 0)
    }
    /** Marks the save folder as in step with Steam. */
    fun markSynced(ctx: Context, cfg: GameConfig, save: File) {
        ctx.getSharedPreferences("steam_stats", Context.MODE_PRIVATE).edit().putLong(cfg.id, stamp(save)).apply()
    }
}
