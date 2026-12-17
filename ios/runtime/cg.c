/* CoreGraphics in software: bitmap contexts, images (from data providers, contexts or PNG files), the
 * drawing calls games make into their own bitmaps, and UIImage. The compositor (uikit.c) puts images that
 * layers and views show on the screen. Images and contexts are objects (CGImage, CGContext, CGDataProvider
 * classes), so CFRetain / CFRelease and a layer's contents keep them alive as they would on the iPhone. */
#include "objc.h"
#include "cg.h"
#include <math.h>
#include <zlib.h>

#define IMP(n) void IMP_##n(CPU *c)
static uint32_t S(const char *s) { return objc_sel(s); }
static float argf(CPU *c, int i) { return u2f(ARG(c, i)); }

static uint32_t cls_image, cls_context, cls_provider, cls_uiimage, cls_colorspace;
static uint32_t ui_ctx_stack[16]; static int ui_ctx_depth;

/* ------------------------------------------------------------------ pixel formats
 * CGBitmapInfo: the low 5 bits say where alpha is, bits 12-14 the byte order. Pixels are read into and
 * written from premultiplied RGBA8. */
enum { A_NONE, A_PREMUL_LAST, A_PREMUL_FIRST, A_LAST, A_FIRST, A_SKIP_LAST, A_SKIP_FIRST, A_ONLY };
typedef struct { int bpc, bpp, alpha, order, gray; } Fmt;
static Fmt fmt_of(int bpc, int bpp, uint32_t info, int gray) {
    Fmt f = {bpc, bpp, (int)(info & 0x1f), (int)((info >> 12) & 7), gray};
    return f;
}
static inline uint8_t premul(uint8_t v, uint8_t a) { return (uint8_t)((v * a + 127) / 255); }
static void read_px(const Fmt *f, const uint8_t *p, uint8_t o[4]) {
    if (f->bpp == 32 && f->bpc == 8) {
        uint8_t b[4];
        if (f->order == 2) { b[0] = p[3]; b[1] = p[2]; b[2] = p[1]; b[3] = p[0]; }   /* 32-bit little: reversed */
        else memcpy(b, p, 4);
        uint8_t r, g, bl, a;
        switch (f->alpha) {
        case A_PREMUL_FIRST: case A_FIRST: case A_SKIP_FIRST: a = b[0]; r = b[1]; g = b[2]; bl = b[3]; break;
        default: r = b[0]; g = b[1]; bl = b[2]; a = b[3]; break;
        }
        if (f->alpha == A_SKIP_FIRST || f->alpha == A_SKIP_LAST || f->alpha == A_NONE) a = 255;
        if (f->alpha == A_LAST || f->alpha == A_FIRST) { r = premul(r, a); g = premul(g, a); bl = premul(bl, a); }
        o[0] = r; o[1] = g; o[2] = bl; o[3] = a;
    } else if (f->bpp == 24) {
        o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = 255;
    } else if (f->bpp == 16 && f->bpc == 5) {   /* xRGB1555 (or RGBx5551), little or big */
        uint16_t v = f->order == 3 ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[0] | p[1] << 8);
        if (f->alpha == A_SKIP_LAST || f->alpha == A_PREMUL_LAST || f->alpha == A_LAST) v >>= 1;
        int r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        o[0] = (uint8_t)(r << 3 | r >> 2); o[1] = (uint8_t)(g << 3 | g >> 2); o[2] = (uint8_t)(b << 3 | b >> 2); o[3] = 255;
    } else if (f->bpp == 16 && f->bpc == 8) {   /* gray + alpha */
        o[0] = o[1] = o[2] = premul(p[0], p[1]); o[3] = p[1];
    } else if (f->bpp == 8) {
        if (f->alpha == A_ONLY) { o[0] = o[1] = o[2] = 0; o[3] = p[0]; }
        else { o[0] = o[1] = o[2] = p[0]; o[3] = 255; }
    } else { o[0] = o[1] = o[2] = 0; o[3] = 255; }
}
static void write_px(const Fmt *f, uint8_t *p, const uint8_t i[4]) {
    if (f->bpp == 32 && f->bpc == 8) {
        uint8_t r = i[0], g = i[1], bl = i[2], a = i[3], b[4];
        if ((f->alpha == A_LAST || f->alpha == A_FIRST) && a) {
            r = (uint8_t)(r * 255 / a); g = (uint8_t)(g * 255 / a); bl = (uint8_t)(bl * 255 / a);
        }
        if (f->alpha == A_SKIP_FIRST || f->alpha == A_SKIP_LAST || f->alpha == A_NONE) a = 255;
        switch (f->alpha) {
        case A_PREMUL_FIRST: case A_FIRST: case A_SKIP_FIRST: b[0] = a; b[1] = r; b[2] = g; b[3] = bl; break;
        default: b[0] = r; b[1] = g; b[2] = bl; b[3] = a; break;
        }
        if (f->order == 2) { p[0] = b[3]; p[1] = b[2]; p[2] = b[1]; p[3] = b[0]; } else memcpy(p, b, 4);
    } else if (f->bpp == 16 && f->bpc == 5) {
        uint16_t v = (uint16_t)((i[0] >> 3) << 10 | (i[1] >> 3) << 5 | (i[2] >> 3));
        if (f->alpha == A_SKIP_LAST || f->alpha == A_PREMUL_LAST || f->alpha == A_LAST) v = (uint16_t)(v << 1 | 1);
        else v |= 0x8000;
        if (f->order == 3) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; } else { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
    } else if (f->bpp == 8) {
        p[0] = f->alpha == A_ONLY ? i[3] : (uint8_t)((i[0] * 77 + i[1] * 150 + i[2] * 29) >> 8);
    } else if (f->bpp == 24) { p[0] = i[0]; p[1] = i[1]; p[2] = i[2]; }
}

