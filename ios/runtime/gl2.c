/* OpenGL ES 2 games (iOS 5-7 era). Most calls go straight to the phone's GPU (an ES 3 context, so the
 * OES/EXT/APPLE extensions iOS had map onto core functions); this file has the ones that need more:
 *
 * - The window. On iOS the game's colour renderbuffer gets its storage from the screen layer
 *   (renderbufferStorage:fromDrawable:). Here that renderbuffer is replaced, wherever it is attached, by
 *   a texture the size of the game's screen; presenting draws that texture to the real window, scaled
 *   and turned (gl_present). So the game's own framebuffer is real and offscreen, and nothing it does
 *   with framebuffers needs faking.
 * - Shader sources, mapped buffers and sync objects, which hand pointers and handles across.
 * - Vertex array objects, which carry the element-array binding (gl.c's index-pointer check uses it). */
#include "rt.h"
#include <GLES3/gl3.h>   /* the NDK has it; ES 2 games run on an ES 3 context */

int gl_es2;                     /* the game draws with OpenGL ES 2 */
void *platform_gl_proc(const char *name);
unsigned platform_default_framebuffer(void);
void gl_present_box(int *turn, int *x, int *y, int *w, int *h, int *lw, int *lh);
void gl_set_bound_element(uint32_t b);
void gl_check_errors(const char *where);
extern const char *gl_last_call;

#define P(ret, name, args) static ret (*q_##name) args; static ret (*get_##name(void)) args { if (!q_##name) q_##name = platform_gl_proc(#name); return q_##name; }
P(void, glBindRenderbuffer, (GLenum, GLuint))
P(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))
P(void, glRenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))
P(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))
P(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))
P(void, glBindFramebuffer, (GLenum, GLuint))
P(void, glGenFramebuffers, (GLsizei, GLuint *))
P(void, glGenRenderbuffers, (GLsizei, GLuint *))
P(void, glDeleteFramebuffers, (GLsizei, const GLuint *))
P(void, glDeleteRenderbuffers, (GLsizei, const GLuint *))
P(GLenum, glCheckFramebufferStatus, (GLenum))
P(void, glGetRenderbufferParameteriv, (GLenum, GLenum, GLint *))
P(void, glGetIntegerv, (GLenum, GLint *))
P(void, glGenTextures, (GLsizei, GLuint *))
P(void, glBindTexture, (GLenum, GLuint))
P(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))
P(void, glTexParameteri, (GLenum, GLenum, GLint))
P(void, glActiveTexture, (GLenum))
P(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))
P(void, glCompileShader, (GLuint))
P(void, glGetShaderiv, (GLuint, GLenum, GLint *))
P(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
P(void, glLinkProgram, (GLuint))
P(void, glGetProgramiv, (GLuint, GLenum, GLint *))
P(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
P(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum))
P(void, glBindVertexArray, (GLuint))
P(void, glGetBufferParameteriv, (GLenum, GLenum, GLint *))
P(void *, glMapBufferRange, (GLenum, GLintptr, GLsizeiptr, GLbitfield))
P(GLboolean, glUnmapBuffer, (GLenum))
P(void, glBufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *))
P(void *, glFenceSync, (GLenum, GLbitfield))
P(GLenum, glClientWaitSync, (void *, GLbitfield, uint64_t))
P(void, glDeleteSync, (void *))
P(GLuint, glCreateShader, (GLenum))
P(GLuint, glCreateProgram, (void))
P(void, glAttachShader, (GLuint, GLuint))
P(GLint, glGetUniformLocation, (GLuint, const GLchar *))
P(void, glUseProgram, (GLuint))
P(void, glUniform1i, (GLint, GLint))
P(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))
P(void, glGenVertexArrays, (GLsizei, GLuint *))
P(void, glViewport, (GLint, GLint, GLsizei, GLsizei))
P(void, glDisable, (GLenum))
P(void, glEnable, (GLenum))
P(GLboolean, glIsEnabled, (GLenum))
P(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))
P(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))
P(void, glGetFloatv, (GLenum, GLfloat *))
P(void, glClear, (GLbitfield))
P(void, glDrawArrays, (GLenum, GLint, GLsizei))
P(void, glBindBuffer, (GLenum, GLuint))
P(void, glBindSampler, (GLuint, GLuint))
#undef P

/* ------------------------------------------------------------------ renderbuffers and the window */
static uint32_t cur_rb, window_rb, window_fbo;
static GLuint win_tex;
static int win_w, win_h;
typedef struct { uint32_t name; int w, h; } RbSize;
static RbSize rbs[256]; static int nrbs;
static void note_rb(uint32_t name, int w, int h) {
    for (int i = 0; i < nrbs; i++) if (rbs[i].name == name) { rbs[i].w = w; rbs[i].h = h; return; }
    if (nrbs < 256) rbs[nrbs++] = (RbSize){name, w, h};
}

