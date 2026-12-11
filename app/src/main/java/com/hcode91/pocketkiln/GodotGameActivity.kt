package com.hcode91.pocketkiln

import android.os.Bundle
import org.godotengine.godot.GodotActivity
import java.io.File

/**
 * A Godot game, run on Godot's own Android engine (the Godot library), in the ":godot" process. The game's exe is
 * Godot's main pack (Godot reads the data pack at its end); MainActivity passes the command line in the launch
 * intent (EXTRA_COMMAND_LINE_PARAMS). Games that use GodotSteam get the stand-in library (godot_steam_stub.cpp).
 */
class GodotGameActivity : GodotActivity() {
    companion object {
        const val EXTRA_GAME_ID = "gameId"
        /** In the app's files folder: the Godot game running in the ":godot" process (its id, then the pid). */
        const val RUNNING_FILE = "running_godot"
    }

    private var dataDir: File? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        val id = intent.getStringExtra(EXTRA_GAME_ID) ?: "godot"
        dataDir = File(super.getFilesDir(), "godot/$id").apply { mkdirs() }
        runCatching { File(super.getFilesDir(), RUNNING_FILE).writeText("$id\n${android.os.Process.myPid()}\n") }
        super.onCreate(savedInstanceState)
    }

    /**
     * Godot keeps a game's own files (user://: saves, settings, its shader cache) in the activity's files folder. Each
     * game gets a folder of its own under files/godot/, apart from the app's.
     */
    override fun getFilesDir(): File = dataDir ?: super.getFilesDir()
}
