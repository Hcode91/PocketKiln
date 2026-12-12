package com.hcode91.pocketkiln

import android.content.Context
import `in`.dragonbra.javasteam.steam.handlers.steamapps.PICSRequest
import `in`.dragonbra.javasteam.steam.handlers.steamapps.SteamApps
import `in`.dragonbra.javasteam.steam.handlers.steamcloud.HttpHeaders
import `in`.dragonbra.javasteam.steam.handlers.steamcloud.SteamCloud as CloudHandler
import `in`.dragonbra.javasteam.enums.EResult
import `in`.dragonbra.javasteam.steam.steamclient.SteamClient
import `in`.dragonbra.javasteam.types.KeyValue
import java.io.ByteArrayInputStream
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import java.util.Date
import java.util.concurrent.TimeUnit
import java.util.zip.ZipInputStream

/**
 * A Steam game's cloud saves, kept in step with the player's own Steam account (the one signed in for downloads).
 *
 * Steam Cloud names a save file by where the PC keeps it: "%WinMyDocuments%CAPCOM/GAME/save.dat" is Documents\CAPCOM\
 * GAME\save.dat. Those places are folders in the game's save folder on the phone, where the runtimes put them:
 * the 32-bit runtime gives every Windows special folder as C:\Game\UserData (save/UserData), the 64-bit runtime keeps
 * them under save/drive_c/Users/Player, and a game's own folder (%GameInstall%) is the save folder itself.
 *
 * Before playing, saves that changed on Steam come down (one changed on both sides goes to whichever is newer; the
 * other is kept next to it as "<name>.before-steam-cloud" or "<name>.steam-cloud-copy"). After playing, saves changed
 * on the phone go up. Which files belong to the cloud comes from Steam: the files it already has, and the game's
 * Steam Cloud rules (folder and file pattern), so a save made on the phone first goes up too.
 *
 * Files a game keeps through Steam's own file calls (no PC folder in their name) aren't handled: no runtime gives
 * them to a game yet. Every call here blocks: run them off the main thread.
 */
object SteamCloud {
    private const val TIMEOUT_S = 30L
    private const val MACHINE = "PocketKiln"

    /** Whether Steam Cloud applies: a Windows game from Steam. */
    fun applies(cfg: GameConfig) = cfg.steamApp != 0 && (cfg.isWin64 || cfg.platform == "win32-x86")

    // ---------------------------------------------------------------- where a cloud file lives on the phone

    private class Rule(val root: String, val path: String, val pattern: String, val recursive: Boolean)

    /** The phone folder for a Steam Cloud root ("WinMyDocuments", "GameInstall"...), or null for one not kept. */
    private fun rootDir(cfg: GameConfig, save: File, root: String): File? {
        val r = root.lowercase()
        if (r == "gameinstall") return save
        if (!cfg.isWin64) return when (r) {
            "winmydocuments", "winappdataroaming", "winappdatalocal", "winappdatalocallow", "winsavedgames" -> File(save, "UserData")
            else -> null
        }
        val user = File(save, "drive_c/Users/Player")
        return when (r) {
            "winmydocuments" -> File(user, "Documents")
            "winappdataroaming" -> File(user, "AppData/Roaming")
            "winappdatalocal" -> File(user, "AppData/Local")
            "winappdatalocallow" -> File(user, "AppData/LocalLow")
            "winsavedgames" -> File(user, "Saved Games")
            else -> null
        }
    }

    private val ROOTED = Regex("^%([A-Za-z]+)%(.*)$")

    /** The phone file for cloud file [name], or null when it isn't kept in a PC folder PocketKiln knows. */
    private fun localFile(cfg: GameConfig, save: File, name: String): File? {
        val m = ROOTED.matchEntire(name) ?: return null
        val dir = rootDir(cfg, save, m.groupValues[1]) ?: return null
        val rel = m.groupValues[2].replace('\\', '/').trimStart('/')
        if (rel.isEmpty() || rel.split('/').any { it == ".." }) return null
        return findCi(dir, rel) ?: File(dir, rel)
    }

