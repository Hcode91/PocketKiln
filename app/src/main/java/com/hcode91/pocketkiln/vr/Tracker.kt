package com.hcode91.pocketkiln.vr

import android.annotation.SuppressLint
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Matrix
import android.graphics.Paint
import android.hardware.camera2.CameraCharacteristics
import android.os.SystemClock
import android.util.Log
import android.util.Size
import android.content.Context
import android.hardware.display.DisplayManager
import android.view.Display
import androidx.camera.camera2.interop.Camera2CameraInfo
import androidx.camera.camera2.interop.ExperimentalCamera2Interop
import androidx.camera.core.CameraSelector
import androidx.camera.core.ImageAnalysis
import androidx.camera.core.ImageProxy
import androidx.camera.core.resolutionselector.AspectRatioStrategy
import androidx.camera.core.resolutionselector.ResolutionSelector
import androidx.camera.core.resolutionselector.ResolutionStrategy
import androidx.camera.lifecycle.ProcessCameraProvider
import androidx.core.content.ContextCompat
import androidx.lifecycle.LifecycleOwner
import com.google.mediapipe.framework.image.BitmapImageBuilder
import com.google.mediapipe.tasks.core.BaseOptions
import com.google.mediapipe.tasks.core.Delegate
import com.google.mediapipe.tasks.vision.core.RunningMode
import com.google.mediapipe.tasks.vision.handlandmarker.HandLandmarker
import com.google.mediapipe.tasks.vision.poselandmarker.PoseLandmarker
import java.io.File
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

fun clock() = System.nanoTime() / 1e9

/** The camera, and finding the hands and the body in its pictures. Nothing is saved or sent anywhere. */
class Tracker(private val a: Context, private val life: LifecycleOwner, private val models: File, private val out: Tracking, private val problem: (String) -> Unit) {
    var front = true; private set
    @Volatile var rate = 0f; @Volatile var delay = 0f; @Volatile var count = 0; @Volatile var body = false; @Volatile var gpu = true

    private val handThread = Executors.newSingleThreadExecutor(); private val bodyThread = Executors.newSingleThreadExecutor()
    private var hands: HandLandmarker? = null; private var pose: PoseLandmarker? = null      // each made and used on its own thread
    private var handsBroken = false; private var poseBroken = false
    private val bodyBusy = AtomicBoolean(false)
    private val zoom = Zoom()
    private var raw: Bitmap? = null; private val crop = Bitmap.createBitmap(512, 512, Bitmap.Config.ARGB_8888); private var small: Bitmap? = null
    private var w = 0; private var h = 0; private var lastMs = 0L; private var lastBodyMs = 0L; private var lastAt = 0.0
    @Volatile private var focal = 0.785f                                                  // of the picture's long side
    private val paint = Paint(Paint.FILTER_BITMAP_FLAG)
    private var closed = false

    private var analysis: ImageAnalysis? = null
    /** The phone may have been turned the other way up (main thread). */
    fun turned() { analysis?.let { val r = (a.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager).getDisplay(Display.DEFAULT_DISPLAY)?.rotation ?: 0; if (it.targetRotation != r) it.targetRotation = r } }

    fun start() {
        val f = ProcessCameraProvider.getInstance(a)
        f.addListener({ try { bind(f.get()) } catch (e: Throwable) { Log.e("KilnHands", "camera", e); problem("The camera couldn't be started: ${e.message}") } }, ContextCompat.getMainExecutor(a))
    }

