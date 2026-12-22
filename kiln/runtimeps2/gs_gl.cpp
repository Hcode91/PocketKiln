// PocketKiln PS2 runtime - the Graphics Synthesizer on the GPU (OpenGL ES 3 with framebuffer fetch), on a thread of
// its own. The GIF side (gs.cpp) queues what the game does, in order; this side does it.
//
// The GS's 4 MB is kept twice: GS_VRAM, and as textures for the areas the game draws to (colour and depth "targets").
// Which one is current is tracked for each of the 512 pages (8 KB): a page a target has drawn to is read back only if
// something needs its bytes, and one that was uploaded to is loaded into a target only when it's drawn over. The
// pixel pipeline (alpha test, destination alpha, depth test, blending, masks) is done in the shader on whole numbers,
// reading the target's own pixel, so it follows the GS (and the software renderer) step by step.
// SPDX-License-Identifier: MIT
#include "gs_int.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GLES2/gl2ext.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace ps2 {
void vk_probe();   // vk_probe.cpp
namespace {

using Clock = std::chrono::steady_clock;
uint64_t us() { return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count(); }

// ---------------------------------------------------------------- the queue
struct GV { float x, y, z; uint32_t zi; uint8_t c[4]; float s, t, q, f; };   // a vertex

// what a draw depends on (compared as bytes: no padding, everything set)
struct State {
    uint32_t fbp, fbw, fpsm, fbmsk, zbp, zpsm;
    uint32_t tme, fge, abe, fst, ztst, zwrite, ate, atst, aref, afail, date, datm;
    uint32_t a, b, c, d, fix, pabe, fba, colclamp, fogcol, zflat;
    uint32_t tbp, tbw, psm, tw, th, tcc, tfx, csa, wms, wmt, minu, maxu, minv, maxv, ta0, ta1, aem, bilinear;
    uint32_t lines;
    int32_t sx0, sy0, sx1, sy1;
};

enum Op { DRAW, CLUT, XFER, DATA, COPY, FETCH, SHOW, ZHINT };   // ZHINT: see gpu_read_small
struct Cmd {
    Op op;
    uint32_t at = 0, n = 0;              // vertices / bytes
    uint32_t serial = 0;                 // DRAW: the state's name (gpu_prim)
    State st;                            // DRAW
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // DRAW: the pixels it can touch
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;   // DRAW: the texels
    uint64_t r[3] = {};                  // CLUT: TEX0, TEXA, TEXCLUT
    Xfer x;                              // XFER; COPY: the destination
    int spsm = 0; uint32_t sbp = 0, sbw = 0, sx = 0, sy = 0;   // COPY: the source
    Shown s{};                           // SHOW
};
struct Chunk {
    std::vector<Cmd> cmds;
    std::vector<GV> verts;
    std::vector<uint8_t> data;
    int shows = 0;
};

std::mutex g_m;
std::condition_variable g_cv, g_done_cv;
std::deque<std::unique_ptr<Chunk>> g_q;
std::vector<std::unique_ptr<Chunk>> g_free;
int g_queued_shows = 0;
bool g_busy = false;
int g_state = 0;   // 0 not tried, 1 running, -1 no GPU renderer
std::unique_ptr<Chunk> g_ch;   // being filled (GIF side)
uint64_t g_clut_key[3] = {~0ull, ~0ull, ~0ull};   // the CLUT load last asked for, while nothing can have changed its colours
// CLUT loads wait here until something is drawn with a palette (or their colours are about to be replaced): games load
// some they never use, from wherever the register happens to point (the frame buffer, which would be read back)
struct ClutLoad { uint64_t r[3]; };
std::vector<ClutLoad> g_cluts;
// what makes the GPU finish one batch of drawing and start another (costly on a phone's GPU, which draws a batch
// tile by tile and has to store and reload the whole buffer in between): drawing to a different buffer, drawing
// from a copy of the buffer being drawn to, and memory loaded into a buffer that is being drawn to
std::atomic<uint64_t> g_st_spared{0}, g_st_zlate{0}, g_st_same_show{0}, g_st_px{0};
std::atomic<uint64_t> g_st_big{0}, g_st_passes{0}, g_st_selfcopy{0}, g_st_pagein{0};
GLuint g_pass_fbo = 0;   // the framebuffer the last draw went to (0: something else was done since)
// The GPU's own time by kind of work, for the speed line (EXT_disjoint_timer_query): what the drawing thread waits for
// is seen when a picture is shown, whatever it was spent on.
enum { Q_BIG, Q_SMALL, Q_SHOW, Q_OTHER, Q_KINDS };
bool g_q_on = false;
void (*q_gen)(GLsizei, GLuint*) = nullptr;
void (*q_begin)(GLenum, GLuint) = nullptr;
void (*q_end)(GLenum) = nullptr;
void (*q_getu)(GLuint, GLenum, GLuint*) = nullptr;
void (*q_get64)(GLuint, GLenum, GLuint64*) = nullptr;
std::vector<GLuint> g_q_free;
std::deque<std::pair<GLuint, int>> g_q_wait;
GLuint g_q_now = 0;
int g_q_kind = -1;
std::atomic<uint64_t> g_st_gpu_ns[Q_KINDS], g_st_gpu_missed{0};
void q_mark(int kind) {
    if (!g_q_on || kind == g_q_kind) return;
    if (g_q_now) { q_end(GL_TIME_ELAPSED_EXT); g_q_wait.push_back({g_q_now, g_q_kind}); g_q_now = 0; }
    g_q_kind = kind;
    if (g_q_free.empty()) { g_st_gpu_missed++; return; }
    g_q_now = g_q_free.back();
    g_q_free.pop_back();
    q_begin(GL_TIME_ELAPSED_EXT, g_q_now);
}
void q_stop() {   // nothing of the GPU's is being timed until the next mark
    if (g_q_now) { q_end(GL_TIME_ELAPSED_EXT); g_q_wait.push_back({g_q_now, g_q_kind}); g_q_now = 0; }
    g_q_kind = -1;
}
void q_poll() {
    while (!g_q_wait.empty()) {
        GLuint ready = 0;
        q_getu(g_q_wait.front().first, GL_QUERY_RESULT_AVAILABLE_EXT, &ready);
        if (!ready) break;
        GLuint64 ns = 0;
        q_get64(g_q_wait.front().first, GL_QUERY_RESULT_EXT, &ns);
        g_st_gpu_ns[g_q_wait.front().second] += ns;
        g_q_free.push_back(g_q_wait.front().first);
        g_q_wait.pop_front();
    }
}
std::atomic<uint64_t> g_st_busy{0}, g_st_draws{0}, g_st_reads{0}, g_st_read_us{0}, g_st_tex{0}, g_st_tex_us{0}, g_st_wait{0}, g_st_same{0}, g_st_shows{0}, g_st_show_us{0};

void submit() {
    if (!g_ch || g_ch->cmds.empty()) return;
    std::unique_lock<std::mutex> lk(g_m);
    if (g_q.size() >= 12 || g_queued_shows > 2) {   // the GPU side is behind: wait for it
        uint64_t t = us();
        g_done_cv.wait(lk, [] { return g_q.size() < 12 && g_queued_shows <= 2; });
        g_st_wait += us() - t;
    }
    g_queued_shows += g_ch->shows;
    g_q.push_back(std::move(g_ch));
    if (!g_free.empty()) { g_ch = std::move(g_free.back()); g_free.pop_back(); }
    else g_ch = std::make_unique<Chunk>();
    lk.unlock();
    g_cv.notify_one();
}
Cmd& push(Op op) {
    if (!g_ch) g_ch = std::make_unique<Chunk>();
    if (g_ch->cmds.size() >= 400 || g_ch->verts.size() > 30000 || g_ch->data.size() > (2u << 20)) submit();
    g_ch->cmds.emplace_back();
    g_ch->cmds.back().op = op;
    return g_ch->cmds.back();
}

int clut_part(uint64_t tex0) {   // the entries a load fills / a texture uses: -1 all, or a sixteenth
    uint32_t psm = (uint32_t)(tex0 >> 20) & 63;
    return psm == T8 || psm == T8H ? -1 : (int)(tex0 >> 56) & 15;
}
void queue_cluts(int part = -1) {   // those that fill any of [part]
    std::vector<ClutLoad> later;
    for (const ClutLoad& l : g_cluts) {
        int k = clut_part(l.r[0]);
        if (part >= 0 && k >= 0 && k != part) later.push_back(l);
        else std::memcpy(push(CLUT).r, l.r, sizeof l.r);
    }
    g_cluts.swap(later);
}

// ---------------------------------------------------------------- pages
constexpr int PAGES = 512;
enum Fam { F32, F16, F16S, FZ32, FZ16, FZ16S };   // a target's memory layout
Fam fam_of(int psm) {
    switch (psm) {
    case CT16: return F16;
    case CT16S: return F16S;
    case Z32: case Z24: return FZ32;
    case Z16: return FZ16;
    case Z16S: return FZ16S;
    default: return F32;
    }
}
int fam_psm(Fam f) { static const int p[] = {CT32, CT16, CT16S, Z32, Z16, Z16S}; return p[f]; }
bool is_z(Fam f) { return f >= FZ32; }

struct Target {
    uint32_t bp, bw;
    Fam fam;
    int ph;            // a page's height (its width is 64)
    int w, h;
    GLuint tex = 0, fbo = 0;
    bool valid[PAGES] = {};   // by page of the memory: the texture has its current contents
    uint64_t draws = 0;       // counts the draws on it
    uint64_t copy_draws = ~0ull, copy_at = 0;   // when a copy of it was last asked for (depth_read_from_a_copy)
    int page(int px, int py) const { return (int)((bp / 32 + (uint32_t)py * bw + (uint32_t)px) & (PAGES - 1)); }
};
std::vector<std::unique_ptr<Target>> g_targets;
// owner: GS_VRAM is out of date, this target has it. The top byte of each 32-bit word is followed on its own: games keep
// 4 and 8-bit textures there, under a 24-bit depth buffer or frame, which leaves it alone.
// dx0..dy1: the part of the page (within it) the owner has drawn on since it took the page: GS_VRAM is still current
// for the rest
struct Page { Target* owner = nullptr; uint64_t ver = 1, ver_top = 1; bool top = false; uint8_t dx0 = 0, dy0 = 0, dx1 = 63, dy1 = 63; bool cut = false; };   // cut: a transfer replaced a part of what was drawn;   // top: the owner's top bytes are newer too
Page g_page[PAGES];
uint64_t g_clock = 1;
std::map<uint64_t, GLuint> g_fbos;

std::vector<uint32_t> g_buf;

bool late_holds_fwd(GLuint tex);
void flush_late_fwd();
bool late_clash(const std::vector<int>& pages, bool written);   // the late draws touch these pages (written: or read them)
void target_alloc(Target& t, int h) {
    if (t.tex && late_holds_fwd(t.tex)) flush_late_fwd();
    GLuint old = t.tex;
    int oldh = t.h;
    glGenTextures(1, &t.tex);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, t.tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, is_z(t.fam) ? GL_R32UI : GL_RGBA8, t.w, h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (old) {   // grown: what it had
        glBindFramebuffer(GL_READ_FRAMEBUFFER, t.fbo);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, t.w, oldh);
    }
    t.h = h;
    if (!t.fbo) glGenFramebuffers(1, &t.fbo);
    g_pass_fbo = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
    if (old) {
        for (auto it = g_fbos.begin(); it != g_fbos.end();) {
            if ((uint32_t)it->first == old || (uint32_t)(it->first >> 32) == old) { glDeleteFramebuffers(1, &it->second); it = g_fbos.erase(it); }
            else ++it;
        }
        glDeleteTextures(1, &old);
    }
}

Target& target(uint32_t bp, uint32_t bw, Fam fam, int need_h) {
    int ph = (fam == F32 || fam == FZ32) ? 32 : 64;
    need_h = std::min(2048, (need_h + ph - 1) / ph * ph);
    for (auto& t : g_targets)
        if (t->bp == bp && t->bw == bw && t->fam == fam) {
            if (t->h < need_h) target_alloc(*t, need_h);
            return *t;
        }
    auto t = std::make_unique<Target>();
    t->bp = bp; t->bw = bw; t->fam = fam; t->ph = ph;
    t->w = (int)bw * 64;
    target_alloc(*t, std::max(need_h, 256));
    g_targets.push_back(std::move(t));
    return *g_targets.back();
}

// a target's pixels to / from the memory (one page)
void page_out(const Target& t, int px, int py, const uint32_t* s, int stride) {
    int psm = fam_psm(t.fam);
    bool c16 = t.fam == F16 || t.fam == F16S;
    // (after a transfer replaced a part of what was drawn, only the rest of it is the target's)
    const Page& g = g_page[t.page(px, py)];
    int ax = 0, bx = 63, ay = 0, by = t.ph - 1;
    if (g.cut) { ax = g.dx0; bx = g.dx1; ay = g.dy0; by = std::min<int>(g.dy1, t.ph - 1); }
    for (int y = ay; y <= by; ++y)
        for (int x = ax; x <= bx; ++x) {
            uint32_t v = s[y * stride + x];
            write_px(psm, t.bp, t.bw, (uint32_t)(px * 64 + x), (uint32_t)(py * t.ph + y), c16 ? c32to16(v) : v);
        }
}
void page_in(const Target& t, int px, int py, uint32_t* d) {
    int psm = fam_psm(t.fam);
    bool c16 = t.fam == F16 || t.fam == F16S;
    for (int y = 0; y < t.ph; ++y)
        for (int x = 0; x < 64; ++x) {
            uint32_t v = read_px(psm, t.bp, t.bw, (uint32_t)(px * 64 + x), (uint32_t)(py * t.ph + y));
            d[y * 64 + x] = c16 ? c16to32(v, 0, 0x80, false) : v;
        }
}

