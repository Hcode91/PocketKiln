package com.hcode91.pocketkiln.j2me;

import java.io.File;

/**
 * What PocketKiln's J2ME runtime (the javax.microedition classes in the app) needs from the system it runs on: the
 * Android player, or the desktop test harness. Everything else (drawing, fonts' layout, saves) is the runtime's own.
 */
public interface Platform {
    /** A PNG (or other picture) from the game decoded to ARGB pixels, size[0] wide and size[1] high; null if it isn't one. */
    int[] decodeImage(byte[] data, int off, int len, int[] size);

    /**
     * Text drawn as an alpha mask: [px] font height in pixels, [style] Font.STYLE_* bits. Returns the mask, with out[0] its
     * width, out[1] its height and out[2] its baseline (from the top).
     */
    byte[] renderText(String s, int px, int style, int[] out);

    /** A font's ascent and descent in pixels at font size [px]: out[0] ascent, out[1] descent. */
    void fontMetrics(int px, int style, int[] out);

    /** The width of [s] in pixels at font height [px]. */
    float measureText(String s, int px, int style);

    /** A finished frame: [w] x [h] ARGB pixels (the game's screen at the runtime's scale). */
    void present(int[] pixels, int w, int h);

    /** Where the game's saves (record stores) live. */
    File saveDir();

    /** A property from the game's manifest (MIDlet-Name...), or null. */
    String appProperty(String key);

    /** The game asked to close. */
    void exit();

    /** A form the game shows (a name entry...): shown over the game until a command is picked or [hideForm]. */
    default void showForm(FormView form) {
        if (form.done != null) {   /* (nowhere to show it: its first command, with its fields as they are) */
            int n = 0;
            for (Object o : form.parts) if (o instanceof FormView.Field) n++;
            String[] t = new String[n]; int i = 0;
            for (Object o : form.parts) if (o instanceof FormView.Field) t[i++] = ((FormView.Field) o).text;
            form.done.done(t, form.commands.isEmpty() ? -1 : 0);
        }
    }
    default void hideForm() {}

    /**
     * A sound to play [loops] times (0: forever): 16-bit mono PCM at [rate] Hz. [id] names it for [stopSound]; a new
     * sound with the same id replaces it.
     */
    default void playSound(int id, short[] pcm, int rate, int loops) {}
    /** Stops a sound or media ([playSound], [playMedia]) by its id. */
    default void stopSound(int id) {}
    /**
     * Media the phone plays itself: a MIDI file, MP3, AMR... ([type] its MIME type), [loops] times (0: forever), at
     * [volume] 0..100. Returns its length in microseconds, or -1 if not known (or it can't be played).
     */
    default long playMedia(int id, byte[] data, String type, int loops, int volume) { return -1; }
    /** A playing sound's volume, 0..100. */
    default void setVolume(int id, int volume) {}
}
