// PocketKiln runtime - a drawing thread for the Direct3D 9 layer (per game: "render_thread" in its config).
//
// Normally the game thread makes every GL call itself, so a frame takes the game's own work plus the GL driver's.
// With the drawing thread on, the game thread only records its GL calls (with copies of the data they read) into a
// command list, and a second thread that owns the GL context plays them back: the driver's work for one frame
// overlaps the game's work on the next. The game is held to one frame ahead.
//
// rt_d3d9.cpp includes this after the GL headers (and gl_bc_decode.h), so its gl* calls go through the wrappers
// below. With the drawing thread off (every other game) each wrapper is just the GL call.
//   - plain calls (state, binds, draws) are recorded;
//   - calls that take data (uploads, uniform arrays, name lists) record a copy of it;
//   - calls that return something (glGet*, glCreate*, glReadPixels, ...) wait for the drawing thread to catch up
//     and run there (kgt::sync); glGen* hand out names made ahead in batches, so creating a texture doesn't wait;
//   - code that needs many returns in a row (linking a program, finding its uniforms) runs whole on the drawing
//     thread through kgt::sync, where the wrappers call GL directly.
// SPDX-License-Identifier: MIT
#pragma once

#include <GLES3/gl3.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

namespace kgt {

extern bool g_on;                   // the drawing thread is running (set once, before any recording)
extern thread_local bool t_direct;  // this thread has the GL context (the drawing thread itself, or a shared one)
inline bool direct() { return !g_on || t_direct; }

struct alignas(16) Cmd { void (*run)(void*); void (*kill)(void*); uint32_t size; };

void* alloc(uint32_t bytes);            // room in the list being recorded (stays put until it has been played)
void split_if_long();                   // hands a long list over (only where no copy waits for its command)
extern thread_local int t_copies;       // copies recorded whose command hasn't been yet
void submit(bool frame_end);            // hands what's recorded to the drawing thread; at a frame's end, keeps the
                                        // game no more than one frame ahead
void wait_done(std::atomic<bool>& done);
bool start(bool (*release)(), bool (*acquire)());   // moves the GL context to a new drawing thread
void log_stats();

template <class F> inline void defer(F&& f) {
    using T = std::decay_t<F>;
    if (!t_copies) split_if_long();
    uint32_t body = (uint32_t)((sizeof(T) + 15) & ~(size_t)15);
    void* p = alloc((uint32_t)sizeof(Cmd) + body);
    Cmd* c = (Cmd*)p;
    c->run = [](void* q) { (*(T*)q)(); };
    c->kill = [](void* q) { ((T*)q)->~T(); };
    c->size = (uint32_t)sizeof(Cmd) + body;
    new ((char*)p + sizeof(Cmd)) T(std::forward<F>(f));
    t_copies = 0;   // (a command follows the copies it reads)
}
// A copy of `n` bytes in the list being recorded, freed with it.
inline const void* copy(const void* src, size_t n) {
    if (!src || !n) return src;
    if (!t_copies) split_if_long();
    ++t_copies;
    uint32_t body = (uint32_t)((n + 15) & ~(size_t)15);
    void* p = alloc((uint32_t)sizeof(Cmd) + body);
    Cmd* c = (Cmd*)p;   // a command that does nothing: just room
    c->run = [](void*) {};
    c->kill = [](void*) {};
    c->size = (uint32_t)sizeof(Cmd) + body;
    void* d = (char*)p + sizeof(Cmd);
    memcpy(d, src, n);
    return d;
}
// Runs f on the drawing thread (after everything recorded before it) and returns its result.
template <class F> inline auto sync(F&& f) -> decltype(f()) {
    using R = decltype(f());
    if (direct()) return f();
    std::atomic<bool> done{false};
    if constexpr (std::is_void_v<R>) {
        defer([&] { f(); done.store(true, std::memory_order_release); });
        submit(false);
        wait_done(done);
    } else {
        R r{};
        defer([&] { r = f(); done.store(true, std::memory_order_release); });
        submit(false);
        wait_done(done);
        return r;
    }
}

GLint unpack_alignment();   // the alignment the recorded glPixelStorei calls leave
void set_unpack_alignment(GLint a);
// Bytes a w x h x d upload of format/type reads (rows padded to the unpack alignment, the last row not).
inline size_t upload_bytes(GLenum format, GLenum type, GLsizei w, GLsizei h, GLsizei d) {
    if (w <= 0 || h <= 0 || d <= 0) return 0;
    int comps = format == GL_RGBA || format == GL_RGBA_INTEGER ? 4 : format == GL_RGB || format == GL_RGB_INTEGER ? 3
              : format == GL_RG || format == GL_RG_INTEGER ? 2 : 1;
    int csize = 1;
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: csize = 1; break;
    case GL_HALF_FLOAT: case GL_UNSIGNED_SHORT: case GL_SHORT: csize = 2; break;
    case GL_FLOAT: case GL_UNSIGNED_INT: case GL_INT: csize = 4; break;
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: comps = 1; csize = 2; break;
    case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_24_8: case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV: comps = 1; csize = 4; break;
    }
    size_t px = (size_t)comps * csize, a = (size_t)unpack_alignment();
    size_t row = ((size_t)w * px + a - 1) / a * a;
    return row * ((size_t)h * d - 1) + (size_t)w * px;
}
GLuint pooled_name(int kind);   // a name made ahead (0 textures, 1 buffers, 2 framebuffers, 3 renderbuffers, 4 samplers,
                                // 5 vertex arrays)

} // namespace kgt

