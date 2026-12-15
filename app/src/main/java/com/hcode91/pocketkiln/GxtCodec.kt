package com.hcode91.pocketkiln

/**
 * The PS Vita's texture data, both ways: its swizzled ("Morton order") layout, and the formats Vita games keep
 * their textures in (BC1, BC2, BC3 and 8-bit RGBA). Pixels are ARGB ints, as Android's Bitmap uses.
 * Decoding matches the Vita player's (vita/runtime, Vita3K's resolve_z_order_compressed_image); encoding makes
 * data of exactly the same size and layout, so a texture can be put back in its place in the game's file.
 * Plain Kotlin (no Android), so it can be tested on a computer.
 */
object GxtCodec {
    const val UBC1 = 0x85000000.toInt()
    const val UBC2 = 0x86000000.toInt()
    const val UBC3 = 0x87000000.toInt()
    const val U8U8U8U8 = 0x0C000000
    private const val BASE_MASK = 0x9F000000.toInt()

    fun base(format: Int) = format and BASE_MASK
    private fun swizzleBits(format: Int) = (format ushr 12) and 7
    fun supported(format: Int, type: Int): Boolean {
        val b = base(format)
        val layoutOk = type == 0 || type == 0x60000000   // swizzled or linear
        return layoutOk && (b == UBC1 || b == UBC2 || b == UBC3 || (b == U8U8U8U8 && swizzleBits(format) <= 1))
    }

    private fun blockBytes(format: Int) = if (base(format) == UBC1) 8 else 16
    private fun compressed(format: Int) = base(format) != U8U8U8U8

    /** bytes of one mip level */
    fun levelSize(format: Int, w: Int, h: Int): Int =
        if (compressed(format)) maxOf(1, (w + 3) / 4) * maxOf(1, (h + 3) / 4) * blockBytes(format) else w * h * 4

    /** bytes of the whole chain of mip levels */
    fun chainSize(format: Int, w: Int, h: Int, mips: Int): Int {
        var n = 0
        for (i in 0 until maxOf(1, mips)) n += levelSize(format, maxOf(1, w shr i), maxOf(1, h shr i))
        return n
    }

    // ---------------------------------------------------------------- the swizzled layout
    private fun compact(v: Int): Int {
        var x = v and 0x55555555
        x = (x xor (x ushr 1)) and 0x33333333
        x = (x xor (x ushr 2)) and 0x0f0f0f0f
        x = (x xor (x ushr 4)) and 0x00ff00ff
        x = (x xor (x ushr 8)) and 0x0000ffff
        return x
    }
    private fun bitWidth(v: Int) = 32 - Integer.numberOfLeadingZeros(v)

    /** for each element in stored (swizzled) order, its index in row order, for a w x h grid of elements */
    private fun order(w: Int, h: Int): IntArray {
        val mn = minOf(w, h)
        val k = bitWidth(mn) - 1
        return IntArray(w * h) { i ->
            var x = compact(i ushr 1) and (mn - 1)
            var y = compact(i) and (mn - 1)
            val upper = (i ushr (2 * k)) shl k
            if (w >= h) x = x or upper else y = y or upper
            y * w + x
        }
    }
    private fun isPow2(v: Int) = v > 0 && (v and (v - 1)) == 0

    /** swizzled elements (size bytes each, w x h of them) to row order, or back */
    private fun reorder(src: ByteArray, srcOff: Int, w: Int, h: Int, size: Int, toLinear: Boolean): ByteArray {
        val out = ByteArray(w * h * size)
        if (!isPow2(w) || !isPow2(h)) { System.arraycopy(src, srcOff, out, 0, minOf(out.size, src.size - srcOff)); return out }
        val ord = order(w, h)
        for (i in ord.indices) {
            if (toLinear) System.arraycopy(src, srcOff + i * size, out, ord[i] * size, size)
            else System.arraycopy(src, srcOff + ord[i] * size, out, i * size, size)
        }
        return out
    }

    // ---------------------------------------------------------------- decoding
    private fun c565(c: Int): IntArray = intArrayOf(((c shr 11) and 31) * 255 / 31, ((c shr 5) and 63) * 255 / 63, (c and 31) * 255 / 31)
    private fun argb(a: Int, r: Int, g: Int, b: Int) = (a shl 24) or (r shl 16) or (g shl 8) or b
    private fun u16(d: ByteArray, o: Int) = (d[o].toInt() and 255) or ((d[o + 1].toInt() and 255) shl 8)
    private fun u32(d: ByteArray, o: Int) = u16(d, o) or (u16(d, o + 2) shl 16)

