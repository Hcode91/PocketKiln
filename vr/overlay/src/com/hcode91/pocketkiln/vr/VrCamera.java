package com.hcode91.pocketkiln.vr;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Message;
import android.os.Messenger;
import android.os.RemoteException;
import android.util.Log;

/**
 * Camera VR: PocketKiln watches the front camera and tells this game where the player's hands are. The game itself never
 * gets the camera or its pictures, only the hands' places.
 */
final class VrCamera implements ServiceConnection {
    static final int START = 1, HANDS = 2, SAY = 3, STOP = 4;
    private final Activity activity;
    private final VrControls controls;
    private boolean bound;
    private Messenger kiln;
    private final Messenger here = new Messenger(new Handler(Looper.getMainLooper()) {
        @Override public void handleMessage(Message m) {
            if (!bound) return;
            Bundle b = m.getData();
            if (m.what == HANDS) {
                float[] h = b.getFloatArray("hands");
                if (h != null) for (int i = 0; i + 9 <= h.length; i += 9) Native.hand((int) h[i], h[i + 1], h[i + 2], h[i + 3], h[i + 4], h[i + 5], h[i + 6], h[i + 7], h[i + 8]);
            } else if (m.what == SAY) controls.say(b.getString("text"));
        }
    });

    VrCamera(Activity a, VrControls c) { activity = a; controls = c; }

    void on(boolean on) {
        if (on == bound) return;
        if (on) {
            Intent i = new Intent().setClassName("com.hcode91.pocketkiln", "com.hcode91.pocketkiln.vr.HandCameraService");
            try { bound = activity.bindService(i, this, Context.BIND_AUTO_CREATE | Context.BIND_INCLUDE_CAPABILITIES); }   // PocketKiln may use the camera while this game is on the screen
            catch (RuntimeException e) { Log.w(VrProvider.TAG, "camera", e); }
            if (!bound) { try { activity.unbindService(this); } catch (RuntimeException ignored) {} controls.say("Camera VR needs PocketKiln on this phone. Touch still works."); }
            else controls.say("Starting the camera…");
        } else {
            if (kiln != null) send(STOP);
            bound = false; kiln = null;
            try { activity.unbindService(this); } catch (RuntimeException ignored) {}
            controls.say(null);
        }
    }
    private void send(int what) {
        Message m = Message.obtain(null, what); m.replyTo = here;
        try { kiln.send(m); } catch (RemoteException e) { Log.w(VrProvider.TAG, "camera", e); }
    }
    @Override public void onServiceConnected(ComponentName n, IBinder b) { if (bound) { kiln = new Messenger(b); send(START); } }
    @Override public void onServiceDisconnected(ComponentName n) { kiln = null; if (bound) controls.say("The camera stopped. Touch still works."); }
}
