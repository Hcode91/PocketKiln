package com.hcode91.pocketkiln

import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.util.zip.ZipFile

/**
 * A desktop HTML5 game in Construct 3's Windows package (WebView2): a small .exe with package.json and the game itself,
 * a website, in "www" beside it. The website is copied into the app, from the .zip the game is downloaded as or from
 * its unpacked folder; the .exe isn't needed.
 */
object WebPackage {
    /** What package.json calls the game ("" when it can't be read): the same in every version of it. */
    fun nameIn(packageJson: String): String = runCatching { JSONObject(packageJson).optString("name") }.getOrDefault("")

    /** The place of the game among [paths] ("Windows 64-Bit/x64/", "" at the top), or null: package.json beside www/index.html. */
    fun rootIn(paths: Collection<String>): String? {
        val all = paths.map { it.replace('\\', '/') }.toSet()
        return all.filter { it == "www/index.html" || it.endsWith("/www/index.html") }.map { it.removeSuffix("www/index.html") }
            .filter { it + "package.json" in all }.minByOrNull { it.length }
    }

    /** The game's name in a .zip, or null when it isn't one of these. */
    fun nameOf(zip: File): String? = ZipFile(zip).use { z ->
        val root = rootIn(z.entries().toList().map { it.name }) ?: return null
        val e = z.entries().toList().first { it.name.replace('\\', '/') == root + "package.json" }
        nameIn(z.getInputStream(e).use { it.readBytes().toString(Charsets.UTF_8) })
    }

    /** Copies the website out of a .zip into [out] (which then has index.html in it). */
    fun unpack(zip: File, out: File) = ZipFile(zip).use { z ->
        val entries = z.entries().toList()
        val www = (rootIn(entries.map { it.name }) ?: throw IOException("there's no game in it (www/index.html)")) + "www/"
        for (e in entries) {
            val name = e.name.replace('\\', '/')
            if (e.isDirectory || !name.startsWith(www)) continue
            z.getInputStream(e).use { put(out, name.removePrefix(www), it) }
        }
    }

    /** Writes one of the website's files, only ever inside [out]. */
    fun put(out: File, name: String, from: InputStream) {
        val f = File(out, name)
        if (!f.canonicalPath.startsWith(out.canonicalPath + File.separator)) throw IOException("a file in it points outside the game: $name")
        f.parentFile?.mkdirs()
        f.outputStream().use { from.copyTo(it) }
    }
}
