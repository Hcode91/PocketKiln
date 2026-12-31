package com.hcode91.pocketkiln.vr

import android.Manifest
import android.app.Service
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.Message
import android.os.Messenger
import android.os.RemoteException
import android.util.Log
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.LifecycleRegistry
import com.hcode91.pocketkiln.relic.GameKeys
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import kotlin.math.asin
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.sin

/**
 * Camera VR for converted Quest games: finds the player's hands in the front camera's pictures while such a game is on
 * the screen, and tells that game where they are. The pictures are looked at here and forgotten. Only games this
 * PocketKiln converted are answered (they're signed with this phone's own key).
 */
class HandCameraService : Service(), LifecycleOwner {
    private val registry = LifecycleRegistry(this)
    override val lifecycle: Lifecycle get() = registry
    private val ui = Handler(Looper.getMainLooper())
    private val here = Messenger(object : Handler(Looper.getMainLooper()) {
        override fun handleMessage(m: Message) {
            val to = m.replyTo ?: return
            when (m.what) {
                START -> if (ours(m.sendingUid)) start(to) else Log.w(TAG, "an app that isn't one of the converted games asked for the hands")
                STOP -> if (to.binder == game?.binder) stop()
            }
        }
    })
    private var game: Messenger? = null
    private var tracker: Tracker? = null
    private var tracking = Tracking()
    private var last = 0.0
    private var said: String? = "."

    override fun onCreate() { super.onCreate(); registry.currentState = Lifecycle.State.CREATED }
    override fun onBind(i: Intent?): IBinder = here.binder
    override fun onUnbind(i: Intent?): Boolean { stop(); return false }
    override fun onDestroy() { stop(); registry.currentState = Lifecycle.State.DESTROYED; super.onDestroy() }

    private fun ours(uid: Int): Boolean = runCatching {
        val own = GameKeys.certificate(this)
        packageManager.getPackagesForUid(uid).orEmpty().any { p ->
            packageManager.getPackageInfo(p, PackageManager.GET_SIGNING_CERTIFICATES).signingInfo?.apkContentsSigners.orEmpty().any { it.toByteArray().contentEquals(own) }
        }
    }.onFailure { Log.w(TAG, "who asked can't be checked", it) }.getOrDefault(false)

    private fun start(to: Messenger) {
        stop(); game = to; said = "."
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) { say("Allow the camera for PocketKiln in your phone's settings to use Camera VR. Touch still works."); return }
        val dir = File(filesDir, "hands").apply { mkdirs() }
        if (MODELS.all { File(dir, it.file).length() == it.size }) { track(dir); return }
        say("Getting the hand finder (14 MB, once)…")
        Thread({
            val problem = runCatching { MODELS.forEach { fetch(it, dir) } }.exceptionOrNull()
            ui.post { if (game === to) { if (problem == null) track(dir) else { Log.w(TAG, "models", problem); say("The hand finder couldn't be downloaded. Check the internet and try again. Touch still works.") } } }
        }, "hand-models").start()
    }

    private fun track(dir: File) {
        tracking = Tracking(); last = clock()
        registry.currentState = Lifecycle.State.RESUMED
        val t = Tracker(this, this, dir, tracking) { s -> ui.post { say("$s Touch still works.") ; broken = true } }
        broken = false; tracker = t; t.start(); ui.post(tick)
    }
    private var broken = false

    private fun stop() {
        ui.removeCallbacks(tick); tracker?.close(); tracker = null; game = null
        if (registry.currentState == Lifecycle.State.RESUMED) registry.currentState = Lifecycle.State.CREATED
    }

    private val tick = object : Runnable {
        override fun run() {
            val t = tracker ?: return
            val now = clock(); val dt = (now - last).toFloat().coerceIn(0.001f, 0.1f); last = now
            t.turned(); tracking.show(now, dt)
            if (!broken) say(if (!tracking.ready) "Stand the phone up, step back a little and hold both hands up in front of you" else if (t.count == 0) "No hands in the camera's view" else null)
            if (tracking.ready) {
                val out = ArrayList<Float>(18)
                for (h in tracking.hands) if (h.shown > 0.5f) out += HandPose.of(h).asList()
                if (out.isNotEmpty()) send(HANDS, Bundle().apply { putFloatArray("hands", out.toFloatArray()) })
            }
            ui.postDelayed(this, 14)
        }
    }

    private fun say(s: String?) { if (s != said) { said = s; send(SAY, Bundle().apply { putString("text", s) }) } }
    private fun send(what: Int, b: Bundle) { try { game?.send(Message.obtain(null, what).apply { data = b }) } catch (e: RemoteException) { stop() } }

    private class Model(val file: String, val url: String, val size: Long, val sha: String)
    private fun fetch(m: Model, dir: File) {
        val to = File(dir, m.file); if (to.length() == m.size) return
        val part = File(dir, m.file + ".part"); val sum = MessageDigest.getInstance("SHA-256")
        val c = (URL(m.url).openConnection() as HttpURLConnection).apply { connectTimeout = 15000; readTimeout = 20000 }
        try {
            c.inputStream.use { i -> part.outputStream().use { o -> val b = ByteArray(65536); while (true) { val n = i.read(b); if (n < 0) break; sum.update(b, 0, n); o.write(b, 0, n); check(part.length() <= m.size) { "larger than it should be" } } } }
        } finally { c.disconnect() }
        check(sum.digest().joinToString("") { "%02x".format(it) } == m.sha) { "not the file it should be" }
        check(part.renameTo(to)) { "can't be saved" }
    }

    private companion object {
        const val TAG = "KilnHands"; const val START = 1; const val HANDS = 2; const val SAY = 3; const val STOP = 4   // the same numbers as VrCamera.java
        const val AT = "https://storage.googleapis.com/mediapipe-models/"
        val MODELS = listOf(   // Google's MediaPipe models (Apache-2.0)
            Model("hand.task", AT + "hand_landmarker/hand_landmarker/float16/1/hand_landmarker.task", 7819105, "fbc2a30080c3c557093b5ddfc334698132eb341044ccee322ccf8bcf3607cde1"),
            Model("pose.task", AT + "pose_landmarker/pose_landmarker_lite/float16/1/pose_landmarker_lite.task", 5777746, "59929e1d1ee95287735ddd833b19cf4ac46d29bc7afddbbf6753c459690d574a"))
    }
}

/** A seen hand as a VR controller: 0 left or 1 right, where it is from the head (metres), which way it points and leans (radians), trigger, grip. */
object HandPose {
    fun of(h: Hand): FloatArray {
        val at = h.grip - Tracking.REST; val j = h.joints
        val f = ((j[5] + j[9]) * 0.5f - j[0]).norm()                              // the way the knuckles are from the wrist
        val yaw = atan2(-f.x, -f.z); val pitch = asin(f.y.coerceIn(-1f, 1f))
        val up = j[5] - j[17]                                                    // thumb up is a controller held upright
        // turned back by the yaw, then the pitch: what's left of the lean is the roll
        val x = up.x * cos(-yaw) + up.z * sin(-yaw); val z = -up.x * sin(-yaw) + up.z * cos(-yaw); val y = up.y * cos(-pitch) - z * sin(-pitch)
        val roll = if (x * x + y * y < 1e-6f) 0f else atan2(-x, y)
        return floatArrayOf(if (h.right) 1f else 0f, at.x, at.y - 0.2f, at.z - 0.45f, yaw, pitch, roll, if (h.closed && !h.fist) 1f else 0f, if (h.fist) 1f else 0f)
    }
}