// ---- the wrappers
#define KGT_PLAIN(name, params, args)                                                     \
    inline void kgt_##name params {                                                       \
        if (kgt::direct()) { ::name args; return; }                                       \
        kgt::defer([=] { ::name args; });                                                 \
    }
KGT_PLAIN(glActiveTexture, (GLenum a), (a))
KGT_PLAIN(glAttachShader, (GLuint a, GLuint b), (a, b))
KGT_PLAIN(glBindBuffer, (GLenum a, GLuint b), (a, b))
KGT_PLAIN(glBindFramebuffer, (GLenum a, GLuint b), (a, b))
KGT_PLAIN(glBindRenderbuffer, (GLenum a, GLuint b), (a, b))
KGT_PLAIN(glBindSampler, (GLuint a, GLuint b), (a, b))
KGT_PLAIN(glBindTexture, (GLenum a, GLuint b), (a, b))
KGT_PLAIN(glBindVertexArray, (GLuint a), (a))
KGT_PLAIN(glBlendColor, (GLfloat a, GLfloat b, GLfloat c, GLfloat d), (a, b, c, d))
KGT_PLAIN(glBlendEquationSeparate, (GLenum a, GLenum b), (a, b))
KGT_PLAIN(glBlendFunc, (GLenum a, GLenum b), (a, b))
KGT_PLAIN(glBlendFuncSeparate, (GLenum a, GLenum b, GLenum c, GLenum d), (a, b, c, d))
KGT_PLAIN(glBlitFramebuffer, (GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield i, GLenum j),
          (a, b, c, d, e, f, g, h, i, j))
