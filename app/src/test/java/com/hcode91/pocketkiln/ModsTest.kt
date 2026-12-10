package com.hcode91.pocketkiln

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/** Mods switched on and off in a made-up game folder (no game files: names and text only). */
class ModsTest {
    private val cfg = GameConfig(id = "g", title = "Game", platform = "win32-x86", exe = "Content/System/Game.exe", sha1 = "", notes = "")
    private val tmp = Files.createTempDirectory("mods").toFile()
    private val files = File(tmp, "app").apply { mkdirs() }
    private val game = File(tmp, "game").apply {
        File(this, "Content/System").mkdirs()
        File(this, "Content/System/Settings.ini").writeText("original settings")
        File(this, "Content/System/Core.dll").writeText("engine")
    }

    private fun zip(name: String, vararg entries: Pair<String, String>) = File(tmp, name).also { f ->
        ZipOutputStream(f.outputStream()).use { z -> for ((n, t) in entries) { z.putNextEntry(ZipEntry(n)); z.write(t.toByteArray()); z.closeEntry() } }
    }

    private fun text(rel: String) = File(game, rel).takeIf { it.isFile }?.readText()

    @Test fun fileModOnAndOffPutsOriginalsBack() {
        // wrapped in a folder of its own, with a file the game didn't have and a program file to leave out
        val z = zip("Bigger_Screens-8-1-1-0-1761483254.zip",
            "Bigger Screens/Content/System/Settings.ini" to "modded settings",
            "Bigger Screens/Content/System/New.ini" to "new file",
            "Bigger Screens/Content/System/Hack.dll" to "code")
        val (name, skipped) = Mods.add(files, cfg, game, z) {}
        assertEquals("Bigger Screens", name)
        assertEquals(1, skipped)
        assertEquals("original settings", text("Content/System/Settings.ini"))   // added, not on yet

        assertNull(Mods.set(files, cfg, game, name, true))
        assertEquals("modded settings", text("Content/System/Settings.ini"))
        assertEquals("new file", text("Content/System/New.ini"))
        assertNull(text("Content/System/Hack.dll"))
        assertTrue(Mods.list(files, cfg, game).single().on)

        assertNull(Mods.set(files, cfg, game, name, false))
        assertEquals("original settings", text("Content/System/Settings.ini"))
        assertNull(text("Content/System/New.ini"))
        assertFalse(Mods.list(files, cfg, game).single().on)
        assertNull(Mods.workDir(files, cfg, game))
    }

    @Test fun matchesTheGamesNamesWhateverTheCase() {
        val z = zip("lower.zip", "content/system/settings.ini" to "modded")
        val (name, _) = Mods.add(files, cfg, game, z) {}
        Mods.set(files, cfg, game, name, true)
        assertEquals("modded", text("Content/System/Settings.ini"))
        assertFalse(File(game, "content").exists())
        Mods.set(files, cfg, game, name, false)
        assertEquals("original settings", text("Content/System/Settings.ini"))
    }

    @Test fun twoModsChangingTheSameFile() {
        val a = Mods.add(files, cfg, game, zip("A.zip", "Content/System/Settings.ini" to "a")) {}.first
        val b = Mods.add(files, cfg, game, zip("B.zip", "Content/System/Settings.ini" to "b")) {}.first
        assertNull(Mods.set(files, cfg, game, a, true))
        assertNotNull(Mods.set(files, cfg, game, b, true))   // refused while A has the file
        assertEquals("a", text("Content/System/Settings.ini"))
        Mods.set(files, cfg, game, a, false)
        assertNull(Mods.set(files, cfg, game, b, true))
        assertEquals("b", text("Content/System/Settings.ini"))
        Mods.set(files, cfg, game, b, false)
        assertEquals("original settings", text("Content/System/Settings.ini"))
    }

    @Test fun folderModStartsTheGameInsideIt() {
        val z = zip("Elite.zip", "MOD/System/Game.ini" to "mod settings", "MOD/Classes/Mod.u" to "script")
        val (name, _) = Mods.add(files, cfg, game, z) {}
        assertEquals("MOD", name)
        assertEquals("mod settings", text("MOD/System/Game.ini"))
        assertNull(Mods.workDir(files, cfg, game))
        Mods.set(files, cfg, game, name, true)
        assertEquals("MOD/System", Mods.workDir(files, cfg, game))
        assertEquals("original settings", text("Content/System/Settings.ini"))   // the game itself isn't touched
        Mods.set(files, cfg, game, name, false)
        assertNull(Mods.workDir(files, cfg, game))
        assertNull(Mods.remove(files, cfg, game, name))
        assertFalse(File(game, "MOD").exists())
        assertTrue(Mods.list(files, cfg, game).isEmpty())
    }

    @Test fun folderModPutInByHandIsListed() {
        File(game, "Hand/System").mkdirs(); File(game, "Hand/System/Game.ini").writeText("x")
        assertEquals("Hand", Mods.list(files, cfg, game).single().name)
    }

    @Test fun removingAnOnFileModPutsOriginalsBack() {
        val (name, _) = Mods.add(files, cfg, game, zip("R.zip", "Content/System/Settings.ini" to "r")) {}
        Mods.set(files, cfg, game, name, true)
        assertNull(Mods.remove(files, cfg, game, name))
        assertEquals("original settings", text("Content/System/Settings.ini"))
        assertTrue(Mods.list(files, cfg, game).isEmpty())
    }

    @Test fun refusesTheGameFolderItself() {
        val r = runCatching { Mods.add(files, cfg, game, game) {} }
        assertTrue(r.exceptionOrNull() is Mods.Failed)
        assertEquals("engine", text("Content/System/Core.dll"))
    }

    @Test fun nameFromNexusFileName() {
        assertEquals("MRS - Main Game", Mods.nameFrom("MRS_-_Main_Game-8-1-1-0-1761483254.7z"))
    }
}
