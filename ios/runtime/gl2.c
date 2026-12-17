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
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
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
P(void, glGetShaderSource, (GLuint, GLsizei, GLsizei *, GLchar *))
P(void, glGetAttachedShaders, (GLuint, GLsizei, GLsizei *, GLuint *))
P(const GLubyte *, glGetString, (GLenum))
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
static uint32_t cur_rb, window_rb, window_fbo, cur_draw_fb;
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
    { extern int ios_render_scale(void); int k = ios_render_scale(); note_rb(window_rb, w / k, h / k); }   /* in points */
    if (window_fbo) {   /* attached before it had storage: put the texture in its place */
        GLuint was = bound_fb(GL_FRAMEBUFFER_BINDING);
        get_glBindFramebuffer()(GL_FRAMEBUFFER, window_fbo);
        get_glFramebufferTexture2D()(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, win_tex, 0);
        get_glBindFramebuffer()(GL_FRAMEBUFFER, was);
    }
    rt_log("[gl2] window renderbuffer %u: a %dx%d texture", window_rb, w, h);
}

void IMP__glBindRenderbuffer(CPU *c) { gl_last_call = "glBindRenderbuffer"; cur_rb = ARG(c, 1); get_glBindRenderbuffer()(ARG(c, 0), ARG(c, 1)); }
static int fbtrace(void) { static int on = -1; if (on < 0) on = getenv("PPN_GL_TRACE") != NULL; return on; }
/* with a render resolution, a renderbuffer the size of the window in points (its depth buffer) is made that many
   times bigger, to match the window's picture; the game is told the size it asked for */
static int window_sized(uint32_t w, uint32_t h) {
    extern int ios_render_scale(void);
    int k = ios_render_scale();
    return k > 1 && win_w && (int)w * k == win_w && (int)h * k == win_h ? k : 1;
}
void IMP__glRenderbufferStorage(CPU *c) {
    gl_last_call = "glRenderbufferStorage";
    uint32_t fmt = ARG(c, 1);
    if (fbtrace()) rt_log("[fbtrace] RenderbufferStorage rb %u fmt %x %ux%u", cur_rb, fmt, ARG(c, 2), ARG(c, 3));
    if (fmt == 0x81A5 /* DEPTH_COMPONENT16 */ || fmt == 0x81A6 /* DEPTH_COMPONENT24_OES */) fmt = 0x88F0;   /* depth24 + stencil8: always renderable */
    int k = window_sized(ARG(c, 2), ARG(c, 3));
    get_glRenderbufferStorage()(ARG(c, 0), fmt, (GLsizei)(ARG(c, 2) * k), (GLsizei)(ARG(c, 3) * k));
    note_rb(cur_rb, (int)ARG(c, 2), (int)ARG(c, 3));
}
void IMP__glRenderbufferStorageMultisample(CPU *c) {
    gl_last_call = "glRenderbufferStorageMultisample";
    GLint maxs = 4; get_glGetIntegerv()(GL_MAX_SAMPLES, &maxs);
    GLsizei s = (GLsizei)ARG(c, 1); if (s > maxs) s = maxs;
    uint32_t fmt = ARG(c, 2);
    if (fbtrace()) rt_log("[fbtrace] RenderbufferStorageMultisample rb %u samples %u fmt %x %ux%u", cur_rb, ARG(c, 1), fmt, ARG(c, 3), ARG(c, 4));
    if (fmt == 0x81A5 || fmt == 0x81A6) fmt = 0x88F0;
    int k = window_sized(ARG(c, 3), ARG(c, 4));
    get_glRenderbufferStorageMultisample()(ARG(c, 0), s, fmt, (GLsizei)(ARG(c, 3) * k), (GLsizei)(ARG(c, 4) * k));
    note_rb(cur_rb, (int)ARG(c, 3), (int)ARG(c, 4));
}
void IMP__glRenderbufferStorageMultisampleAPPLE(CPU *c) { IMP__glRenderbufferStorageMultisample(c); }
void IMP__glFramebufferRenderbuffer(CPU *c) {
    gl_last_call = "glFramebufferRenderbuffer";
    uint32_t target = ARG(c, 0), att = ARG(c, 1), rb = ARG(c, 3);
    if (fbtrace()) rt_log("[fbtrace] FramebufferRenderbuffer fb %u att %x rb %u (window rb %u)", bound_fb(GL_FRAMEBUFFER_BINDING), att, rb, window_rb);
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
    { static int n; if (fbtrace() && n++ < 400) rt_log("[fbtrace] BindFramebuffer %x %u (window fbo %u)", ARG(c, 0), fb, window_fbo); }
    get_glBindFramebuffer()(ARG(c, 0), fb ? fb : window_fbo);
    if (ARG(c, 0) != 0x8CA8 /* READ_FRAMEBUFFER */) cur_draw_fb = fb ? fb : window_fbo;
}
/* the render resolution (uikit.c): viewports and scissor boxes are that many times bigger while the game draws into
   the window, whose picture is (gl.c's box_to_window asks) */
