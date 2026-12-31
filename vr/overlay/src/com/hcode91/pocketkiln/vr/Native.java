package com.hcode91.pocketkiln.vr;

import android.view.Surface;

/** The stand-in headset (vr/runtime): the library in the place of the game's own OpenXR loader. */
final class Native {
    static final int TRIGGER_L = 1, TRIGGER_R = 2, GRIP_L = 4, GRIP_R = 8, A = 16, B = 32, X = 64, Y = 128,
            MENU = 256, CLICK_L = 512, CLICK_R = 1024, JUMP = 2048, CLIMB = 4096;   // the same numbers as controls.h
    static final int STICKS = 0, ARMS = 1;
    /** state(): nothing asked for a headset yet; the game found one; it's drawing for it; it wants one that does Vulkan. */
    static final int NOTHING = 0, FOUND = 1, DRAWING = 2, VULKAN = 3;

    static native void screen(int w, int h, int quality, int hz);
    static native void surface(Surface s);
    static native int state();
    static native long frames();
    static native float buzz(int hand);
    static native void style(int style, boolean tapClicks, boolean camera);
    static native void move(float x, float y);
    static native void turn(float x, float y);
    static native void look(float yaw, float pitch);
    static native void press(int button, boolean down);
    static native void reach(int hand, boolean on, float x, float y);
    static native void tap(int hand, float x, float y);
    static native void release();
    static native void hand(int hand, float x, float y, float z, float yaw, float pitch, float roll, float trigger, float squeeze);
    private Native() {}
}
