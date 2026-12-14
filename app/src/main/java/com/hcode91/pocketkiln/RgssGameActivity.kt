package com.hcode91.pocketkiln

import android.app.Activity
import java.io.File
import java.util.Locale
import org.json.JSONArray
import org.json.JSONObject

/**
 * An RPG Maker XP / VX / VX Ace game, run on mkxp-z (the open-source RPG Maker player, GPL; the prebuilt arm64
 * libraries in third_party/rgss-player) on SDL2, in the ":rgss" process, reading the game's own folder on the phone.
 *
 * mkxp-z reads its settings (mkxp.json) from the folder in GAME_PATH, a static field it looks up on this activity's
 * class, and calls the static getSystemLanguage / hasVibrator / vibrate / vibrateStop here. Before any of the game's
 * scripts it runs assets/rgss-compat/win32api_compat.rb, which answers the Windows calls RPG Maker games make and
 * fixes old Ruby syntax the player's Ruby 3.1 refuses. Touch controls: SdlPadActivity.
 */
class RgssGameActivity : SdlPadActivity() {
    companion object {
        const val EXTRA_GAME_ID = SdlPadActivity.EXTRA_GAME_ID
        const val EXTRA_GAME_FOLDER = "gameFolder"
        /** In the app's files folder: the RPG Maker game running in the ":rgss" process (its id, then the pid). */
        const val RUNNING_FILE = "running_rgss"

        /** The folder with mkxp.json (read by mkxp-z). */
        @JvmField var GAME_PATH: String? = null

        @JvmStatic fun getSystemLanguage(): String = Locale.getDefault().toString()
        @JvmStatic fun hasVibrator(): Boolean = false
        @JvmStatic fun vibrate(duration: Int) {}
        @JvmStatic fun vibrateStop() {}
        @JvmStatic fun inMultiWindow(a: Activity): Boolean = a.isInMultiWindowMode
    }

    override val runningFile get() = RUNNING_FILE

    override fun getLibraries() = arrayOf("rgss_cxx_shared", "SDL2", "SDL2_image", "SDL2_ttf", "SDL2_sound", "openal", "ruby", "mkxp-z")

    /** Writes mkxp.json for the game (and the compatibility script beside it) before mkxp-z starts. */
    override fun beforeEngine(cfg: GameConfig?) {
        val id = intent.getStringExtra(EXTRA_GAME_ID) ?: "rgss"
        val folder = File(intent.getStringExtra(EXTRA_GAME_FOLDER) ?: "")
        val runtime = File(filesDir, "rgss/$id").apply { mkdirs() }
        val compat = File(runtime, "win32api_compat.rb")
        // which Ruby the game was written for, decided here from its folder and set before the compatibility script
        // (the script works it out itself too, when it's used without this line, as in RPG Pocket)
        val names = folder.listFiles()?.map { it.name.lowercase() } ?: emptyList()
        val ruby = when {
            names.any { it.contains("ruby3") && it.endsWith(".dll") } -> "3"
            cfg?.rgssVersion == 3 || "game.rgss3a" in names || File(folder, "Data/Scripts.rvdata2").exists() -> "1.9"
            else -> "1.8"
        }
        android.util.Log.i("PocketKiln", "RPG Maker: ${cfg?.title ?: id} was written for Ruby $ruby")
        runCatching {
            compat.outputStream().use { out ->
                out.write("KILN_RUBY = \"$ruby\" unless defined?(KILN_RUBY)\n".toByteArray())
                assets.open("rgss-compat/win32api_compat.rb").use { it.copyTo(out) }
            }
        }
        val ini = folder.listFiles()?.firstOrNull { it.isFile && it.name.endsWith(".ini", true) && File(folder, it.name.dropLast(4) + ".exe").exists() }
            ?: folder.listFiles()?.firstOrNull { it.isFile && it.name.equals("Game.ini", true) }
        val config = JSONObject()
            .put("gameFolder", folder.absolutePath)
            .put("rgssVersion", cfg?.rgssVersion ?: 0)
            .put("execName", ini?.name?.dropLast(4) ?: "Game")
            .put("dataPathOrg", "PocketKiln")
            .put("dataPathApp", id)
            .put("fixedAspectRatio", true)
            .put("smoothScaling", false)
            .put("enableReset", true)
            .put("preloadScript", JSONArray().put(compat.absolutePath))
        File(runtime, "mkxp.json").writeText(config.toString(2))
        GAME_PATH = runtime.absolutePath
    }
}