KGT_PLAIN(glClear, (GLbitfield a), (a))
KGT_PLAIN(glClearColor, (GLfloat a, GLfloat b, GLfloat c, GLfloat d), (a, b, c, d))
KGT_PLAIN(glClearDepthf, (GLfloat a), (a))
KGT_PLAIN(glClearStencil, (GLint a), (a))
KGT_PLAIN(glColorMask, (GLboolean a, GLboolean b, GLboolean c, GLboolean d), (a, b, c, d))
KGT_PLAIN(glCompileShader, (GLuint a), (a))
KGT_PLAIN(glCopyTexSubImage2D, (GLenum a, GLint b, GLint c, GLint d, GLint e, GLint f, GLsizei g, GLsizei h), (a, b, c, d, e, f, g, h))
KGT_PLAIN(glCullFace, (GLenum a), (a))
KGT_PLAIN(glDeleteProgram, (GLuint a), (a))
KGT_PLAIN(glDeleteShader, (GLuint a), (a))
KGT_PLAIN(glDeleteSync, (GLsync a), (a))
KGT_PLAIN(glDepthFunc, (GLenum a), (a))
KGT_PLAIN(glDepthMask, (GLboolean a), (a))
KGT_PLAIN(glDepthRangef, (GLfloat a, GLfloat b), (a, b))
KGT_PLAIN(glDisable, (GLenum a), (a))
KGT_PLAIN(glDisableVertexAttribArray, (GLuint a), (a))
KGT_PLAIN(glDrawArrays, (GLenum a, GLint b, GLsizei c), (a, b, c))
KGT_PLAIN(glDrawElements, (GLenum a, GLsizei b, GLenum c, const void* d), (a, b, c, d))   // (d: an offset in the bound buffer)
KGT_PLAIN(glDrawElementsInstanced, (GLenum a, GLsizei b, GLenum c, const void* d, GLsizei e), (a, b, c, d, e))
KGT_PLAIN(glEnable, (GLenum a), (a))
KGT_PLAIN(glEnableVertexAttribArray, (GLuint a), (a))
KGT_PLAIN(glFlush, (), ())
KGT_PLAIN(glFramebufferRenderbuffer, (GLenum a, GLenum b, GLenum c, GLuint d), (a, b, c, d))
KGT_PLAIN(glFramebufferTexture2D, (GLenum a, GLenum b, GLenum c, GLuint d, GLint e), (a, b, c, d, e))
KGT_PLAIN(glFramebufferTextureLayer, (GLenum a, GLenum b, GLuint c, GLint d, GLint e), (a, b, c, d, e))
KGT_PLAIN(glFrontFace, (GLenum a), (a))
KGT_PLAIN(glGenerateMipmap, (GLenum a), (a))
KGT_PLAIN(glLinkProgram, (GLuint a), (a))
KGT_PLAIN(glPolygonOffset, (GLfloat a, GLfloat b), (a, b))
KGT_PLAIN(glProgramParameteri, (GLuint a, GLenum b, GLint c), (a, b, c))
KGT_PLAIN(glRenderbufferStorage, (GLenum a, GLenum b, GLsizei c, GLsizei d), (a, b, c, d))
KGT_PLAIN(glSamplerParameteri, (GLuint a, GLenum b, GLint c), (a, b, c))
KGT_PLAIN(glScissor, (GLint a, GLint b, GLsizei c, GLsizei d), (a, b, c, d))
KGT_PLAIN(glStencilFunc, (GLenum a, GLint b, GLuint c), (a, b, c))
KGT_PLAIN(glStencilFuncSeparate, (GLenum a, GLenum b, GLint c, GLuint d), (a, b, c, d))
KGT_PLAIN(glStencilMask, (GLuint a), (a))
KGT_PLAIN(glStencilOp, (GLenum a, GLenum b, GLenum c), (a, b, c))
KGT_PLAIN(glStencilOpSeparate, (GLenum a, GLenum b, GLenum c, GLenum d), (a, b, c, d))
KGT_PLAIN(glTexParameteri, (GLenum a, GLenum b, GLint c), (a, b, c))
KGT_PLAIN(glTexStorage2D, (GLenum a, GLsizei b, GLenum c, GLsizei d, GLsizei e), (a, b, c, d, e))
KGT_PLAIN(glUniform1f, (GLint a, GLfloat b), (a, b))
KGT_PLAIN(glUniform1i, (GLint a, GLint b), (a, b))
KGT_PLAIN(glUniform2i, (GLint a, GLint b, GLint c), (a, b, c))
KGT_PLAIN(glUniform4f, (GLint a, GLfloat b, GLfloat c, GLfloat d, GLfloat e), (a, b, c, d, e))
KGT_PLAIN(glUseProgram, (GLuint a), (a))
KGT_PLAIN(glVertexAttribDivisor, (GLuint a, GLuint b), (a, b))
KGT_PLAIN(glVertexAttribPointer, (GLuint a, GLint b, GLenum c, GLboolean d, GLsizei e, const void* f), (a, b, c, d, e, f))   // (f: an offset)
KGT_PLAIN(glViewport, (GLint a, GLint b, GLsizei c, GLsizei d), (a, b, c, d))
#undef KGT_PLAIN

