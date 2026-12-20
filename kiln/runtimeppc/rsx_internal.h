// PocketKiln PS3 runtime - the RSX state the renderers share (rsx_soft.cpp keeps it and draws in software; rsx_gl.cpp
// draws the same things with OpenGL ES 3 when the host gives it a context).
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ps3 {
namespace rsx {

struct V4 { float x = 0, y = 0, z = 0, w = 0; float& operator[](int i) { return (&x)[i]; } float operator[](int i) const { return (&x)[i]; } };
static inline float f32(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

extern uint32_t reg[0x10000 / 4];   // method registers by (method >> 2)
inline uint32_t R(uint32_t m) { return reg[m >> 2]; }
extern uint32_t vp_ucode[512 * 4];
extern float vp_const[468 * 4];
extern uint64_t vp_const_serial;   // goes up whenever vp_const is written
extern V4 attr_const[16];
extern uint32_t prim;
extern uint64_t draws, tris;

struct ImmVtx { V4 a[16]; };

struct Tex {
    uint32_t ea = 0, w = 1, h = 1, fmt = 0, pitch = 0, remap = 0;
    bool linear = false, enabled = false, unnorm = false;
    uint32_t wrap_s = 1, wrap_t = 1;
};
Tex tex_state(int i);
V4 texel(const Tex& t, int x, int y);
float half_to_float(uint16_t h);

struct FpProgram { std::vector<uint32_t> w; };
FpProgram load_fp();

struct Surface {
    uint32_t color_ea = 0, depth_ea = 0, pitch = 0, zpitch = 0, w = 0, h = 0, fmt = 0, zfmt = 0, x = 0, y = 0;
    bool swizzled = false;
    // SET_SURFACE_COLOR_TARGET: which of the four colour surfaces (A B C D) are written; color_ea/pitch is the first of them
    int ntargets = 0;
    uint32_t target_ea[4] = {}, target_pitch[4] = {};
    int target_out[4] = {};   // which fragment output feeds each written surface
};
Surface surface();
void fetch_vertex(uint32_t index, V4* in);
uint32_t ea_of(uint32_t off, uint32_t loc);

}  // namespace rsx

// the OpenGL ES renderer (rsx_gl.cpp). Everything runs on the RSX thread.
bool rsx_gl_active();   // true once the host's GL context is up (tried at the first draw); false: software
constexpr uint32_t RSX_RESTART = 0xFFFFFFFFu;   // in a draw's index list: the primitive starts again
void rsx_gl_draw(const std::vector<uint32_t>& indices, const std::vector<rsx::ImmVtx>* imm);
void rsx_gl_clear(uint32_t mask);
// shows the colour buffer at ea (what the game flips to); false if the GL renderer isn't running
bool rsx_gl_present(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch);
void rsx_gl_poll();   // on the RSX thread between commands: a flip another thread asked for
// desktop checks: a render target as the game would see it in memory (X8R8G8B8 rows), drawn by GL
bool rsx_gl_read(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch, std::vector<uint8_t>& out);

}  // namespace ps3
