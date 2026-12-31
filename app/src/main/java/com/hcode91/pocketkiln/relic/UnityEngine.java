package com.hcode91.pocketkiln.relic;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.text.Layout;
import android.text.StaticLayout;
import android.text.TextPaint;
import android.view.Surface;

/** Runs a 32-bit Unity, ShiVa or Corona game's own engine inside PocketKiln (relic/engine/src/unity_game.h, shiva_game.h, corona_game.h). One game per process. */
final class UnityEngine {
    static { System.loadLibrary("pocketouya_engine"); }
    private UnityEngine() {}

    /** What the engine asks of the screen it runs on. Called on the game's threads. */
    interface Host {
        void firstFrame();
        void playVideo(String path, long offset, long length, int background, int control, int scaling);
        void showKeyboard(String text, String hint, boolean multiline, boolean secure);
        void hideKeyboard();
        void vibrate(int ms);
        void openUrl(String url);
        /** The game is now in this scene (its number in the game's build; -1 unknown). */
        void scene(int number);
        /** The game wants to draw at this size, scaled up to the screen (0, 0: the screen's own size). */
        void screenSize(int width, int height);
        /** The game reports an achievement: its id for it and the percent to add to it or (absolute) to set. */
        void achievement(String id, float percent, boolean absolute);
        void showAchievements();
        /** A message with buttons; UnityEngine.alertResult() has the answer. */
        void alert(String title, String text, String[] buttons);
        void stopVideo();
        /** Sound files Android's own players play (EngineSounds). */
        int media(String op, int id, String path, float volume, boolean loop, float pitch);
        /** The game closed (null) or stopped with an error. */
        void ended(String error);
    }
    static volatile Host host;

    /** engine: "unity", "shiva" or "corona". done: the ids of the achievements unlocked before. */
    static native void start(String engine, String apk, String dir, String pkg, int versionCode, String versionName, String[] done, int dpi, String model, String maker, String language, String iso3, String country);
    /** The window, its size, and the size of the view it fills (touches are in the view's units). */
    static native void surface(Surface surface, int width, int height, int viewWidth, int viewHeight);
    static native void pause(boolean paused);
    static native void quit();
    static native void touch(int action, int index, int[] ids, float[] xyPressure, long time);
    static native void key(int device, int action, int code, int unicode, int repeat, long time);
    static native void joystick(int device, int[] axes, float[] values, long time);
    static native void pads(int[] ids, String[] names, String[] descriptors, int[] sources, float[][] axes);
    static native void text(String text, boolean done, boolean canceled);
    static native void videoFinished();
    static native void alertResult(int button);
    static native String log();

    // called from native code
    static void firstFrame() { Host h = host; if (h != null) h.firstFrame(); }
    static void playVideo(String path, long offset, long length, int background, int control, int scaling) {
        Host h = host;
        if (h != null) h.playVideo(path, offset, length, background, control, scaling);
        else videoFinished();
    }
    static void showKeyboard(String text, String hint, boolean multiline, boolean secure) { Host h = host; if (h != null) h.showKeyboard(text, hint, multiline, secure); }
    static void hideKeyboard() { Host h = host; if (h != null) h.hideKeyboard(); }
    static void vibrate(int ms) { Host h = host; if (h != null) h.vibrate(ms); }
    static void openUrl(String url) { Host h = host; if (h != null) h.openUrl(url); }
    static void achievement(String id, float percent, boolean absolute) { Host h = host; if (h != null) h.achievement(id, percent, absolute); }
    static void showAchievements() { Host h = host; if (h != null) h.showAchievements(); }
    static void alert(String title, String text, String[] buttons) { Host h = host; if (h != null) h.alert(title, text, buttons); else alertResult(-1); }
    static void stopVideo() { Host h = host; if (h != null) h.stopVideo(); }
    static int media(String op, int id, String path, float volume, boolean loop, float pitch) { Host h = host; return h == null ? 0 : h.media(op, id, path, volume, loop, pitch); }
    static void scene(int number) { Host h = host; if (h != null) h.scene(number); }
    static void screenSize(int width, int height) { Host h = host; if (h != null) h.screenSize(width, height); }
    static void ended(String error) { Host h = host; if (h != null) h.ended(error); }

