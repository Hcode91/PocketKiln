package com.hcode91.pocketkiln.j2me;

import javax.microedition.lcdui.Display;

/**
 * The J2ME runtime's settings for the running game: the platform underneath, the phone screen the game was made for
 * (in its own pixels), how many times bigger it's drawn ([scale]), and how pictures are enlarged ([filter]).
 */
public final class J2me {
    private J2me() {}

    public static volatile Platform platform;
    /** The game's screen: the size of the phone it was made for (God of War: Betrayal's Siemens build: 132 x 176). */
    public static int screenW = 176;
    public static int screenH = 208;
    /** Every game pixel is drawn as scale x scale pixels: text and lines at full detail, pictures enlarged by [filter]. */
    public static int scale = 1;
    /** The game is played by touching its screen too (a touch phone's build): Canvas has pointer events. */
    public static volatile boolean touch = false;
    /** How pictures are enlarged: one of Scaler's FILTER_ values (Scale2x/Scale3x unless the player picks another). */
    public static int filter = Scaler.FILTER_SCALEX;

    /** The class loader the game's classes and files come from. */
    public static volatile ClassLoader gameLoader;
    /** Logs the files the game asks for (desktop testing: KILN_J2ME_TRACE=1). */
    static final boolean TRACE = "1".equals(System.getenv("KILN_J2ME_TRACE"));

    /** One of the game's files ("/RP1"), or null. */
    public static java.io.InputStream resource(String name) {
        ClassLoader l = gameLoader;
        if (l == null || name == null) return null;
        return inMemory(l.getResourceAsStream(name.startsWith("/") ? name.substring(1) : name));
    }

    /**
     * A file read whole, as a phone's stream: available() is all that's left (games size their buffers by it; a
     * stream from a .jar says 0 or 1 until its end), and skip, mark and reset work fully.
     */
    static java.io.InputStream inMemory(java.io.InputStream in) {
        if (in == null) return null;
        try (java.io.InputStream s = in) {
            java.io.ByteArrayOutputStream b = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[16384];
            for (int n; (n = s.read(buf)) > 0; ) b.write(buf, 0, n);
            return new java.io.ByteArrayInputStream(b.toByteArray());
        } catch (java.io.IOException e) {
            return null;
        }
    }

    /**
     * Class.getResourceAsStream as on a phone (calls to it are sent here, see ClassPatch): any class finds the game's
     * files; a name without "/" is in the class's package.
     */
    public static java.io.InputStream classResource(Class<?> c, String name) {
        if (name == null) throw new NullPointerException();
        if (!name.startsWith("/") && c != null) {
            String cn = c.getName();
            int dot = cn.lastIndexOf('.');
            if (dot > 0 && !cn.startsWith("java.")) name = cn.substring(0, dot).replace('.', '/') + "/" + name;
        }
        java.io.InputStream in = resource(name);
        if (in == null && c != null && c.getClassLoader() != null) in = inMemory(c.getResourceAsStream(name.startsWith("/") ? name : "/" + name));
        if (TRACE) System.err.println("j2me: resource " + name + (in == null ? " (not found)" : ""));
        return in;
    }

    /** The game's key presses go to the screen it shows: call from any thread. */
    public static void key(int code, boolean down) {
        Display d = Display.current();
        if (d != null) d.key(code, down);
    }

    /** The game is hidden (the app paused) or shown again. */
    /** A touch on the game's screen, in its pixels: 0 pressed, 1 dragged, 2 released. */
    public static void pointer(int type, int x, int y) {
        javax.microedition.lcdui.Display d = javax.microedition.lcdui.Display.current();
        if (d != null) d.pointer(type, x, y);
    }

    public static void visible(boolean shown) {
        Display d = Display.current();
        if (d != null) d.visible(shown);
    }

    /** The scales the smoothing can make: 2, 3, 4 (2 x 2), 6 (2 x 3), and 1. The biggest that fits [fit]. */
    public static int pickScale(int fit) {
        int[] ok = {6, 4, 3, 2};
        for (int s : ok) if (s <= fit) return s;
        return 1;
    }
}