// what the read-backs were for, in the speed line: the game's own reads, textures, transfers, a buffer's pages, other
enum Why { W_GAME, W_TEX, W_XFER, W_BUF, W_OTHER };
int g_why = W_OTHER;
std::atomic<uint64_t> g_st_why[5];
void give_copies();
// read back everything [owner] has that GS_VRAM lacks, among the pages asked for
void read_back(Target* t, const std::vector<int>& pages) {
    bool want[PAGES] = {};
    for (int p : pages) if (g_page[p].owner == t) want[p] = true;
    int x0 = 99, y0 = 9999, x1 = -1, y1 = -1;
    for (int py = 0; py * t->ph < t->h; ++py)
        for (int px = 0; px < (int)t->bw; ++px)
            if (want[t->page(px, py)]) { x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py); }
    if (x1 >= 0) {
        uint64_t t0 = us();
        q_mark(Q_OTHER);
        int w = (x1 - x0 + 1) * 64, h = (y1 - y0 + 1) * t->ph;
        g_pass_fbo = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        if (is_z(t->fam)) {
            std::vector<uint32_t> q((size_t)w * h * 4);
            glReadPixels(x0 * 64, y0 * t->ph, w, h, GL_RGBA_INTEGER, GL_UNSIGNED_INT, q.data());
            g_buf.resize((size_t)w * h);
            for (size_t i = 0; i < g_buf.size(); ++i) g_buf[i] = q[i * 4];
        } else {
            g_buf.resize((size_t)w * h);
            glReadPixels(x0 * 64, y0 * t->ph, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g_buf.data());
        }
        for (int py = y0; py <= y1; ++py)
            for (int px = x0; px <= x1; ++px)
                if (want[t->page(px, py)]) {
                    page_out(*t, px, py, g_buf.data() + (size_t)(py - y0) * t->ph * w + (px - x0) * 64, w);
                    want[t->page(px, py)] = false;
                }
        g_st_reads++;
        g_st_why[g_why]++;
        g_st_read_us += us() - t0;
    }
    for (int p : pages) if (g_page[p].owner == t) { g_page[p].owner = nullptr; g_page[p].cut = false; }
}
void need_memory(const std::vector<int>& pages) {
    for (int p : pages) while (g_page[p].owner) read_back(g_page[p].owner, pages);
}

// the pages a rectangle of a buffer lies in
void rect_pages(int psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, std::vector<int>& out) {
    out.clear();
    const Layout& l = layout(psm);
    uint32_t per_row = std::max<uint32_t>(1, (bw * 64) >> l.pws);
    bool seen[PAGES] = {};
    const uint32_t first = bp & 31;
    for (int py = y0 >> l.phs; py <= y1 >> l.phs; ++py)
        for (int px = x0 >> l.pws; px <= x1 >> l.pws; ++px) {
            // a buffer that starts inside a page: its pages lie over two each, and a small part of one maybe in only one
            // of them (a palette at the end of the memory doesn't reach the picture at its start)
            uint32_t lo = 0, hi = 31;
            if (first) {
                int bx0 = std::max(x0 - (px << l.pws), 0) >> l.bws, bx1 = std::min(x1 - (px << l.pws), (int)l.pw - 1) >> l.bws;
                int by0 = std::max(y0 - (py << l.phs), 0) >> l.bhs, by1 = std::min(y1 - (py << l.phs), (int)l.ph - 1) >> l.bhs;
                lo = 31; hi = 0;
                for (int by = by0; by <= by1; ++by)
                    for (int bx = bx0; bx <= bx1; ++bx) { uint32_t b = l.bt[by * (int)l.btw + bx]; lo = std::min(lo, b); hi = std::max(hi, b); }
            }
            for (uint32_t k = (first + lo) / 32; k <= (first + hi) / 32; ++k) {
                uint32_t p = (bp / 32 + (uint32_t)py * per_row + (uint32_t)px + k) & (PAGES - 1);
                if (!seen[p]) { seen[p] = true; out.push_back((int)p); }
            }
        }
}

// a target's texture brought up to date over a rectangle about to be drawn on or read
void refresh(Target& t, int x0, int y0, int x1, int y1) {
    static std::vector<int> pg;
    pg.clear();
    int px1 = std::min(x1 >> 6, (int)t.bw - 1), py1 = std::min(y1, t.h - 1) / t.ph;
    for (int py = y0 / t.ph; py <= py1; ++py)
        for (int px = x0 >> 6; px <= px1; ++px)
            if (int p = t.page(px, py); !t.valid[p]) pg.push_back(p);
    if (pg.empty()) return;
    if (late_holds_fwd(t.tex)) flush_late_fwd();   // late draws read this texture as it is
    g_why = W_BUF;
    need_memory(pg);
    uint32_t b[64 * 64];
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, t.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    for (int py = y0 / t.ph; py <= py1; ++py)
        for (int px = x0 >> 6; px <= px1; ++px) {
            int p = t.page(px, py);
            if (t.valid[p]) continue;
            page_in(t, px, py, b);
            g_st_pagein++;
            g_pass_fbo = 0;
            glTexSubImage2D(GL_TEXTURE_2D, 0, px * 64, py * t.ph, 64, t.ph, is_z(t.fam) ? GL_RED_INTEGER : GL_RGBA,
                            is_z(t.fam) ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE, b);
            t.valid[p] = true;
        }
}
void drawn(Target& t, int x0, int y0, int x1, int y1, bool top) {   // top: the words' top bytes too
    t.draws++;
    int px1 = std::min(x1 >> 6, (int)t.bw - 1), py1 = std::min(y1, t.h - 1) / t.ph;
    ++g_clock;
    for (int py = y0 / t.ph; py <= py1; ++py)
        for (int px = x0 >> 6; px <= px1; ++px) {
            int p = t.page(px, py);
            Page& g = g_page[p];
            uint8_t lx0 = (uint8_t)(std::max(x0, px * 64) - px * 64), lx1 = (uint8_t)(std::min(x1, px * 64 + 63) - px * 64);
            uint8_t ly0 = (uint8_t)(std::max(y0, py * t.ph) - py * t.ph), ly1 = (uint8_t)(std::min(y1, py * t.ph + t.ph - 1) - py * t.ph);
            if (g.owner != &t) {
                for (auto& o : g_targets) o->valid[p] = false;
                g.top = false;
                g.dx0 = lx0; g.dy0 = ly0; g.dx1 = lx1; g.dy1 = ly1;
                g.cut = false;
            } else if (!t.valid[p]) {
                // (not reached: a draw brings its pages up to date first, which hands such a page back to the memory)
                g.dx0 = 0; g.dy0 = 0; g.dx1 = 63; g.dy1 = (uint8_t)(t.ph - 1); g.cut = false;
            } else {
                g.dx0 = std::min(g.dx0, lx0); g.dy0 = std::min(g.dy0, ly0); g.dx1 = std::max(g.dx1, lx1); g.dy1 = std::max(g.dy1, ly1);
            }
            g.owner = &t;
            g.ver = g_clock;
            if (top) { g.top = true; g.ver_top = g_clock; }
            t.valid[p] = true;
        }
}
void written(const std::vector<int>& pages) {   // GS_VRAM was changed there (and is current)
    ++g_clock;
    for (int p : pages) {
        g_page[p].ver = g_page[p].ver_top = g_clock;
        for (auto& o : g_targets) o->valid[p] = false;
    }
}

// ---------------------------------------------------------------- shaders
const char* VS = R"(
precision highp float; precision highp int;
layout(location=0) in vec2 aPos; layout(location=1) in float aZ; layout(location=2) in uint aZi; layout(location=3) in vec4 aCol;
layout(location=4) in vec4 aTex;
uniform vec2 uSize;
out vec4 vCol; out vec3 vTex; out float vFog; out float vZ; flat out uint vZi;
void main() {
    gl_Position = vec4((aPos + 0.5) / uSize * 2.0 - 1.0, 0.0, 1.0);
    gl_PointSize = 1.0;
    vCol = aCol; vTex = aTex.xyz; vFog = aTex.w; vZ = aZ; vZi = aZi;
}
)";
// U: the state's numbers (see draw_now()); colours are whole numbers 0..255 throughout. What decides which work a
// draw needs (the capitals: texture function, tests, blending, formats) is fixed when the program is made, one program
// per combination met (program_for), so a pixel does only its draw's work, and reads what's under it only when the
// draw uses that (NEED_RAW). With everything in uniforms instead, every pixel of every draw went through all the
// choices and always read both buffers back: on a Snapdragon 8 Gen 2 the GPU then spent two thirds of each second of
// a SmackDown vs. Raw 2007 entrance drawing, at 16 pictures a second.
const char* FS = R"(
precision highp float; precision highp int; precision highp sampler2D; precision highp usampler2D;
uniform ivec4 U[12];
in vec4 vCol; in vec3 vTex; in float vFog; in float vZ; flat in uint vZi;
#ifdef NEED_RAW
layout(location=0) inout highp vec4 oC;
#else
layout(location=0) out highp vec4 oC;
#endif
#ifdef USE_Z
layout(location=1) inout highp uvec4 oZ;
#endif
#ifdef TME
uniform sampler2D uTex; uniform sampler2D uPal;
int wrap(int c, int size, int mode, int mn, int mx) {
    if (mode == 0) return c & (size - 1);
    if (mode == 1) return clamp(c, 0, size - 1);
    if (mode == 2) return clamp(c, mn, mx);
    return (c & mn) | mx;
}
// U[6]: w, h; U[7]: minu, maxu, minv, maxv; U[8]: from a target: x, y, -, csa; U[9]: ta0, ta1, aem
ivec4 texel(int u, int v) {
    u = wrap(u, U[6].x, WMS, U[7].x, U[7].y);
    v = wrap(v, U[6].y, WMT, U[7].z, U[7].w);
    ivec4 t = ivec4(texelFetch(uTex, ivec2(u, v) + U[8].xy, 0) * 255.0 + 0.5);
#if KIND == 0
    return t;
#elif KIND == 1
    t.a = (U[9].z != 0 && t.rgb == ivec3(0)) ? 0 : U[9].x; return t;                        // 24-bit
#elif KIND == 2
    t.a = t.a >= 128 ? U[9].y : (U[9].z != 0 && t.rgb == ivec3(0)) ? 0 : U[9].x; return t;  // 16-bit
#else
    int i = KIND == 3 ? t.a : U[8].w * 16 + (KIND == 4 ? (t.a & 15) : (t.a >> 4));          // T8H, T4HL, T4HH
    return ivec4(texelFetch(uPal, ivec2(i, 0), 0) * 255.0 + 0.5);
#endif
}
ivec4 tex(vec2 uv) {
#if BILIN == 0
    ivec2 i = ivec2(floor(uv + 0.002)); return texel(i.x, i.y);
#else
    uv -= 0.5;
    ivec2 i = ivec2(floor(uv));
    vec2 f = uv - vec2(i);
    vec4 a = mix(vec4(texel(i.x, i.y)), vec4(texel(i.x + 1, i.y)), f.x);
    vec4 b = mix(vec4(texel(i.x, i.y + 1)), vec4(texel(i.x + 1, i.y + 1)), f.x);
    return ivec4(mix(a, b, f.y) + 0.5);
#endif
}
#endif
uint pack16(ivec4 c) { return uint(c.r >> 3) | uint(c.g >> 3) << 5 | uint(c.b >> 3) << 10 | uint(c.a >> 7) << 15; }
void main() {
    ivec4 c = ivec4(vCol + 0.004);
    // U[1]: fog colour
#ifdef TME
#if FST != 0
    vec2 uv = vTex.xy;
#else
    vec2 uv = vTex.xy / vTex.z;
#endif
    ivec4 t = tex(uv);
#if TFX == 0
    c.rgb = min(c.rgb * t.rgb >> 7, 255);
#if TCC != 0
    c.a = min(c.a * t.a >> 7, 255);
#endif
#elif TFX == 1
    c.rgb = t.rgb;
#if TCC != 0
    c.a = t.a;
#endif
#else
    c.rgb = min((c.rgb * t.rgb >> 7) + c.a, 255);
#if TCC != 0
    c.a = TFX == 2 ? min(c.a + t.a, 255) : t.a;
#endif
#endif
#endif
#if FGE != 0
    { int f = int(vFog + 0.004); c.rgb = (c.rgb * f + U[1].rgb * (255 - f)) >> 8; }
#endif
    // the alpha test (U[2].z: aref) and what failing it leaves unwritten
    bool wrgb = true, wa = true, wz = ZWR != 0;
#if ATE != 0
    {
        int r = U[2].z;
        bool ok = ATST == 1 || (ATST == 2 && c.a < r) || (ATST == 3 && c.a <= r) || (ATST == 4 && c.a == r) || (ATST == 5 && c.a >= r) || (ATST == 6 && c.a > r) || (ATST == 7 && c.a != r);
        if (!ok) {
#if AFAIL == 0
            discard;
#elif AFAIL == 1
            wz = false;
#elif AFAIL == 2
            wrgb = false; wa = false;
#else
            wa = false; wz = false;
#endif
        }
    }
#endif
#ifdef NEED_RAW
    ivec4 raw = ivec4(oC * 255.0 + 0.5), dst = raw;
#if FK == 1
    dst.a = 128;
#endif
#else
    const ivec4 raw = ivec4(0), dst = ivec4(0);   // (not used: NEED_RAW is set for every draw that does)
#endif
#if DATE != 0
    if ((raw.a >> 7) != DATM) discard;
#endif
#ifdef USE_Z
#if ZFLAT != 0
    uint z = vZi;
#else
    uint z = uint(clamp(vZ, 0.0, 4294967040.0));
#endif
#if ZK == 0
    const uint zm = 0xFFFFFFFFu;
#elif ZK == 1
    const uint zm = 0xFFFFFFu;
#else
    const uint zm = 0xFFFFu;
#endif
    z = min(z, zm);
#if ZTST == 0
    discard;
#elif ZTST == 2
    if (z < (oZ.r & zm)) discard;
#elif ZTST == 3
    if (z <= (oZ.r & zm)) discard;
#endif
#if ZWR == 0
    // tested but not written. A program that never writes oZ at all loses the depth under its pixels on some drivers
    // (Mesa: wrestlers lost their second pass), so the write stays in the program, behind a uniform that is 0
    if (U[4].z != 0) oZ = uvec4((oZ.r & ~zm) | z, 0u, 0u, 1u);
#elif ZK == 0
    if (wz) oZ = uvec4(z, 0u, 0u, 1u);
#else
    if (wz) oZ = uvec4((oZ.r & ~zm) | z, 0u, 0u, 1u);
#endif
#endif
    // BA..BD: blend a, b, c, d (BA = -1: off); U[10]: fix, -, frame mask
#if BA >= 0
#if PABE != 0
    if (c.a >= 128)
#endif
    {
        ivec3 A = BA == 0 ? c.rgb : BA == 1 ? dst.rgb : ivec3(0);
        ivec3 B = BB == 0 ? c.rgb : BB == 1 ? dst.rgb : ivec3(0);
        int C = BC == 0 ? c.a : BC == 1 ? dst.a : U[10].x;
        ivec3 D = BD == 0 ? c.rgb : BD == 1 ? dst.rgb : ivec3(0);
        c.rgb = ((A - B) * C >> 7) + D;
    }
#endif
#if COLCLAMP != 0
    c.rgb = clamp(c.rgb, 0, 255);
#else
    c.rgb = c.rgb & 255;
#endif
#if FBA != 0
    c.a |= 128;
#endif
#if ATE != 0 && AFAIL >= 2
    if (!wa) c.a = dst.a;
#if AFAIL == 2
    if (!wrgb) c = raw;   // (neither)
#endif
#endif
#if FK == 2
    {
        uint n = pack16(c);
#if MASKED != 0
        ivec4 m = ivec4(U[10].z, U[10].z >> 8, U[10].z >> 16, U[10].z >> 24) & 255;
        uint o = pack16(raw), mm = pack16(m);
        n = (n & ~mm) | (o & mm);
#endif
        c = ivec4(int(n & 31u) << 3, int((n >> 5) & 31u) << 3, int((n >> 10) & 31u) << 3, (n >> 15) != 0u ? 128 : 0);
    }
#else
#if MASKED != 0
    {
        ivec4 m = ivec4(U[10].z, U[10].z >> 8, U[10].z >> 16, U[10].z >> 24) & 255;
        c = (c & ~m) | (raw & m);
    }
#endif
#if FK == 1 && defined(NEED_RAW)
    c.a = raw.a;
#endif
#endif
    oC = vec4(c) / 255.0;   // (a 24-bit frame's alpha is kept by the colour mask when it isn't read: draw_now)
}
)";
const char* SHOW_VS = R"(
uniform vec4 uSrc; out vec2 vUv;
void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1); vUv = uSrc.xy + p * uSrc.zw; gl_Position = vec4(p.x * 2.0 - 1.0, (p.y * 2.0 - 1.0) * FLIP, 0.0, 1.0); }
)";
const char* SHOW_FS = R"(
precision highp float; uniform highp sampler2D uTex; in vec2 vUv; out vec4 o;
void main() { o = vec4(texture(uTex, vUv).rgb, 1.0); }
)";