    /** [rel] under [dir], matched without regard to case (the runtimes reuse folders whatever their case). */
    private fun findCi(dir: File, rel: String): File? {
        var cur = dir
        for (seg in rel.split('/').filter { it.isNotEmpty() }) {
            val exact = File(cur, seg)
            cur = if (exact.exists()) exact else cur.listFiles()?.firstOrNull { it.name.equals(seg, ignoreCase = true) } ?: return null
        }
        return cur
    }

    private fun globRegex(p: String) = Regex(p.split('*').joinToString(".*") { Regex.escape(it) }.replace("\\?", "."), RegexOption.IGNORE_CASE)

    /** The phone's files that the game's rules put in the cloud, by cloud name. */
    private fun ruleFiles(cfg: GameConfig, save: File, rules: List<Rule>): Map<String, File> {
        val out = LinkedHashMap<String, File>()
        for (r in rules) {
            if (r.path.contains('{')) continue   // a folder named after the Steam account: only files Steam already has
            val base = rootDir(cfg, save, r.root) ?: continue
            val rel = r.path.replace('\\', '/').trim('/')
            val dir = if (rel.isEmpty()) base else findCi(base, rel) ?: continue
            if (!dir.isDirectory) continue
            val re = globRegex(r.pattern.ifEmpty { "*" })
            val files = if (r.recursive) dir.walkTopDown().filter { it.isFile }.toList() else dir.listFiles()?.filter { it.isFile } ?: emptyList()
            for (f in files) {
                if (!re.matches(f.name) || f.name.endsWith(".before-steam-cloud") || f.name.endsWith(".steam-cloud-copy")) continue
                val sub = f.relativeTo(dir).invariantSeparatorsPath
                // the root's own name as Steam writes it ("%WinMyDocuments%"), and the rule's folder as written
                out["%${r.root}%" + (if (rel.isEmpty()) "" else "$rel/") + sub] = f
            }
        }
        return out
    }

    // ---------------------------------------------------------------- what was in step last time

    private fun stateFile(ctx: Context, cfg: GameConfig) = File(ctx.filesDir, "steam_cloud/${cfg.id}.tsv")
    private fun rulesFile(ctx: Context, cfg: GameConfig) = File(ctx.filesDir, "steam_cloud/${cfg.id}.rules")

    /** Cloud name -> SHA-1 of the file as it was when the phone and Steam last matched. */
    private fun readState(ctx: Context, cfg: GameConfig): MutableMap<String, String> {
        val m = LinkedHashMap<String, String>()
        runCatching { stateFile(ctx, cfg).forEachLine { l -> val t = l.lastIndexOf('\t'); if (t > 0) m[l.substring(0, t)] = l.substring(t + 1) } }
        return m
    }
    private fun writeState(ctx: Context, cfg: GameConfig, m: Map<String, String>) {
        val f = stateFile(ctx, cfg)
        f.parentFile?.mkdirs()
        val tmp = File(f.path + ".tmp")
        tmp.writeText(m.entries.joinToString("") { "${it.key}\t${it.value}\n" })
        tmp.renameTo(f)
    }
    private fun readRules(ctx: Context, cfg: GameConfig): List<Rule> = runCatching {
        rulesFile(ctx, cfg).readLines().mapNotNull { l -> l.split('\t').takeIf { it.size >= 4 }?.let { Rule(it[0], it[1], it[2], it[3] == "1") } }
    }.getOrDefault(emptyList())
    private fun writeRules(ctx: Context, cfg: GameConfig, rules: List<Rule>) {
        val f = rulesFile(ctx, cfg)
        f.parentFile?.mkdirs()
        f.writeText(rules.joinToString("") { "${it.root}\t${it.path}\t${it.pattern}\t${if (it.recursive) 1 else 0}\n" })
    }

    private fun sha1(b: ByteArray): ByteArray = MessageDigest.getInstance("SHA-1").digest(b)
    private fun hex(b: ByteArray) = b.joinToString("") { "%02x".format(it) }
    private fun sha1Hex(f: File): String? = runCatching { hex(sha1(f.readBytes())) }.getOrNull()

