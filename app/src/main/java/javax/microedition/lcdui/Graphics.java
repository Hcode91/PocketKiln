package javax.microedition.lcdui;

import com.hcode91.pocketkiln.j2me.J2me;

/**
 * Drawing on a J2ME picture or screen. Coordinates are the game's own pixels; everything is drawn at the picture's
 * scale ([s]): a game pixel is s x s pixels, text is drawn at full detail, and pictures are already enlarged.
 */
public class Graphics {
    public static final int HCENTER = 1, VCENTER = 2, LEFT = 4, RIGHT = 8, TOP = 16, BOTTOM = 32, BASELINE = 64;
    public static final int SOLID = 0, DOTTED = 1;

    private final Image target;
    private final int[] dst;
    private final int s, dw, dh;    // the target at scale
    private int tx, ty;             // translation, game pixels
    private int cx, cy, cw, ch;     // clip, game pixels, untranslated
    private int color = 0xFF000000;
    private int stroke = SOLID;
    private Font font = Font.getDefaultFont();

    Graphics(Image target) {
        this.target = target;
        dst = target.px;
        s = target.s;
        dw = target.w * s;
        dh = target.h * s;
        cw = target.w;
        ch = target.h;
    }

    // ---- state ----

    public void translate(int x, int y) { tx += x; ty += y; }
    public int getTranslateX() { return tx; }
    public int getTranslateY() { return ty; }

    public void setColor(int rgb) { color = 0xFF000000 | rgb; }
    public void setColor(int r, int g, int b) { setColor(((r & 255) << 16) | ((g & 255) << 8) | (b & 255)); }
    public void setGrayScale(int v) { setColor(v, v, v); }
    public int getColor() { return color & 0xFFFFFF; }
    public int getRedComponent() { return (color >> 16) & 255; }
    public int getGreenComponent() { return (color >> 8) & 255; }
    public int getBlueComponent() { return color & 255; }
    public int getGrayScale() { return (getRedComponent() + getGreenComponent() + getBlueComponent()) / 3; }
    public int getDisplayColor(int c) { return c & 0xFFFFFF; }

    public void setStrokeStyle(int style) { stroke = style; }
    public int getStrokeStyle() { return stroke; }
    public void setFont(Font f) { font = f == null ? Font.getDefaultFont() : f; }
    public Font getFont() { return font; }

    public void setClip(int x, int y, int w, int h) {
        x += tx; y += ty;
        int x0 = Math.max(0, x), y0 = Math.max(0, y);
        int x1 = Math.min(target.w, x + w), y1 = Math.min(target.h, y + h);
        cx = x0; cy = y0; cw = Math.max(0, x1 - x0); ch = Math.max(0, y1 - y0);
    }

    public void clipRect(int x, int y, int w, int h) {
        x += tx; y += ty;
        int x0 = Math.max(cx, x), y0 = Math.max(cy, y);
        int x1 = Math.min(cx + cw, x + w), y1 = Math.min(cy + ch, y + h);
        cx = x0; cy = y0; cw = Math.max(0, x1 - x0); ch = Math.max(0, y1 - y0);
    }

    public int getClipX() { return cx - tx; }
    public int getClipY() { return cy - ty; }
    public int getClipWidth() { return cw; }
    public int getClipHeight() { return ch; }

    // ---- filling, in scaled pixels ----

    /** Fills scaled pixels [x0, x1) x [y0, y1) (already in the target's scaled space), inside the clip. */
    private void fillScaled(int x0, int y0, int x1, int y1, int argb) {
        int lx = Math.max(x0, cx * s), ly = Math.max(y0, cy * s);
        int hx = Math.min(x1, (cx + cw) * s), hy = Math.min(y1, (cy + ch) * s);
        if (lx >= hx || ly >= hy) return;
        for (int y = ly; y < hy; y++) java.util.Arrays.fill(dst, y * dw + lx, y * dw + hx, argb);
    }

