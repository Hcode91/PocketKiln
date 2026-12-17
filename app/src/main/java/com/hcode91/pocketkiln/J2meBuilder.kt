package com.hcode91.pocketkiln

import com.android.dx.cf.direct.DirectClassFile
import com.android.dx.cf.direct.StdAttributeFactory
import com.android.dx.command.dexer.DxContext
import com.android.dx.dex.DexOptions
import com.android.dx.dex.cf.CfOptions
import com.android.dx.dex.cf.CfTranslator
import com.android.dx.dex.file.DexFile
import org.json.JSONObject
import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream

/**
 * Builds a J2ME game: the Java classes in its .jar are converted to Android code (dx), which Android then compiles to
 * the phone's own machine code, and put in game.dex.jar with the game's other files (pictures, levels...), which it
 * reads from there as it plays. The game's javax.microedition calls go to PocketKiln's J2ME runtime in the app.
 */
object J2meBuilder {
    const val JAR = "game.jar"
    const val OUT = "game.dex.jar"
    /** Raised when the conversion changes what it writes: games built before it offer Update. */
    const val VERSION = 1
    private const val RUNTIME = "j2me-$VERSION"

    /** The converted game, if it was built for this version of the runtime. */
    fun built(gameDir: File): File? {
        val out = File(gameDir, OUT)
        val info = File(gameDir, "build.json")
        if (!out.exists() || !info.exists()) return null
        val runtime = runCatching { JSONObject(info.readText()).getString("runtime") }.getOrNull()
        return if (runtime == RUNTIME) out else null
    }

    fun build(cfg: GameConfig, gameDir: File, progress: (String, Int) -> Unit): String {
        val jar = File(gameDir, JAR)
        if (!jar.exists()) throw GameBuilder.Failed("The game's .jar is missing. Add it again from the game's page.")
        progress("Reading the game's classes", 5)
        val out = File(gameDir, OUT)
        val tmp = File(gameDir, "$OUT.tmp")
        ZipFile(jar).use { zip ->
            val entries = zip.entries().toList().filter { !it.isDirectory }
            val classes = entries.filter { it.name.endsWith(".class") }
            if (classes.isEmpty()) throw GameBuilder.Failed("The .jar has no Java classes in it.")
            val dexOptions = DexOptions().apply { minSdkVersion = 26 }
            val cfOptions = CfOptions()
            val dex = DexFile(dexOptions)
            val context = DxContext()
            classes.forEachIndexed { i, e ->
                val bytes = com.hcode91.pocketkiln.j2me.ClassPatch.patch(zip.getInputStream(e).use { it.readBytes() })
                val cf = DirectClassFile(bytes, e.name, false)
                cf.setAttributeFactory(StdAttributeFactory.THE_ONE)
                dex.add(CfTranslator.translate(context, cf, bytes, cfOptions, dexOptions, dex))
                progress("Converting ${e.name.removeSuffix(".class")}", 10 + 70 * (i + 1) / classes.size)
            }
            progress("Writing the Android code", 85)
            val code = dex.toDex(null, false)
            tmp.delete()
            ZipOutputStream(tmp.outputStream().buffered()).use { z ->
                z.putNextEntry(ZipEntry("classes.dex")); z.write(code); z.closeEntry()
                // the game's own files, read with getResourceAsStream as it plays
                for (e in entries) {
                    if (e.name.endsWith(".class") || e.name.equals("classes.dex", true)) continue
                    z.putNextEntry(ZipEntry(e.name))
                    zip.getInputStream(e).use { it.copyTo(z) }
                    z.closeEntry()
                }
            }
        }
        out.delete()
        if (!tmp.renameTo(out)) throw GameBuilder.Failed("Couldn't save the converted game.")
        // Android only loads code from a file nothing can write to
        out.setReadOnly()
        File(gameDir, "build.json").writeText(JSONObject()
            .put("runtime", RUNTIME).put("recomp", "v$VERSION").put("game_rev", cfg.buildRev).toString())
        progress("Done", 100)
        return "Converted for Android"
    }

    /** The game's manifest (MIDlet-Name, MIDlet-1...), from its .jar. */
    fun manifest(jar: File): Map<String, String> = runCatching {
        java.util.jar.JarFile(jar).use { j ->
            j.manifest?.mainAttributes?.entries?.associate { it.key.toString() to it.value.toString() } ?: emptyMap()
        }
    }.getOrDefault(emptyMap())
}