struct Prog { GLuint p = 0; GLint size = -1, u = -1; };
// One program per combination of what a draw needs (see FS), made when first met.
struct Kind {
    int tme, use_z, tfx, tcc, fst, fge, fk, ate, atst, afail, date, datm, pabe, fba, ztst, zk, zwr, zflat, ba, bb, bc, bd,
        wms, wmt, kind, bilin, colclamp, masked;
    bool need_raw() const {
        return date || masked || (ate && afail >= 2) || (ba >= 0 && (ba == 1 || bb == 1 || bc == 1 || bd == 1));
    }
    uint64_t key() const {
        uint64_t k = 0;
        auto put = [&k](int v, int bits) { k = k << bits | (uint64_t)(v & ((1 << bits) - 1)); };
        put(tme, 1); put(use_z, 1); put(tfx, 2); put(tcc, 1); put(fst, 1); put(fge, 1); put(fk, 2); put(ate, 1); put(atst, 3);
        put(afail, 2); put(date, 1); put(datm, 1); put(pabe, 1); put(fba, 1); put(ztst, 2); put(zk, 2); put(zwr, 1);
        put(zflat, 1); put(ba + 1, 2); put(bb, 2); put(bc, 2); put(bd, 2); put(wms, 2); put(wmt, 2); put(kind, 3);
        put(bilin, 1); put(colclamp, 1); put(masked, 1);
        return k;
    }
};
std::unordered_map<uint64_t, Prog> g_progs;
std::atomic<size_t> g_prog_count{0};
std::atomic<uint64_t> g_st_progs{0}, g_st_prog_us{0};   // programs made since the last speed line, and the time that took

GLuint compile(GLenum type, const std::string& src) {
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char b[1024];
        glGetShaderInfoLog(s, sizeof b, nullptr, b);
        log("GS: a shader didn't compile: %s", b);
        return 0;
    }
    return s;
}
GLuint link(const std::string& vs, const std::string& fs) {
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(v);
    glDeleteShader(f);
    if (!ok) {
        char b[1024];
        glGetProgramInfoLog(p, sizeof b, nullptr, b);
        log("GS: a shader didn't link: %s", b);
        return 0;
    }
    return p;
}

const Prog& program_for(const Kind& k) {
    auto [it, fresh] = g_progs.try_emplace(k.key());
    Prog& p = it->second;
    if (!fresh) return p;
    auto t0 = std::chrono::steady_clock::now();
    std::string def = "#version 300 es\n#extension GL_EXT_shader_framebuffer_fetch : require\n";
    auto num = [&def](const char* name, int v) { def += "#define " + std::string(name) + " " + (v < 0 ? "(" + std::to_string(v) + ")" : std::to_string(v)) + "\n"; };
    if (k.tme) def += "#define TME\n";
    if (k.use_z) def += "#define USE_Z\n";
    if (k.need_raw()) def += "#define NEED_RAW\n";
    num("TFX", k.tfx); num("TCC", k.tcc); num("FST", k.fst); num("FGE", k.fge); num("FK", k.fk); num("ATE", k.ate);
    num("ATST", k.atst); num("AFAIL", k.afail); num("DATE", k.date); num("DATM", k.datm); num("PABE", k.pabe);
    num("FBA", k.fba); num("ZTST", k.ztst); num("ZK", k.zk); num("ZWR", k.zwr); num("ZFLAT", k.zflat); num("BA", k.ba);
    num("BB", k.bb); num("BC", k.bc); num("BD", k.bd); num("WMS", k.wms); num("WMT", k.wmt); num("KIND", k.kind);
    num("BILIN", k.bilin); num("COLCLAMP", k.colclamp); num("MASKED", k.masked);
    p.p = link("#version 300 es\n" + std::string(VS), def + FS);
    if (!p.p) { log("GS: the program for a kind of draw (%llX) couldn't be made: those draws are left out", (unsigned long long)k.key()); return p; }
    p.size = glGetUniformLocation(p.p, "uSize");
    p.u = glGetUniformLocation(p.p, "U");
    glUseProgram(p.p);
    if (k.tme) {
        glUniform1i(glGetUniformLocation(p.p, "uTex"), 0);
        glUniform1i(glGetUniformLocation(p.p, "uPal"), 1);
    }
    g_st_progs++;
    g_prog_count = g_progs.size();
    g_st_prog_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    return p;
}
struct ShowProg { GLuint p = 0; GLint src = -1; } g_show[2];        // [1]: to the window (upside down for GL)
GLuint g_vao = 0, g_vbo = 0, g_vao0 = 0, g_pal = 0, g_tmp = 0, g_out = 0, g_out_fbo = 0, g_smooth = 0;
int g_tmp_w = 0, g_tmp_h = 0, g_out_w = 0, g_out_h = 0;
uint32_t g_clut[256];
uint64_t g_clut_hash = 0;
bool g_pal_dirty = true;

GLuint new_tex(GLenum filter) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (GLint)filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

// What each way of drawing costs on this GPU, measured once at the start (about half a second) and written to the log
// as one line: the same 46 megapixels (200 times a 512x448 buffer) drawn by the programs of four kinds of draw, by a
// plain program with a real depth buffer, and the cost of going from buffer to buffer. It says where the time of a
// heavy scene goes on a phone, which a desktop can't show.
const char* PLAIN_VS = R"(
layout(location=0) in vec2 aPos; layout(location=3) in vec4 aCol; layout(location=4) in vec4 aTex;
uniform vec2 uSize; out vec4 vCol; out vec2 vUv;
void main() { gl_Position = vec4((aPos + 0.5) / uSize * 2.0 - 1.0, 0.0, 1.0); vCol = aCol; vUv = aTex.xy / 256.0; }
)";
const char* PLAIN_FS = R"(
precision highp float; uniform sampler2D uTex; in vec4 vCol; in vec2 vUv; out vec4 o;
void main() { vec4 t = texture(uTex, vUv); if (t.a < 0.01) discard; o = t * vCol * 2.0; }
)";
void gpu_check() {
    if (!g_q_on) { log("GS: GPU check: this GPU has no timer, nothing measured"); return; }
    const int W = 512, H = 448;
    GLuint col[2], zed[2], fbo[3], rb, tex, vao, vbo, q;
    for (int i = 0; i < 2; ++i) {
        col[i] = new_tex(GL_NEAREST); glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
        zed[i] = new_tex(GL_NEAREST); glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32UI, W, H);
    }
    tex = new_tex(GL_NEAREST);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 256, 256);
    { std::vector<uint32_t> px(256 * 256); for (size_t i = 0; i < px.size(); ++i) px[i] = 0x80000000u | (uint32_t)(i * 2654435761u >> 8); glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, px.data()); }
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
    glGenFramebuffers(3, fbo);
    const GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    bool ok = true;
    for (int i = 0; i < 3; ++i) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, col[i == 2 ? 0 : i], 0);
        if (i < 2) { glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, zed[i], 0); glDrawBuffers(2, bufs); }
        else glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
        ok = ok && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    // the vertices: one quad over the whole buffer, then the same area as 64x56 quads of 8x8 pixels
    std::vector<GV> v;
    auto quad = [&v](float x0, float y0, float x1, float y1) {
        const float p[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y0}, {x1, y1}, {x0, y1}};
        for (auto& c : p) v.push_back(GV{c[0], c[1], 1000.0f, 1000u, {128, 128, 128, 100}, c[0] * 0.5f, c[1] * 0.5f, 1.0f, 255.0f});
    };
    quad(0, 0, W, H);
    for (int y = 0; y < H; y += 8) for (int x = 0; x < W; x += 8) quad((float)x, (float)y, (float)x + 8, (float)y + 8);
    quad(0, 0, 8, 8);
    const GLint small_at = 6, small_n = (W / 8) * (H / 8) * 6, tiny_at = small_at + small_n;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(v.size() * sizeof(GV)), v.data(), GL_STATIC_DRAW);
    for (GLuint i = 0; i < 5; ++i) glEnableVertexAttribArray(i);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, x));
    glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, z));
    glVertexAttribIPointer(2, 1, GL_UNSIGNED_INT, sizeof(GV), (void*)offsetof(GV, zi));
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(GV), (void*)offsetof(GV, c));
    glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, s));
    GLuint plain = link(std::string("#version 300 es\n") + PLAIN_VS, std::string("#version 300 es\n") + PLAIN_FS);
    if (!ok || !plain) log("GS: GPU check: its buffers or program couldn't be made");
    // four kinds of draw as SmackDown vs. Raw's 3D has them: smooth 32-bit texture, alpha test, 24-bit depth
    Kind all{}; all.tme = all.use_z = all.tcc = all.bilin = all.ate = all.zwr = 1; all.atst = 6; all.ztst = 2; all.zk = 1;
    all.ba = 0; all.bb = 1; all.bc = 0; all.bd = 1;              // blended: reads the colour and the depth under it
    Kind zonly = all; zonly.ba = -1;                             // not blended: reads the depth only
    Kind none = zonly; none.use_z = 0; none.ztst = 1; none.zwr = 0;   // no depth either: reads nothing
    q_gen(1, &q);
    glViewport(0, 0, W, H);
    glDisable(GL_SCISSOR_TEST);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g_pal);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, tex);
    auto use = [&](const Kind& k) {
        const Prog& p = program_for(k);
        glUseProgram(p.p);
        glUniform2f(p.size, (float)W, (float)H);
        const int u[12][4] = {{}, {}, {0, 0, 10, 0}, {}, {}, {}, {256, 256, 0, 0}, {}, {}, {128, 128, 0, 0}, {128, 0, 0, 0}, {}};
        glUniform4iv(p.u, 12, &u[0][0]);
    };
    auto timed = [&](auto&& draw) {
        glFinish();
        q_begin(GL_TIME_ELAPSED_EXT, q);
        draw();
        q_end(GL_TIME_ELAPSED_EXT);
        glFinish();
        GLuint64 ns = 0;
        q_get64(q, GL_QUERY_RESULT_EXT, &ns);
        return (double)ns / 1e6;
    };
    auto big = [&] { for (int i = 0; i < 200; ++i) glDrawArrays(GL_TRIANGLES, 0, 6); };
    auto small = [&] { for (int i = 0; i < 40; ++i) glDrawArrays(GL_TRIANGLES, small_at, small_n); };   // a fifth of it
    double t[9] = {};
    if (ok && plain) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
        use(none); big();   // (the first use of everything, not timed)
        use(all); t[0] = timed(big); t[1] = timed(small);
        use(zonly); t[2] = timed(big);
        use(none); t[3] = timed(big); t[4] = timed(small);
        // buffer to buffer: 200 times a draw of 8x8 pixels in one, then the other
        use(zonly);
        t[5] = timed([&] { for (int i = 0; i < 200; ++i) { glBindFramebuffer(GL_FRAMEBUFFER, fbo[i & 1]); glDrawArrays(GL_TRIANGLES, tiny_at, 6); } });
        // a plain program with the GPU's own depth test and blending
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[2]);
        glUseProgram(plain);
        glUniform2f(glGetUniformLocation(plain, "uSize"), (float)W, (float)H);
        glUniform1i(glGetUniformLocation(plain, "uTex"), 0);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_GEQUAL); glDepthMask(GL_TRUE);
        glClearDepthf(0.0f); glClear(GL_DEPTH_BUFFER_BIT);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        big();
        t[6] = timed(big); t[7] = timed(small);
        glDepthFunc(GL_GREATER);   // now every pixel fails the test
        t[8] = timed(big);
        glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glClearDepthf(1.0f);
    }
    log("GS: GPU check, ms for 46 megapixels: blended with depth (reads both under each pixel) %.1f, the same in 8x8 quads %.1f, "
        "depth only %.1f, reading nothing %.1f, the same in 8x8 quads %.1f; a plain program with a real depth buffer %.1f, in 8x8 quads %.1f, "
        "all rejected by it %.1f; 200 changes of buffer with a small draw each %.1f ms",
        t[0], t[1] * 5, t[2], t[3], t[4] * 5, t[6], t[7] * 5, t[8], t[5]);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    g_pass_fbo = 0;
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glUseProgram(0);
    if (plain) glDeleteProgram(plain);
    glDeleteFramebuffers(3, fbo); glDeleteRenderbuffers(1, &rb); glDeleteTextures(2, col); glDeleteTextures(2, zed); glDeleteTextures(1, &tex);
    glDeleteBuffers(1, &vbo); glDeleteVertexArrays(1, &vao);
    g_st_progs = 0; g_st_prog_us = 0;
}

