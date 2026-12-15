package javax.microedition.lcdui;

import com.hcode91.pocketkiln.j2me.J2me;

/**
 * A J2ME font. Sizes are in the game's own pixels (its phone's screen); the text itself is drawn at the runtime's scale,
 * so it comes out sharp rather than as enlarged blocks.
 */
public final class Font {
    public static final int FACE_SYSTEM = 0, FACE_MONOSPACE = 32, FACE_PROPORTIONAL = 64;
    public static final int STYLE_PLAIN = 0, STYLE_BOLD = 1, STYLE_ITALIC = 2, STYLE_UNDERLINED = 4;
    public static final int SIZE_SMALL = 8, SIZE_MEDIUM = 0, SIZE_LARGE = 16;
    public static final int FONT_STATIC_TEXT = 0, FONT_INPUT_TEXT = 1;

    private static final Font[] cache = new Font[3 * 8 * 3];

    private final int face, style, size;
    /** The text size, in the game's pixels. */
    final int px;
    private final int ascent, descent;

    private Font(int face, int style, int size) {
        this.face = face;
        this.style = style;
        this.size = size;
        px = size == SIZE_SMALL ? 10 : size == SIZE_LARGE ? 14 : 12;
        int[] m = new int[2];
        if (J2me.platform != null) J2me.platform.fontMetrics(px, style, m); else { m[0] = px; m[1] = px / 4; }
        ascent = Math.max(1, m[0]);
        descent = Math.max(0, m[1]);
    }

    public static synchronized Font getFont(int face, int style, int size) {
        int f = face == FACE_MONOSPACE ? 1 : face == FACE_PROPORTIONAL ? 2 : 0;
        int z = size == SIZE_SMALL ? 1 : size == SIZE_LARGE ? 2 : 0;
        int k = (f * 8 + (style & 7)) * 3 + z;
        if (cache[k] == null) cache[k] = new Font(face, style & 7, size);
        return cache[k];
    }

    public static Font getDefaultFont() { return getFont(FACE_SYSTEM, STYLE_PLAIN, SIZE_MEDIUM); }
    public static Font getFont(int specifier) { return getDefaultFont(); }

    public int getFace() { return face; }
    public int getStyle() { return style; }
    public int getSize() { return size; }
    public boolean isPlain() { return style == 0; }
    public boolean isBold() { return (style & STYLE_BOLD) != 0; }
    public boolean isItalic() { return (style & STYLE_ITALIC) != 0; }
    public boolean isUnderlined() { return (style & STYLE_UNDERLINED) != 0; }

    public int getHeight() { return ascent + descent; }
    public int getBaselinePosition() { return ascent; }

    public int stringWidth(String s) {
        if (s == null || s.isEmpty() || J2me.platform == null) return 0;
        return Math.round(J2me.platform.measureText(s, px, style));
    }
    public int charWidth(char c) { return stringWidth(String.valueOf(c)); }
    public int charsWidth(char[] ch, int off, int len) { return stringWidth(new String(ch, off, len)); }
    public int substringWidth(String s, int off, int len) { return stringWidth(s.substring(off, off + len)); }
}
