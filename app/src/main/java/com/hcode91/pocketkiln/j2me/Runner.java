package com.hcode91.pocketkiln.j2me;

import javax.microedition.midlet.MIDlet;

/** Starts, pauses and stops a J2ME game on PocketKiln's runtime. */
public final class Runner {
    private Runner() {}

    private static MIDlet midlet;

    /** The MIDlet class from a manifest's "MIDlet-1: Name, /icon.png, ClassName" line. */
    public static String midletClass(String midlet1) {
        if (midlet1 == null) return null;
        String[] p = midlet1.split(",");
        return p.length >= 3 ? p[2].trim() : null;
    }

    /** Makes the game's MIDlet (with [loader] holding its classes and files) and starts it on its own thread. */
    public static void start(ClassLoader loader, String className, Thread.UncaughtExceptionHandler crash) {
        J2me.gameLoader = loader;
        Thread t = new Thread(() -> {
            try {
                Class<?> c = Class.forName(className, true, loader);
                MIDlet m = (MIDlet) c.getDeclaredConstructor().newInstance();
                midlet = m;
                MIDlet.start(m);
            } catch (Throwable e) {
                crash.uncaughtException(Thread.currentThread(), e);
            }
        }, "j2me-main");
        t.setUncaughtExceptionHandler(crash);
        t.start();
    }

    /** The app went to the background or came back. */
    public static void paused(boolean paused) {
        MIDlet m = midlet;
        if (m == null) return;
        J2me.visible(!paused);
        if (paused) try { MIDlet.pause(m); } catch (Throwable ignored) {}
        else try { MIDlet.start(m); } catch (Throwable ignored) {}
    }

    public static void stop() {
        MIDlet m = midlet;
        if (m != null) MIDlet.destroy(m);
    }
}
