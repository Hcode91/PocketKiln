package com.hcode91.pocketkiln

import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.provider.DocumentsContract
import android.util.Log
import org.json.JSONObject
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlin.concurrent.thread
import kotlin.system.exitProcess

/** Makes and brings in [FullBackup]s of this phone's PocketKiln. The long parts run in [BuildService]. */
object AppBackup {
    /** Whether the menu has it: not yet, it hasn't been tried enough on phones to be in a release. */
    const val OFFERED = false

    private const val TAG = "PocketKiln"
    @Volatile private var stopped = false

    private fun dirs(ctx: Context) = FullBackup.Dirs(ctx.filesDir, File(ctx.dataDir, "shared_prefs"))

    // Kept outside the files folder, so they're never part of a backup themselves.
    private fun staged(ctx: Context) = File(ctx.noBackupFilesDir, "restore")
    private fun before(ctx: Context) = File(ctx.noBackupFilesDir, "before-import")
    private fun resultFile(ctx: Context) = File(ctx.noBackupFilesDir, "import-result.json")

    /** Out of the way at once; the files themselves (maybe gigabytes) go in the background. */
    private fun discard(ctx: Context, f: File) {
        if (f.exists()) f.renameTo(File(ctx.noBackupFilesDir, "trash-${System.nanoTime()}"))
    }

    private fun emptyTrash(ctx: Context) {
        val trash = ctx.noBackupFilesDir.listFiles { f -> f.name.startsWith("trash-") }.orEmpty()
        if (trash.isNotEmpty()) thread(name = "backup-tidy") { trash.forEach { it.deleteRecursively() } }
    }

    fun fileName() = "PocketKiln backup ${SimpleDateFormat("yyyy-MM-dd HHmm", Locale.UK).format(Date())}.zip"

    fun size(ctx: Context, parts: Boolean) = FullBackup.size(dirs(ctx), parts)
    fun hasParts(ctx: Context) = File(ctx.filesDir, "build").list()?.isNotEmpty() == true

    /** Which chip this is: a graphics driver added for one doesn't suit another. */
    private fun chip() = if (Build.VERSION.SDK_INT >= 31) "${Build.SOC_MANUFACTURER} ${Build.SOC_MODEL}" else "${Build.HARDWARE} ${Build.BOARD}"

    /** Stops the backup or import that's running, at its next step. */
    fun stop() { stopped = true }

    private fun stepper(text: String, from: Int, to: Int, progress: (String, Int) -> Unit): (Double) -> Unit = {
        if (stopped) throw FullBackup.Failed("Cancelled")
        progress(text, from + ((to - from) * it).toInt())
    }