bool gl_setup() {
    const char* ext = (const char*)glGetString(GL_EXTENSIONS);
    if (ext && std::strstr(ext, "GL_EXT_disjoint_timer_query")) {
        q_gen = (void (*)(GLsizei, GLuint*))eglGetProcAddress("glGenQueriesEXT");
        q_begin = (void (*)(GLenum, GLuint))eglGetProcAddress("glBeginQueryEXT");
        q_end = (void (*)(GLenum))eglGetProcAddress("glEndQueryEXT");
        q_getu = (void (*)(GLuint, GLenum, GLuint*))eglGetProcAddress("glGetQueryObjectuivEXT");
        q_get64 = (void (*)(GLuint, GLenum, GLuint64*))eglGetProcAddress("glGetQueryObjectui64vEXT");
        if (q_gen && q_begin && q_end && q_getu && q_get64) {
            g_q_on = true;
            g_q_free.resize(1024);
            q_gen(1024, g_q_free.data());
        }
    }
    if (!ext || !std::strstr(ext, "GL_EXT_shader_framebuffer_fetch")) {
        log("GS: this GPU has no framebuffer fetch: drawing in software");
        return false;
    }
    {   // the plainest and the fullest draw, to know now whether this GPU takes the programs at all
        Kind plain{}; plain.ba = -1; plain.ztst = 1;
        Kind full{}; full.tme = full.use_z = full.tcc = full.fge = full.ate = full.date = full.pabe = full.zwr = full.bilin = full.masked = 1;
        full.atst = 5; full.afail = 2; full.ztst = 2; full.zk = 1; full.ba = 0; full.bb = 1; full.bc = 0; full.bd = 1; full.kind = 3; full.fk = 2;
        if (!program_for(plain).p || !program_for(full).p) return false;
        g_st_progs = 0; g_st_prog_us = 0;
    }
    for (int i = 0; i < 2; ++i) {
        g_show[i].p = link(std::string("#version 300 es\n#define FLIP ") + (i ? "-1.0" : "1.0") + "\n" + SHOW_VS, std::string("#version 300 es\n") + SHOW_FS);
        if (!g_show[i].p) return false;
        g_show[i].src = glGetUniformLocation(g_show[i].p, "uSrc");
        glUseProgram(g_show[i].p);
        glUniform1i(glGetUniformLocation(g_show[i].p, "uTex"), 0);
    }
    glGenVertexArrays(1, &g_vao0);
    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    glGenBuffers(1, &g_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    for (GLuint i = 0; i < 5; ++i) glEnableVertexAttribArray(i);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, x));
    glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, z));
    glVertexAttribIPointer(2, 1, GL_UNSIGNED_INT, sizeof(GV), (void*)offsetof(GV, zi));
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(GV), (void*)offsetof(GV, c));
    glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, s));
    g_pal = new_tex(GL_NEAREST);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 256, 1);
    glGenSamplers(1, &g_smooth);   // for the picture on the window
    glSamplerParameteri(g_smooth, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(g_smooth, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(g_smooth, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(g_smooth, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glDisable(GL_DITHER);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    log("GS: drawing on the GPU (%s)", (const char*)glGetString(GL_RENDERER));
    vk_probe();
    gpu_check();
    return true;
}

// ---------------------------------------------------------------- textures
struct TexKey {
    uint32_t tbp, tbw, psm, w, h, csa, ta;
    uint64_t clut;
    bool operator<(const TexKey& o) const { return std::memcmp(this, &o, sizeof *this) < 0; }
};
struct TexEntry { GLuint tex = 0; uint64_t ver = 0, used = 0, hash = 0; size_t bytes = 0; std::vector<int> stale; };
std::map<TexKey, TexEntry> g_texs;
size_t g_tex_bytes = 0;

bool paletted(uint32_t psm) { return psm == T8 || psm == T4 || psm == T8H || psm == T4HL || psm == T4HH; }

void decode(const State& s, uint32_t w, uint32_t h, std::vector<uint32_t>& out) {
    out.resize((size_t)w * h);
    uint32_t bw = s.tbw ? s.tbw : 1;
    const Layout& l = layout((int)s.psm);
    uint32_t per_row = std::max<uint32_t>(1, (bw * 64) >> l.pws);
    // block by block: the block's place once, its pixels by the column tables
    for (uint32_t by = 0; by < h; by += (uint32_t)l.bh)
        for (uint32_t bx = 0; bx < w; bx += (uint32_t)l.bw) {
            uint32_t page = (by >> l.phs) * per_row + (bx >> l.pws);
            uint32_t blk = (s.tbp + page * 32 + l.bt[((by & (l.ph - 1)) >> l.bhs) * l.btw + ((bx & (l.pw - 1)) >> l.bws)]) & 0x3FFF;
            const uint8_t* m = GS_VRAM + blk * 256;
            uint32_t ye = std::min<uint32_t>((uint32_t)l.bh, h - by), xe = std::min<uint32_t>((uint32_t)l.bw, w - bx);
            for (uint32_t y = 0; y < ye; ++y) {
                uint32_t* o = &out[(size_t)(by + y) * w + bx];
                switch (s.psm) {
                case T8: for (uint32_t x = 0; x < xe; ++x) o[x] = g_clut[m[ct8[y][x]]]; break;
                case T4: for (uint32_t x = 0; x < xe; ++x) { uint32_t e = ct4[y][x]; o[x] = g_clut[(s.csa & 15) * 16 + ((m[e >> 1] >> ((e & 1) * 4)) & 15)]; } break;
                case T8H: for (uint32_t x = 0; x < xe; ++x) o[x] = g_clut[m[ct32[y][x] * 4 + 3]]; break;
                case T4HL: for (uint32_t x = 0; x < xe; ++x) o[x] = g_clut[(s.csa & 15) * 16 + (m[ct32[y][x] * 4 + 3] & 15)]; break;
                case T4HH: for (uint32_t x = 0; x < xe; ++x) o[x] = g_clut[(s.csa & 15) * 16 + (m[ct32[y][x] * 4 + 3] >> 4)]; break;
                case CT24: case Z24:
                    for (uint32_t x = 0; x < xe; ++x) { uint32_t v; std::memcpy(&v, m + ct32[y][x] * 4, 4); v &= 0xFFFFFF; o[x] = v | ((s.aem && !v) ? 0 : s.ta0 << 24); }
                    break;
                case CT16: case CT16S: case Z16: case Z16S:
                    for (uint32_t x = 0; x < xe; ++x) { uint16_t v; std::memcpy(&v, m + ct16[y][x] * 2, 2); o[x] = c16to32(v, s.ta0, s.ta1, s.aem); }
                    break;
                default: for (uint32_t x = 0; x < xe; ++x) std::memcpy(&o[x], m + ct32[y][x] * 4, 4); break;
                }
            }
        }
}

struct Bound { GLuint tex; int ox, oy, kind; };

// Where a draw's texture is. [pg]: the pages its texels are in; [owner]: a target that has some of them newer than
// the memory. Returns the target the draw can read straight from (with where in it, and how its pixels are read
// as this texture's), or null when the texture has to be decoded from the memory.
struct TexSrc { int u0, v0, u1, v1; Target* owner = nullptr; int kind = -1, ox = 0, oy = 0; bool tops = false; };
Target* tex_source(const Cmd& c, TexSrc& r, std::vector<int>& pg) {
    const State& s = c.st;
    // the texels it can use, after wrapping
    auto range = [](float a, float b, uint32_t size, uint32_t mode, uint32_t mn, uint32_t mx, int& lo, int& hi) {
        int max = (int)size - 1;
        int l = a > -1e6f ? (int)std::floor(a) - 1 : -1000000, h = b < 1e6f ? (int)std::floor(b) + 1 : 1000000;
        if (mode == 0) { if (l < 0 || h > max) { l = 0; h = max; } }
        else if (mode == 1) { l = std::clamp(l, 0, max); h = std::clamp(h, 0, max); }
        else if (mode == 2) { l = std::clamp(l, (int)mn, std::max((int)mn, (int)mx)); h = std::clamp(h, (int)mn, std::max((int)mn, (int)mx)); }
        else { l = (int)mx; h = (int)(mn | mx); }
        lo = l; hi = h;
    };
    range(c.u0, c.u1, s.tw, s.wms, s.minu, s.maxu, r.u0, r.u1);
    range(c.v0, c.v1, s.th, s.wmt, s.minv, s.maxv, r.v0, r.v1);
    uint32_t bw = s.tbw ? s.tbw : 1;
    rect_pages((int)s.psm, s.tbp, bw, r.u0, r.v0, r.u1, r.v1, pg);
    Target* o = nullptr;
    bool one = true;
    // a texture in the top bytes: only out of date if those were drawn over
    r.tops = s.psm == T8H || s.psm == T4HL || s.psm == T4HH;
    auto stale = [&](int p) { return g_page[p].owner && (!r.tops || g_page[p].top); };
    for (int p : pg) if (stale(p)) { if (!o) o = g_page[p].owner; else if (o != g_page[p].owner) one = false; }
    r.owner = o;
    if (o && one && (s.tbp & 31) == 0 && !is_z(o->fam) && (s.tbw == o->bw || (r.v1 < o->ph && r.u1 < (int)o->bw * 64))) {
        int kind = -1;
        if (o->fam == F32) kind = s.psm == CT32 ? 0 : s.psm == CT24 ? 1 : s.psm == T8H ? 3 : s.psm == T4HL ? 4 : s.psm == T4HH ? 5 : -1;
        else if ((o->fam == F16 && s.psm == CT16) || (o->fam == F16S && s.psm == CT16S)) kind = 2;
        uint32_t dp = (s.tbp / 32 - o->bp / 32) & (PAGES - 1);
        int ox = (int)(dp % o->bw) * 64, oy = (int)(dp / o->bw) * o->ph;
        if (kind >= 0 && ox + r.u1 < o->w && oy + r.v1 < 2048) { r.kind = kind; r.ox = ox; r.oy = oy; return o; }
    }
    return nullptr;
}

// the texture for a draw: from a target the game drew it in, or decoded from the memory
Bound texture_for(const Cmd& c, const Target* ct, const Target* zt) {
    const State& s = c.st;
    static std::vector<int> pg;
    TexSrc ts;
    Target* src = tex_source(c, ts, pg);
    Target* o = ts.owner;
    const int u0 = ts.u0, v0 = ts.v0, u1 = ts.u1, v1 = ts.v1;
    const bool tops = ts.tops;
    uint32_t bw = s.tbw ? s.tbw : 1;
    auto stale = [&](int p) { return g_page[p].owner && (!tops || g_page[p].top); };
    if (src) {
        o = src;
        const int kind = ts.kind, ox = ts.ox, oy = ts.oy;
        {
            if (oy + v1 >= o->h) target_alloc(*o, std::min(2048, (oy + v1 + o->ph) / o->ph * o->ph));
            refresh(*o, ox + u0, oy + v0, ox + u1, oy + v1);
            if (kind >= 3 && g_pal_dirty) {
                glActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, g_pal);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, g_clut);
                g_pal_dirty = false;
            }
            if (o != ct && o != zt) return {o->tex, ox, oy, kind};
            // it draws from the buffer it's drawing to: from a copy of that part, as it was
            glActiveTexture(GL_TEXTURE2);
            if (!g_tmp || g_tmp_w < o->w || g_tmp_h < o->h) {
                if (g_tmp) glDeleteTextures(1, &g_tmp);
                g_tmp_w = std::max(g_tmp_w, o->w); g_tmp_h = std::max(g_tmp_h, o->h);
                g_tmp = new_tex(GL_NEAREST);
                glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, g_tmp_w, g_tmp_h);
            }
            glBindTexture(GL_TEXTURE_2D, g_tmp);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, o->fbo);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, ox + u0, oy + v0, ox + u0, oy + v0, u1 - u0 + 1, v1 - v0 + 1);
            g_st_selfcopy++;
            g_pass_fbo = 0;
            return {g_tmp, ox, oy, kind};
        }
    }
    g_why = W_TEX;
    if (o) need_memory(pg);
    uint32_t w = s.tw, h = s.th;
    if (s.wms >= 2) w = std::min<uint32_t>(1024, s.wms == 2 ? s.maxu + 1 : (s.minu | s.maxu) + 1);
    if (s.wmt >= 2) h = std::min<uint32_t>(1024, s.wmt == 2 ? s.maxv + 1 : (s.minv | s.maxv) + 1);
    TexKey k;
    std::memset(&k, 0, sizeof k);
    k.tbp = s.tbp; k.tbw = bw; k.psm = s.psm; k.w = w; k.h = h;
    if (paletted(s.psm)) { k.csa = (s.psm == T8 || s.psm == T8H) ? 0 : s.csa & 15; k.clut = g_clut_hash; }
    else if (s.psm != CT32 && s.psm != Z32) k.ta = s.ta0 | s.ta1 << 8 | s.aem << 16;
    TexEntry& e = g_texs[k];
    uint64_t ver = 0;
    for (int p : pg) ver = std::max(ver, tops ? g_page[p].ver_top : g_page[p].ver);
    bool ok = e.tex && e.ver >= ver;
    if (ok && !e.stale.empty()) for (int p : pg) if (std::find(e.stale.begin(), e.stale.end(), p) != e.stale.end()) ok = false;
    e.used = g_clock;
    if (!ok) {
        uint64_t t0 = us();
        static std::vector<uint32_t> px;
        static std::vector<int> all;
        rect_pages((int)s.psm, s.tbp, bw, 0, 0, (int)w - 1, (int)h - 1, all);
        e.stale.clear();
        for (int p : all) if (stale(p)) e.stale.push_back(p);   // not used by this draw, so not read back
        decode(s, w, h, px);
        // games that keep textures in a small part of the memory send them again for each frame: the same pixels
        // needn't go to the GPU again
        uint64_t hash = 0x9E3779B97F4A7C15ull;
        for (uint32_t v : px) hash = (hash ^ v) * 0xFF51AFD7ED558CCDull, hash ^= hash >> 29;
        if (e.tex && e.hash == hash) {
            e.ver = ++g_clock;
            g_st_same++;
            return {e.tex, 0, 0, 0};
        }
        e.hash = hash;
        glActiveTexture(GL_TEXTURE0);
        if (!e.tex) {
            e.tex = new_tex(GL_NEAREST);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, (GLsizei)w, (GLsizei)h);
            e.bytes = (size_t)w * h * 4;
            g_tex_bytes += e.bytes;
        } else {
            glBindTexture(GL_TEXTURE_2D, e.tex);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        e.ver = ++g_clock;
        g_st_tex++;
        g_st_tex_us += us() - t0;
        GLuint made = e.tex;
        while (g_tex_bytes > (192u << 20)) {   // the longest unused goes
            auto old = g_texs.end();
            for (auto it = g_texs.begin(); it != g_texs.end(); ++it)
                if (it->second.tex != made && (old == g_texs.end() || it->second.used < old->second.used)) old = it;
            if (old == g_texs.end()) break;
            glDeleteTextures(1, &old->second.tex);
            g_tex_bytes -= old->second.bytes;
            g_texs.erase(old);
        }
        return {made, 0, 0, 0};
    }
    return {e.tex, 0, 0, 0};
}