    @SuppressLint("UnsafeOptInUsageError") @androidx.annotation.OptIn(ExperimentalCamera2Interop::class)
    private fun bind(p: ProcessCameraProvider) {
        if (closed) return
        p.unbindAll()
        val want = if (front) CameraSelector.DEFAULT_FRONT_CAMERA else CameraSelector.DEFAULT_BACK_CAMERA
        val which = if (p.hasCamera(want)) want else { front = !front; if (front) CameraSelector.DEFAULT_FRONT_CAMERA else CameraSelector.DEFAULT_BACK_CAMERA }
        val use = ImageAnalysis.Builder().setBackpressureStrategy(ImageAnalysis.STRATEGY_KEEP_ONLY_LATEST)
            .setOutputImageFormat(ImageAnalysis.OUTPUT_IMAGE_FORMAT_RGBA_8888)
            .setResolutionSelector(ResolutionSelector.Builder().setAspectRatioStrategy(AspectRatioStrategy.RATIO_4_3_FALLBACK_AUTO_STRATEGY)
                .setResolutionStrategy(ResolutionStrategy(Size(1280, 960), ResolutionStrategy.FALLBACK_RULE_CLOSEST_LOWER_THEN_HIGHER)).build()).build()
        use.setAnalyzer(handThread) { image ->
            try { frame(image) }
            catch (e: Throwable) { Log.e("KilnHands", "frame", e); problem("Tracking stopped: ${e.message}") }
            finally { image.close() }
        }
        analysis = use; turned()
        val cam = p.bindToLifecycle(life, which, use)
        focal = runCatching {
            val c = Camera2CameraInfo.from(cam.cameraInfo)
            val mm = c.getCameraCharacteristic(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)!![0]; val s = c.getCameraCharacteristic(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE)!!
            (mm / maxOf(s.width, s.height)).coerceIn(0.4f, 1.6f)
        }.getOrDefault(0.785f)
    }

    private fun base(model: String, onGpu: Boolean) = BaseOptions.builder().setModelAssetBuffer(File(models, model).let { f -> java.io.FileInputStream(f).use { it.channel.map(java.nio.channels.FileChannel.MapMode.READ_ONLY, 0, f.length()) } }).setDelegate(if (onGpu) Delegate.GPU else Delegate.CPU).build()
    private fun makeHands(onGpu: Boolean): HandLandmarker = HandLandmarker.createFromOptions(a, HandLandmarker.HandLandmarkerOptions.builder().setBaseOptions(base("hand.task", onGpu))
        .setRunningMode(RunningMode.VIDEO).setNumHands(2).setMinHandDetectionConfidence(0.4f).setMinHandPresenceConfidence(0.4f).setMinTrackingConfidence(0.4f).build())
    private fun makePose(onGpu: Boolean): PoseLandmarker = PoseLandmarker.createFromOptions(a, PoseLandmarker.PoseLandmarkerOptions.builder().setBaseOptions(base("pose.task", onGpu)).setRunningMode(RunningMode.VIDEO).build())

    /** When the picture was taken, on [clock]'s clock (cameras use one of two). */
    private fun taken(ns: Long): Double {
        val now = System.nanoTime(); val boot = SystemClock.elapsedRealtimeNanos()
        val age = listOf(now - ns, boot - ns).filter { it in 0..1_000_000_000L }.minOrNull() ?: 40_000_000L
        return (now - age) / 1e9
    }