int gl2_window_scale(void) {
    extern int ios_render_scale(void);
    int k = ios_render_scale();
    return k > 1 && window_fbo && cur_draw_fb == window_fbo ? k : 1;
}
/* glBlitFramebuffer: the rectangle drawn into is the render resolution's size when that's the window (the read one
   too when reading from the window, or from its depth buffer's size) */
void gl2_blit(CPU *c) {
    int32_t a[8]; for (int i = 0; i < 8; i++) a[i] = (int32_t)ARG(c, i);
    int kd = gl2_window_scale();
    GLint rf = 0; get_glGetIntegerv()(0x8CAA /* READ_FRAMEBUFFER_BINDING */, &rf);
    extern int ios_render_scale(void);
    int kr = ios_render_scale() > 1 && window_fbo && (uint32_t)rf == window_fbo ? ios_render_scale() : 1;
    for (int i = 0; i < 4; i++) a[i] *= kr;
    for (int i = 4; i < 8; i++) a[i] *= kd;
    get_glBlitFramebuffer()(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], (GLbitfield)ARG(c, 8), (GLenum)ARG(c, 9));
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
/* What iOS's GLSL compilers let through and Adreno or Mesa don't (Gangstar Vegas):
   - "#define NAME #define OTHER" on one line (a typo in the game's effect data): iOS took it as NAME defined (to
     the rest of the line, which nothing reads); it becomes "#define NAME".
   - GL_EXT_shadow_samplers in an ESSL 1.00 shader: Adreno's ES 3 driver doesn't offer it. Where the driver
     lacks it, shadow2DEXT / shadow2DProjEXT become a depth comparison on a plain sampler2D (and depth
     textures lose their compare mode: gl2_shadow_compare_off). */
