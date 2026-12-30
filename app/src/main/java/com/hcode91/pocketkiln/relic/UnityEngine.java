package com.hcode91.pocketkiln.relic;

import android.view.Surface;

/** Runs a 32-bit Unity game's own engine inside PocketKiln (relic/engine/src/unity_game.h). One game per process. */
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
        /** The game closed (null) or stopped with an error. */
        void ended(String error);
    }
    static volatile Host host;

    static native void start(String apk, String dir, String pkg, int versionCode, int dpi, String model, String maker, String language, String iso3, String country);
    static native void surface(Surface surface, int width, int height);
    static native void pause(boolean paused);
    static native void quit();
    static native void touch(int action, int index, int[] ids, float[] xyPressure, long time);
    static native void key(int device, int action, int code, int unicode, int repeat, long time);
    static native void joystick(int device, int[] axes, float[] values, long time);
    static native void pads(int[] ids, String[] names, String[] descriptors, int[] sources, float[][] axes);
    static native void text(String text, boolean done, boolean canceled);
    static native void videoFinished();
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
    static void ended(String error) { Host h = host; if (h != null) h.ended(error); }
}
