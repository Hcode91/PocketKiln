package com.hcode91.pocketkiln.j2me;

/**
 * Enlarges a game picture for drawing at the runtime's scale, with the filter the player picked:
 * <ul>
 * <li>Off: each pixel repeated (the original blocks).</li>
 * <li>Scale2x / Scale3x (the AdvanceMAME pixel-art scalers: edges between same-coloured pixels are rounded off instead of
 * staying staircases), chained for 4x (2x then 2x) and 6x (2x then 3x).</li>
 * <li>xBRZ (HqMAME's scaler, as in PPSSPP and RetroArch): smooth curves and clean diagonals, 2x to 6x.</li>
 * <li>HQx (hq2x / hq3x / hq4x, Maxim Stepin's): blended edges, softer than xBRZ; 6x is hq2x then hq3x.</li>
 * <li>Smooth: bilinear filtering, like a scaled photo.</li>
 * </ul>
 * xBRZ and HQx are native code (libpkscale.so: third_party/xbrz and third_party/hqx); a scale a filter can't make falls
 * back to Scale2x / Scale3x, then to blocks.
 */
public final class Scaler {
    private Scaler() {}

    public static final int FILTER_OFF = 0, FILTER_SCALEX = 1, FILTER_XBRZ = 2, FILTER_HQX = 3, FILTER_BILINEAR = 4;

    private static boolean nativeTried, nativeOk;
    private static synchronized boolean loadNative() {
        if (!nativeTried) {
            nativeTried = true;
            try { System.loadLibrary("pkscale"); nativeOk = true; } catch (Throwable t) { nativeOk = false; }
        }
        return nativeOk;
    }
    private static native int[] nativeScale(int[] src, int w, int h, int s, int mode);

    public static int[] scale(int[] src, int w, int h, int s, int filter) {
        if (s == 1) return src.clone();
        if ((filter == FILTER_XBRZ || filter == FILTER_HQX) && loadNative()) {
            int[] r = nativeScale(src, w, h, s, filter == FILTER_XBRZ ? 1 : 2);
            if (r != null) return r;
        }
        if (filter == FILTER_BILINEAR) return bilinear(src, w, h, s);
        if (filter != FILTER_OFF) {
            switch (s) {
                case 2: return scale2x(src, w, h);
                case 3: return scale3x(src, w, h);
                case 4: return scale2x(scale2x(src, w, h), w * 2, h * 2);
                case 6: return scale3x(scale2x(src, w, h), w * 2, h * 2);
                default: break;
            }
        }
        return blocks(src, w, h, s);
    }

    /** Bilinear: each output pixel blended from the four nearest, with colour weighted by alpha (no dark fringes). */
    public static int[] bilinear(int[] src, int w, int h, int s) {
        int W = w * s, H = h * s;
        int[] out = new int[W * H];
        for (int y = 0; y < H; y++) {
            float fy = (y + 0.5f) / s - 0.5f;
            int y0 = (int) Math.floor(fy);
            float ty = fy - y0;
            int ya = Math.max(0, Math.min(h - 1, y0)), yb = Math.max(0, Math.min(h - 1, y0 + 1));
            for (int x = 0; x < W; x++) {
                float fx = (x + 0.5f) / s - 0.5f;
                int x0 = (int) Math.floor(fx);
                float tx = fx - x0;
                int xa = Math.max(0, Math.min(w - 1, x0)), xb = Math.max(0, Math.min(w - 1, x0 + 1));
                int c00 = src[ya * w + xa], c10 = src[ya * w + xb], c01 = src[yb * w + xa], c11 = src[yb * w + xb];
                float w00 = (1 - tx) * (1 - ty), w10 = tx * (1 - ty), w01 = (1 - tx) * ty, w11 = tx * ty;
                float a00 = (c00 >>> 24) * w00, a10 = (c10 >>> 24) * w10, a01 = (c01 >>> 24) * w01, a11 = (c11 >>> 24) * w11;
                float a = a00 + a10 + a01 + a11;
                if (a < 0.5f) { out[y * W + x] = 0; continue; }
                float r = (((c00 >> 16) & 255) * a00 + ((c10 >> 16) & 255) * a10 + ((c01 >> 16) & 255) * a01 + ((c11 >> 16) & 255) * a11) / a;
                float g = (((c00 >> 8) & 255) * a00 + ((c10 >> 8) & 255) * a10 + ((c01 >> 8) & 255) * a01 + ((c11 >> 8) & 255) * a11) / a;
                float b = ((c00 & 255) * a00 + (c10 & 255) * a10 + (c01 & 255) * a01 + (c11 & 255) * a11) / a;
                out[y * W + x] = (Math.round(a) << 24) | (Math.round(r) << 16) | (Math.round(g) << 8) | Math.round(b);
            }
        }
        return out;
    }

