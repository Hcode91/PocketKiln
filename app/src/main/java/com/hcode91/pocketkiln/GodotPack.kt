package com.hcode91.pocketkiln

import java.io.File
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * A Godot game's data pack (.pck), which an exported game keeps at the end of its exe: [version] reads which Godot
 * made it. Godot opens such an exe as its main pack directly, so nothing needs taking out.
 */
object GodotPack {
    private const val MAGIC = 0x43504447   // "GDPC"

    /** "major.minor.patch" of the Godot that made the pack in [file] (a .pck, or an exe with one at its end), or null. */
    fun version(file: File): String? = runCatching {
        RandomAccessFile(file, "r").use { f ->
            fun ints(at: Long, n: Int): ByteBuffer {
                val b = ByteArray(n)
                f.seek(at); f.readFully(b)
                return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN)
            }
            var start = 0L
            if (ints(0, 4).int != MAGIC) {
                // embedded: the file ends with the pack's size and the magic
                val tail = ints(f.length() - 12, 12)
                val size = tail.long
                if (tail.int != MAGIC) return null
                start = f.length() - 12 - size
            }
            val h = ints(start, 20)
            if (h.int != MAGIC) return null
            h.int   // pack format
            "${h.int}.${h.int}.${h.int}"
        }
    }.getOrNull()

    /** Whether the pack in [file] is from Godot [wanted] ("4.7": any 4.7.x). */
    fun madeWith(file: File, wanted: String): Boolean {
        val v = version(file) ?: return false
        return v == wanted || v.startsWith("$wanted.")
    }
}
