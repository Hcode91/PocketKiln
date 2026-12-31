package com.hcode91.pocketkiln.vr

import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.exp
import kotlin.math.sqrt

class V3(@JvmField var x: Float = 0f, @JvmField var y: Float = 0f, @JvmField var z: Float = 0f) {
    fun set(o: V3): V3 { x = o.x; y = o.y; z = o.z; return this }
    operator fun plus(o: V3) = V3(x + o.x, y + o.y, z + o.z)
    operator fun minus(o: V3) = V3(x - o.x, y - o.y, z - o.z)
    operator fun times(k: Float) = V3(x * k, y * k, z * k)
    fun dot(o: V3) = x * o.x + y * o.y + z * o.z
    fun cross(o: V3) = V3(y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x)
    fun len() = sqrt(dot(this))
    fun norm(): V3 { val l = len(); return if (l < 1e-6f) V3(0f, 1f, 0f) else this * (1 / l) }
    fun copy() = V3(x, y, z)
}

/** The One Euro filter: smooth while still, quick while moving. */
class OneEuro(private val minCut: Float, private val beta: Float) {
    private var x = 0f; private var raw = 0f; private var has = false
    var dx = 0f; private set
    private fun a(cut: Float, dt: Float): Float { val r = 2 * PI.toFloat() * cut * dt; return r / (r + 1) }
    fun reset() { has = false; dx = 0f }
    fun put(v: Float, dt: Float): Float {
        if (!has) { has = true; x = v; raw = v; dx = 0f; return v }
        dx += a(3f, dt) * ((v - raw) / dt - dx); raw = v
        x += a(minCut + beta * abs(dx), dt) * (v - x)
        return x
    }
}

/** One hand as the tracker saw it: 21 points in the camera's picture (pixels) and in metres around the hand's middle. */
class Seen(val px: FloatArray, val world: FloatArray, val right: Boolean)

/**
 * Turns what the camera saw into hands in the room. A hand's distance comes from how big it looks next to its size in
 * metres. The player faces the camera, so the camera's left is the player's right and nearer the camera is further
 * into the room.
 */
class Hand(val right: Boolean) {
    val joints = Array(21) { V3() }      // shown: in the room, metres
    val vel = V3()
    var shown = 0f                       // 0..1, fades when the hand is lost
    var closed = false; var fist = false
    val grip = V3(); val palm = V3()

    internal val cam = V3()              // where it is before the camera, metres
    internal var seenAt = -1e9; internal var camTime = 0.0
    private val fx = OneEuro(1.6f, 1.6f); private val fy = OneEuro(1.6f, 1.6f); private val fz = OneEuro(0.7f, 0.9f)
    private val shape = Array(21) { V3() }
    private val at = V3(); private var placed = false
    internal val speed = V3()

    internal fun active(now: Double) = now - seenAt < 0.45

    internal fun see(c: V3, world: FloatArray, t: Double, now: Double) {
        val fresh = !active(now)
        val dt = (t - camTime).toFloat().coerceIn(0.005f, 0.2f)
        if (fresh) { fx.reset(); fy.reset(); fz.reset(); placed = false }
        cam.x = fx.put(c.x, dt); cam.y = fy.put(c.y, dt); cam.z = fz.put(c.z, dt)
        speed.x = fx.dx; speed.y = fy.dx; speed.z = fz.dx
        var mx = 0f; var my = 0f; var mz = 0f
        for (i in 0 until 21) { mx += world[i * 3]; my += world[i * 3 + 1]; mz += world[i * 3 + 2] }
        val k = if (fresh) 1f else 1 - exp(-dt / 0.045f)
        for (i in 0 until 21) {
            val s = shape[i]
            s.x += (-(world[i * 3] - mx / 21) - s.x) * k
            s.y += (-(world[i * 3 + 1] - my / 21) - s.y) * k
            s.z += ((world[i * 3 + 2] - mz / 21) - s.z) * k
        }
        gesture(fresh)
        camTime = t; seenAt = now
    }

    private fun d(a: Int, b: Int) = (shape[a] - shape[b]).len()
    private fun gesture(fresh: Boolean) {
        val size = (d(0, 5) + d(0, 9) + d(0, 17)) / 3
        val pinch = d(4, 8) / size
        var curl = 0f
        for (tip in intArrayOf(8, 12, 16, 20)) curl += d(tip, 0) / d(tip - 3, 0) / 4     // ~1.9 straight, ~1 or less in a fist
        fist = if (fist && !fresh) curl < 1.45f else curl < 1.25f
        val pinched = if (closed && !fresh) pinch < 0.62f else pinch < 0.36f
        closed = fist || pinched
    }