static GLuint bound_fb(GLenum which) { GLint v = 0; get_glGetIntegerv()(which, &v); return (GLuint)v; }

/* renderbufferStorage:fromDrawable: on the bound renderbuffer, for a w x h screen */
void gl2_window_storage(int w, int h) {
    window_rb = cur_rb; win_w = w; win_h = h;
    GLint unit = 0, old = 0;
    get_glGetIntegerv()(GL_ACTIVE_TEXTURE, &unit);
    get_glActiveTexture()(GL_TEXTURE0);
    get_glGetIntegerv()(GL_TEXTURE_BINDING_2D, &old);
    if (!win_tex) get_glGenTextures()(1, &win_tex);
    get_glBindTexture()(GL_TEXTURE_2D, win_tex);
    get_glTexImage2D()(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    get_glTexParameteri()(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    get_glTexParameteri()(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    get_glTexParameteri()(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    get_glTexParameteri()(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    get_glBindTexture()(GL_TEXTURE_2D, (GLuint)old);
    get_glActiveTexture()((GLenum)unit);
    /* the renderbuffer keeps storage too, in case the game reads its size from the driver */
    get_glRenderbufferStorage()(GL_RENDERBUFFER, GL_RGBA8, w, h);
    note_rb(window_rb, w, h);
    if (window_fbo) {   /* attached before it had storage: put the texture in its place */
        GLuint was = bound_fb(GL_FRAMEBUFFER_BINDING);
        get_glBindFramebuffer()(GL_FRAMEBUFFER, window_fbo);
        get_glFramebufferTexture2D()(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, win_tex, 0);
        get_glBindFramebuffer()(GL_FRAMEBUFFER, was);
    }
    rt_log("[gl2] window renderbuffer %u: a %dx%d texture", window_rb, w, h);
}

void IMP__glBindRenderbuffer(CPU *c) { gl_last_call = "glBindRenderbuffer"; cur_rb = ARG(c, 1); get_glBindRenderbuffer()(ARG(c, 0), ARG(c, 1)); }
void IMP__glRenderbufferStorage(CPU *c) {
    gl_last_call = "glRenderbufferStorage";
    uint32_t fmt = ARG(c, 1);
    if (fmt == 0x81A5 /* DEPTH_COMPONENT16 */ || fmt == 0x81A6 /* DEPTH_COMPONENT24_OES */) fmt = 0x88F0;   /* depth24 + stencil8: always renderable */
    get_glRenderbufferStorage()(ARG(c, 0), fmt, (GLsizei)ARG(c, 2), (GLsizei)ARG(c, 3));
    note_rb(cur_rb, (int)ARG(c, 2), (int)ARG(c, 3));
}
void IMP__glRenderbufferStorageMultisample(CPU *c) {
    gl_last_call = "glRenderbufferStorageMultisample";
    GLint maxs = 4; get_glGetIntegerv()(GL_MAX_SAMPLES, &maxs);
    GLsizei s = (GLsizei)ARG(c, 1); if (s > maxs) s = maxs;
    uint32_t fmt = ARG(c, 2);
    if (fmt == 0x81A5 || fmt == 0x81A6) fmt = 0x88F0;
    get_glRenderbufferStorageMultisample()(ARG(c, 0), s, fmt, (GLsizei)ARG(c, 3), (GLsizei)ARG(c, 4));
    note_rb(cur_rb, (int)ARG(c, 3), (int)ARG(c, 4));
}
void IMP__glRenderbufferStorageMultisampleAPPLE(CPU *c) { IMP__glRenderbufferStorageMultisample(c); }
void IMP__glFramebufferRenderbuffer(CPU *c) {
    gl_last_call = "glFramebufferRenderbuffer";
    uint32_t target = ARG(c, 0), att = ARG(c, 1), rb = ARG(c, 3);
    if (rb && rb == window_rb && att == GL_COLOR_ATTACHMENT0) {
        window_fbo = bound_fb(target == GL_READ_FRAMEBUFFER ? GL_READ_FRAMEBUFFER_BINDING : GL_FRAMEBUFFER_BINDING);
        if (win_tex) { get_glFramebufferTexture2D()(target, att, GL_TEXTURE_2D, win_tex, 0); return; }
    }
    if (att == 0x821A /* DEPTH_STENCIL_ATTACHMENT */ || att == GL_DEPTH_ATTACHMENT) {
        /* depth renderbuffers are made depth24 + stencil8 here: attach both, as an ES 2 game expects only depth */
        get_glFramebufferRenderbuffer()(target, GL_DEPTH_ATTACHMENT, ARG(c, 2), rb);
        if (att == 0x821A) get_glFramebufferRenderbuffer()(target, GL_STENCIL_ATTACHMENT, ARG(c, 2), rb);
        return;
    }
    if (rb == window_rb && rb && !win_tex) window_fbo = bound_fb(GL_FRAMEBUFFER_BINDING);
    get_glFramebufferRenderbuffer()(target, att, ARG(c, 2), rb);
}
void IMP__glGetRenderbufferParameteriv(CPU *c) {
    uint32_t pname = ARG(c, 1), out = ARG(c, 2);
    for (int i = 0; i < nrbs; i++) if (rbs[i].name == cur_rb) {
        if (pname == GL_RENDERBUFFER_WIDTH) { ST32(out, (uint32_t)rbs[i].w); return; }
        if (pname == GL_RENDERBUFFER_HEIGHT) { ST32(out, (uint32_t)rbs[i].h); return; }
    }
    GLint v = 0; get_glGetRenderbufferParameteriv()(ARG(c, 0), pname, &v); ST32(out, (uint32_t)v);
}
void IMP__glDeleteRenderbuffers(CPU *c) {
    uint32_t n = ARG(c, 0), p = ARG(c, 1);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t name = LD32(p + 4 * k);
        if (name == window_rb) window_rb = 0;
        if (name == cur_rb) cur_rb = 0;
        GLuint g = name; get_glDeleteRenderbuffers()(1, &g);
    }
}
void IMP__glDeleteFramebuffers(CPU *c) {
    uint32_t n = ARG(c, 0), p = ARG(c, 1);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t name = LD32(p + 4 * k);
        if (name == window_fbo) window_fbo = 0;
        GLuint g = name; get_glDeleteFramebuffers()(1, &g);
    }
}
/* binding framebuffer 0 (iOS has no default one) means the window's */
void IMP__glBindFramebuffer(CPU *c) {
    gl_last_call = "glBindFramebuffer";
    uint32_t fb = ARG(c, 1);
    get_glBindFramebuffer()(ARG(c, 0), fb ? fb : window_fbo);
}
/* APPLE_framebuffer_multisample: resolve the read framebuffer into the draw one, whole */
void IMP__glResolveMultisampleFramebufferAPPLE(CPU *c) {
    (void)c;
    gl_last_call = "glResolveMultisampleFramebufferAPPLE";
    int w = win_w, h = win_h;
    GLint rb = 0;
    get_glGetIntegerv()(GL_RENDERBUFFER_BINDING, &rb);
    get_glBlitFramebuffer()(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

/* ------------------------------------------------------------------ shaders */
void IMP__glShaderSource(CPU *c) {
    gl_last_call = "glShaderSource";
    uint32_t sh = ARG(c, 0), n = ARG(c, 1), strs = ARG(c, 2), lens = ARG(c, 3);
    const char **s = calloc(n ? n : 1, sizeof *s);
    GLint *l = lens ? calloc(n ? n : 1, sizeof *l) : NULL;
    for (uint32_t i = 0; i < n; i++) {
        s[i] = (const char *)PTR(LD32(strs + 4 * i));
        if (l) l[i] = (GLint)LD32(lens + 4 * i);
    }
    get_glShaderSource()(sh, (GLsizei)n, s, l);
    free(s); free(l);
}
void IMP__glCompileShader(CPU *c) {
    gl_last_call = "glCompileShader";
    get_glCompileShader()(ARG(c, 0));
    GLint ok = 0; get_glGetShaderiv()(ARG(c, 0), GL_COMPILE_STATUS, &ok);
    if (!ok) {
        static int told; char log[1024] = "";
        get_glGetShaderInfoLog()(ARG(c, 0), sizeof log, NULL, log);
        if (told++ < 20) rt_log("[gl2] shader %u didn't compile: %s", ARG(c, 0), log);
    }
}
void IMP__glLinkProgram(CPU *c) {
    gl_last_call = "glLinkProgram";
    get_glLinkProgram()(ARG(c, 0));
    GLint ok = 0; get_glGetProgramiv()(ARG(c, 0), GL_LINK_STATUS, &ok);
    if (!ok) {
        static int told; char log[1024] = "";
        get_glGetProgramInfoLog()(ARG(c, 0), sizeof log, NULL, log);
        if (told++ < 20) rt_log("[gl2] program %u didn't link: %s", ARG(c, 0), log);
    }
}

/* ------------------------------------------------------------------ vertex array objects */
void IMP__glBindVertexArrayOES(CPU *c) {
    gl_last_call = "glBindVertexArrayOES";
    get_glBindVertexArray()(ARG(c, 0));
    GLint e = 0; get_glGetIntegerv()(GL_ELEMENT_ARRAY_BUFFER_BINDING, &e);
    gl_set_bound_element((uint32_t)e);
}

/* ------------------------------------------------------------------ mapped buffers
 * The driver's mapping is host memory the game can't reach: the game gets a guest copy instead,
 * written back on unmap. */
typedef struct { uint32_t target, guest, off, len; int write; } Mapping;
static Mapping maps[4];
static uint32_t map_buffer(uint32_t target, uint32_t off, uint32_t len, int read, int write) {
    if (!len) { GLint sz = 0; get_glGetBufferParameteriv()(target, GL_BUFFER_SIZE, &sz); len = (uint32_t)sz - off; }
    uint32_t g = gmalloc(len ? len : 4);
    if (read) {
        void *p = get_glMapBufferRange()(target, off, len, GL_MAP_READ_BIT);
        if (p) { memcpy(M + g, p, len); get_glUnmapBuffer()(target); }
    }
    for (int i = 0; i < 4; i++) if (!maps[i].guest || maps[i].target == target) { maps[i] = (Mapping){target, g, off, len, write}; break; }
    return g;
}
void IMP__glMapBufferOES(CPU *c) { gl_last_call = "glMapBufferOES"; RET(c, map_buffer(ARG(c, 0), 0, 0, 0, 1)); }
void IMP__glMapBufferRangeEXT(CPU *c) {   /* (target, offset, length, access) */
    gl_last_call = "glMapBufferRangeEXT";
    uint32_t acc = ARG(c, 3);
    RET(c, map_buffer(ARG(c, 0), ARG(c, 1), ARG(c, 2), (acc & GL_MAP_READ_BIT) && !(acc & 0x4 /* INVALIDATE_RANGE */) && !(acc & 0x8), (acc & GL_MAP_WRITE_BIT) != 0));
}
void IMP__glUnmapBufferOES(CPU *c) {
    gl_last_call = "glUnmapBufferOES";
    uint32_t target = ARG(c, 0);
    for (int i = 0; i < 4; i++) if (maps[i].guest && maps[i].target == target) {
        if (maps[i].write) get_glBufferSubData()(target, maps[i].off, maps[i].len, M + maps[i].guest);
        gfree(maps[i].guest); maps[i].guest = 0;
    }
    RET(c, 1);
}

/* ------------------------------------------------------------------ APPLE_sync: driver handles behind small numbers */
static void *syncs[256];
void IMP__glFenceSyncAPPLE(CPU *c) {
    void *s = get_glFenceSync()(ARG(c, 0), ARG(c, 1));
    for (uint32_t i = 1; i < 256; i++) if (!syncs[i]) { syncs[i] = s; RET(c, i); return; }
    get_glDeleteSync()(s); RET(c, 0);
}
void IMP__glClientWaitSyncAPPLE(CPU *c) {   /* (sync, flags, uint64 timeout in r2:r3) */
    uint32_t i = ARG(c, 0);
    if (!i || i >= 256 || !syncs[i]) { RET(c, GL_ALREADY_SIGNALED); return; }
    RET(c, get_glClientWaitSync()(syncs[i], ARG(c, 1), ARG64(c, 2)));
}
void IMP__glDeleteSyncAPPLE(CPU *c) { uint32_t i = ARG(c, 0); if (i && i < 256 && syncs[i]) { get_glDeleteSync()(syncs[i]); syncs[i] = NULL; } }

/* hints the driver can do without */
void IMP__glDiscardFramebufferEXT(CPU *c) { (void)c; }
void IMP__glInvalidateFramebuffer(CPU *c) { (void)c; }

/* ------------------------------------------------------------------ presenting: the window texture onto the screen */
static GLuint present_prog, present_vao; static GLint u_map;
static GLuint make_present_program(void) {
    static const char *vs =
        "#version 300 es\n"
        "uniform vec4 map;\n"      /* x: turn (-1, 0, 1) */
        "out vec2 uv;\n"
        "void main() {\n"
        "  vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
        "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
        "  if (map.x > 0.5) uv = vec2(p.y, 1.0 - p.x);\n"
        "  else if (map.x < -0.5) uv = vec2(1.0 - p.y, p.x);\n"
        "  else uv = p;\n"
        "}\n";
    static const char *fs =
        "#version 300 es\nprecision mediump float;\nuniform sampler2D tex;\nin vec2 uv;\nout vec4 o;\n"
        "void main() { o = vec4(texture(tex, uv).rgb, 1.0); }\n";
    GLuint v = get_glCreateShader()(GL_VERTEX_SHADER), f = get_glCreateShader()(GL_FRAGMENT_SHADER);
    get_glShaderSource()(v, 1, &vs, NULL); get_glCompileShader()(v);
    get_glShaderSource()(f, 1, &fs, NULL); get_glCompileShader()(f);
    GLuint p = get_glCreateProgram()();
    get_glAttachShader()(p, v); get_glAttachShader()(p, f); get_glLinkProgram()(p);
    GLint ok = 0; get_glGetProgramiv()(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[512] = ""; get_glGetProgramInfoLog()(p, sizeof log, NULL, log); rt_log("[gl2] the present program didn't link: %s", log); }
    u_map = get_glGetUniformLocation()(p, "map");
    GLint t = get_glGetUniformLocation()(p, "tex");
    get_glUseProgram()(p); get_glUniform1i()(t, 0);
    return p;
}
void gl2_present(void) {
    if (!win_tex) return;
    /* what the game had */
    GLint fb, prog, vao, unit, tex, ab, vp[4], sampler = 0; GLfloat cc[4]; GLboolean cm[4];
    get_glGetIntegerv()(GL_FRAMEBUFFER_BINDING, &fb); get_glGetIntegerv()(GL_CURRENT_PROGRAM, &prog);
    get_glGetIntegerv()(0x85B5 /* VERTEX_ARRAY_BINDING */, &vao); get_glGetIntegerv()(GL_ACTIVE_TEXTURE, &unit);
    get_glGetIntegerv()(GL_ARRAY_BUFFER_BINDING, &ab); get_glGetIntegerv()(GL_VIEWPORT, vp);
    get_glGetFloatv()(GL_COLOR_CLEAR_VALUE, cc);
    { GLint m[4]; get_glGetIntegerv()(GL_COLOR_WRITEMASK, m); for (int i = 0; i < 4; i++) cm[i] = (GLboolean)m[i]; }
    get_glActiveTexture()(GL_TEXTURE0);
    get_glGetIntegerv()(GL_TEXTURE_BINDING_2D, &tex);
    get_glGetIntegerv()(0x8919 /* SAMPLER_BINDING */, &sampler);
    static const GLenum caps[] = {GL_SCISSOR_TEST, GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE, GL_STENCIL_TEST, GL_DITHER};
    GLboolean on[6]; for (int i = 0; i < 6; i++) { on[i] = get_glIsEnabled()(caps[i]); get_glDisable()(caps[i]); }

    if (!present_prog) { present_prog = make_present_program(); get_glGenVertexArrays()(1, &present_vao); }
    int turn, x, y, w, h, lw, lh;
    gl_present_box(&turn, &x, &y, &w, &h, &lw, &lh);
    get_glBindFramebuffer()(GL_FRAMEBUFFER, platform_default_framebuffer());
    get_glColorMask()(1, 1, 1, 1);
    get_glClearColor()(0, 0, 0, 1); get_glClear()(GL_COLOR_BUFFER_BIT);
    get_glViewport()(x, y, w, h);
    get_glUseProgram()(present_prog);
    get_glUniform4f()(u_map, (float)turn, 0, 0, 0);
    get_glBindVertexArray()(present_vao);
    get_glBindTexture()(GL_TEXTURE_2D, win_tex);
    if (sampler) get_glBindSampler()(0, 0);
    get_glDrawArrays()(GL_TRIANGLE_STRIP, 0, 4);

    /* the game's state back */
    if (sampler) get_glBindSampler()(0, (GLuint)sampler);
    get_glBindTexture()(GL_TEXTURE_2D, (GLuint)tex);
    get_glActiveTexture()((GLenum)unit);
    get_glBindVertexArray()((GLuint)vao);
    get_glBindBuffer()(GL_ARRAY_BUFFER, (GLuint)ab);
    get_glUseProgram()((GLuint)prog);
    get_glViewport()(vp[0], vp[1], vp[2], vp[3]);
    get_glClearColor()(cc[0], cc[1], cc[2], cc[3]);
    get_glColorMask()(cm[0], cm[1], cm[2], cm[3]);
    for (int i = 0; i < 6; i++) if (on[i]) get_glEnable()(caps[i]);
    get_glBindFramebuffer()(GL_FRAMEBUFFER, (GLuint)fb);
}
/* the default framebuffer's pixels for a screenshot are the screen's, so platform_frame reads them after this */