// ---------------------------------------------------------------- the commands
// Drawing put off. A game that draws each figure of a crowd into a small buffer and then onto the frame (SmackDown
// vs. Raw's entrances: hundreds a frame) goes back and forth between the two buffers, and a phone's GPU stores and
// reloads the whole frame each time. So a draw onto the frame that takes its texture from another buffer waits
// (with that buffer's texture as it is: the buffer goes on in a copy), and the ones that have gathered are drawn
// together, in their order, before anything that touches what they read or write.
struct Late { Cmd c; Bound b; uint32_t at, n; };
std::vector<Late> g_late;
std::vector<GV> g_late_v;
Target* g_late_ct = nullptr;                   // the buffer they draw to
bool g_late_w[PAGES], g_late_r[PAGES];         // the pages they write / read (but for their textures)
struct Spare { GLuint tex, fbo; int w, h; };
std::vector<Spare> g_spare, g_late_held;       // textures free for a buffer to go on in / read by the late draws
GLuint g_vao_late = 0, g_vbo_late = 0;
std::atomic<uint64_t> g_st_late{0}, g_st_flush{0};
bool g_flushing = false;
void draw_now(const Cmd& c, const Bound* pre, GLuint vao, uint32_t at);
Chunk* g_ch_now = nullptr;   // the chunk being run

bool late_holds(GLuint tex) {
    for (const Spare& h : g_late_held) if (h.tex == tex) return true;
    return false;
}
void flush_late() {
    if (g_late.empty() || g_flushing) return;
    g_st_flush++;
    g_flushing = true;
    std::vector<Late> late;
    late.swap(g_late);
    std::memset(g_late_w, 0, sizeof g_late_w);
    std::memset(g_late_r, 0, sizeof g_late_r);
    g_late_ct = nullptr;
    if (!g_vao_late) {
        glGenVertexArrays(1, &g_vao_late);
        glBindVertexArray(g_vao_late);
        glGenBuffers(1, &g_vbo_late);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo_late);
        for (GLuint i = 0; i < 5; ++i) glEnableVertexAttribArray(i);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, x));
        glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, z));
        glVertexAttribIPointer(2, 1, GL_UNSIGNED_INT, sizeof(GV), (void*)offsetof(GV, zi));
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(GV), (void*)offsetof(GV, c));
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void*)offsetof(GV, s));
    }
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo_late);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(g_late_v.size() * sizeof(GV)), g_late_v.data(), GL_STREAM_DRAW);
    for (const Late& l : late) draw_now(l.c, &l.b, g_vao_late, l.at);
    g_late_v.clear();
    for (const Spare& h : g_late_held) {   // free again, unless its buffer never moved on from it
        bool live = false;
        for (auto& t : g_targets) if (t->tex == h.tex) live = true;
        if (!live) g_spare.push_back(h);
    }
    g_late_held.clear();
    g_flushing = false;
}
// [t]'s texture is read by late draws and [t] is about to be drawn on: it goes on in a copy
void carry_on_in_a_copy(Target& t) {
    Spare sp{0, 0, t.w, t.h};
    for (size_t k = 0; k < g_spare.size(); ++k)
        if (g_spare[k].w == t.w && g_spare[k].h == t.h) { sp = g_spare[k]; g_spare.erase(g_spare.begin() + (long)k); break; }
    glActiveTexture(GL_TEXTURE3);
    if (!sp.tex) {
        glGenTextures(1, &sp.tex);
        glBindTexture(GL_TEXTURE_2D, sp.tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, t.w, t.h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &sp.fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, sp.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sp.tex, 0);
    } else {
        glBindTexture(GL_TEXTURE_2D, sp.tex);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, t.fbo);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, t.w, t.h);
    g_pass_fbo = 0;
    // the texture the late draws read stays as it is (it is in g_late_held already), with its framebuffer
    for (Spare& h : g_late_held) if (h.tex == t.tex) h.fbo = t.fbo;
    t.tex = sp.tex;
    t.fbo = sp.fbo;
}

bool late_holds_fwd(GLuint tex) { return late_holds(tex); }
bool late_clash(const std::vector<int>& pages, bool written) {
    if (g_late.empty()) return false;
    for (int p : pages) if (g_late_w[p] || (written && g_late_r[p])) return true;
    return false;
}
void flush_late_fwd() { flush_late(); }

void draw(const Cmd& c) {
    const State& s = c.st;
    if (c.x0 > c.x1 || c.y0 > c.y1) return;
    bool use_z = s.ztst != 1 || s.zwrite;
    int x1 = std::min(c.x1, (int)s.fbw * 64 - 1);
    if (c.x0 > x1) return;
    // both first: a target that grows changes its texture
    target(s.fbp, s.fbw, fam_of((int)s.fpsm), c.y1 + 1);
    if (use_z) target(s.zbp, s.fbw, fam_of((int)s.zpsm), c.y1 + 1);
    Target& ct = target(s.fbp, s.fbw, fam_of((int)s.fpsm), c.y1 + 1);
    Target* zt = use_z ? &target(s.zbp, s.fbw, fam_of((int)s.zpsm), c.y1 + 1) : nullptr;
    if (g_flushing || !g_ch_now) { draw_now(c, nullptr, g_vao, c.at); return; }

    static std::vector<int> fp, zp, tp;
    TexSrc ts;
    Target* src = s.tme ? tex_source(c, ts, tp) : nullptr;
    if (!s.tme) tp.clear();
    // one that can wait: onto the buffer the late ones draw to (or any, when none are waiting), from another buffer,
    // a small one (it is copied when it's drawn on again) which isn't a palette's (the palette could change before it
    // is drawn)
    bool can_wait = src && src != &ct && src != zt && ts.kind < 3 && (g_late.empty() || g_late_ct == &ct) && g_late.size() < 256 &&
                    ts.oy + ts.v1 < src->h && src->w <= 128 && src->h <= 512 && ct.w > src->w;
    rect_pages((int)s.fpsm, s.fbp, s.fbw, c.x0, c.y0, x1, c.y1, fp);
    if (zt) rect_pages((int)s.zpsm, s.zbp, s.fbw, c.x0, c.y0, x1, c.y1, zp); else zp.clear();
    if (can_wait)
        for (int p : tp) if (g_late_w[p]) { can_wait = false; break; }   // (its texture's memory is what late ones draw on)
    static const bool no_late = getenv("KILN_PS2_NO_LATE") != nullptr;   // for comparing pictures with and without
    if (no_late) can_wait = false;
    if (can_wait) {
        Late l;
        l.c = c;
        l.b = texture_for(c, &ct, zt);   // its texture as it is now
        if (l.b.tex != src->tex) { flush_late(); draw_now(c, &l.b, g_vao, c.at); return; }   // (not expected)
        l.at = (uint32_t)g_late_v.size();
        l.n = c.n;
        g_late_v.insert(g_late_v.end(), g_ch_now->verts.begin() + c.at, g_ch_now->verts.begin() + c.at + c.n);
        if (!late_holds(src->tex)) g_late_held.push_back(Spare{src->tex, src->fbo, src->w, src->h});
        g_late_ct = &ct;
        for (int p : fp) { g_late_r[p] = true; if (s.fbmsk != 0xFFFFFFFFu) g_late_w[p] = true; }
        for (int p : zp) { g_late_r[p] = true; if (s.zwrite) g_late_w[p] = true; }
        g_late.push_back(std::move(l));
        g_st_late++;
        return;
    }
    if (!g_late.empty()) {
        // it is drawn now: the late ones first if it touches what they write, or writes what they read
        bool clash = &ct == g_late_ct;
        for (int p : fp) if (g_late_w[p] || g_late_r[p]) clash = true;
        for (int p : zp) if (g_late_w[p] || (s.zwrite && g_late_r[p])) clash = true;
        for (int p : tp) if (g_late_w[p]) clash = true;
        if (clash) flush_late();
        else if (late_holds(ct.tex)) carry_on_in_a_copy(ct);
    }
    draw_now(c, nullptr, g_vao, c.at);
}

void draw_now(const Cmd& c, const Bound* pre, GLuint vao, uint32_t at) {
    const State& s = c.st;
    bool use_z = s.ztst != 1 || s.zwrite;
    int x1 = std::min(c.x1, (int)s.fbw * 64 - 1);
    target(s.fbp, s.fbw, fam_of((int)s.fpsm), c.y1 + 1);
    if (use_z) target(s.zbp, s.fbw, fam_of((int)s.zpsm), c.y1 + 1);
    Target& ct = target(s.fbp, s.fbw, fam_of((int)s.fpsm), c.y1 + 1);
    Target* zt = use_z ? &target(s.zbp, s.fbw, fam_of((int)s.zpsm), c.y1 + 1) : nullptr;
    refresh(ct, c.x0, c.y0, x1, c.y1);
    if (zt) refresh(*zt, c.x0, c.y0, x1, c.y1);
    Bound b{0, 0, 0, 0};
    if (pre) b = *pre;
    else if (s.tme) b = texture_for(c, &ct, zt);
    GLuint fbo = ct.fbo;
    int H = ct.h;
    if (zt) {
        GLuint& f = g_fbos[(uint64_t)zt->tex << 32 | ct.tex];
        if (!f) {
            glGenFramebuffers(1, &f);
            g_pass_fbo = 0;
            glBindFramebuffer(GL_FRAMEBUFFER, f);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct.tex, 0);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, zt->tex, 0);
            const GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
            glDrawBuffers(2, bufs);
            if (GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER); st != GL_FRAMEBUFFER_COMPLETE) log("GS: a frame + depth buffer isn't complete (%X)", st);
        }
        fbo = f;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    if (fbo != g_pass_fbo) {
        g_pass_fbo = fbo; g_st_passes++;
        q_mark(ct.w >= 256 && H >= 224 ? Q_BIG : Q_SMALL);
        if (ct.w >= 256 && H >= 224) g_st_big++;
    }
    glViewport(0, 0, ct.w, H);
    glEnable(GL_SCISSOR_TEST);
    glScissor(c.x0, c.y0, x1 - c.x0 + 1, c.y1 - c.y0 + 1);
    int fk = s.fpsm == CT24 ? 1 : (s.fpsm == CT16 || s.fpsm == CT16S) ? 2 : 0;
    int zk = s.zpsm == Z32 ? 0 : s.zpsm == Z24 ? 1 : 2;
    // what the program depends on, with what a draw doesn't use set to nothing so it shares a program
    Kind k{};
    k.tme = s.tme != 0; k.use_z = use_z; k.fge = s.fge != 0; k.fk = fk; k.fba = s.fba != 0; k.colclamp = s.colclamp != 0; k.masked = s.fbmsk != 0;
    if (s.tme) { k.tfx = (int)s.tfx & 3; k.tcc = s.tcc != 0; k.fst = s.fst != 0; k.wms = (int)s.wms & 3; k.wmt = (int)s.wmt & 3; k.kind = b.kind; k.bilin = s.bilinear != 0; }
    if (s.ate && s.atst != 1) { k.ate = 1; k.atst = (int)s.atst & 7; k.afail = (int)s.afail & 3; }
    if (s.date) { k.date = 1; k.datm = s.datm != 0; }
    if (use_z) { k.ztst = (int)s.ztst & 3; k.zk = zk; k.zwr = s.zwrite != 0; k.zflat = s.zflat != 0; } else k.ztst = 1;
    if (s.abe) { k.ba = (int)s.a & 3; k.bb = (int)s.b & 3; k.bc = (int)s.c & 3; k.bd = (int)s.d & 3; k.pabe = s.pabe != 0; } else k.ba = -1;
    const Prog& p = program_for(k);
    if (!p.p) return;
    glUseProgram(p.p);
    glUniform2f(p.size, (float)ct.w, (float)H);
    // a 24-bit frame keeps its alpha: by the colour mask, unless the program reads the frame anyway and puts it back
    bool keep_alpha = fk == 1 && !k.need_raw();
    const int u[12][4] = {
        {(int)s.tfx, (int)s.tcc, (int)s.fst, (int)s.fge},
        {(int)(s.fogcol & 255), (int)((s.fogcol >> 8) & 255), (int)((s.fogcol >> 16) & 255), fk},
        {(int)s.ate, (int)s.atst, (int)s.aref, (int)s.afail},
        {(int)s.date, (int)s.datm, (int)s.pabe, (int)s.fba},
        {(int)s.ztst, zk, (int)s.zwrite, (int)s.zflat},
        {s.abe ? (int)s.a : -1, (int)s.b, (int)s.c, (int)s.d},
        {(int)s.tw, (int)s.th, (int)s.wms, (int)s.wmt},
        {(int)s.minu, (int)s.maxu, (int)s.minv, (int)s.maxv},
        {b.ox, b.oy, b.kind, (int)(s.csa & 15)},
        {(int)s.ta0, (int)s.ta1, (int)s.aem, (int)s.bilinear},
        {(int)s.fix, (int)s.colclamp, (int)s.fbmsk, 0},
        {0, 0, 0, 0}};
    glUniform4iv(p.u, 12, &u[0][0]);
    if (s.tme) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, g_pal);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, b.tex);
    }
    glBindVertexArray(vao);
    if (keep_alpha) glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    glDrawArrays(s.lines ? GL_LINES : GL_TRIANGLES, (GLint)at, (GLsizei)c.n);
    if (keep_alpha) glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    g_st_draws++;
    if (zt && s.zwrite) drawn(*zt, c.x0, c.y0, x1, c.y1, s.zpsm != Z24);
    if (s.fbmsk != 0xFFFFFFFFu) drawn(ct, c.x0, c.y0, x1, c.y1, s.fpsm != CT24 && s.fbmsk < 0xFF000000u);
}

Xfer g_x;
std::vector<int> g_x_pages, g_read_pages;

