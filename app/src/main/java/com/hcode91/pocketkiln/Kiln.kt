package com.hcode91.pocketkiln

import android.view.Surface

/** Bridge to the native kiln core: analyser, recompiler runtime and game runner. */
object Kiln {
    init {
        System.loadLibrary("pocketkiln")
    }

    fun interface ProgressListener {
        fun onProgress(phase: String, done: Long, total: Long)
    }

    /** Analyses a Windows x86 executable. Writes report.json and functions.tsv into [outDir]; returns the report. */
    @JvmStatic
    external fun analyse(exePath: String, outDir: String, listener: ProgressListener?): String

    /** Recompiles the game to C in [outDir] for the phone's compiler. "" on success, else the error. */
    @JvmStatic
    external fun recompile(exePath: String, configPath: String, outDir: String, listener: ProgressListener?): String

    /** A GOG (Inno Setup) installer: "name\tInno version\tfiles\tbytes", or "!" and the error. */
    @JvmStatic
    external fun innoInfo(setupPath: String): String

    /** Unpacks a GOG (Inno Setup) installer's game files into [outDir] (.bin parts next to the .exe). "" or the error. */
    @JvmStatic
    external fun innoExtract(setupPath: String, outDir: String, listener: ProgressListener?): String

    /** Unpacks only the files under [folder] ("__redist/") of a GOG installer's game into [outDir]. "" or the error. */
    @JvmStatic
    external fun innoExtractFolder(setupPath: String, outDir: String, folder: String): String

    /** A game's CD image (.ccd with its .img, .cue with one .bin, or .iso): the disc's files into [outDir], plus
     *  cdda.bin and cdda.toc when it has music tracks. "" or the error. */
    @JvmStatic
    external fun discExtract(imagePath: String, outDir: String, listener: ProgressListener?): String

    /** An InstallShield 3 installer (around 2000): "files\tbytes", then a "group\tname" line per file; or "!" and the error. */
    @JvmStatic
    external fun is3List(setupPath: String): String

    /** Unpacks an InstallShield 3 installer's game files into [outDir]: [groups] is "group=folder" lines, [keep] lower-case
     *  patterns ("data/entrance-*.gam") of files already there not to replace. "" or the error. */
    @JvmStatic
    external fun is3Extract(setupPath: String, outDir: String, groups: String, keep: String, listener: ProgressListener?): String

    /** Takes the files with these SHA-1s out of a redistributable installer that came with the game ("" or the error). */
    @JvmStatic
    external fun redistExtract(installer: String, outDir: String, sha1s: Array<String>, names: Array<String>): String

    /** Changes whenever the interface between the runtime and game code changes (games must be rebuilt). */
    @JvmStatic
    external fun runtimeId(): String

    /** Recompiles an iPhone game's executable to C in [outDir]. "" on success, else the error. */
    @JvmStatic
    external fun iosRecompile(exePath: String, outDir: String, listener: ProgressListener?): String

    /** Like [runtimeId], for the iPhone player. */
    @JvmStatic
    external fun iosRuntimeId(): String

    /** Recompiles a PS Vita game's decrypted executable (eboot.elf) to C in [outDir]. "" on success, else the error. */
    @JvmStatic
    external fun vitaRecompile(elfPath: String, outDir: String, listener: ProgressListener?): String

    /** Like [runtimeId], for the PS Vita player. */
    @JvmStatic
    external fun vitaRuntimeId(): String

    /** Recompiles a PS3 game's decrypted executable (EBOOT.elf) to C in [outDir], with the SPU code it holds (and
     *  [spuImages]: "ea:size:ls" entries, comma-separated). "" on success, else the error. */
    @JvmStatic
    external fun ps3Recompile(elfPath: String, outDir: String, spuImages: String, listener: ProgressListener?): String

    /** Like [runtimeId], for the PS3 player. */
    @JvmStatic
    external fun ps3RuntimeId(): String

    /** The executable a PS2 disc image boots ("SLES_544.89"), or "" when it isn't one. */
    @JvmStatic
    external fun ps2DiscBoot(iso: String): String

    /** Recompiles a PS2 game from its disc image to C in [outDir]: the executable it boots and, from [overlayPac] (a
     *  path on the disc, "" for none), its code overlays but those in [skip] ("A,B"). "" on success, else the error. */
    @JvmStatic
    external fun ps2Recompile(iso: String, outDir: String, overlayPac: String, skip: String, listener: ProgressListener?): String

    /** Like [runtimeId], for the PS2 player. */
    @JvmStatic
    external fun ps2RuntimeId(): String

    /**
     * Recompiles a 64-bit Windows game's executable to C in [outDir]; with [dataWin] (a GameMaker game's data.win, or "")
     * its bytecode too. "" on success, else the error.
     */
    @JvmStatic
    external fun recompile64(exePath: String, dataWin: String, outDir: String, dlls: Array<String>, listener: ProgressListener?): String

    /** Like [runtimeId], for the 64-bit Windows runtime. */
    @JvmStatic
    external fun runtime64Id(): String

    /** The 64-bit runtime id of builds from before game code kept x86's memory order (they still run). */
    @JvmStatic
    external fun runtime64IdBeforeMemoryOrder(): String

    /**
     * Runs an XNA game ([exe], its Content folder in [gameDir]) on the .NET runtime in the app's library folder
     * [nativeDir], with the .NET libraries and PocketKiln's XNA from [libs]. [achievements]: each one's rule.
     */
    @JvmStatic
    external fun startXna(nativeDir: String, libs: String, exe: String, gameDir: String, saveDir: String, logDir: String, trial: Boolean, achievements: Array<String>): Boolean

