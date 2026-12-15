package com.hcode91.pocketkiln.j2me;

/**
 * Enlarges a game picture for drawing at the runtime's scale. Smooth mode uses Scale2x and Scale3x (the AdvanceMAME
 * pixel-art scalers: edges between same-coloured pixels are rounded off instead of staying staircases), chained for 4x
 * (2x then 2x) and 6x (2x then 3x); other scales, and the blocky mode, repeat each pixel.
 */
public final class Scaler {
    private Scaler() {}

    public static int[] scale(int[] src, int w, int h, int s, boolean smooth) {
        if (s == 1) return src.clone();
        if (smooth) {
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