void xfer_begin(const Xfer& x) {
    g_x = x;
    g_x_pages.clear();
    if (!x.w || !x.h) { g_x.on = false; return; }
    rect_pages(x.psm, x.bp, x.bw, (int)x.x0, (int)x.y0, (int)(x.x0 + x.w) - 1, (int)(x.y0 + x.h) - 1, g_x_pages);
    if (late_clash(g_x_pages, true)) flush_late_fwd();
    // pages the transfer replaces entirely needn't be read back first
    const Layout& l = layout(x.psm);
    if ((x.bp & 31) == 0 && x.psm != CT24 && x.psm != Z24 && x.psm != T8H && x.psm != T4HL && x.psm != T4HH) {
        uint32_t per_row = std::max<uint32_t>(1, (x.bw * 64) >> l.pws);
        for (uint32_t py = (x.y0 + (uint32_t)l.ph - 1) >> l.phs; (py + 1) << l.phs <= x.y0 + x.h; ++py)
            for (uint32_t px = (x.x0 + (uint32_t)l.pw - 1) >> l.pws; (px + 1) << l.pws <= x.x0 + x.w; ++px)
                g_page[(x.bp / 32 + py * per_row + px) & (PAGES - 1)].owner = nullptr;
    }
    // Nor do pages it replaces the drawn-on part of: the memory is current for the rest already. (SmackDown vs. Raw
    // 2007 keeps a texture in the memory its crowd figures are drawn in, and sends again the strips they went over:
    // reading the page back first made the GPU finish everything it had been given, several times a frame.)
    static std::vector<int> rest;
    rest.clear();
    bool some = false;
    if (x.psm == CT32 && (x.bp & 31) == 0 && x.bw && x.x0 + x.w <= 2048 && x.y0 + x.h <= 2048) {
        static bool kept[PAGES];
        for (uint32_t py = x.y0 >> 5; py <= (x.y0 + x.h - 1) >> 5; ++py)
            for (uint32_t px = x.x0 >> 6; px <= (x.x0 + x.w - 1) >> 6; ++px) {
                int p = (int)((x.bp / 32 + py * x.bw + px) & (PAGES - 1));
                Page& g = g_page[p];
                if (!g.owner || g.owner->fam != F32 || (g.owner->bp & 31)) continue;
                int lx0 = (int)std::max(x.x0, px * 64) - (int)(px * 64), lx1 = (int)std::min(x.x0 + x.w - 1, px * 64 + 63) - (int)(px * 64);
                int ly0 = (int)std::max(x.y0, py * 32) - (int)(py * 32), ly1 = (int)std::min(x.y0 + x.h - 1, py * 32 + 31) - (int)(py * 32);
                bool tall = ly0 <= g.dy0 && ly1 >= g.dy1, wide = lx0 <= g.dx0 && lx1 >= g.dx1;
                if (tall && wide) { g.owner = nullptr; g.cut = false; g_st_spared++; continue; }
                // a strip off one side of it (textures are sent in strips): the rest is still the target's
                bool cut = true;
                if (tall && lx0 <= g.dx0 && lx1 >= g.dx0) g.dx0 = (uint8_t)(lx1 + 1);
                else if (tall && lx1 >= g.dx1 && lx0 <= g.dx1) g.dx1 = (uint8_t)(lx0 - 1);
                else if (wide && ly0 <= g.dy0 && ly1 >= g.dy0) g.dy0 = (uint8_t)(ly1 + 1);
                else if (wide && ly1 >= g.dy1 && ly0 <= g.dy1) g.dy1 = (uint8_t)(ly0 - 1);
                else cut = false;
                if (cut) { g.cut = true; kept[p] = true; some = true; g_st_spared++; }
            }
        if (some) {
            for (int p : g_x_pages) { if (!kept[p]) rest.push_back(p); kept[p] = false; }
        }
    }
    g_why = W_XFER;
    need_memory(some ? rest : g_x_pages);
    written(g_x_pages);
}

void copy(const Cmd& c) {
    std::vector<int> sp;
    const Xfer& x = c.x;
    if (!x.w || !x.h) return;
    rect_pages(c.spsm, c.sbp, c.sbw, (int)c.sx, (int)c.sy, (int)(c.sx + x.w) - 1, (int)(c.sy + x.h) - 1, sp);
    g_why = W_OTHER;
    need_memory(sp);
    xfer_begin(x);
    g_x.on = false;
    for (uint32_t yy = 0; yy < x.h; ++yy)
        for (uint32_t xx = 0; xx < x.w; ++xx)
            write_px(x.psm, x.bp, x.bw, (x.x0 + xx) & 2047, (x.y0 + yy) & 2047, read_px(c.spsm, c.sbp, c.sbw, (c.sx + xx) & 2047, (c.sy + yy) & 2047));
}

void clut(const Cmd& c) {
    uint32_t cbp = bits<uint32_t>(c.r[0], 37, 14), cpsm = bits<uint32_t>(c.r[0], 51, 4), csm = bits<uint32_t>(c.r[0], 55, 1);
    int psm = cpsm == 0 ? CT32 : cpsm == 2 ? CT16 : CT16S;
    std::vector<int> pg;
    if (csm == 0) rect_pages(psm, cbp, 1, 0, 0, 15, 15, pg);
    else rect_pages(psm, cbp, std::max<uint32_t>(1, bits<uint32_t>(c.r[2], 0, 6)), (int)bits<uint32_t>(c.r[2], 6, 6) * 16, (int)bits<uint32_t>(c.r[2], 12, 10),
                    (int)bits<uint32_t>(c.r[2], 6, 6) * 16 + 255, (int)bits<uint32_t>(c.r[2], 12, 10), pg);
    if (late_clash(pg, false)) flush_late_fwd();
    g_why = W_OTHER;
    need_memory(pg);
    clut_load(c.r[0], c.r[1], c.r[2], g_clut);
    uint64_t h = 1469598103934665603ull;
    for (uint32_t v : g_clut) h = (h ^ v) * 1099511628211ull;
    if (h != g_clut_hash) { g_clut_hash = h; g_pal_dirty = true; }
}

// a picture (part of a texture) to the window, or to the host's frame callback
void show(GLuint tex, float x, float y, float sw, float sh, int w, int h) {
    g_pass_fbo = 0;
    q_mark(Q_SHOW);
    int ww = 0, wh = 0;
    glDisable(GL_SCISSOR_TEST);
    glActiveTexture(GL_TEXTURE0);
    if (g_gs_host.gl && g_gs_host.gl->begin && !g_gs_host.frame) {
        uint64_t t0 = us();
        if (!g_gs_host.gl->begin(&ww, &wh)) return;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, ww, wh);
        glUseProgram(g_show[1].p);
        glUniform4f(g_show[1].src, x, y, sw, sh);
        glBindTexture(GL_TEXTURE_2D, tex);
        glBindSampler(0, g_smooth);
        glBindVertexArray(g_vao0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindSampler(0, 0);
        g_gs_host.gl->end();
        q_stop();
        g_st_shows++;
        g_st_show_us += us() - t0;
        return;
    }
    if (!g_gs_host.frame) return;
    if (g_out_w != w || g_out_h != h) {
        if (g_out) glDeleteTextures(1, &g_out);
        g_out = new_tex(GL_NEAREST);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        if (!g_out_fbo) glGenFramebuffers(1, &g_out_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, g_out_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_out, 0);
        g_out_w = w; g_out_h = h;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g_out_fbo);
    glViewport(0, 0, w, h);
    glUseProgram(g_show[0].p);
    glUniform4f(g_show[0].src, x, y, sw, sh);
    glBindTexture(GL_TEXTURE_2D, tex);
    glBindVertexArray(g_vao0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    std::vector<uint32_t> px((size_t)w * h);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    g_gs_host.frame(px.data(), w, h);
    q_stop();
}

void show_buffer(const Shown& s) {
    if (s.x + (uint32_t)s.w > s.fbw * 64 || s.y + (uint32_t)s.h > 2048) return;
    Target& t = target(s.fbp, s.fbw, fam_of(s.psm), (int)s.y + s.h);
    give_copies();
    // The same picture as the last one shown (a game that takes several screen refreshes for a frame) isn't sent to the
    // window again, but for one in ten (a window that came back from behind another needs its picture).
    static std::vector<int> pg;
    rect_pages(s.psm, s.fbp, s.fbw, (int)s.x, (int)s.y, (int)s.x + s.w - 1, (int)s.y + s.h - 1, pg);
    uint64_t ver = t.draws;
    for (int p : pg) ver = ver * 31 + g_page[p].ver;
    static Shown last_s;
    static uint64_t last_ver = 0;
    static int skipped = 0;
    if (ver == last_ver && std::memcmp(&s, &last_s, sizeof s) == 0 && skipped < 9) { ++skipped; g_st_same_show++; return; }
    last_ver = ver; last_s = s; skipped = 0;
    refresh(t, (int)s.x, (int)s.y, (int)s.x + s.w - 1, (int)s.y + s.h - 1);
    show(t.tex, (float)s.x / (float)t.w, (float)s.y / (float)t.h, (float)s.w / (float)t.w, (float)s.h / (float)t.h, s.w, s.h);
}
// Games upload a picture in strips. From cmds[i] on, transfers with nothing between them: what's in the pages they
// replace entirely together needn't be read back for the first of them. Returns where the transfers end.
size_t replaced(const Chunk& ch, size_t i) {
    static uint32_t blocks[PAGES];       // a bit for each 256-byte block that gets new contents
    std::vector<int> pages;
    size_t end = i;
    while (end < ch.cmds.size() && ch.cmds[end].op == XFER) {
        const Xfer& x = ch.cmds[end].x;
        size_t bytes = 0, k = end + 1;
        for (; k < ch.cmds.size() && ch.cmds[k].op == DATA; ++k) bytes += ch.cmds[k].n;
        const bool whole = bytes * 8 >= (size_t)x.w * x.h * (size_t)psm_bits(x.psm);
        if (whole && x.w && x.h && x.x0 + x.w <= 2048 && x.y0 + x.h <= 2048 && x.psm != CT24 && x.psm != Z24 && x.psm != T8H && x.psm != T4HL && x.psm != T4HH) {
            const Layout& l = layout(x.psm);
            uint32_t per_row = std::max<uint32_t>(1, (x.bw * 64) >> l.pws);
            for (uint32_t by = (x.y0 + (uint32_t)l.bh - 1) >> l.bhs; (by + 1) << l.bhs <= x.y0 + x.h; ++by)
                for (uint32_t bx = (x.x0 + (uint32_t)l.bw - 1) >> l.bws; (bx + 1) << l.bws <= x.x0 + x.w; ++bx) {
                    uint32_t px = bx << l.bws, py = by << l.bhs;
                    uint32_t page = (py >> l.phs) * per_row + (px >> l.pws);
                    uint32_t b = (x.bp + page * 32 + l.bt[((py & (uint32_t)(l.ph - 1)) >> l.bhs) * (uint32_t)l.btw + ((px & (uint32_t)(l.pw - 1)) >> l.bws)]) & 0x3FFF;
                    if (!blocks[b >> 5]) pages.push_back((int)(b >> 5));
                    blocks[b >> 5] |= 1u << (b & 31);
                }
        }
        end = k;
    }
    if (late_clash(pages, true)) flush_late_fwd();
    for (int p : pages) {
        if (blocks[p] == 0xFFFFFFFFu) g_page[p].owner = nullptr;
        blocks[p] = 0;
    }
    return end;
}

// A game reading a few pixels of the depth buffer (SmackDown vs. Raw 2007 looks whether each of its lights is hidden,
// 4x4 pixels at a time, several times a frame, most of them for lights off the screen: those read whatever lies past
// the depth buffer in the memory, which is the colour buffer's pages) made the GPU finish everything it had been
// given each time, which on a phone is most of a frame's time. Such a read is answered from copies of the buffers
// taken, without waiting, at the same read the frame before (a light shows or hides a frame late), and by the game's
// own thread: the copies that have arrived are handed over (the mirrors), with which buffer had each page.
struct ZSnap { GLuint pbo = 0; GLsync fence = nullptr; Target* t = nullptr; int w = 0, h = 0; uint64_t taken = 0, order = 0; bool given = false; };
ZSnap g_zs[6];
uint64_t g_zs_order = 0;
struct Mirror { Target* t = nullptr; uint32_t bp = 0, bw = 0; Fam fam = F32; int w = 0, h = 0; uint64_t taken = 0, order = 0; std::vector<uint32_t> px; };
Mirror g_mir[4];
uint8_t g_mir_owner[PAGES];   // by page: the mirror of the buffer that has it, 0xFF the memory itself, 0xFE another buffer
uint64_t g_mir_owner_at = 0;
std::mutex g_mir_m;
std::atomic<uint64_t> g_st_zdirect{0};
static bool arrived(ZSnap& z) {
    if (!z.fence) return false;
    GLenum r = glClientWaitSync(z.fence, 0, 0);
    return r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED;
}
void give_copies() {
    for (ZSnap& z : g_zs) {
        if (!z.fence || z.given || (z.t->fam != F32 && z.t->fam != FZ32) || !arrived(z)) continue;
        z.given = true;
        Mirror* m = nullptr;
        for (Mirror& k : g_mir) if (k.t == z.t) m = &k;
        if (!m) for (Mirror& k : g_mir) if (!m || k.taken < m->taken) m = &k;   // the oldest gives way
        if (m->t == z.t && m->order > z.order) continue;
        const bool zf = is_z(z.t->fam);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, z.pbo);
        const uint32_t* q = (const uint32_t*)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)z.w * z.h * (zf ? 16 : 4), GL_MAP_READ_BIT);
        if (q) {
            static std::vector<uint32_t> px;
            px.resize((size_t)z.w * z.h);
            if (zf) for (size_t i = 0; i < px.size(); ++i) px[i] = q[i * 4];
            else std::memcpy(px.data(), q, px.size() * 4);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            std::lock_guard<std::mutex> lk(g_mir_m);
            m->px.swap(px);
            m->t = z.t; m->bp = z.t->bp; m->bw = z.t->bw; m->fam = z.t->fam; m->w = z.w; m->h = z.h; m->taken = z.taken; m->order = z.order;
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    std::lock_guard<std::mutex> lk(g_mir_m);
    for (int p = 0; p < PAGES; ++p) {
        const Target* o = g_page[p].owner;
        uint8_t v = o ? 0xFE : 0xFF;
        if (o && !g_page[p].cut) for (int k = 0; k < 4; ++k) if (g_mir[k].t == o && !g_mir[k].px.empty()) v = (uint8_t)k;
        g_mir_owner[p] = v;
    }
    g_mir_owner_at = us();
}
// a copy of a buffer as it is now, for the next time (one for each buffer about every frame)
static void take_copy(Target* t, uint64_t now) {
    if (t->copy_draws == t->draws || now - t->copy_at < 25000) return;
    ZSnap* into = nullptr;
    for (ZSnap& z : g_zs) {
        // (not the newest that has arrived for a buffer: that one is what reads are answered from)
        bool newest = false;
        if (z.fence && arrived(z)) {
            newest = true;
            for (ZSnap& o : g_zs) if (&o != &z && o.t == z.t && o.fence && o.order > z.order && arrived(o)) newest = false;
        }
        bool free_ = !z.fence || (arrived(z) && !newest);
        if (free_ && (!into || z.order < into->order)) into = &z;
    }
    if (!into) return;
    if (into->fence) glDeleteSync(into->fence);
    if (!into->pbo) glGenBuffers(1, &into->pbo);
    q_mark(Q_OTHER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, into->pbo);
    if (into->w != t->w || into->h != t->h) glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)t->w * t->h * 16, nullptr, GL_STREAM_READ);   // (room for either kind)
    g_pass_fbo = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    if (is_z(t->fam)) glReadPixels(0, 0, t->w, t->h, GL_RGBA_INTEGER, GL_UNSIGNED_INT, nullptr);
    else glReadPixels(0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    into->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    into->t = t; into->w = t->w; into->h = t->h; into->taken = now; into->order = ++g_zs_order; into->given = false;
    t->copy_draws = t->draws; t->copy_at = now;
}
bool depth_read_from_a_copy(const Cmd& c, const std::vector<int>& pages, bool only_copy) {   // only_copy: the game's thread answered it
    if (c.x.psm != Z32 && c.x.psm != Z24 && c.x.psm != Z16 && c.x.psm != Z16S) return false;
    if (c.x.w * c.x.h > 64) return false;
    Target* owners[4];
    int n = 0;
    bool plain = true;   // one buffer has all of it, whole
    for (int p : pages)
        if (Target* o = g_page[p].owner) {
            if (g_page[p].cut) plain = false;
            bool seen = false;
            for (int k = 0; k < n; ++k) if (owners[k] == o) seen = true;
            if (!seen) { if (n < 4) owners[n++] = o; else plain = false; }
        }
    if (!n) return false;
    uint64_t now = us();
    Target* t = owners[0];
    // the newest copy that has arrived
    ZSnap* have = nullptr;
    if (n == 1 && plain)
        for (ZSnap& z : g_zs) {
            if (z.t != t || z.w != t->w || z.h != t->h || !arrived(z)) continue;
            if (!have || z.order > have->order) have = &z;
        }
    if (have && now - have->taken > 400000) have = nullptr;   // from another scene by now
    for (int k = 0; k < n; ++k) take_copy(owners[k], now);
    give_copies();
    if (only_copy) return true;
    if (!have) return false;
    const int bpp = is_z(t->fam) ? 16 : 4;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, have->pbo);
    const uint32_t* q = (const uint32_t*)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)t->w * t->h * bpp, GL_MAP_READ_BIT);
    if (!q) { glBindBuffer(GL_PIXEL_PACK_BUFFER, 0); return false; }
    static bool want[PAGES];
    for (int p : pages) if (g_page[p].owner == t) want[p] = true;
    uint32_t b[64 * 64];
    for (int py = 0; py * t->ph < t->h; ++py)
        for (int px = 0; px < (int)t->bw; ++px) {
            int p = t->page(px, py);
            if (!want[p]) continue;
            want[p] = false;
            for (int y = 0; y < t->ph; ++y)
                for (int x = 0; x < 64; ++x) b[y * 64 + x] = q[((size_t)(py * t->ph + y) * t->w + px * 64 + x) * (size_t)(bpp / 4)];
            page_out(*t, px, py, b, 64);   // (the page stays the target's: the memory only holds what the game asked for)
        }
    for (int p : pages) want[p] = false;
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    g_st_zlate++;
    return true;
}

