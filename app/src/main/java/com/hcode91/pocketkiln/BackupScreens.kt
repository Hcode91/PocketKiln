package com.hcode91.pocketkiln

import android.app.Activity
import android.app.AlertDialog
import android.app.Dialog
import android.content.Intent
import android.net.Uri
import android.os.Environment
import android.provider.Settings
import android.view.View
import android.widget.CheckBox
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import java.util.concurrent.Executor

/** The menu's "Back up or import everything": the sheet, how it's going, and what's left to do afterwards. */
class BackupScreens(private val a: Activity, private val io: Executor, private val sheet: (View) -> Dialog) {
    private var parts = false
    private var working: Dialog? = null
    private var bar: ProgressBar? = null
    private var line: TextView? = null
    private var shown: Dialog? = null

    private fun dp(v: Float) = Ui.dpi(a, v)
    private fun alert(title: String, message: String) =
        AlertDialog.Builder(a).setTitle(title).setMessage(message).setPositiveButton("OK", null).show()

    fun show(p: LinearLayout) {
        val d = sheet(p)
        p.addView(Ui.text(a, "Back up or import everything", 19f, Ui.TEXT, bold = true))
        p.addView(Ui.text(a, "One .zip with your built games, saves, mods, controls, covers and settings, so another phone doesn't have to build them again.",
            13f, Ui.TEXT_DIM).apply { setPadding(0, dp(6f), 0, dp(10f)) })
        val size = Ui.text(a, "Working out the size…", 13f, Ui.TEXT)
        p.addView(size)
        val measure = {
            val with = parts
            io.execute {
                val t = runCatching { "About ${FullBackup.sizeText(AppBackup.size(a, with))} before compressing" }.getOrElse { it.message ?: "" }
                a.runOnUiThread { if (with == parts) size.text = t }
            }
        }
        parts = false
        if (AppBackup.hasParts(a)) p.addView(CheckBox(a).apply {
            text = "Include compiled parts (much bigger, but later updates to a game build faster)"
            setTextColor(Ui.TEXT)
            textSize = 13f
            setOnCheckedChangeListener { _, on -> parts = on; measure() }
        })
        measure()
        fun button(label: String, icon: Int, primary: Boolean, go: () -> Unit) =
            p.addView(Ui.button(a, label, icon, primary) { d.dismiss(); go() }, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(10f) })
        button("Back Up Everything", R.drawable.ic_share, true) {
            whenFree {
                a.startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("application/zip").putExtra(Intent.EXTRA_TITLE, AppBackup.fileName()), REQ_EXPORT)
            }
        }
        button("Import a Backup", R.drawable.ic_download, false) {
            whenFree {
                a.startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), REQ_IMPORT)
            }
        }
        if (AppBackup.canUndo(a)) {
            button("Undo Last Import", R.drawable.ic_back, false) { whenFree { askUndo() } }
            button("Delete the Copy Kept for Undo", R.drawable.ic_close, false) {
                AlertDialog.Builder(a).setTitle("Delete the copy kept for undo?")
                    .setMessage("What PocketKiln had before the last import is deleted for good, which frees its space. What's here now stays.")
                    .setPositiveButton("Delete") { _, _ -> AppBackup.forgetBefore(a) }.setNegativeButton("Cancel", null).show()
            }
        }
        p.addView(Ui.text(a, "Not in it: PC and console game folders on your storage (copy those to the same place on the new phone), your Steam " +
            "sign-in, and converted OUYA / Android games (convert them again there). It holds copies of your games, so keep it to yourself.",
            12f, Ui.TEXT_DIM).apply { setPadding(0, dp(12f), 0, 0) })
        d.show()
    }

    /** Runs [go] once nothing is building and no game is open. */
    private fun whenFree(go: () -> Unit) {
        if (BuildManager.busy) {
            alert("PocketKiln is busy", "${BuildManager.current?.title} is still going. Wait for it to finish, or pause it, first.")
            return
        }
        val open = AppBackup.openGames(a)
        if (open.isEmpty()) { go(); return }
        AlertDialog.Builder(a).setTitle("A game is still open")
            .setMessage("It has to be closed first, so its files don't change part way. Anything not saved in it will be lost.")
            .setPositiveButton("Close it") { _, _ ->
                open.forEach { android.os.Process.killProcess(it) }
                a.window.decorView.postDelayed({
                    if (AppBackup.openGames(a).isEmpty()) go() else alert("A game is still open", "Close it, then try again.")
                }, 1000)
            }.setNegativeButton("Cancel", null).show()
    }

    /** A file picked for [show]'s buttons; false if [request] isn't one of them. */
    fun picked(request: Int, uri: Uri): Boolean {
        if (!AppBackup.OFFERED) return false   // never asked for: a file picked for something else mustn't be written over
        when (request) {
            REQ_EXPORT -> { val with = parts; run(BuildManager.Job.BACKUP, "Backing up everything") { AppBackup.export(app, uri, with, it) } }
            REQ_IMPORT -> AlertDialog.Builder(a).setTitle("Import this backup?")
                .setMessage("It replaces the games, saves and settings PocketKiln has on this phone now. What's here is kept, so you can undo it. " +
                    "Nothing changes until the whole backup has been unpacked and checked.")
                .setPositiveButton("Import") { _, _ ->
                    whenFree { run(BuildManager.Job.IMPORT, "Importing a backup") { AppBackup.import(app, uri, it) } }
                }.setNegativeButton("Cancel", null).show()
            else -> return false
        }
        return true
    }

    private val app = a.applicationContext

    private fun run(job: BuildManager.Job, title: String, task: ((String, Int) -> Unit) -> String) {
        if (BuildManager.start(app, ID, title, task, job)) showWorking()
        else alert("PocketKiln is busy", "Something else is running. Try again when it has finished.")
    }

    private fun showWorking() {
        val st = BuildManager.current ?: return
        if (working != null) return
        val box = LinearLayout(a).apply { orientation = LinearLayout.VERTICAL; setPadding(dp(24f), dp(12f), dp(24f), 0) }
        line = TextView(a).also { box.addView(it) }
        bar = ProgressBar(a, null, android.R.attr.progressBarStyleHorizontal).also { it.max = 100; box.addView(it, LinearLayout.LayoutParams(-1, -2)) }
        box.addView(TextView(a).apply { text = "You can leave the app: the notification shows how it's going."; textSize = 12f })
        working = AlertDialog.Builder(a).setTitle(st.title).setView(box).setCancelable(false)
            .setNegativeButton("Cancel") { _, _ -> working = null; BuildManager.pause() }
            .setPositiveButton("Hide") { _, _ -> working = null }.show()
        update(st)
    }

    private fun update(st: BuildManager.Status) {
        line?.text = "${st.text} (${st.pct}%)"
        bar?.progress = st.pct
    }

    private val watcher: (BuildManager.Status) -> Unit = { if (it.job != BuildManager.Job.BUILD) { update(it); finished() } }

    /** Tells the player about a backup or import that has ended, here or while the app was closed. */
    private fun finished() {
        val st = BuildManager.current?.takeIf { it.job != BuildManager.Job.BUILD } ?: return
        if (BuildManager.busy) return
        working?.dismiss()
        working = null
        if (st === told) return
        told = st
        when {
            st.state == BuildManager.State.FAILED -> alert(if (st.job == BuildManager.Job.BACKUP) "Backup failed" else "Import failed",
                "${st.message}\n\n" + if (st.job == BuildManager.Job.BACKUP) "Nothing on this phone changed." else "Nothing was changed.")
            st.state != BuildManager.State.DONE -> {}
            st.job == BuildManager.Job.BACKUP -> alert("Backup saved", "${st.message}\n\nCopy it to the other phone, install PocketKiln there, and " +
                "choose Import a Backup.${folderList(AppBackup.gameFolders(a).map { it.second.path }, "\n\nThese game folders aren't in it. Copy them to the same place on the other phone:")}")
            else -> askRestart()
        }
    }

    private fun folderList(paths: List<String>, intro: String): String {
        if (paths.isEmpty()) return ""
        return "$intro\n" + paths.distinct().joinToString("\n") { "• " + it.replace("/storage/emulated/0/", "Internal storage/") }
    }

    /** An import is unpacked and waiting: it goes in when PocketKiln restarts, so nothing else can be done first. */
    private fun askRestart() {
        if (shown?.isShowing == true || !AppBackup.waiting(a)) return
        shown = AlertDialog.Builder(a).setTitle("Ready to import").setCancelable(false)
            .setMessage("The backup is unpacked and checked. PocketKiln has to restart to put it in place. Any game still open is closed.")
            .setPositiveButton("Restart now") { _, _ -> AppBackup.restart(app) }
            .setNegativeButton("Don't import") { _, _ -> AppBackup.cancelWaiting(a) }.show()
    }

    private fun askUndo() {
        AlertDialog.Builder(a).setTitle("Undo the last import?")
            .setMessage("The games, saves and settings from before it come back, and what's here now is kept in their place. PocketKiln restarts.")
            .setPositiveButton("Undo") { _, _ ->
                runCatching { AppBackup.undo(a) }.fold({ AppBackup.restart(app) }, { alert("Couldn't undo", it.message ?: "") })
            }.setNegativeButton("Cancel", null).show()
    }

    fun resumed() {
        BuildManager.listen(watcher)
        finished()
        if (!BuildManager.busy && AppBackup.waiting(a)) askRestart()
        val r = AppBackup.takeResult(a) ?: return
        if (!r.optBoolean("ok")) { alert("Import failed", "${r.optString("why")}\n\nEverything was put back as it was."); return }
        if (r.optBoolean("undo")) { alert("Import undone", "PocketKiln is back as it was before the import."); return }
        val access = Environment.isExternalStorageManager()
        val folders = AppBackup.gameFolders(a).filter { !access || !it.second.isDirectory }.map { it.second.path }
        val msg = "Your games, saves and settings are in place" + (r.optString("from").takeIf { it.isNotEmpty() }?.let { " (from a $it)" } ?: "") + "." +
            (if (access) "" else "\n\nAllow file access, so PocketKiln can read your game folders.") +
            folderList(folders, if (access) "\n\nThese game folders aren't on this phone yet. Copy them here:" else "\n\nThese game folders have to be on this phone:") +
            (if (r.optBoolean("drivers")) "\n\nGraphics drivers you added were left out: they were for the other phone's chip. The first run of a game may stutter while it gets its graphics ready." else "") +
            "\n\nIf you use Steam, sign in again from the menu. A game showing that it needs rebuilding was built by another version of PocketKiln."
        AlertDialog.Builder(a).setTitle("Import finished").setMessage(msg).setPositiveButton("OK", null).apply {
            if (!access) setNeutralButton("Allow file access") { _, _ ->
                a.startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:${a.packageName}")))
            }
        }.show()
    }

    fun paused() = BuildManager.unlisten(watcher)

    private companion object {
        const val ID = "full-backup"
        const val REQ_EXPORT = 62
        const val REQ_IMPORT = 63
        /** The last backup or import the player was told about. */
        var told: BuildManager.Status? = null
    }
}
