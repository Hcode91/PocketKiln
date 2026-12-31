package com.hcode91.pocketkiln.vr;

import android.content.Context;
import android.content.SharedPreferences;
import android.hardware.display.DisplayManager;
import android.util.DisplayMetrics;
import android.view.Display;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;

/** How this game is played, kept in the game's own settings. What PocketKiln chose for it comes with the game (assets/pocketkiln/vr.json). */
final class VrSettings {
    static final String ASSET = "pocketkiln/vr.json";
    static SharedPreferences prefs;
    static JSONObject made = new JSONObject();   // from PocketKiln
    static int width = 2340, height = 1080;

    static void start(Context c) {
        prefs = c.getSharedPreferences("pocketkiln_vr", Context.MODE_PRIVATE);
        try (InputStream in = c.getAssets().open(ASSET)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] b = new byte[4096];
            for (int n; (n = in.read(b)) > 0; ) out.write(b, 0, n);
            made = new JSONObject(out.toString("UTF-8"));
        } catch (Exception e) { android.util.Log.w(VrProvider.TAG, "no settings came with the game: " + e); }
        DisplayManager dm = (DisplayManager) c.getSystemService(Context.DISPLAY_SERVICE);
        Display d = dm == null ? null : dm.getDisplay(Display.DEFAULT_DISPLAY);
        if (d != null) { DisplayMetrics m = new DisplayMetrics(); d.getRealMetrics(m); width = Math.max(m.widthPixels, m.heightPixels); height = Math.min(m.widthPixels, m.heightPixels); }
        apply();
    }
    static void apply() {
        Native.screen(width, height, quality(), hz());
        Native.style(arms() ? Native.ARMS : Native.STICKS, true, camera());
    }

    static boolean arms() { return "arms".equals(prefs.getString("walk", made.optString("walk", "sticks"))); }
    static boolean camera() { return "camera".equals(prefs.getString("play", made.optString("play", "touch"))); }
    static int quality() { return prefs.getInt("quality", 1080); }
    static int hz() { return prefs.getInt("hz", 60); }
    static float lookSpeed() { return prefs.getFloat("look", 1f); }
    static boolean vibrate() { return prefs.getBoolean("vibrate", true); }
    private VrSettings() {}
}