    internal fun show(now: Double, dt: Float, place: (V3) -> V3, turn: (V3) -> V3) {
        val on = active(now)
        shown = (shown + (if (on) dt / 0.12f else -dt / 0.3f)).coerceIn(0f, 1f)
        if (!on) { closed = false; fist = false; vel.set(V3()); return }
        // the picture is a little old by now: carry on the way the hand was going, not all the way
        val late = (now - camTime).toFloat().coerceIn(0f, 0.09f) * 0.6f
        val want = place(cam + speed * late)
        if (!placed) { at.set(want); placed = true; vel.set(V3()) }
        val was = at.copy()
        at.set(at + (want - at) * (1 - exp(-dt / 0.022f)))
        if (dt > 1e-4f) vel.set(vel + ((at - was) * (1 / dt) - vel) * (1 - exp(-dt / 0.03f)))
        for (i in 0 until 21) joints[i].set(at + turn(shape[i]))
        palm.set((joints[0] + joints[5] + joints[17] + joints[9]) * 0.25f)
        grip.set(if (fist) (joints[5] + joints[9] + joints[13] + joints[17] + joints[8] + joints[12]) * (1 / 6f)
                 else (joints[4] + joints[8]) * 0.5f)
    }
}

class Tracking {
    val left = Hand(false); val right = Hand(true)
    val hands = arrayOf(left, right)
    val lean = V3()                      // how far the head has moved from where it was at the start
    var ready = false; private set       // the middle is known
    var hold = 0f; private set           // 0..1: how long both hands have been held still, to start
    private val middle = V3(); private val headMiddle = V3()
    private val head = V3(); private var headAt = -1e9; private var headMiddleSet = false
    private val stillL = V3(); private val stillR = V3()
    private var stillSince = 0.0; private var recentreAt = Double.NaN

    companion object {
        const val GAIN = 1.25f           // hands go a little further than the player's own
        val REST = V3(0f, 0.2f, -0.45f)  // where hands held up at the start are in the room
    }

    fun recentre(now: Double, after: Double) { recentreAt = now + after }
    fun countdown(now: Double) = if (recentreAt.isNaN()) 0.0 else recentreAt - now

    /** [cx], [cy]: the middle of the picture, [f]: the camera's focal length, all in pixels. [t]: when it was taken. */
    @Synchronized fun hands(seen: List<Seen>, cx: Float, cy: Float, f: Float, t: Double, now: Double) {
        val at = seen.map { place(it, cx, cy, f) }.toMutableList(); val use = seen.toMutableList()
        if (use.size > 1 && (at[0] - at[1]).let { it.z = it.z * 0.3f; it.len() } < 0.05f) { use.removeAt(1); at.removeAt(1) }   // one hand, found twice
        fun cost(i: Int, h: Hand) = (if (h.active(now)) (at[i] - h.cam).let { it.z *= 0.4f; it.len() } else 0.25f) + (if (use[i].right != h.right) 0.3f else 0f)
        if (use.size >= 2) {
            val straight = cost(0, left) + cost(1, right) <= cost(1, left) + cost(0, right)
            val l = if (straight) 0 else 1
            left.see(at[l], use[l].world, t, now); right.see(at[1 - l], use[1 - l].world, t, now)
        } else if (use.size == 1) (if (cost(0, left) <= cost(0, right)) left else right).see(at[0], use[0].world, t, now)
        centre(now)
    }

    @Synchronized fun head(x: Float, y: Float, scale: Float, cx: Float, cy: Float, f: Float, now: Double) {
        val z = f / scale; val p = V3(-(x - cx) * z / f, -(y - cy) * z / f, z)
        if (now - headAt > 1) head.set(p) else head.set(head + (p - head) * 0.35f)
        headAt = now
        if (ready && !headMiddleSet) { headMiddle.set(head); headMiddleSet = true }
    }

    private fun centre(now: Double) {
        val due = !recentreAt.isNaN() && now >= recentreAt
        val both = left.active(now) && right.active(now)
        if (!ready) {
            // (judged by where they are, not by their speed: at a distance the speed is mostly the camera's noise)
            fun moved(h: Hand, from: V3) = (h.cam - from).let { it.z *= 0.35f; it.len() } > 0.07f
            if (!both || moved(left, stillL) || moved(right, stillR)) { stillSince = now; stillL.set(left.cam); stillR.set(right.cam) }
            hold = ((now - stillSince) / 1.0).toFloat().coerceIn(0f, 1f)
        }
        if ((!ready && hold >= 1f) || (due && both)) {
            middle.set((left.cam + right.cam) * 0.5f)
            headMiddleSet = now - headAt < 0.5; if (headMiddleSet) headMiddle.set(head)
            ready = true; recentreAt = Double.NaN
        }
    }