// calls that read data: the data is copied when recorded
inline void kgt_glPixelStorei(GLenum a, GLint b) {
    if (a == GL_UNPACK_ALIGNMENT) kgt::set_unpack_alignment(b);
    if (kgt::direct()) { ::glPixelStorei(a, b); return; }
    kgt::defer([=] { ::glPixelStorei(a, b); });
}
inline void kgt_glBufferData(GLenum a, GLsizeiptr n, const void* data, GLenum u) {
    if (kgt::direct()) { ::glBufferData(a, n, data, u); return; }
    const void* p = kgt::copy(data, (size_t)n);
    kgt::defer([=] { ::glBufferData(a, n, p, u); });
}
inline void kgt_glBufferSubData(GLenum a, GLintptr o, GLsizeiptr n, const void* data) {
    if (kgt::direct()) { ::glBufferSubData(a, o, n, data); return; }
    const void* p = kgt::copy(data, (size_t)n);
    kgt::defer([=] { ::glBufferSubData(a, o, n, p); });
}
inline void kgt_glCompressedTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei n, const void* data) {
    if (kgt::direct()) { ::glCompressedTexSubImage2D(t, l, x, y, w, h, f, n, data); return; }
    const void* p = kgt::copy(data, (size_t)n);
    kgt::defer([=] { ::glCompressedTexSubImage2D(t, l, x, y, w, h, f, n, p); });
}
inline void kgt_glTexImage2D(GLenum t, GLint l, GLint in, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void* data) {
    if (kgt::direct()) { ::glTexImage2D(t, l, in, w, h, b, f, ty, data); return; }
    const void* p = kgt::copy(data, kgt::upload_bytes(f, ty, w, h, 1));
    kgt::defer([=] { ::glTexImage2D(t, l, in, w, h, b, f, ty, p); });
}
inline void kgt_glTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* data) {
    if (kgt::direct()) { ::glTexSubImage2D(t, l, x, y, w, h, f, ty, data); return; }
    const void* p = kgt::copy(data, kgt::upload_bytes(f, ty, w, h, 1));
    kgt::defer([=] { ::glTexSubImage2D(t, l, x, y, w, h, f, ty, p); });
}
inline void kgt_glTexImage3D(GLenum t, GLint l, GLint in, GLsizei w, GLsizei h, GLsizei d, GLint b, GLenum f, GLenum ty, const void* data) {
    if (kgt::direct()) { ::glTexImage3D(t, l, in, w, h, d, b, f, ty, data); return; }
    const void* p = kgt::copy(data, kgt::upload_bytes(f, ty, w, h, d));
    kgt::defer([=] { ::glTexImage3D(t, l, in, w, h, d, b, f, ty, p); });
}
inline void kgt_glTexSubImage3D(GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, const void* data) {
    if (kgt::direct()) { ::glTexSubImage3D(t, l, x, y, z, w, h, d, f, ty, data); return; }
    const void* p = kgt::copy(data, kgt::upload_bytes(f, ty, w, h, d));
    kgt::defer([=] { ::glTexSubImage3D(t, l, x, y, z, w, h, d, f, ty, p); });
}
#define KGT_ARRAY(name, T, per)                                                            \
    inline void kgt_##name(GLint loc, GLsizei n, const T* v) {                             \
        if (kgt::direct()) { ::name(loc, n, v); return; }                                  \
        const T* p = (const T*)kgt::copy(v, sizeof(T) * (per) * (size_t)n);                \
        kgt::defer([=] { ::name(loc, n, p); });                                            \
    }