    /** the colour part of a BC block: its 16 pixels (alpha 255, or 0 for BC1's transparent entry) */
    private fun colorBlock(d: ByteArray, o: Int, bc1: Boolean, out: IntArray) {
        val c0 = u16(d, o); val c1 = u16(d, o + 2); val idx = u32(d, o + 4)
        val p0 = c565(c0); val p1 = c565(c1)
        val pal = IntArray(4)
        pal[0] = argb(255, p0[0], p0[1], p0[2]); pal[1] = argb(255, p1[0], p1[1], p1[2])
        if (c0 > c1 || !bc1) {
            pal[2] = argb(255, (2 * p0[0] + p1[0]) / 3, (2 * p0[1] + p1[1]) / 3, (2 * p0[2] + p1[2]) / 3)
            pal[3] = argb(255, (p0[0] + 2 * p1[0]) / 3, (p0[1] + 2 * p1[1]) / 3, (p0[2] + 2 * p1[2]) / 3)
        } else {
            pal[2] = argb(255, (p0[0] + p1[0]) / 2, (p0[1] + p1[1]) / 2, (p0[2] + p1[2]) / 2)
            pal[3] = 0
        }
        for (j in 0 until 16) out[j] = pal[(idx ushr (2 * j)) and 3]
    }
    private fun alphaBlock3(d: ByteArray, o: Int, out: IntArray) {
        val a0 = d[o].toInt() and 255; val a1 = d[o + 1].toInt() and 255
        var bits = 0L
        for (k in 0 until 6) bits = bits or ((d[o + 2 + k].toLong() and 255) shl (8 * k))
        val pal = IntArray(8)
        pal[0] = a0; pal[1] = a1
        if (a0 > a1) for (i in 0 until 6) pal[2 + i] = ((6 - i) * a0 + (1 + i) * a1) / 7
        else { for (i in 0 until 4) pal[2 + i] = ((4 - i) * a0 + (1 + i) * a1) / 5; pal[6] = 0; pal[7] = 255 }
        for (j in 0 until 16) out[j] = (out[j] and 0x00ffffff) or (pal[((bits ushr (3 * j)) and 7).toInt()] shl 24)
    }
    private fun alphaBlock2(d: ByteArray, o: Int, out: IntArray) {
        for (j in 0 until 16) {
            val a = ((d[o + j / 2].toInt() and 255) ushr ((j and 1) * 4)) and 15
            out[j] = (out[j] and 0x00ffffff) or ((a * 17) shl 24)
        }
    }

    /** mip 0 of a texture's data (from its start) as w x h ARGB pixels */
    fun decode(data: ByteArray, off: Int, format: Int, type: Int, w: Int, h: Int): IntArray {
        val px = IntArray(w * h)
        if (!compressed(format)) {
            val lin = if (type == 0) reorder(data, off, w, h, 4, true) else data.copyOfRange(off, off + w * h * 4)
            val argbOrder = swizzleBits(format) == 1   // bytes B, G, R, A
            for (i in 0 until w * h) {
                val b0 = lin[i * 4].toInt() and 255; val b1 = lin[i * 4 + 1].toInt() and 255
                val b2 = lin[i * 4 + 2].toInt() and 255; val b3 = lin[i * 4 + 3].toInt() and 255
                px[i] = if (argbOrder) argb(b3, b2, b1, b0) else argb(b3, b0, b1, b2)
            }
            return px
        }
        val bs = blockBytes(format)
        val bx = maxOf(1, (w + 3) / 4); val by = maxOf(1, (h + 3) / 4)
        val lin = if (type == 0) reorder(data, off, bx, by, bs, true) else data.copyOfRange(off, off + bx * by * bs)
        val blk = IntArray(16)
        val b = base(format)
        for (j in 0 until by) for (i in 0 until bx) {
            val o = (j * bx + i) * bs
            when (b) {
                UBC1 -> colorBlock(lin, o, true, blk)
                UBC2 -> { colorBlock(lin, o + 8, false, blk); alphaBlock2(lin, o, blk) }
                else -> { colorBlock(lin, o + 8, false, blk); alphaBlock3(lin, o, blk) }
            }
            for (p in 0 until 16) {
                val x = i * 4 + p % 4; val y = j * 4 + p / 4
                if (x < w && y < h) px[y * w + x] = blk[p]
            }
        }
        return px
    }

    // ---------------------------------------------------------------- encoding
    private fun to565(r: Int, g: Int, b: Int) = ((r * 31 + 127) / 255 shl 11) or ((g * 63 + 127) / 255 shl 5) or ((b * 31 + 127) / 255)