    /** Saves a backup to [target], then reads it back to check it. Returns what to tell the player. */
    fun export(ctx: Context, target: Uri, parts: Boolean, progress: (String, Int) -> Unit): String {
        stopped = false
        val d = dirs(ctx)
        try {
            // settings are written in the background: wait until they're on disk
            d.prefs.list()?.filter { FullBackup.prefsIncluded(it) }?.forEach {
                ctx.getSharedPreferences(it.removeSuffix(".xml"), Context.MODE_PRIVATE).edit().commit()
            }
            val pkg = ctx.packageManager.getPackageInfo(ctx.packageName, 0)
            val about = JSONObject().put("app", ctx.packageName).put("version", pkg.versionName).put("code", pkg.longVersionCode)
                .put("made", SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.UK).format(Date()))
                .put("phone", "${Build.MANUFACTURER} ${Build.MODEL}").put("chip", chip())
            val n = (ctx.contentResolver.openOutputStream(target, "wt") ?: throw FullBackup.Failed("Couldn't save there.")).use {
                FullBackup.write(d, it, about, parts, stepper("Saving your games", 0, 70, progress))
            }
            (ctx.contentResolver.openInputStream(target) ?: throw FullBackup.Failed("Couldn't check the saved backup.")).use {
                FullBackup.read(it, null, progress = stepper("Checking the backup", 70, 100, progress))
            }
            return "$n files saved and checked."
        } catch (e: Throwable) {
            // a part of a backup is no use to anyone: this is the file just made for it
            runCatching { DocumentsContract.deleteDocument(ctx.contentResolver, target) }
            throw e
        }
    }

    /** Unpacks and checks a backup, ready for the next start. Changes nothing else. */
    fun import(ctx: Context, from: Uri, progress: (String, Int) -> Unit): String {
        stopped = false
        val into = staged(ctx)
        discard(ctx, into)
        emptyTrash(ctx)
        try {
            val info = (ctx.contentResolver.openInputStream(from) ?: throw FullBackup.Failed("Couldn't open that file.")).use {
                FullBackup.read(it, into, { ctx.filesDir.usableSpace }, stepper("Unpacking and checking", 0, 100, progress))
            }
            File(into, FullBackup.INFO).writeText(info.toString())
            FullBackup.markReady(into)
            return "Open PocketKiln to finish."
        } catch (e: Throwable) {
            discard(ctx, into)
            emptyTrash(ctx)
            throw e
        }
    }

    /** An import (or undo) is waiting for PocketKiln to restart. */
    fun waiting(ctx: Context) = FullBackup.isReady(staged(ctx))

    fun cancelWaiting(ctx: Context) {
        if (File(staged(ctx), "undo").exists() && !before(ctx).exists()) {
            File(staged(ctx), "ready").delete(); File(staged(ctx), "undo").delete()
            staged(ctx).renameTo(before(ctx))
        } else discard(ctx, staged(ctx))
        emptyTrash(ctx)
    }

    fun canUndo(ctx: Context) = before(ctx).isDirectory

    /** Lines up what was here before the last import, to go back at the next start (what's here now is kept in turn). */
    fun undo(ctx: Context) {
        discard(ctx, staged(ctx))
        if (!before(ctx).renameTo(staged(ctx))) throw FullBackup.Failed("Couldn't bring the old copy back.")
        FullBackup.markReady(staged(ctx), undo = true)
    }

    fun forgetBefore(ctx: Context) { discard(ctx, before(ctx)); emptyTrash(ctx) }

    /** Games and servers still open (each in a process of its own), which could be writing their files. */
    fun openGames(ctx: Context): List<Int> = ctx.getSystemService(ActivityManager::class.java).runningAppProcesses
        ?.filter { it.processName.startsWith("${ctx.packageName}:") }?.map { it.pid } ?: emptyList()

    /** Closes PocketKiln and opens it again, so it starts from the files now in place. */
    fun restart(ctx: Context) {
        openGames(ctx).forEach { android.os.Process.killProcess(it) }
        val launch = ctx.packageManager.getLaunchIntentForPackage(ctx.packageName)?.component
        if (launch != null) ctx.startActivity(Intent.makeRestartActivityTask(launch))
        exitProcess(0)
    }

    /** Runs first thing when the app starts, before anything has opened its files. */
    fun applyPending(ctx: Context) {
        try {
            val s = staged(ctx)
            if (FullBackup.isReady(s)) {
                // a game that's still closing: give it a moment, else leave this for the next start
                var tries = 0
                while (openGames(ctx).isNotEmpty() && tries++ < 20) Thread.sleep(100)
                if (openGames(ctx).isNotEmpty()) return
                val undo = File(s, "undo").exists()
                val info = File(s, FullBackup.INFO).takeIf { it.isFile }?.let { runCatching { JSONObject(it.readText()) }.getOrNull() }
                val result = JSONObject().put("undo", undo)
                try {
                    // graphics drivers added for another phone's chip would stop games starting: left out
                    val otherChip = info != null && info.optString("chip") != chip()
                    if (otherChip) {
                        File(s, "files/vulkan_drivers").deleteRecursively()
                        File(s, "files/vulkan_driver").deleteRecursively()
                    }
                    FullBackup.apply(s, before(ctx), dirs(ctx)) { discard(ctx, it) }
                    if (otherChip) ctx.getSharedPreferences(MainActivity.PREFS, Context.MODE_PRIVATE).let { p ->
                        val e = p.edit()
                        p.all.keys.filter { it.startsWith("vkdrv_") || it == "asked_notifications" }.forEach { e.remove(it) }
                        e.commit()
                    }
                    result.put("ok", true).put("from", info?.optString("phone") ?: "").put("drivers", otherChip)
                } catch (e: Exception) {
                    Log.e(TAG, "Couldn't put the backup in place", e)
                    result.put("ok", false).put("why", e.message ?: e.toString())
                }
                resultFile(ctx).writeText(result.toString())
            } else if (s.exists()) discard(ctx, s)   // an import that never finished unpacking
            emptyTrash(ctx)
        } catch (e: Exception) {
            Log.e(TAG, "Couldn't look for an import", e)
        }
    }

    /** How the import that was just put in place went, once. */
    fun takeResult(ctx: Context): JSONObject? {
        val f = resultFile(ctx).takeIf { it.isFile } ?: return null
        val r = runCatching { JSONObject(f.readText()) }.getOrNull()
        f.delete()
        return r
    }

    /** The folders, outside PocketKiln, that added games play from: they aren't in a backup and have to be copied too. */
    fun gameFolders(ctx: Context): List<Pair<String, File>> {
        val titles = GameCatalog.load(ctx).associate { it.id to it.title }
        val p = ctx.getSharedPreferences(MainActivity.PREFS, Context.MODE_PRIVATE)
        return p.all.entries.filter { it.key.startsWith("path_") }.mapNotNull { (k, v) ->
            val id = k.removePrefix("path_")
            val path = (v as? String)?.takeIf { it.startsWith("/storage/") && p.contains("tree_$id") } ?: return@mapNotNull null
            titles[id]?.let { it to File(path) }
        }.sortedBy { it.first }
    }
}
