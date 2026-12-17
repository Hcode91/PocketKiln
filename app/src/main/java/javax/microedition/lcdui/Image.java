package javax.microedition.lcdui;

import com.hcode91.pocketkiln.j2me.J2me;
import com.hcode91.pocketkiln.j2me.Scaler;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;

/**
 * A J2ME picture. Its size is in the game's pixels ([w] x [h]); its pixels are kept at the runtime's scale ([px], [s]
 * times bigger each way), enlarged once when it's made, so drawing it is a plain copy.
 */
public class Image {
    final int w, h, s;
    /** ARGB, (w * s) x (h * s). */
    final int[] px;
    /** The game's own pixels, for getRGB (immutable pictures; null for mutable ones). */
    private final int[] orig;
    private final boolean mutable;

    Image(int w, int h, int[] px, int[] orig, boolean mutable) {
        this.w = w;
        this.h = h;
        this.s = J2me.scale;
        this.px = px;
        this.orig = orig;
        this.mutable = mutable;
    }

    private static Image fromPixels(int[] argb, int w, int h) {
        return new Image(w, h, Scaler.scale(argb, w, h, J2me.scale, J2me.filter), argb, false);
    }

    public static Image createImage(int width, int height) {
        if (width <= 0 || height <= 0) throw new IllegalArgumentException();
        int s = J2me.scale;
        int[] p = new int[width * s * height * s];
        java.util.Arrays.fill(p, 0xFFFFFFFF);
        return new Image(width, height, p, null, true);
    }

    public static Image createImage(byte[] data, int off, int len) {
        int[] size = new int[2];
        int[] argb = J2me.platform.decodeImage(data, off, len, size);
        if (argb == null) throw new IllegalArgumentException("not a picture");
        return fromPixels(argb, size[0], size[1]);
    }

    public static Image createImage(String name) throws IOException {
        InputStream in = J2me.resource(name);
        if (in == null) throw new IOException("no " + name);
        return createImage(in);
    }

    public static Image createImage(InputStream in) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        byte[] buf = new byte[4096];
        int n;
        while ((n = in.read(buf)) > 0) b.write(buf, 0, n);
        in.close();
        byte[] d = b.toByteArray();
        try { return createImage(d, 0, d.length); } catch (IllegalArgumentException e) { throw new IOException(e.getMessage()); }
    }

    public static Image createImage(Image src) {
        if (!src.mutable) return src;
        return new Image(src.w, src.h, src.px.clone(), null, false);
    }

    public static Image createImage(Image src, int x, int y, int width, int height, int transform) {
        Image m = createImage(width, height);
        Graphics g = m.getGraphics();
        java.util.Arrays.fill(m.px, 0);
        g.drawRegion(src, x, y, width, height, transform, 0, 0, Graphics.TOP | Graphics.LEFT);
        int[] orig = null;
        if (src.orig != null && transform == 0) {
            orig = new int[width * height];
            for (int r = 0; r < height; r++) System.arraycopy(src.orig, (y + r) * src.w + x, orig, r * width, width);
        }
        return new Image(width, height, m.px, orig, false);
    }

    public static Image createRGBImage(int[] rgb, int width, int height, boolean processAlpha) {
        int[] a = new int[width * height];
        for (int i = 0; i < a.length; i++) a[i] = processAlpha ? rgb[i] : (rgb[i] | 0xFF000000);
        return fromPixels(a, width, height);
    }

    public Graphics getGraphics() {
        if (!mutable) throw new IllegalStateException("immutable image");
        return new Graphics(this);
    }

    public int getWidth() { return w; }
    public int getHeight() { return h; }
    public boolean isMutable() { return mutable; }

    public void getRGB(int[] out, int offset, int scanlength, int x, int y, int width, int height) {
        for (int r = 0; r < height; r++) for (int c = 0; c < width; c++) {
            int sx = x + c, sy = y + r;
            out[offset + r * scanlength + c] = orig != null ? orig[sy * w + sx] : px[(sy * s) * w * s + sx * s];
        }
    }
}
