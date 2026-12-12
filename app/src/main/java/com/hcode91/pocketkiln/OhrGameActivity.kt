package com.hcode91.pocketkiln

import java.io.File

/**
 * An OHRRPGCE game (Axe Cop and others), run on the OHRRPGCE player built into the app (libohrrpgce.so, from the
 * engine's source by tools/android/build_ohrrpgce.sh) on SDL2, in the ":ohr" process. Touch controls: SdlPadActivity.
 */
class OhrGameActivity : SdlPadActivity() {
    companion object {
        const val EXTRA_GAME_ID = SdlPadActivity.EXTRA_GAME_ID
        const val EXTRA_RPG = "rpg"
        const val EXTRA_SAVE_DIR = "saveDir"
        /** In the app's files folder: the OHRRPGCE game running in the ":ohr" process (its id, then the pid). */
        const val RUNNING_FILE = "running_ohr"
    }

    override val runningFile get() = RUNNING_FILE

    override fun getLibraries() = arrayOf("SDL2", "SDL2_mixer", "ohrrpgce")

    /** The engine's arguments (kiln_ohr_main.c): the game's save folder (it starts there), then the .rpg. */
    override fun getArguments(): Array<String> {
        val save = File(intent.getStringExtra(EXTRA_SAVE_DIR) ?: File(filesDir, "ohr").path).apply { mkdirs() }
        return arrayOf(save.path, intent.getStringExtra(EXTRA_RPG) ?: "")
    }
}