    /** Loads a recompiled 64-bit game library [lib] and runs the game on a native thread. Logs go to [logDir]. */
    @JvmStatic
    external fun startGame64(lib: String, exe: String, gameDir: String, saveDir: String, logDir: String, dlls: Array<String>): Boolean

    /**
     * What a tap at screen pixel ([x], [y]) presses in a 64-bit GameMaker game, from what's drawn under it: L R U D for
     * directions and A to confirm, in order; "" for nothing.
     */
    @JvmStatic
    external fun touchTap64(x: Float, y: Float): String

    /** Loads the recompiled game library [lib] and runs the game on a native thread. Logs and crash reports go to [logDir]. */
    @JvmStatic
    external fun startGame(
        lib: String, exe: String, gameDir: String, saveDir: String, config: String, logDir: String,
        cheats: String, perfOverlay: Boolean,
    ): Boolean

    @JvmStatic
    external fun setSurface(surface: Surface?)

    /** XInput-style state: button bits, sticks -32768..32767, triggers 0..255. */
    @JvmStatic
    external fun setPad(buttons: Int, lx: Int, ly: Int, rx: Int, ry: Int, lt: Int, rt: Int)

    @JvmStatic
    external fun setKey(vk: Int, down: Boolean)
    /** Text from the on-screen keyboard: a character (UTF-16 unit), or [TEXT_KEY] or a Windows key code to tap it. */
    external fun typeText(v: Int)
    const val TEXT_KEY = 0x80000000.toInt()

    /** Mouse motion in screen pixels (added up until the game reads it). */
    @JvmStatic
    external fun mouseMove(dx: Int, dy: Int)
    /** Puts the cursor at a point of the screen (pixels of the game's view), for tapping menus. */
    @JvmStatic external fun mouseTo(x: Float, y: Float)
    /** Queue Win64 window input. 0 moves the cursor, -1 scrolls, positive codes press or release a VK. */
    @JvmStatic external fun windowInput64(vk: Int, value: Int, x: Int, y: Int)

    /** Mouse button 0 left, 1 right, 2 middle. */
    @JvmStatic
    external fun mouseButton(button: Int, down: Boolean)

    @JvmStatic
    external fun mouseWheel(clicks: Int)

    @JvmStatic
    external fun setPaused(paused: Boolean)

    /** At most this many frames shown a second (0: as many as the screen shows); the "Limit to 60 fps" option. */
    @JvmStatic
    external fun setFrameLimit(fps: Int)

    /** One-shot writes into a 32-bit PC game's memory ("addr:size:value,..."), made at the start of a frame once
     *  [whenHolds] ("addr:size:value", or "") is true: a game's level select. */
    @JvmStatic
    external fun warp(writes: String, whenHolds: String)
    /** A Cheat Engine table (.CT) for the next 32-bit PC game started; "" for none. */
    @JvmStatic
    external fun setCheatTable(path: String)
    /** The running game's table: [{"i","depth","type","name","value","note","held","dropdown":[[value,label],..]}]. */
    @JvmStatic
    external fun cheatTableJson(): String
    /** Sets entry [idx] to [value] ("" keeps it) and holds it every frame (1), stops holding it (0) or leaves that (-1).
     *  Returns "" or why it couldn't. */
    @JvmStatic
    external fun cheatTableSet(idx: Int, value: String, hold: Int): String
    /** The game's "Performance (testing)" switches, a bitmask (kiln/runtime/perf_flags.h); set before the game starts. */
    @JvmStatic
    external fun setPerfFlags(flags: Int)

    /** The game shows its mouse cursor (a menu), rather than hiding it for gameplay. */
    @JvmStatic external fun cursorShown(): Boolean
    /** Whether the game has drawn its own menu pointer yet (not during the logos and intro movies before its first menu). */
    @JvmStatic external fun pointerSeen(): Boolean

    /** 1 on title screens, menus and movies, 0 in gameplay, -1 if the game's config doesn't say. */
    @JvmStatic
    external fun inMenu(): Int
    /** Writes what each of a 64-bit game's threads is doing (and for how long) to the log. */
    external fun reportThreads64()

    /** A tap at screen pixel (x, y) in a menu: true if it was on a menu item (the game is steered there). */
    @JvmStatic
    external fun menuTap(x: Float, y: Float): Boolean

    /** Traces the next frame of a Direct3D 10 game into [dir] (draw-by-draw log, pictures, shaders); done.txt marks the end. */
    @JvmStatic
    external fun captureFrame(dir: String)

    /** Asks the running game to quit the way closing its window does, so it can save first. */
    @JvmStatic
    external fun quit()

    /** True while the game's own pause menu is open. */
    @JvmStatic
    external fun isPaused(): Boolean

    /** A 32-bit game's Steam achievement API names, in the order of its list; call before [startGame]. */
    @JvmStatic
    external fun setAchievements(apiNames: Array<String>)

    /** A 64-bit game's Steam achievement API names, in the order of its list; call before [startGame64]. */
    @JvmStatic
    external fun setAchievements64(apiNames: Array<String>)

    /**
     * A 64-bit GameMaker game's touch prompts: its button prompt sprites, the sprite of its controls screen, and the
     * touch controls to list there as "what you do\twhat it does".
     */
    @JvmStatic
    external fun setTouchUi64(prompts: Array<String>, controlsSprite: String, lines: Array<String>)

    /** Whether the player is on touch (button prompts replaced) or a controller. */
    @JvmStatic
    external fun vrTap64(x: Float, y: Float)
    external fun setTouchMode64(on: Boolean)

    /** Index of the next achievement unlocked since the last call, or -1. */
    @JvmStatic
    external fun pollAchievement(): Int
}