    public void fillRect(int x, int y, int w, int h) {
        if (w <= 0 || h <= 0) return;
        x += tx; y += ty;
        fillScaled(x * s, y * s, (x + w) * s, (y + h) * s, color);
    }

    public void drawRect(int x, int y, int w, int h) {
        if (w < 0 || h < 0) return;
        fillRect(x, y, w + 1, 1);
        fillRect(x, y + h, w + 1, 1);
        fillRect(x, y, 1, h + 1);
        fillRect(x + w, y, 1, h + 1);
    }

    private void dot(int x, int y) { fillScaled(x * s, y * s, x * s + s, y * s + s, color); }

    public void drawLine(int x1, int y1, int x2, int y2) {
        x1 += tx; y1 += ty; x2 += tx; y2 += ty;
        if (y1 == y2) { int a = Math.min(x1, x2), b = Math.max(x1, x2); fillScaled(a * s, y1 * s, (b + 1) * s, (y1 + 1) * s, color); return; }
        if (x1 == x2) { int a = Math.min(y1, y2), b = Math.max(y1, y2); fillScaled(x1 * s, a * s, (x1 + 1) * s, (b + 1) * s, color); return; }
        // a slanted line: drawn at full detail, as thick as a game pixel
        int X1 = x1 * s + s / 2, Y1 = y1 * s + s / 2, X2 = x2 * s + s / 2, Y2 = y2 * s + s / 2;
        int dx = Math.abs(X2 - X1), dy = -Math.abs(Y2 - Y1), sx = X1 < X2 ? 1 : -1, sy = Y1 < Y2 ? 1 : -1, err = dx + dy;
        int half = s / 2;
        while (true) {
            fillScaled(X1 - half, Y1 - half, X1 - half + s, Y1 - half + s, color);
            if (X1 == X2 && Y1 == Y2) break;
            int e2 = 2 * err;
            if (e2 >= dy) { err += dy; X1 += sx; }
            if (e2 <= dx) { err += dx; Y1 += sy; }
        }
    }

    public void fillTriangle(int x1, int y1, int x2, int y2, int x3, int y3) {
        // scanline fill at scale
        double ax = (x1 + tx) * s + s / 2.0, ay = (y1 + ty) * s + s / 2.0;
        double bx = (x2 + tx) * s + s / 2.0, by = (y2 + ty) * s + s / 2.0;
        double qx = (x3 + tx) * s + s / 2.0, qy = (y3 + ty) * s + s / 2.0;
        int top = (int) Math.floor(Math.min(ay, Math.min(by, qy)) - s / 2.0);
        int bot = (int) Math.ceil(Math.max(ay, Math.max(by, qy)) + s / 2.0);
        double[][] e = {{ax, ay, bx, by}, {bx, by, qx, qy}, {qx, qy, ax, ay}};
        for (int y = top; y < bot; y++) {
            double yc = y + 0.5, lo = Double.MAX_VALUE, hi = -Double.MAX_VALUE;
            for (double[] k : e) {
                double ya = k[1], yb = k[3];
                if ((yc >= Math.min(ya, yb)) && (yc <= Math.max(ya, yb)) && ya != yb) {
                    double x = k[0] + (yc - ya) * (k[2] - k[0]) / (yb - ya);
                    lo = Math.min(lo, x); hi = Math.max(hi, x);
                }
            }
            if (lo <= hi) fillScaled((int) Math.floor(lo - s / 2.0), y, (int) Math.ceil(hi + s / 2.0), y + 1, color);
        }
    }

    public void fillArc(int x, int y, int w, int h, int start, int arc) { arc(x, y, w, h, start, arc, true); }
    public void drawArc(int x, int y, int w, int h, int start, int arc) { arc(x, y, w, h, start, arc, false); }