KGT_ARRAY(glUniform1iv, GLint, 1)
KGT_ARRAY(glUniform4fv, GLfloat, 4)
KGT_ARRAY(glUniform4iv, GLint, 4)
#undef KGT_ARRAY
inline void kgt_glUniformMatrix4fv(GLint loc, GLsizei n, GLboolean tr, const GLfloat* v) {
    if (kgt::direct()) { ::glUniformMatrix4fv(loc, n, tr, v); return; }
    const GLfloat* p = (const GLfloat*)kgt::copy(v, sizeof(GLfloat) * 16 * (size_t)n);
    kgt::defer([=] { ::glUniformMatrix4fv(loc, n, tr, p); });
}
inline void kgt_glDrawBuffers(GLsizei n, const GLenum* v) {
    if (kgt::direct()) { ::glDrawBuffers(n, v); return; }
    const GLenum* p = (const GLenum*)kgt::copy(v, sizeof(GLenum) * (size_t)n);
    kgt::defer([=] { ::glDrawBuffers(n, p); });
}
inline void kgt_glInvalidateFramebuffer(GLenum t, GLsizei n, const GLenum* v) {
    if (kgt::direct()) { ::glInvalidateFramebuffer(t, n, v); return; }
    const GLenum* p = (const GLenum*)kgt::copy(v, sizeof(GLenum) * (size_t)n);
    kgt::defer([=] { ::glInvalidateFramebuffer(t, n, p); });
}
#define KGT_DELETE(name)                                                                   \
    inline void kgt_##name(GLsizei n, const GLuint* v) {                                   \
        if (kgt::direct()) { ::name(n, v); return; }                                       \
        const GLuint* p = (const GLuint*)kgt::copy(v, sizeof(GLuint) * (size_t)n);         \
        kgt::defer([=] { ::name(n, p); });                                                 \
    }
KGT_DELETE(glDeleteFramebuffers)
KGT_DELETE(glDeleteTextures)
KGT_DELETE(glDeleteBuffers)
KGT_DELETE(glDeleteRenderbuffers)
#undef KGT_DELETE
inline void kgt_glShaderSource(GLuint s, GLsizei n, const GLchar* const* str, const GLint* len) {
    if (kgt::direct()) { ::glShaderSource(s, n, str, len); return; }
    // (rt_d3d9.cpp only compiles inside kgt::sync, where this is direct; kept whole for safety)
    kgt::sync([&] { ::glShaderSource(s, n, str, len); });
}
inline void kgt_glProgramBinary(GLuint p, GLenum f, const void* data, GLsizei n) {
    if (kgt::direct()) { ::glProgramBinary(p, f, data, n); return; }
    const void* q = kgt::copy(data, (size_t)n);
    kgt::defer([=] { ::glProgramBinary(p, f, q, n); });
}

// names: from the batches made ahead
#define KGT_GEN(name, kind)                                                                \
    inline void kgt_##name(GLsizei n, GLuint* out) {                                       \
        if (kgt::direct()) { ::name(n, out); return; }                                     \
        for (GLsizei i = 0; i < n; ++i) out[i] = kgt::pooled_name(kind);                   \
    }
KGT_GEN(glGenTextures, 0)
KGT_GEN(glGenBuffers, 1)
KGT_GEN(glGenFramebuffers, 2)
KGT_GEN(glGenRenderbuffers, 3)
KGT_GEN(glGenSamplers, 4)
KGT_GEN(glGenVertexArrays, 5)
#undef KGT_GEN

// calls that return something: run on the drawing thread, waiting for it
#define KGT_SYNC(ret, name, params, args)                                                  \
    inline ret kgt_##name params { return kgt::sync([&] { return ::name args; }); }
#define KGT_SYNCV(name, params, args)                                                      \
    inline void kgt_##name params { kgt::sync([&] { ::name args; }); }
