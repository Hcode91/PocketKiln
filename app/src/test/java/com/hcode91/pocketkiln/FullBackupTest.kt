package com.hcode91.pocketkiln

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

class FullBackupTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun File.put(rel: String, text: String, time: Long = 1_700_000_000_000L) =
        File(this, rel).apply { parentFile!!.mkdirs(); writeText(text); setLastModified(time) }

    private fun phone(name: String) = tmp.newFolder(name).let { FullBackup.Dirs(File(it, "files").apply { mkdirs() }, File(it, "shared_prefs").apply { mkdirs() }) }

    private fun oldPhone() = phone("old").also { d ->
        d.files.put("games/sadx-steam/libkiln_game.so", "ELF ".repeat(50_000))
        d.files.put("games/sadx-steam/build.json", "{}", 1_700_000_100_000L)
        d.files.put("games/sadx-steam/save/SONIC/one.sav", "emeralds")
        d.files.put("games/sadx-steam/save/shadercache/0123.bin", "adreno 740")
        d.files.put("games/sadx-steam/dxvk_cache/a.dxvk-cache", "states")
        d.files.put("games/gow/converted.jar", "dex").setReadOnly()
        d.files.put("games/.import/half", "half")
        d.files.put("build/sadx-steam/obj/a.o", "object")
        d.files.put("covers/sadx-steam.jpg", "cover")
        d.files.put("controls/tab\tand\nline\\n.json", "odd name")
        d.files.put("relic/signing/key.p12", "key")
        d.files.put("relic/logs/log.txt", "log")
        d.files.put("logs/run.txt", "log")
        d.files.put("running_game", "sadx-steam\n123\n")
        File(d.files, "games/sadx-steam/save/empty").mkdirs()
        d.prefs.put("library.xml", "<map><string name=\"path_sadx-steam\">/storage/emulated/0/SADX</string></map>")
        d.prefs.put("steam.xml", "locked to the phone")
        d.prefs.put("WebViewChromiumPrefs.xml", "browser")
    }

    private fun newPhone() = phone("new").also { d ->
        d.files.put("games/psf/libkiln_game.so", "other game")
        d.files.put("games/sadx-steam/save/SONIC/one.sav", "just started")
        d.files.put("logs/run.txt", "new phone's log")
        d.prefs.put("library.xml", "new phone")
        d.prefs.put("steam.xml", "new phone's sign-in")
    }

    private fun tree(root: File): Map<String, String> = root.walkTopDown().filter { it.isFile }
        .associate { it.relativeTo(root).invariantSeparatorsPath to it.readText() }
    private fun all(d: FullBackup.Dirs) = tree(d.files).mapKeys { "files/" + it.key } + tree(d.prefs).mapKeys { "prefs/" + it.key }

    private fun zip(d: FullBackup.Dirs, parts: Boolean = false) =
        ByteArrayOutputStream().also { FullBackup.write(d, it, JSONObject().put("phone", "S23"), parts) }.toByteArray()

    private fun fails(about: String, go: () -> Unit) {
        try { go() } catch (e: FullBackup.Failed) { assertTrue(e.message, e.message!!.contains(about)); return }
        fail("should have failed: $about")
    }

    @Test fun leavesOutWhatBelongsToThePhone() {
        val names = ArrayList<String>()
        ZipInputStream(ByteArrayInputStream(zip(oldPhone()))).use { z -> while (true) names.add((z.nextEntry ?: break).name) }
        assertTrue("files/games/sadx-steam/libkiln_game.so" in names)
        assertTrue("files/games/sadx-steam/dxvk_cache/a.dxvk-cache" in names)
        assertTrue("files/relic/signing/key.p12" in names)
        assertTrue("prefs/library.xml" in names)
        for (bad in listOf("steam.xml", "WebView", "running_game", "logs/", ".import", "shadercache", "files/build/"))
            assertFalse(bad, names.any { bad in it })
    }

    @Test fun movesEverythingAndUndoes() {
        val old = oldPhone()
        val new = newPhone()
        val had = all(new)
        val root = tmp.newFolder("nobackup")
        val staged = File(root, "restore")
        val before = File(root, "before")
        val info = FullBackup.read(ByteArrayInputStream(zip(old, parts = true)), staged)
        assertEquals("S23", info.getString("phone"))
        assertEquals(had, all(new))   // nothing touched yet
        assertFalse(FullBackup.apply(staged, before, new) { it.deleteRecursively() })
        FullBackup.markReady(staged)
        assertTrue(FullBackup.apply(staged, before, new) { it.deleteRecursively() })
        assertEquals("emeralds", File(new.files, "games/sadx-steam/save/SONIC/one.sav").readText())
        assertEquals("object", File(new.files, "build/sadx-steam/obj/a.o").readText())
        assertEquals("odd name", File(new.files, "controls/tab\tand\nline\\n.json").readText())
        assertTrue(File(new.files, "games/sadx-steam/save/empty").isDirectory)
        assertFalse(File(new.files, "games/psf").exists())
        // how builds are told to be finished, and what Android asks of a converted Java game
        assertEquals(1_700_000_100_000L, File(new.files, "games/sadx-steam/build.json").lastModified())
        assertEquals(0, (File(new.files, "games/gow/converted.jar").toPath().let { java.nio.file.Files.getPosixFilePermissions(it) }
            .count { it.name.endsWith("_WRITE") }))
        // the phone's own things stayed
        assertEquals("new phone's sign-in", File(new.prefs, "steam.xml").readText())
        assertEquals("new phone's log", File(new.files, "logs/run.txt").readText())
        assertFalse(staged.exists())
        // and back
        val moved = all(new)
        assertTrue(before.renameTo(staged))
        FullBackup.markReady(staged, undo = true)
        assertTrue(FullBackup.apply(staged, before, new) { it.deleteRecursively() })
        assertEquals(had, all(new))
        // and forward again
        assertTrue(before.renameTo(staged))
        FullBackup.markReady(staged, undo = true)
        assertTrue(FullBackup.apply(staged, before, new) { it.deleteRecursively() })
        assertEquals(moved, all(new))
    }

    /** The phone dying (an Error, which nothing catches) before each rename in turn: the next start finishes the job. */
    @Test fun carriesOnAfterStoppingAnywhere() {
        val z = zip(oldPhone())
        var stopAt = 0
        var want: Map<String, String>? = null
        while (true) {
            val root = tmp.newFolder("run$stopAt")
            val d = FullBackup.Dirs(File(root, "files").apply { mkdirs() }, File(root, "shared_prefs").apply { mkdirs() })
            d.files.put("games/psf/libkiln_game.so", "other game")
            d.files.put("tried/x.json", "{}")
            d.prefs.put("library.xml", "new phone")
            d.prefs.put("library.xml.bak", "new phone, good copy")
            val staged = File(root, "restore")
            val before = File(root, "before")
            FullBackup.read(ByteArrayInputStream(z), staged)
            FullBackup.markReady(staged)
            var n = 0
            val died = try {
                FullBackup.apply(staged, before, d, { if (n++ == stopAt) throw Error("died") }) { it.deleteRecursively() }
                false
            } catch (e: Error) { true }
            if (died) assertTrue(FullBackup.apply(staged, before, d) { it.deleteRecursively() })
            want = want ?: all(d)
            assertEquals("stopped at $stopAt", want, all(d))
            assertEquals("emeralds", File(d.files, "games/sadx-steam/save/SONIC/one.sav").readText())
            assertEquals("other game", File(before, "files/games/psf/libkiln_game.so").readText())
            assertEquals("new phone, good copy", File(before, "prefs/library.xml").readText())
            if (!died) break
            stopAt++
        }
        assertTrue("$stopAt", stopAt > 6)
    }

    @Test fun putsEverythingBackIfAMoveFails() {
        val z = zip(oldPhone())
        for (at in 0..20) {
            val root = tmp.newFolder("fail$at")
            val d = FullBackup.Dirs(File(root, "files").apply { mkdirs() }, File(root, "shared_prefs").apply { mkdirs() })
            d.files.put("games/psf/libkiln_game.so", "other game")
            d.prefs.put("library.xml", "new phone")
            val had = all(d)
            val staged = File(root, "restore")
            val before = File(root, "before")
            FullBackup.read(ByteArrayInputStream(z), staged)
            FullBackup.markReady(staged)
            var n = 0
            val ok = runCatching { FullBackup.apply(staged, before, d, { if (n++ == at) throw FullBackup.Failed("no") }) { it.deleteRecursively() } }
            if (ok.isSuccess) return
            assertEquals("failed at $at", had, all(d))
            assertFalse(FullBackup.isReady(staged))
        }
        fail("never got through")
    }

    @Test fun noticesDamage() {
        val z = zip(oldPhone())
        for (cut in listOf(z.size / 4, z.size / 2, z.size - 3000)) fails("") { FullBackup.read(ByteArrayInputStream(z.copyOf(cut)), null) }
        // each entry whole, but the last ones missing
        val short = ByteArrayOutputStream()
        ZipOutputStream(short).use { o ->
            ZipInputStream(ByteArrayInputStream(z)).use { i ->
                repeat(4) { val e = i.nextEntry!!; o.putNextEntry(ZipEntry(e.name)); i.copyTo(o); o.closeEntry() }
            }
        }
        fails("incomplete") { FullBackup.read(ByteArrayInputStream(short.toByteArray()), null) }
        fails("isn't a full PocketKiln backup") { FullBackup.read(ByteArrayInputStream("hello".toByteArray()), null) }
        fails("free space") { FullBackup.read(ByteArrayInputStream(z), tmp.newFolder("full"), { 1000 }) }
    }

    @Test fun refusesFilesFromOutside() {
        for (path in listOf("files/../../evil", "files/logs/x", "prefs/steam.xml", "prefs/a/b.xml", "other/x", "files//x")) {
            val b = ByteArrayOutputStream()
            ZipOutputStream(b).use { o ->
                fun put(n: String, t: String) { o.putNextEntry(ZipEntry(n)); o.write(t.toByteArray()); o.closeEntry() }
                put(FullBackup.INFO, "{\"format\":1}")
                put("pocketkiln-files.txt", "f\t1\t0\t$path\n")
                put(path, "x")
            }
            fails("doesn't belong") { FullBackup.read(ByteArrayInputStream(b.toByteArray()), tmp.newFolder()) }
        }
    }
}
