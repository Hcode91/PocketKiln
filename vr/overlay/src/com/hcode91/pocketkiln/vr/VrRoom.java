package com.hcode91.pocketkiln.vr;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.Size;
import android.view.Surface;

import java.util.Collections;

/**
 * The player's room behind a game that shows it, as a headset would: the back camera's picture. It is only drawn (by the
 * stand-in headset, runtime.cpp), never kept or sent anywhere.
 */
final class VrRoom {
    private static final int ASK = 7318;
    private final Activity activity;
    private final VrControls controls;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private boolean on, asked;
    private CameraDevice device;
    private SurfaceTexture pictures;
    private Surface surface;

    VrRoom(Activity a, VrControls c) { activity = a; controls = c; }

    /** The player chose it once more: it may be asked for again. */
    void again() { asked = false; }

    void on(boolean want) {
        if (!want) { stop(); return; }
        if (on) return;
        if (activity.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            if (!asked) { asked = true; activity.requestPermissions(new String[]{Manifest.permission.CAMERA}, ASK); }   // the game is paused meanwhile, and comes back here when it goes on
            else say("The camera isn't allowed, so the sky stays. Change it in the game's app settings.");
            return;
        }
        on = true;
        try { open(); } catch (CameraAccessException | RuntimeException e) { failed(e); }
    }

    private void open() throws CameraAccessException {
        CameraManager m = (CameraManager) activity.getSystemService(Context.CAMERA_SERVICE);
        String back = null; CameraCharacteristics about = null;
        for (String id : m.getCameraIdList()) {
            CameraCharacteristics c = m.getCameraCharacteristics(id); Integer way = c.get(CameraCharacteristics.LENS_FACING);
            if (way != null && way == CameraCharacteristics.LENS_FACING_BACK) { back = id; about = c; break; }
        }
        if (back == null) { stop(); say("This phone has no back camera."); return; }
        StreamConfigurationMap map = about.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size size = new Size(1280, 720), best = null;
        if (map != null) for (Size s : map.getOutputSizes(SurfaceTexture.class))          // about 720 lines, as wide as can be: it fills a wide screen
            if (s.getHeight() >= 700 && s.getHeight() <= 1100 && (best == null || ratio(s) > ratio(best) + .01f || Math.abs(ratio(s) - ratio(best)) < .01f && s.getHeight() < best.getHeight())) best = s;
        if (best != null) size = best;
        Integer lies = about.get(CameraCharacteristics.SENSOR_ORIENTATION);
        boolean side = lies == null || lies % 180 != 0;
        pictures = new SurfaceTexture(false);
        pictures.setDefaultBufferSize(size.getWidth(), size.getHeight());
        surface = new Surface(pictures);
        int turn = activity.getWindowManager().getDefaultDisplay().getRotation();
        Native.room(pictures, turn, side ? size.getHeight() : size.getWidth(), side ? size.getWidth() : size.getHeight());
        m.openCamera(back, new CameraDevice.StateCallback() {
            @Override public void onOpened(CameraDevice d) {
                if (!on || surface == null) { d.close(); return; }
                device = d;
                try { start(d); } catch (CameraAccessException | RuntimeException e) { failed(e); }
            }
            @Override public void onDisconnected(CameraDevice d) { d.close(); if (d == device) { stop(); say("Another app is using the camera. The sky is back for now."); } }
            @Override public void onError(CameraDevice d, int e) { d.close(); if (d == device || device == null) failed(new RuntimeException("error " + e)); }
        }, ui);
    }
    private static float ratio(Size s) { return (float) s.getWidth() / s.getHeight(); }

    @SuppressWarnings("deprecation")
    private void start(CameraDevice d) throws CameraAccessException {
        Surface to = surface;
        d.createCaptureSession(Collections.singletonList(to), new CameraCaptureSession.StateCallback() {
            @Override public void onConfigured(CameraCaptureSession s) {
                if (!on || device != d) return;
                try {
                    CaptureRequest.Builder r = d.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                    r.addTarget(to);
                    r.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO);
                    s.setRepeatingRequest(r.build(), null, ui);
                } catch (CameraAccessException | RuntimeException e) { failed(e); }
            }
            @Override public void onConfigureFailed(CameraCaptureSession s) { failed(new RuntimeException("it can't give pictures")); }
        }, ui);
    }

    private void failed(Exception e) {
        Log.w(VrProvider.TAG, "the room's camera", e);
        stop();
        say("The camera didn't start, so the sky stays.");
    }
    private void say(String s) { controls.say(s); ui.postDelayed(() -> controls.say(null), 6000); }

    private void stop() {
        on = false;
        if (device != null) { try { device.close(); } catch (RuntimeException ignored) {} device = null; }
        if (pictures != null) Native.room(null, 0, 1, 1);
        if (surface != null) { surface.release(); surface = null; }
        pictures = null;                                       // the headset still holds it until it has drawn without it
    }
}
