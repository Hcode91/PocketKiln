// PocketKiln runtime - the "Skip repeated GL state calls" switch (PERF_STATE_CACHE) for the Direct3D 10/11 renderers.
//
// A renderer's per-draw state code calls the sc_* functions below instead of the GL ones. With the switch on, a call
// that would set what's already set is skipped. Every other GL state call in the file goes through the macros at
// the bottom, which forget everything the cache knows, so state set elsewhere (clears, copies, Present, the overlay)
// can never be mistaken for the cached state. With the switch off every sc_* call goes straight to GL.
//
// Include once per renderer, after the GL headers and before any GL call.
// SPDX-License-Identifier: MIT
#pragma once

#include <GLES3/gl3.h>
#include <cstring>
#include "perf_flags.h"

namespace kgl_sc {

struct Cache {
    uint8_t caps[8] = {};   // enable state per cached capability: 0 unknown, 1 off, 2 on
    GLenum bf[4] = {}, be[2] = {}, df = 0, cull = 0, front = 0, sf[2] = {}, so[2][3] = {};
    GLboolean cm[4] = {}, dm = 0;
    GLuint sm = 0, sfm[2] = {}, fbo = 0;
    GLint sref[2] = {}, sc[4] = {}, vp[4] = {};
    GLfloat bc[4] = {}, po[2] = {}, dr[2] = {};
    bool have_bf = false, have_be = false, have_cm = false, have_bc = false, have_df = false, have_dm = false,
         have_sf[2] = {}, have_so[2] = {}, have_sm = false, have_cull = false, have_front = false, have_sc = false,
         have_po = false, have_vp = false, have_dr = false, have_fbo = false;
};
static Cache g_c;

static inline bool on() { return kplat::perf(kplat::PERF_STATE_CACHE); }
static inline void forget() { if (on()) g_c = Cache(); }

static inline int cap_index(GLenum cap) {
    switch (cap) {
    case GL_BLEND: return 0;
    case GL_DEPTH_TEST: return 1;
    case GL_STENCIL_TEST: return 2;
    case GL_CULL_FACE: return 3;
    case GL_SCISSOR_TEST: return 4;
    case GL_POLYGON_OFFSET_FILL: return 5;
    default: return -1;
    }
}

} // namespace kgl_sc

// (names in brackets so the forgetting macros below don't apply inside these)
static inline void sc_set_cap(GLenum cap, bool enable) {
    int i = kgl_sc::cap_index(cap);
    if (kgl_sc::on() && i >= 0) {
        uint8_t want = enable ? 2 : 1;
        if (kgl_sc::g_c.caps[i] == want) return;
        kgl_sc::g_c.caps[i] = want;
    }
    if (enable) (glEnable)(cap); else (glDisable)(cap);
}
static inline void sc_enable(GLenum cap) { sc_set_cap(cap, true); }
static inline void sc_disable(GLenum cap) { sc_set_cap(cap, false); }

#define KGL_SC_SAME(have, ...) (kgl_sc::on() && kgl_sc::g_c.have && (__VA_ARGS__))

