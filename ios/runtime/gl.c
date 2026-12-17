/* The GL calls that need more than a pointer translation: the window framebuffer, the viewport
 * (the game draws for a 480x320 screen), queries, and PVRTC textures. */
#include "rt.h"
#include <pthread.h>
const char *gl_last_call = "(none)";
void gl_check_errors(const char *where);
int gl_server_virtual(void);
void gl_virtual_begin(void);
void gl_virtual_end(void);
#include <GLES/gl.h>
#include <GLES/glext.h>

void gl_load_generated(void);
void gl_call_tex_image(uint32_t t, uint32_t l, uint32_t f, uint32_t w, uint32_t h, uint32_t b, uint32_t ff, uint32_t ty, const void *px);
void pvrtc_decode(const uint8_t *src, int w, int h, int bpp, uint8_t *rgba);

static void (*p_glViewport)(GLint, GLint, GLsizei, GLsizei);
static void (*p_glScissor)(GLint, GLint, GLsizei, GLsizei);
static void (*p_glGetIntegerv)(GLenum, GLint *);
static const GLubyte *(*p_glGetString)(GLenum);
static void (*p_glGetPointerv)(GLenum, void **);
static void (*p_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
static void (*p_glCompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *);
static void (*p_glBindFramebufferOES)(GLenum, GLuint);
static void (*p_glClear)(GLbitfield);
static void (*p_glDisable)(GLenum);
static void (*p_glEnable)(GLenum);
static GLboolean (*p_glIsEnabled)(GLenum);

/* the game's logical surface and the real one */
static int log_w = 320, log_h = 480, surf_w = 320, surf_h = 480;
static float sc = 1; static int off_x, off_y;
static int vp[4];

/* A landscape game that keeps a portrait screen draws its picture turned on its side and expects the
 * iPhone to be held sideways. Then the picture is turned back for the landscape window: wanted_turn
 * is 1 for "home button on the right" (the picture is turned anticlockwise), -1 for the left; it
 * applies while the game's screen is portrait (turn). The turn is done in the projection matrix,
 * with the viewport and scissor boxes turned to match, so nothing is drawn twice. */
static int wanted_turn, turn;
static int matrix_mode = GL_MODELVIEW;
static void update_turn(void);

void gl_set_surface(int w, int h) {
    surf_w = w; surf_h = h;
    update_turn();
    int dw = turn ? log_h : log_w, dh = turn ? log_w : log_h;   /* the picture as shown */
    float sx = (float)w / dw, sy = (float)h / dh;
    sc = sx < sy ? sx : sy;
    off_x = (int)((w - dw * sc) / 2); off_y = (int)((h - dh * sc) / 2);
}
void gl_set_logical(int w, int h) { log_w = w; log_h = h; gl_set_surface(surf_w, surf_h); }
void gl_logical(int *w, int *h) { *w = log_w; *h = log_h; }
void gl_to_logical(float x, float y, float *lx, float *ly) {   /* window pixels (top-left origin) -> points */
    float dx = (x - off_x) / sc, dy = (y - off_y) / sc;      /* in the picture as shown */
    if (turn > 0) { *lx = log_w - dy; *ly = dx; }
    else if (turn < 0) { *lx = dy; *ly = log_h - dx; }
    else { *lx = dx; *ly = dy; }
}
/* a box in the game's framebuffer (bottom-left origin) -> the window */
extern int gl_es2;   /* gl2.c: an OpenGL ES 2 game draws into its own offscreen window, turned at present */
void gl2_present(void); void gl2_window_storage(int w, int h);
void gl_present_box(int *t, int *x, int *y, int *w, int *h, int *lw, int *lh) {
    *t = turn; *x = off_x; *y = off_y; *lw = log_w; *lh = log_h;
    *w = (int)((turn ? log_h : log_w) * sc + 0.5f); *h = (int)((turn ? log_w : log_h) * sc + 0.5f);
}
static void box_to_window(int x, int y, int w, int h, int out[4]) {
    if (gl_es2) {   /* the game's own, made bigger by the render resolution while it draws into the window (gl2.c) */
        extern int gl2_window_scale(void);
        int k = gl2_window_scale();
        out[0] = x * k; out[1] = y * k; out[2] = w * k; out[3] = h * k;
        return;
    }
    int bx = x, by = y, bw = w, bh = h;
    if (turn > 0) { bx = log_h - (y + h); by = x; bw = h; bh = w; }
    else if (turn < 0) { bx = y; by = log_w - (x + w); bw = h; bh = w; }
    out[0] = off_x + (int)(bx * sc); out[1] = off_y + (int)(by * sc);
    out[2] = (int)(bw * sc + 0.5f); out[3] = (int)(bh * sc + 0.5f);
}

void gl_init(void) {
#define L(n) p_##n = platform_gl_proc(#n)
    L(glViewport); L(glScissor); L(glGetIntegerv); L(glGetString); L(glGetPointerv); L(glReadPixels);
    L(glCompressedTexImage2D); L(glBindFramebufferOES); L(glClear); L(glDisable); L(glEnable); L(glIsEnabled);
    gl_load_generated();
}

static int fb_real_bound;
void IMP__glViewport(CPU *c) {
    if (fb_real_bound) { p_glViewport((GLint)ARG(c, 0), (GLint)ARG(c, 1), (GLsizei)ARG(c, 2), (GLsizei)ARG(c, 3)); return; }
    vp[0] = (int)ARG(c, 0); vp[1] = (int)ARG(c, 1); vp[2] = (int)ARG(c, 2); vp[3] = (int)ARG(c, 3);
    int r[4]; box_to_window(vp[0], vp[1], vp[2], vp[3], r);
    p_glViewport(r[0], r[1], r[2], r[3]);
}

/* clears fill the whole window, so the bars stay black; the game's clear covers only its area */
void IMP__glClear(CPU *c) {
    if (gl_es2 || fb_real_bound) { p_glClear(ARG(c, 0)); return; }
    int had = p_glIsEnabled(GL_SCISSOR_TEST);
    p_glEnable(GL_SCISSOR_TEST);
    int r[4]; box_to_window(0, 0, log_w, log_h, r);
    p_glScissor(r[0], r[1], r[2], r[3]);
    p_glClear(ARG(c, 0));
    if (!had) p_glDisable(GL_SCISSOR_TEST);
}

/* framebuffers (OpenGL ES 1): the framebuffer the game makes with the window's renderbuffer is the window; any
 * other (render to texture: Asphalt 4's 512x512 one) is a real framebuffer object, made when the game first binds
 * it and dropped again if the window's renderbuffer turns up on it. Renderbuffers other than the window's become
 * real ones when they're attached to a real framebuffer. While a real one is bound, viewports, scissors and clears
 * are the game's own (no fitting to the window). */
static uint32_t next_name = 1;
static void gen_names(CPU *c) { uint32_t n = ARG(c, 0), p = ARG(c, 1); for (uint32_t i = 0; i < n; i++) ST32(p + 4 * i, next_name++); }
#define NFB 64
static struct { uint32_t name, real; int window; } fbs[NFB];
static struct { uint32_t name, real, fmt, w, h; } rbs[NFB];
static uint32_t bound_fb, bound_rb, window_rb;
static void fbo_check_depth(int r, uint32_t att);
/* fb_real_bound (above): a real framebuffer is bound, the game's viewport as it is */
static void *glp(const char *a, const char *b) { void *p = platform_gl_proc(a); return p ? p : platform_gl_proc(b); }
static void (*f_gen_fb)(GLsizei, GLuint *), (*f_del_fb)(GLsizei, const GLuint *), (*f_gen_rb)(GLsizei, GLuint *),
            (*f_del_rb)(GLsizei, const GLuint *), (*f_bind_rb)(GLenum, GLuint), (*f_rb_storage)(GLenum, GLenum, GLsizei, GLsizei),
            (*f_fb_rb)(GLenum, GLenum, GLenum, GLuint);
static GLenum (*f_check)(GLenum);
static void fb_procs(void) {
    if (f_gen_fb) return;
    f_gen_fb = glp("glGenFramebuffersOES", "glGenFramebuffers"); f_del_fb = glp("glDeleteFramebuffersOES", "glDeleteFramebuffers");
    f_gen_rb = glp("glGenRenderbuffersOES", "glGenRenderbuffers"); f_del_rb = glp("glDeleteRenderbuffersOES", "glDeleteRenderbuffers");
    f_bind_rb = glp("glBindRenderbufferOES", "glBindRenderbuffer"); f_rb_storage = glp("glRenderbufferStorageOES", "glRenderbufferStorage");
    f_fb_rb = glp("glFramebufferRenderbufferOES", "glFramebufferRenderbuffer"); f_check = glp("glCheckFramebufferStatusOES", "glCheckFramebufferStatus");
}
static int fb_slot(uint32_t name, int make) {
    for (int i = 0; i < NFB; i++) if (fbs[i].name == name) return i;
    if (!make) return -1;
    for (int i = 0; i < NFB; i++) if (!fbs[i].name) { fbs[i].name = name; fbs[i].real = 0; fbs[i].window = 0; return i; }
    return -1;
}
static int rb_slot(uint32_t name, int make) {
    for (int i = 0; i < NFB; i++) if (rbs[i].name == name) return i;
    if (!make) return -1;
    for (int i = 0; i < NFB; i++) if (!rbs[i].name) { memset(&rbs[i], 0, sizeof rbs[i]); rbs[i].name = name; return i; }
    return -1;
}
unsigned platform_default_framebuffer(void);
static void bind_window_fb(void) { fb_real_bound = 0; if (p_glBindFramebufferOES) p_glBindFramebufferOES(GL_FRAMEBUFFER_OES, platform_default_framebuffer()); }
/* an OpenGL ES 2 game's OES calls are the real thing (gl2.c) */
void IMP__glGenFramebuffers(CPU *c); void IMP__glGenRenderbuffers(CPU *c); void IMP__glDeleteFramebuffers(CPU *c);
void IMP__glDeleteRenderbuffers(CPU *c); void IMP__glBindFramebuffer(CPU *c); void IMP__glBindRenderbuffer(CPU *c);
void IMP__glRenderbufferStorage(CPU *c); void IMP__glFramebufferRenderbuffer(CPU *c);
void IMP__glGetRenderbufferParameteriv(CPU *c); void IMP__glCheckFramebufferStatus(CPU *c);
void IMP__glGenFramebuffersOES(CPU *c) { if (gl_es2) { IMP__glGenFramebuffers(c); return; } gen_names(c); }
void IMP__glGenRenderbuffersOES(CPU *c) { if (gl_es2) { IMP__glGenRenderbuffers(c); return; } gen_names(c); }
void IMP__glDeleteFramebuffersOES(CPU *c) {
    if (gl_es2) { IMP__glDeleteFramebuffers(c); return; }
    fb_procs();
    for (uint32_t i = 0; i < ARG(c, 0); i++) {
        int k = fb_slot(LD32(ARG(c, 1) + 4 * i), 0);
        if (k < 0) continue;
        if (fbs[k].real && f_del_fb) { GLuint r = fbs[k].real; f_del_fb(1, &r); }
        if (bound_fb == fbs[k].name) { bound_fb = 0; bind_window_fb(); }
        fbs[k].name = 0;
    }
}
void IMP__glDeleteRenderbuffersOES(CPU *c) {
    if (gl_es2) { IMP__glDeleteRenderbuffers(c); return; }
    fb_procs();
    for (uint32_t i = 0; i < ARG(c, 0); i++) {
        int k = rb_slot(LD32(ARG(c, 1) + 4 * i), 0);
        if (k < 0) continue;
        if (rbs[k].real && f_del_rb) { GLuint r = rbs[k].real; f_del_rb(1, &r); }
        rbs[k].name = 0;
    }
}
void IMP__glBindFramebufferOES(CPU *c) {
    if (gl_es2) { IMP__glBindFramebuffer(c); return; }
    fb_procs();
    uint32_t name = ARG(c, 1);
    bound_fb = name;
    int k = name ? fb_slot(name, 1) : -1;
    if (k < 0 || fbs[k].window || !f_gen_fb) { bind_window_fb(); return; }
    if (!fbs[k].real) { GLuint r = 0; f_gen_fb(1, &r); fbs[k].real = r; }
    p_glBindFramebufferOES(GL_FRAMEBUFFER_OES, fbs[k].real);
    fb_real_bound = 1;
}
void IMP__glBindRenderbufferOES(CPU *c) { if (gl_es2) { IMP__glBindRenderbuffer(c); return; } bound_rb = ARG(c, 1); }
void IMP__glRenderbufferStorageOES(CPU *c) {
    if (gl_es2) { IMP__glRenderbufferStorage(c); return; }
    rt_log("[gl] renderbuffer storage %ux%u", ARG(c, 2), ARG(c, 3));
    int k = rb_slot(bound_rb, 1);
    if (k >= 0) { rbs[k].fmt = ARG(c, 1); rbs[k].w = ARG(c, 2); rbs[k].h = ARG(c, 3); }
}
void IMP__glFramebufferRenderbufferOES(CPU *c) {   /* (target, attachment, rb target, renderbuffer) */
    if (gl_es2) { IMP__glFramebufferRenderbuffer(c); return; }
    fb_procs();
    uint32_t rb = ARG(c, 3);
    int k = bound_fb ? fb_slot(bound_fb, 1) : -1;
    if (k < 0) return;
    if (rb && rb == window_rb) {   /* this one is the window */
        if (fbs[k].real && f_del_fb) { GLuint r = fbs[k].real; f_del_fb(1, &r); fbs[k].real = 0; }
        fbs[k].window = 1;
        bind_window_fb();
        return;
    }
    if (fbs[k].window || !fbs[k].real || !f_fb_rb) return;
    int r = rb_slot(rb, 0);
    if (r < 0 || !rbs[r].w) return;
    if (!rbs[r].real) {
        GLuint n = 0; f_gen_rb(1, &n); rbs[r].real = n;
        f_bind_rb(GL_RENDERBUFFER_OES, n);
        uint32_t fmt = rbs[r].fmt;
        if (fmt == 0x81A6 || fmt == 0x81A7) fmt = 0x81A5;   /* DEPTH_COMPONENT24/32 -> 16 if the driver lacks them */
        f_rb_storage(GL_RENDERBUFFER_OES, rbs[r].fmt, (GLsizei)rbs[r].w, (GLsizei)rbs[r].h);
        if (((GLenum (*)(void))platform_gl_proc("glGetError"))() != 0) f_rb_storage(GL_RENDERBUFFER_OES, fmt, (GLsizei)rbs[r].w, (GLsizei)rbs[r].h);
    }
    f_fb_rb(GL_FRAMEBUFFER_OES, ARG(c, 1), GL_RENDERBUFFER_OES, rbs[r].real);
    fbo_check_depth(r, ARG(c, 1));
}
void gl_window_renderbuffer(void) {
    if (gl_es2) { extern int ios_render_scale(void); int k = ios_render_scale(); gl2_window_storage(log_w * k, log_h * k); return; }
    window_rb = bound_rb;
    rt_log("[gl] window renderbuffer %dx%d", log_w, log_h);
}

void IMP__glGetIntegerv(CPU *c) {
    uint32_t pname = ARG(c, 0), out = ARG(c, 1);
    if (pname == GL_VIEWPORT && !gl_es2) { for (int i = 0; i < 4; i++) ST32(out + 4 * i, (uint32_t)vp[i]); return; }
    if (pname == GL_RENDERBUFFER_WIDTH_OES) { ST32(out, (uint32_t)log_w); return; }
    if (pname == GL_RENDERBUFFER_HEIGHT_OES) { ST32(out, (uint32_t)log_h); return; }
    GLint tmp[16] = {0};
    p_glGetIntegerv(pname, tmp);
    int n = pname == GL_SCISSOR_BOX ? 4 : pname == GL_MAX_VIEWPORT_DIMS ? 2 : 1;
    for (int i = 0; i < n; i++) ST32(out + 4 * i, (uint32_t)tmp[i]);
}

static uint32_t gl_strings[8];
void IMP__glGetString(CPU *c) {
    uint32_t name = ARG(c, 0), k = name & 7;
    if (!gl_strings[k]) {
        const char *s = (const char *)p_glGetString(name);
        if (gl_es2) {   /* what an iPad of the time reported; the shader version and limits are the phone's */
            if (name == GL_EXTENSIONS) s = "GL_OES_depth24 GL_OES_depth_texture GL_OES_element_index_uint GL_OES_fbo_render_mipmap GL_OES_mapbuffer "
                "GL_OES_packed_depth_stencil GL_OES_rgb8_rgba8 GL_OES_standard_derivatives GL_OES_texture_float "
                "GL_OES_texture_half_float GL_OES_vertex_array_object GL_EXT_blend_minmax GL_EXT_discard_framebuffer "
                "GL_EXT_map_buffer_range GL_EXT_occlusion_query_boolean GL_EXT_read_format_bgra GL_EXT_texture_filter_anisotropic "
                "GL_EXT_texture_rg GL_EXT_texture_storage GL_APPLE_framebuffer_multisample GL_APPLE_sync "
                "GL_APPLE_texture_format_BGRA8888 GL_APPLE_texture_max_level GL_IMG_read_format GL_IMG_texture_compression_pvrtc";
            if (name == GL_RENDERER) s = "PowerVR SGX 554";
            if (name == GL_VENDOR) s = "Imagination Technologies";
            if (name == GL_VERSION) s = "OpenGL ES 2.0 IMGSGX554-97.7";
            if (name == 0x8B8C) s = "OpenGL ES GLSL ES 1.00";
        } else if (name == GL_EXTENSIONS) s = "GL_OES_framebuffer_object GL_IMG_texture_compression_pvrtc GL_OES_blend_subtract "
                                    "GL_OES_matrix_palette GL_IMG_read_format GL_IMG_texture_format_BGRA8888";
        else if (name == GL_RENDERER) s = "PowerVR MBX";   /* OpenGL ES 1 games: the original iPhone's GPU */
        gl_strings[k] = gstrdup(s ? s : "");
    }
    RET(c, gl_strings[k]);
}

void IMP__glGetPointerv(CPU *c) {
    void *p = NULL;
    p_glGetPointerv(ARG(c, 0), &p);
    ST32(ARG(c, 1), p ? GADDR(p) : 0);
}

void IMP__glReadPixels(CPU *c) {
    if (gl_es2) { p_glReadPixels((GLint)ARG(c, 0), (GLint)ARG(c, 1), (GLsizei)ARG(c, 2), (GLsizei)ARG(c, 3), ARG(c, 4), ARG(c, 5), PTR(LD32(c->r[13] + 8))); return; }
    p_glReadPixels(off_x + (int)(ARG(c, 0) * sc), off_y + (int)(ARG(c, 1) * sc), (int)ARG(c, 2), (int)ARG(c, 3),
                   ARG(c, 4), ARG(c, 5), PTR(LD32(c->r[13] + 8)));
}

/* OES_compressed_paletted_texture: a palette, then indices (4 or 8 bits) for each level; a level of
 * -n means n+1 mipmap levels follow. Decoded to RGBA. */
static void paletted(uint32_t target, int32_t level, uint32_t fmt, uint32_t w, uint32_t h, const uint8_t *d) {
    int four = fmt <= 0x8B94, kind = (fmt - 0x8B90) % 5;      /* RGB8, RGBA8, R5G6B5, RGBA4, RGB5A1 */
    int entries = four ? 16 : 256, esize = kind == 0 ? 3 : kind == 1 ? 4 : 2;
    uint8_t pal[256][4];
    for (int i = 0; i < entries; i++) {
        const uint8_t *e = d + i * esize;
        uint16_t v = (uint16_t)(e[0] | e[1] << 8);
        switch (kind) {
        case 0: pal[i][0] = e[0]; pal[i][1] = e[1]; pal[i][2] = e[2]; pal[i][3] = 255; break;
        case 1: memcpy(pal[i], e, 4); break;
        case 2: pal[i][0] = (uint8_t)((v >> 11) * 255 / 31); pal[i][1] = (uint8_t)((v >> 5 & 63) * 255 / 63);
                pal[i][2] = (uint8_t)((v & 31) * 255 / 31); pal[i][3] = 255; break;
        case 3: pal[i][0] = (uint8_t)((v >> 12) * 17); pal[i][1] = (uint8_t)((v >> 8 & 15) * 17);
                pal[i][2] = (uint8_t)((v >> 4 & 15) * 17); pal[i][3] = (uint8_t)((v & 15) * 17); break;
        default: pal[i][0] = (uint8_t)((v >> 11) * 255 / 31); pal[i][1] = (uint8_t)((v >> 6 & 31) * 255 / 31);
                pal[i][2] = (uint8_t)((v >> 1 & 31) * 255 / 31); pal[i][3] = (v & 1) ? 255 : 0; break;
        }
    }
    const uint8_t *ix = d + entries * esize;
    int levels = level <= 0 ? 1 - level : 1;
    for (int lv = 0; lv < levels; lv++) {
        uint32_t lw = w >> lv ? w >> lv : 1, lh = h >> lv ? h >> lv : 1, n = lw * lh;
        uint8_t *rgba = malloc((size_t)n * 4);
        for (uint32_t p = 0; p < n; p++) {
            int k = four ? (p & 1 ? ix[p / 2] & 15 : ix[p / 2] >> 4) : ix[p];
            memcpy(rgba + 4 * p, pal[k], 4);
        }
        ix += four ? (n + 1) / 2 : n;
        gl_call_tex_image(target, (uint32_t)(level > 0 ? level : lv), GL_RGBA, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        free(rgba);
    }
}

void gl_note_level(uint32_t target, uint32_t level, uint32_t w, uint32_t h);
static void compressed_tex_image(CPU *c) {
    uint32_t target = ARG(c, 0), level = ARG(c, 1), fmt = ARG(c, 2), w = ARG(c, 3), h = ARG(c, 4);
    uint32_t data = ARG(c, 7);
    int bpp = 0;
    if (fmt == 0x8C00 || fmt == 0x8C02) bpp = 4;      /* RGB / RGBA PVRTC 4bpp */
    if (fmt == 0x8C01 || fmt == 0x8C03) bpp = 2;
    if (fmt >= 0x8B90 && fmt <= 0x8B99) { paletted(target, (int32_t)level, fmt, w, h, PTR(data)); return; }
    if (!bpp) { gl_note_level(target, level, w, h); p_glCompressedTexImage2D(target, (GLint)level, fmt, (GLsizei)w, (GLsizei)h, 0, (GLsizei)ARG(c, 6), PTR(data)); return; }
    uint8_t *rgba = malloc((size_t)w * h * 4);
    pvrtc_decode(PTR(data), (int)w, (int)h, bpp, rgba);
    gl_call_tex_image(target, level, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    free(rgba);
}
void IMP__glCompressedTexImage2D(CPU *c) { gl_last_call = "glCompressedTexImage2D"; gl_virtual_begin(); compressed_tex_image(c); gl_virtual_end(); }

/* BGRA uploads (IMG_texture_format_BGRA8888) are swizzled to RGBA */
static void tex_image(CPU *c) {
    uint32_t a[9]; for (int i = 0; i < 9; i++) a[i] = ARG(c, i);
    if (a[6] == 0x80E1 && a[8]) {     /* GL_BGRA */
        size_t n = (size_t)a[3] * a[4];
        uint8_t *t = malloc(n * 4), *s = PTR(a[8]);
        for (size_t i = 0; i < n; i++) { t[4 * i] = s[4 * i + 2]; t[4 * i + 1] = s[4 * i + 1]; t[4 * i + 2] = s[4 * i]; t[4 * i + 3] = s[4 * i + 3]; }
        gl_call_tex_image(a[0], a[1], GL_RGBA, a[3], a[4], a[5], GL_RGBA, a[7], t);
        free(t);
        return;
    }
    if (gl_es2) {   /* OES_depth_texture takes unsized depth formats; GLES 3 needs sized ones */
        if (a[2] == 0x1902) a[2] = a[7] == 0x1403 ? 0x81A5 : 0x81A6;            /* DEPTH_COMPONENT → 16 / 24 */
        else if (a[2] == 0x84F9) a[2] = 0x88F0;                                   /* DEPTH_STENCIL → DEPTH24_STENCIL8 */
    }
    gl_call_tex_image(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], PTR(a[8]));
}
void gl_tex_image(CPU *c) { gl_virtual_begin(); tex_image(c); gl_virtual_end(); }

/* glTexStorage2DEXT (target, levels, internal format, w, h). EXT_texture_storage on iOS takes the old one- and
   two-channel sizes (LUMINANCE8, ALPHA8, LUMINANCE8_ALPHA8), which ES 3's glTexStorage2D doesn't: a desktop driver
   lets them through, Adreno refuses them and the texture is never made (Gangstar Vegas's fonts drew as white
   boxes). Those are made level by level with glTexImage2D in the old unsized format, so the game's
   glTexSubImage2D(GL_LUMINANCE...) uploads match them; every other format goes to glTexStorage2D. */
void gl_call_tex_image(uint32_t t, uint32_t l, uint32_t f, uint32_t w, uint32_t h, uint32_t b, uint32_t ff, uint32_t ty, const void *px);
void gl_tex_storage(CPU *c) {
    uint32_t target = ARG(c, 0), levels = ARG(c, 1), fmt = ARG(c, 2), w = ARG(c, 3), h = ARG(c, 4);
    uint32_t base = 0, type = GL_UNSIGNED_BYTE;
    switch (fmt) {
    case 0x803C: base = GL_ALPHA; break;                                    /* ALPHA8_EXT */
    case 0x8040: base = GL_LUMINANCE; break;                                /* LUMINANCE8_EXT */
    case 0x8045: base = GL_LUMINANCE_ALPHA; break;                          /* LUMINANCE8_ALPHA8_EXT */
    case 0x881C: base = GL_ALPHA; type = 0x8D61; break;                     /* ALPHA16F_EXT: HALF_FLOAT_OES */
    case 0x881E: base = GL_LUMINANCE; type = 0x8D61; break;                 /* LUMINANCE16F_EXT */
    case 0x881F: base = GL_LUMINANCE_ALPHA; type = 0x8D61; break;           /* LUMINANCE_ALPHA16F_EXT */
    case 0x8816: base = GL_ALPHA; type = GL_FLOAT; break;                   /* ALPHA32F_EXT */
    case 0x8818: base = GL_LUMINANCE; type = GL_FLOAT; break;               /* LUMINANCE32F_EXT */
    case 0x8819: base = GL_LUMINANCE_ALPHA; type = GL_FLOAT; break;         /* LUMINANCE_ALPHA32F_EXT */
    }
    gl_virtual_begin();
    if (!base) {
        static void (*p)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
        if (!p) p = platform_gl_proc("glTexStorage2D");
        p(target, (GLsizei)levels, fmt, (GLsizei)w, (GLsizei)h);
        if (target == GL_TEXTURE_2D) for (uint32_t l = 0; l < levels && l < 16; l++)
            gl_note_level(target, l, w >> l ? w >> l : 1, h >> l ? h >> l : 1);
    } else {
        static void (*param)(GLenum, GLenum, GLint);
        if (!param) param = platform_gl_proc("glTexParameteri");
        uint32_t faces = target == 0x8513 ? 6 : 1;   /* TEXTURE_CUBE_MAP */
        for (uint32_t l = 0; l < levels && l < 16; l++) {
            uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            for (uint32_t f = 0; f < faces; f++)
                gl_call_tex_image(faces == 6 ? 0x8515 + f : target, l, base, lw, lh, 0, base, type, NULL);
        }
        param(target, 0x813D /* TEXTURE_MAX_LEVEL */, (GLint)(levels ? levels - 1 : 0));   /* complete with only the levels made, as storage is */
    }
    gl_virtual_end();
}

static unsigned draws_since;   /* KILN_GL_COUNT: draw calls per frame, logged every 2 seconds */
void gl_before_draw(void) { draws_since++; }

int frames_presented;
void gl_log_driver(void);
void gl_flush_deleted(void);
int gl_units_used(void);
int gl_present(void) {
    if (!frames_presented) gl_log_driver();
    gl_check_errors(NULL);
    if (gl_es2) gl2_present();
    { static int on = -1; if (on < 0) on = getenv("KILN_GL_COUNT") != NULL;
      if (on && frames_presented % 120 == 0) rt_log("[gl] frame %d: %u draw calls", frames_presented, draws_since);
      draws_since = 0; }
    frames_presented++; int r = platform_frame(); gl_flush_deleted(); return r;
}

/* ------------------------------------------------------------------ buffer objects */
static void (*p_glBindBuffer)(GLenum, GLuint);
static __thread uint32_t bound_array, bound_element;   /* per context: a loading thread has its own */
void IMP__glBindBuffer(CPU *c) {
    uint32_t t = ARG(c, 0), b = ARG(c, 1);
    if (t == GL_ARRAY_BUFFER) bound_array = b; else if (t == GL_ELEMENT_ARRAY_BUFFER) bound_element = b;
    if (!p_glBindBuffer) p_glBindBuffer = platform_gl_proc("glBindBuffer");
    p_glBindBuffer(t, b);
}
/* a vertex array / index "pointer" is an offset while a buffer is bound */
void gl_set_bound_element(uint32_t b) { bound_element = b; }
void *gl_aptr(uint32_t v) { return bound_array ? (void *)(uintptr_t)v : v ? PTR(v) : NULL; }
void *gl_eptr(uint32_t v) { return bound_element ? (void *)(uintptr_t)v : v ? PTR(v) : NULL; }

void IMP__glScissor(CPU *c) {
    if (fb_real_bound) { p_glScissor((GLint)ARG(c, 0), (GLint)ARG(c, 1), (GLsizei)ARG(c, 2), (GLsizei)ARG(c, 3)); return; }
    int r[4]; box_to_window((int)ARG(c, 0), (int)ARG(c, 1), (int)ARG(c, 2), (int)ARG(c, 3), r);
    p_glScissor(r[0], r[1], r[2], r[3]);
}

/* ------------------------------------------------------------------ the fixed-point (16.16) calls */
static float X(uint32_t v) { return (float)(int32_t)v / 65536.0f; }
#define GLP(ret, name, args) static ret (*q_##name) args; \
    static ret (*get_##name(void)) args { if (!q_##name) q_##name = platform_gl_proc(#name); return q_##name; }
GLP(void, glAlphaFunc, (GLenum, GLfloat)) GLP(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))
GLP(void, glClearDepthf, (GLfloat)) GLP(void, glColor4f, (GLfloat, GLfloat, GLfloat, GLfloat))
GLP(void, glDepthRangef, (GLfloat, GLfloat)) GLP(void, glFogf, (GLenum, GLfloat))
GLP(void, glLightModelf, (GLenum, GLfloat)) GLP(void, glLoadMatrixf, (const GLfloat *))
GLP(void, glMultMatrixf, (const GLfloat *)) GLP(void, glOrthof, (GLfloat, GLfloat, GLfloat, GLfloat, GLfloat, GLfloat))
GLP(void, glRotatef, (GLfloat, GLfloat, GLfloat, GLfloat)) GLP(void, glScalef, (GLfloat, GLfloat, GLfloat))
GLP(void, glTranslatef, (GLfloat, GLfloat, GLfloat)) GLP(void, glTexEnvi, (GLenum, GLenum, GLint))
GLP(void, glTexEnvf, (GLenum, GLenum, GLfloat)) GLP(void, glTexParameteri, (GLenum, GLenum, GLint))
void IMP__glAlphaFuncx(CPU *c) { get_glAlphaFunc()(ARG(c, 0), X(ARG(c, 1))); }
void IMP__glClearColorx(CPU *c) { get_glClearColor()(X(ARG(c, 0)), X(ARG(c, 1)), X(ARG(c, 2)), X(ARG(c, 3))); }
void IMP__glClearDepthx(CPU *c) { get_glClearDepthf()(X(ARG(c, 0))); }
void IMP__glColor4x(CPU *c) { get_glColor4f()(X(ARG(c, 0)), X(ARG(c, 1)), X(ARG(c, 2)), X(ARG(c, 3))); }
void IMP__glDepthRangex(CPU *c) { get_glDepthRangef()(X(ARG(c, 0)), X(ARG(c, 1))); }
/* enum-valued parameters (fog mode, texture modes and filters) are passed unscaled */
void IMP__glFogx(CPU *c) { uint32_t p = ARG(c, 0); get_glFogf()(p, p == GL_FOG_MODE ? (float)ARG(c, 1) : X(ARG(c, 1))); }
void IMP__glLightModelx(CPU *c) { get_glLightModelf()(ARG(c, 0), (float)ARG(c, 1)); }
GLP(void, glMaterialf, (GLenum, GLenum, GLfloat)) GLP(void, glMaterialfv, (GLenum, GLenum, const GLfloat *))
GLP(void, glTexEnvfv, (GLenum, GLenum, const GLfloat *))
void IMP__glMaterialx(CPU *c) { get_glMaterialf()(ARG(c, 0), ARG(c, 1), X(ARG(c, 2))); }
/* shininess is one value, the colours four */
void IMP__glMaterialxv(CPU *c) {
    uint32_t p = ARG(c, 1), a = ARG(c, 2);
    float v[4] = {0, 0, 0, 0};
    int n = p == 0x1601 ? 1 : 4;   /* GL_SHININESS */
    for (int i = 0; i < n; i++) v[i] = X(LD32(a + 4 * i));
    get_glMaterialfv()(ARG(c, 0), p, v);
}
void IMP__glTexEnvxv(CPU *c) {
    if (gl_server_virtual()) return;
    uint32_t p = ARG(c, 1), a = ARG(c, 2);
    if (p == 0x2201) {   /* GL_TEXTURE_ENV_COLOR */
        float v[4];
        for (int i = 0; i < 4; i++) v[i] = X(LD32(a + 4 * i));
        get_glTexEnvfv()(ARG(c, 0), p, v);
    } else {   /* one value, as glTexEnvx takes it */
        uint32_t v = LD32(a);
        if (p == GL_TEXTURE_ENV_MODE || p == GL_COMBINE_RGB || p == GL_COMBINE_ALPHA || (p >= GL_SRC0_RGB && p <= GL_OPERAND2_ALPHA))
            get_glTexEnvi()(ARG(c, 0), p, (GLint)v);
        else get_glTexEnvf()(ARG(c, 0), p, X(v));
    }
}
static void matrix(uint32_t p, float m[16]) { for (int i = 0; i < 16; i++) m[i] = X(LD32(p + 4 * i)); }
GLP(void, glMatrixMode, (GLenum)) GLP(void, glLoadIdentity, (void))
/* loads m into the current matrix, turned when it is the projection */
static void load_matrix(const float *m) {
    if (!turn || matrix_mode != GL_PROJECTION) { if (m) get_glLoadMatrixf()(m); else get_glLoadIdentity()(); return; }
    float id[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}, out[16];
    if (!m) m = id;
    /* rows 0 and 1 of the result: anticlockwise x' = -y, y' = x; clockwise x' = y, y' = -x */
    for (int col = 0; col < 4; col++) {
        float x = m[col * 4], y = m[col * 4 + 1];
        out[col * 4] = turn > 0 ? -y : y;
        out[col * 4 + 1] = turn > 0 ? x : -x;
        out[col * 4 + 2] = m[col * 4 + 2]; out[col * 4 + 3] = m[col * 4 + 3];
    }
    get_glLoadMatrixf()(out);
}
void IMP__glMatrixMode(CPU *c) { matrix_mode = (int)ARG(c, 0); get_glMatrixMode()(ARG(c, 0)); }
void IMP__glLoadIdentity(CPU *c) { (void)c; load_matrix(NULL); }
void IMP__glLoadMatrixf(CPU *c) { float m[16]; memcpy(m, PTR(ARG(c, 0)), 64); load_matrix(m); }
void IMP__glLoadMatrixx(CPU *c) { float m[16]; matrix(ARG(c, 0), m); load_matrix(m); }
void IMP__glMultMatrixx(CPU *c) { float m[16]; matrix(ARG(c, 0), m); get_glMultMatrixf()(m); }
void IMP__glOrthox(CPU *c) { get_glOrthof()(X(ARG(c, 0)), X(ARG(c, 1)), X(ARG(c, 2)), X(ARG(c, 3)), X(ARG(c, 4)), X(ARG(c, 5))); }
void IMP__glRotatex(CPU *c) { get_glRotatef()(X(ARG(c, 0)), X(ARG(c, 1)), X(ARG(c, 2)), X(ARG(c, 3))); }
void IMP__glScalex(CPU *c) { get_glScalef()(X(ARG(c, 0)), X(ARG(c, 1)), X(ARG(c, 2))); }
void IMP__glTranslatex(CPU *c) { get_glTranslatef()(X(ARG(c, 0)), X(ARG(c, 1)), X(ARG(c, 2))); }
void IMP__glTexEnvx(CPU *c) {
    if (gl_server_virtual()) return;
    uint32_t p = ARG(c, 1), v = ARG(c, 2);
    if (p == GL_TEXTURE_ENV_MODE || p == GL_COMBINE_RGB || p == GL_COMBINE_ALPHA || (p >= GL_SRC0_RGB && p <= GL_OPERAND2_ALPHA))
        get_glTexEnvi()(ARG(c, 0), p, (GLint)v);
    else get_glTexEnvf()(ARG(c, 0), p, X(v));
}
static void tex_param(uint32_t target, uint32_t pname, int v);
void IMP__glTexParameterx(CPU *c) { tex_param(ARG(c, 0), ARG(c, 1), (int)ARG(c, 2)); gl_virtual_begin(); get_glTexParameteri()(ARG(c, 0), ARG(c, 1), (GLint)ARG(c, 2)); gl_virtual_end(); }

/* EAGLGetVersion(&major, &minor) */
void IMP__EAGLGetVersion(CPU *c) { if (ARG(c, 0)) ST32(ARG(c, 0), 1); if (ARG(c, 1)) ST32(ARG(c, 1), 0); }

/* the turn follows the app's orientation; called when it changes */
void gl_set_orientation(int landscape) { wanted_turn = landscape; gl_set_surface(surf_w, surf_h); }
static void update_turn(void) { turn = log_w < log_h ? wanted_turn : 0; }

/* the window's renderbuffer and framebuffer, as the game made them */
void IMP__glGetRenderbufferParameterivOES(CPU *c) {
    uint32_t pname = ARG(c, 1), out = ARG(c, 2);
    ST32(out, pname == GL_RENDERBUFFER_WIDTH_OES ? (uint32_t)log_w : pname == GL_RENDERBUFFER_HEIGHT_OES ? (uint32_t)log_h
              : pname == GL_RENDERBUFFER_INTERNAL_FORMAT_OES ? GL_RGBA8_OES : pname == 0x8D54 /* depth size */ ? 24 : 8);
}
void IMP__glCheckFramebufferStatusOES(CPU *c) {
    if (fb_real_bound && f_check) { RET(c, f_check(GL_FRAMEBUFFER_OES)); return; }
    RET(c, GL_FRAMEBUFFER_COMPLETE_OES);
}

/* ------------------------------------------------------------------ incomplete textures
 * OpenGL ES 1.1 says a texture unit whose texture is incomplete (mipmap filtering without every mip
 * level, or nothing uploaded) is treated as disabled. Some phone drivers sample it as black instead,
 * which multiplied into the colour turns a surface black while its alpha survives (foliage, smoke and
 * text on Battlefield). So the textures are tracked, and such a unit is switched off for the draw. */
typedef struct { uint32_t levels; int w, h; int min_filter; int auto_mip; } TexInfo;
static TexInfo *texinfo; static uint32_t ntexinfo;
static __thread int active_unit, unit_enabled[8]; static __thread uint32_t unit_bound[8];   /* per context */
static TexInfo *tex_info(uint32_t name) {
    if (name >= 65536) return NULL;
    if (!ntexinfo) {   /* all of it at once: a loading thread may look a texture up while the game's thread does */
        static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&m);
        if (!ntexinfo) {
            TexInfo *t = malloc(65536 * sizeof *t);
            for (uint32_t k = 0; k < 65536; k++) t[k] = (TexInfo){0, 0, 0, 0x2702 /* NEAREST_MIPMAP_LINEAR, the default */, 0};
            texinfo = t; __atomic_store_n(&ntexinfo, 65536, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&m);
    }
    return &texinfo[name];
}
void gl_note_level(uint32_t target, uint32_t level, uint32_t w, uint32_t h) {
    gl_check_errors(NULL);      /* whatever came before the upload */
    if (target != GL_TEXTURE_2D || level > 15) return;
    TexInfo *t = tex_info(unit_bound[active_unit]); if (!t) return;
    if (level == 0) { t->w = (int)w; t->h = (int)h; t->levels = 0; }
    t->levels |= 1u << level;
}
static int tex_complete(uint32_t name) {
    TexInfo *t = tex_info(name);
    if (!t) return 1;                            /* names we don't track are trusted */
    if (!(t->levels & 1) || t->w <= 0 || t->h <= 0) return 0;
    int mip = t->min_filter >= 0x2700 && t->min_filter <= 0x2703;
    if (!mip || t->auto_mip) return 1;
    int w = t->w, h = t->h, l = 0;
    for (;;) { if (!(t->levels & (1u << l))) return 0; if (w == 1 && h == 1) return 1; w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; l++; if (l > 15) return 1; }
}
static void (*q_active)(GLenum), (*q_bind)(GLenum, GLuint), (*q_delete)(GLsizei, const GLuint *), (*q_texparami)(GLenum, GLenum, GLint),
            (*q_texparamf)(GLenum, GLenum, GLfloat), (*q_drawarrays)(GLenum, GLint, GLsizei), (*q_drawelements)(GLenum, GLsizei, GLenum, const void *);
static void tex_procs(void) {
    if (q_active) return;
    q_active = platform_gl_proc("glActiveTexture"); q_bind = platform_gl_proc("glBindTexture");
    q_delete = platform_gl_proc("glDeleteTextures"); q_texparami = platform_gl_proc("glTexParameteri");
    q_texparamf = platform_gl_proc("glTexParameterf"); q_drawarrays = platform_gl_proc("glDrawArrays");
    q_drawelements = platform_gl_proc("glDrawElements");
}
/* Texture units the GPU doesn't have. A game written for 8 (the iPhone 3GS has 8) may reset all of
 * them; on a GPU with 2 (Adreno under OpenGL ES 1) selecting unit 2 fails, and the commands meant for
 * it land on unit 1, wiping its texture (Battlefield's HUD icons and foliage went black). So units
 * above the GPU's count are virtual: their bindings and switches are kept here and not sent. */
static int hw_units; static __thread int real_unit, client_unit_now;
static int units(void) {
    if (!hw_units) {
        GLint n = 0; p_glGetIntegerv(gl_es2 ? 0x8B4D /* MAX_COMBINED_TEXTURE_IMAGE_UNITS */ : 0x84E2 /* GL_MAX_TEXTURE_UNITS */, &n);
        if (getenv("PPN_TEXTURE_UNITS")) n = atoi(getenv("PPN_TEXTURE_UNITS"));   /* to test a smaller GPU */
        hw_units = n < 1 ? 1 : n > 8 ? 8 : n;
    }
    return hw_units;
}
int gl_server_virtual(void) { return active_unit >= units(); }
int gl_client_virtual(void) { return client_unit_now >= units(); }
/* a texture call on a virtual unit acts on its texture, bound for the moment on a real unit */
void gl_virtual_begin(void) { if (gl_server_virtual()) { tex_procs(); q_bind(GL_TEXTURE_2D, unit_bound[active_unit]); } }
void gl_virtual_end(void) { if (gl_server_virtual()) q_bind(GL_TEXTURE_2D, unit_bound[real_unit]); }
void IMP__glActiveTexture(CPU *c) { gl_last_call = "glActiveTexture";
    tex_procs();
    int u = (int)ARG(c, 0) - GL_TEXTURE0;
    if (u < 0 || u >= 8) { q_active(ARG(c, 0)); return; }
    active_unit = u;
    if (u < units()) { real_unit = u; q_active(ARG(c, 0)); }
}
void IMP__glClientActiveTexture(CPU *c) { gl_last_call = "glClientActiveTexture";
    static void (*q_client)(GLenum);
    if (!q_client) q_client = platform_gl_proc("glClientActiveTexture");
    int u = (int)ARG(c, 0) - GL_TEXTURE0;
    if (u >= 0 && u < 8) client_unit_now = u;
    if (u < units()) q_client(ARG(c, 0));
}
uint32_t gl_bound_tex2d(void) { return unit_bound[active_unit]; }   /* texscale.cpp */
void IMP__glBindTexture(CPU *c) { gl_last_call = "glBindTexture";
    tex_procs();
    if (ARG(c, 0) == GL_TEXTURE_2D) unit_bound[active_unit] = ARG(c, 1);
    if (!gl_server_virtual()) q_bind(ARG(c, 0), ARG(c, 1));
}
/* Deleting a texture: OpenGL unbinds it from every unit, so the units' records do too. The real
 * deletion waits for the end of the frame, so the driver cannot hand the same name straight back
 * for a new texture while draws made with the old one are still queued (Battlefield deletes and
 * rebuilds its HUD icons that way, and a phone driver showed the new one as a black box). */
static GLuint *dead_tex; static uint32_t ndead, capdead;
static pthread_mutex_t dead_lock = PTHREAD_MUTEX_INITIALIZER;   /* a loading thread deletes textures too */
void IMP__glDeleteTextures(CPU *c) { gl_last_call = "glDeleteTextures";
    tex_procs();
    uint32_t n = ARG(c, 0), p = ARG(c, 1);
    if (!p) return;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t name = LD32(p + 4 * k); if (!name) continue;
        TexInfo *t = tex_info(name); if (t) *t = (TexInfo){0, 0, 0, 0x2702, 0};
        for (int u = 0; u < 8; u++) if (unit_bound[u] == name) {
            unit_bound[u] = 0;
            if (u < units()) { q_active(GL_TEXTURE0 + (GLenum)u); q_bind(GL_TEXTURE_2D, 0); q_active(GL_TEXTURE0 + (GLenum)real_unit); }
        }
        pthread_mutex_lock(&dead_lock);
        if (ndead == capdead) { capdead = capdead ? capdead * 2 : 64; dead_tex = realloc(dead_tex, capdead * sizeof *dead_tex); }
        dead_tex[ndead++] = name;
        pthread_mutex_unlock(&dead_lock);
    }
}
/* glTexEnv(GL_TEXTURE_FILTER_CONTROL_EXT, GL_TEXTURE_LOD_BIAS_EXT) needs an extension that ES 1.1
 * drivers mostly lack; without it the call only raises GL_INVALID_ENUM, so it is left out */
int gl_has_lod_bias(void) { static int k = -1; if (k < 0) { const GLubyte *(*gs)(GLenum) = platform_gl_proc("glGetString");
    const char *e = (const char *)gs(GL_EXTENSIONS); k = e && strstr(e, "texture_lod_bias") != NULL; } return k; }
int gl_units_used(void) { return units(); }
void gl_flush_deleted(void) { pthread_mutex_lock(&dead_lock); if (ndead) { tex_procs(); q_delete((GLsizei)ndead, dead_tex); ndead = 0; } pthread_mutex_unlock(&dead_lock); }
static void tex_param(uint32_t target, uint32_t pname, int v) {
    if (target != GL_TEXTURE_2D) return;
    TexInfo *t = tex_info(unit_bound[active_unit]); if (!t) return;
    if (pname == GL_TEXTURE_MIN_FILTER) t->min_filter = v;
    if (pname == 0x8191 /* GL_GENERATE_MIPMAP */) t->auto_mip = v != 0;
}
/* where shadow samplers are read as plain samplers (gl2.c), depth textures can't compare by themselves */
int gl2_shadow_translating(void);
static int compare_off(uint32_t pname) { return pname == 0x884C /* TEXTURE_COMPARE_MODE */ && gl_es2 && gl2_shadow_translating(); }
void IMP__glTexParameteri(CPU *c) { gl_last_call = "glTexParameteri";
    tex_procs(); tex_param(ARG(c, 0), ARG(c, 1), (int)ARG(c, 2));
    gl_virtual_begin(); q_texparami(ARG(c, 0), ARG(c, 1), compare_off(ARG(c, 1)) ? 0 : (GLint)ARG(c, 2)); gl_virtual_end();
}
void IMP__glTexParameterf(CPU *c) { gl_last_call = "glTexParameterf";
    tex_procs(); tex_param(ARG(c, 0), ARG(c, 1), (int)ARGF(c, 2));
    gl_virtual_begin(); q_texparamf(ARG(c, 0), ARG(c, 1), compare_off(ARG(c, 1)) ? 0.0f : ARGF(c, 2)); gl_virtual_end();
}
void IMP__glEnable(CPU *c) { gl_last_call = "glEnable";
    if (ARG(c, 0) == GL_TEXTURE_2D) { unit_enabled[active_unit] = 1; if (gl_server_virtual()) return; }
    p_glEnable(ARG(c, 0));
}
void IMP__glDisable(CPU *c) { gl_last_call = "glDisable";
    if (ARG(c, 0) == GL_TEXTURE_2D) { unit_enabled[active_unit] = 0; if (gl_server_virtual()) return; }
    p_glDisable(ARG(c, 0));
}
/* switches off, for one draw, units whose texture is incomplete; returns the ones it switched off */
static int skip_incomplete(void) {
    int off = 0;
    for (int u = 0; u < units(); u++)
        if (unit_enabled[u] && !tex_complete(unit_bound[u])) {
            static int told;
            if (told++ < 5) rt_log("[gl] texture %u on unit %d is incomplete: that unit is skipped, as OpenGL ES says", unit_bound[u], u);
            q_active(GL_TEXTURE0 + (GLenum)u); p_glDisable(GL_TEXTURE_2D); off |= 1 << u;
        }
    if (off) q_active(GL_TEXTURE0 + (GLenum)real_unit);
    return off;
}
static void restore_units(int off) {
    if (!off) return;
    for (int u = 0; u < 8; u++) if (off & (1 << u)) { q_active(GL_TEXTURE0 + (GLenum)u); p_glEnable(GL_TEXTURE_2D); }
    q_active(GL_TEXTURE0 + (GLenum)real_unit);
}
void IMP__glDrawArrays(CPU *c) { gl_last_call = "glDrawArrays"; tex_procs(); gl_before_draw(); int off = skip_incomplete(); q_drawarrays(ARG(c, 0), (GLint)ARG(c, 1), (GLsizei)ARG(c, 2)); restore_units(off); }
void IMP__glDrawElements(CPU *c) { gl_last_call = "glDrawElements";
    tex_procs(); gl_before_draw(); int off = skip_incomplete();
    q_drawelements(ARG(c, 0), (GLsizei)ARG(c, 1), ARG(c, 2), gl_eptr(ARG(c, 3)));
    restore_units(off);
}

/* ------------------------------------------------------------------ GL errors in the run log
 * Checked once a frame and after every texture upload, with the last GL call the game made, so a
 * driver that refuses something a game relies on shows up by name (the first 40, each kind once). */

/* glTexImage2D's errors with what it was given (formats a phone's GLES 1 driver refuses) */
void gl_tex_image_check(uint32_t t, uint32_t l, uint32_t f, uint32_t w, uint32_t h, uint32_t ff, uint32_t ty) {
    static unsigned (*ge)(void); static int told;
    if (!ge) ge = (unsigned (*)(void))platform_gl_proc("glGetError");
    unsigned e = ge ? ge() : 0;
    if (e && told++ < 8) rt_log("[gl] error 0x%x after glTexImage2D(target %x, level %u, internal %x, %ux%u, format %x, type %x)", e, t, l, f, w, h, ff, ty);
    if (e) gl_check_errors("glTexImage2D");
}
void gl_check_errors(const char *where) {
    static unsigned (*ge)(void); static int told; static struct { unsigned e; const char *w; } seen[64]; static int ns;
    if (!ge) ge = (unsigned (*)(void))platform_gl_proc("glGetError");
    if (!ge) return;
    for (int k = 0; k < 8; k++) {
        unsigned e = ge();
        if (!e) return;
        const char *w = where ? where : gl_last_call;
        int dup = 0; for (int i = 0; i < ns; i++) if (seen[i].e == e && seen[i].w == w) dup = 1;
        if (dup || told >= 40) continue;
        if (ns < 64) { seen[ns].e = e; seen[ns].w = w; ns++; }
        told++;
        rt_log("[gl] error 0x%x after %s", e, w);
    }
}
void gl_log_driver(void) {
    const char *(*gs)(GLenum) = (const char *(*)(GLenum))p_glGetString;
    if (!gs) return;
    GLint units = 0, size = 0;
    p_glGetIntegerv(0x84E2, &units); p_glGetIntegerv(GL_MAX_TEXTURE_SIZE, &size);
    rt_log("[gl] %s / %s / %s; %d texture units, textures up to %d", gs(GL_VENDOR), gs(GL_RENDERER), gs(GL_VERSION), units, size);
    rt_log("[gl] runtime build 2026-12-08c: texture units above %d are kept by the player; GL errors checked after every call for the first 5 minutes; texture deletes wait for the end of the frame", gl_units_used());
}

/* A render-to-texture framebuffer that the desktop takes may be refused by a phone's OpenGL ES 1 driver:
 * Adreno's ES-CM won't render into an unsized GL_RGB / UNSIGNED_BYTE texture (OES_framebuffer_object only
 * promises 565, 4444 and 5551), so every clear and draw into Asphalt 4's 512x512 target failed with 0x506
 * and the screen stayed black. When a texture is attached and the framebuffer isn't complete, the texture's
 * storage is made again (it's a target: nothing in it to keep) as RGBA8, then RGB565, until it is. */
void gl_fbo_check(uint32_t tex) {
    if (gl_es2 || !fb_real_bound || !f_check || !tex) return;
    GLenum st = f_check(GL_FRAMEBUFFER_OES);
    if (st == GL_FRAMEBUFFER_COMPLETE_OES) return;
    TexInfo *t = tex_info(tex);
    int w = t && t->w > 0 ? t->w : 0, h = t && t->h > 0 ? t->h : 0;
    rt_log("[gl] render-to-texture framebuffer incomplete (0x%x), texture %u %dx%d", st, tex, w, h);
    if (!w || !h) return;
    static void (*teximg)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    static void (*fbtex)(GLenum, GLenum, GLenum, GLuint, GLint);
    if (!teximg) teximg = platform_gl_proc("glTexImage2D");
    if (!fbtex) fbtex = glp("glFramebufferTexture2DOES", "glFramebufferTexture2D");
    tex_procs();
    GLint was = 0; p_glGetIntegerv(GL_TEXTURE_BINDING_2D, &was);
    static const GLenum tries[][2] = { { GL_RGBA, GL_UNSIGNED_BYTE }, { GL_RGB, GL_UNSIGNED_SHORT_5_6_5 } };
    for (int i = 0; i < 2 && st != GL_FRAMEBUFFER_COMPLETE_OES; i++) {
        q_bind(GL_TEXTURE_2D, tex);
        teximg(GL_TEXTURE_2D, 0, (GLint)tries[i][0], w, h, 0, tries[i][0], tries[i][1], NULL);
        fbtex(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
        st = f_check(GL_FRAMEBUFFER_OES);
        rt_log("[gl] texture %u made again as %s: framebuffer 0x%x", tex, i ? "RGB565" : "RGBA8", st);
    }
    q_bind(GL_TEXTURE_2D, (GLuint)was);
}
/* the same check once a depth renderbuffer is on: a 24-bit depth the driver won't pair goes to 16 */
static void fbo_check_depth(int r, uint32_t att) {
    if (!f_check || r < 0) return;
    GLenum st = f_check(GL_FRAMEBUFFER_OES);
    if (st == GL_FRAMEBUFFER_COMPLETE_OES || st == 0x8CD7 /* missing attachment: the colour comes next */) return;
    rt_log("[gl] framebuffer incomplete (0x%x) with renderbuffer format 0x%x %ux%u", st, rbs[r].fmt, rbs[r].w, rbs[r].h);
    if (att != GL_DEPTH_ATTACHMENT_OES || rbs[r].fmt == 0x81A5) return;
    f_bind_rb(GL_RENDERBUFFER_OES, rbs[r].real);
    f_rb_storage(GL_RENDERBUFFER_OES, 0x81A5, (GLsizei)rbs[r].w, (GLsizei)rbs[r].h);
    f_fb_rb(GL_FRAMEBUFFER_OES, att, GL_RENDERBUFFER_OES, rbs[r].real);
    rt_log("[gl] depth renderbuffer made 16-bit: framebuffer 0x%x", f_check(GL_FRAMEBUFFER_OES));
}
