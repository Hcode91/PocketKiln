package com.hcode91.pocketkiln

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import java.util.concurrent.CopyOnWriteArraySet

/**
 * The build that's running (one at a time), whoever is watching it. The build runs in [BuildService], so it carries
 * on when the build screen is closed or the app is in the background; the screen and the library listen here.
 */
object BuildManager {
    enum class State { RUNNING, PAUSING, DONE, FAILED, PAUSED, CANCELLED }

    /** What's running: a game's build, or a full backup being made or brought in (AppBackup), which take turns with builds. */
    enum class Job { BUILD, BACKUP, IMPORT }

    class Status(val id: String, val title: String, val job: Job = Job.BUILD) {
        @Volatile var state = State.RUNNING
        @Volatile var text = "Getting ready"
        @Volatile var pct = 0
        /** The summary when done, or what went wrong. */
        @Volatile var message = ""
    }

    @Volatile var current: Status? = null
        private set
    internal var task: (((String, Int) -> Unit) -> String)? = null
    private val listeners = CopyOnWriteArraySet<(Status) -> Unit>()
    private val main = Handler(Looper.getMainLooper())

    val busy get() = current?.let { it.state == State.RUNNING || it.state == State.PAUSING } == true
    fun isBuilding(id: String) = busy && current?.id == id

    /** Starts building in the background. [task] does the build, reporting progress; false if a build is already running. */
    fun start(ctx: Context, id: String, title: String, task: ((String, Int) -> Unit) -> String, job: Job = Job.BUILD): Boolean {
        if (busy) return false
        current = Status(id, title, job)
        this.task = task
        ctx.startForegroundService(Intent(ctx, BuildService::class.java))
        return true
    }

    /** Stops the build, keeping what's compiled so far for the next build. */
    fun pause() {
        val s = current ?: return
        if (s.state != State.RUNNING) return
        s.state = State.PAUSING
        s.text = if (s.job == Job.BUILD) "Pausing…" else "Stopping…"
        changed(s)
        if (s.job == Job.BUILD) GameBuilder.cancel(pause = true) else AppBackup.stop()
    }

    fun listen(l: (Status) -> Unit) { listeners.add(l) }
    fun unlisten(l: (Status) -> Unit) { listeners.remove(l) }

    internal fun changed(s: Status) = main.post { listeners.forEach { it(s) } }
}