int gl2_shadow_xlate = -1;
static int shadow_xlate(void);
int gl2_shadow_translating(void) { return shadow_xlate(); }
static int shadow_xlate(void) {
    if (gl2_shadow_xlate < 0) {
        const char *e = (const char *)get_glGetString()(GL_EXTENSIONS);
        gl2_shadow_xlate = getenv("PPN_SHADOW_XLATE") ? 1 : !(e && strstr(e, "GL_EXT_shadow_samplers"));
    }
    return gl2_shadow_xlate;
}
static void replace_all(char **buf, const char *from, const char *to) {
    size_t fl = strlen(from), tl = strlen(to), n = 0;
    for (char *p = *buf; (p = strstr(p, from)); p += fl) n++;
    if (!n) return;
    char *out = malloc(strlen(*buf) + n * (tl > fl ? tl - fl : 0) + 1), *o = out, *p = *buf, *q;
    while ((q = strstr(p, from))) { memcpy(o, p, (size_t)(q - p)); o += q - p; memcpy(o, to, tl); o += tl; p = q + fl; }
    strcpy(o, p); free(*buf); *buf = out;
}
static char *fix_shader_source(const char *src) {
    char *s = strdup(src);
    /* a second "#define" on a #define line: cut the line there */
    for (char *p = s; (p = strstr(p, "#define ")); ) {
        char *eol = strchr(p, '\n'); if (!eol) eol = p + strlen(p);
        char *second = strstr(p + 8, "#define");
        if (second && second < eol) { char *t = second; while (t > p && (t[-1] == ' ' || t[-1] == '\t')) t--; memset(t, ' ', (size_t)(eol - t)); }
        p = eol;
    }
    if (strstr(s, "GL_EXT_shadow_samplers") && shadow_xlate()) {
        for (char *p = s; (p = strstr(p, "#extension")); ) {   /* the directive goes; the line stays (line numbers) */
            char *eol = strchr(p, '\n'); if (!eol) eol = p + strlen(p);
            char *x = strstr(p, "GL_EXT_shadow_samplers");
            if (x && x < eol) memset(p, ' ', (size_t)(eol - p));
            p = eol;
        }
        replace_all(&s, "sampler2DShadow", "sampler2D");
        replace_all(&s, "shadow2DProjEXT", "ppn_shadow2DProj");
        replace_all(&s, "shadow2DEXT", "ppn_shadow2D");
        static const char *helpers =
            "highp float ppn_shadow2D(highp sampler2D s, highp vec3 c) { return step(c.z, texture2D(s, c.xy).r); }\n"
            "highp float ppn_shadow2DProj(highp sampler2D s, highp vec4 c) { highp vec3 p = c.xyz / c.w; return step(p.z, texture2D(s, p.xy).r); }\n";
        char *at = strstr(s, "void main");   /* before main, or before the first function that uses them */
        if (at) {
            /* back up to a line start that isn't inside a function: main's own line */
            while (at > s && at[-1] != '\n') at--;
            /* if a function before main uses the helpers, put them before that function's line instead */
            char *first_use = strstr(s, "ppn_shadow2D");
            if (first_use && first_use < at) {
                char *q = first_use;
                while (q > s) { char *ls = q; while (ls > s && ls[-1] != '\n') ls--; if (ls[0] != ' ' && ls[0] != '\t' && ls[0] != '{' && ls[0] != '}' && ls[0] != '\n' && ls[0] != '#') { at = ls; break; } q = ls > s ? ls - 1 : s; if (q == s) { at = s; break; } }
            }
            size_t off = (size_t)(at - s), hl = strlen(helpers);
            char *out = malloc(strlen(s) + hl + 1);
            memcpy(out, s, off); memcpy(out + off, helpers, hl); strcpy(out + off + hl, s + off);
            free(s); s = out;
        }
    }
    return s;
}
void IMP__glShaderSource(CPU *c) {
    gl_last_call = "glShaderSource";
    uint32_t sh = ARG(c, 0), n = ARG(c, 1), strs = ARG(c, 2), lens = ARG(c, 3);
    size_t total = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t p = LD32(strs + 4 * i); int32_t l = lens ? (int32_t)LD32(lens + 4 * i) : -1;
        total += l < 0 ? strlen((const char *)PTR(p)) : (size_t)l;
    }
    char *all = malloc(total + 1), *o = all;
    for (uint32_t i = 0; i < n; i++) {   /* one string, so the fixes can see across the game's pieces */
        uint32_t p = LD32(strs + 4 * i); int32_t l = lens ? (int32_t)LD32(lens + 4 * i) : -1;
        size_t k = l < 0 ? strlen((const char *)PTR(p)) : (size_t)l;
        memcpy(o, PTR(p), k); o += k;
    }
    *o = 0;
    char *fixed = fix_shader_source(all);
    const char *one = fixed;
    get_glShaderSource()(sh, 1, &one, NULL);
    free(all); free(fixed);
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
/* A varying the fragment shader reads and the vertex shader never declares: a link error on Adreno and Mesa,
   let through by iOS (Gangstar Vegas pairs a vertex shader built without its alpha define with a fragment
   shader built with one). The vertex shader gets the varying, set to 1.0 (alpha and fade factors read it), and
   the program is linked again. */