KGT_SYNC(GLenum, glCheckFramebufferStatus, (GLenum a), (a))
KGT_SYNC(GLenum, glClientWaitSync, (GLsync a, GLbitfield b, GLuint64 c), (a, b, c))
KGT_SYNC(GLuint, glCreateProgram, (), ())
KGT_SYNC(GLuint, glCreateShader, (GLenum a), (a))
KGT_SYNC(GLsync, glFenceSync, (GLenum a, GLbitfield b), (a, b))
KGT_SYNC(GLenum, glGetError, (), ())
KGT_SYNC(const GLubyte*, glGetString, (GLenum a), (a))
KGT_SYNC(const GLubyte*, glGetStringi, (GLenum a, GLuint b), (a, b))
KGT_SYNC(GLint, glGetUniformLocation, (GLuint a, const GLchar* b), (a, b))
KGT_SYNC(GLboolean, glIsEnabled, (GLenum a), (a))
KGT_SYNC(void*, glMapBufferRange, (GLenum a, GLintptr b, GLsizeiptr c, GLbitfield d), (a, b, c, d))
KGT_SYNCV(glGetBooleanv, (GLenum a, GLboolean* b), (a, b))
KGT_SYNCV(glGetFloatv, (GLenum a, GLfloat* b), (a, b))
KGT_SYNCV(glGetIntegerv, (GLenum a, GLint* b), (a, b))
KGT_SYNCV(glGetProgramBinary, (GLuint a, GLsizei b, GLsizei* c, GLenum* d, void* e), (a, b, c, d, e))
KGT_SYNCV(glGetProgramInfoLog, (GLuint a, GLsizei b, GLsizei* c, GLchar* d), (a, b, c, d))
KGT_SYNCV(glGetProgramiv, (GLuint a, GLenum b, GLint* c), (a, b, c))
KGT_SYNCV(glGetShaderInfoLog, (GLuint a, GLsizei b, GLsizei* c, GLchar* d), (a, b, c, d))
KGT_SYNCV(glGetShaderiv, (GLuint a, GLenum b, GLint* c), (a, b, c))
KGT_SYNCV(glReadPixels, (GLint a, GLint b, GLsizei c, GLsizei d, GLenum e, GLenum f, void* g), (a, b, c, d, e, f, g))
#undef KGT_SYNC
#undef KGT_SYNCV