    private void arc(int x, int y, int w, int h, int start, int arc, boolean fill) {
        if (w <= 0 || h <= 0) return;
        x += tx; y += ty;
        double rx = w * s / 2.0, ry = h * s / 2.0, mx = x * s + rx, my = y * s + ry;
        boolean full = Math.abs(arc) >= 360;
        int a0 = arc < 0 ? start + arc : start, len = Math.abs(arc);
        for (int py = (int) (my - ry); py < (int) Math.ceil(my + ry); py++) for (int px = (int) (mx - rx); px < (int) Math.ceil(mx + rx); px++) {
            double nx = (px + 0.5 - mx) / rx, ny = (py + 0.5 - my) / ry, d = nx * nx + ny * ny;
            if (d > 1) continue;
            if (!fill) {
                double inx = (px + 0.5 - mx) / Math.max(1, rx - s), iny = (py + 0.5 - my) / Math.max(1, ry - s);
                if (inx * inx + iny * iny < 1) continue;
            }
            if (!full) {
                double ang = Math.toDegrees(Math.atan2(-ny, nx));
                if (ang < 0) ang += 360;
                double rel = ((ang - a0) % 360 + 360) % 360;
                if (rel > len) continue;
            }
            fillScaled(px, py, px + 1, py + 1, color);
        }
    }

    public void fillRoundRect(int x, int y, int w, int h, int aw, int ah) { fillRect(x, y, w, h); }
    public void drawRoundRect(int x, int y, int w, int h, int aw, int ah) { drawRect(x, y, w, h); }

    // ---- pictures ----

    public void drawImage(Image img, int x, int y, int anchor) {
        drawRegion(img, 0, 0, img.w, img.h, 0, x, y, anchor);
    }

    public void drawRegion(Image src, int sx, int sy, int sw, int sh, int transform, int x, int y, int anchor) {
        if (src == null) throw new NullPointerException();
        if (sw <= 0 || sh <= 0) return;
        boolean swap = (transform & 4) != 0;   // the rotations by 90 and 270 swap width and height
        int w = swap ? sh : sw, h = swap ? sw : sh;
        x += tx; y += ty;
        if ((anchor & HCENTER) != 0) x -= w / 2; else if ((anchor & RIGHT) != 0) x -= w;
        if ((anchor & VCENTER) != 0) y -= h / 2; else if ((anchor & BOTTOM) != 0) y -= h;
        int ss = src.s, sws = src.w * ss;
        int[] sp = src.px;
        // the destination rectangle at scale, clipped
        int X0 = x * s, Y0 = y * s, W = w * s, H = h * s;
        int lx = Math.max(X0, cx * s), ly = Math.max(Y0, cy * s);
        int hx = Math.min(X0 + W, (cx + cw) * s), hy = Math.min(Y0 + H, (cy + ch) * s);
        if (lx >= hx || ly >= hy) return;
        // the source region at the source's scale (pictures made at another scale are sampled)
        int SX = sx * ss, SY = sy * ss, SW = sw * ss, SH = sh * ss;
        boolean same = ss == s;
        for (int dy = ly; dy < hy; dy++) {
            int v = dy - Y0;
            int o = dy * dw;
            for (int dx = lx; dx < hx; dx++) {
                int u = dx - X0;
                int a, b;   // position in the transformed region, at destination scale
                switch (transform) {
                    case 0: a = u; b = v; break;                          // NONE
                    case 2: a = W - 1 - u; b = v; break;                  // MIRROR
                    case 1: a = u; b = H - 1 - v; break;                  // MIRROR_ROT180
                    case 3: a = W - 1 - u; b = H - 1 - v; break;          // ROT180
                    case 5: a = v; b = W - 1 - u; break;                  // ROT90
                    case 6: a = H - 1 - v; b = u; break;                  // ROT270
                    case 4: a = v; b = u; break;                          // MIRROR_ROT270
                    default: a = H - 1 - v; b = W - 1 - u; break;         // MIRROR_ROT90 (7)
                }
                int px, py;
                if (same) { px = SX + a; py = SY + b; } else { px = SX + a * ss / s; py = SY + b * ss / s; }
                if (px < SX || py < SY || px >= SX + SW || py >= SY + SH) continue;
                int c = sp[py * sws + px];
                int al = c >>> 24;
                if (al == 0) continue;
                if (al == 255) dst[o + dx] = c;
                else dst[o + dx] = blend(dst[o + dx], c, al);
            }
        }
    }