static inline void sc_blend_func(GLenum a, GLenum b, GLenum c, GLenum d) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_bf, k.bf[0] == a && k.bf[1] == b && k.bf[2] == c && k.bf[3] == d)) return;
    k.bf[0] = a; k.bf[1] = b; k.bf[2] = c; k.bf[3] = d; k.have_bf = true;
    (glBlendFuncSeparate)(a, b, c, d);
}
static inline void sc_blend_eq(GLenum a, GLenum b) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_be, k.be[0] == a && k.be[1] == b)) return;
    k.be[0] = a; k.be[1] = b; k.have_be = true;
    (glBlendEquationSeparate)(a, b);
}
static inline void sc_color_mask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_cm, k.cm[0] == r && k.cm[1] == g && k.cm[2] == b && k.cm[3] == a)) return;
    k.cm[0] = r; k.cm[1] = g; k.cm[2] = b; k.cm[3] = a; k.have_cm = true;
    (glColorMask)(r, g, b, a);
}
static inline void sc_blend_color(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_bc, k.bc[0] == r && k.bc[1] == g && k.bc[2] == b && k.bc[3] == a)) return;
    k.bc[0] = r; k.bc[1] = g; k.bc[2] = b; k.bc[3] = a; k.have_bc = true;
    (glBlendColor)(r, g, b, a);
}
static inline void sc_depth_func(GLenum f) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_df, k.df == f)) return;
    k.df = f; k.have_df = true;
    (glDepthFunc)(f);
}
static inline void sc_depth_mask(GLboolean m) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_dm, k.dm == m)) return;
    k.dm = m; k.have_dm = true;
    (glDepthMask)(m);
}
static inline void sc_stencil_func(GLenum face, GLenum f, GLint ref, GLuint mask) {
    auto& k = kgl_sc::g_c;
    int i = face == GL_BACK ? 1 : 0;
    if (KGL_SC_SAME(have_sf[i], k.sf[i] == f && k.sref[i] == ref && k.sfm[i] == mask)) return;
    k.sf[i] = f; k.sref[i] = ref; k.sfm[i] = mask; k.have_sf[i] = true;
    (glStencilFuncSeparate)(face, f, ref, mask);
}
static inline void sc_stencil_op(GLenum face, GLenum a, GLenum b, GLenum c) {
    auto& k = kgl_sc::g_c;
    int i = face == GL_BACK ? 1 : 0;
    if (KGL_SC_SAME(have_so[i], k.so[i][0] == a && k.so[i][1] == b && k.so[i][2] == c)) return;
    k.so[i][0] = a; k.so[i][1] = b; k.so[i][2] = c; k.have_so[i] = true;
    (glStencilOpSeparate)(face, a, b, c);
}
static inline void sc_stencil_mask(GLuint m) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_sm, k.sm == m)) return;
    k.sm = m; k.have_sm = true;
    (glStencilMask)(m);
}
static inline void sc_cull_face(GLenum f) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_cull, k.cull == f)) return;
    k.cull = f; k.have_cull = true;
    (glCullFace)(f);
}
static inline void sc_front_face(GLenum f) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_front, k.front == f)) return;
    k.front = f; k.have_front = true;
    (glFrontFace)(f);
}
static inline void sc_scissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_sc, k.sc[0] == x && k.sc[1] == y && k.sc[2] == w && k.sc[3] == h)) return;
    k.sc[0] = x; k.sc[1] = y; k.sc[2] = w; k.sc[3] = h; k.have_sc = true;
    (glScissor)(x, y, w, h);
}
static inline void sc_polygon_offset(GLfloat a, GLfloat b) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_po, k.po[0] == a && k.po[1] == b)) return;
    k.po[0] = a; k.po[1] = b; k.have_po = true;
    (glPolygonOffset)(a, b);
}
static inline void sc_viewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_vp, k.vp[0] == x && k.vp[1] == y && k.vp[2] == w && k.vp[3] == h)) return;
    k.vp[0] = x; k.vp[1] = y; k.vp[2] = w; k.vp[3] = h; k.have_vp = true;
    (glViewport)(x, y, w, h);
}
static inline void sc_depth_range(GLfloat n, GLfloat f) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_dr, k.dr[0] == n && k.dr[1] == f)) return;
    k.dr[0] = n; k.dr[1] = f; k.have_dr = true;
    (glDepthRangef)(n, f);
}
static inline void sc_bind_framebuffer(GLuint fbo) {
    auto& k = kgl_sc::g_c;
    if (KGL_SC_SAME(have_fbo, k.fbo == fbo)) return;
    k.fbo = fbo; k.have_fbo = true;
    (glBindFramebuffer)(GL_FRAMEBUFFER, fbo);
}
#undef KGL_SC_SAME

// Any other call that changes cached state: forget the cache, then make the call
#define glEnable(...) (kgl_sc::forget(), (glEnable)(__VA_ARGS__))
#define glDisable(...) (kgl_sc::forget(), (glDisable)(__VA_ARGS__))
#define glBlendFuncSeparate(...) (kgl_sc::forget(), (glBlendFuncSeparate)(__VA_ARGS__))
#define glBlendFunc(...) (kgl_sc::forget(), (glBlendFunc)(__VA_ARGS__))
#define glBlendEquationSeparate(...) (kgl_sc::forget(), (glBlendEquationSeparate)(__VA_ARGS__))
#define glBlendEquation(...) (kgl_sc::forget(), (glBlendEquation)(__VA_ARGS__))
#define glColorMask(...) (kgl_sc::forget(), (glColorMask)(__VA_ARGS__))
#define glBlendColor(...) (kgl_sc::forget(), (glBlendColor)(__VA_ARGS__))
#define glDepthFunc(...) (kgl_sc::forget(), (glDepthFunc)(__VA_ARGS__))
#define glDepthMask(...) (kgl_sc::forget(), (glDepthMask)(__VA_ARGS__))
#define glStencilFuncSeparate(...) (kgl_sc::forget(), (glStencilFuncSeparate)(__VA_ARGS__))
#define glStencilFunc(...) (kgl_sc::forget(), (glStencilFunc)(__VA_ARGS__))
#define glStencilOpSeparate(...) (kgl_sc::forget(), (glStencilOpSeparate)(__VA_ARGS__))
#define glStencilOp(...) (kgl_sc::forget(), (glStencilOp)(__VA_ARGS__))
#define glStencilMask(...) (kgl_sc::forget(), (glStencilMask)(__VA_ARGS__))
#define glStencilMaskSeparate(...) (kgl_sc::forget(), (glStencilMaskSeparate)(__VA_ARGS__))
#define glCullFace(...) (kgl_sc::forget(), (glCullFace)(__VA_ARGS__))
#define glFrontFace(...) (kgl_sc::forget(), (glFrontFace)(__VA_ARGS__))
#define glScissor(...) (kgl_sc::forget(), (glScissor)(__VA_ARGS__))
#define glPolygonOffset(...) (kgl_sc::forget(), (glPolygonOffset)(__VA_ARGS__))
#define glViewport(...) (kgl_sc::forget(), (glViewport)(__VA_ARGS__))
#define glDepthRangef(...) (kgl_sc::forget(), (glDepthRangef)(__VA_ARGS__))
#define glBindFramebuffer(...) (kgl_sc::forget(), (glBindFramebuffer)(__VA_ARGS__))
// (deleting the bound framebuffer binds 0, and a new one can get the same name)
#define glDeleteFramebuffers(...) (kgl_sc::forget(), (glDeleteFramebuffers)(__VA_ARGS__))
