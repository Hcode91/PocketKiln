package javax.microedition.lcdui;

/** The runtime's access to an Image's scaled pixels (not part of MIDP). */
public final class ImageAccess {
    private ImageAccess() {}
    public static int[] pixels(Image i) { return i.px; }
}
