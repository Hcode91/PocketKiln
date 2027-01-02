package com.hcode91.pocketkiln.vr;

import android.view.Surface;

/** The stand-in headset (vr/runtime): the library in the place of the game's own OpenXR loader. */
final class Native {
    static final int TRIGGER_L = 1, TRIGGER_R = 2, GRIP_L = 4, GRIP_R = 8, A = 16, B = 32, X = 64, Y = 128,
            MENU = 256, CLICK_L = 512, CLICK_R = 1024, JUMP = 2048, CLIMB = 4096;   // the same numbers as controls.h
    static final int STICKS = 0, ARMS = 1, HANDS = 2;
    /** state(): nothing asked for a headset yet; the game found one; it's drawing for it; it wants one that does Vulkan. */
    static final int NOTHING = 0, FOUND = 1, DRAWING = 2, VULKAN = 3;

    static native void screen(int w, int h, int quality, int hz);
    static native void surface(Surface s);
    static native int state();
    /** The game is made for headsets that draw with Vulkan: offer that, and what comes with it. */
    static native void vulkan(boolean on);
    /** Android says it's running on a Quest 3, for games whose headset plugin only starts on one of Meta's. */
    static native void device();
    static native long frames();
    static native float buzz(int hand);
    static native void style(int style, boolean tapClicks, boolean camera);
    static native void move(float x, float y);
    static native void turn(float x, float y);
    static native void look(float yaw, float pitch);
    static native void press(int button, boolean down);
    static native void reach(int hand, boolean on, float x, float y);
    static native void tap(int hand, float x, float y);
    /** Bare hands: a finger as it is on the screen (0 down, 1 moved, 2 up, 3 taken away); the library works out what it means. */
    static native void finger(int id, int what, float x, float y);
    static native void speed(float look);
    /** What is behind a game that shows the room: VrSettings.NIGHT, DAY or ROOM. */
    static native void behind(int what);
    /** The back camera's pictures (or null), how the screen is turned, and the picture's size when the phone is upright. */
    static native void room(android.graphics.SurfaceTexture pictures, int turn, int w, int h);
    static native void release();
    static native void hand(int hand, float x, float y, float z, float yaw, float pitch, float roll, float trigger, float squeeze);
    private Native() {}
}