/* ------------------------------------------------------------------ images */
struct CGImg {
    int w, h, bpr; Fmt f;
    uint8_t *host;          /* the image's own copy of its pixels, or */
    uint32_t guest;         /* pixels in the game's memory (a data provider's), read when drawn */
    uint32_t provider;      /* retained */
    uint8_t *rgba;          /* premultiplied RGBA8, top row first, for drawing and the compositor */
    int rgba_valid;
    unsigned tex;           /* the compositor's texture of it */
    unsigned serial;
};
static unsigned next_serial = 1;
CGImg *cg_image(uint32_t o) { return o && is_kind_of(o, cls_image) ? native_state(o) : NULL; }
static const uint8_t *img_row(CGImg *m, int y) { return (m->host ? m->host : M + m->guest) + (size_t)y * m->bpr; }
/* the pixels as RGBA8; an image on a provider's memory is read again each time (an emulator's screen) */
const uint8_t *cg_image_rgba(CGImg *m, int *w, int *h) {
    *w = m->w; *h = m->h;
    if (!m->rgba) m->rgba = malloc((size_t)m->w * m->h * 4);
    if (!m->rgba_valid || !m->host) {
        int step = m->f.bpp / 8;
        for (int y = 0; y < m->h; y++) {
            const uint8_t *s = img_row(m, y);
            uint8_t *d = m->rgba + (size_t)y * m->w * 4;
            for (int x = 0; x < m->w; x++) read_px(&m->f, s + x * step, d + 4 * x);
        }
        m->rgba_valid = 1;
    }
    return m->rgba;
}
int cg_image_live(CGImg *m) { return m && !m->host; }
unsigned *cg_image_tex(CGImg *m) { return &m->tex; }
void cg_forget_texture(unsigned tex);
static uint32_t image_new(int w, int h, int bpc, int bpp, int bpr, uint32_t info, int gray) {
    uint32_t o = objc_alloc(cls_image);
    CGImg *m = calloc(1, sizeof *m);
    m->w = w; m->h = h; m->bpr = bpr; m->f = fmt_of(bpc, bpp, info, gray); m->serial = next_serial++;
    set_native_state(o, m);
    return o;
}
/* an image of RGBA8 premultiplied pixels (a decoded file) */
uint32_t cg_image_from_rgba(const uint8_t *px, int w, int h) {
    uint32_t o = image_new(w, h, 8, 32, w * 4, A_PREMUL_LAST, 0);
    CGImg *m = native_state(o);
    m->host = malloc((size_t)w * h * 4); memcpy(m->host, px, (size_t)w * h * 4);
    return o;
}
NM(img_dealloc) {
    uint32_t self = SELF; CGImg *m = native_state(self);
    if (m) {
        if (m->provider) objc_send(c, m->provider, S("release"), 0);
        if (m->tex) cg_forget_texture(m->tex);
        free(m->host); free(m->rgba); free(m); set_native_state(self, NULL);
    }
    gfree(self);
}

/* data providers: {isa, info, data, size, release callback} */
IMP(_CGDataProviderCreateWithData) {
    uint32_t o = objc_alloc(cls_provider);
    ST32(o + 4, ARG(c, 0)); ST32(o + 8, ARG(c, 1)); ST32(o + 12, ARG(c, 2)); ST32(o + 16, ARG(c, 3));
    RET(c, o);
}
NM(prov_dealloc) {
    uint32_t self = SELF, cb = LD32(self + 16);
    if (cb) call_guest4(c, cb, LD32(self + 4), LD32(self + 8), LD32(self + 12), 0);
    gfree(self);
}
IMP(_CGDataProviderRelease) { if (ARG(c, 0)) objc_send(c, ARG(c, 0), S("release"), 0); }

/* CGImageCreate(w, h, bpc, bpp, bpr, space, info, provider, decode, interpolate, intent) */
IMP(_CGImageCreate) {
    int w = (int)ARG(c, 0), h = (int)ARG(c, 1), bpc = (int)ARG(c, 2), bpp = (int)ARG(c, 3), bpr = (int)ARG(c, 4);
    uint32_t cs = ARG(c, 5), info = ARG(c, 6), prov = ARG(c, 7);
    if (w <= 0 || h <= 0 || !prov) { RET(c, 0); return; }
    int gray = cs && cs == LD32(cs) ? 0 : 0;
    uint32_t o = image_new(w, h, bpc, bpp, bpr, info, gray);
    CGImg *m = native_state(o);
    m->guest = LD32(prov + 8); m->provider = prov; obj_retain(prov);
    static int told; if (told++ < 8) rt_log("[cg] image %dx%d, %d/%d bits, %d a row, info 0x%x", w, h, bpc, bpp, bpr, info);
    RET(c, o);
}
IMP(_CGImageCreateCopy) {
    CGImg *m = cg_image(ARG(c, 0));
    if (!m) { RET(c, 0); return; }
    if (!m->host) { obj_retain(ARG(c, 0)); RET(c, ARG(c, 0)); return; }   /* a provider's image is read when drawn */
    uint32_t o = image_new(m->w, m->h, m->f.bpc, m->f.bpp, m->bpr, 0, m->f.gray);
    CGImg *n = native_state(o); n->f = m->f;
    n->host = malloc((size_t)m->bpr * m->h); memcpy(n->host, m->host, (size_t)m->bpr * m->h);
    RET(c, o);
}
IMP(_CGImageCreateWithImageInRect) {   /* (image, rect) */
    CGImg *m = cg_image(ARG(c, 0));
    if (!m) { RET(c, 0); return; }
    int x = (int)floorf(argf(c, 1)), y = (int)floorf(argf(c, 2)), w = (int)ceilf(argf(c, 3)), h = (int)ceilf(argf(c, 4));
    if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
    if (x + w > m->w) w = m->w - x; if (y + h > m->h) h = m->h - y;
    if (w <= 0 || h <= 0) { RET(c, 0); return; }
    int iw, ih; const uint8_t *src = cg_image_rgba(m, &iw, &ih);
    uint8_t *px = malloc((size_t)w * h * 4);
    for (int r = 0; r < h; r++) memcpy(px + (size_t)r * w * 4, src + ((size_t)(y + r) * iw + x) * 4, (size_t)w * 4);
    uint32_t o = cg_image_from_rgba(px, w, h); free(px);
    RET(c, o);
}
/* CGImageCreateWithMask(image, mask): the mask's samples (its grey level, scaled to the image's size) become the
   image's alpha: white keeps the image, black leaves it out. An image mask (CGImageMaskCreate) is the other way
   round, but no game here makes one. */
