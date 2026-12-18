package com.hcode91.pocketkiln

import android.app.Activity
import android.content.ClipData
import android.content.Context
import android.content.Intent
import android.os.Build
import android.widget.Toast
import androidx.core.content.FileProvider
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.ExecutorService

/**
 * Builds a single text report from the last game run (game.log, crash.txt) plus this app's own
 * logcat, and opens the share sheet for it. No extra apps or permissions needed.
 */
object LogReport {
    private const val MAX_LOG_LINES = 4000
    private const val HEAD_LINES = 300
    private const val MAX_LOGCAT_LINES = 3000

    private fun logRoot(ctx: Context) = File(ctx.filesDir, "logs")

    /** Clears the previous run's files and returns the folder the native side writes to. */
    fun prepareRun(ctx: Context, gameId: String): File {
        val dir = logRoot(ctx).apply { mkdirs() }
        File(dir, "crash.txt").delete()
        File(dir, "game.log").delete()
        File(dir, "game_id.txt").writeText(gameId)
        return dir
    }

    fun share(activity: Activity, io: ExecutorService) {
        io.execute {
            val file = runCatching { build(activity) }.getOrElse { e ->
                activity.runOnUiThread { Toast.makeText(activity, "Couldn't build the log: ${e.message}", Toast.LENGTH_LONG).show() }
                return@execute
            }
            val uri = FileProvider.getUriForFile(activity, "${activity.packageName}.logs", file)
            val send = Intent(Intent.ACTION_SEND).apply {
                type = "text/plain"
                putExtra(Intent.EXTRA_STREAM, uri)
                putExtra(Intent.EXTRA_SUBJECT, file.name)
                clipData = ClipData.newRawUri(file.name, uri)
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            activity.runOnUiThread { activity.startActivity(Intent.createChooser(send, "Share PocketKiln log")) }
        }
    }

    private fun build(ctx: Context): File {
        val dir = logRoot(ctx)
        val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.UK).format(Date())
        val outDir = File(ctx.cacheDir, "share").apply { mkdirs(); listFiles()?.forEach { it.delete() } }
        val out = File(outDir, "PocketKiln-log-$stamp.txt")
        val pkg = ctx.packageManager.getPackageInfo(ctx.packageName, 0)
        out.bufferedWriter().use { w ->
            w.appendLine("PocketKiln ${pkg.versionName} (${pkg.longVersionCode}), commit ${BuildConfig.COMMIT}")
            w.appendLine("Device: ${Build.MANUFACTURER} ${Build.MODEL}, Android ${Build.VERSION.RELEASE} (SDK ${Build.VERSION.SDK_INT})")
            w.appendLine(Gpu.describe() + ", memory pages ${android.system.Os.sysconf(android.system.OsConstants._SC_PAGESIZE) / 1024} KB")
            if (Build.VERSION.SDK_INT >= 31) w.appendLine("SoC: ${Build.SOC_MANUFACTURER} ${Build.SOC_MODEL}")
            w.appendLine("Game: ${File(dir, "game_id.txt").takeIf { it.exists() }?.readText() ?: "(none run yet)"}")
            w.appendLine("Report made: $stamp")
            w.appendLine()

            w.appendLine("################ CRASH ################")
            val crash = File(dir, "crash.txt")
            w.appendLine(if (crash.exists()) crash.readText() else "(no native crash recorded in the last run)")
            w.appendLine()

            w.appendLine("################ GAME LOG (last run) ################")
            val log = File(dir, "game.log")
            if (log.exists()) {
                // the start says what the game is missing (imports not there yet, modules loaded), the end how it ended
                val lines = log.readLines()
                if (lines.size > MAX_LOG_LINES + HEAD_LINES) {
                    lines.take(HEAD_LINES).forEach { w.appendLine(it) }
                    w.appendLine("... (${lines.size - HEAD_LINES - MAX_LOG_LINES} lines left out) ...")
                    lines.takeLast(MAX_LOG_LINES).forEach { w.appendLine(it) }
                } else lines.forEach { w.appendLine(it) }
            }
            else w.appendLine("(no game log - the game hasn't been started since installing)")
            w.appendLine()

            // a game's server (ServerService), when one has been run: the end of its log
            File(ctx.filesDir, "logs-server/game.log").takeIf { it.exists() }?.let { sl ->
                w.appendLine("################ SERVER LOG (last run) ################")
                val lines = sl.readLines()
                if (lines.size > 400) w.appendLine("... (${lines.size - 400} lines left out) ...")
                lines.takeLast(400).forEach { w.appendLine(it) }
                File(ctx.filesDir, "logs-server/crash.txt").takeIf { it.exists() }?.let { w.appendLine(it.readText()) }
                w.appendLine()
            }

            w.appendLine("################ STEAM ACHIEVEMENTS AND STATS ################")
            val steam = File(dir, "steam.txt")
            w.appendLine(if (steam.exists()) steam.readText().trimEnd() else "(nothing yet)")
            w.appendLine()

            w.appendLine("################ LOGCAT (this app only) ################")
            runCatching {
                val p = ProcessBuilder("logcat", "-d", "-v", "threadtime", "-t", MAX_LOGCAT_LINES.toString())
                    .redirectErrorStream(true).start()
                p.inputStream.bufferedReader().forEachLine { w.appendLine(it) }
                p.waitFor()
            }.onFailure { w.appendLine("(couldn't read logcat: ${it.message})") }
        }
        return out
    }

    private fun tail(lines: List<String>, n: Int): List<String> =
        if (lines.size <= n) lines else listOf("... (${lines.size - n} earlier lines cut) ...") + lines.takeLast(n)
}