static char *shader_source(GLuint sh) {
    GLint n = 0; get_glGetShaderiv()(sh, GL_SHADER_SOURCE_LENGTH, &n);
    char *b = malloc((size_t)n + 1); b[0] = 0;
    if (n > 0) get_glGetShaderSource()(sh, n + 1, NULL, b);
    return b;
}
static int missing_varyings(const char *log, char names[][64], int max) {
    int k = 0;
    for (const char *p = log; (p = strstr(p, "input")) && k < max; p += 5) {
        const char *q = p + 5; while (*q == ' ' || *q == '`' || *q == '\'' || *q == '"') q++;
        int n = 0; while (n < 63 && (isalnum((unsigned char)q[n]) || q[n] == '_')) n++;
        if (!n || (!strstr(q + n, "no matching output") && !strstr(q + n, "not declared in output"))) continue;
        memcpy(names[k], q, (size_t)n); names[k][n] = 0;
        int dup = 0; for (int j = 0; j < k; j++) if (!strcmp(names[j], names[k])) dup = 1;
        if (!dup) k++;
    }
    return k;
}
static int add_varyings(GLuint prog, char names[][64], int n) {
    GLuint sh[8]; GLsizei ns = 0; get_glGetAttachedShaders()(prog, 8, &ns, sh);
    GLuint vs = 0, fs = 0;
    for (int i = 0; i < ns; i++) { GLint t = 0; get_glGetShaderiv()(sh[i], GL_SHADER_TYPE, &t); if (t == GL_VERTEX_SHADER) vs = sh[i]; else if (t == GL_FRAGMENT_SHADER) fs = sh[i]; }
    if (!vs || !fs) return 0;
    char *v = shader_source(vs), *f = shader_source(fs);
    char decls[1024] = "", sets[1024] = "";
    int added = 0;
    for (int i = 0; i < n; i++) {
        /* the fragment shader's declaration: "varying <precision> <type> name;" */
        char type[32] = "float", prec[16] = "";
        for (const char *p = f; (p = strstr(p, "varying")); p += 7) {
            const char *e = strchr(p, ';'); if (!e) break;
            const char *nm = strstr(p, names[i]); if (!nm || nm > e) continue;
            char words[3][32] = {{0}}; int w = 0; const char *q = p + 7;
            while (q < nm && w < 3) { while (q < nm && isspace((unsigned char)*q)) q++; int l = 0; while (q < nm && !isspace((unsigned char)*q) && l < 31) words[w][l++] = *q++; if (l) w++; }
            if (w == 2) { snprintf(prec, sizeof prec, "%s", words[0]); snprintf(type, sizeof type, "%s", words[1]); }
            else if (w == 1) snprintf(type, sizeof type, "%s", words[0]);
            break;
        }
        char one[160];
        snprintf(one, sizeof one, "varying %s %s %s;\n", prec, type, names[i]);
        strncat(decls, one, sizeof decls - strlen(decls) - 1);
        snprintf(one, sizeof one, " %s = %s(1.0);", names[i], type);
        strncat(sets, one, sizeof sets - strlen(sets) - 1);
        added++;
    }
    char *mainp = strstr(v, "void main");
    char *brace = mainp ? strchr(mainp, '{') : NULL;
    if (!added || !brace) { free(v); free(f); return 0; }
    char *line = mainp; while (line > v && line[-1] != '\n') line--;
    size_t a = (size_t)(line - v), b = (size_t)(brace + 1 - v), dl = strlen(decls), sl = strlen(sets);
    char *out = malloc(strlen(v) + dl + sl + 1);
    memcpy(out, v, a); memcpy(out + a, decls, dl); memcpy(out + a + dl, v + a, b - a);
    memcpy(out + dl + b, sets, sl); strcpy(out + dl + b + sl, v + b);
    const char *one = out;
    get_glShaderSource()(vs, 1, &one, NULL);
    get_glCompileShader()(vs);
    GLint ok = 0; get_glGetShaderiv()(vs, GL_COMPILE_STATUS, &ok);
    free(v); free(f); free(out);
    return ok;
}
void IMP__glLinkProgram(CPU *c) {
    gl_last_call = "glLinkProgram";
    GLuint prog = ARG(c, 0);
    get_glLinkProgram()(prog);
    GLint ok = 0; get_glGetProgramiv()(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = "", names[8][64];
        get_glGetProgramInfoLog()(prog, sizeof log, NULL, log);
        int n = missing_varyings(log, names, 8);
        if (n && add_varyings(prog, names, n)) {
            get_glLinkProgram()(prog);
            get_glGetProgramiv()(prog, GL_LINK_STATUS, &ok);
            static int told_fixed; if (told_fixed++ < 5) rt_log("[gl2] program %u: the vertex shader lacked %s%s; added (set to 1.0) and linked again: %s", prog, names[0], n > 1 ? " and more" : "", ok ? "linked" : "still failed");
            if (ok) return;
            get_glGetProgramInfoLog()(prog, sizeof log, NULL, log);
        }
        static int told; if (told++ < 20) rt_log("[gl2] program %u didn't link: %s", prog, log);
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