IMP(_CGImageCreateWithMask) {
    CGImg *m = cg_image(ARG(c, 0)), *k = cg_image(ARG(c, 1));
    if (!m) { RET(c, 0); return; }
    int iw, ih; const uint8_t *src = cg_image_rgba(m, &iw, &ih);
    uint8_t *px = malloc((size_t)iw * ih * 4);
    memcpy(px, src, (size_t)iw * ih * 4);
    if (k) {
        int kw, kh; const uint8_t *ks = cg_image_rgba(k, &kw, &kh);
        for (int y = 0; y < ih; y++)
            for (int x = 0; x < iw; x++) {
                const uint8_t *kp = ks + ((size_t)(y * kh / ih) * kw + (size_t)(x * kw / iw)) * 4;
                unsigned a = kp[0];   /* premultiplied: every channel scales */
                uint8_t *d = px + ((size_t)y * iw + x) * 4;
                for (int ch = 0; ch < 4; ch++) d[ch] = (uint8_t)(d[ch] * a / 255);
            }
    }
    uint32_t o = cg_image_from_rgba(px, iw, ih); free(px);
    RET(c, o);
}
IMP(_CGImageGetWidth) { CGImg *m = cg_image(ARG(c, 0)); RET(c, m ? (uint32_t)m->w : 0); }
IMP(_CGImageGetHeight) { CGImg *m = cg_image(ARG(c, 0)); RET(c, m ? (uint32_t)m->h : 0); }
IMP(_CGImageGetBytesPerRow) { CGImg *m = cg_image(ARG(c, 0)); RET(c, m ? (uint32_t)m->bpr : 0); }
IMP(_CGImageGetBitsPerComponent) { CGImg *m = cg_image(ARG(c, 0)); RET(c, m ? (uint32_t)m->f.bpc : 0); }
IMP(_CGImageGetBitsPerPixel) { CGImg *m = cg_image(ARG(c, 0)); RET(c, m ? (uint32_t)m->f.bpp : 0); }
IMP(_CGImageGetAlphaInfo) { CGImg *m = cg_image(ARG(c, 0)); RET(c, m ? (uint32_t)m->f.alpha : 0); }
IMP(_CGImageGetBitmapInfo) { CGImg *m = cg_image(ARG(c, 0)); RET(c, m ? (uint32_t)(m->f.alpha | m->f.order << 12) : 0); }
IMP(_CGImageGetColorSpace) { RET(c, cls_colorspace); }
IMP(_CGImageRetain) { if (ARG(c, 0)) obj_retain(ARG(c, 0)); RET(c, ARG(c, 0)); }
IMP(_CGImageRelease) { if (ARG(c, 0)) objc_send(c, ARG(c, 0), S("release"), 0); }