    // Corona games had Android read their pictures and draw their text.

    /** A PNG or JPEG file, smaller by the factor sample. */
    static Bitmap picture(byte[] file, int sample) {
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inSampleSize = sample;
        o.inPreferredConfig = Bitmap.Config.ARGB_8888;
        o.inScaled = false;
        try {
            Bitmap b = BitmapFactory.decodeByteArray(file, 0, file.length, o);
            if (b == null || b.getConfig() == Bitmap.Config.ARGB_8888) return b;
            Bitmap c = b.copy(Bitmap.Config.ARGB_8888, false);
            b.recycle();
            return c;
        } catch (RuntimeException | OutOfMemoryError e) {
            android.util.Log.w("PocketKiln", "picture: " + e);
            return null;
        }
    }

    private static final java.util.HashMap<String, Typeface> FONTS = new java.util.HashMap<>();

    /** Text as Corona's TextRenderer drew it: the alpha of white letters. */
    static Bitmap text(String text, String font, String fontFile, float size, boolean bold, int wrap, int clipWidth, int clipHeight, String align) {
        try {
            Typeface face = FONTS.get(font + "|" + bold);
            if (face == null) {
                java.io.File system = new java.io.File("/system/fonts/" + font + ".ttf");
                if (!fontFile.isEmpty()) try { face = Typeface.createFromFile(fontFile); } catch (RuntimeException ignored) {}
                else if (!font.isEmpty() && system.exists()) try { face = Typeface.createFromFile(system); } catch (RuntimeException ignored) {}
                if (face == null) face = bold ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT;
                FONTS.put(font + "|" + bold, face);
            }
            TextPaint p = new TextPaint(Paint.ANTI_ALIAS_FLAG);
            p.setARGB(255, 255, 255, 255);
            p.setTypeface(face);
            p.setTextSize(size);
            int w = wrap > 0 ? wrap : Math.max(1, (int) (Layout.getDesiredWidth(text, p) + 1));
            StaticLayout l = StaticLayout.Builder.obtain(text, 0, text.length(), p, w).setIncludePad(true)
                    .setAlignment("center".equals(align) ? Layout.Alignment.ALIGN_CENTER : "right".equals(align) ? Layout.Alignment.ALIGN_OPPOSITE : Layout.Alignment.ALIGN_NORMAL).build();
            Paint.FontMetricsInt m = p.getFontMetricsInt();
            int h = clipHeight > 0 ? clipHeight : Math.max(1, (Math.abs(m.top) + Math.abs(m.bottom) + 1) * l.getLineCount());
            if (clipWidth > 0 && w > clipWidth) w = clipWidth;
            if (w % 4 > 0) {
                w += 4 - w % 4;
                if (clipWidth > 0 && w > clipWidth && w > 4) w -= 4;
            }
            Bitmap b = Bitmap.createBitmap(w, h, Bitmap.Config.ALPHA_8);
            l.draw(new Canvas(b));
            return b;
        } catch (RuntimeException | OutOfMemoryError e) {
            android.util.Log.w("PocketKiln", "text: " + e);
            return null;
        }
    }

    /** A checksum ("MD5", "SHA-1", ...), or with a key its HMAC. */
    static byte[] digest(String kind, String key, byte[] data) {
        try {
            if (key.isEmpty()) return java.security.MessageDigest.getInstance(kind).digest(data);
            String name = "Hmac" + kind.replace("-", "");
            javax.crypto.Mac m = javax.crypto.Mac.getInstance(name);
            m.init(new javax.crypto.spec.SecretKeySpec(key.getBytes(java.nio.charset.StandardCharsets.UTF_8), name));
            return m.doFinal(data);
        } catch (java.security.GeneralSecurityException | RuntimeException e) {
            return null;
        }
    }
}
