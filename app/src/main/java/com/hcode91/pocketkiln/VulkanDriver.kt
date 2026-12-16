// PocketKiln - custom Vulkan drivers for the DXVK renderer: Turnip builds (such as PocketTurnip) and Qualcomm's own
// Adreno drivers, in the package format emulators use (a .zip with meta.json, the driver .so and any libraries it needs),
// or a bare .so. Each is kept in its own folder in the app's files; a game's page picks one, or the phone's own driver.
// The game process loads the chosen one under the system's Vulkan loader with libadrenotools (k64_dxvk.cpp).
// SPDX-License-Identifier: MIT
package com.hcode91.pocketkiln

import android.content.Context
import android.net.Uri
import org.json.JSONObject
import java.io.File
import java.util.zip.ZipInputStream

object VulkanDriver {
    /** One installed driver: its folder, the .so to load in it, and what its package calls it. */
    data class Driver(val id: String, val dir: File, val library: String, val name: String, val version: String) {
        val label: String get() = if (version.isNotEmpty() && !name.contains(version)) "$name ($version)" else name
    }

    private fun root(ctx: Context) = File(ctx.filesDir, "vulkan_drivers")

    /** The drivers added, oldest first. */
    fun list(ctx: Context): List<Driver> {
        migrate(ctx)
        return root(ctx).listFiles { f -> f.isDirectory }?.sortedBy { it.lastModified() }?.mapNotNull { read(it) } ?: emptyList()
    }

    fun find(ctx: Context, id: String): Driver? = list(ctx).firstOrNull { it.id == id }

    fun remove(ctx: Context, id: String) { File(root(ctx), id).deleteRecursively() }

    private fun read(dir: File): Driver? {
        val meta = File(dir, "meta.json").takeIf { it.isFile }?.let { runCatching { JSONObject(it.readText()) }.getOrNull() }
        val sos = dir.listFiles { f -> f.name.endsWith(".so") }?.map { it.name } ?: return null
        if (sos.isEmpty()) return null
        val lib = meta?.optString("libraryName")?.takeIf { it in sos } ?: mainLibrary(sos)
        val name = meta?.optString("name")?.takeIf { it.isNotBlank() } ?: lib
        val version = meta?.optString("driverVersion")?.takeIf { it.isNotBlank() } ?: meta?.optString("packageVersion") ?: ""
        return Driver(dir.name, dir, lib, name, version)
    }

    /** Without meta.json, the driver among the .so files: Vulkan HAL names first (vulkan.*.so), then Turnip's. */
    private fun mainLibrary(sos: List<String>): String =
        sos.firstOrNull { it.startsWith("vulkan.") } ?: sos.firstOrNull { it.contains("freedreno") || it.contains("turnip") }
            ?: sos.firstOrNull { it.contains("vulkan") } ?: sos.first()

    /** The one driver of PocketKiln 0.18's single-driver setting, moved into its own folder. */
    private fun migrate(ctx: Context) {
        val old = File(ctx.filesDir, "vulkan_driver")
        if (!old.isDirectory) return
        old.listFiles { f -> f.name.endsWith(".so") }?.firstOrNull()?.let { so ->
            val dst = File(root(ctx), so.name.removeSuffix(".so")).apply { mkdirs() }
            so.copyTo(File(dst, so.name), overwrite = true)
        }
        old.deleteRecursively()
    }

    private fun folderName(ctx: Context, want: String): String {
        val base = want.replace(Regex("[^A-Za-z0-9._ -]"), "_").trim().ifEmpty { "driver" }.take(60)
        var n = base
        var i = 2
        while (File(root(ctx), n).exists()) n = "$base ${i++}"
        return n
    }

    /** Adds the driver in a .so, or a driver package (.zip: meta.json and every .so in it, wherever they are in the zip). */
    fun install(ctx: Context, uri: Uri): Driver {
        migrate(ctx)
        val tmp = File(ctx.cacheDir, "driver.tmp").apply { delete() }
        ctx.contentResolver.openInputStream(uri)?.use { inp -> tmp.outputStream().use { inp.copyTo(it) } }
            ?: throw IllegalStateException("couldn't open the file")
        val shown = ctx.contentResolver.query(uri, arrayOf(android.provider.OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(0) else null
        } ?: "driver"
        val work = File(root(ctx), ".adding").apply { deleteRecursively(); mkdirs() }
        try {
            val head = tmp.inputStream().use { s -> ByteArray(4).also { s.read(it) } }
            if (head[0] == 0x7f.toByte() && head[1] == 'E'.code.toByte() && head[2] == 'L'.code.toByte() && head[3] == 'F'.code.toByte()) {
                val so = File(shown).name.takeIf { it.endsWith(".so") } ?: "libvulkan_custom.so"
                tmp.copyTo(File(work, so), overwrite = true)
            } else if (head[0] == 'P'.code.toByte() && head[1] == 'K'.code.toByte()) {
                ZipInputStream(tmp.inputStream().buffered()).use { z ->
                    while (true) {
                        val e = z.nextEntry ?: break
                        val n = File(e.name).name
                        if (!e.isDirectory && (n.endsWith(".so") || n == "meta.json")) File(work, n).outputStream().use { z.copyTo(it) }
                    }
                }
                if (work.listFiles { f -> f.name.endsWith(".so") }.isNullOrEmpty()) throw IllegalStateException("there's no .so file in that .zip")
            } else {
                throw IllegalStateException("that isn't a .so or a .zip")
            }
            val found = read(work) ?: throw IllegalStateException("there's no driver in it")
            val dst = File(root(ctx), folderName(ctx, if (found.name != found.library) found.name else File(shown).nameWithoutExtension))
            if (!work.renameTo(dst)) throw IllegalStateException("couldn't keep it")
            dst.setLastModified(System.currentTimeMillis())
            return read(dst)!!
        } finally {
            tmp.delete()
            work.deleteRecursively()
        }
    }

    /** The driver a game uses: its page's choice ("" for the phone's own), else the first one added. */
    fun forGame(ctx: Context, prefs: android.content.SharedPreferences, gameId: String): Driver? {
        val all = list(ctx)
        val pick = prefs.getString("vkdrv_$gameId", null)
        if (pick != null) return all.firstOrNull { it.id == pick }
        if (!prefs.getBoolean("vkdriver_$gameId", true)) return null   // 0.18's on/off switch
        return all.firstOrNull()
    }
}