#define glActiveTexture kgt_glActiveTexture
#define glAttachShader kgt_glAttachShader
#define glBindBuffer kgt_glBindBuffer
#define glBindFramebuffer kgt_glBindFramebuffer
#define glBindRenderbuffer kgt_glBindRenderbuffer
#define glBindSampler kgt_glBindSampler
#define glBindTexture kgt_glBindTexture
#define glBindVertexArray kgt_glBindVertexArray
#define glBlendColor kgt_glBlendColor
#define glBlendEquationSeparate kgt_glBlendEquationSeparate
#define glBlendFunc kgt_glBlendFunc
#define glBlendFuncSeparate kgt_glBlendFuncSeparate
#define glBlitFramebuffer kgt_glBlitFramebuffer
#define glClear kgt_glClear
#define glClearColor kgt_glClearColor
#define glClearDepthf kgt_glClearDepthf
#define glClearStencil kgt_glClearStencil
#define glColorMask kgt_glColorMask
#define glCompileShader kgt_glCompileShader
#define glCopyTexSubImage2D kgt_glCopyTexSubImage2D
#define glCullFace kgt_glCullFace
#define glDeleteProgram kgt_glDeleteProgram
#define glDeleteShader kgt_glDeleteShader
#define glDeleteSync kgt_glDeleteSync
#define glDepthFunc kgt_glDepthFunc
#define glDepthMask kgt_glDepthMask
#define glDepthRangef kgt_glDepthRangef
#define glDisable kgt_glDisable
#define glDisableVertexAttribArray kgt_glDisableVertexAttribArray
#define glDrawArrays kgt_glDrawArrays
#define glDrawElements kgt_glDrawElements
#define glDrawElementsInstanced kgt_glDrawElementsInstanced
#define glEnable kgt_glEnable
#define glEnableVertexAttribArray kgt_glEnableVertexAttribArray
#define glFlush kgt_glFlush
#define glFramebufferRenderbuffer kgt_glFramebufferRenderbuffer
#define glFramebufferTexture2D kgt_glFramebufferTexture2D
#define glFramebufferTextureLayer kgt_glFramebufferTextureLayer
#define glFrontFace kgt_glFrontFace
#define glGenerateMipmap kgt_glGenerateMipmap
#define glLinkProgram kgt_glLinkProgram
#define glPolygonOffset kgt_glPolygonOffset
#define glProgramParameteri kgt_glProgramParameteri
#define glRenderbufferStorage kgt_glRenderbufferStorage
#define glSamplerParameteri kgt_glSamplerParameteri
#define glScissor kgt_glScissor
#define glStencilFunc kgt_glStencilFunc
#define glStencilFuncSeparate kgt_glStencilFuncSeparate
#define glStencilMask kgt_glStencilMask
#define glStencilOp kgt_glStencilOp
#define glStencilOpSeparate kgt_glStencilOpSeparate
#define glTexParameteri kgt_glTexParameteri
#define glTexStorage2D kgt_glTexStorage2D
#define glUniform1f kgt_glUniform1f
#define glUniform1i kgt_glUniform1i
#define glUniform2i kgt_glUniform2i
#define glUniform4f kgt_glUniform4f
#define glUseProgram kgt_glUseProgram
#define glVertexAttribDivisor kgt_glVertexAttribDivisor
#define glVertexAttribPointer kgt_glVertexAttribPointer
#define glViewport kgt_glViewport
#define glPixelStorei kgt_glPixelStorei
#define glBufferData kgt_glBufferData
#define glBufferSubData kgt_glBufferSubData
#define glCompressedTexSubImage2D kgt_glCompressedTexSubImage2D
#define glTexImage2D kgt_glTexImage2D
#define glTexSubImage2D kgt_glTexSubImage2D
#define glTexImage3D kgt_glTexImage3D
#define glTexSubImage3D kgt_glTexSubImage3D
#define glUniform1iv kgt_glUniform1iv
#define glUniform4fv kgt_glUniform4fv
#define glUniform4iv kgt_glUniform4iv
#define glUniformMatrix4fv kgt_glUniformMatrix4fv
#define glDrawBuffers kgt_glDrawBuffers
#define glInvalidateFramebuffer kgt_glInvalidateFramebuffer
#define glDeleteFramebuffers kgt_glDeleteFramebuffers
#define glDeleteTextures kgt_glDeleteTextures
#define glDeleteBuffers kgt_glDeleteBuffers
#define glDeleteRenderbuffers kgt_glDeleteRenderbuffers
#define glShaderSource kgt_glShaderSource
#define glProgramBinary kgt_glProgramBinary
#define glGenTextures kgt_glGenTextures
#define glGenBuffers kgt_glGenBuffers
#define glGenFramebuffers kgt_glGenFramebuffers
#define glGenRenderbuffers kgt_glGenRenderbuffers
#define glGenSamplers kgt_glGenSamplers
#define glGenVertexArrays kgt_glGenVertexArrays
#define glCheckFramebufferStatus kgt_glCheckFramebufferStatus
#define glClientWaitSync kgt_glClientWaitSync
#define glCreateProgram kgt_glCreateProgram
#define glCreateShader kgt_glCreateShader
#define glFenceSync kgt_glFenceSync
#define glGetError kgt_glGetError
#define glGetString kgt_glGetString
#define glGetStringi kgt_glGetStringi
#define glGetUniformLocation kgt_glGetUniformLocation
#define glIsEnabled kgt_glIsEnabled
#define glMapBufferRange kgt_glMapBufferRange
#define glGetBooleanv kgt_glGetBooleanv
#define glGetFloatv kgt_glGetFloatv
#define glGetIntegerv kgt_glGetIntegerv
#define glGetProgramBinary kgt_glGetProgramBinary
#define glGetProgramInfoLog kgt_glGetProgramInfoLog
#define glGetProgramiv kgt_glGetProgramiv
#define glGetShaderInfoLog kgt_glGetShaderInfoLog
#define glGetShaderiv kgt_glGetShaderiv
#define glReadPixels kgt_glReadPixels