    private fun place(s: Seen, cx: Float, cy: Float, f: Float): V3 {
        var mx = 0f; var my = 0f; var wx = 0f; var wy = 0f
        for (i in 0 until 21) { mx += s.px[i * 2]; my += s.px[i * 2 + 1]; wx += s.world[i * 3]; wy += s.world[i * 3 + 1] }
        mx /= 21; my /= 21; wx /= 21; wy /= 21
        var a = 0f; var b = 0f
        for (i in 0 until 21) {
            val x = s.px[i * 2] - mx; val y = s.px[i * 2 + 1] - my; a += x * x + y * y
            val u = s.world[i * 3] - wx; val v = s.world[i * 3 + 1] - wy; b += u * u + v * v
        }
        val z = (f / sqrt(a / b.coerceAtLeast(1e-9f)).coerceAtLeast(1f)).coerceIn(0.1f, 8f)
        return V3(-(mx - cx) * z / f, -(my - cy) * z / f, z)
    }

    @Synchronized fun show(now: Double, dt: Float) {
        for (h in hands) h.show(now, dt, { c -> REST + (if (ready) (c - middle) * GAIN else V3(c.x, 0f, 0f)) }, { it * 1.05f })
        val want = if (headMiddleSet && now - headAt < 1) V3((head.x - headMiddle.x).coerceIn(-0.5f, 0.5f), (head.y - headMiddle.y).coerceIn(-0.35f, 0.3f), 0f) else V3()
        lean.set(lean + (want - lean) * (1 - exp(-dt / 0.12f)))
    }
}

/**
 * Which square of the camera's picture the hands are looked for in. The hand finder works on a small picture, so from
 * about 1.2 m away it misses hands in the whole of it; the body is found from much further, and tells where to look.
 */
class Zoom {
    var x = 0f; private set; var y = 0f; private set; var size = 0f; private set     // the square's corner and side, pixels
    private var bodyAt = -1e9
    fun start(w: Int, h: Int) { size = maxOf(w, h).toFloat(); x = (w - size) / 2; y = (h - size) / 2 }
    /** [p]: the body's 33 points in pixels, [scale]: pixels a metre at the body. */
    fun body(p: FloatArray, scale: Float, w: Int, h: Int, now: Double) {
        bodyAt = now
        val mx = (p[22] + p[24]) / 2; val my = (p[23] + p[25]) / 2; var reach = 0f
        for (i in 15..22) reach = maxOf(reach, abs(p[i * 2] - mx), abs(p[i * 2 + 1] - my) * 1.1f)
        val s = maxOf(1.9f * scale, 2 * (reach + 0.3f * scale)).coerceIn(300f, maxOf(w, h).toFloat())
        val cx = mx; val cy = my + 0.08f * s
        // moved only when it has to be: the tracker loses its place for a moment each time
        if (abs(cx - (x + size / 2)) > 0.2f * size || abs(cy - (y + size / 2)) > 0.2f * size || s / size !in 0.7f..1.4f) { size = s; x = cx - s / 2; y = cy - s / 2 }
    }
    /** No body and no hands for a while: look at everything again. */
    fun idle(hands: Boolean, w: Int, h: Int, now: Double) { if (hands) bodyAt = maxOf(bodyAt, now - 1.5) else if (now - bodyAt > 2 && size < maxOf(w, h)) start(w, h) }

    companion object {
        /** Pixels a metre, from the shoulders and hips; 0 when it can't be told. */
        fun scale(p: FloatArray, world: FloatArray): Float {
            var mx = 0f; var my = 0f; var wx = 0f; var wy = 0f; val q = intArrayOf(11, 12, 23, 24)
            for (i in q) { mx += p[i * 2] / 4; my += p[i * 2 + 1] / 4; wx += world[i * 3] / 4; wy += world[i * 3 + 1] / 4 }
            var a = 0f; var b = 0f
            for (i in q) { a += (p[i * 2] - mx).let { it * it } + (p[i * 2 + 1] - my).let { it * it }; b += (world[i * 3] - wx).let { it * it } + (world[i * 3 + 1] - wy).let { it * it } }
            return if (b < 1e-4f) 0f else sqrt(a / b)
        }
    }
}
