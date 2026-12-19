package com.hcode91.pocketkiln

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.IBinder
import android.os.PowerManager
import java.io.File
import java.net.Inet4Address
import java.net.NetworkInterface

/**
 * A game's own server (Cube World's Server.exe, recompiled like the game), running in a process of its own
 * (":server") so the game can run beside it, with a notification while it's up. Friends join it at the phone's address;
 * the game on this phone joins at 127.0.0.1. Stopping it ends its process, as a game's does.
 */
class ServerService : Service() {
    private var started = false
    private var wake: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopForeground(STOP_FOREGROUND_REMOVE)
            File(filesDir, RUNNING_FILE).delete()
            android.os.Process.killProcess(android.os.Process.myPid())
            return START_NOT_STICKY
        }
        if (started || intent == null) return START_NOT_STICKY
        val title = intent.getStringExtra("title") ?: "Game server"
        val port = intent.getIntExtra("port", 0)
        startForeground(NOTE_ID, note(title, port), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
        // the server keeps answering with the screen off
        wake = (getSystemService(Context.POWER_SERVICE) as PowerManager)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "PocketKiln:server").apply { acquire() }
        val logDir = File(filesDir, "logs-server").apply { deleteRecursively(); mkdirs() }
        Kiln.setCheatTable("")
        started = Kiln.startGame(
            intent.getStringExtra("lib")!!, intent.getStringExtra("exe")!!, intent.getStringExtra("gameDir")!!,
            intent.getStringExtra("saveDir")!!, intent.getStringExtra("config")!!, logDir.path, "", false,
        )
        if (started) File(filesDir, RUNNING_FILE).writeText((intent.getStringExtra("id") ?: "") + "\n" + android.os.Process.myPid())
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        wake?.takeIf { it.isHeld }?.release()
        super.onDestroy()
    }

    private fun note(title: String, port: Int): Notification {
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel(CHANNEL, "Game servers", NotificationManager.IMPORTANCE_LOW))
        val stop = PendingIntent.getService(this, 0, Intent(this, ServerService::class.java).setAction(ACTION_STOP),
            PendingIntent.FLAG_IMMUTABLE)
        val open = packageManager.getLaunchIntentForPackage(packageName)?.let {
            PendingIntent.getActivity(this, 0, it, PendingIntent.FLAG_IMMUTABLE)
        }
        val where = addresses(this).joinToString(", ") + if (port > 0) " (port $port)" else ""
        return Notification.Builder(this, CHANNEL)
            .setSmallIcon(android.R.drawable.stat_sys_upload_done)
            .setContentTitle("$title is running")
            .setContentText(if (where.isNotBlank()) "Friends join at $where" else "Join it at 127.0.0.1 on this phone")
            .setStyle(Notification.BigTextStyle().bigText(
                "On this phone, connect to 127.0.0.1. Friends join at ${where.ifBlank { "this phone's address" }}."))
            .setOngoing(true)
            .setContentIntent(open)
            .addAction(Notification.Action.Builder(null, "Stop", stop).build())
            .build()
    }

    companion object {
        const val ACTION_STOP = "com.hcode91.pocketkiln.STOP_SERVER"
        const val RUNNING_FILE = "server_running.txt"
        private const val CHANNEL = "servers"
        private const val NOTE_ID = 7301

        /** The phone's own addresses other devices can reach: Wi-Fi, and private networks such as Tailscale's. */
        fun addresses(ctx: Context): List<String> = runCatching {
            // (mobile data's address can't be reached by others: left out)
            NetworkInterface.getNetworkInterfaces().toList()
                .filter { it.isUp && !it.isLoopback && !it.name.startsWith("rmnet") && !it.name.startsWith("ccmni") }.flatMap { nif ->
                nif.inetAddresses.toList().filterIsInstance<Inet4Address>().map { a ->
                    val name = nif.name.lowercase()
                    val kind = when {
                        name.startsWith("wlan") -> "Wi-Fi"
                        name.startsWith("tun") || name.startsWith("tailscale") || name.startsWith("zt") -> "private network"
                        else -> name
                    }
                    "${a.hostAddress} ($kind)"
                }
            }
        }.getOrDefault(emptyList())

        /** The server that's running: (game id, process id), or null. */
        fun running(ctx: Context): Pair<String, Int>? {
            val lines = runCatching { File(ctx.filesDir, RUNNING_FILE).readLines() }.getOrNull() ?: return null
            val pid = lines.getOrNull(1)?.toIntOrNull() ?: return null
            val am = ctx.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager
            val alive = am.runningAppProcesses?.any { it.pid == pid && it.processName.endsWith(":server") } == true
            return if (alive) (lines.getOrNull(0) ?: "") to pid else null
        }
    }
}