    private fun frame(im: ImageProxy) {
        if (closed) return
        val t = taken(im.imageInfo.timestamp); val turn = im.imageInfo.rotationDegrees
        val plane = im.planes[0]; val wide = plane.rowStride / 4                             // rows can be padded
        val r = raw?.takeIf { it.width == wide && it.height == im.height } ?: Bitmap.createBitmap(wide, im.height, Bitmap.Config.ARGB_8888).also { raw = it }
        val need = r.rowBytes * r.height
        if (plane.buffer.remaining() >= need) r.copyPixelsFromBuffer(plane.buffer)
        else r.copyPixelsFromBuffer(java.nio.ByteBuffer.allocateDirect(need).put(plane.buffer).apply { rewind() })   // the last row's padding is left out
        val side = turn % 180 != 0; val nw = if (side) im.height else im.width; val nh = if (side) im.width else im.height
        val up = Matrix().apply { postTranslate(-im.width / 2f, -im.height / 2f); postRotate(turn.toFloat()); postTranslate(nw / 2f, nh / 2f) }
        if (nw != w || nh != h) { w = nw; h = nh; synchronized(zoom) { zoom.start(w, h) } }
        val f = focal * maxOf(w, h)

        body(r, up, f, t)
        val zx: Float; val zy: Float; val zs: Float; synchronized(zoom) { zx = zoom.x; zy = zoom.y; zs = zoom.size }
        val k = 512f / zs
        Canvas(crop).apply { drawColor(Color.GRAY); drawBitmap(r, Matrix(up).apply { postTranslate(-zx, -zy); postScale(k, k) }, paint) }
        if (hands == null && !handsBroken) hands = try { makeHands(true) } catch (e: Throwable) { Log.w("KilnHands", "GPU hands", e); gpu = false; try { makeHands(false) } catch (e2: Throwable) { handsBroken = true; throw e2 } }
        val ms = maxOf(lastMs + 1, (t * 1000).toLong()); lastMs = ms
        val res = try { hands!!.detectForVideo(BitmapImageBuilder(crop).build(), ms) } catch (e: Throwable) {
            if (!gpu) throw e
            Log.w("KilnHands", "GPU hands failed, using the CPU", e); gpu = false; runCatching { hands?.close() }; hands = null; hands = makeHands(false); return }
        val seen = res.landmarks().indices.map { i ->
            val l = res.landmarks()[i]; val wl = res.worldLandmarks()[i]
            Seen(FloatArray(42) { q -> if (q % 2 == 0) zx + l[q / 2].x() * zs else zy + l[q / 2].y() * zs }, FloatArray(63) { q -> wl[q / 3].let { p -> when (q % 3) { 0 -> p.x(); 1 -> p.y(); else -> p.z() } } },
                res.handedness()[i].firstOrNull()?.categoryName() == "Right")
        }
        val now = clock()
        out.hands(seen, w / 2f, h / 2f, f, t, now)
        synchronized(zoom) { zoom.idle(seen.isNotEmpty(), w, h, now) }
        count = seen.size
        if (lastAt > 0) rate += ((1 / (now - lastAt)).toFloat() - rate) * 0.1f; lastAt = now
        delay += ((now - t).toFloat() * 1000 - delay) * 0.1f
    }

    private fun body(r: Bitmap, up: Matrix, f: Float, t: Double) {
        if (poseBroken || !bodyBusy.compareAndSet(false, true)) return
        val k = 320f / maxOf(w, h); val sw = (w * k).toInt(); val sh = (h * k).toInt()
        val s = small?.takeIf { it.width == sw && it.height == sh } ?: Bitmap.createBitmap(sw, sh, Bitmap.Config.ARGB_8888).also { small = it }
        Canvas(s).drawBitmap(r, Matrix(up).apply { postScale(k, k) }, paint)
        val pw = w; val ph = h
        bodyThread.execute {
            try {
                if (closed) return@execute
                if (pose == null) pose = try { makePose(true) } catch (e: Throwable) { Log.w("KilnHands", "GPU pose", e); makePose(false) }
                val ms = maxOf(lastBodyMs + 1, (t * 1000).toLong()); lastBodyMs = ms
                val res = pose!!.detectForVideo(BitmapImageBuilder(s).build(), ms); val now = clock()
                val l = res.landmarks().firstOrNull(); val wl = res.worldLandmarks().firstOrNull(); body = l != null
                if (l != null && wl != null) {
                    val p = FloatArray(66) { if (it % 2 == 0) l[it / 2].x() * pw else l[it / 2].y() * ph }
                    val q = FloatArray(99) { wl[it / 3].let { v -> when (it % 3) { 0 -> v.x(); 1 -> v.y(); else -> v.z() } } }
                    val scale = Zoom.scale(p, q)
                    if (scale > 1f) { synchronized(zoom) { zoom.body(p, scale, pw, ph, now) }; out.head(p[0], p[1], scale, pw / 2f, ph / 2f, f, now) }
                }
                Thread.sleep(25)                                                              // ten or so a second is plenty, and cooler
            } catch (e: Throwable) { Log.w("KilnHands", "pose", e); poseBroken = true; body = false; synchronized(zoom) { zoom.start(pw, ph) } }
            finally { bodyBusy.set(false) }
        }
    }

    fun close() {
        closed = true
        runCatching { ProcessCameraProvider.getInstance(a).get().unbindAll() }
        handThread.execute { runCatching { hands?.close() } }; bodyThread.execute { runCatching { pose?.close() } }
        handThread.shutdown(); bodyThread.shutdown()
    }
}