    /** Each pixel repeated s x s times. */
    public static int[] blocks(int[] src, int w, int h, int s) {
        int W = w * s;
        int[] out = new int[W * h * s];
        for (int y = 0; y < h; y++) {
            int row = y * s * W;
            for (int x = 0; x < w; x++) {
                int c = src[y * w + x];
                int o = row + x * s;
                for (int k = 0; k < s; k++) out[o + k] = c;
            }
            for (int k = 1; k < s; k++) System.arraycopy(out, row, out, row + k * W, W);
        }
        return out;
    }

    private static int at(int[] p, int w, int h, int x, int y) {
        if (x < 0) x = 0; else if (x >= w) x = w - 1;
        if (y < 0) y = 0; else if (y >= h) y = h - 1;
        return p[y * w + x];
    }

    public static int[] scale2x(int[] p, int w, int h) {
        int W = w * 2;
        int[] out = new int[W * h * 2];
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            int e = p[y * w + x];
            int b = at(p, w, h, x, y - 1), d = at(p, w, h, x - 1, y), f = at(p, w, h, x + 1, y), hh = at(p, w, h, x, y + 1);
            int e0 = e, e1 = e, e2 = e, e3 = e;
            if (b != hh && d != f) {
                if (d == b) e0 = d;
                if (b == f) e1 = f;
                if (d == hh) e2 = d;
                if (hh == f) e3 = f;
            }
            int o = y * 2 * W + x * 2;
            out[o] = e0; out[o + 1] = e1; out[o + W] = e2; out[o + W + 1] = e3;
        }
        return out;
    }

    public static int[] scale3x(int[] p, int w, int h) {
        int W = w * 3;
        int[] out = new int[W * h * 3];
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            int a = at(p, w, h, x - 1, y - 1), b = at(p, w, h, x, y - 1), c = at(p, w, h, x + 1, y - 1);
            int d = at(p, w, h, x - 1, y), e = p[y * w + x], f = at(p, w, h, x + 1, y);
            int g = at(p, w, h, x - 1, y + 1), hh = at(p, w, h, x, y + 1), i = at(p, w, h, x + 1, y + 1);
            int e0 = e, e1 = e, e2 = e, e3 = e, e5 = e, e6 = e, e7 = e, e8 = e;
            if (b != hh && d != f) {
                if (d == b) e0 = d;
                if ((d == b && e != c) || (b == f && e != a)) e1 = b;
                if (b == f) e2 = f;
                if ((d == b && e != g) || (d == hh && e != a)) e3 = d;
                if ((b == f && e != i) || (hh == f && e != c)) e5 = f;
                if (d == hh) e6 = d;
                if ((d == hh && e != i) || (hh == f && e != g)) e7 = hh;
                if (hh == f) e8 = f;
            }
            int o = y * 3 * W + x * 3;
            out[o] = e0; out[o + 1] = e1; out[o + 2] = e2;
            out[o + W] = e3; out[o + W + 1] = e; out[o + W + 2] = e5;
            out[o + 2 * W] = e6; out[o + 2 * W + 1] = e7; out[o + 2 * W + 2] = e8;
        }
        return out;
    }
}