    /** the colour part of a BC block (8 bytes at o): endpoints along the colours' main axis, nearest palette entries */
    private fun encodeColor(px: IntArray, out: ByteArray, o: Int, bc1: Boolean) {
        val transparent = bc1 && px.any { (it ushr 24) < 128 }
        val use = px.filter { !transparent || (it ushr 24) >= 128 }.ifEmpty { px.toList() }
        // mean and main axis (a few rounds of power iteration on the covariance)
        var mr = 0.0; var mg = 0.0; var mb = 0.0
        for (c in use) { mr += (c shr 16) and 255; mg += (c shr 8) and 255; mb += c and 255 }
        mr /= use.size; mg /= use.size; mb /= use.size
        var crr = 0.0; var crg = 0.0; var crb = 0.0; var cgg = 0.0; var cgb = 0.0; var cbb = 0.0
        for (c in use) {
            val r = ((c shr 16) and 255) - mr; val g = ((c shr 8) and 255) - mg; val b = (c and 255) - mb
            crr += r * r; crg += r * g; crb += r * b; cgg += g * g; cgb += g * b; cbb += b * b
        }
        var ax = 1.0; var ay = 1.0; var az = 1.0
        for (it in 0 until 8) {
            val nx = crr * ax + crg * ay + crb * az; val ny = crg * ax + cgg * ay + cgb * az; val nz = crb * ax + cgb * ay + cbb * az
            val len = Math.sqrt(nx * nx + ny * ny + nz * nz)
            if (len < 1e-9) break
            ax = nx / len; ay = ny / len; az = nz / len
        }
        var lo = Double.MAX_VALUE; var hi = -Double.MAX_VALUE
        for (c in use) {
            val t = (((c shr 16) and 255) - mr) * ax + (((c shr 8) and 255) - mg) * ay + ((c and 255) - mb) * az
            if (t < lo) lo = t; if (t > hi) hi = t
        }
        fun clamp(v: Double) = maxOf(0, minOf(255, Math.round(v).toInt()))
        var c0 = to565(clamp(mr + ax * hi), clamp(mg + ay * hi), clamp(mb + az * hi))
        var c1 = to565(clamp(mr + ax * lo), clamp(mg + ay * lo), clamp(mb + az * lo))
        // four colours (c0 > c1) unless BC1 needs its transparent entry (c0 <= c1)
        if (transparent) { if (c0 > c1) { val t = c0; c0 = c1; c1 = t } }
        else { if (c0 < c1) { val t = c0; c0 = c1; c1 = t } }
        if (!transparent && c0 == c1) {   // one colour: indices all 0
            out[o] = c0.toByte(); out[o + 1] = (c0 shr 8).toByte(); out[o + 2] = c1.toByte(); out[o + 3] = (c1 shr 8).toByte()
            for (k in 4 until 8) out[o + k] = 0
            return
        }
        val p0 = c565(c0); val p1 = c565(c1)
        val pal = Array(4) { IntArray(3) }
        pal[0] = p0; pal[1] = p1
        val four = !transparent
        if (four) {
            pal[2] = IntArray(3) { (2 * p0[it] + p1[it]) / 3 }; pal[3] = IntArray(3) { (p0[it] + 2 * p1[it]) / 3 }
        } else {
            pal[2] = IntArray(3) { (p0[it] + p1[it]) / 2 }
        }
        var idx = 0
        for (j in 0 until 16) {
            val c = px[j]
            val sel = if (transparent && (c ushr 24) < 128) 3 else {
                val r = (c shr 16) and 255; val g = (c shr 8) and 255; val b = c and 255
                var best = 0; var bd = Int.MAX_VALUE
                for (k in 0 until (if (four) 4 else 3)) {
                    val dr = r - pal[k][0]; val dg = g - pal[k][1]; val db = b - pal[k][2]
                    val dd = dr * dr + dg * dg + db * db
                    if (dd < bd) { bd = dd; best = k }
                }
                best
            }
            idx = idx or (sel shl (2 * j))
        }
        out[o] = c0.toByte(); out[o + 1] = (c0 shr 8).toByte(); out[o + 2] = c1.toByte(); out[o + 3] = (c1 shr 8).toByte()
        for (k in 0 until 4) out[o + 4 + k] = (idx ushr (8 * k)).toByte()
    }
    private fun encodeAlpha3(px: IntArray, out: ByteArray, o: Int) {
        var a0 = 0; var a1 = 255
        for (c in px) { val a = c ushr 24; if (a > a0) a0 = a; if (a < a1) a1 = a }
        out[o] = a0.toByte(); out[o + 1] = a1.toByte()
        var bits = 0L
        if (a0 > a1) {
            val pal = IntArray(8)
            pal[0] = a0; pal[1] = a1
            for (i in 0 until 6) pal[2 + i] = ((6 - i) * a0 + (1 + i) * a1) / 7
            for (j in 0 until 16) {
                val a = px[j] ushr 24
                var best = 0; var bd = Int.MAX_VALUE
                for (k in 0 until 8) { val dd = Math.abs(a - pal[k]); if (dd < bd) { bd = dd; best = k } }
                bits = bits or (best.toLong() shl (3 * j))
            }
        }
        for (k in 0 until 6) out[o + 2 + k] = (bits ushr (8 * k)).toByte()
    }
    private fun encodeAlpha2(px: IntArray, out: ByteArray, o: Int) {
        for (k in 0 until 8) out[o + k] = 0
        for (j in 0 until 16) {
            val a = ((px[j] ushr 24) * 15 + 127) / 255
            out[o + j / 2] = (out[o + j / 2].toInt() or (a shl ((j and 1) * 4))).toByte()
        }
    }