void run(Chunk& ch) {
    uint64_t t0 = us();
    q_poll();
    if (!ch.verts.empty()) {
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(ch.verts.size() * sizeof(GV)), ch.verts.data(), GL_STREAM_DRAW);
    }
    g_ch_now = &ch;
    size_t looked = 0;
    for (size_t i = 0; i < ch.cmds.size(); ++i) {
        Cmd& c = ch.cmds[i];
        if (c.op == COPY || c.op == SHOW) flush_late();   // (transfers, palette loads and reads look at the pages they touch)
        if (c.op == XFER && i >= looked) looked = replaced(ch, i);
        switch (c.op) {
        case DRAW:
            if (!c.st.lines) {   // the pixels its triangles cover, for the speed line (what the GPU has to shade)
                const GV* v = ch.verts.data() + c.at;
                const double lim = (double)(c.x1 - c.x0 + 1) * (double)(c.y1 - c.y0 + 1);
                double px = 0;
                for (uint32_t k = 0; k + 2 < c.n; k += 3) {
                    double a = std::fabs((double)(v[k + 1].x - v[k].x) * (v[k + 2].y - v[k].y) - (double)(v[k + 2].x - v[k].x) * (v[k + 1].y - v[k].y)) * 0.5;
                    px += std::min(a, lim);
                }
                g_st_px += (uint64_t)px;
            }
            draw(c);
            break;
        case CLUT: clut(c); break;
        case XFER: xfer_begin(c.x); break;
        case DATA: if (g_x.on) { if (late_clash(g_x_pages, true)) flush_late(); xfer_put(g_x, ch.data.data() + c.at, c.n); written(g_x_pages); } break;
        case COPY: copy(c); break;
        case FETCH:
            rect_pages(c.x.psm, c.x.bp, c.x.bw, (int)c.x.x0, (int)c.x.y0, (int)(c.x.x0 + c.x.w) - 1, (int)(c.x.y0 + c.x.h) - 1, g_read_pages);
            if (late_clash(g_read_pages, false)) flush_late();
            g_why = W_GAME;
            if (!depth_read_from_a_copy(c, g_read_pages, false)) need_memory(g_read_pages);
            break;
        case ZHINT:
            rect_pages(c.x.psm, c.x.bp, c.x.bw, (int)c.x.x0, (int)c.x.y0, (int)(c.x.x0 + c.x.w) - 1, (int)(c.x.y0 + c.x.h) - 1, g_read_pages);
            if (late_clash(g_read_pages, false)) flush_late();
            depth_read_from_a_copy(c, g_read_pages, true);
            break;
        case SHOW: show_buffer(c.s); break;
        }
    }
    g_ch_now = nullptr;
    {   // nothing more queued: what waits is drawn (a read of the memory, or the end of what the game sent)
        std::unique_lock<std::mutex> lk(g_m);
        bool idle = g_q.empty();
        lk.unlock();
        if (idle) flush_late();
    }
    static int told = 0;
    if (GLenum e = glGetError(); e && told++ < 5) log("GS: OpenGL error %X", e);
    g_st_busy += us() - t0;
}

void gpu_thread() {
    bool ok = g_gs_host.gl->init() && gl_setup();
    {
        std::lock_guard<std::mutex> lk(g_m);
        g_state = ok ? 1 : -1;
    }
    g_done_cv.notify_all();
    if (!ok) return;
    for (;;) {
        std::unique_ptr<Chunk> c;
        {
            std::unique_lock<std::mutex> lk(g_m);
            g_busy = false;
            if (g_q.empty()) g_done_cv.notify_all();
            g_cv.wait(lk, [] { return !g_q.empty(); });
            c = std::move(g_q.front());
            g_q.pop_front();
            g_busy = true;
        }
        run(*c);
        int shows = c->shows;
        c->cmds.clear();
        c->verts.clear();
        c->data.clear();
        c->shows = 0;
        {
            std::lock_guard<std::mutex> lk(g_m);
            g_queued_shows -= shows;
            if (g_free.size() < 12) g_free.push_back(std::move(c));
        }
        g_done_cv.notify_all();
    }
}

void finish() {   // everything queued so far, done
    submit();
    std::unique_lock<std::mutex> lk(g_m);
    g_done_cv.wait(lk, [] { return g_q.empty() && !g_busy; });
}

} // namespace

// ---------------------------------------------------------------- the GIF side
bool gpu_on() {
    if (g_state == 1) return true;
    if (g_state < 0 || !g_gs_host.gl) return false;
    if (!GS_VRAM) GS_VRAM = (uint8_t*)calloc(1, 4 << 20);
    std::thread(gpu_thread).detach();
    std::unique_lock<std::mutex> lk(g_m);
    g_done_cv.wait(lk, [] { return g_state != 0; });
    return g_state == 1;
}

// the state for [d], but for what depends on the primitive itself (ztst, zflat)
static State state_of(int type, const Draw& d) {
    State s;
    std::memset(&s, 0, sizeof s);
    bool z_on = d.zte;
    s.fbp = d.fbp; s.fbw = d.fbw ? d.fbw : 1; s.fpsm = d.fpsm; s.fbmsk = d.fbmsk;
    s.ztst = z_on ? d.ztst : 1;
    s.zwrite = z_on && !d.zmsk;
    if (s.ztst != 1 || s.zwrite) { s.zbp = d.zbp; s.zpsm = d.zpsm; }
    s.tme = d.tme; s.fge = d.fge; s.abe = d.abe;
    if (d.ate && d.atst == 0 && d.afail != 0) {   // always "fails": colour only, depth only, or colour without alpha
        if (d.afail == 2) s.fbmsk = 0xFFFFFFFFu;
        else s.zwrite = 0;
        if (d.afail == 3) s.fbmsk |= 0xFF000000u;
        if (s.ztst == 1 && !s.zwrite) s.zbp = s.zpsm = 0;
    } else if (d.ate && d.atst != 1) { s.ate = 1; s.atst = d.atst; s.aref = d.aref; s.afail = d.afail; }
    if (d.date) { s.date = 1; s.datm = d.datm; }
    if (d.abe) { s.a = d.a; s.b = d.b; s.c = d.cc; s.d = d.d; s.fix = d.fix; s.pabe = d.pabe; }
    s.fba = d.fba; s.colclamp = d.colclamp;
    if (d.fge) s.fogcol = d.fogcol & 0xFFFFFF;
    if (d.tme) {
        const Tex& t = d.tex;
        s.fst = d.fst;
        s.tbp = t.tbp; s.tbw = t.tbw; s.psm = t.psm; s.tw = t.w; s.th = t.h; s.tcc = t.tcc; s.tfx = t.tfx;
        s.wms = t.wms; s.wmt = t.wmt;
        if (t.wms >= 2) { s.minu = t.minu; s.maxu = t.maxu; }
        if (t.wmt >= 2) { s.minv = t.minv; s.maxv = t.maxv; }
        if (paletted(t.psm)) s.csa = t.csa;
        else { s.ta0 = t.ta0; s.ta1 = t.ta1; s.aem = t.aem; }
        s.bilinear = t.bilinear;
    }
    s.sx0 = d.sx0; s.sy0 = d.sy0; s.sx1 = d.sx1; s.sy1 = d.sy1;
    s.lines = type == 1 || type == 2;
    return s;
}