/* ------------------------------------------------------------------ bitmap contexts */
#define GSTACK 16
typedef struct { float m[6]; float fill[4], stroke[4]; float alpha, line; } GState;
typedef struct {
    int w, h, bpr; Fmt f; uint32_t data; int own;
    GState g, stack[GSTACK]; int depth;
    float path[512][2]; int npath, sub_start;
} Ctx;
static Ctx *ctx_of(uint32_t o) { return o && is_kind_of(o, cls_context) ? native_state(o) : NULL; }
/* CGBitmapContextCreate(data, w, h, bpc, bpr, space, info) */
IMP(_CGBitmapContextCreate) {
    int w = (int)ARG(c, 1), h = (int)ARG(c, 2), bpc = (int)ARG(c, 3), bpr = (int)ARG(c, 4);
    uint32_t info = ARG(c, 6), data = ARG(c, 0);
    if (w <= 0 || h <= 0) { RET(c, 0); return; }
    int bpp = bpc == 5 ? 16 : (info & 0x1f) == A_ONLY ? bpc : (info & 0x1f) == A_NONE && bpc == 8 && bpr && bpr < w * 3 ? 8 : bpc * 4;
    if (!bpr) bpr = w * bpp / 8;
    if (bpr && bpr / w * 8 < bpp) bpp = bpr / w * 8;   /* a gray context: one byte a pixel */
    uint32_t o = objc_alloc(cls_context);
    Ctx *x = calloc(1, sizeof *x);
    x->w = w; x->h = h; x->bpr = bpr; x->f = fmt_of(bpc, bpp, info, bpp == 8);
    if (!data) { data = gcalloc(1, (uint32_t)bpr * h); x->own = 1; }
    x->data = data;
    x->g.m[0] = x->g.m[3] = 1; x->g.alpha = 1; x->g.fill[3] = 1; x->g.stroke[3] = 1; x->g.line = 1;
    set_native_state(o, x);
    static int told; if (told++ < 8) rt_log("[cg] bitmap context %dx%d, %d/%d bits, %d a row, info 0x%x", w, h, bpc, bpp, bpr, info);
    RET(c, o);
}
NM(ctx_dealloc) {
    uint32_t self = SELF; Ctx *x = native_state(self);
    if (x) { if (x->own) gfree(x->data); free(x); set_native_state(self, NULL); }
    gfree(self);
}
IMP(_CGContextRelease) { if (ARG(c, 0)) objc_send(c, ARG(c, 0), S("release"), 0); }
IMP(_CGContextRetain) { if (ARG(c, 0)) obj_retain(ARG(c, 0)); RET(c, ARG(c, 0)); }
IMP(_CGBitmapContextGetData) { Ctx *x = ctx_of(ARG(c, 0)); RET(c, x ? x->data : 0); }
IMP(_CGBitmapContextGetWidth) { Ctx *x = ctx_of(ARG(c, 0)); RET(c, x ? (uint32_t)x->w : 0); }
IMP(_CGBitmapContextGetHeight) { Ctx *x = ctx_of(ARG(c, 0)); RET(c, x ? (uint32_t)x->h : 0); }
IMP(_CGBitmapContextGetBytesPerRow) { Ctx *x = ctx_of(ARG(c, 0)); RET(c, x ? (uint32_t)x->bpr : 0); }
IMP(_CGBitmapContextCreateImage) {
    Ctx *x = ctx_of(ARG(c, 0));
    if (!x) { RET(c, 0); return; }
    uint32_t o = image_new(x->w, x->h, x->f.bpc, x->f.bpp, x->bpr, 0, x->f.gray);
    CGImg *m = native_state(o); m->f = x->f;
    m->host = malloc((size_t)x->bpr * x->h); memcpy(m->host, M + x->data, (size_t)x->bpr * x->h);
    RET(c, o);
}
/* the context's transform: user space to device pixels, device y up from the bottom row */
static void ctm_apply(const float *m, float x, float y, float *ox, float *oy) { *ox = m[0] * x + m[2] * y + m[4]; *oy = m[1] * x + m[3] * y + m[5]; }
static int ctm_invert(const float *m, float *r) {
    float det = m[0] * m[3] - m[1] * m[2];
    if (fabsf(det) < 1e-12f) return 0;
    r[0] = m[3] / det; r[1] = -m[1] / det; r[2] = -m[2] / det; r[3] = m[0] / det;
    r[4] = -(r[0] * m[4] + r[2] * m[5]); r[5] = -(r[1] * m[4] + r[3] * m[5]);
    return 1;
}
static void ctm_concat(float *m, const float *t) {   /* m = t x m */
    float r[6] = {t[0] * m[0] + t[1] * m[2], t[0] * m[1] + t[1] * m[3], t[2] * m[0] + t[3] * m[2], t[2] * m[1] + t[3] * m[3],
                  t[4] * m[0] + t[5] * m[2] + m[4], t[4] * m[1] + t[5] * m[3] + m[5]};
    memcpy(m, r, sizeof r);
}
static uint8_t *ctx_px(Ctx *x, int dx, int dy) { return M + x->data + (size_t)(x->h - 1 - dy) * x->bpr + (size_t)dx * (x->f.bpp / 8); }
static void blend(Ctx *x, int dx, int dy, const uint8_t s[4], float alpha) {
    uint8_t *p = ctx_px(x, dx, dy), d[4], o[4];
    int a = (int)(s[3] * alpha + 0.5f);
    if (a <= 0) return;
    if (a >= 255 && alpha >= 1) { write_px(&x->f, p, s); return; }
    read_px(&x->f, p, d);
    for (int k = 0; k < 4; k++) {
        int sv = (int)(s[k] * alpha + 0.5f);
        o[k] = (uint8_t)(sv + d[k] * (255 - a) / 255);
    }
    write_px(&x->f, p, o);
}
/* the device-pixel box a user-space rectangle covers */
static void dev_box(Ctx *x, float rx, float ry, float rw, float rh, int b[4]) {
    float xs[4], ys[4], pts[4][2] = {{rx, ry}, {rx + rw, ry}, {rx, ry + rh}, {rx + rw, ry + rh}};
    for (int i = 0; i < 4; i++) ctm_apply(x->g.m, pts[i][0], pts[i][1], &xs[i], &ys[i]);
    float x0 = xs[0], x1 = xs[0], y0 = ys[0], y1 = ys[0];
    for (int i = 1; i < 4; i++) { x0 = fminf(x0, xs[i]); x1 = fmaxf(x1, xs[i]); y0 = fminf(y0, ys[i]); y1 = fmaxf(y1, ys[i]); }
    b[0] = (int)floorf(x0); b[1] = (int)floorf(y0); b[2] = (int)ceilf(x1); b[3] = (int)ceilf(y1);
    if (b[0] < 0) b[0] = 0; if (b[1] < 0) b[1] = 0; if (b[2] > x->w) b[2] = x->w; if (b[3] > x->h) b[3] = x->h;
}
static void draw_image(Ctx *x, float rx, float ry, float rw, float rh, CGImg *m) {
    if (rw == 0 || rh == 0) return;
    int iw, ih; const uint8_t *src = cg_image_rgba(m, &iw, &ih);
    float inv[6]; if (!ctm_invert(x->g.m, inv)) return;
    int b[4]; dev_box(x, rx, ry, rw, rh, b);
    for (int dy = b[1]; dy < b[3]; dy++) for (int dx = b[0]; dx < b[2]; dx++) {
        float ux, uy; ctm_apply(inv, dx + 0.5f, dy + 0.5f, &ux, &uy);
        float u = (ux - rx) / rw, v = (uy - ry) / rh;
        if (u < 0 || u >= 1 || v < 0 || v >= 1) continue;
        int sx = (int)(u * iw), sy = (int)((1 - v) * ih);   /* the image's top row is at the rectangle's top */
        if (sx >= iw) sx = iw - 1; if (sy >= ih) sy = ih - 1; if (sy < 0) sy = 0;
        blend(x, dx, dy, src + ((size_t)sy * iw + sx) * 4, x->g.alpha);
    }
}
static void fill_rect(Ctx *x, float rx, float ry, float rw, float rh, const float *col) {
    float inv[6]; if (!ctm_invert(x->g.m, inv)) return;
    uint8_t s[4] = {(uint8_t)(col[0] * col[3] * 255 + .5f), (uint8_t)(col[1] * col[3] * 255 + .5f), (uint8_t)(col[2] * col[3] * 255 + .5f), (uint8_t)(col[3] * 255 + .5f)};
    int b[4]; dev_box(x, rx, ry, rw, rh, b);
    for (int dy = b[1]; dy < b[3]; dy++) for (int dx = b[0]; dx < b[2]; dx++) {
        float ux, uy; ctm_apply(inv, dx + 0.5f, dy + 0.5f, &ux, &uy);
        if (ux < rx || ux >= rx + rw || uy < ry || uy >= ry + rh) continue;
        blend(x, dx, dy, s, x->g.alpha);
    }
}
/* CGContextDrawImage(ctx, rect, image) */
IMP(_CGContextDrawImage) {
    Ctx *x = ctx_of(ARG(c, 0)); CGImg *m = cg_image(ARG(c, 5));
    if (x && m) draw_image(x, argf(c, 1), argf(c, 2), argf(c, 3), argf(c, 4), m);
}
IMP(_CGContextFillRect) { Ctx *x = ctx_of(ARG(c, 0)); if (x) fill_rect(x, argf(c, 1), argf(c, 2), argf(c, 3), argf(c, 4), x->g.fill); }
IMP(_CGContextClearRect) {
    Ctx *x = ctx_of(ARG(c, 0)); if (!x) return;
    int b[4]; dev_box(x, argf(c, 1), argf(c, 2), argf(c, 3), argf(c, 4), b);
    uint8_t z[4] = {0, 0, 0, 0};
    for (int dy = b[1]; dy < b[3]; dy++) for (int dx = b[0]; dx < b[2]; dx++) write_px(&x->f, ctx_px(x, dx, dy), z);
}
IMP(_CGContextSetFillColor) { Ctx *x = ctx_of(ARG(c, 0)); if (x && ARG(c, 1)) memcpy(x->g.fill, M + ARG(c, 1), 16); }
IMP(_CGContextSetStrokeColor) { Ctx *x = ctx_of(ARG(c, 0)); if (x && ARG(c, 1)) memcpy(x->g.stroke, M + ARG(c, 1), 16); }
IMP(_CGContextSetRGBFillColor) { Ctx *x = ctx_of(ARG(c, 0)); if (x) for (int i = 0; i < 4; i++) x->g.fill[i] = argf(c, 1 + i); }
IMP(_CGContextSetRGBStrokeColor) { Ctx *x = ctx_of(ARG(c, 0)); if (x) for (int i = 0; i < 4; i++) x->g.stroke[i] = argf(c, 1 + i); }
IMP(_CGContextSetAlpha) { Ctx *x = ctx_of(ARG(c, 0)); if (x) x->g.alpha = argf(c, 1); }
IMP(_CGContextSetLineWidth) { Ctx *x = ctx_of(ARG(c, 0)); if (x) x->g.line = argf(c, 1); }
IMP(_CGContextTranslateCTM) { Ctx *x = ctx_of(ARG(c, 0)); if (x) { float t[6] = {1, 0, 0, 1, argf(c, 1), argf(c, 2)}; ctm_concat(x->g.m, t); } }
IMP(_CGContextScaleCTM) { Ctx *x = ctx_of(ARG(c, 0)); if (x) { float t[6] = {argf(c, 1), 0, 0, argf(c, 2), 0, 0}; ctm_concat(x->g.m, t); } }
IMP(_CGContextRotateCTM) { Ctx *x = ctx_of(ARG(c, 0)); if (x) { float a = argf(c, 1), t[6] = {cosf(a), sinf(a), -sinf(a), cosf(a), 0, 0}; ctm_concat(x->g.m, t); } }
IMP(_CGContextConcatCTM) { Ctx *x = ctx_of(ARG(c, 0)); if (x) { float t[6]; for (int i = 0; i < 6; i++) t[i] = argf(c, 1 + i); ctm_concat(x->g.m, t); } }
IMP(_CGContextSaveGState) { Ctx *x = ctx_of(ARG(c, 0)); if (x && x->depth < GSTACK) x->stack[x->depth++] = x->g; }
IMP(_CGContextRestoreGState) { Ctx *x = ctx_of(ARG(c, 0)); if (x && x->depth > 0) x->g = x->stack[--x->depth]; }
/* settings that don't change what a software bitmap gets */
IMP(_CGContextSetInterpolationQuality) { (void)c; }
IMP(_CGContextSetFillColorSpace) { (void)c; }
IMP(_CGContextSetStrokeColorSpace) { (void)c; }
IMP(_CGContextSetShadowWithColor) { (void)c; }
IMP(_CGContextSetShadow) { (void)c; }
IMP(_CGContextSetRenderingIntent) { (void)c; }
IMP(_CGContextSetShouldAntialias) { (void)c; }
IMP(_CGContextSetAllowsAntialiasing) { (void)c; }
IMP(_CGContextSetBlendMode) { (void)c; }
/* paths: points kept in device space, filled as a polygon */
static void path_add(Ctx *x, float ux, float uy) { if (x->npath < 512) { ctm_apply(x->g.m, ux, uy, &x->path[x->npath][0], &x->path[x->npath][1]); x->npath++; } }
IMP(_CGContextBeginPath) { Ctx *x = ctx_of(ARG(c, 0)); if (x) x->npath = x->sub_start = 0; }
IMP(_CGContextMoveToPoint) { Ctx *x = ctx_of(ARG(c, 0)); if (x) { x->sub_start = x->npath; path_add(x, argf(c, 1), argf(c, 2)); } }
IMP(_CGContextAddLineToPoint) { Ctx *x = ctx_of(ARG(c, 0)); if (x) path_add(x, argf(c, 1), argf(c, 2)); }
IMP(_CGContextAddArcToPoint) { Ctx *x = ctx_of(ARG(c, 0)); if (x) path_add(x, argf(c, 1), argf(c, 2)); }   /* the corner: a rounded rectangle is filled square */
IMP(_CGContextClosePath) { (void)c; }
IMP(_CGContextAddRect) {
    Ctx *x = ctx_of(ARG(c, 0)); if (!x) return;
    float rx = argf(c, 1), ry = argf(c, 2), rw = argf(c, 3), rh = argf(c, 4);
    x->sub_start = x->npath;
    path_add(x, rx, ry); path_add(x, rx + rw, ry); path_add(x, rx + rw, ry + rh); path_add(x, rx, ry + rh);
}
IMP(_CGContextFillPath) {
    Ctx *x = ctx_of(ARG(c, 0)); if (!x || x->npath < 3) { if (x) x->npath = 0; return; }
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (int i = 0; i < x->npath; i++) { x0 = fminf(x0, x->path[i][0]); x1 = fmaxf(x1, x->path[i][0]); y0 = fminf(y0, x->path[i][1]); y1 = fmaxf(y1, x->path[i][1]); }
    const float *col = x->g.fill;
    uint8_t s[4] = {(uint8_t)(col[0] * col[3] * 255 + .5f), (uint8_t)(col[1] * col[3] * 255 + .5f), (uint8_t)(col[2] * col[3] * 255 + .5f), (uint8_t)(col[3] * 255 + .5f)};
    for (int dy = (int)fmaxf(0, floorf(y0)); dy < (int)fminf((float)x->h, ceilf(y1)); dy++)
        for (int dx = (int)fmaxf(0, floorf(x0)); dx < (int)fminf((float)x->w, ceilf(x1)); dx++) {
            float px = dx + .5f, py = dy + .5f; int in = 0;
            for (int i = 0, j = x->npath - 1; i < x->npath; j = i++) {
                float *a = x->path[i], *b = x->path[j];
                if ((a[1] > py) != (b[1] > py) && px < (b[0] - a[0]) * (py - a[1]) / (b[1] - a[1]) + a[0]) in = !in;
            }
            if (in) blend(x, dx, dy, s, x->g.alpha);
        }
    x->npath = 0;
}
IMP(_CGContextStrokePath) { Ctx *x = ctx_of(ARG(c, 0)); if (x) x->npath = 0; }
IMP(_CGContextStrokeLineSegments) {   /* (ctx, points, count): pairs of points */
    Ctx *x = ctx_of(ARG(c, 0)); if (!x) return;
    uint32_t pts = ARG(c, 1), n = ARG(c, 2);
    const float *col = x->g.stroke;
    uint8_t s[4] = {(uint8_t)(col[0] * col[3] * 255 + .5f), (uint8_t)(col[1] * col[3] * 255 + .5f), (uint8_t)(col[2] * col[3] * 255 + .5f), (uint8_t)(col[3] * 255 + .5f)};
    for (uint32_t i = 0; i + 1 < n; i += 2) {
        float ax, ay, bx, by;
        ctm_apply(x->g.m, u2f(LD32(pts + 8 * i)), u2f(LD32(pts + 8 * i + 4)), &ax, &ay);
        ctm_apply(x->g.m, u2f(LD32(pts + 8 * i + 8)), u2f(LD32(pts + 8 * i + 12)), &bx, &by);
        int steps = (int)fmaxf(fabsf(bx - ax), fabsf(by - ay)) + 1;
        for (int k = 0; k <= steps; k++) {
            int px = (int)(ax + (bx - ax) * k / steps), py = (int)(ay + (by - ay) * k / steps);
            if (px >= 0 && py >= 0 && px < x->w && py < x->h) blend(x, px, py, s, x->g.alpha);
        }
    }
}
/* UIKit's current context: a stack */
IMP(_UIGraphicsPushContext) { if (ui_ctx_depth < 16) ui_ctx_stack[ui_ctx_depth++] = ARG(c, 0); }
IMP(_UIGraphicsPopContext) { if (ui_ctx_depth > 0) ui_ctx_depth--; }
IMP(_UIGraphicsGetCurrentContext) { RET(c, ui_ctx_depth ? ui_ctx_stack[ui_ctx_depth - 1] : 0); }
IMP(_CGColorSpaceCreateDeviceGray) { RET(c, cls_colorspace); }
/* a colour object: UIColor's {isa, r, g, b, a} */
IMP(_CGContextSetFillColorWithColor) { Ctx *x = ctx_of(ARG(c, 0)); uint32_t k = ARG(c, 1); if (x && k > 16) for (int i = 0; i < 4; i++) x->g.fill[i] = u2f(LD32(k + 4 + 4 * i)); }
IMP(_CGContextSetStrokeColorWithColor) { Ctx *x = ctx_of(ARG(c, 0)); uint32_t k = ARG(c, 1); if (x && k > 16) for (int i = 0; i < 4; i++) x->g.stroke[i] = u2f(LD32(k + 4 + 4 * i)); }
/* UIGraphicsBeginImageContext(size): a context of that many points, UIKit's way up, made current */
static uint32_t image_ctx[8]; static int image_ctx_n;
static void begin_image_context(CPU *c, float w, float h) {
    uint32_t saved[16]; memcpy(saved, c->r, sizeof saved);
    int iw = (int)ceilf(w), ih = (int)ceilf(h);
    c->r[0] = 0; c->r[1] = (uint32_t)iw; c->r[2] = (uint32_t)ih; c->r[3] = 8;
    uint32_t sp = c->r[13]; c->r[13] -= 16; ST32(c->r[13], (uint32_t)iw * 4); ST32(c->r[13] + 4, 0); ST32(c->r[13] + 8, A_PREMUL_LAST);
    IMP__CGBitmapContextCreate(c);
    uint32_t ctx = c->r[0]; c->r[13] = sp;
    Ctx *x = ctx_of(ctx);
    if (x) { float t[6] = {1, 0, 0, -1, 0, (float)ih}; ctm_concat(x->g.m, t); }
    if (image_ctx_n < 8) image_ctx[image_ctx_n++] = ctx;
    if (ui_ctx_depth < 16) ui_ctx_stack[ui_ctx_depth++] = ctx;
    memcpy(c->r, saved, sizeof saved);
}
IMP(_UIRectFill) {   /* (rect): the current context, its fill colour */
    Ctx *x = ui_ctx_depth ? ctx_of(ui_ctx_stack[ui_ctx_depth - 1]) : NULL;
    if (x) fill_rect(x, argf(c, 0), argf(c, 1), argf(c, 2), argf(c, 3), x->g.fill);
}
IMP(_UIGraphicsBeginImageContext) { begin_image_context(c, argf(c, 0), argf(c, 1)); }
IMP(_UIGraphicsBeginImageContextWithOptions) { begin_image_context(c, argf(c, 0), argf(c, 1)); }
IMP(_UIGraphicsEndImageContext) {
    if (!image_ctx_n) return;
    uint32_t ctx = image_ctx[--image_ctx_n];
    if (ui_ctx_depth && ui_ctx_stack[ui_ctx_depth - 1] == ctx) ui_ctx_depth--;
    if (ctx) objc_send(c, ctx, S("release"), 0);
}
IMP(_UIGraphicsGetImageFromCurrentImageContext) {
    uint32_t ctx = image_ctx_n ? image_ctx[image_ctx_n - 1] : 0;
    if (!ctx) { RET(c, 0); return; }
    c->r[0] = ctx; IMP__CGBitmapContextCreateImage(c);
    uint32_t img = c->r[0], o = objc_alloc(cls_uiimage);
    ST32(o + 4, img); ST32(o + 8, f2u(1));
    RET(c, autorelease(o));
}

