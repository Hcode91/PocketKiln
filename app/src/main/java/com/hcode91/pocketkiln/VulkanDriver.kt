// PocketKiln - a custom Vulkan driver for the DXVK renderer (a Turnip build such as PocketTurnip): one .so, added
// from a file (the .so itself, or a .zip with it, as driver packages for other apps come), kept in the app's files.
// The game process passes its path to DXVK (DXVK_KILN_VULKAN), which uses it directly instead of the system driver.
// SPDX-License-Identifier: MIT
package com.hcode91.pocketkiln

import android.content.Context
import android.net.Uri
import java.io.File
import java.util.zip.ZipInputStream

object VulkanDriver {
    private fun dir(ctx: Context) = File(ctx.filesDir, "vulkan_driver")

    /** The driver added, if there is one. */
    fun installed(ctx: Context): File? = dir(ctx).listFiles { f -> f.name.endsWith(".so") }?.firstOrNull()

    fun remove(ctx: Context) { dir(ctx).deleteRecursively() }

    /** Adds the driver in a .so or .zip (its first .so: libvulkan_freedreno.so in Turnip packages). */
    fun install(ctx: Context, uri: Uri): File {
        val tmp = File(ctx.cacheDir, "driver.tmp").apply { delete() }
        ctx.contentResolver.openInputStream(uri)?.use { inp -> tmp.outputStream().use { inp.copyTo(it) } }
            ?: throw IllegalStateException("couldn't open the file")
        try {
            val head = tmp.inputStream().use { s -> ByteArray(4).also { s.read(it) } }
            val out = dir(ctx).apply { deleteRecursively(); mkdirs() }
            if (head[0] == 0x7f.toByte() && head[1] == 'E'.code.toByte() && head[2] == 'L'.code.toByte() && head[3] == 'F'.code.toByte()) {
                val name = ctx.contentResolver.query(uri, arrayOf(android.provider.OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                    if (c.moveToFirst()) c.getString(0) else null
                }?.takeIf { it.endsWith(".so") } ?: "libvulkan_custom.so"
                val dst = File(out, File(name).name)
                tmp.copyTo(dst, overwrite = true)
                return dst
            }
            if (head[0] == 'P'.code.toByte() && head[1] == 'K'.code.toByte()) {
                ZipInputStream(tmp.inputStream().buffered()).use { z ->
                    while (true) {
                        val e = z.nextEntry ?: break
                        val n = File(e.name).name
                        if (!e.isDirectory && n.endsWith(".so")) {
                            val dst = File(out, n)
                            dst.outputStream().use { z.copyTo(it) }
                            return dst
                        }
                    }
                }
                out.deleteRecursively()
                throw IllegalStateException("there's no .so file in that .zip")
            }
            out.deleteRecursively()
            throw IllegalStateException("that isn't a .so or a .zip")
        } finally {
            tmp.delete()
        }
    }
}