void gpu_prim(int type, const Draw& d, const Pt* p, bool fresh) {
    if (d.zte && d.ztst == 0) return;   // never
    if (d.ate && d.atst == 0 && d.afail == 0) return;
    static State base;
    static uint32_t serial = 0;   // names a state (with the primitive's own part): a draw with the same one goes on
    static int base_type = -1, last_own = -1;
    if (fresh || type != base_type) { base = state_of(type, d); base_type = type; last_own = -1; }
    int ztst = (int)base.ztst;
    bool zflat = false;
    const bool lines = base.lines;
    if (ztst == 2) {   // "greater or equal" with the largest depth there is: always
        uint32_t zmax = d.zpsm == Z32 ? 0xFFFFFFFFu : d.zpsm == Z24 ? 0xFFFFFF : 0xFFFF;
        const Pt* z = type == 6 ? p + 1 : p;
        int k = (type == 6 || type == 0) ? 1 : (type == 1 || type == 2) ? 2 : 3;
        bool top = true;
        for (int i = 0; i < k; ++i) if ((double)z[i].z < (double)zmax) top = false;
        if (top) ztst = 1;
    }

    GV v[6];
    int n = 0;
    auto put = [&](const Pt& a, float x, float y, float u, float w, const Pt& col, const Pt& zf) {
        GV& g = v[n++];
        g.x = x; g.y = y; g.z = a.z; g.zi = (uint32_t)std::min((double)zf.z, 4294967295.0);
        g.c[0] = (uint8_t)col.r; g.c[1] = (uint8_t)col.g; g.c[2] = (uint8_t)col.b; g.c[3] = (uint8_t)col.a;
        g.s = u; g.t = w; g.q = a.q; g.f = zf.f;
    };
    float fx0, fy0, fx1, fy1;
    int x0, y0, x1, y1;
    if (type == 6) {   // a sprite: exactly the whole pixels it covers, its texture and depth from the second vertex
        Pt a = p[0], b = p[1];
        if (a.x > b.x) std::swap(a.x, b.x), std::swap(a.u, b.u);
        if (a.y > b.y) std::swap(a.y, b.y), std::swap(a.v, b.v);
        float du = (b.x - a.x) != 0 ? (b.u - a.u) / (b.x - a.x) : 0, dv = (b.y - a.y) != 0 ? (b.v - a.v) / (b.y - a.y) : 0;
        x0 = (int)std::ceil(a.x); x1 = (int)std::ceil(b.x) - 1; y0 = (int)std::ceil(a.y); y1 = (int)std::ceil(b.y) - 1;
        x0 = std::max(x0, d.sx0); x1 = std::min(x1, d.sx1); y0 = std::max(y0, d.sy0); y1 = std::min(y1, d.sy1);
        if (x0 > x1 || y0 > y1) return;
        // corners half a pixel out (the shader adds that half back): the values land on the pixels
        fx0 = (float)x0 - 0.5f; fx1 = (float)x1 + 0.5f; fy0 = (float)y0 - 0.5f; fy1 = (float)y1 + 0.5f;
        float u0 = a.u + du * (fx0 - a.x), u1 = a.u + du * (fx1 - a.x), v0 = a.v + dv * (fy0 - a.y), v1 = a.v + dv * (fy1 - a.y);
        zflat = true;
        a.q = b.q;
        put(b, fx0, fy0, u0, v0, b, b); put(b, fx1, fy0, u1, v0, b, b); put(b, fx0, fy1, u0, v1, b, b);
        put(b, fx1, fy0, u1, v0, b, b); put(b, fx1, fy1, u1, v1, b, b); put(b, fx0, fy1, u0, v1, b, b);
    } else if (type == 0) {
        x0 = x1 = (int)p[0].x; y0 = y1 = (int)p[0].y;
        fx0 = (float)x0 - 0.5f; fx1 = (float)x0 + 0.5f; fy0 = (float)y0 - 0.5f; fy1 = (float)y0 + 0.5f;
        zflat = true;
        put(p[0], fx0, fy0, p[0].u, p[0].v, p[0], p[0]); put(p[0], fx1, fy0, p[0].u, p[0].v, p[0], p[0]); put(p[0], fx0, fy1, p[0].u, p[0].v, p[0], p[0]);
        put(p[0], fx1, fy0, p[0].u, p[0].v, p[0], p[0]); put(p[0], fx1, fy1, p[0].u, p[0].v, p[0], p[0]); put(p[0], fx0, fy1, p[0].u, p[0].v, p[0], p[0]);
    } else {
        int k = lines ? 2 : 3;
        const Pt& last = p[k - 1];
        bool same = true;
        for (int i = 0; i < k; ++i) if (p[i].z != last.z) same = false;
        zflat = same;
        fx0 = fy0 = 1e9f; fx1 = fy1 = -1e9f;
        for (int i = 0; i < k; ++i) {
            put(p[i], p[i].x, p[i].y, p[i].u, p[i].v, d.iip ? p[i] : last, p[i]);
            fx0 = std::min(fx0, p[i].x); fx1 = std::max(fx1, p[i].x); fy0 = std::min(fy0, p[i].y); fy1 = std::max(fy1, p[i].y);
        }
        x0 = (int)std::floor(fx0); x1 = (int)std::ceil(fx1); y0 = (int)std::floor(fy0); y1 = (int)std::ceil(fy1);
    }
    x0 = std::max(x0, d.sx0); x1 = std::min(x1, d.sx1); y0 = std::max(y0, d.sy0); y1 = std::min(y1, d.sy1);
    if (x0 > x1 || y0 > y1) return;
    float u0 = 0, u1 = 0, v0 = 0, v1 = 0;
    if (d.tme) {
        u0 = v0 = 1e30f; u1 = v1 = -1e30f;
        for (int i = 0; i < n; ++i) {
            float q = d.fst ? 1.0f : v[i].q, u = v[i].s / q, w = v[i].t / q;
            if (!(q > 0) || !(std::fabs(u) < 1e7f) || !(std::fabs(w) < 1e7f)) { u0 = v0 = -1e30f; u1 = v1 = 1e30f; break; }
            u0 = std::min(u0, u); u1 = std::max(u1, u); v0 = std::min(v0, w); v1 = std::max(v1, w);
        }
    }
    if (d.tme && !g_cluts.empty() && paletted(base.psm)) queue_cluts(base.psm == T8 || base.psm == T8H ? -1 : (int)(base.csa & 15));
    int own = ztst << 1 | (zflat ? 1 : 0);
    if (own != last_own) { last_own = own; ++serial; }
    Cmd* c = (g_ch && !g_ch->cmds.empty()) ? &g_ch->cmds.back() : nullptr;
    bool same = c && c->op == DRAW && g_ch->verts.size() <= 60000;
    if (same && c->serial != serial) {   // perhaps the registers only changed and changed back
        State s = base;
        s.ztst = (uint32_t)ztst;
        s.zflat = zflat;
        if (ztst == 1 && !s.zwrite) s.zbp = s.zpsm = 0;
        same = std::memcmp(&c->st, &s, sizeof s) == 0;
        if (same) c->serial = serial;
    }
    if (!same) {
        c = &push(DRAW);
        State& s = c->st;
        s = base;
        s.ztst = (uint32_t)ztst;
        s.zflat = zflat;
        if (ztst == 1 && !s.zwrite) s.zbp = s.zpsm = 0;
        c->serial = serial;
        c->at = (uint32_t)g_ch->verts.size();
        c->x0 = x0; c->y0 = y0; c->x1 = x1; c->y1 = y1;
        c->u0 = u0; c->u1 = u1; c->v0 = v0; c->v1 = v1;
        // drawing over the colours the CLUT was loaded from: load it again next time
        uint32_t cp = (uint32_t)(g_clut_key[0] >> 37) & 0x3FFF, fp = s.fbp / 32, n_p = s.fbw * ((uint32_t)s.sy1 / 32 + 1);
        if (((cp / 32 - fp) & (PAGES - 1)) < n_p) g_clut_key[0] = ~0ull;
    } else {
        c->x0 = std::min(c->x0, x0); c->y0 = std::min(c->y0, y0); c->x1 = std::max(c->x1, x1); c->y1 = std::max(c->y1, y1);
        c->u0 = std::min(c->u0, u0); c->u1 = std::max(c->u1, u1); c->v0 = std::min(c->v0, v0); c->v1 = std::max(c->v1, v1);
    }
    g_ch->verts.insert(g_ch->verts.end(), v, v + n);
    c->n += (uint32_t)n;
}

void gpu_clut(uint64_t tex0, uint64_t texa, uint64_t texclut) {
    uint64_t k[3] = {tex0 & ((0x3Full << 20) | (0xFFFFFFull << 37)), texa, texclut};   // the format, and the CLUT's fields
    if (std::memcmp(k, g_clut_key, sizeof k) == 0) return;
    std::memcpy(g_clut_key, k, sizeof k);
    // a load over the same entries takes the place of one nobody used
    int me = clut_part(tex0);
    g_cluts.erase(std::remove_if(g_cluts.begin(), g_cluts.end(), [&](const ClutLoad& l) { return me < 0 || clut_part(l.r[0]) == me; }), g_cluts.end());
    g_cluts.push_back({{tex0, texa, texclut}});
}
// the memory at [bp] is about to change: palettes waiting to be loaded from there are loaded first
static void before_change(int psm, uint32_t bp, uint32_t bw, uint32_t y1) {
    g_clut_key[0] = ~0ull;
    const Layout& l = layout(psm);
    uint32_t first = bp / 32, n = std::max<uint32_t>(1, (bw * 64) >> l.pws) * ((y1 >> l.phs) + 1) + 1;
    for (const ClutLoad& c : g_cluts)
        if ((((uint32_t)(c.r[0] >> 37) & 0x3FFF) / 32 + 1 - first) % PAGES <= n) { queue_cluts(); return; }
}
void gpu_xfer_begin(const Xfer& x) {
    before_change(x.psm, x.bp, x.bw, x.y0 + x.h);
    push(XFER).x = x;
}
void gpu_xfer_data(const uint8_t* p, size_t n) {
    Cmd* c = (g_ch && !g_ch->cmds.empty()) ? &g_ch->cmds.back() : nullptr;
    if (!c || c->op != DATA || g_ch->data.size() > (4u << 20)) {
        c = &push(DATA);
        c->at = (uint32_t)g_ch->data.size();
    }
    g_ch->data.insert(g_ch->data.end(), p, p + n);
    c->n += (uint32_t)n;
}
void gpu_copy(int spsm, uint32_t sbp, uint32_t sbw, uint32_t sx, uint32_t sy, int dpsm, uint32_t dbp, uint32_t dbw,
              uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
    before_change(dpsm, dbp, dbw, dy + h);
    Cmd& c = push(COPY);
    c.spsm = spsm; c.sbp = sbp; c.sbw = sbw; c.sx = sx; c.sy = sy;
    c.x = Xfer{true, dpsm, dbp, dbw, dx, dy, w, h, dx, dy, 0, 0};
}
void gpu_read(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!w || !h) return;
    Cmd& c = push(FETCH);
    c.x = Xfer{true, psm, bp, bw, x, y, w, h, x, y, 0, 0};
    finish();
}
// A read of a few pixels in a depth format, answered here on the game's thread from the copies the drawing thread has
// handed over (see depth_read_from_a_copy): false if a pixel lies in a buffer there is no fresh copy of. Each pixel is
// looked up where it is in the memory: in the page of a buffer with a copy (the depth buffer itself, or a colour
// buffer the coordinates run on into, whose blocks lie in another order), or in the memory when no buffer has the
// page. The drawing thread is told, so that it takes the next copies at this point of the frame.
bool gpu_read_small(int psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t* out) {
    if (!w || !h || w * h > 64 || (psm != Z32 && psm != Z24) || (bp & 31) || !bw) return false;
    static uint8_t inv32[32][2];   // a colour page's block number -> where the block is in it (row, column)
    static bool inv_made = false;
    if (!inv_made) { for (int r = 0; r < 4; ++r) for (int c = 0; c < 8; ++c) { inv32[bt32[r][c]][0] = (uint8_t)r; inv32[bt32[r][c]][1] = (uint8_t)c; } inv_made = true; }
    {
        std::lock_guard<std::mutex> lk(g_mir_m);
        const uint64_t now = us();
        if (now - g_mir_owner_at > 400000) return false;
        for (uint32_t j = 0; j < h; ++j)
            for (uint32_t i = 0; i < w; ++i) {
                uint32_t px = (x + i) & 2047, py = (y + j) & 2047;
                uint32_t page = (bp / 32 + (py >> 5) * bw + (px >> 6)) & (PAGES - 1);
                uint32_t lx = px & 63, ly = py & 31, v;
                uint8_t o = g_mir_owner[page];
                if (o == 0xFF) v = read_px(Z32, bp, bw, px, py);
                else if (o < 4) {
                    const Mirror& m = g_mir[o];
                    if (now - m.taken > 400000 || (m.bp & 31)) return false;
                    uint32_t dp = (page - m.bp / 32) & (PAGES - 1), tx = dp % m.bw, ty = dp / m.bw;
                    if (m.fam == F32) {   // the same words, as the colour format numbers its blocks
                        const uint8_t* rc = inv32[btz32[ly >> 3][lx >> 3]];
                        lx = (uint32_t)rc[1] * 8 + (lx & 7); ly = (uint32_t)rc[0] * 8 + (ly & 7);
                    } else if (m.fam != FZ32) return false;
                    if ((int)(ty * 32 + ly) >= m.h || (int)(tx * 64 + lx) >= m.w) return false;
                    v = m.px[(size_t)(ty * 32 + ly) * m.w + tx * 64 + lx];
                } else return false;
                out[j * w + i] = psm == Z24 ? v & 0xFFFFFFu : v;
            }
    }
    Cmd& c = push(ZHINT);
    c.x = Xfer{true, psm, bp, bw, x, y, w, h, x, y, 0, 0};
    g_st_zdirect++;
    return true;
}
void gpu_state(uint32_t* clut) {
    queue_cluts();
    gpu_read(CT32, 0, 16, 0, 0, 1024, 1024);   // all 4 MB
    std::memcpy(clut, g_clut, sizeof g_clut);
}
bool gs_use_gpu() { return gpu_on(); }
void gs_finish() { if (g_state == 1) finish(); }
void gpu_show(const Shown& s) {
    push(SHOW).s = s;
    g_ch->shows++;
    submit();
}
void gpu_stats(char* out, size_t n) {
    std::snprintf(out, n, "GPU side busy %llu ms (%llu draws covering %llu megapixels; %llu textures made, %llu ms, %llu sent again unchanged; %llu read back (%llu for the game, %llu for textures, %llu for transfers, %llu for buffers, %llu other), %llu ms, %llu more answered from a copy made the frame before (%llu of them by the game's thread) and %llu spared by a transfer; "
                  "%llu pictures to the window, %llu ms, %llu more unchanged and not sent; %llu batches (%llu on a screen-sized buffer), %llu draws kept for later and drawn in %llu goes, %llu drawn from a copy of their own buffer, %llu pages loaded); the GPU's own time: %llu ms on screen-sized buffers, %llu ms on small ones, %llu ms showing, %llu ms copying (%llu stretches not timed); %llu programs made for new kinds of draw in these 5 seconds, %llu ms, %zu so far; game waited %llu ms",
                  (unsigned long long)g_st_busy.exchange(0) / 5000, (unsigned long long)g_st_draws.exchange(0) / 5, (unsigned long long)g_st_px.exchange(0) / 5000000, (unsigned long long)g_st_tex.exchange(0) / 5,
                  (unsigned long long)g_st_tex_us.exchange(0) / 5000, (unsigned long long)g_st_same.exchange(0) / 5, (unsigned long long)g_st_reads.exchange(0) / 5,
                  (unsigned long long)g_st_why[0].exchange(0) / 5, (unsigned long long)g_st_why[1].exchange(0) / 5, (unsigned long long)g_st_why[2].exchange(0) / 5, (unsigned long long)g_st_why[3].exchange(0) / 5, (unsigned long long)g_st_why[4].exchange(0) / 5,
                  (unsigned long long)g_st_read_us.exchange(0) / 5000, (unsigned long long)(g_st_zlate.exchange(0) + g_st_zdirect.load()) / 5, (unsigned long long)g_st_zdirect.exchange(0) / 5, (unsigned long long)g_st_spared.exchange(0) / 5, (unsigned long long)g_st_shows.exchange(0) / 5,
                  (unsigned long long)g_st_show_us.exchange(0) / 5000, (unsigned long long)g_st_same_show.exchange(0) / 5, (unsigned long long)g_st_passes.exchange(0) / 5, (unsigned long long)g_st_big.exchange(0) / 5, (unsigned long long)g_st_late.exchange(0) / 5, (unsigned long long)g_st_flush.exchange(0) / 5,
                  (unsigned long long)g_st_selfcopy.exchange(0) / 5, (unsigned long long)g_st_pagein.exchange(0) / 5,
                  (unsigned long long)g_st_gpu_ns[0].exchange(0) / 5000000, (unsigned long long)g_st_gpu_ns[1].exchange(0) / 5000000, (unsigned long long)g_st_gpu_ns[2].exchange(0) / 5000000,
                  (unsigned long long)g_st_gpu_ns[3].exchange(0) / 5000000, (unsigned long long)g_st_gpu_missed.exchange(0) / 5,
                  (unsigned long long)g_st_progs.exchange(0), (unsigned long long)g_st_prog_us.exchange(0) / 1000, (size_t)g_prog_count.load(),
                  (unsigned long long)g_st_wait.exchange(0) / 5000);
}

} // namespace ps2