/* ------------------------------------------------------------------ PNG files (and Apple's "CgBI" ones:
 * raw deflate, BGRA, already premultiplied) */
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static int paeth(int a, int b, int c) { int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c); return pa <= pb && pa <= pc ? a : pb <= pc ? b : c; }
uint8_t *png_decode(const uint8_t *d, size_t n, int *ow, int *oh) {
    if (n < 33 || memcmp(d, "\x89PNG", 4)) return NULL;
    size_t at = 8; int w = 0, h = 0, depth = 0, type = 0, interlace = 0, cgbi = 0;
    uint8_t pal[256][4]; int npal = 0; memset(pal, 255, sizeof pal);
    uint8_t *z = NULL; size_t zn = 0;
    while (at + 12 <= n) {
        uint32_t len = be32(d + at); const uint8_t *t = d + at + 4, *body = d + at + 8;
        if (at + 12 + len > n) break;
        if (!memcmp(t, "CgBI", 4)) cgbi = 1;
        else if (!memcmp(t, "IHDR", 4)) { w = (int)be32(body); h = (int)be32(body + 4); depth = body[8]; type = body[9]; interlace = body[12]; }
        else if (!memcmp(t, "PLTE", 4)) { npal = (int)(len / 3); for (int i = 0; i < npal && i < 256; i++) { pal[i][0] = body[3 * i]; pal[i][1] = body[3 * i + 1]; pal[i][2] = body[3 * i + 2]; } }
        else if (!memcmp(t, "tRNS", 4) && type == 3) { for (uint32_t i = 0; i < len && i < 256; i++) pal[i][3] = body[i]; }
        else if (!memcmp(t, "IDAT", 4)) { z = realloc(z, zn + len); memcpy(z + zn, body, len); zn += len; }
        else if (!memcmp(t, "IEND", 4)) break;
        at += 12 + len;
    }
    if (!w || !h || !z || interlace || depth > 8 || w > 8192 || h > 8192) { free(z); return NULL; }
    int ch = type == 0 ? 1 : type == 2 ? 3 : type == 3 ? 1 : type == 4 ? 2 : 4;
    int bpp_bits = ch * depth, stride = (w * bpp_bits + 7) / 8, pb = (bpp_bits + 7) / 8;
    size_t raw_n = (size_t)(stride + 1) * h;
    uint8_t *raw = malloc(raw_n);
    z_stream s; memset(&s, 0, sizeof s);
    inflateInit2(&s, cgbi ? -15 : 15);
    s.next_in = z; s.avail_in = (uInt)zn; s.next_out = raw; s.avail_out = (uInt)raw_n;
    inflate(&s, Z_FINISH); inflateEnd(&s); free(z);
    uint8_t *out = malloc((size_t)w * h * 4), *prev = calloc(1, (size_t)stride);
    for (int y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * (stride + 1), f = row[0], *cur = row + 1;
        for (int i = 0; i < stride; i++) {
            int a = i >= pb ? cur[i - pb] : 0, b = prev[i], cc = i >= pb ? prev[i - pb] : 0;
            switch (f) { case 1: cur[i] += a; break; case 2: cur[i] += b; break; case 3: cur[i] += (a + b) / 2; break; case 4: cur[i] += paeth(a, b, cc); break; }
        }
        for (int x = 0; x < w; x++) {
            uint8_t *o = out + ((size_t)y * w + x) * 4;
            if (depth == 8) {
                const uint8_t *p = cur + x * ch;
                switch (type) {
                case 0: o[0] = o[1] = o[2] = p[0]; o[3] = 255; break;
                case 2: o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = 255; break;
                case 3: memcpy(o, pal[p[0]], 4); break;
                case 4: o[0] = o[1] = o[2] = p[0]; o[3] = p[1]; break;
                default: memcpy(o, p, 4); break;
                }
            } else {   /* 1, 2 or 4 bits: gray or palette */
                int v = (cur[(x * depth) / 8] >> (8 - depth - (x * depth) % 8)) & ((1 << depth) - 1);
                if (type == 3) memcpy(o, pal[v], 4); else { o[0] = o[1] = o[2] = (uint8_t)(v * 255 / ((1 << depth) - 1)); o[3] = 255; }
            }
            if (cgbi) { uint8_t t = o[0]; o[0] = o[2]; o[2] = t; }     /* BGRA, premultiplied already */
            else if (o[3] != 255) { o[0] = premul(o[0], o[3]); o[1] = premul(o[1], o[3]); o[2] = premul(o[2], o[3]); }
        }
        memcpy(prev, cur, (size_t)stride);
    }
    free(prev); free(raw);
    *ow = w; *oh = h;
    return out;
}