/** Runs the build as a foreground service, with its progress (and Pause) in a notification. */
class BuildService : Service() {
    private var wake: PowerManager.WakeLock? = null
    private var lastPct = -1
    private var lastText = ""
    private var started = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_PAUSE) {
            BuildManager.pause()
            return START_NOT_STICKY
        }
        val status = BuildManager.current
        val task = BuildManager.task
        if (started || status == null || task == null) {
            if (!started) stopSelf()
            return START_NOT_STICKY
        }
        started = true
        channels()
        startForeground(NOTE_PROGRESS, progressNote(status), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
        // compiles keep going with the screen off
        wake = getSystemService(PowerManager::class.java)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "PocketKiln:build").apply { acquire(6 * 60 * 60 * 1000L) }
        Thread({ run(status, task) }, "build").start()
        return START_NOT_STICKY
    }

    private fun run(status: BuildManager.Status, task: ((String, Int) -> Unit) -> String) {
        val result = runCatching {
            task { text, pct ->
                if (status.state == BuildManager.State.RUNNING) {
                    status.text = text
                    status.pct = pct
                    BuildManager.changed(status)
                    notifyProgress(status)
                }
            }
        }
        result.onSuccess {
            status.state = BuildManager.State.DONE
            status.pct = 100
            status.message = it
        }.onFailure { e ->
            status.state = when (e.message) {
                "Paused" -> BuildManager.State.PAUSED
                "Cancelled" -> BuildManager.State.CANCELLED
                else -> BuildManager.State.FAILED
            }
            status.message = e.message ?: e.toString()
            if (status.state == BuildManager.State.FAILED)
                android.util.Log.e("PocketKiln", "build failed (${status.id}): ${status.message}")
        }
        BuildManager.task = null
        BuildManager.changed(status)
        finish(status)
    }

    private fun finish(status: BuildManager.Status) {
        runCatching { wake?.release() }
        stopForeground(STOP_FOREGROUND_REMOVE)
        val nm = getSystemService(NotificationManager::class.java)
        val (title, text) = if (status.job != BuildManager.Job.BUILD) when (status.state) {
            BuildManager.State.DONE -> (if (status.job == BuildManager.Job.BACKUP) "Backup saved" else "Backup ready to put in place") to status.message
            BuildManager.State.FAILED -> (if (status.job == BuildManager.Job.BACKUP) "Backup failed" else "Import failed") to status.message.take(200)
            else -> null to null
        } else when (status.state) {
            BuildManager.State.DONE -> "${status.title} is ready to play" to status.message
            BuildManager.State.PAUSED -> "${status.title}: build paused" to "Finished parts are kept. Resume it from the game's page."
            BuildManager.State.FAILED -> "${status.title}: build failed" to status.message.take(200)
            else -> null to null
        }
        if (title != null) nm.notify(NOTE_RESULT, Notification.Builder(this, CHANNEL_DONE)
            .setSmallIcon(R.drawable.ic_build)
            .setContentTitle(title)
            .setContentText(text)
            .setStyle(Notification.BigTextStyle().bigText(text))
            .setContentIntent(openApp())
            .setAutoCancel(true)
            .build())
        stopSelf()
    }

    private fun notifyProgress(s: BuildManager.Status) {
        if (s.pct == lastPct && s.text == lastText) return
        // the "(n of N)" count changes often: a new notification for every file would be wasted work
        if (s.pct == lastPct && s.text.substringBefore('(') == lastText.substringBefore('(')) return
        lastPct = s.pct
        lastText = s.text
        getSystemService(NotificationManager::class.java).notify(NOTE_PROGRESS, progressNote(s))
    }

    private fun progressNote(s: BuildManager.Status): Notification {
        val pause = PendingIntent.getService(this, 1, Intent(this, BuildService::class.java).setAction(ACTION_PAUSE),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        return Notification.Builder(this, CHANNEL_PROGRESS)
            .setSmallIcon(R.drawable.ic_build)
            .setContentTitle(if (s.job == BuildManager.Job.BUILD) "Building ${s.title}" else s.title)
            .setContentText("${s.pct}% · ${s.text}")
            .setProgress(100, s.pct, false)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setContentIntent(openApp())
            .addAction(Notification.Action.Builder(null, if (s.job == BuildManager.Job.BUILD) "Pause" else "Cancel", pause).build())
            .build()
    }

    private fun openApp(): PendingIntent = PendingIntent.getActivity(this, 0,
        Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
        PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)

    private fun channels() {
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel(CHANNEL_PROGRESS, "Building games", NotificationManager.IMPORTANCE_LOW).apply {
            description = "How a game build is going"
        })
        nm.createNotificationChannel(NotificationChannel(CHANNEL_DONE, "Finished builds", NotificationManager.IMPORTANCE_DEFAULT).apply {
            description = "When a game is built and ready to play"
        })
    }

    // Android 15 stops a data-sync service after six hours: pause, so the build can carry on later
    override fun onTimeout(startId: Int, fgsType: Int) = BuildManager.pause()

    override fun onDestroy() {
        runCatching { if (wake?.isHeld == true) wake?.release() }
        super.onDestroy()
    }

    companion object {
        const val ACTION_PAUSE = "com.hcode91.pocketkiln.PAUSE_BUILD"
        private const val CHANNEL_PROGRESS = "build_progress"
        private const val CHANNEL_DONE = "build_done"
        private const val NOTE_PROGRESS = 1
        private const val NOTE_RESULT = 2
    }
}
