package com.hcode91.pocketkiln

import android.os.Bundle
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.ViewGroup
import org.libsdl.app.SDLActivity
import java.io.File

/**
 * An OHRRPGCE game (Axe Cop and others), run on the OHRRPGCE player built into the app (libohrrpgce.so, from the
 * engine's source by tools/android/build_ohrrpgce.sh) on SDL2, in the ":ohr" process. The engine runs once per
 * process, so the process ends with the game.
 *
 * On-screen controls are the "pad" layout from the game's config: each controller button presses the key the config
 * gives it ("pad_keys"), the d-pad presses the arrow keys, and a tap anywhere else is a mouse click (the engine's
 * menus take the mouse). A real controller or keyboard goes to the game through SDL as usual.
 */
class OhrGameActivity : SDLActivity() {
    companion object {
        const val EXTRA_GAME_ID = "gameId"
        const val EXTRA_RPG = "rpg"
        const val EXTRA_SAVE_DIR = "saveDir"
        /** In the app's files folder: the OHRRPGCE game running in the ":ohr" process (its id, then the pid). */
        const val RUNNING_FILE = "running_ohr"
        private const val ARROWS = "UP:DPAD_UP,DOWN:DPAD_DOWN,LEFT:DPAD_LEFT,RIGHT:DPAD_RIGHT"
    }

    /** Controller button bit -> Android key code. */
    private val keys = HashMap<Int, Int>()
    private var held = 0

    override fun getLibraries() = arrayOf("SDL2", "SDL2_mixer", "ohrrpgce")

    /** The engine's arguments (kiln_ohr_main.c): the game's save folder (it starts there), then the .rpg. */
    override fun getArguments(): Array<String> {
        val save = File(intent.getStringExtra(EXTRA_SAVE_DIR) ?: File(filesDir, "ohr").path).apply { mkdirs() }
        return arrayOf(save.path, intent.getStringExtra(EXTRA_RPG) ?: "")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        val id = intent.getStringExtra(EXTRA_GAME_ID) ?: ""
        runCatching { File(filesDir, RUNNING_FILE).writeText("$id\n${android.os.Process.myPid()}\n") }
        super.onCreate(savedInstanceState)
        val cfg = runCatching { GameCatalog.load(this).firstOrNull { it.id == id } }.getOrNull()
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

    override fun onDestroy() {
        press(0)
        super.onDestroy()
        runCatching { File(filesDir, RUNNING_FILE).delete() }
        // the engine runs once per process: the next game starts in a fresh one
        android.os.Process.killProcess(android.os.Process.myPid())
    }
}

/** The controller button bits of the pad layout, by name (as in a config's "pad_keys"). */
private val PAD_BITS = mapOf(
    "UP" to 0x0001, "DOWN" to 0x0002, "LEFT" to 0x0004, "RIGHT" to 0x0008, "START" to 0x0010, "BACK" to 0x0020,
    "LS" to 0x0040, "RS" to 0x0080, "LB" to 0x0100, "RB" to 0x0200, "A" to 0x1000, "B" to 0x2000, "X" to 0x4000,
    "Y" to 0x8000, "LT" to 0x10000, "RT" to 0x20000)