/* ------------------------------------------------------------------ UIImage {isa, CGImage, scale} */
extern char rt_bundle_path[1024];
static uint32_t uiimage_from_file(const char *path, float scale) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)n);
    if (fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(d); return 0; }
    fclose(f);
    int w, h; uint8_t *px = png_decode(d, (size_t)n, &w, &h); free(d);
    if (!px) { rt_log("[cg] %s: not a PNG this can read", path); return 0; }
    uint32_t img = cg_image_from_rgba(px, w, h); free(px);
    uint32_t o = objc_alloc(cls_uiimage);
    ST32(o + 4, img); ST32(o + 8, f2u(scale));
    return o;
}
/* a resource name: tried as given, with "@2x" (a retina picture, half its pixels a point), and with ".png" */
static uint32_t uiimage_named(const char *name) {
    char base[1024], path[2048];
    snprintf(base, sizeof base, "%s", name);
    char *dot = strrchr(base, '.'), ext[16] = ".png";
    if (dot && strlen(dot) < sizeof ext && !strchr(dot, '/')) { snprintf(ext, sizeof ext, "%s", dot); *dot = 0; }
    const char *pre = name[0] == '/' ? "" : rt_bundle_path, *sep = name[0] == '/' ? "" : "/";
    snprintf(path, sizeof path, "%s%s%s@2x%s", pre, sep, base, ext);
    uint32_t o = uiimage_from_file(path, 2);
    if (!o) { snprintf(path, sizeof path, "%s%s%s%s", pre, sep, base, ext); o = uiimage_from_file(path, 1); }
    if (!o) { snprintf(path, sizeof path, "%s%s%s~iphone%s", pre, sep, base, ext); o = uiimage_from_file(path, 1); }
    if (!o) rt_log("[cg] no picture %s", name);
    return o;
}
uint32_t cg_uiimage_named(const char *name) { return uiimage_named(name); }
uint32_t cg_uiimage_cgimage(uint32_t ui) { return ui && is_kind_of(ui, cls_uiimage) ? LD32(ui + 4) : 0; }
float cg_uiimage_scale(uint32_t ui) { return ui && is_kind_of(ui, cls_uiimage) ? u2f(LD32(ui + 8)) : 1; }
NM(ui_named) { static HMap cache; uint64_t v; const char *n = ns_cstr(c->r[2]);
    uint32_t h = 2166136261u; for (const char *p = n; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    if (hmap_get(&cache, h, &v)) { c->r[0] = (uint32_t)v; return; }
    uint32_t o = uiimage_named(n); if (o) hmap_put(&cache, h, o);   /* imageNamed: keeps them */
    c->r[0] = o; }
NM(ui_with_file) { uint32_t o = c->r[2] ? uiimage_named(ns_cstr(c->r[2])) : 0; c->r[0] = o ? autorelease(o) : 0; }
NM(ui_init_file) { uint32_t o = c->r[2] ? uiimage_named(ns_cstr(c->r[2])) : 0; gfree(SELF); c->r[0] = o; }
NM(ui_with_cgimage) { uint32_t o = objc_alloc(cls_uiimage); if (c->r[2]) obj_retain(c->r[2]); ST32(o + 4, c->r[2]); ST32(o + 8, f2u(1)); c->r[0] = autorelease(o); }
NM(ui_cgimage) { c->r[0] = LD32(SELF + 4); }
NM(ui_scale) { RETF(c, u2f(LD32(SELF + 8)) > 0 ? u2f(LD32(SELF + 8)) : 1); }
NM(ui_size) {   /* a CGSize comes back through memory: r0 is where, r1 the image */
    uint32_t self = c->r[1];
    CGImg *m = cg_image(LD32(self + 4)); float s = u2f(LD32(self + 8)); if (s <= 0) s = 1;
    ST32(c->r[0], f2u(m ? m->w / s : 0)); ST32(c->r[0] + 4, f2u(m ? m->h / s : 0));
}
NM(ui_dealloc) { uint32_t self = SELF; if (LD32(self + 4)) objc_send(c, LD32(self + 4), S("release"), 0); gfree(self); }
NM(ui_stretch) { c->r[0] = SELF; }   /* stretchableImageWithLeftCapWidth:topCapHeight: : the same picture */
IMP(_UIImagePNGRepresentation) { RET(c, 0); }

static NClass *K;
#define DEF(sel, fn) native_method(K, sel, fn)
void cg_setup(void) {
    K = native_class("CGImage", "NSObject", 8); cls_image = native_class_addr(K); DEF("dealloc", img_dealloc);
    K = native_class("CGContext", "NSObject", 8); cls_context = native_class_addr(K); DEF("dealloc", ctx_dealloc);
    K = native_class("CGDataProvider", "NSObject", 20); cls_provider = native_class_addr(K); DEF("dealloc", prov_dealloc);
    K = native_class("CGColorSpaceGray", "NSObject", 8); cls_colorspace = objc_alloc(native_class_addr(K));
    K = native_class("UIImage", "NSObject", 12); cls_uiimage = native_class_addr(K);
    DEF("+imageNamed:", ui_named); DEF("+imageWithContentsOfFile:", ui_with_file); DEF("initWithContentsOfFile:", ui_init_file);
    DEF("+imageWithCGImage:", ui_with_cgimage); DEF("CGImage", ui_cgimage); DEF("scale", ui_scale); DEF("size", ui_size);
    DEF("dealloc", ui_dealloc); DEF("stretchableImageWithLeftCapWidth:topCapHeight:", ui_stretch);
    DEF("resizableImageWithCapInsets:", ui_stretch);
}