    private static int blend(int d, int c, int a) {
        int na = 255 - a;
        int r = (((c >> 16) & 255) * a + ((d >> 16) & 255) * na) / 255;
        int g = (((c >> 8) & 255) * a + ((d >> 8) & 255) * na) / 255;
        int b = ((c & 255) * a + (d & 255) * na) / 255;
        int da = d >>> 24;
        int oa = a + da * na / 255;
        return (oa << 24) | (r << 16) | (g << 8) | b;
    }

    public void drawRGB(int[] rgb, int offset, int scanlength, int x, int y, int w, int h, boolean alpha) {
        if (w <= 0 || h <= 0) return;
        int[] p = new int[w * h];
        for (int r = 0; r < h; r++) for (int c = 0; c < w; c++) {
            int v = rgb[offset + r * scanlength + c];
            p[r * w + c] = alpha ? v : (v | 0xFF000000);
        }
        drawImage(Image.createRGBImage(p, w, h, true), x, y, TOP | LEFT);
    }

    public void copyArea(int sx, int sy, int w, int h, int x, int y, int anchor) {
        int[] tmp = new int[w * h];
        Image copy = Image.createImage(w, h);
        for (int r = 0; r < h * s; r++) {
            int srow = (sy + ty) * s + r;
            if (srow < 0 || srow >= dh) continue;
            for (int c = 0; c < w * s; c++) {
                int scol = (sx + tx) * s + c;
                if (scol >= 0 && scol < dw) copy.px[r * w * s + c] = dst[srow * dw + scol];
            }
        }
        drawImage(copy, x, y, anchor);
    }

    // ---- text ----

    public void drawString(String str, int x, int y, int anchor) {
        if (str == null) throw new NullPointerException();
        if (str.isEmpty()) return;
        Font f = font;
        int[] out = new int[3];
        byte[] mask = J2me.platform.renderText(str, f.px * s, f.getStyle(), out);
        int mw = out[0], mh = out[1];
        if (mask == null || mw <= 0 || mh <= 0) return;
        x += tx; y += ty;
        int top;
        if ((anchor & BASELINE) != 0) top = y - f.getBaselinePosition();
        else if ((anchor & BOTTOM) != 0) top = y - f.getHeight();
        else top = y;
        int X = x * s;
        if ((anchor & HCENTER) != 0) X -= mw / 2; else if ((anchor & RIGHT) != 0) X -= mw;
        // the mask's baseline lines up with the font's
        int Y = top * s + f.getBaselinePosition() * s - out[2];
        int lx = Math.max(X, cx * s), ly = Math.max(Y, cy * s);
        int hx = Math.min(X + mw, (cx + cw) * s), hy = Math.min(Y + mh, (cy + ch) * s);
        int c = color;
        for (int dy = ly; dy < hy; dy++) for (int dx = lx; dx < hx; dx++) {
            int a = mask[(dy - Y) * mw + (dx - X)] & 255;
            if (a == 0) continue;
            int o = dy * dw + dx;
            dst[o] = a == 255 ? c : blend(dst[o], c, a);
        }
        if (f.isUnderlined()) fillScaled(X, (top + f.getBaselinePosition()) * s + 1, X + mw, (top + f.getBaselinePosition()) * s + 1 + Math.max(1, s / 2), c);
    }

    public void drawSubstring(String str, int off, int len, int x, int y, int anchor) { drawString(str.substring(off, off + len), x, y, anchor); }
    public void drawChar(char c, int x, int y, int anchor) { drawString(String.valueOf(c), x, y, anchor); }
    public void drawChars(char[] data, int off, int len, int x, int y, int anchor) { drawString(new String(data, off, len), x, y, anchor); }
}