    /** Whether a cloud save on the phone changed since it was last in step with Steam. No network. */
    fun pending(ctx: Context, cfg: GameConfig, save: File): Boolean {
        if (!applies(cfg)) return false
        val state = readState(ctx, cfg)
        val files = LinkedHashMap<String, File>()
        state.keys.forEach { n -> localFile(cfg, save, n)?.let { files[n] = it } }
        files.putAll(ruleFiles(cfg, save, readRules(ctx, cfg)))
        return files.any { (n, f) -> f.isFile && sha1Hex(f) != state[n] }
    }

    // ---------------------------------------------------------------- Steam

    private fun handler(client: SteamClient): CloudHandler =
        client.getHandler(CloudHandler::class.java) ?: CloudHandler().also { client.addHandler(it) }

    /** The game's Steam Cloud rules (appinfo ufs/savefiles), Windows ones only. */
    private fun fetchRules(client: SteamClient, appId: Int): List<Rule> {
        val apps = client.getHandler(SteamApps::class.java) ?: return emptyList()
        val token = runCatching { apps.picsGetAccessTokens(appId, null).toFuture().get(TIMEOUT_S, TimeUnit.SECONDS).appTokens[appId] }.getOrNull() ?: 0L
        val res = apps.picsGetProductInfo(listOf(PICSRequest(appId, token)), emptyList()).toFuture().get(TIMEOUT_S, TimeUnit.SECONDS)
        var kv: KeyValue = res.results.firstNotNullOfOrNull { it.apps[appId] }?.keyValues ?: return emptyList()
        if (kv["ufs"].children.isEmpty()) kv = kv.children.firstOrNull { it["ufs"].children.isNotEmpty() } ?: kv
        val out = ArrayList<Rule>()
        for (s in kv["ufs"]["savefiles"].children) {
            val platforms = s["platforms"].children.mapNotNull { it.value?.lowercase() }
            if (platforms.isNotEmpty() && "windows" !in platforms && "all" !in platforms) continue
            val root = s["root"].value ?: continue
            out += Rule(root, s["path"].value ?: "", s["pattern"].value ?: "*", s["recursive"].value == "1")
        }
        return out
    }

    private class CloudFile(val name: String, val sha: String, val time: Date)

    private fun listCloud(client: SteamClient, appId: Int): List<CloudFile> {
        val list = handler(client).getAppFileListChange(appId).get(TIMEOUT_S, TimeUnit.SECONDS)
        val prefixes = list.pathPrefixes
        return list.files.filter { !it.persistState.name.contains("Deleted", ignoreCase = true) }.map { f ->
            val prefix = prefixes.getOrNull(f.pathPrefixIndex) ?: ""
            CloudFile(if (f.filename.startsWith("%")) f.filename else prefix + f.filename, hex(f.shaFile), f.timestamp)
        }
    }

    private fun http(method: String, url: String, headers: List<HttpHeaders>, body: ByteArray?): ByteArray {
        val c = URL(url).openConnection() as HttpURLConnection
        c.requestMethod = method
        c.connectTimeout = 20000
        c.readTimeout = 60000
        headers.forEach { c.setRequestProperty(it.name, it.value) }
        if (body != null) {
            c.doOutput = true
            c.setFixedLengthStreamingMode(body.size)
            c.outputStream.use { it.write(body) }
        }
        val code = c.responseCode
        val data = (if (code in 200..299) c.inputStream else c.errorStream)?.use { it.readBytes() } ?: ByteArray(0)
        c.disconnect()
        if (code !in 200..299) throw SteamAccount.Failed("Steam Cloud answered $code.")
        return data
    }

