package com.hcode91.pocketkiln.vr;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.PixelFormat;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.FrameLayout;

/** The headset's picture over the game's own window, and the controls over that. */
final class VrOverlay implements SurfaceHolder.Callback, Runnable {
    private static final long PATIENCE = 45_000;
    final Activity activity;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private FrameLayout layer;
    private SurfaceView picture;
    private VrControls controls;
    private VrCamera camera;
    private VrRoom room;
    private final long started = SystemClock.uptimeMillis();
    private boolean told, running;

    VrOverlay(Activity a) { activity = a; }

    void resume() {
        activity.getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        running = true;
        ui.removeCallbacks(this);
        ui.post(this);
        if (camera != null) camera.on(VrSettings.camera());
        if (room != null) room.on(VrSettings.behind() == VrSettings.ROOM);
    }
    void pause() {
        running = false;
        ui.removeCallbacks(this);
        if (controls != null) controls.letGo();
        Native.release();
        if (camera != null) camera.on(false);
        if (room != null) room.on(false);
    }
    void leave() {
        pause();
        if (layer != null && layer.getParent() != null) ((ViewGroup) layer.getParent()).removeView(layer);
        layer = null;
    }

    /** Until the game draws for a headset its own window is left alone (its logo, or a question it asks); then ours goes on top. */
    @Override public void run() {
        if (!running) return;
        int state = Native.state();
        if (state == Native.DRAWING && layer == null) show();
        if (layer == null && !told && (state == Native.VULKAN || SystemClock.uptimeMillis() - started > PATIENCE)) {
            told = true;
            if (state == Native.VULKAN) VrSettings.prefs.edit().putBoolean("vulkan", true).commit();
            message(state == Native.VULKAN
                    ? "This game draws with Vulkan, which PocketKiln didn't know before. It does now: close the game and start it again."
                    : state == Native.FOUND ? "The game found the stand-in headset but hasn't drawn anything for it. It may need something only a real headset has."
                    : "The game hasn't looked for a headset. It may be waiting for something, or stopped at a check that needs a real Quest.");
        }
        if (layer != null && VrSettings.vibrate()) for (int h = 0; h < 2; h++) buzz(Native.buzz(h));
        ui.postDelayed(this, layer == null ? 200 : 50);
    }

    private void show() {
        layer = new FrameLayout(activity);
        picture = new SurfaceView(activity);
        picture.setZOrderMediaOverlay(true);                    // over the game's own picture, under the controls
        picture.getHolder().setFormat(PixelFormat.RGBA_8888);
        picture.getHolder().addCallback(this);
        layer.addView(picture, new FrameLayout.LayoutParams(-1, -1));
        controls = new VrControls(activity, this);
        layer.addView(controls, new FrameLayout.LayoutParams(-1, -1));
        activity.addContentView(layer, new ViewGroup.LayoutParams(-1, -1));
        layer.setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        layer.bringToFront();
        camera = new VrCamera(activity, controls);
        camera.on(VrSettings.camera());
        if (VrSettings.showsRoom()) { room = new VrRoom(activity, controls); room.on(VrSettings.behind() == VrSettings.ROOM); }
    }

    void roomChanged() { if (room != null) { room.again(); room.on(VrSettings.behind() == VrSettings.ROOM); } }
    void playChanged() { VrSettings.apply(); controls.reload(); if (camera != null) camera.on(VrSettings.camera()); }

    @Override public void surfaceCreated(SurfaceHolder h) {}
    @Override public void surfaceChanged(SurfaceHolder h, int f, int w, int hh) {
        if (Build.VERSION.SDK_INT >= 30) try { h.getSurface().setFrameRate(VrSettings.hz(), android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT); } catch (RuntimeException ignored) {}
        Native.surface(h.getSurface());
    }
    @Override public void surfaceDestroyed(SurfaceHolder h) { Native.surface(null); }

    private void buzz(float strength) {
        if (strength <= .02f) return;
        Vibrator v = (Vibrator) activity.getSystemService(Activity.VIBRATOR_SERVICE);
        try { if (v != null) v.vibrate(VibrationEffect.createOneShot(18, Math.max(1, Math.min(255, (int) (strength * 200))))); } catch (RuntimeException ignored) {}   // needs the game to have asked for it
    }
    private void message(String s) {
        if (activity.isFinishing()) return;
        new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert).setTitle("No VR picture yet").setMessage(s)
                .setPositiveButton("Keep waiting", null).setNegativeButton("Close the game", (d, w) -> activity.finishAndRemoveTask()).show();
    }
}
