package com.hcode91.pocketkiln.j2me;

import java.util.ArrayList;
import java.util.List;

/**
 * A J2ME form (a game's name entry, say) as the platform shows it: its parts in order (pictures, text, text fields)
 * and its commands. The platform calls [done] when the player picks a command, with what's in the text fields.
 */
public final class FormView {
    public static final class Picture { public final int[] argb; public final int w, h; Picture(int[] a, int w, int h) { argb = a; this.w = w; this.h = h; } }
    public static final class Text { public final String label, text; Text(String l, String t) { label = l; text = t; } }
    public static final class Field {
        public final String label, text; public final int maxSize, constraints;
        Field(String l, String t, int m, int c) { label = l; text = t; maxSize = m; constraints = c; }
        /** TextField.NUMERIC and friends: the low bits. */
        public boolean numeric() { return (constraints & 0xFFFF) == 2 || (constraints & 0xFFFF) == 5; }
        public boolean password() { return (constraints & 0x10000) != 0; }
    }
    public interface Done { void done(String[] fieldTexts, int command); }

    public String title;
    public final List<Object> parts = new ArrayList<>();
    public final List<String> commands = new ArrayList<>();
    public Done done;

    public void picture(int[] argb, int w, int h) { parts.add(new Picture(argb, w, h)); }
    public void text(String label, String text) { parts.add(new Text(label, text)); }
    public void field(String label, String text, int max, int constraints) { parts.add(new Field(label, text, max, constraints)); }
}