    /** Cloud file [name]'s contents, or null when Steam keeps it encrypted (not readable here). */
    private fun download(client: SteamClient, appId: Int, name: String): ByteArray? {
        val info = handler(client).clientFileDownload(appId, name).get(TIMEOUT_S, TimeUnit.SECONDS)
        if (info.encrypted) return null
        if (info.urlHost.isEmpty()) throw SteamAccount.Failed("Steam didn't say where $name is.")
        var data = http("GET", "${if (info.useHttps) "https" else "http"}://${info.urlHost}${info.urlPath}", info.requestHeaders, null)
        if (info.rawFileSize != info.fileSize) {   // sent compressed: a zip holding the file
            ZipInputStream(ByteArrayInputStream(data)).use { z -> if (z.nextEntry != null) data = z.readBytes() }
        }
        if (data.size != info.rawFileSize) throw SteamAccount.Failed("$name came down incomplete.")
        return data
    }

    private fun write(f: File, data: ByteArray, time: Date) {
        f.parentFile?.mkdirs()
        val tmp = File(f.path + ".tmp")
        tmp.writeBytes(data)
        if (!tmp.renameTo(f)) { f.delete(); tmp.renameTo(f) }
        f.setLastModified(time.time)
    }

    /**
     * Before playing: saves that changed on Steam come into the save folder [save]. Returns how many came down.
     * Nothing is written once [stillWanted] is false.
     */
    fun pull(ctx: Context, cfg: GameConfig, save: File, stillWanted: () -> Boolean = { true }): Int = SteamAccount.withSession(ctx) { client ->
        val rules = runCatching { fetchRules(client, cfg.steamApp) }
            .onFailure { SteamStats.note(ctx, "${cfg.title}: Steam Cloud rules: ${it.message ?: it.javaClass.simpleName}") }.getOrNull()
        val cloud = listCloud(client, cfg.steamApp)
        if (rules != null) writeRules(ctx, cfg, rules)
        SteamStats.note(ctx, "${cfg.title}: Steam Cloud has ${cloud.size} files (${cloud.joinToString { it.name }}); " +
            "rules: ${(rules ?: readRules(ctx, cfg)).joinToString { "${it.root} ${it.path} ${it.pattern}" }.ifEmpty { "none" }}")
        val state = readState(ctx, cfg)
        var got = 0
        for (cf in cloud) {
            if (!stillWanted()) break
            val local = localFile(cfg, save, cf.name)
            if (local == null) { SteamStats.note(ctx, "  ${cf.name}: not kept in a PC folder PocketKiln knows; left alone"); continue }
            val mine = if (local.isFile) sha1Hex(local) else null
            if (mine == cf.sha) { state[cf.name] = cf.sha; continue }
            val changedHere = mine != null && mine != state[cf.name]
            val cloudChanged = cf.sha != state[cf.name]
            if (!cloudChanged) continue   // only the phone's copy changed: it goes up after playing
            val data = download(client, cfg.steamApp, cf.name)
            if (data == null) { SteamStats.note(ctx, "  ${cf.name}: kept encrypted by Steam; left alone"); continue }
            if (hex(sha1(data)) != cf.sha) { SteamStats.note(ctx, "  ${cf.name}: came down different from what Steam lists; left alone"); continue }
            if (!stillWanted()) break
            if (changedHere && local.lastModified() > cf.time.time) {
                // changed on both sides, the phone's is newer: it stays (and goes up later); Steam's is kept next to it
                write(File(local.path + ".steam-cloud-copy"), data, cf.time)
                SteamStats.note(ctx, "  ${cf.name}: changed on both; kept the phone's (newer), Steam's saved as .steam-cloud-copy")
                continue
            }
            if (changedHere) local.copyTo(File(local.path + ".before-steam-cloud"), overwrite = true)
            write(local, data, cf.time)
            state[cf.name] = cf.sha
            got++
            SteamStats.note(ctx, "  ${cf.name}: came down${if (changedHere) " (the phone's older copy saved as .before-steam-cloud)" else ""}")
        }
        writeState(ctx, cfg, state)
        got
    }

    /** After playing: saves changed on the phone go to Steam. Returns how many went up. */
    fun push(ctx: Context, cfg: GameConfig, save: File): Int = SteamAccount.withSession(ctx) { client ->
        val state = readState(ctx, cfg)
        val cloud = listCloud(client, cfg.steamApp).associateBy { it.name }
        val files = LinkedHashMap<String, File>()
        (state.keys + cloud.keys).forEach { n -> localFile(cfg, save, n)?.takeIf { it.isFile }?.let { files[n] = it } }
        for ((n, f) in ruleFiles(cfg, save, readRules(ctx, cfg))) if (files.values.none { it.canonicalPath == f.canonicalPath }) files[n] = f
        val up = files.mapNotNull { (n, f) ->
            val data = runCatching { f.readBytes() }.getOrNull() ?: return@mapNotNull null
            val sha = hex(sha1(data))
            if (sha == state[n]) return@mapNotNull null
            if (sha == cloud[n]?.sha) { state[n] = sha; return@mapNotNull null }
            if (cloud[n] != null && cloud[n]!!.sha != state[n] && state.containsKey(n)) {
                // changed on Steam too since they last matched: don't overwrite it; it comes down before the next game
                SteamStats.note(ctx, "  $n: changed on Steam as well; not sent (it comes down next time, the phone's copy kept)")
                return@mapNotNull null
            }
            // never matched before (the game wasn't checked against Steam when it started): Steam's copy is kept on the phone first
            val theirs = cloud[n]
            val copy = File(f.path + ".steam-cloud-copy")
            if (theirs != null && !state.containsKey(n) && !copy.exists()) {
                runCatching { download(client, cfg.steamApp, n)?.let { write(copy, it, theirs.time) } }
                    .onFailure { SteamStats.note(ctx, "  $n: Steam's copy couldn't be kept first, so not sent: ${it.message}"); return@mapNotNull null }
            }
            Triple(n, f, data)
        }
        if (up.isEmpty()) { writeState(ctx, cfg, state); SteamStats.note(ctx, "${cfg.title}: Steam Cloud: nothing new to send"); return@withSession 0 }
        val h = handler(client)
        val batch = h.beginAppUploadBatch(cfg.steamApp, MACHINE, up.map { it.first }, emptyList(), 0L, 0L).get(TIMEOUT_S, TimeUnit.SECONDS)
        var sent = 0
        var allOk = true
        for ((n, f, data) in up) {
            val sha = sha1(data)
            val ok = runCatching {
                val info = h.beginFileUpload(cfg.steamApp, data.size, data.size, sha, Date(f.lastModified()), n,
                    -1, 0, false, false, null, batch.batchID).get(TIMEOUT_S, TimeUnit.SECONDS)
                if (info.encryptFile) throw SteamAccount.Failed("Steam wants it encrypted")
                for (b in info.blockRequests) {
                    val method = when (b.httpMethod) { 1 -> "GET"; 3 -> "POST"; 4 -> "PUT"; else -> "PUT" }
                    val body = if (b.explicitBodyData.isNotEmpty()) b.explicitBodyData
                        else data.copyOfRange(b.blockOffset.toInt(), (b.blockOffset + b.blockLength).toInt().coerceAtMost(data.size))
                    http(method, "${if (b.useHttps) "https" else "http"}://${b.urlHost}${b.urlPath}", b.requestHeaders, body)
                }
                true
            }.onFailure { SteamStats.note(ctx, "  $n: not sent: ${it.message ?: it.javaClass.simpleName}") }.getOrDefault(false)
            val kept = runCatching { h.commitFileUpload(ok, cfg.steamApp, sha, n).get(TIMEOUT_S, TimeUnit.SECONDS) }.getOrDefault(false)
            if (ok && kept) { state[n] = hex(sha); sent++; SteamStats.note(ctx, "  $n: sent to Steam Cloud") } else allOk = false
        }
        runCatching { h.completeAppUploadBatch(cfg.steamApp, batch.batchID, if (allOk) EResult.OK else EResult.Fail).get(TIMEOUT_S, TimeUnit.SECONDS) }
        writeState(ctx, cfg, state)
        SteamStats.note(ctx, "${cfg.title}: Steam Cloud: sent $sent of ${up.size}")
        sent
    }
}
