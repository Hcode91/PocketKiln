package com.hcode91.pocketkiln

import android.content.pm.ActivityInfo
import android.os.Bundle
import android.system.Os
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.ViewGroup
import org.libsdl.app.SDLActivity
import java.io.File

/**
 * A game engine running on SDL2 in a process of its own (the OHRRPGCE player, the RPG Maker XP/VX/VX Ace player), with
 * the "pad" touch layout from the game's config on top: each controller button presses the key the config gives it
 * ("pad_keys", Android KEYCODE_ names), the d-pad presses the arrow keys, and a tap anywhere else is a mouse click. A
 * real controller or keyboard goes to the game through SDL as usual. These engines run once per process, so the
 * process ends with the game.
 */
abstract class SdlPadActivity : SDLActivity() {
    companion object {
        const val EXTRA_GAME_ID = "gameId"
        private const val ARROWS = "UP:DPAD_UP,DOWN:DPAD_DOWN,LEFT:DPAD_LEFT,RIGHT:DPAD_RIGHT"

        /** The controller button bits of the pad layout, by name (as in a config's "pad_keys"). */
        private val PAD_BITS = mapOf(
            "UP" to 0x0001, "DOWN" to 0x0002, "LEFT" to 0x0004, "RIGHT" to 0x0008, "START" to 0x0010, "BACK" to 0x0020,
            "LS" to 0x0040, "RS" to 0x0080, "LB" to 0x0100, "RB" to 0x0200, "A" to 0x1000, "B" to 0x2000, "X" to 0x4000,
            "Y" to 0x8000, "LT" to 0x10000, "RT" to 0x20000)
    }

    /** In the app's files folder: the game running in this process (its id, then the pid). */
    protected abstract val runningFile: String

    /** Controller button bit -> Android key code. */
    private val keys = HashMap<Int, Int>()
    private var held = 0
    protected var gameConfig: GameConfig? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        val id = intent.getStringExtra(EXTRA_GAME_ID) ?: ""
        runCatching { File(filesDir, runningFile).writeText("$id\n${android.os.Process.myPid()}\n") }
        gameConfig = runCatching { GameCatalog.load(this).firstOrNull { it.id == id } }.getOrNull()
        beforeEngine(gameConfig)
        // SDL reads its hints from the environment too, before the engine starts: the phone's tilt sensor is not a
        // joystick here (SDL adds it as one by default, and its tilt kept moving the game's menu cursor)
        runCatching { Os.setenv("SDL_ACCELEROMETER_AS_JOYSTICK", "0", true) }
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        super.onCreate(savedInstanceState)
        val cfg = gameConfig
        val names = ARROWS.split(',').associate { it.substringBefore(':') to it.substringAfter(':') } + (cfg?.padKeys ?: emptyMap())
        for ((button, key) in names) {
            val bit = PAD_BITS[button.uppercase()] ?: continue
            val code = KeyEvent.keyCodeFromString("KEYCODE_" + key.uppercase())
            if (code != KeyEvent.KEYCODE_UNKNOWN) keys[bit] = code
        }
        val pad = PadControls(this, cfg?.padButtons ?: emptyList(), onTap = { x, y -> click(x, y) }) { b, _, _, _, _, lt, rt ->
            press(b or (if (lt > 0) PadControls.LT_BIT else 0) or (if (rt > 0) PadControls.RT_BIT else 0))
        }
        mLayout?.addView(pad, ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
    }

    /** Always landscape (either way up): SDL would otherwise follow the engine's resizable window into portrait. */
    override fun setOrientationBis(w: Int, h: Int, resizable: Boolean, hint: String) {
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
    }

    /** A message box from the engine or the game (an error, or a game's print / p): its text goes into the log too. */
    override fun messageboxCreateAndShow(args: Bundle) {
        android.util.Log.i("PocketKiln", "message box: ${args.getString("title") ?: ""}: ${args.getString("message") ?: ""}")
        super.messageboxCreateAndShow(args)
    }

    /** Set-up the engine needs before SDL loads it (it reads its settings as it starts). */
    protected open fun beforeEngine(cfg: GameConfig?) {}

    /** Presses and lets go of the keys whose buttons changed. */
    private fun press(bits: Int) {
        val changed = bits xor held
        if (changed == 0) return
        for ((bit, code) in keys) {
            if (changed and bit == 0) continue
            if (bits and bit != 0) onNativeKeyDown(code) else onNativeKeyUp(code)
        }
        held = bits
    }

    /** A mouse click at a point on the screen (the game's surface fills it). */
    private fun click(x: Float, y: Float) {
        onNativeMouse(MotionEvent.BUTTON_PRIMARY, MotionEvent.ACTION_DOWN, x, y, false)
        mLayout?.postDelayed({ onNativeMouse(0, MotionEvent.ACTION_UP, x, y, false) }, 60)
    }

    override fun onPause() {
        press(0)
        super.onPause()
    }

    override fun onDestroy() {
        press(0)
        super.onDestroy()
        runCatching { File(filesDir, runningFile).delete() }
        // the engine runs once per process: the next game starts in a fresh one
        android.os.Process.killProcess(android.os.Process.myPid())
    }
}
