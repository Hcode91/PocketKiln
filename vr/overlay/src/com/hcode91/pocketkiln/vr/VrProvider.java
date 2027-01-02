package com.hcode91.pocketkiln.vr;

import android.app.Activity;
import android.app.Application;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.util.Log;

/**
 * Starts the headset's phone side with the game: Android makes an app's providers before anything of its own runs.
 * PocketKiln adds this to the manifest of a converted Quest game (QuestConverter); it holds no data.
 */
public final class VrProvider extends ContentProvider implements Application.ActivityLifecycleCallbacks {
    static final String TAG = "KilnVR";
    private VrOverlay overlay;

    @Override public boolean onCreate() {
        Context c = getContext();
        if (c == null) return false;
        try {
            System.loadLibrary("openxr_loader");
            VrSettings.start(c);
            if (VrSettings.made.optBoolean("originalMeta"))
                Log.i(TAG, "Original Meta library retained (offline). The game handles platform initialization.");
            ((Application) c.getApplicationContext()).registerActivityLifecycleCallbacks(this);
        } catch (Throwable t) {   // the game goes on without us
            Log.e(TAG, "the headset's screen side didn't start", t);
        }
        return true;
    }

    @Override public void onActivityResumed(Activity a) {
        if (a instanceof VrFiles) return;                       // not the game yet
        try {
            if (overlay == null || overlay.activity != a) {
                if (overlay != null) overlay.leave();
                overlay = new VrOverlay(a);
            }
            overlay.resume();
        } catch (Throwable t) { Log.e(TAG, "the controls couldn't be shown", t); }
    }
    @Override public void onActivityPaused(Activity a) { if (overlay != null && overlay.activity == a) overlay.pause(); }
    @Override public void onActivityDestroyed(Activity a) { if (overlay != null && overlay.activity == a) { overlay.leave(); overlay = null; } }
    @Override public void onActivityCreated(Activity a, Bundle b) {}
    @Override public void onActivityStarted(Activity a) {}
    @Override public void onActivityStopped(Activity a) {}
    @Override public void onActivitySaveInstanceState(Activity a, Bundle b) {}

    @Override public Cursor query(Uri u, String[] p, String s, String[] a, String o) { return null; }
    @Override public String getType(Uri u) { return null; }
    @Override public Uri insert(Uri u, ContentValues v) { return null; }
    @Override public int delete(Uri u, String s, String[] a) { return 0; }
    @Override public int update(Uri u, ContentValues v, String s, String[] a) { return 0; }
}