    /** a mip level's pixels (w x h ARGB) to data in the format and layout */
    private fun encodeLevel(px: IntArray, w: Int, h: Int, format: Int, type: Int): ByteArray {
        if (!compressed(format)) {
            val lin = ByteArray(w * h * 4)
            val argbOrder = swizzleBits(format) == 1
            for (i in 0 until w * h) {
                val c = px[i]; val a = c ushr 24; val r = (c shr 16) and 255; val g = (c shr 8) and 255; val b = c and 255
                if (argbOrder) { lin[i * 4] = b.toByte(); lin[i * 4 + 1] = g.toByte(); lin[i * 4 + 2] = r.toByte(); lin[i * 4 + 3] = a.toByte() }
                else { lin[i * 4] = r.toByte(); lin[i * 4 + 1] = g.toByte(); lin[i * 4 + 2] = b.toByte(); lin[i * 4 + 3] = a.toByte() }
            }
            return if (type == 0) reorder(lin, 0, w, h, 4, false) else lin
        }
        val bs = blockBytes(format)
        val bx = maxOf(1, (w + 3) / 4); val by = maxOf(1, (h + 3) / 4)
        val lin = ByteArray(bx * by * bs)
        val blk = IntArray(16)
        val b = base(format)
        for (j in 0 until by) for (i in 0 until bx) {
            for (p in 0 until 16) {   // (past the edge: the nearest pixel)
                val x = minOf(i * 4 + p % 4, w - 1); val y = minOf(j * 4 + p / 4, h - 1)
                blk[p] = px[y * w + x]
            }
            val o = (j * bx + i) * bs
            when (b) {
                UBC1 -> encodeColor(blk, lin, o, true)
                UBC2 -> { encodeAlpha2(blk, lin, o); encodeColor(blk, lin, o + 8, false) }
                else -> { encodeAlpha3(blk, lin, o); encodeColor(blk, lin, o + 8, false) }
            }
        }
        return if (type == 0) reorder(lin, 0, bx, by, bs, false) else lin
    }

    /** half size, each pixel the average of the 2 x 2 it covers */
    private fun halve(px: IntArray, w: Int, h: Int): IntArray {
        val nw = maxOf(1, w / 2); val nh = maxOf(1, h / 2)
        return IntArray(nw * nh) { i ->
            val x = (i % nw) * 2; val y = (i / nw) * 2
            var a = 0; var r = 0; var g = 0; var b = 0; var n = 0
            for (dy in 0..1) for (dx in 0..1) {
                val sx = minOf(x + dx, w - 1); val sy = minOf(y + dy, h - 1)
                val c = px[sy * w + sx]
                a += c ushr 24; r += (c shr 16) and 255; g += (c shr 8) and 255; b += c and 255; n++
            }
            argb((a + n / 2) / n, (r + n / 2) / n, (g + n / 2) / n, (b + n / 2) / n)
        }
    }

    /** w x h ARGB pixels to the whole texture: every mip level, in the format and layout, back to back */
    fun encode(px: IntArray, format: Int, type: Int, w: Int, h: Int, mips: Int): ByteArray {
        val out = java.io.ByteArrayOutputStream(chainSize(format, w, h, mips))
        var cur = px; var cw = w; var ch = h
        for (i in 0 until maxOf(1, mips)) {
            out.write(encodeLevel(cur, cw, ch, format, type))
            if (i + 1 < mips) { cur = halve(cur, cw, ch); cw = maxOf(1, cw / 2); ch = maxOf(1, ch / 2) }
        }
        return out.toByteArray()
    }
}
