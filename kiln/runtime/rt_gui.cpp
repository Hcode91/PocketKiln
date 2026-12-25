// PocketKiln runtime - classic Windows programs that draw with GDI in ordinary windows and dialog boxes (no
// Direct3D): Avernum 3 and games like it. Turned on by a game's config ("gui"), this takes over user32's windows,
// messages, dialog boxes and controls, and gdi32's drawing:
//  - windows: top-level windows (the game's, its dialog boxes) each have a picture of their own; child windows
//    draw into their top-level window's. Windows have no frames, captions or menu bars (client area only), on a
//    "screen" of the config's size, which is what's shown, fitted to the phone's screen.
//  - dialog boxes from the game's templates, modal (DialogBoxParam) or not (CreateDialogParam), with the standard
//    push buttons, static text and scroll bars drawn and working
//  - GDI: device contexts, bitmaps (DIB sections, device-dependent and monochrome ones), pens, brushes (solid and
//    pattern), regions (rectangles), BitBlt / StretchBlt / PatBlt with any ternary raster operation, lines,
//    rectangles, pixels, and text (Arimo, metrically compatible with Arial, from third_party/fonts)
//  - the window menu (from the class's menu resource): shown as a list over the screen with Alt or F10
//  - PlaySound (WAV)
// SPDX-License-Identifier: MIT

#include "rt_host.h"

#include <cstdio>
extern "C" {
#include "../../third_party/pl_mpeg/pl_mpeg.h"
}
#include "platform.h"

#include <GLES3/gl3.h>
#include <dirent.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../../third_party/stb/stb_truetype.h"

#ifndef KILN_FONT_DIR
#define KILN_FONT_DIR "../third_party/fonts"
#endif
__asm__(".section .rodata\n.balign 4\n"
        ".global kiln_font_regular\nkiln_font_regular:\n.incbin \"" KILN_FONT_DIR "/Arimo-Regular.ttf\"\n"
        ".balign 4\n.global kiln_font_bold\nkiln_font_bold:\n.incbin \"" KILN_FONT_DIR "/Arimo-Bold.ttf\"\n"
        ".previous\n");
extern "C" const unsigned char kiln_font_regular[], kiln_font_bold[];

namespace krt {

void set_last_error(uint32_t e);
uint32_t resource_find(uint32_t module, uint32_t name, uint32_t type);   // rt_kernel32.cpp: HRSRC (0 if missing)
uint32_t resource_data(uint32_t module, uint32_t hrsrc, uint32_t* size);
void user32_screen_size(int w, int h);                                      // rt_user32.cpp: the cursor's range
extern std::atomic<int> g_bb_w, g_bb_h;
extern std::atomic<uint32_t> g_presents;

#define A(n) arg(c, n)

namespace {

// ================================================================== rectangles and regions
struct Rc {
    int l = 0, t = 0, r = 0, b = 0;
    bool empty() const { return r <= l || b <= t; }
    Rc operator&(const Rc& o) const { return {std::max(l, o.l), std::max(t, o.t), std::min(r, o.r), std::min(b, o.b)}; }
    Rc off(int dx, int dy) const { return {l + dx, t + dy, r + dx, b + dy}; }
    bool has(int x, int y) const { return x >= l && x < r && y >= t && y < b; }
};
static Rc rd_rc(uint32_t p) { return {(int32_t)rd32(p), (int32_t)rd32(p + 4), (int32_t)rd32(p + 8), (int32_t)rd32(p + 12)}; }
static void wr_rc(uint32_t p, const Rc& r) { wr32(p, (uint32_t)r.l); wr32(p + 4, (uint32_t)r.t); wr32(p + 8, (uint32_t)r.r); wr32(p + 12, (uint32_t)r.b); }

// a region: rectangles that don't overlap
using Rgn = std::vector<Rc>;
static void rgn_sub(const Rc& a, const Rc& b, Rgn& out) {   // a minus b
    Rc i = a & b;
    if (i.empty()) { out.push_back(a); return; }
    if (a.t < i.t) out.push_back({a.l, a.t, a.r, i.t});
    if (i.b < a.b) out.push_back({a.l, i.b, a.r, a.b});
    if (a.l < i.l) out.push_back({a.l, i.t, i.l, i.b});
    if (i.r < a.r) out.push_back({i.r, i.t, a.r, i.b});
}
static Rgn rgn_and(const Rgn& a, const Rgn& b) {
    Rgn o;
    for (auto& x : a) for (auto& y : b) { Rc i = x & y; if (!i.empty()) o.push_back(i); }
    return o;
}
static Rgn rgn_diff(const Rgn& a, const Rgn& b) {
    Rgn cur = a;
    for (auto& y : b) {
        Rgn n;
        for (auto& x : cur) rgn_sub(x, y, n);
        cur.swap(n);
    }
    return cur;
}
static Rgn rgn_or(const Rgn& a, const Rgn& b) { Rgn o = a; Rgn d = rgn_diff(b, a); o.insert(o.end(), d.begin(), d.end()); return o; }
static Rc rgn_box(const Rgn& g) {
    if (g.empty()) return {};
    Rc r = g[0];
    for (auto& x : g) { r.l = std::min(r.l, x.l); r.t = std::min(r.t, x.t); r.r = std::max(r.r, x.r); r.b = std::max(r.b, x.b); }
    return r;
}

// ================================================================== GDI objects
enum Kind { K_BMP = 1, K_PEN, K_BRUSH, K_FONT, K_RGN, K_DC, K_PAL };
struct Bmp {
    ~Bmp() { if (bits) gfree(bits); }
    int w = 1, h = 1, bpp = 1, stride = 4;
    uint32_t bits = 0;            // guest address of the pixels
    bool topdown = false;
    bool dib = false;
    bool ddraw = false;           // a DirectDraw surface's pixels (GetDC): 256-colour copies keep palette indices
    uint32_t rmask = 0xFF0000, gmask = 0xFF00, bmask = 0xFF;   // 16 / 32 bits
    std::vector<uint32_t> pal;    // 0x00RRGGBB, <= 8 bits
    uint8_t* row(int y) const { return KMEM + bits + (uint32_t)((topdown ? y : h - 1 - y) * stride); }
};
struct Pen { int style = 0, width = 1; uint32_t color = 0; };
struct Brush { int style = 0; uint32_t color = 0; std::shared_ptr<Bmp> pat; int hatch = 0; };   // style: 0 solid 1 null 3 pattern
struct Font { int height = 0, weight = 400; bool italic = false, underline = false; std::string face; };
struct Dc;
struct Obj {
    Kind kind;
    std::shared_ptr<Bmp> bmp;
    Pen pen;
    Brush brush;
    Font font;
    Rgn rgn;
    Dc* dc = nullptr;
    bool stock = false;
};
static std::unordered_map<uint32_t, Obj> g_objs;
static uint32_t g_next_obj = 0x00500004;
static uint32_t obj_new(Obj o) { uint32_t h = g_next_obj; g_next_obj += 4; g_objs[h] = std::move(o); return h; }
static Obj* obj(uint32_t h) { auto it = g_objs.find(h); return it == g_objs.end() ? nullptr : &it->second; }
static Obj* obj(uint32_t h, Kind k) { Obj* o = obj(h); return o && o->kind == k ? o : nullptr; }

static uint32_t g_stock[20];
static uint32_t g_default_bitmap = 0;   // the 1x1 monochrome bitmap a new memory DC starts with

static std::shared_ptr<Bmp> bmp_make(int w, int h, int bpp, bool topdown) {
    auto b = std::make_shared<Bmp>();
    b->w = std::max(1, w); b->h = std::max(1, std::abs(h)); b->bpp = bpp; b->topdown = topdown;
    b->stride = ((b->w * bpp + 31) / 32) * 4;
    b->bits = galloc((uint32_t)(b->stride * b->h), true);
    if (bpp == 1) b->pal = {0x000000, 0xFFFFFF};
    if (bpp == 16) { b->rmask = 0x7C00; b->gmask = 0x03E0; b->bmask = 0x001F; }
    return b;
}

// ---- pixels: 0x00RRGGBB in and out, whatever the bitmap's format
static inline int mask_shift(uint32_t m) { int s = 0; if (!m) return 0; while (!(m & 1)) { m >>= 1; ++s; } return s; }
static inline int mask_bits(uint32_t m) { int n = 0; while (m) { n += m & 1; m >>= 1; } return n; }
static inline uint32_t chan_get(uint32_t px, uint32_t m) {
    if (!m) return 0;
    int s = mask_shift(m), n = mask_bits(m);
    uint32_t v = (px & m) >> s;
    return n >= 8 ? v >> (n - 8) : (v << (8 - n)) | (v >> (2 * n - 8 > 0 ? 2 * n - 8 : 0));
}
static inline uint32_t chan_put(uint32_t v8, uint32_t m) {
    if (!m) return 0;
    int s = mask_shift(m), n = mask_bits(m);
    uint32_t v = n >= 8 ? v8 << (n - 8) : v8 >> (8 - n);
    return (v << s) & m;
}
static uint8_t pal_nearest(const Bmp& b, uint32_t rgb) {
    if (b.bpp == 1) {
        if (!b.pal.empty() && rgb == b.pal[0]) return 0;
        if (b.pal.size() > 1 && rgb == b.pal[1]) return 1;
        int lum = (int)((rgb >> 16) & 255) + (int)((rgb >> 8) & 255) + (int)(rgb & 255);
        return lum >= 384 ? 1 : 0;
    }
    int best = 0, bd = 1 << 30;
    for (size_t i = 0; i < b.pal.size(); ++i) {
        uint32_t p = b.pal[i];
        int dr = (int)((p >> 16) & 255) - (int)((rgb >> 16) & 255), dg = (int)((p >> 8) & 255) - (int)((rgb >> 8) & 255), db = (int)(p & 255) - (int)(rgb & 255);
        int d = dr * dr + dg * dg + db * db;
        if (d < bd) { bd = d; best = (int)i; if (!d) break; }
    }
    return (uint8_t)best;
}
static inline uint32_t px_get(const Bmp& b, int x, int y) {
    const uint8_t* r = b.row(y);
    switch (b.bpp) {
    case 32: { uint32_t v; memcpy(&v, r + 4 * x, 4); return b.rmask == 0xFF0000 ? v & 0xFFFFFF : (chan_get(v, b.rmask) << 16) | (chan_get(v, b.gmask) << 8) | chan_get(v, b.bmask); }
    case 24: return ((uint32_t)r[3 * x + 2] << 16) | ((uint32_t)r[3 * x + 1] << 8) | r[3 * x];
    case 16: { uint16_t v; memcpy(&v, r + 2 * x, 2); return (chan_get(v, b.rmask) << 16) | (chan_get(v, b.gmask) << 8) | chan_get(v, b.bmask); }
    case 8: { uint8_t i = r[x]; return i < b.pal.size() ? b.pal[i] : 0; }
    case 4: { uint8_t i = (r[x / 2] >> (x & 1 ? 0 : 4)) & 15; return i < b.pal.size() ? b.pal[i] : 0; }
    case 1: { uint8_t i = (r[x / 8] >> (7 - (x & 7))) & 1; return i < b.pal.size() ? b.pal[i] : (i ? 0xFFFFFF : 0); }
    }
    return 0;
}
static inline void px_set(const Bmp& b, int x, int y, uint32_t rgb) {
    uint8_t* r = b.row(y);
    switch (b.bpp) {
    case 32: { uint32_t v = b.rmask == 0xFF0000 ? rgb : chan_put((rgb >> 16) & 255, b.rmask) | chan_put((rgb >> 8) & 255, b.gmask) | chan_put(rgb & 255, b.bmask); memcpy(r + 4 * x, &v, 4); return; }
    case 24: r[3 * x] = (uint8_t)rgb; r[3 * x + 1] = (uint8_t)(rgb >> 8); r[3 * x + 2] = (uint8_t)(rgb >> 16); return;
    case 16: { uint16_t v = (uint16_t)(chan_put((rgb >> 16) & 255, b.rmask) | chan_put((rgb >> 8) & 255, b.gmask) | chan_put(rgb & 255, b.bmask)); memcpy(r + 2 * x, &v, 2); return; }
    case 8: r[x] = pal_nearest(b, rgb); return;
    case 4: { uint8_t i = pal_nearest(b, rgb); r[x / 2] = (uint8_t)(x & 1 ? (r[x / 2] & 0xF0) | i : (r[x / 2] & 0x0F) | (i << 4)); return; }
    case 1: { uint8_t i = pal_nearest(b, rgb); uint8_t m = (uint8_t)(0x80 >> (x & 7)); r[x / 8] = (uint8_t)(i ? r[x / 8] | m : r[x / 8] & ~m); return; }
    }
}
// COLORREF (0x00BBGGRR, or a palette index / PALETTERGB form) -> 0x00RRGGBB
static inline uint32_t cref(uint32_t c) { return ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF); }
static inline uint32_t to_cref(uint32_t rgb) { return ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF); }

static uint32_t sys_color(int i) {   // GetSysColor, the classic Windows scheme
    switch (i) {
    case 0: return 0xC0C0C0;   // scroll bar
    case 1: return 0x008080;   // desktop
    case 4: return 0xC0C0C0;   // menu
    case 5: return 0xFFFFFF;   // window
    case 6: return 0x000000;   // window frame
    case 7: return 0x000000;   // menu text
    case 8: return 0x000000;   // window text
    case 13: return 0x000080;  // highlight
    case 14: return 0xFFFFFF;  // highlight text
    case 15: return 0xC0C0C0;  // button face
    case 16: return 0x808080;  // button shadow
    case 17: return 0x808080;  // gray text
    case 18: return 0x000000;  // button text
    case 20: return 0xFFFFFF;  // button highlight
    case 21: return 0x000000;  // 3D dark shadow
    case 22: return 0xDFDFDF;  // 3D light
    }
    return 0xC0C0C0;
}

// ================================================================== device contexts
struct Win;
struct Dc {
    int kind = 0;                 // 0 memory, 1 window (or the screen)
    uint32_t bmp_h = 0;           // memory DC: the selected bitmap
    uint32_t hwnd = 0;            // window DC
    uint32_t pen = 0, brush = 0, font = 0, rgn_sel = 0;
    uint32_t text = 0x000000, bk = 0xFFFFFF;   // 0x00RRGGBB
    int bkmode = 2;               // 1 transparent, 2 opaque
    int rop2 = 13;
    int curx = 0, cury = 0;
    int stretch = 1, mapmode = 1, align = 0;
    int vx = 0, vy = 0;           // SetViewportOrgEx
    Rgn clip_user;                // SelectClipRgn, in device coordinates (empty with has_clip false: none)
    bool has_clip = false;
    Rc paint;                     // BeginPaint's update rectangle (device coordinates), or empty for none
    bool in_paint = false;
};

// the target of a DC's drawing: the bitmap, the offset of device (0,0) in it, and where drawing may go
struct Target {
    Bmp* b = nullptr;
    int ox = 0, oy = 0;
    Rgn vis;   // in bitmap coordinates
};
static bool dc_target(Dc* d, Target& t);   // after the windows

// ================================================================== raster operations
// a ternary raster operation (the high word of a ROP3 code's index byte) on 24-bit colours
static inline uint32_t rop3(uint8_t op, uint32_t p, uint32_t s, uint32_t d) {
    switch (op) {
    case 0xCC: return s;
    case 0x88: return s & d;
    case 0xEE: return s | d;
    case 0x66: return s ^ d;
    case 0xF0: return p;
    case 0x00: return 0;
    case 0xFF: return 0xFFFFFF;
    case 0x33: return ~s & 0xFFFFFF;
    case 0x55: return ~d & 0xFFFFFF;
    case 0x5A: return p ^ d;
    case 0xC0: return p & s;
    case 0xBB: return (~s | d) & 0xFFFFFF;
    case 0x22: return ~s & d;
    case 0x44: return s & ~d & 0xFFFFFF;
    case 0xB8: return ((p ^ d) & s) ^ p;   // PSDPxax
    case 0xE2: return ((p ^ d) & s) ^ d;   // DSPDxax
    case 0xFB: return (p | ~s | d) & 0xFFFFFF;
    case 0xA0: return p & d;
    case 0x0A: return ~p & d & 0xFFFFFF;
    }
    uint32_t r = 0;
    for (int i = 0; i < 8; ++i) {
        if (!((op >> i) & 1)) continue;
        uint32_t m = ((i & 4) ? p : ~p) & ((i & 2) ? s : ~s) & ((i & 1) ? d : ~d);
        r |= m;
    }
    return r & 0xFFFFFF;
}
static inline bool rop_uses_src(uint8_t op) { return ((op >> 2) & 0x33) != (op & 0x33); }
static inline bool rop_uses_pat(uint8_t op) { return ((op >> 4) & 0x0F) != (op & 0x0F); }
static inline bool rop_uses_dst(uint8_t op) { return ((op >> 1) & 0x55) != (op & 0x55); }
static inline uint32_t rop2(int code, uint32_t p, uint32_t d) {
    int f = (code - 1) & 15;
    uint32_t r = 0;
    for (int i = 0; i < 4; ++i) if ((f >> i) & 1) r |= ((i & 2) ? p : ~p) & ((i & 1) ? d : ~d);
    return r & 0xFFFFFF;
}

// a brush's colour at a device point (patterns tile from the device origin)
static inline uint32_t brush_at(const Brush& br, const Dc* d, int x, int y) {
    if (br.style == 3 && br.pat) {
        const Bmp& pb = *br.pat;
        int px = ((x % pb.w) + pb.w) % pb.w, py = ((y % pb.h) + pb.h) % pb.h;
        if (pb.bpp == 1) {
            uint8_t i = (pb.row(py)[px / 8] >> (7 - (px & 7))) & 1;
            return i ? d->bk : d->text;
        }
        return px_get(pb, px, py);
    }
    return br.color;
}

static Brush* dc_brush(Dc* d) { Obj* o = obj(d->brush, K_BRUSH); return o ? &o->brush : nullptr; }
static Pen* dc_pen(Dc* d) { Obj* o = obj(d->pen, K_PEN); return o ? &o->pen : nullptr; }

static void win_drawn(uint32_t hwnd);   // after the windows: the screen needs showing again

// fills a rectangle (device coordinates) with a brush and a raster operation on pattern and destination
static void fill_rect_rop(Dc* d, Rc r, const Brush* br, uint8_t op) {
    Target t;
    if (!dc_target(d, t)) return;
    r = r.off(t.ox + d->vx, t.oy + d->vy);
    for (const Rc& v : t.vis) {
        Rc a = r & v;
        if (a.empty()) continue;
        for (int y = a.t; y < a.b; ++y)
            for (int x = a.l; x < a.r; ++x) {
                uint32_t p = br ? brush_at(*br, d, x - t.ox - d->vx, y - t.oy - d->vy) : 0;
                uint32_t dst = rop_uses_dst(op) ? px_get(*t.b, x, y) : 0;
                px_set(*t.b, x, y, rop3(op, p, 0, dst));
            }
    }
    if (d->kind == 1) win_drawn(d->hwnd);
}

// BitBlt / StretchBlt: source rectangle (sx, sy, sw, sh) of sd onto (x, y, w, h) of d; negative sizes mirror
static void blit(Dc* d, int x, int y, int w, int h, Dc* sd, int sx, int sy, int sw, int sh, uint32_t rop) {
    uint8_t op = (uint8_t)(rop >> 16);
    Target t, st;
    if (!dc_target(d, t)) return;
    bool use_src = rop_uses_src(op);
    if (use_src && (!sd || !dc_target(sd, st))) return;
    const Brush* br = rop_uses_pat(op) ? dc_brush(d) : nullptr;
    bool flipx = (w < 0) != (sw < 0), flipy = (h < 0) != (sh < 0);
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    if (sw < 0) { sx += sw; sw = -sw; }
    if (sh < 0) { sy += sh; sh = -sh; }
    if (!w || !h) return;
    Rc dr = Rc{x, y, x + w, y + h}.off(t.ox + d->vx, t.oy + d->vy);
    int sox = use_src ? st.ox + sd->vx : 0, soy = use_src ? st.oy + sd->vy : 0;
    // colour conversions between monochrome and colour bitmaps, as Windows does them
    bool src_mono = use_src && st.b->bpp == 1, dst_mono = t.b->bpp == 1;
    uint32_t mono0 = d->text, mono1 = d->bk;           // a monochrome source onto colour: 0 text colour, 1 background
    uint32_t src_bk = use_src ? sd->bk : 0;            // a colour source onto monochrome: its background colour is white
    bool same = use_src && sw == w && sh == h && !flipx && !flipy;
    Rc srect = use_src ? Rc{sox, soy, sox + st.b->w, soy + st.b->h} : Rc{};
    (void)srect;
    for (const Rc& v : t.vis) {
        Rc a = dr & v;
        if (a.empty()) continue;
        // fast path: a plain copy between 32-bit bitmaps of the same layout
        if (same && op == 0xCC && t.b->bpp == 32 && st.b->bpp == 32 && t.b->rmask == st.b->rmask && st.b->rmask == 0xFF0000) {
            for (int yy = a.t; yy < a.b; ++yy) {
                int syy = yy - dr.t + sy + soy;
                if (syy < 0 || syy >= st.b->h) continue;
                int x0 = a.l, x1 = a.r;
                int sx0 = x0 - dr.l + sx + sox;
                if (sx0 < 0) { x0 -= sx0; sx0 = 0; }
                if (sx0 + (x1 - x0) > st.b->w) x1 = x0 + (st.b->w - sx0);
                if (x1 <= x0) continue;
                bool vis_src = true;
                if (!st.vis.empty() && sd->kind == 1) { (void)vis_src; }
                memmove(t.b->row(yy) + 4 * x0, st.b->row(syy) + 4 * sx0, (size_t)(x1 - x0) * 4);
            }
            continue;
        }
        // a plain copy (stretched or not) from a 256-colour bitmap onto a 256-colour DirectDraw surface keeps the
        // palette indices, as games drawing into one expect (their DIB and the screen share one palette, often set
        // later: Virtua Fighter PC's stage backdrops)
        if (op == 0xCC && use_src && t.b->bpp == 8 && st.b->bpp == 8 && t.b->ddraw) {
            for (int yy = a.t; yy < a.b; ++yy) {
                int ry = yy - dr.t;
                int syy = (same ? ry + sy : sy + (int)((int64_t)(flipy ? h - 1 - ry : ry) * sh / h)) + soy;
                if (syy < 0 || syy >= st.b->h) continue;
                const uint8_t* sr = st.b->row(syy);
                uint8_t* drow = t.b->row(yy);
                for (int xx = a.l; xx < a.r; ++xx) {
                    int rx = xx - dr.l;
                    int sxx = (same ? rx + sx : sx + (int)((int64_t)(flipx ? w - 1 - rx : rx) * sw / w)) + sox;
                    if (sxx >= 0 && sxx < st.b->w) drow[xx] = sr[sxx];
                }
            }
            continue;
        }
        for (int yy = a.t; yy < a.b; ++yy) {
            int ry = yy - dr.t;
            int syy = same ? ry + sy : sy + (int)((int64_t)(flipy ? h - 1 - ry : ry) * sh / h);
            syy += soy;
            bool srow_ok = !use_src || (syy >= 0 && syy < st.b->h);
            for (int xx = a.l; xx < a.r; ++xx) {
                int rx = xx - dr.l;
                uint32_t s = 0;
                if (use_src) {
                    if (!srow_ok) continue;
                    int sxx = same ? rx + sx : sx + (int)((int64_t)(flipx ? w - 1 - rx : rx) * sw / w);
                    sxx += sox;
                    if (sxx < 0 || sxx >= st.b->w) continue;
                    if (src_mono && !dst_mono) {
                        uint8_t bit = (st.b->row(syy)[sxx / 8] >> (7 - (sxx & 7))) & 1;
                        s = bit ? mono1 : mono0;
                    } else {
                        s = px_get(*st.b, sxx, syy);
                        if (dst_mono && !src_mono) s = s == src_bk ? 0xFFFFFF : 0;
                    }
                }
                uint32_t p = br ? brush_at(*br, d, xx - t.ox - d->vx, yy - t.oy - d->vy) : 0;
                if (dst_mono && br && br->style != 3) p = pal_nearest(*t.b, p) ? 0xFFFFFF : 0;
                uint32_t dst = rop_uses_dst(op) ? px_get(*t.b, xx, yy) : 0;
                px_set(*t.b, xx, yy, rop3(op, p, s, dst));
            }
        }
    }
    if (d->kind == 1) win_drawn(d->hwnd);
}

// a pixel with the pen's raster operation (ROP2), clipped
static inline void plot(Target& t, Dc* d, int x, int y, uint32_t col) {
    x += t.ox + d->vx; y += t.oy + d->vy;
    for (const Rc& v : t.vis)
        if (v.has(x, y)) {
            uint32_t r = d->rop2 == 13 ? col : rop2(d->rop2, col, px_get(*t.b, x, y));
            px_set(*t.b, x, y, r);
            return;
        }
}
static void line(Dc* d, int x0, int y0, int x1, int y1) {
    Pen* p = dc_pen(d);
    if (!p || p->style == 5) return;   // PS_NULL
    Target t;
    if (!dc_target(d, t)) return;
    int dx = std::abs(x1 - x0), dy = -std::abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx + dy;
    int wdt = std::max(1, p->width);
    int x = x0, y = y0;
    while (!(x == x1 && y == y1)) {   // the last point isn't drawn
        if (wdt == 1) plot(t, d, x, y, p->color);
        else for (int j = -(wdt / 2); j < wdt - wdt / 2; ++j) for (int i = -(wdt / 2); i < wdt - wdt / 2; ++i) plot(t, d, x + i, y + j, p->color);
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x += sx; }
        if (e2 <= dx) { err += dx; y += sy; }
    }
    if (d->kind == 1) win_drawn(d->hwnd);
}

// ================================================================== text (Arimo with stb_truetype)
struct Glyph { int w = 0, h = 0, xoff = 0, yoff = 0; float adv = 0; std::vector<uint8_t> a; };
struct FontFace {
    stbtt_fontinfo info;
    float scale = 1;
    int ascent = 0, descent = 0, linegap = 0;   // pixels
    bool fake_bold = false;
    std::unordered_map<uint32_t, Glyph> glyphs;
};
static std::map<std::pair<int, int>, std::unique_ptr<FontFace>> g_faces;   // (pixel size key, bold)
static bool g_fonts_ok = false;
static stbtt_fontinfo g_reg_info, g_bold_info;
static void fonts_init() {
    if (g_fonts_ok) return;
    g_fonts_ok = true;
    stbtt_InitFont(&g_reg_info, kiln_font_regular, stbtt_GetFontOffsetForIndex(kiln_font_regular, 0));
    stbtt_InitFont(&g_bold_info, kiln_font_bold, stbtt_GetFontOffsetForIndex(kiln_font_bold, 0));
}
// a font's LOGFONT height: < 0 the character height (em), > 0 the cell height (ascent + descent), 0 the default
static FontFace* face_for(const Font& f) {
    fonts_init();
    bool bold = f.weight >= 600;
    int key = f.height == 0 ? -13 : f.height;   // the default: about MS Sans Serif 8 pt's size
    auto k = std::make_pair(key, bold ? 1 : 0);
    auto it = g_faces.find(k);
    if (it != g_faces.end()) return it->second.get();
    auto fc = std::make_unique<FontFace>();
    fc->info = bold ? g_bold_info : g_reg_info;
    int a, dsc, lg;
    stbtt_GetFontVMetrics(&fc->info, &a, &dsc, &lg);
    if (key < 0) fc->scale = stbtt_ScaleForMappingEmToPixels(&fc->info, (float)-key);
    else fc->scale = (float)key / (float)(a - dsc);
    fc->ascent = (int)std::lround(a * fc->scale);
    fc->descent = (int)std::lround(-dsc * fc->scale);
    fc->linegap = 0;
    FontFace* r = fc.get();
    g_faces[k] = std::move(fc);
    return r;
}
static uint32_t cp1252(uint8_t ch) {
    static const uint16_t hi[32] = {0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
                                    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};
    if (ch >= 0x80 && ch < 0xA0) return hi[ch - 0x80] ? hi[ch - 0x80] : '?';
    return ch;
}
static Glyph& glyph(FontFace* f, uint32_t cp) {
    auto it = f->glyphs.find(cp);
    if (it != f->glyphs.end()) return it->second;
    Glyph g;
    int gi = stbtt_FindGlyphIndex(&f->info, (int)cp);
    if (!gi && cp != ' ') gi = stbtt_FindGlyphIndex(&f->info, '?');
    int adv, lsb;
    stbtt_GetGlyphHMetrics(&f->info, gi, &adv, &lsb);
    g.adv = adv * f->scale;
    int x0, y0, x1, y1;
    stbtt_GetGlyphBitmapBox(&f->info, gi, f->scale, f->scale, &x0, &y0, &x1, &y1);
    g.w = x1 - x0; g.h = y1 - y0; g.xoff = x0; g.yoff = y0;
    if (g.w > 0 && g.h > 0) {
        g.a.resize((size_t)g.w * g.h);
        stbtt_MakeGlyphBitmap(&f->info, g.a.data(), g.w, g.h, g.w, f->scale, f->scale, gi);
    }
    return f->glyphs.emplace(cp, std::move(g)).first->second;
}
static Font dc_font(Dc* d) {
    Obj* o = obj(d->font, K_FONT);
    return o ? o->font : Font{};
}
static int text_width(FontFace* f, const char* s, int n) {
    float w = 0;
    for (int i = 0; i < n; ++i) {
        uint8_t ch = (uint8_t)s[i];
        if (ch == '\t') { w += glyph(f, ' ').adv * 8; continue; }
        w += glyph(f, cp1252(ch)).adv;
    }
    return (int)std::lround(w);
}
static int text_height(FontFace* f) { return f->ascent + f->descent; }
// draws a line of text with its cell's top left at (x, y) (device coordinates)
static void text_out(Dc* d, int x, int y, const char* s, int n, const Rc* clip_to, bool opaque_rect = true) {
    FontFace* f = face_for(dc_font(d));
    int w = text_width(f, s, n), h = text_height(f);
    if (d->align & 6) { if ((d->align & 6) == 6) x -= w / 2; else if (d->align & 2) x -= w; }   // TA_CENTER / TA_RIGHT
    if (d->align & 8) y -= h;          // TA_BOTTOM
    else if (d->align & 24) y -= f->ascent;   // TA_BASELINE
    Target t;
    if (!dc_target(d, t)) return;
    Rgn vis = t.vis;
    if (clip_to) vis = rgn_and(vis, {clip_to->off(t.ox + d->vx, t.oy + d->vy)});
    if (d->bkmode == 2 && opaque_rect) {
        Rc r = Rc{x, y, x + w, y + h}.off(t.ox + d->vx, t.oy + d->vy);
        for (const Rc& v : vis) { Rc a = r & v; for (int yy = a.t; yy < a.b; ++yy) for (int xx = a.l; xx < a.r; ++xx) px_set(*t.b, xx, yy, d->bk); }
    }
    Font fnt = dc_font(d);
    float pen = (float)(x + t.ox + d->vx);
    int base = y + t.oy + d->vy + f->ascent;
    uint32_t col = d->text;
    int cr = (col >> 16) & 255, cg = (col >> 8) & 255, cb = col & 255;
    bool mono = t.b->bpp == 1;
    for (int i = 0; i < n; ++i) {
        uint8_t ch = (uint8_t)s[i];
        if (ch == '\t') { pen += glyph(f, ' ').adv * 8; continue; }
        Glyph& g = glyph(f, cp1252(ch));
        int gx = (int)std::floor(pen) + g.xoff, gy = base + g.yoff;
        for (int pass = 0; pass < (f->fake_bold ? 2 : 1); ++pass)
            for (int yy = 0; yy < g.h; ++yy)
                for (int xx = 0; xx < g.w; ++xx) {
                    int a = g.a[(size_t)yy * g.w + xx];
                    if (!a) continue;
                    int px = gx + xx + pass, py = gy + yy;
                    bool in = false;
                    for (const Rc& v : vis) if (v.has(px, py)) { in = true; break; }
                    if (!in) continue;
                    if (mono || a >= 250) { if (mono && a < 128) continue; px_set(*t.b, px, py, col); continue; }
                    uint32_t dp = px_get(*t.b, px, py);
                    int dr = (dp >> 16) & 255, dg = (dp >> 8) & 255, db = dp & 255;
                    uint32_t o = ((uint32_t)((cr * a + dr * (255 - a)) / 255) << 16) | ((uint32_t)((cg * a + dg * (255 - a)) / 255) << 8) | (uint32_t)((cb * a + db * (255 - a)) / 255);
                    px_set(*t.b, px, py, o);
                }
        pen += g.adv;
    }
    if (fnt.underline) {
        int uy = base + 1;
        for (const Rc& v : vis) for (int xx = x + t.ox + d->vx; xx < x + t.ox + d->vx + w; ++xx) if (v.has(xx, uy)) px_set(*t.b, xx, uy, col);
    }
    if (d->kind == 1) win_drawn(d->hwnd);
}

// DrawText: lines broken at words (DT_WORDBREAK) or not, aligned in the rectangle; returns the height
static int draw_text(Dc* d, std::string s, Rc r, uint32_t fmt, Rc* calc) {
    FontFace* f = face_for(dc_font(d));
    int lh = text_height(f);
    bool single = fmt & 0x20, wordbreak = fmt & 0x10, noprefix = fmt & 0x800;
    // & prefixes: "&&" is "&", "&x" underlines x (not drawn here)
    if (!noprefix) {
        std::string o;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '&') { if (i + 1 < s.size() && s[i + 1] == '&') { o += '&'; ++i; } continue; }
            o += s[i];
        }
        s = o;
    }
    std::vector<std::string> lines;
    if (single) {
        std::string o;
        for (char ch : s) if (ch != '\r' && ch != '\n') o += ch;
        lines.push_back(o);
    } else {
        int maxw = r.r - r.l;
        size_t i = 0;
        std::string cur;
        while (i <= s.size()) {
            if (i == s.size() || s[i] == '\n') { lines.push_back(cur); cur.clear(); ++i; if (i > s.size()) break; if (i == s.size()) break; continue; }
            if (s[i] == '\r') { ++i; continue; }
            // the next word and the spaces before it
            size_t j = i;
            while (j < s.size() && s[j] == ' ') ++j;
            size_t k = j;
            while (k < s.size() && s[k] != ' ' && s[k] != '\n' && s[k] != '\r') ++k;
            std::string word = s.substr(i, k - i);
            if (wordbreak && !cur.empty() && text_width(f, (cur + word).c_str(), (int)(cur.size() + word.size())) > maxw) {
                lines.push_back(cur);
                cur = s.substr(j, k - j);
            } else cur += word;
            i = k;
        }
        if (!cur.empty()) lines.push_back(cur);
        if (lines.empty()) lines.push_back("");
    }
    int total = lh * (int)lines.size();
    int maxw = 0;
    for (auto& l : lines) maxw = std::max(maxw, text_width(f, l.c_str(), (int)l.size()));
    if (fmt & 0x400) {   // DT_CALCRECT
        if (calc) { *calc = r; calc->b = r.t + total; calc->r = (single || !wordbreak) ? r.l + maxw : std::max(r.l + maxw, wordbreak ? r.r : r.l + maxw); if (wordbreak) calc->r = r.l + std::min(maxw, r.r - r.l > 0 ? r.r - r.l : maxw); }
        return total;
    }
    int y = r.t;
    if (single && (fmt & 4)) y = r.t + ((r.b - r.t) - lh) / 2;   // DT_VCENTER
    else if (single && (fmt & 8)) y = r.b - lh;                     // DT_BOTTOM
    int saved_align = d->align;
    d->align = 0;
    for (auto& l : lines) {
        int w = text_width(f, l.c_str(), (int)l.size());
        int x = r.l;
        if (fmt & 1) x = r.l + ((r.r - r.l) - w) / 2;     // DT_CENTER
        else if (fmt & 2) x = r.r - w;                    // DT_RIGHT
        text_out(d, x, y, l.c_str(), (int)l.size(), (fmt & 0x100) ? nullptr : &r);
        y += lh;
    }
    d->align = saved_align;
    return total;
}


// ================================================================== windows
struct WClass { uint32_t proc = 0, style = 0, brush = 0, menu = 0, extra = 0, wndextra = 0, inst = 0, cursor = 0; };
static std::map<std::string, WClass> g_classes;   // lower-case name, or "#atom"
static uint32_t g_next_atom = 0xC100;
enum CtlKind { C_NONE, C_BUTTON, C_STATIC, C_SCROLL, C_EDIT, C_DIALOG, C_MCI };
// Rich text ("{\rtf1 ...") as plain text: what a RichEdit box would show, for edit boxes given RTF (games that
// fall back to a plain edit box when riched32.dll isn't there, like WWF With Authority!'s licence)
static std::string rtf_plain(const std::string& in) {
    if (in.compare(0, 5, "{\\rtf") != 0) return in;
    std::string out;
    int depth = 0, skip_depth = -1;   // groups to leave out (font and colour tables, pictures...)
    for (size_t i = 0; i < in.size(); ++i) {
        char ch = in[i];
        if (ch == '{') { ++depth; continue; }
        if (ch == '}') { if (depth == skip_depth) skip_depth = -1; --depth; continue; }
        if (ch == '\\') {
            if (i + 1 < in.size() && (in[i + 1] == '\\' || in[i + 1] == '{' || in[i + 1] == '}')) { if (skip_depth < 0) out += in[i + 1]; ++i; continue; }
            if (i + 1 < in.size() && in[i + 1] == '\'') {   // \'hh: a character by its code
                if (i + 3 < in.size() && skip_depth < 0) out += (char)strtol(in.substr(i + 2, 2).c_str(), nullptr, 16);
                i += 3; continue;
            }
            if (i + 1 < in.size() && in[i + 1] == '*') { if (skip_depth < 0) skip_depth = depth; ++i; continue; }
            size_t j = i + 1;
            while (j < in.size() && isalpha((unsigned char)in[j])) ++j;
            std::string word = in.substr(i + 1, j - i - 1);
            while (j < in.size() && (isdigit((unsigned char)in[j]) || in[j] == '-')) ++j;
            if (j < in.size() && in[j] == ' ') ++j;
            i = j - 1;
            if (skip_depth < 0) {
                if (word == "fonttbl" || word == "colortbl" || word == "stylesheet" || word == "info" || word == "pict") skip_depth = depth;
                else if (word == "par" || word == "line") out += "\r\n";
                else if (word == "tab") out += '\t';
            }
            continue;
        }
        if (ch == '\r' || ch == '\n') continue;
        if (skip_depth < 0 && depth > 0) out += ch;
    }
    return out;
}

struct Win {
    uint32_t hwnd = 0, proc = 0, parent = 0, owner = 0, style = 0, exstyle = 0, id = 0, inst = 0;
    int x = 0, y = 0, w = 0, h = 0;   // a child: in its parent's client area; a top-level window: on the screen
    std::string text, cls;
    std::map<int32_t, uint32_t> longs;
    WClass wc;
    CtlKind ctl = C_NONE;
    bool dialog = false, modal = false, ended = false;
    uint32_t dlgproc = 0, result = 0, msgresult = 0, font = 0;
    std::shared_ptr<Bmp> surf;        // top-level windows
    Rc dirty;                         // client coordinates; empty: nothing to paint
    bool erase = false;
    Rc painting;                      // the WM_PAINT being handled
    bool painting_erase = false;
    // controls
    int sb_min = 0, sb_max = 100, sb_pos = 0, sb_drag = 0, sb_grab = 0, sb_trackpos = 0;
    bool sb_shown = true, pressed = false, checked = false;
    uint32_t menu = 0;                // the class's menu resource
};
static std::map<uint32_t, Win> g_wins;
static std::vector<uint32_t> g_z;     // top-level windows, bottom to top
static uint32_t g_next_hwnd = 0x00020010;
static uint32_t g_main = 0, g_focus = 0, g_capture = 0;
static const uint32_t TYPED_LP = 0x00FF0001;   // a key press made for typed text: its character is sent with it
static const uint32_t DESKTOP = 0x00010014;
static int g_sw = 800, g_sh = 600;   // the screen
static int g_screen_bpp = 32;        // its depth: a DirectDraw display mode can make it 8 (a palette device)
static uint32_t g_proc_def = 0, g_proc_dlg = 0, g_proc_ctl = 0;   // thunks of the built-in window procedures
static bool g_screen_dirty = true;

static Win* win(uint32_t h) { auto it = g_wins.find(h); return it == g_wins.end() ? nullptr : &it->second; }
// a window's text; rich text given to an edit box makes it what a RichEdit would be: read-only, several lines
static void set_text(Win* w, const std::string& s) {
    bool rtf = s.compare(0, 5, "{\\rtf") == 0;
    w->text = rtf_plain(s);
    if (rtf && w->ctl == C_EDIT) w->style = (w->style | 0x4 | 0x800) & ~0x80u;   // ES_MULTILINE | ES_READONLY, wrapped
}
static bool is_child(const Win& w) { return (w.style & 0x40000000) != 0 && w.parent; }
static Win* top_of(uint32_t h) {
    Win* w = win(h);
    while (w && is_child(*w)) w = win(w->parent);
    return w;
}
// a window's client origin on the screen, and in its top-level window's picture
static void origin(uint32_t h, int& sx, int& sy, int& tx, int& ty) {
    sx = sy = tx = ty = 0;
    Win* w = win(h);
    while (w) {
        sx += w->x; sy += w->y;
        if (!is_child(*w)) break;
        tx += w->x; ty += w->y;
        w = win(w->parent);
    }
}
static bool visible(uint32_t h) {
    for (Win* w = win(h); w; w = is_child(*w) ? win(w->parent) : nullptr)
        if (!(w->style & 0x10000000)) return false;
    return win(h) != nullptr;
}
static bool enabled(uint32_t h) { Win* w = win(h); return w && !(w->style & 0x08000000); }
static void win_drawn(uint32_t) { g_screen_dirty = true; }
static void invalidate(uint32_t h, const Rc* r, bool erase, bool children = true) {
    Win* w = win(h);
    if (!w) return;
    Rc full{0, 0, w->w, w->h};
    Rc a = r ? (*r & full) : full;
    if (!a.empty()) {
        if (w->dirty.empty()) w->dirty = a;
        else w->dirty = {std::min(w->dirty.l, a.l), std::min(w->dirty.t, a.t), std::max(w->dirty.r, a.r), std::max(w->dirty.b, a.b)};
        w->erase = w->erase || erase;
    }
    if (!children) return;
    for (auto& [ch, cw] : g_wins)
        if (cw.parent == h && is_child(cw)) {
            Rc cr = a.off(-cw.x, -cw.y);
            invalidate(ch, &cr, erase, true);
        }
}
static void surf_fit(Win& w) {
    if (is_child(w)) return;
    int ww = std::max(1, w.w), hh = std::max(1, w.h);
    if (w.surf && w.surf->w == ww && w.surf->h == hh) return;
    auto n = bmp_make(ww, hh, 32, true);
    if (w.surf) {
        for (int y = 0; y < std::min(hh, w.surf->h); ++y) memcpy(n->row(y), w.surf->row(y), (size_t)std::min(ww, w.surf->w) * 4);
    } else {
        uint32_t bg = sys_color(15);
        for (int y = 0; y < hh; ++y) for (int x = 0; x < ww; ++x) px_set(*n, x, y, bg);
    }
    w.surf = n;
}

static bool dc_target(Dc* d, Target& t) {
    if (d->kind == 0) {
        Obj* o = obj(d->bmp_h, K_BMP);
        if (!o || !o->bmp) return false;
        t.b = o->bmp.get();
        t.ox = t.oy = 0;
        t.vis = {Rc{0, 0, t.b->w, t.b->h}};
    } else {
        uint32_t h = d->hwnd ? d->hwnd : g_main;
        Win* tw = top_of(h);
        Win* w = win(h);
        if (!tw || !w) return false;
        surf_fit(*tw);
        t.b = tw->surf.get();
        int sx, sy;
        origin(h, sx, sy, t.ox, t.oy);
        Rc r{t.ox, t.oy, t.ox + w->w, t.oy + w->h};
        // clipped by each parent's client area
        int px = t.ox - w->x, py = t.oy - w->y;
        for (Win* p = is_child(*w) ? win(w->parent) : nullptr; p; p = is_child(*p) ? win(p->parent) : nullptr) {
            r = r & Rc{px, py, px + p->w, py + p->h};
            if (is_child(*p)) { px -= p->x; py -= p->y; }
        }
        r = r & Rc{0, 0, t.b->w, t.b->h};
        t.vis = {r};
        // WS_CLIPCHILDREN: the window's drawing leaves its visible children alone (WWF With Authority!'s main
        // window erases itself behind the child that holds the whole screen)
        if (w->style & 0x02000000) {
            Rgn kids;
            for (auto& [kh, k] : g_wins)
                if (k.parent == h && is_child(k) && (k.style & 0x10000000) && k.w > 0 && k.h > 0)
                    kids.push_back(Rc{t.ox + k.x, t.oy + k.y, t.ox + k.x + k.w, t.oy + k.y + k.h});
            if (!kids.empty()) t.vis = rgn_diff(t.vis, kids);
        }
        if (d->in_paint && !d->paint.empty()) t.vis = rgn_and(t.vis, {d->paint.off(t.ox, t.oy)});
    }
    if (d->has_clip) {
        Rgn c;
        for (auto& r : d->clip_user) c.push_back(r.off(t.ox, t.oy));
        t.vis = rgn_and(t.vis, c);
    }
    return true;
}

// ================================================================== messages
struct QMsg { uint32_t hwnd, msg, wp, lp; };
static std::deque<QMsg> g_q;
static bool g_quit = false;
static uint32_t g_quit_code = 0;
struct Timer { uint32_t hwnd, id, ms, proc; std::chrono::steady_clock::time_point next; bool pending = false; };
static std::vector<Timer> g_timers;
static void post(uint32_t h, uint32_t m, uint32_t wp, uint32_t lp) { g_q.push_back({h, m, wp, lp}); }

// ================================================================== MCI video windows (MPEG-1, with pl_mpeg)
// An MCIWnd window given an MPEG-1 file plays it: frames are decoded on a timer of the window's own, drawn scaled
// into the window, and its sound is mixed into the audio output. Other files (AVI...) play nothing and finish at once.
struct Movie {
    plm_t* plm = nullptr;
    int w = 0, h = 0;
    std::vector<uint8_t> rgb;          // the frame shown, w*h*3
    bool playing = false, ended = false;
    std::chrono::steady_clock::time_point last;
    double length = 0;
    uint32_t mci_cb = 0;               // a window told when it ends (an MCI_PLAY with MCI_NOTIFY to its device)
};
static std::map<uint32_t, std::unique_ptr<Movie>> g_movies;
static const uint32_t k_movie_timer = 0x7E57;
static std::mutex g_movie_snd_mu;
static std::deque<float> g_movie_snd;   // interleaved stereo at 44.1 kHz, waiting to be mixed
static void movie_mix(float* lr, int frames) {
    std::lock_guard<std::mutex> lk(g_movie_snd_mu);
    int n = (int)std::min<size_t>((size_t)frames * 2, g_movie_snd.size());
    for (int i = 0; i < n; ++i) { lr[i] += g_movie_snd.front(); g_movie_snd.pop_front(); }
}
static void movie_video_cb(plm_t*, plm_frame_t* f, void* user) {
    Movie* m = (Movie*)user;
    m->w = (int)f->width; m->h = (int)f->height;
    m->rgb.resize((size_t)m->w * m->h * 3);
    plm_frame_to_rgb(f, m->rgb.data(), m->w * 3);
}
static void movie_audio_cb(plm_t* plm, plm_samples_t* s, void*) {
    int rate = plm_get_samplerate(plm);
    std::lock_guard<std::mutex> lk(g_movie_snd_mu);
    if (g_movie_snd.size() > 44100 * 2 * 2) return;   // more than 2 s behind: drop rather than drift
    if (rate == 44100 || rate <= 0) { g_movie_snd.insert(g_movie_snd.end(), s->interleaved, s->interleaved + s->count * 2); return; }
    for (double t = 0; t < s->count; t += rate / 44100.0) {
        unsigned i = (unsigned)t;
        g_movie_snd.push_back(s->interleaved[2 * i]); g_movie_snd.push_back(s->interleaved[2 * i + 1]);
    }
}
static Movie* movie_open(uint32_t h, const std::string& winpath) {
    g_movies.erase(h);
    std::string path = host_path(winpath);
    plm_t* plm = path.empty() ? nullptr : plm_create_with_filename(path.c_str());
    if (!plm) return nullptr;
    if (!plm_probe(plm, 5000 * 1024) || !plm_get_num_video_streams(plm)) { plm_destroy(plm); log("gui: %s isn't MPEG-1 video: not played", winpath.c_str()); return nullptr; }
    auto m = std::make_unique<Movie>();
    m->plm = plm;
    plm_set_video_decode_callback(plm, movie_video_cb, m.get());
    plm_set_audio_decode_callback(plm, movie_audio_cb, m.get());
    plm_set_audio_enabled(plm, plm_get_num_audio_streams(plm) > 0);
    plm_set_audio_lead_time(plm, 0.1);
    plm_set_loop(plm, 0);
    m->length = plm_get_duration(plm);
    plm_decode(plm, 0.0001);   // the first frame, shown until it plays
    {   // (its sound waits for the play)
        std::lock_guard<std::mutex> lk(g_movie_snd_mu);
        g_movie_snd.clear();
    }
    log("gui: MCI video %s: %dx%d, %.1f s", winpath.c_str(), m->w, m->h, m->length);
    static bool mixing = false;
    if (!mixing) { mixing = true; audio_add_source(movie_mix); }
    Movie* r = m.get();
    g_movies[h] = std::move(m);
    return r;
}
static Movie* movie_of(uint32_t h) { auto i = g_movies.find(h); return i == g_movies.end() ? nullptr : i->second.get(); }
static uint32_t call_proc(uint32_t proc, uint32_t h, uint32_t m, uint32_t wp, uint32_t lp) {
    if (!proc) return 0;
    return call_guest(cpu_current(), proc, {h, m, wp, lp});
}
static uint32_t send(uint32_t h, uint32_t m, uint32_t wp, uint32_t lp) {
    Win* w = win(h);
    if (!w) return 0;
    return call_proc(w->proc, h, m, wp, lp);
}

// ---- the window menu: a list over the screen (Alt / F10, or a touch button)
struct MenuItem { std::string text; uint32_t id = 0; int depth = 0; bool popup = false, sep = false, grayed = false; };
static std::vector<MenuItem> g_menu;
static bool g_menu_open = false;
static int g_menu_sel = -1;
static uint32_t g_menu_owner = 0;
static uint32_t menu_parse(uint32_t o, uint32_t end, int depth) {
    while (o + 2 <= end) {
        uint16_t flags = rd16(o); o += 2;
        uint32_t id = 0;
        if (!(flags & 0x10)) { id = rd16(o); o += 2; }
        std::string s;
        for (uint16_t ch; o + 2 <= end && (ch = rd16(o)) != 0; o += 2) s += (char)(ch < 256 ? ch : '?');
        o += 2;
        MenuItem it;
        it.text = s; it.id = id; it.depth = depth; it.popup = flags & 0x10;
        it.sep = !(flags & 0x10) && id == 0 && s.empty();
        it.grayed = flags & 1;
        g_menu.push_back(it);
        if (flags & 0x10) o = menu_parse(o, end, depth + 1);
        if (flags & 0x80) break;
    }
    return o;
}
static void menu_load(uint32_t module, uint32_t res_id) {
    g_menu.clear();
    uint32_t size = 0;
    uint32_t h = resource_find(module, res_id, 4);
    uint32_t p = h ? resource_data(module, h, &size) : 0;
    if (!p || size < 4) return;
    menu_parse(p + 4, p + size, 0);
    log("gui: window menu with %zu items", g_menu.size());
}

// ---- painting the built-in controls
static uint32_t g_ctl_font = 0;
static void fill_solid(Dc* d, Rc r, uint32_t rgb) { Brush b; b.color = rgb; fill_rect_rop(d, r, &b, 0xF0); }
static void edge3d(Dc* d, Rc r, bool sunken) {
    uint32_t lt = sunken ? 0x808080 : 0xFFFFFF, rb = sunken ? 0xFFFFFF : 0x000000, rb2 = 0x808080;
    fill_solid(d, {r.l, r.t, r.r - 1, r.t + 1}, lt);
    fill_solid(d, {r.l, r.t, r.l + 1, r.b - 1}, lt);
    fill_solid(d, {r.l, r.b - 1, r.r, r.b}, rb);
    fill_solid(d, {r.r - 1, r.t, r.r, r.b}, rb);
    if (!sunken) {
        fill_solid(d, {r.l + 1, r.b - 2, r.r - 1, r.b - 1}, rb2);
        fill_solid(d, {r.r - 2, r.t + 1, r.r - 1, r.b - 1}, rb2);
    }
}
static void arrow(Dc* d, Rc r, bool up) {
    int cx = (r.l + r.r) / 2, cy = (r.t + r.b) / 2;
    for (int i = 0; i < 4; ++i) {
        int y = up ? cy - 2 + i : cy + 1 - i;
        fill_solid(d, {cx - i, y, cx + i + 1, y + 1}, 0x000000);
    }
}
static void sb_geom(const Win& w, Rc& up, Rc& down, Rc& thumb) {
    bool vert = (w.style & 1) != 0;   // SBS_VERT
    int len = vert ? w.h : w.w, th = vert ? w.w : w.h;
    int a = std::min(th, len / 2);
    if (vert) { up = {0, 0, w.w, a}; down = {0, w.h - a, w.w, w.h}; }
    else { up = {0, 0, a, w.h}; down = {w.w - a, 0, w.w, w.h}; }
    int track = len - 2 * a, tlen = std::max(8, std::min(track, th));
    int range = w.sb_max - w.sb_min;
    int pos = w.sb_drag ? w.sb_trackpos : w.sb_pos;
    int off = range > 0 ? (int)((int64_t)(track - tlen) * (pos - w.sb_min) / range) : 0;
    if (vert) thumb = {0, a + off, w.w, a + off + tlen};
    else thumb = {a + off, 0, a + off + tlen, w.h};
}
static void draw_control(uint32_t h, Dc* d) {
    Win* w = win(h);
    if (!w) return;
    Rc r{0, 0, w->w, w->h};
    if (w->ctl == C_SCROLL) {
        fill_solid(d, r, 0xDFDFDF);
        Rc up, down, th;
        sb_geom(*w, up, down, th);
        bool vert = w->style & 1;
        fill_solid(d, up, 0xC0C0C0); edge3d(d, up, false); if (vert) arrow(d, up, true); else arrow(d, up, true);
        fill_solid(d, down, 0xC0C0C0); edge3d(d, down, false); arrow(d, down, false);
        if (w->sb_max > w->sb_min) { fill_solid(d, th, 0xC0C0C0); edge3d(d, th, false); }
        return;
    }
    // the parent may colour static controls and dialog text (WM_CTLCOLORSTATIC / BTN)
    uint32_t parent = w->parent;
    uint32_t hb = 0;
    uint32_t dch = 0;
    for (auto& [k, o] : g_objs) if (o.kind == K_DC && o.dc == d) { dch = k; break; }
    if (parent && dch) hb = send(parent, w->ctl == C_BUTTON ? 0x0135 : 0x0138, dch, h);
    Obj* bo = hb ? obj(hb, K_BRUSH) : nullptr;
    uint32_t face = sys_color(15);
    if (!bo && hb && hb <= 31) face = sys_color((int)hb - 1);
    if (w->font) d->font = w->font; else if (!d->font || d->font == g_stock[13]) d->font = g_ctl_font;
    d->bkmode = 1;
    if (w->ctl == C_BUTTON) {
        int type = w->style & 15;
        if (type == 2 || type == 3 || type == 5 || type == 6 || type == 4 || type == 9) {   // check boxes, radio buttons, group boxes
            if (bo) fill_rect_rop(d, r, &bo->brush, 0xF0); else fill_solid(d, r, face);
            Rc box{0, (w->h - 13) / 2, 13, (w->h - 13) / 2 + 13};
            if (type != 7) {
                fill_solid(d, box, 0xFFFFFF); edge3d(d, box, true);
                if (w->checked) fill_solid(d, {box.l + 3, box.t + 3, box.r - 3, box.b - 3}, 0x000000);
            }
            d->text = 0;
            draw_text(d, w->text, {18, 0, w->w, w->h}, 0x24, nullptr);
            return;
        }
        fill_solid(d, r, 0xC0C0C0);
        if (w->pressed) { edge3d(d, r, true); }
        else {
            edge3d(d, r, false);
            if (type == 1) { fill_solid(d, {0, 0, w->w, 1}, 0); fill_solid(d, {0, 0, 1, w->h}, 0); fill_solid(d, {0, w->h - 1, w->w, w->h}, 0); fill_solid(d, {w->w - 1, 0, w->w, w->h}, 0); }
        }
        d->text = enabled(h) ? 0x000000 : 0x808080;
        Rc tr = r;
        if (w->pressed) tr = tr.off(1, 1);
        draw_text(d, w->text, tr, 0x25, nullptr);   // centred on one line
        return;
    }
    if (w->ctl == C_STATIC) {
        if (bo) fill_rect_rop(d, r, &bo->brush, 0xF0);
        else if (!hb) fill_solid(d, r, face);
        if (!hb) d->text = 0;
        int ss = w->style & 31;
        if (ss <= 2) draw_text(d, w->text, r, (ss == 1 ? 1u : ss == 2 ? 2u : 0u) | 0x10, nullptr);
        else if (ss == 0xB || ss == 0xC) draw_text(d, w->text, r, 0x20, nullptr);
        return;
    }
    if (w->ctl == C_MCI) {   // its video's frame, scaled to fill it (black with none)
        Movie* m = movie_of(w->hwnd);
        Target t;
        if (!m || m->rgb.empty() || r.empty() || !dc_target(d, t)) { fill_solid(d, r, 0); return; }
        Rc a = r.off(t.ox + d->vx, t.oy + d->vy);
        int rw = a.r - a.l, rh = a.b - a.t;
        for (const Rc& v : t.vis) {
            Rc b = a & v;
            for (int y = b.t; y < b.b; ++y) {
                const uint8_t* row = &m->rgb[(size_t)((y - a.t) * m->h / rh) * m->w * 3];
                for (int x = b.l; x < b.r; ++x) {
                    const uint8_t* q = row + (size_t)((x - a.l) * m->w / rw) * 3;
                    px_set(*t.b, x, y, (uint32_t)q[0] << 16 | (uint32_t)q[1] << 8 | q[2]);
                }
            }
        }
        if (d->kind == 1) win_drawn(d->hwnd);
        return;
    }
    if (w->ctl == C_EDIT) {
        fill_solid(d, r, 0xFFFFFF); edge3d(d, r, true);
        d->text = 0;
        if (w->style & 4) {   // ES_MULTILINE: wrapped, scrolled by sb_pos pixels (dragged or the wheel)
            Rc calc{3, 3, w->w - 3, 3};
            draw_text(d, w->text, calc, 0x10 | 0x400, &calc);   // DT_WORDBREAK | DT_CALCRECT
            int most = std::max(0, (calc.b - calc.t) - (w->h - 6));
            w->sb_pos = std::max(0, std::min(w->sb_pos, most));
            draw_text(d, w->text, {3, 3 - w->sb_pos, w->w - 3, 3 - w->sb_pos + (calc.b - calc.t) + 4}, 0x10, nullptr);
        } else {
            std::string shown = (w->style & 0x20) ? std::string(w->text.size(), '*') : w->text;   // ES_PASSWORD
            if (g_focus == w->hwnd && !(w->style & 0x800)) shown += '|';                         // the caret
            draw_text(d, shown, {3, 0, w->w - 3, w->h}, 0x24, nullptr);
        }
        return;
    }
}

// ================================================================== DCs as handles
static std::unordered_map<uint32_t, Dc*> g_dc_of_win;   // a window's cached DC (GetDC / BeginPaint)
static uint32_t dc_new(Dc* d) {
    Obj o; o.kind = K_DC; o.dc = d;
    d->pen = g_stock[7]; d->brush = g_stock[0]; d->font = g_stock[13];
    return obj_new(std::move(o));
}
static Dc* dch(uint32_t h) { Obj* o = obj(h, K_DC); return o ? o->dc : nullptr; }
static uint32_t win_dc(uint32_t hwnd) {
    Dc* d = new Dc();
    d->kind = 1; d->hwnd = hwnd;
    return dc_new(d);
}
static void dc_free(uint32_t h) {
    Obj* o = obj(h, K_DC);
    if (!o) return;
    delete o->dc;
    g_objs.erase(h);
}

// ================================================================== the screen
static GLuint g_tex = 0, g_prog = 0, g_vbo = 0, g_vao = 0;
static std::vector<uint32_t> g_screen;
static std::chrono::steady_clock::time_point g_last_tick, g_last_full;
static int g_frame = 0;
static void gl_setup() {
    if (g_prog) return;
    kplat::gl_init(g_sw, g_sh);
    auto sh = [](GLenum k, const char* src) {
        GLuint s = glCreateShader(k);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        return s;
    };
    GLuint v = sh(GL_VERTEX_SHADER, "#version 300 es\nlayout(location=0) in vec2 p;\nout vec2 uv;\nuniform vec4 r;\n"
                                    "void main(){ uv = vec2(p.x, 1.0-p.y); gl_Position = vec4(r.xy + p*r.zw, 0.0, 1.0); }\n");
    GLuint f = sh(GL_FRAGMENT_SHADER, "#version 300 es\nprecision mediump float;\nin vec2 uv;\nuniform sampler2D t;\nout vec4 o;\n"
                                      "void main(){ o = vec4(texture(t, uv).bgr, 1.0); }\n");
    g_prog = glCreateProgram();
    glAttachShader(g_prog, v); glAttachShader(g_prog, f);
    glLinkProgram(g_prog);
    float quad[] = {0, 0, 1, 0, 0, 1, 1, 1};
    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    glGenBuffers(1, &g_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glGenTextures(1, &g_tex);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_sw, g_sh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g_screen.assign((size_t)g_sw * g_sh, 0);
}
static void menu_draw();
// DirectDraw's exclusive full screen (rt_ddraw.cpp): when it draws the screen, windows aren't composed
static bool (*g_fullscreen_src)(uint32_t* screen, int w, int h) = nullptr;
static void compose() {
    if (g_fullscreen_src && g_fullscreen_src(g_screen.data(), g_sw, g_sh)) {
        // a message box is still to be seen and answered over a DirectDraw screen
        for (uint32_t h : g_z) {
            Win* w = win(h);
            if (!w || !w->surf || !(w->style & 0x10000000) || h == g_main || w->cls != "#32770") continue;
            Rc r = Rc{w->x, w->y, w->x + w->surf->w, w->y + w->surf->h} & Rc{0, 0, g_sw, g_sh};
            for (int y = r.t; y < r.b; ++y)
                memcpy(&g_screen[(size_t)y * g_sw + r.l], w->surf->row(y - w->y) + 4 * (r.l - w->x), (size_t)(r.r - r.l) * 4);
        }
        if (g_menu_open) menu_draw();
        return;
    }
    std::fill(g_screen.begin(), g_screen.end(), 0);
    for (uint32_t h : g_z) {
        Win* w = win(h);
        if (!w || !w->surf || !(w->style & 0x10000000)) continue;
        Rc r = Rc{w->x, w->y, w->x + w->surf->w, w->y + w->surf->h} & Rc{0, 0, g_sw, g_sh};
        for (int y = r.t; y < r.b; ++y)
            memcpy(&g_screen[(size_t)y * g_sw + r.l], w->surf->row(y - w->y) + 4 * (r.l - w->x), (size_t)(r.r - r.l) * 4);
    }
    if (g_menu_open) menu_draw();
}
static void present_tick(bool force = false) {
    auto now = std::chrono::steady_clock::now();
    if (!force && now - g_last_tick < std::chrono::milliseconds(16)) return;
    g_last_tick = now;
    gl_setup();
    static const bool driven = getenv("KILN_CONTROL") != nullptr;   // (desktop: every frame drawn, for pictures of any of them)
    if (driven || now - g_last_full > std::chrono::milliseconds(500)) { g_screen_dirty = true; g_last_full = now; }
    if (g_screen.size() != (size_t)g_sw * g_sh) {   // the display mode changed (DirectDraw)
        g_screen.assign((size_t)g_sw * g_sh, 0);
        glBindTexture(GL_TEXTURE_2D, g_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_sw, g_sh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        g_screen_dirty = true;
    }
    if (g_screen_dirty) {
        g_screen_dirty = false;
        compose();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        int sw = kplat::surface_width(), sh = kplat::surface_height();
        glViewport(0, 0, sw, sh);
        glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_STENCIL_TEST);
        glColorMask(1, 1, 1, 1);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g_sw, g_sh, GL_RGBA, GL_UNSIGNED_BYTE, g_screen.data());
        float s = std::min((float)sw / g_sw, (float)sh / g_sh);
        float w = g_sw * s / sw * 2, h = g_sh * s / sh * 2;
        glUseProgram(g_prog);
        glUniform4f(glGetUniformLocation(g_prog, "r"), -w / 2, -h / 2, w, h);
        glUniform1i(glGetUniformLocation(g_prog, "t"), 0);
        glBindVertexArray(g_vao);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        kplat::gl_swap();
    }
    cdaudio_poll();
    g_bb_w = g_sw; g_bb_h = g_sh;
    g_presents++;
    kplat::on_frame(g_frame++);
}


// ================================================================== the window menu overlay
static const int MENU_ROW = 26;
static Rc menu_box() {
    int n = (int)g_menu.size();
    int h = std::min(g_sh - 20, n * MENU_ROW + 8);
    int w = 360;
    return {(g_sw - w) / 2, (g_sh - h) / 2, (g_sw - w) / 2 + w, (g_sh - h) / 2 + h};
}
static void menu_draw() {
    static std::shared_ptr<Bmp> sb;
    Rc box = menu_box();
    sb = std::make_shared<Bmp>();
    sb->w = g_sw; sb->h = g_sh; sb->bpp = 32; sb->stride = g_sw * 4; sb->topdown = true;
    // draw straight into the screen buffer through a temporary bitmap view of it
    uint32_t tmp = galloc((uint32_t)(g_sw * g_sh * 4));
    memcpy(KMEM + tmp, g_screen.data(), g_screen.size() * 4);
    sb->bits = tmp;
    Obj o; o.kind = K_BMP; o.bmp = sb;
    uint32_t hb = obj_new(o);
    Dc d; d.kind = 0; d.bmp_h = hb; d.font = 0; d.bkmode = 1;
    // dim the screen behind
    for (int y = 0; y < g_sh; ++y) for (int x = 0; x < g_sw; ++x) { uint32_t v = px_get(*sb, x, y); px_set(*sb, x, y, (v >> 1) & 0x7F7F7F); }
    fill_solid(&d, box, 0xC0C0C0);
    edge3d(&d, box, false);
    Font f; f.height = -15;
    Obj fo; fo.kind = K_FONT; fo.font = f;
    uint32_t hf = obj_new(fo);
    d.font = hf;
    int y = box.t + 4;
    for (int i = 0; i < (int)g_menu.size(); ++i) {
        const MenuItem& it = g_menu[i];
        Rc row{box.l + 4, y, box.r - 4, y + MENU_ROW};
        if (it.sep) fill_solid(&d, {row.l + 8, y + MENU_ROW / 2, row.r - 8, y + MENU_ROW / 2 + 1}, 0x808080);
        else {
            if (i == g_menu_sel && !it.popup) fill_solid(&d, row, 0x000080);
            d.text = it.popup ? 0x000080 : (it.grayed ? 0x808080 : (i == g_menu_sel ? 0xFFFFFF : 0x000000));
            std::string t = it.text;
            size_t tab = t.find('\t');
            std::string key = tab == std::string::npos ? "" : t.substr(tab + 1);
            if (tab != std::string::npos) t = t.substr(0, tab);
            Font bf = f; bf.weight = it.popup ? 700 : 400;
            g_objs[hf].font = bf;
            draw_text(&d, t, {row.l + 10 + 16 * it.depth, row.t, row.r - 8, row.b}, 0x24, nullptr);
            if (!key.empty()) draw_text(&d, key, {row.l, row.t, row.r - 8, row.b}, 0x26, nullptr);
        }
        y += MENU_ROW;
        if (y + MENU_ROW > box.b) break;
    }
    memcpy(g_screen.data(), KMEM + tmp, g_screen.size() * 4);
    g_objs.erase(hb);
    g_objs.erase(hf);
    sb.reset();   // frees tmp
}
static int menu_hit(int x, int y) {
    Rc box = menu_box();
    if (!box.has(x, y)) return -2;
    int i = (y - box.t - 4) / MENU_ROW;
    if (i < 0 || i >= (int)g_menu.size()) return -1;
    return i;
}
static void menu_choose(int i) {
    g_menu_open = false;
    g_screen_dirty = true;
    if (i < 0 || i >= (int)g_menu.size()) return;
    const MenuItem& it = g_menu[i];
    if (it.popup || it.sep || it.grayed) return;
    log("gui: menu %s (%u)", it.text.c_str(), it.id);
    post(g_menu_owner ? g_menu_owner : g_main, 0x0111, it.id, 0);   // WM_COMMAND from a menu
}

// ================================================================== input
static int g_mx = -1, g_my = -1;
static uint32_t g_mb = 0;
static bool g_keys[256];
static uint32_t g_last_click_t = 0, g_last_click_btn = 99;
static int g_last_click_x = 0, g_last_click_y = 0;
static uint32_t tick_ms() { return (uint32_t)(now_seconds() * 1000.0); }
static uint32_t modal_top() {   // the topmost modal dialog, which takes all input
    for (auto it = g_z.rbegin(); it != g_z.rend(); ++it) {
        Win* w = win(*it);
        if (w && w->modal && !w->ended && (w->style & 0x10000000)) return *it;
    }
    return 0;
}
static uint32_t child_at(uint32_t h, int x, int y) {   // x, y in h's client area
    for (;;) {
        uint32_t found = 0;
        int fx = 0, fy = 0;
        for (auto& [ch, cw] : g_wins) {
            if (cw.parent != h || !is_child(cw) || !(cw.style & 0x10000000) || (cw.style & 0x08000000)) continue;
            if (cw.ctl == C_STATIC && !(cw.style & 0x100)) continue;   // static text lets clicks through (SS_NOTIFY aside)
            if (Rc{cw.x, cw.y, cw.x + cw.w, cw.y + cw.h}.has(x, y)) { found = ch; fx = cw.x; fy = cw.y; }
        }
        if (!found) return h;
        h = found; x -= fx; y -= fy;
    }
}
static uint32_t window_at(int x, int y) {
    uint32_t m = modal_top();
    for (auto it = g_z.rbegin(); it != g_z.rend(); ++it) {
        Win* w = win(*it);
        if (!w || !(w->style & 0x10000000)) continue;
        if (!Rc{w->x, w->y, w->x + w->w, w->y + w->h}.has(x, y)) continue;
        if (m && *it != m) return 0;
        if (w->style & 0x08000000) return 0;   // disabled
        return child_at(*it, x - w->x, y - w->y);
    }
    return 0;
}
static uint32_t key_target() {
    if (g_focus && win(g_focus) && visible(g_focus)) {
        uint32_t m = modal_top();
        Win* t = top_of(g_focus);
        if (!m || (t && t->hwnd == m)) return g_focus;
    }
    if (uint32_t m = modal_top()) return m;
    for (auto it = g_z.rbegin(); it != g_z.rend(); ++it) {
        Win* w = win(*it);
        if (w && (w->style & 0x10000000) && !(w->style & 0x08000000)) return *it;
    }
    return g_main;
}
static void key_msg(uint32_t vk, bool down) {
    uint32_t t = key_target();
    if (!t) return;
    post(t, down ? 0x0100 : 0x0101, vk, down ? 1u : 0xC0000001u);
}
static void pump_input() {
    kplat::poll();
    int x, y;
    mouse_cursor(&x, &y);
    uint32_t b = mouse_buttons();
    if (g_menu_open) {
        if (x != g_mx || y != g_my) { int i = menu_hit(x, y); if (i != g_menu_sel) { g_menu_sel = i; g_screen_dirty = true; } }
        if ((b & 1) && !(g_mb & 1)) { int i = menu_hit(x, y); if (i == -2) { g_menu_open = false; g_screen_dirty = true; } else menu_choose(i); }
        g_mx = x; g_my = y; g_mb = b;
    } else {
        uint32_t mk = (b & 1 ? 1u : 0u) | (b & 2 ? 2u : 0u) | (b & 4 ? 0x10u : 0u);
        if (g_keys[0x10]) mk |= 4;
        if (g_keys[0x11]) mk |= 8;
        auto target = [&](uint32_t& h, uint32_t& lp) {
            h = g_capture && win(g_capture) ? g_capture : window_at(x, y);
            int sx, sy, tx, ty;
            origin(h, sx, sy, tx, ty);
            lp = ((uint32_t)((y - sy) & 0xFFFF) << 16) | (uint32_t)((x - sx) & 0xFFFF);
        };
        if (x != g_mx || y != g_my) {
            uint32_t h, lp;
            target(h, lp);
            if (h) {
                send(h, 0x0020, h, 1 | (0x0200u << 16));   // WM_SETCURSOR (HTCLIENT, WM_MOUSEMOVE)
                post(h, 0x0200, mk, lp);
            }
            g_mx = x; g_my = y;
        }
        static const uint32_t down_msg[3] = {0x0201, 0x0204, 0x0207};
        for (int i = 0; i < 3; ++i) {
            if (!(((b ^ g_mb) >> i) & 1)) continue;
            uint32_t h, lp;
            target(h, lp);
            bool down = (b >> i) & 1;
            if (!h) continue;
            uint32_t m = down ? down_msg[i] : down_msg[i] + 1;
            if (down) {
                uint32_t now = tick_ms();
                Win* tw = top_of(h);
                Win* w = win(h);
                bool dbl = w && (w->wc.style & 8) && g_last_click_btn == (uint32_t)i && now - g_last_click_t < 500 &&
                           std::abs(x - g_last_click_x) < 6 && std::abs(y - g_last_click_y) < 6;
                if (dbl) { m = down_msg[i] + 2; g_last_click_btn = 99; }
                else { g_last_click_t = now; g_last_click_btn = (uint32_t)i; g_last_click_x = x; g_last_click_y = y; }
                (void)tw;
            }
            post(h, m, mk, lp);
        }
        g_mb = b;
        if (int wh = mouse_take_wheel_msgs()) {
            uint32_t t = key_target();
            if (t) post(t, 0x020A, mk | ((uint32_t)(int16_t)(wh * 120) << 16), ((uint32_t)(y & 0xFFFF) << 16) | (uint32_t)(x & 0xFFFF));
        }
    }
    // keys (the touch buttons, a keyboard)
    for (int vk = 1; vk < 256; ++vk) {
        bool dn = key_held(vk);
        if (dn == g_keys[vk]) continue;
        g_keys[vk] = dn;
        if ((vk == 0x12 || vk == 0x79) && !g_menu.empty()) {   // Alt / F10: the window menu
            if (dn) { g_menu_open = !g_menu_open; g_menu_sel = -1; g_menu_owner = g_main; g_screen_dirty = true; }
            continue;
        }
        if (g_menu_open && dn) {
            if (vk == 0x1B) { g_menu_open = false; g_screen_dirty = true; }
            else if (vk == 0x26 || vk == 0x28) {
                int n = (int)g_menu.size(), i = g_menu_sel;
                for (int k = 0; k < n; ++k) {
                    i = vk == 0x28 ? (i + 1) % n : (i - 1 + n) % n;
                    if (!g_menu[i].popup && !g_menu[i].sep) break;
                }
                g_menu_sel = i; g_screen_dirty = true;
            } else if (vk == 0x0D) menu_choose(g_menu_sel);
            continue;
        }
        key_msg((uint32_t)vk, dn);
    }
    // typed text (the phone's keyboard)
    for (uint32_t ch; (ch = kplat::text_take()) != 0;) {
        uint32_t t = key_target();
        if (!t) continue;
        // (the key presses carry scan code 0xFF: TranslateMessage leaves them alone, as the character is sent here)
        if (ch & kplat::TEXT_KEY) {
            uint32_t vk = ch & 0xFF;
            post(t, 0x0100, vk, TYPED_LP);
            if (vk == 0x08 || vk == 0x0D || vk == 0x1B) post(t, 0x0102, vk, 1);
            post(t, 0x0101, vk, 0xC0000000u | TYPED_LP);
        } else {
            uint32_t vk = ch >= 'a' && ch <= 'z' ? ch - 32 : (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == ' ' ? ch : 0;
            if (vk) post(t, 0x0100, vk, TYPED_LP);
            post(t, 0x0102, ch < 256 ? ch : '?', 1);
            if (vk) post(t, 0x0101, vk, 0xC0000000u | TYPED_LP);
        }
    }
    if (kplat::quit_requested() && !g_quit) { if (g_main) post(g_main, 0x0010, 0, 0); }
}

// ================================================================== the message loop
static bool match(const QMsg& m, uint32_t h, uint32_t lo, uint32_t hi) {
    if (h && m.hwnd != h) {
        // a window's children count as the window
        bool ok = false;
        for (Win* w = win(m.hwnd); w && is_child(*w); w = win(w->parent)) if (w->parent == h) { ok = true; break; }
        if (!ok) return false;
    }
    if (lo || hi) return m.msg >= lo && m.msg <= hi;
    return true;
}
// the next message: posted / input, then timers, then painting; false if there's none (and !wait)
static bool next_msg(QMsg& out, uint32_t h, uint32_t lo, uint32_t hi, bool remove, bool wait) {
    for (;;) {
        pump_input();
        for (auto it = g_q.begin(); it != g_q.end(); ++it)
            if (match(*it, h, lo, hi)) {
                out = *it;
                if (remove) g_q.erase(it);
                return true;
            }
        if (g_quit && !h) {
            out = {0, 0x0012, g_quit_code, 0};
            return true;
        }
        auto now = std::chrono::steady_clock::now();
        for (auto& t : g_timers)
            if (now >= t.next && (!h || t.hwnd == h)) {
                out = {t.hwnd, 0x0113, t.id, t.proc};
                if (remove) t.next = now + std::chrono::milliseconds(std::max(10u, t.ms));
                return true;
            }
        // WM_PAINT: top-level windows first (bottom to top), then their children
        if (!lo || (lo <= 0x000F && hi >= 0x000F)) {
            std::vector<uint32_t> order;
            std::function<void(uint32_t)> add = [&](uint32_t p) {
                order.push_back(p);
                for (auto& [ch, cw] : g_wins) if (cw.parent == p && is_child(cw)) add(ch);
            };
            for (uint32_t t : g_z) add(t);
            for (uint32_t w : order) {
                Win* ww = win(w);
                if (ww && !ww->dirty.empty() && visible(w) && (!h || w == h)) {
                    out = {w, 0x000F, 0, 0};
                    return true;
                }
            }
        }
        present_tick();
        if (!wait) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}
static void write_msg(uint32_t p, const QMsg& m) {
    wr32(p, m.hwnd); wr32(p + 4, m.msg); wr32(p + 8, m.wp); wr32(p + 12, m.lp);
    wr32(p + 16, tick_ms()); wr32(p + 20, (uint32_t)g_mx); wr32(p + 24, (uint32_t)g_my);
}
static uint32_t dispatch(const QMsg& m) {
    if (m.msg == 0x0113 && m.lp) return call_proc(m.lp, m.hwnd, m.msg, m.wp, tick_ms());
    if (m.msg == 0x000F) {   // WM_PAINT: the update region moves to the paint the window is about to do
        Win* w = win(m.hwnd);
        if (!w) return 0;
        w->painting = w->dirty;
        w->painting_erase = w->erase;
        w->dirty = {};
        w->erase = false;
        uint32_t r = send(m.hwnd, m.msg, m.wp, m.lp);
        if (Win* w2 = win(m.hwnd)) w2->painting = {};
        return r;
    }
    if (m.msg == 0x0012) return 0;
    return send(m.hwnd, m.msg, m.wp, m.lp);
}
static void translate(const QMsg& m) {
    if (m.msg != 0x0100 || (m.lp & 0x00FF0000) == 0x00FF0000) return;
    uint32_t vk = m.wp, ch = 0;
    bool shift = g_keys[0x10], ctrl = g_keys[0x11];
    if (vk >= 'A' && vk <= 'Z') ch = ctrl ? vk - 'A' + 1 : shift ? vk : vk + 32;
    else if (vk >= '0' && vk <= '9') ch = shift ? (uint32_t)")!@#$%^&*("[vk - '0'] : vk;
    else if (vk == 0x20 || vk == 0x0D || vk == 0x08 || vk == 0x1B || vk == 0x09) ch = vk;
    else if (vk >= 0x60 && vk <= 0x69) ch = '0' + vk - 0x60;
    else if (vk == 0xBD) ch = shift ? '_' : '-';
    else if (vk == 0xBB) ch = shift ? '+' : '=';
    else if (vk == 0xBE) ch = shift ? '>' : '.';
    else if (vk == 0xBC) ch = shift ? '<' : ',';
    else if (vk == 0xBF) ch = shift ? '?' : '/';
    else if (vk == 0xBA) ch = shift ? ':' : ';';
    else if (vk == 0xDE) ch = shift ? '"' : '\'';
    if (ch) g_q.push_front({m.hwnd, 0x0102, ch, m.lp});
}
// runs messages until a modal dialog ends (DialogBoxParam, MessageBox, the file picker)
static void modal_loop(uint32_t dlg) {
    while (true) {
        Win* w = win(dlg);
        if (!w || w->ended) return;
        QMsg m;
        next_msg(m, 0, 0, 0, true, true);
        if (m.msg == 0x0012) { g_quit = true; return; }   // WM_QUIT: leave it for the game's own loop
        translate(m);
        dispatch(m);
    }
}

// ================================================================== window creation and destruction
static void z_raise(uint32_t h) {
    auto it = std::find(g_z.begin(), g_z.end(), h);
    if (it == g_z.end()) return;
    g_z.erase(it);
    g_z.push_back(h);
    // windows it owns stay above it
    std::vector<uint32_t> owned;
    for (uint32_t o : g_z) if (Win* w = win(o)) if (w->owner == h) owned.push_back(o);
    for (uint32_t o : owned) z_raise(o);
    g_screen_dirty = true;
}
static CtlKind builtin_kind(const std::string& cls) {
    if (cls == "button") return C_BUTTON;
    if (cls == "static") return C_STATIC;
    if (cls == "scrollbar") return C_SCROLL;
    if (cls == "edit") return C_EDIT;
    if (cls == "mciwndclass") return C_MCI;
    return C_NONE;
}
static void show(uint32_t h, bool on);
static uint32_t make_window(uint32_t exstyle, const std::string& cls_in, const std::string& title, uint32_t style, int x, int y, int cw, int ch,
                            uint32_t parent, uint32_t menu_or_id, uint32_t inst, uint32_t param, uint32_t cls_ptr, uint32_t name_ptr) {
    std::string cls = cls_in;
    for (auto& c2 : cls) c2 = (char)tolower((unsigned char)c2);
    Win w;
    w.hwnd = g_next_hwnd; g_next_hwnd += 4;
    w.cls = cls; w.text = title; w.style = style; w.exstyle = exstyle; w.inst = inst;
    bool child = (style & 0x40000000) != 0;
    if (parent == DESKTOP) parent = 0;
    if (child) { w.parent = parent; w.id = menu_or_id; }
    else { Win* o = parent ? top_of(parent) : nullptr; w.owner = o ? o->hwnd : 0; w.parent = w.owner; }
    auto ci = g_classes.find(cls);
    w.ctl = builtin_kind(cls);
    if (ci != g_classes.end()) { w.wc = ci->second; w.proc = ci->second.proc; w.ctl = C_NONE; }
    else if (w.ctl != C_NONE) w.proc = g_proc_ctl;
    else if (cls == "#32770") { w.proc = g_proc_dlg; w.ctl = C_DIALOG; }
    else { log("gui: CreateWindow of an unknown class %s", cls.c_str()); return 0; }
    const int32_t CW = (int32_t)0x80000000;
    w.x = x == CW ? 0 : x; w.y = y == CW ? 0 : y;
    w.w = cw == CW ? (child ? 100 : g_sw) : std::max(0, cw);
    w.h = ch == CW ? (child ? 100 : g_sh) : std::max(0, ch);
    if (w.ctl == C_SCROLL && (style & 1)) w.sb_max = 100;
    uint32_t h = w.hwnd;
    g_wins[h] = w;
    Win* pw = win(h);
    if (!child) {
        g_z.push_back(h);
        if (pw->owner) z_raise(pw->owner), z_raise(h);
        surf_fit(*pw);
        if (!menu_or_id && pw->wc.menu && !g_main) menu_load(inst, pw->wc.menu);
    }
    log("gui: CreateWindow(%s, \"%s\", style %08X, %d,%d %dx%d, parent %X) -> %08X", cls.c_str(), title.substr(0, 40).c_str(), style, pw->x, pw->y, pw->w, pw->h, parent, h);
    if (pw->proc != g_proc_ctl) {
        uint32_t cs = galloc(48, true);
        wr32(cs + 0, param); wr32(cs + 4, inst); wr32(cs + 8, menu_or_id); wr32(cs + 12, parent);
        wr32(cs + 16, (uint32_t)pw->h); wr32(cs + 20, (uint32_t)pw->w); wr32(cs + 24, (uint32_t)pw->y); wr32(cs + 28, (uint32_t)pw->x);
        wr32(cs + 32, style); wr32(cs + 36, name_ptr); wr32(cs + 40, cls_ptr); wr32(cs + 44, exstyle);
        if (!send(h, 0x0081, 0, cs)) {   // WM_NCCREATE
            log("gui:   WM_NCCREATE refused");
            g_wins.erase(h);
            g_z.erase(std::remove(g_z.begin(), g_z.end(), h), g_z.end());
            gfree(cs);
            return 0;
        }
        if (send(h, 0x0001, 0, cs) == 0xFFFFFFFFu) {   // WM_CREATE
            log("gui:   WM_CREATE refused");
            g_wins.erase(h);
            g_z.erase(std::remove(g_z.begin(), g_z.end(), h), g_z.end());
            gfree(cs);
            return 0;
        }
        gfree(cs);
        if (Win* w2 = win(h)) {
            send(h, 0x0005, 0, ((uint32_t)(uint16_t)w2->h << 16) | (uint16_t)w2->w);   // WM_SIZE
            if (Win* w3 = win(h)) send(h, 0x0003, 0, ((uint32_t)(uint16_t)w3->y << 16) | (uint16_t)w3->x);   // WM_MOVE
        }
    }
    if (!win(h)) return 0;
    if (!child && !g_main && !win(h)->dialog && !(style & 0x80000000 && win(h)->owner)) g_main = h;
    if (style & 0x10000000) { win(h)->style &= ~0x10000000u; show(h, true); }
    return h;
}
static void destroy(uint32_t h) {
    Win* w = win(h);
    if (!w) return;
    static std::set<uint32_t> busy;
    if (busy.count(h)) return;
    busy.insert(h);
    bool child = is_child(*w);
    uint32_t parent = w->parent;
    Rc old{w->x, w->y, w->x + w->w, w->y + w->h};
    // owned windows, then this one, then its children
    std::vector<uint32_t> owned, kids;
    for (auto& [k, v] : g_wins) { if (!is_child(v) && v.owner == h && k != h) owned.push_back(k); if (is_child(v) && v.parent == h) kids.push_back(k); }
    for (uint32_t o : owned) destroy(o);
    send(h, 0x0002, 0, 0);   // WM_DESTROY
    for (uint32_t k : kids) destroy(k);
    send(h, 0x0082, 0, 0);   // WM_NCDESTROY
    g_wins.erase(h);
    g_z.erase(std::remove(g_z.begin(), g_z.end(), h), g_z.end());
    g_timers.erase(std::remove_if(g_timers.begin(), g_timers.end(), [&](const Timer& t) { return t.hwnd == h; }), g_timers.end());
    g_q.erase(std::remove_if(g_q.begin(), g_q.end(), [&](const QMsg& m) { return m.hwnd == h; }), g_q.end());
    if (g_focus == h) g_focus = 0;
    if (g_capture == h) g_capture = 0;
    if (g_main == h) g_main = 0;
    if (child && parent) invalidate(parent, &old, true);
    g_screen_dirty = true;
    busy.erase(h);
}
static void show(uint32_t h, bool on) {
    Win* w = win(h);
    if (!w) return;
    bool was = (w->style & 0x10000000) != 0;
    if (on == was) return;
    if (on) w->style |= 0x10000000; else w->style &= ~0x10000000u;
    send(h, 0x0018, on ? 1 : 0, 0);   // WM_SHOWWINDOW
    if ((w = win(h)) == nullptr) return;
    if (on) {
        invalidate(h, nullptr, true);
        if (!is_child(*w)) z_raise(h);
    } else if (is_child(*w) && w->parent) {
        Rc old{w->x, w->y, w->x + w->w, w->y + w->h};
        invalidate(w->parent, &old, true);
    }
    g_screen_dirty = true;
}
static void move(uint32_t h, int x, int y, int cw, int ch, bool size, bool pos, bool repaint) {
    Win* w = win(h);
    if (!w) return;
    Rc old{w->x, w->y, w->x + w->w, w->y + w->h};
    bool moved = pos && (x != w->x || y != w->y), sized = size && (cw != w->w || ch != w->h);
    if (pos) { w->x = x; w->y = y; }
    if (size) { w->w = std::max(0, cw); w->h = std::max(0, ch); }
    surf_fit(*w);
    if (is_child(*w) && w->parent && (moved || sized)) invalidate(w->parent, &old, true);
    if (sized && w) send(h, 0x0005, 0, ((uint32_t)(uint16_t)w->h << 16) | (uint16_t)w->w);
    if ((w = win(h)) == nullptr) return;
    if (moved) send(h, 0x0003, 0, ((uint32_t)(uint16_t)w->y << 16) | (uint16_t)w->x);
    if ((repaint || sized) && win(h)) invalidate(h, nullptr, true);
    g_screen_dirty = true;
}

// ================================================================== dialog boxes
static int g_dbu_x = 8, g_dbu_y = 16;   // dialog base units of the system font (the inverse of what the game expects)
struct DlgItem { uint32_t style, exstyle, id; int x, y, cx, cy; std::string cls, text; uint32_t cls_ord = 0, extra = 0; };
static uint32_t sz_or_ord(uint32_t& o, std::string& s, uint32_t& ord) {
    uint16_t v = rd16(o);
    s.clear(); ord = 0;
    if (v == 0) { o += 2; return 0; }
    if (v == 0xFFFF) { ord = rd16(o + 2); o += 4; return 1; }
    for (uint16_t ch; (ch = rd16(o)) != 0; o += 2) s += (char)(ch < 256 ? ch : '?');
    o += 2;
    return 2;
}
static uint32_t create_dialog(uint32_t inst, uint32_t tmpl, uint32_t owner, uint32_t proc, uint32_t param, bool modal) {
    uint32_t o = tmpl;
    bool ex = rd16(o) == 1 && rd16(o + 2) == 0xFFFF;
    uint32_t style, exstyle;
    int n, x, y, cx, cy;
    if (ex) { exstyle = rd32(o + 8); style = rd32(o + 12); n = rd16(o + 16); x = (int16_t)rd16(o + 18); y = (int16_t)rd16(o + 20); cx = (int16_t)rd16(o + 22); cy = (int16_t)rd16(o + 24); o += 26; }
    else { style = rd32(o); exstyle = rd32(o + 4); n = rd16(o + 8); x = (int16_t)rd16(o + 10); y = (int16_t)rd16(o + 12); cx = (int16_t)rd16(o + 14); cy = (int16_t)rd16(o + 16); o += 18; }
    std::string menu, cls, title, face;
    uint32_t ord;
    sz_or_ord(o, menu, ord);
    sz_or_ord(o, cls, ord);
    if (ord) cls = "#" + std::to_string(ord);
    sz_or_ord(o, title, ord);
    int bux = g_dbu_x, buy = g_dbu_y;
    if (style & 0x40) {   // DS_SETFONT: the font's base units
        int pt = rd16(o); o += 2;
        if (ex) o += 4;
        sz_or_ord(o, face, ord);
        Font f; f.height = -(pt * 96 + 36) / 72;
        FontFace* ff = face_for(f);
        const char* az = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
        bux = (text_width(ff, az, 52) / 26 + 1) / 2;
        buy = text_height(ff);
    }
    auto px = [&](int v, bool horz) { return horz ? v * bux / 4 : v * buy / 8; };
    std::vector<DlgItem> items;
    for (int i = 0; i < n; ++i) {
        o = (o + 3) & ~3u;
        DlgItem it;
        if (ex) { it.exstyle = rd32(o + 4); it.style = rd32(o + 8); it.x = (int16_t)rd16(o + 12); it.y = (int16_t)rd16(o + 14); it.cx = (int16_t)rd16(o + 16); it.cy = (int16_t)rd16(o + 18); it.id = rd32(o + 20); o += 24; }
        else { it.style = rd32(o); it.exstyle = rd32(o + 4); it.x = (int16_t)rd16(o + 8); it.y = (int16_t)rd16(o + 10); it.cx = (int16_t)rd16(o + 12); it.cy = (int16_t)rd16(o + 14); it.id = rd16(o + 16); o += 18; }
        sz_or_ord(o, it.cls, it.cls_ord);
        uint32_t tord;
        sz_or_ord(o, it.text, tord);
        if (tord) it.text = "#" + std::to_string(tord);
        uint16_t extra = rd16(o); o += 2;
        it.extra = extra ? o : 0;
        o += extra;
        if (it.cls_ord) {
            static const char* names[] = {"button", "edit", "static", "listbox", "scrollbar", "combobox"};
            it.cls = it.cls_ord >= 0x80 && it.cls_ord <= 0x85 ? names[it.cls_ord - 0x80] : "static";
        }
        items.push_back(it);
    }
    // the dialog: relative to its owner's client area (or centred, DS_CENTER)
    Win* ow = owner ? top_of(owner) : nullptr;
    int dx = px(x, true), dy = px(y, false), dw = px(cx, true), dh = px(cy, false);
    if (style & 0x0800) { dx = (g_sw - dw) / 2; dy = (g_sh - dh) / 2; }
    else if (ow && !(style & 0x40000000)) { dx += ow->x; dy += ow->y; }
    uint32_t vis = style & 0x10000000;
    uint32_t h = make_window(exstyle, cls.empty() ? "#32770" : cls, title, (style & ~0x10000000u) | (style & 0x40000000 ? 0 : 0), dx, dy, dw, dh,
                             owner, 0, inst, param, 0, 0);
    Win* w = win(h);
    if (!w) return 0;
    w->dialog = true; w->modal = modal; w->dlgproc = proc;
    if (cls.empty()) { w->proc = g_proc_dlg; w->ctl = C_DIALOG; }
    if (face.size()) {
        Font f; f.height = -((int)8 * 96 + 36) / 72; f.face = face;
        Obj fo; fo.kind = K_FONT; fo.font = f;
        w->font = obj_new(fo);
    }
    uint32_t first_tab = 0;
    for (auto& it : items) {
        uint32_t ch = make_window(it.exstyle, it.cls, it.text, it.style | 0x40000000, px(it.x, true), px(it.y, false), px(it.cx, true), px(it.cy, false),
                                  h, it.id, inst, it.extra, 0, 0);
        if (Win* cw = win(ch)) {
            if (w && win(h) && win(h)->font) cw->font = win(h)->font;
            if (!first_tab && (it.style & 0x00010000) && !(it.style & 0x08000000)) first_tab = ch;
            if (cw->ctl == C_BUTTON && (it.style & 15) == 1) win(h)->longs[-100] = it.id;   // the default button
        }
    }
    if (!win(h)) return 0;
    uint32_t r = call_proc(proc, h, 0x0110, first_tab, param);   // WM_INITDIALOG
    if (r && first_tab && win(first_tab)) g_focus = first_tab;
    if (win(h) && (vis || modal) && !win(h)->ended) show(h, true);
    return h;
}
static uint32_t dialog_box(uint32_t inst, uint32_t tmpl, uint32_t owner, uint32_t proc, uint32_t param) {
    Win* ow = owner ? top_of(owner) : nullptr;
    uint32_t owner_top = ow ? ow->hwnd : 0;
    bool owner_was_enabled = owner_top && enabled(owner_top);
    uint32_t h = create_dialog(inst, tmpl, owner, proc, param, true);
    if (!h) return 0xFFFFFFFFu;
    if (owner_was_enabled) win(owner_top)->style |= 0x08000000;
    uint32_t saved_focus = g_focus;
    modal_loop(h);
    uint32_t result = win(h) ? win(h)->result : 0;
    if (owner_was_enabled && win(owner_top)) win(owner_top)->style &= ~0x08000000u;
    destroy(h);
    g_focus = saved_focus && win(saved_focus) ? saved_focus : 0;
    return result;
}
static uint32_t dialog_template(uint32_t inst, uint32_t name) {
    uint32_t size = 0;
    uint32_t r = resource_find(inst, name, 5);
    return r ? resource_data(inst, r, &size) : 0;
}

// ================================================================== built-in window procedures
static uint32_t begin_paint(uint32_t h, uint32_t ps);
static void end_paint(uint32_t h, uint32_t ps);
static uint32_t def_proc(uint32_t h, uint32_t m, uint32_t wp, uint32_t lp) {
    Win* w = win(h);
    switch (m) {
    case 0x0081:   // WM_NCCREATE: the title
        if (w && lp && rd32(lp + 36) >= 0x10000) set_text(w, gstr(rd32(lp + 36)));
        return 1;
    case 0x0010: destroy(h); return 0;    // WM_CLOSE
    case 0x0014: {                        // WM_ERASEBKGND: the class's brush
        if (!w) return 0;
        uint32_t br = w->dialog ? 16 : w->wc.brush;
        if (!br) return 0;
        Dc* d = dch(wp);
        if (!d) return 0;
        Brush b;
        Obj* bo = br > 31 ? obj(br, K_BRUSH) : nullptr;
        if (bo) b = bo->brush; else b.color = sys_color((int)br - 1);
        Rc r = w->painting.empty() ? Rc{0, 0, w->w, w->h} : w->painting;
        fill_rect_rop(d, r, &b, 0xF0);
        return 1;
    }
    case 0x000F: {                        // WM_PAINT
        uint32_t ps = galloc(64, true);
        begin_paint(h, ps);
        end_paint(h, ps);
        gfree(ps);
        return 0;
    }
    case 0x000C: if (w && lp) { set_text(w, gstr(lp)); if (w->ctl != C_NONE) invalidate(h, nullptr, true); } return 1;   // WM_SETTEXT
    case 0x000D: {                        // WM_GETTEXT
        if (!w || !wp) return 0;
        std::string t = w->text.substr(0, wp - 1);
        gputs(lp, t);
        return (uint32_t)t.size();
    }
    case 0x000E: return w ? (uint32_t)w->text.size() : 0;   // WM_GETTEXTLENGTH
    case 0x0084: return 1;                // WM_NCHITTEST: the client area
    case 0x0021: return 1;                // WM_MOUSEACTIVATE
    case 0x0112: if ((wp & 0xFFF0) == 0xF060) post(h, 0x0010, 0, 0); return 0;   // WM_SYSCOMMAND SC_CLOSE
    case 0x0020:                          // WM_SETCURSOR: ask the parent first
        if (w && is_child(*w) && w->parent) return send(w->parent, m, wp, lp);
        return 0;
    }
    return 0;
}
static uint32_t dlg_proc(uint32_t h, uint32_t m, uint32_t wp, uint32_t lp) {
    Win* w = win(h);
    if (!w) return 0;
    uint32_t dp = w->dlgproc;
    uint32_t r = dp ? call_proc(dp, h, m, wp, lp) : 0;
    if ((w = win(h)) == nullptr) return r;
    if (r) {
        if ((m >= 0x0132 && m <= 0x0138) || m == 0x0110 || m == 0x0039 || m == 0x002E || m == 0x002F || m == 0x0037) return r;
        return w->msgresult;
    }
    switch (m) {
    case 0x0010: post(h, 0x0111, 2, 0); return 0;   // WM_CLOSE: IDCANCEL
    case 0x0014: return def_proc(h, m, wp, lp);
    case 0x0002: case 0x0082: return 0;
    case 0x0100:   // WM_KEYDOWN: Enter is the default button, Esc IDCANCEL (what IsDialogMessage would do)
        if (wp == 0x0D) { uint32_t id = w->longs.count(-100) ? w->longs[-100] : 1; post(h, 0x0111, id, 0); return 0; }
        if (wp == 0x1B) { post(h, 0x0111, 2, 0); return 0; }
        return 0;
    }
    return def_proc(h, m, wp, lp);
}
static uint32_t ctl_proc(uint32_t h, uint32_t m, uint32_t wp, uint32_t lp) {
    Win* w = win(h);
    if (!w) return 0;
    int x = (int16_t)(lp & 0xFFFF), y = (int16_t)(lp >> 16);
    if (w->ctl == C_MCI) {   // an MCIWnd video window: an MPEG-1 file plays (Movie); anything else is stopped at once
        auto put = [&](const char* t) { if (lp && wp) { std::string v = t; if (v.size() >= wp) v.resize(wp - 1); gputs(lp, v); } };
        uint32_t flags = w->longs.count(-300) ? (uint32_t)w->longs[-300] : 0;
        Movie* mv = movie_of(h);
        uint32_t parent = w->parent;
        auto notify = [&](uint32_t mode) { if (parent && (flags & 0x0100)) post(parent, 0x04C8, h, mode); };   // MCIWNDM_NOTIFYMODE
        auto stop_timer = [&] {
            g_timers.erase(std::remove_if(g_timers.begin(), g_timers.end(), [&](const Timer& t) { return t.hwnd == h && t.id == k_movie_timer; }), g_timers.end());
        };
        bool playing = mv && mv->playing;
        switch (m) {
        case 0x0464: return 0x4000u + h % 0x1000;                      // MCIWNDM_GETDEVICEID: its own device
        case 0x0480: put(""); return 0;                                 // MCIWNDM_GETERRORA
        case 0x046A: put(playing ? "playing" : "stopped"); return playing ? 526 : 525;   // MCIWNDM_GETMODEA
        case 0x0466: return mv ? (uint32_t)(plm_get_time(mv->plm) * 1000) : 0;   // MCIWNDM_GETPOSITION (ms)
        case 0x0468: case 0x0469: return mv ? (uint32_t)(mv->length * 1000) : 0; // GETLENGTH, GETEND
        case 0x0467: return 0;                                                   // GETSTART
        case 0x0499: case 0x047C:   // MCIWNDM_OPENA (wp flags, lp file), MCIWNDM_OPEN... a new file
            stop_timer();
            if (lp) movie_open(h, gstr(lp));
            invalidate(h, nullptr, false);
            return 0;
        case 0x0806:                // MCI_PLAY
            if (mv && !mv->ended) {
                mv->playing = true;
                mv->last = std::chrono::steady_clock::now();
                stop_timer();
                g_timers.push_back({h, k_movie_timer, 15, 0, mv->last + std::chrono::milliseconds(15)});
                notify(526);   // MCI_MODE_PLAY
            } else notify(525);
            return 0;
        case 0x0808: case 0x0809:   // MCI_STOP, MCI_PAUSE
            if (mv) mv->playing = false;
            stop_timer();
            notify(525);
            return 0;
        case 0x0807:                // MCI_SEEK: to the start (MCIWndHome; positions in between go there too) or the end
            if (mv) { if (lp != 0xFFFFFFFEu) { plm_rewind(mv->plm); mv->ended = false; } else { mv->ended = true; mv->playing = false; stop_timer(); } }   // MCIWND_END: -2
            return 0;
        case 0x0804:                // MCI_CLOSE
            stop_timer();
            g_movies.erase(h);
            return 0;
        case 0x0002:                // WM_DESTROY
            g_movies.erase(h);
            break;
        case 0x0113:                // WM_TIMER: the next frames, by the time that has passed
            if (wp == k_movie_timer && mv && mv->playing) {
                auto now = std::chrono::steady_clock::now();
                double dt = std::min(0.25, std::chrono::duration<double>(now - mv->last).count());
                mv->last = now;
                plm_decode(mv->plm, dt);
                // drawn straight into the window, as a video driver does (games subclass the window and paint it
                // themselves, expecting the video over it)
                if (visible(h)) {
                    uint32_t dh = win_dc(h);
                    if (Obj* o = obj(dh, K_DC)) draw_control(h, o->dc);
                    dc_free(dh);
                }
                if (plm_has_ended(mv->plm)) {
                    mv->playing = false;
                    mv->ended = true;
                    stop_timer();
                    notify(525);
                    if (mv->mci_cb) { post(mv->mci_cb, 0x03B9, 1, 0x4000u + h % 0x1000); mv->mci_cb = 0; }   // MCI_NOTIFY_SUCCESSFUL
                }
            }
            return 0;
        case 0x000F: case 0x0014: break;
        default: if (m >= 0x0400 && m < 0x0500) return 0; if (m >= 0x0800 && m < 0x0900) return 0; break;
        }
    }
    if (w->ctl == C_EDIT && !(w->style & 0x800)) {   // an edit box: focus on a click, typed characters
        if (m == 0x0201 && g_focus != h) {
            uint32_t old = g_focus;
            g_focus = h;
            if (old && win(old)) invalidate(old, nullptr, false);
            invalidate(h, nullptr, false);
            if (w->parent) post(w->parent, 0x0111, (0x0100u << 16) | (w->id & 0xFFFF), h);   // EN_SETFOCUS
        }
        if (m == 0x00C5) { w->longs[-200] = (int32_t)(wp ? wp : 0x7FFFFFFE); return 0; }   // EM_LIMITTEXT
        if (m == 0x0102) {   // WM_CHAR
            std::string before = w->text;
            if (wp == 8) { if (!w->text.empty()) w->text.pop_back(); }
            else if (wp == 0x0D && (w->style & 4)) w->text += "\r\n";
            else if (wp >= 32 && wp < 256) {
                uint32_t limit = w->longs.count(-200) ? (uint32_t)w->longs[-200] : 0x7FFFFFFE;
                if (w->text.size() < limit) {
                    char ch = (char)wp;
                    if (w->style & 0x8) ch = (char)toupper((unsigned char)ch);        // ES_UPPERCASE
                    else if (w->style & 0x10) ch = (char)tolower((unsigned char)ch);  // ES_LOWERCASE
                    if (!(w->style & 0x2000) || isdigit((unsigned char)ch)) w->text += ch;   // ES_NUMBER
                }
            }
            if (w->text != before) {
                invalidate(h, nullptr, false);
                if (w->parent) post(w->parent, 0x0111, (0x0300u << 16) | (w->id & 0xFFFF), h);   // EN_CHANGE
            }
            return 0;
        }
    }
    if (w->ctl == C_EDIT && (w->style & 4)) {   // a multi-line box: dragged or wheeled to scroll
        if (m == 0x0201) { w->sb_drag = 2; w->sb_grab = y; w->sb_trackpos = w->sb_pos; g_capture = h; return 0; }
        if (m == 0x0200 && w->sb_drag == 2) { w->sb_pos = w->sb_trackpos - (y - w->sb_grab); invalidate(h, nullptr, false); return 0; }
        if (m == 0x0202 && w->sb_drag == 2) { w->sb_drag = 0; if (g_capture == h) g_capture = 0; return 0; }
        if (m == 0x020A) { w->sb_pos -= (int16_t)(wp >> 16) / 120 * 42; invalidate(h, nullptr, false); return 0; }
    }
    switch (m) {
    case 0x000F: {
        uint32_t ps = galloc(64, true);
        uint32_t hdc = begin_paint(h, ps);
        if (Dc* d = dch(hdc)) draw_control(h, d);
        end_paint(h, ps);
        gfree(ps);
        return 0;
    }
    case 0x0014: return 1;
    case 0x0201: case 0x0203:   // WM_LBUTTONDOWN / DBLCLK
        if (w->ctl == C_BUTTON) { w->pressed = true; g_capture = h; invalidate(h, nullptr, false); }
        else if (w->ctl == C_SCROLL) {
            Rc up, down, th;
            sb_geom(*w, up, down, th);
            bool vert = w->style & 1;
            uint32_t msg = vert ? 0x0115 : 0x0114;
            int code = -1;
            if (up.has(x, y)) code = 0;
            else if (down.has(x, y)) code = 1;
            else if (th.has(x, y)) { w->sb_drag = 1; w->sb_trackpos = w->sb_pos; w->sb_grab = vert ? y - th.t : x - th.l; g_capture = h; }
            else code = (vert ? y < th.t : x < th.l) ? 2 : 3;
            if (code >= 0 && w->parent) { send(w->parent, msg, (uint32_t)code, h); send(w->parent, msg, 8, h); }
        }
        return 0;
    case 0x0200:   // WM_MOUSEMOVE
        if (w->ctl == C_BUTTON && g_capture == h) {
            bool in = Rc{0, 0, w->w, w->h}.has(x, y);
            if (in != w->pressed) { w->pressed = in; invalidate(h, nullptr, false); }
        } else if (w->ctl == C_SCROLL && w->sb_drag) {
            Rc up, down, th;
            sb_geom(*w, up, down, th);
            bool vert = w->style & 1;
            int len = vert ? w->h : w->w, a = vert ? up.b : up.r, tlen = vert ? th.b - th.t : th.r - th.l;
            int track = len - 2 * a - tlen;
            int p = (vert ? y : x) - w->sb_grab - a;
            int range = w->sb_max - w->sb_min;
            int pos = track > 0 ? w->sb_min + (int)((int64_t)std::max(0, std::min(track, p)) * range / track) : w->sb_min;
            if (pos != w->sb_trackpos) {
                w->sb_trackpos = pos;
                invalidate(h, nullptr, false);
                if (w->parent) send(w->parent, vert ? 0x0115 : 0x0114, 5 | ((uint32_t)(uint16_t)pos << 16), h);   // SB_THUMBTRACK
            }
        }
        return 0;
    case 0x0202:   // WM_LBUTTONUP
        if (w->ctl == C_BUTTON && g_capture == h) {
            g_capture = 0;
            bool click = w->pressed;
            w->pressed = false;
            invalidate(h, nullptr, false);
            if (click) {
                int type = w->style & 15;
                if (type == 3) w->checked = !w->checked;                    // BS_AUTOCHECKBOX
                if (type == 9 && w->parent) {                                 // BS_AUTORADIOBUTTON
                    for (auto& [k, v] : g_wins) if (v.parent == w->parent && v.ctl == C_BUTTON && (v.style & 15) == 9 && v.checked) { v.checked = false; invalidate(k, nullptr, false); }
                    if (Win* w2 = win(h)) w2->checked = true;
                }
                if (Win* w2 = win(h)) if (w2->parent) post(w2->parent, 0x0111, w2->id & 0xFFFF, h);   // BN_CLICKED
            }
        } else if (w->ctl == C_SCROLL && w->sb_drag) {
            g_capture = 0;
            w->sb_drag = 0;
            bool vert = w->style & 1;
            if (w->parent) {
                send(w->parent, vert ? 0x0115 : 0x0114, 4 | ((uint32_t)(uint16_t)w->sb_trackpos << 16), h);   // SB_THUMBPOSITION
                send(w->parent, vert ? 0x0115 : 0x0114, 8, h);
            }
            if (Win* w2 = win(h)) invalidate(h, nullptr, false), (void)w2;
        }
        return 0;
    case 0x00F0: return w->checked ? 1 : 0;   // BM_GETCHECK
    case 0x00F1: w->checked = wp != 0; invalidate(h, nullptr, false); return 0;   // BM_SETCHECK
    case 0x000A: invalidate(h, nullptr, false); return 0;   // WM_ENABLE
    case 0x0030: w->font = wp; if (lp) invalidate(h, nullptr, true); return 0;   // WM_SETFONT
    case 0x0031: return w->font;
    }
    return def_proc(h, m, wp, lp);
}
static void DefWindowProcA_(KCpu* c) { ret(c, 4, def_proc(A(0), A(1), A(2), A(3))); }
static void DefDlgProcA_(KCpu* c) { ret(c, 4, dlg_proc(A(0), A(1), A(2), A(3))); }
static void CtlProc_(KCpu* c) { ret(c, 4, ctl_proc(A(0), A(1), A(2), A(3))); }

static uint32_t begin_paint(uint32_t h, uint32_t ps) {
    Win* w = win(h);
    uint32_t hdc = win_dc(h);
    Dc* d = dch(hdc);
    Rc r = w ? w->painting : Rc{};
    if (w && r.empty()) {   // painting without a WM_PAINT: whatever needs painting
        r = w->dirty.empty() ? Rc{0, 0, w->w, w->h} : w->dirty;
        w->painting_erase = w->erase;
        w->dirty = {};
        w->erase = false;
        w->painting = r;
    }
    d->in_paint = true;
    d->paint = r;
    bool erase = w && w->painting_erase;
    if (w) w->painting_erase = false;
    uint32_t erased = erase ? send(h, 0x0014, hdc, 0) : 1;   // WM_ERASEBKGND
    if (ps) {
        wr32(ps, hdc);
        wr32(ps + 4, erased ? 0 : 1);
        wr_rc(ps + 8, r);
    }
    return hdc;
}
static void end_paint(uint32_t h, uint32_t ps) {
    (void)h;
    if (ps) dc_free(rd32(ps));
}

// ================================================================== MessageBox and the file picker (built-in dialogs)
struct Choice { std::string label; uint32_t id; };
static uint32_t g_proc_builtin_dlg = 0;
static void BuiltinDlgProc_(KCpu* c) {
    uint32_t h = A(0), m = A(1), wp = A(2);
    uint32_t r = 0;
    if (m == 0x0110) r = 1;
    else if (m == 0x0111) {   // WM_COMMAND: the button's id is the result
        if (Win* w = win(h)) { w->ended = true; w->result = wp & 0xFFFF; show(h, false); }
        r = 1;
    }
    ret(c, 4, r);
}
// a modal dialog of text and buttons, made without a template
static uint32_t choice_box(uint32_t owner, const std::string& title, const std::string& text, const std::vector<Choice>& buttons, bool list) {
    Font f; f.height = -14;
    FontFace* ff = face_for(f);
    int w = list ? 460 : 420;
    int pad = 14, bh = 30;
    // the text's height when wrapped
    Dc tmp; tmp.kind = 0;
    Obj fo; fo.kind = K_FONT; fo.font = f;
    uint32_t hf = obj_new(fo);
    tmp.font = hf;
    Rc calc;
    int th = text.empty() ? 0 : draw_text(&tmp, text, {0, 0, w - 2 * pad, 1000}, 0x410, &calc);
    int titleh = title.empty() ? 0 : text_height(ff) + 8;
    int rows = list ? (int)buttons.size() : 1;
    int h = pad + titleh + th + (th ? pad : 0) + rows * (bh + 6) + pad;
    h = std::min(h, g_sh - 10);
    uint32_t tm = galloc(64, true);   // an empty DLGTEMPLATE for create_dialog's sake isn't needed: build the window directly
    gfree(tm);
    uint32_t dlg = make_window(0, "#32770", title, 0x80000000 | 0x00400000, (g_sw - w) / 2, (g_sh - h) / 2, w, h, owner, 0, 0, 0, 0, 0);
    Win* dw = win(dlg);
    if (!dw) { g_objs.erase(hf); return 0; }
    dw->dialog = true; dw->modal = true; dw->dlgproc = g_proc_builtin_dlg; dw->font = hf;
    int y = pad;
    if (!title.empty()) {
        Font tf = f; tf.weight = 700;
        Obj tfo; tfo.kind = K_FONT; tfo.font = tf;
        uint32_t ht = make_window(0, "static", title, 0x50000000, pad, y, w - 2 * pad, titleh, dlg, 0xFFFF, 0, 0, 0, 0);
        if (Win* t = win(ht)) t->font = obj_new(tfo);
        y += titleh;
    }
    if (th) {
        uint32_t hs = make_window(0, "static", text, 0x50000000, pad, y, w - 2 * pad, th, dlg, 0xFFFF, 0, 0, 0, 0);
        if (Win* t = win(hs)) t->font = hf;
        y += th + pad;
    }
    if (list) {
        for (auto& b : buttons) {
            uint32_t hb = make_window(0, "button", b.label, 0x50010000, pad, y, w - 2 * pad, bh, dlg, b.id, 0, 0, 0, 0);
            if (Win* t = win(hb)) t->font = hf;
            y += bh + 6;
            if (y + bh > h) break;
        }
    } else {
        int n = (int)buttons.size(), bw = 100;
        int x = (w - n * bw - (n - 1) * 10) / 2;
        for (auto& b : buttons) {
            uint32_t hb = make_window(0, "button", b.label, 0x50010000 | (&b == &buttons[0] ? 1 : 0), x, y, bw, bh, dlg, b.id, 0, 0, 0, 0);
            if (Win* t = win(hb)) t->font = hf;
            x += bw + 10;
        }
        dw->longs[-100] = buttons.empty() ? 1 : buttons[0].id;
    }
    Win* ow = owner ? top_of(owner) : (g_main ? win(g_main) : nullptr);
    uint32_t owner_top = ow ? ow->hwnd : 0;
    bool was = owner_top && enabled(owner_top);
    if (was) win(owner_top)->style |= 0x08000000;
    show(dlg, true);
    modal_loop(dlg);
    uint32_t r = win(dlg) ? win(dlg)->result : 2;
    if (was && win(owner_top)) win(owner_top)->style &= ~0x08000000u;
    destroy(dlg);
    return r;
}


// ================================================================== user32
static void RegisterClassA_(KCpu* c) {
    uint32_t wc = A(0);
    WClass k;
    k.style = rd32(wc); k.proc = rd32(wc + 4); k.extra = rd32(wc + 8); k.wndextra = rd32(wc + 12); k.inst = rd32(wc + 16);
    k.cursor = rd32(wc + 24); k.brush = rd32(wc + 28); k.menu = rd32(wc + 32);
    uint32_t name = rd32(wc + 36);
    std::string n = name < 0x10000 ? "#" + std::to_string(name) : gstr(name);
    for (auto& ch : n) ch = (char)tolower((unsigned char)ch);
    g_classes[n] = k;
    uint32_t atom = g_next_atom++;
    g_classes["#" + std::to_string(atom)] = k;
    log("gui: RegisterClass(%s) wndproc=%08X", n.c_str(), k.proc);
    ret(c, 1, atom);
}
static void RegisterClassExA_(KCpu* c) {
    uint32_t wc = A(0);
    WClass k;
    k.style = rd32(wc + 4); k.proc = rd32(wc + 8); k.extra = rd32(wc + 12); k.wndextra = rd32(wc + 16); k.inst = rd32(wc + 20);
    k.cursor = rd32(wc + 28); k.brush = rd32(wc + 32); k.menu = rd32(wc + 36);
    uint32_t name = rd32(wc + 40);
    std::string n = name < 0x10000 ? "#" + std::to_string(name) : gstr(name);
    for (auto& ch : n) ch = (char)tolower((unsigned char)ch);
    g_classes[n] = k;
    uint32_t atom = g_next_atom++;
    g_classes["#" + std::to_string(atom)] = k;
    ret(c, 1, atom);
}
static void CreateWindowExA_(KCpu* c) {
    uint32_t cls = A(1), name = A(2);
    std::string cn = cls < 0x10000 ? "#" + std::to_string(cls) : gstr(cls);
    std::string title = name ? gstr(name) : "";
    ret(c, 12, make_window(A(0), cn, title, A(3), (int32_t)A(4), (int32_t)A(5), (int32_t)A(6), (int32_t)A(7), A(8), A(9), A(10), A(11), cls, name));
}
static void DestroyWindow_(KCpu* c) { destroy(A(0)); ret(c, 1, 1); }
// mciSendCommandA for windowed games: video and sound devices open, and every clip finishes as soon as it starts
// (no MCI playback here); a play that asks to be told gets MM_MCINOTIFY "successful" (WWF With Authority!'s
// entrance videos wait for it). Other games keep the stub that fails, so they skip their movies.
static uint32_t ctl_proc(uint32_t h, uint32_t m, uint32_t wp, uint32_t lp);
static void mciSendCommandA_(KCpu* c) {   // (device, message, flags, parameters)
    uint32_t dev = A(0), m = A(1), flags = A(2), p = A(3);
    static uint32_t next_dev = 1;
    if (dev >= 0x4000 && dev < 0x5000) {   // an MCIWnd window's own device (MCIWNDM_GETDEVICEID)
        uint32_t wh = 0;
        for (auto& [h, mv] : g_movies) if (0x4000u + h % 0x1000 == dev) { wh = h; break; }
        Movie* mv = movie_of(wh);
        switch (m) {
        case 0x0843:   // MCI_WHERE: MCI_DGV_RECT_PARMS { callback, RECT }: the video's own size
            if (p) { wr32(p + 4, 0); wr32(p + 8, 0); wr32(p + 12, mv ? mv->w : 160); wr32(p + 16, mv ? mv->h : 120); }
            ret(c, 4, 0); return;
        case 0x0814:   // MCI_STATUS
            if (p) {
                uint32_t item = rd32(p + 8);
                bool on = mv && mv->playing;
                wr32(p + 4, item == 4 ? (on ? 526u : 525u) : item == 5 ? 1u : item == 1 ? (mv ? (uint32_t)(mv->length * 1000) : 0u)
                            : item == 2 ? (mv ? (uint32_t)(plm_get_time(mv->plm) * 1000) : 0u) : 0u);
            }
            ret(c, 4, 0); return;
        case 0x0806: case 0x0807: case 0x0808: case 0x0809: case 0x0804:   // play, seek, stop, pause, close: as the window's
            if (mv && m == 0x0806) mv->mci_cb = (flags & 1) && p ? rd32(p) : 0;   // told with MM_MCINOTIFY when it ends
            if (wh) ctl_proc(wh, m, 0, m == 0x0807 && (flags & 0x200) ? 0xFFFFFFFEu : 0u);
            if ((flags & 1) && p && rd32(p) && m != 0x0806) post(rd32(p), 0x03B9, 1, dev);
            ret(c, 4, 0); return;
        default:
            ret(c, 4, 0); return;
        }
    }
    if (cdaudio_is(dev)) { ret(c, 4, cdaudio_command(m, flags, p)); return; }   // the CD's audio tracks (rt_cdaudio.cpp)
    switch (m) {
    case 0x0803:   // MCI_OPEN: MCI_OPEN_PARMS { callback, device id (out), type, element, alias }
        if (p && cdaudio_open(flags, p, next_dev)) { wr32(p + 4, next_dev++); ret(c, 4, 0); return; }
        if (p) wr32(p + 4, next_dev++);
        log("gui: MCI open %s -> device %u (plays nothing)", p && rd32(p + 12) && (flags & 0x200) ? gstr(rd32(p + 12)).c_str() : "", next_dev - 1);
        ret(c, 4, 0); return;
    case 0x0806:   // MCI_PLAY: done at once
        if ((flags & 1) && p && rd32(p)) post(rd32(p), 0x03B9, 1, dev);   // MCI_NOTIFY -> MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL
        ret(c, 4, 0); return;
    case 0x0814:   // MCI_STATUS: MCI_STATUS_PARMS { callback, return (DWORD_PTR), item, track }
        if (p) {
            uint32_t item = rd32(p + 8);
            wr32(p + 4, item == 4 ? 525u : item == 5 ? 1u : 0u);   // MCI_STATUS_MODE: stopped; READY: yes; length, position: 0
        }
        ret(c, 4, 0); return;
    default:
        if ((flags & 1) && p && rd32(p) && m != 0x0804) post(rd32(p), 0x03B9, 1, dev);   // (others asking to be told)
        ret(c, 4, 0); return;
    }
}
// MCIWndCreateA (msvfw32): a video window. An MPEG-1 file plays in it (Movie, above: WWF With Authority!'s entrance
// videos); anything else plays nothing, but the window exists and reports itself stopped, so games go on.
static void MCIWndCreateA_(KCpu* c) {   // (parent, instance, style: MCIWNDF_ flags low, window styles high, file)
    uint32_t parent = A(0), st = A(2);
    uint32_t ws = (st & 0xFFFF0000u) ? (st & 0xFFFF0000u) : (parent ? 0x50800000u : 0x10C00000u);   // WS_CHILD|WS_VISIBLE|WS_BORDER
    uint32_t h = make_window(0, "MCIWndClass", "", ws, 0, 0, 160, 120, parent, 0, A(1), 0, 0, 0);
    if (Win* w = win(h)) w->longs[-300] = (int32_t)(st & 0xFFFF);
    std::string file = A(3) ? gstr(A(3)) : "";
    Movie* m = file.empty() ? nullptr : movie_open(h, file);
    if (m && m->w && !(st & 0x0001)) {   // MCIWNDF_NOAUTOSIZEWINDOW not set: the window takes the video's size
        if (Win* w = win(h)) { w->w = m->w; w->h = m->h; }
    }
    log("gui: MCIWndCreate(\"%s\") -> %X%s", file.c_str(), h, m ? "" : " (no video: shown stopped)");
    ret_cdecl(c, h);   // (VFWAPIV: the caller takes its arguments off the stack)
}

static void ShowWindow_(KCpu* c) {
    Win* w = win(A(0));
    bool was = w && (w->style & 0x10000000);
    show(A(0), A(1) != 0 && A(1) != 6 && A(1) != 2 && A(1) != 7);
    ret(c, 2, was);
}
static void UpdateWindow_(KCpu* c) { if (Win* w = win(A(0))) if (!w->dirty.empty()) dispatch({A(0), 0x000F, 0, 0}); ret(c, 1, 1); }
static void BringWindowToTop_(KCpu* c) { Win* t = top_of(A(0)); if (t) z_raise(t->hwnd); ret(c, 1, 1); }
static void SetFocus_(KCpu* c) {
    uint32_t old = g_focus, h = A(0);
    if (h != old) {
        if (old && win(old)) send(old, 0x0008, h, 0);
        g_focus = h;
        if (h && win(h)) send(h, 0x0007, old, 0);
    }
    ret(c, 1, old);
}
static void GetFocus_(KCpu* c) { ret(c, 0, g_focus); }
static void SetTimer_(KCpu* c) {
    uint32_t h = A(0), id = A(1), ms = A(2), proc = A(3);
    static uint32_t next_id = 0x7000;
    if (!h) id = next_id++;
    for (auto& t : g_timers) if (t.hwnd == h && t.id == id) { t.ms = ms; t.proc = proc; t.next = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms); ret(c, 4, id ? id : 1); return; }
    g_timers.push_back({h, id, ms, proc, std::chrono::steady_clock::now() + std::chrono::milliseconds(ms)});
    ret(c, 4, id ? id : 1);
}
static void KillTimer_(KCpu* c) {
    uint32_t h = A(0), id = A(1);
    g_timers.erase(std::remove_if(g_timers.begin(), g_timers.end(), [&](const Timer& t) { return t.hwnd == h && t.id == id; }), g_timers.end());
    ret(c, 2, 1);
}
static void GetMessageA_(KCpu* c) {
    QMsg m;
    next_msg(m, A(1), A(2), A(3), true, true);
    write_msg(A(0), m);
    ret(c, 4, m.msg == 0x0012 ? 0 : 1);
}
static void PeekMessageA_(KCpu* c) {
    QMsg m;
    bool have = next_msg(m, A(1), A(2), A(3), (A(4) & 1) != 0, false);
    if (have) write_msg(A(0), m);
    ret(c, 5, have);
}
static void TranslateMessage_(KCpu* c) {
    QMsg m{rd32(A(0)), rd32(A(0) + 4), rd32(A(0) + 8), rd32(A(0) + 12)};
    translate(m);
    ret(c, 1, m.msg == 0x0100);
}
static void DispatchMessageA_(KCpu* c) {
    QMsg m{rd32(A(0)), rd32(A(0) + 4), rd32(A(0) + 8), rd32(A(0) + 12)};
    ret(c, 1, dispatch(m));
}
static void SendMessageA_(KCpu* c) { ret(c, 4, send(A(0), A(1), A(2), A(3))); }
static void PostMessageA_(KCpu* c) { post(A(0), A(1), A(2), A(3)); ret(c, 4, 1); }
static void PostQuitMessage_(KCpu* c) { log("gui: PostQuitMessage(%d)", (int)A(0)); g_quit = true; g_quit_code = A(0); ret(c, 1, 0); }
static void CallWindowProcA_(KCpu* c) { ret(c, 5, call_proc(A(0), A(1), A(2), A(3), A(4))); }
static void TranslateAcceleratorA_(KCpu* c) { ret(c, 3, 0); }
static void IsDialogMessageA_(KCpu* c) { ret(c, 2, 0); }
static void GetDesktopWindow_(KCpu* c) { ret(c, 0, DESKTOP); }
static void GetClientRect_(KCpu* c) {
    uint32_t h = A(0);
    Win* w = win(h);
    if (h == DESKTOP || !h) wr_rc(A(1), {0, 0, g_sw, g_sh});
    else if (w) wr_rc(A(1), {0, 0, w->w, w->h});
    else { ret(c, 2, 0); return; }
    ret(c, 2, 1);
}
static void GetWindowRect_(KCpu* c) {
    uint32_t h = A(0);
    if (h == DESKTOP || !h) { wr_rc(A(1), {0, 0, g_sw, g_sh}); ret(c, 2, 1); return; }
    Win* w = win(h);
    if (!w) { ret(c, 2, 0); return; }
    int sx, sy, tx, ty;
    origin(h, sx, sy, tx, ty);
    wr_rc(A(1), {sx, sy, sx + w->w, sy + w->h});
    ret(c, 2, 1);
}
static void ScreenToClient_(KCpu* c) {
    int sx, sy, tx, ty;
    origin(A(0), sx, sy, tx, ty);
    wr32(A(1), rd32(A(1)) - (uint32_t)sx); wr32(A(1) + 4, rd32(A(1) + 4) - (uint32_t)sy);
    ret(c, 2, 1);
}
static void ClientToScreen_(KCpu* c) {
    int sx, sy, tx, ty;
    origin(A(0), sx, sy, tx, ty);
    wr32(A(1), rd32(A(1)) + (uint32_t)sx); wr32(A(1) + 4, rd32(A(1) + 4) + (uint32_t)sy);
    ret(c, 2, 1);
}
static void MapWindowPoints_(KCpu* c) {
    int ax = 0, ay = 0, bx = 0, by = 0, t1, t2;
    if (A(0) && A(0) != DESKTOP) origin(A(0), ax, ay, t1, t2);
    if (A(1) && A(1) != DESKTOP) origin(A(1), bx, by, t1, t2);
    for (uint32_t i = 0; i < A(3); ++i) { wr32(A(2) + 8 * i, rd32(A(2) + 8 * i) + (uint32_t)(ax - bx)); wr32(A(2) + 8 * i + 4, rd32(A(2) + 8 * i + 4) + (uint32_t)(ay - by)); }
    ret(c, 4, ((uint32_t)(uint16_t)(ay - by) << 16) | (uint16_t)(ax - bx));
}
static int32_t& wlong(Win* w, int32_t i) { return *reinterpret_cast<int32_t*>(&w->longs[i]); }
static uint32_t get_long(uint32_t h, int32_t idx) {
    Win* w = win(h);
    if (!w) return 0;
    switch (idx) {
    case -4: return w->proc;
    case -6: return w->inst;
    case -8: return is_child(*w) ? 0 : w->owner;
    case -12: return w->id;
    case -16: return w->style;
    case -20: return w->exstyle;
    }
    if (w->dialog) {
        if (idx == 0) return w->msgresult;
        if (idx == 4) return w->dlgproc;
    }
    return (uint32_t)wlong(w, idx);
}
static uint32_t set_long(uint32_t h, int32_t idx, uint32_t v) {
    Win* w = win(h);
    if (!w) return 0;
    uint32_t old = get_long(h, idx);
    switch (idx) {
    case -4: w->proc = v; return old;
    case -6: w->inst = v; return old;
    case -8: w->owner = v; return old;
    case -12: w->id = v; return old;
    case -16: w->style = v; return old;
    case -20: w->exstyle = v; return old;
    }
    if (w->dialog && idx == 0) { w->msgresult = v; return old; }
    if (w->dialog && idx == 4) { w->dlgproc = v; return old; }
    wlong(w, idx) = (int32_t)v;
    return old;
}
static void GetWindowLongA_(KCpu* c) { ret(c, 2, get_long(A(0), (int32_t)A(1))); }
static void SetWindowLongA_(KCpu* c) { ret(c, 3, set_long(A(0), (int32_t)A(1), A(2))); }
static void GetParent_(KCpu* c) { Win* w = win(A(0)); ret(c, 1, w ? (is_child(*w) ? w->parent : w->owner) : 0); }
static void IsWindow_(KCpu* c) { ret(c, 1, win(A(0)) ? 1 : 0); }
static void IsWindowVisible_(KCpu* c) { ret(c, 1, visible(A(0))); }
static void IsWindowEnabled_(KCpu* c) { ret(c, 1, enabled(A(0))); }
static void EnableWindow_(KCpu* c) {
    Win* w = win(A(0));
    if (!w) { ret(c, 2, 0); return; }
    bool was_disabled = (w->style & 0x08000000) != 0;
    if (A(1)) w->style &= ~0x08000000u; else w->style |= 0x08000000;
    if (was_disabled == (A(1) == 0)) { ret(c, 2, was_disabled); return; }
    send(A(0), 0x000A, A(1) ? 1 : 0, 0);
    ret(c, 2, was_disabled);
}
static void GetActiveWindow_(KCpu* c) {
    uint32_t m = modal_top();
    if (!m) for (auto it = g_z.rbegin(); it != g_z.rend(); ++it) if (visible(*it)) { m = *it; break; }
    ret(c, 0, m);
}
static void SetActiveWindow_(KCpu* c) { Win* t = top_of(A(0)); if (t) z_raise(t->hwnd); ret(c, 1, 0); }
static void InvalidateRect_(KCpu* c) {
    uint32_t h = A(0);
    Rc r;
    if (A(1)) r = rd_rc(A(1));
    if (!h) { for (uint32_t t : g_z) invalidate(t, nullptr, A(2) != 0); }
    else invalidate(h, A(1) ? &r : nullptr, A(2) != 0, true);
    ret(c, 3, 1);
}
static void ValidateRect_(KCpu* c) { if (Win* w = win(A(0))) { if (!A(1)) w->dirty = {}; } ret(c, 2, 1); }
static void paint_tree(uint32_t h) {
    if (Win* w = win(h)) if (!w->dirty.empty() && visible(h)) dispatch({h, 0x000F, 0, 0});
    std::vector<uint32_t> kids;
    for (auto& [k, v] : g_wins) if (v.parent == h && is_child(v)) kids.push_back(k);
    for (uint32_t k : kids) paint_tree(k);
}
static void RedrawWindow_(KCpu* c) {
    uint32_t h = A(0) ? A(0) : g_main, fl = A(3);
    Rc r;
    if (A(1)) r = rd_rc(A(1));
    if (fl & 1) invalidate(h, A(1) ? &r : nullptr, (fl & 4) != 0, true);
    if (fl & 8) if (Win* w = win(h)) w->dirty = {};
    if (fl & 0x300) paint_tree(h);
    ret(c, 4, 1);
}
static void BeginPaint_(KCpu* c) { ret(c, 2, begin_paint(A(0), A(1))); }
static void EndPaint_(KCpu* c) { end_paint(A(0), A(1)); ret(c, 2, 1); }
static void GetDC_(KCpu* c) { ret(c, 1, win_dc(A(0) == DESKTOP ? 0 : A(0))); }
static void ReleaseDC_(KCpu* c) { dc_free(A(1)); ret(c, 2, 1); }
static void MoveWindow_(KCpu* c) { move(A(0), (int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4), true, true, A(5) != 0); ret(c, 6, 1); }
static void SetWindowPos_(KCpu* c) {
    uint32_t h = A(0), after = A(1), fl = A(6);
    move(h, (int32_t)A(2), (int32_t)A(3), (int32_t)A(4), (int32_t)A(5), !(fl & 1), !(fl & 2), !(fl & 8));
    if (!(fl & 4) && (after == 0 || after == 0xFFFFFFFFu)) if (Win* t = top_of(h)) z_raise(t->hwnd);
    if (fl & 0x40) show(h, true);
    if (fl & 0x80) show(h, false);
    ret(c, 7, 1);
}
static void GetWindowTextA_(KCpu* c) {
    Win* w = win(A(0));
    uint32_t n = A(2);
    if (!w || !n) { if (n) wr8(A(1), 0); ret(c, 3, 0); return; }
    std::string t = w->text.substr(0, n - 1);
    gputs(A(1), t);
    ret(c, 3, (uint32_t)t.size());
}
static void GetWindowTextLengthA_(KCpu* c) { Win* w = win(A(0)); ret(c, 1, w ? (uint32_t)w->text.size() : 0); }
static void SetWindowTextA_(KCpu* c) {
    Win* w = win(A(0));
    if (w) { if (A(1)) set_text(w, gstr(A(1))); else w->text = ""; if (w->ctl != C_NONE && w->ctl != C_DIALOG) invalidate(A(0), nullptr, true); }
    ret(c, 2, w ? 1 : 0);
}
static uint32_t dlg_item(uint32_t dlg, uint32_t id) {
    for (auto& [k, v] : g_wins) if (v.parent == dlg && is_child(v) && (v.id & 0xFFFF) == (id & 0xFFFF)) return k;
    return 0;
}
static void GetDlgItem_(KCpu* c) { ret(c, 2, dlg_item(A(0), A(1))); }
static void GetDlgItemTextA_(KCpu* c) {
    Win* w = win(dlg_item(A(0), A(1)));
    uint32_t n = A(3);
    if (!w || !n) { if (n) wr8(A(2), 0); ret(c, 4, 0); return; }
    std::string t = w->text.substr(0, n - 1);
    gputs(A(2), t);
    ret(c, 4, (uint32_t)t.size());
}
static void SetDlgItemTextA_(KCpu* c) {
    uint32_t h = dlg_item(A(0), A(1));
    if (Win* w = win(h)) { if (A(2)) set_text(w, gstr(A(2))); else w->text = ""; invalidate(h, nullptr, true); }
    ret(c, 3, h ? 1 : 0);
}
static void SendDlgItemMessageA_(KCpu* c) { ret(c, 5, send(dlg_item(A(0), A(1)), A(2), A(3), A(4))); }
static void CheckDlgButton_(KCpu* c) { send(dlg_item(A(0), A(1)), 0x00F1, A(2), 0); ret(c, 3, 1); }
static void IsDlgButtonChecked_(KCpu* c) { ret(c, 2, send(dlg_item(A(0), A(1)), 0x00F0, 0, 0)); }
static void GetDlgCtrlID_(KCpu* c) { Win* w = win(A(0)); ret(c, 1, w ? w->id : 0); }
static void CreateDialogParamA_(KCpu* c) {
    uint32_t t = dialog_template(A(0), A(1));
    if (!t) { log("gui: dialog %u not found", A(1)); ret(c, 5, 0); return; }
    ret(c, 5, create_dialog(A(0), t, A(2), A(3), A(4), false));
}
static void CreateDialogIndirectParamA_(KCpu* c) { ret(c, 5, create_dialog(A(0), A(1), A(2), A(3), A(4), false)); }
static void DialogBoxParamA_(KCpu* c) {
    uint32_t t = dialog_template(A(0), A(1));
    if (!t) { log("gui: dialog %u not found", A(1)); ret(c, 5, 0xFFFFFFFFu); return; }
    log("gui: DialogBox %u", A(1));
    ret(c, 5, dialog_box(A(0), t, A(2), A(3), A(4)));
}
static void DialogBoxIndirectParamA_(KCpu* c) { ret(c, 5, dialog_box(A(0), A(1), A(2), A(3), A(4))); }
static void EndDialog_(KCpu* c) {
    Win* w = win(A(0));
    if (w) { w->ended = true; w->result = A(1); show(A(0), false); }
    ret(c, 2, w ? 1 : 0);
}
static void GetDialogBaseUnits_(KCpu* c) { ret(c, 0, ((uint32_t)g_dbu_y << 16) | (uint32_t)g_dbu_x); }
static void MapDialogRect_(KCpu* c) {
    Rc r = rd_rc(A(1));
    wr_rc(A(1), {r.l * g_dbu_x / 4, r.t * g_dbu_y / 8, r.r * g_dbu_x / 4, r.b * g_dbu_y / 8});
    ret(c, 2, 1);
}
static void MessageBoxA_(KCpu* c) {
    std::string text = A(1) ? gstr(A(1)) : "", cap = A(2) ? gstr(A(2)) : "";
    uint32_t type = A(3) & 15;
    log("gui: MessageBox [%s] %s", cap.c_str(), text.c_str());
    std::vector<Choice> b;
    switch (type) {
    case 1: b = {{"OK", 1}, {"Cancel", 2}}; break;
    case 2: b = {{"Abort", 3}, {"Retry", 4}, {"Ignore", 5}}; break;
    case 3: b = {{"Yes", 6}, {"No", 7}, {"Cancel", 2}}; break;
    case 4: b = {{"Yes", 6}, {"No", 7}}; break;
    case 5: b = {{"Retry", 4}, {"Cancel", 2}}; break;
    default: b = {{"OK", 1}};
    }
    ret(c, 4, choice_box(A(0), cap, text, b, false));
}
static void MessageBeep_(KCpu* c) { ret(c, 1, 1); }
static void LoadIconA_(KCpu* c) { ret(c, 2, 0x00030001); }
static void LoadCursorA_(KCpu* c) { ret(c, 2, 0x00030100 + (A(1) & 0xFFFF)); }
static uint32_t g_cursor = 0;
static void SetCursor_(KCpu* c) { uint32_t o = g_cursor; g_cursor = A(0); ret(c, 1, o); }
static int g_show_cursor = 0;
static void ShowCursor_(KCpu* c) { g_show_cursor += A(0) ? 1 : -1; ret(c, 1, (uint32_t)g_show_cursor); }
static void SetCapture_(KCpu* c) { uint32_t o = g_capture; g_capture = A(0); ret(c, 1, o); }
static void ReleaseCapture_(KCpu* c) { g_capture = 0; ret(c, 0, 1); }
static void GetCapture_(KCpu* c) { ret(c, 0, g_capture); }
static void GetSystemMetrics_(KCpu* c) {
    int32_t i = (int32_t)A(0);
    uint32_t v = 0;
    switch (i) {
    case 0: case 16: case 61: case 78: v = (uint32_t)g_sw; break;
    case 1: case 17: case 62: case 79: v = (uint32_t)g_sh; break;
    case 2: case 3: case 9: case 10: case 20: case 21: v = 16; break;
    case 11: case 12: v = 32; break;   // icons
    case 13: case 14: v = 32; break;   // cursors
    case 36: case 37: v = 4; break;    // double-click area
    case 43: v = 3; break;             // mouse buttons
    }
    ret(c, 1, v);
}
static void GetSysColor_(KCpu* c) { ret(c, 1, to_cref(sys_color((int)A(0)))); }
static void GetSysColorBrush_(KCpu* c) { ret(c, 1, A(0) + 1); }

// scroll bars: a scroll bar control (SB_CTL), or a window's own bars (kept, not drawn: windows have no frames here)
static Win* sb_win(uint32_t h, uint32_t bar) { Win* w = win(h); (void)bar; return w; }
static void SetScrollRange_(KCpu* c) {
    if (Win* w = sb_win(A(0), A(1))) { w->sb_min = (int32_t)A(2); w->sb_max = (int32_t)A(3); w->sb_pos = std::max(w->sb_min, std::min(w->sb_max, w->sb_pos)); if (A(4) && w->ctl == C_SCROLL) invalidate(A(0), nullptr, false); }
    ret(c, 5, 1);
}
static void GetScrollRange_(KCpu* c) {
    Win* w = sb_win(A(0), A(1));
    wr32(A(2), w ? (uint32_t)w->sb_min : 0); wr32(A(3), w ? (uint32_t)w->sb_max : 0);
    ret(c, 4, 1);
}
static void SetScrollPos_(KCpu* c) {
    Win* w = sb_win(A(0), A(1));
    if (!w) { ret(c, 4, 0); return; }
    int old = w->sb_pos;
    w->sb_pos = std::max(w->sb_min, std::min(w->sb_max, (int)(int32_t)A(2)));
    if (A(3) && w->ctl == C_SCROLL) invalidate(A(0), nullptr, false);
    ret(c, 4, (uint32_t)old);
}
static void GetScrollPos_(KCpu* c) { Win* w = sb_win(A(0), A(1)); ret(c, 2, w ? (uint32_t)(w->sb_drag ? w->sb_trackpos : w->sb_pos) : 0); }
static void ShowScrollBar_(KCpu* c) { if (A(1) == 2) show(A(0), A(2) != 0); ret(c, 3, 1); }
static void SetScrollInfo_(KCpu* c) {
    Win* w = sb_win(A(0), A(1));
    uint32_t si = A(2), mask = rd32(si + 4);
    if (w) {
        if (mask & 1) { w->sb_min = (int32_t)rd32(si + 8); w->sb_max = (int32_t)rd32(si + 12); }
        if (mask & 4) w->sb_pos = (int32_t)rd32(si + 20);
        if (A(3) && w->ctl == C_SCROLL) invalidate(A(0), nullptr, false);
    }
    ret(c, 4, w ? (uint32_t)w->sb_pos : 0);
}
static void GetScrollInfo_(KCpu* c) {
    Win* w = sb_win(A(0), A(1));
    uint32_t si = A(2), mask = rd32(si + 4);
    if (!w) { ret(c, 3, 0); return; }
    if (mask & 1) { wr32(si + 8, (uint32_t)w->sb_min); wr32(si + 12, (uint32_t)w->sb_max); }
    if (mask & 2) wr32(si + 16, 0);
    if (mask & 4) wr32(si + 20, (uint32_t)w->sb_pos);
    if (mask & 16) wr32(si + 24, (uint32_t)(w->sb_drag ? w->sb_trackpos : w->sb_pos));
    ret(c, 3, 1);
}

// rectangles
static void SetRect_(KCpu* c) { wr_rc(A(0), {(int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4)}); ret(c, 5, 1); }
static void SetRectEmpty_(KCpu* c) { wr_rc(A(0), {}); ret(c, 1, 1); }
static void CopyRect_(KCpu* c) { wr_rc(A(0), rd_rc(A(1))); ret(c, 2, 1); }
static void OffsetRect_(KCpu* c) { wr_rc(A(0), rd_rc(A(0)).off((int32_t)A(1), (int32_t)A(2))); ret(c, 3, 1); }
static void InflateRect_(KCpu* c) { Rc r = rd_rc(A(0)); int dx = (int32_t)A(1), dy = (int32_t)A(2); wr_rc(A(0), {r.l - dx, r.t - dy, r.r + dx, r.b + dy}); ret(c, 3, 1); }
static void IntersectRect_(KCpu* c) {
    Rc r = rd_rc(A(1)) & rd_rc(A(2));
    if (r.empty()) r = {};
    wr_rc(A(0), r);
    ret(c, 3, !r.empty());
}
static void UnionRect_(KCpu* c) {
    Rc a = rd_rc(A(1)), b = rd_rc(A(2)), r;
    if (a.empty()) r = b; else if (b.empty()) r = a;
    else r = {std::min(a.l, b.l), std::min(a.t, b.t), std::max(a.r, b.r), std::max(a.b, b.b)};
    if (r.empty()) r = {};
    wr_rc(A(0), r);
    ret(c, 3, !r.empty());
}
static void SubtractRect_(KCpu* c) { wr_rc(A(0), rd_rc(A(1))); ret(c, 3, 1); }
static void PtInRect_(KCpu* c) { ret(c, 3, rd_rc(A(0)).has((int32_t)A(1), (int32_t)A(2))); }
static void IsRectEmpty_(KCpu* c) { ret(c, 1, rd_rc(A(0)).empty()); }
static void EqualRect_(KCpu* c) { Rc a = rd_rc(A(0)), b = rd_rc(A(1)); ret(c, 2, a.l == b.l && a.t == b.t && a.r == b.r && a.b == b.b); }

static Brush brush_arg(uint32_t hb) {
    Brush b;
    if (Obj* o = obj(hb, K_BRUSH)) return o->brush;
    if (hb && hb <= 31) b.color = sys_color((int)hb - 1);
    return b;
}
static void FillRect_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) { Brush b = brush_arg(A(2)); if (b.style != 1) fill_rect_rop(d, rd_rc(A(1)), &b, 0xF0); }
    ret(c, 3, 1);
}
static void FrameRect_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) {
        Brush b = brush_arg(A(2));
        Rc r = rd_rc(A(1));
        fill_rect_rop(d, {r.l, r.t, r.r, r.t + 1}, &b, 0xF0);
        fill_rect_rop(d, {r.l, r.b - 1, r.r, r.b}, &b, 0xF0);
        fill_rect_rop(d, {r.l, r.t, r.l + 1, r.b}, &b, 0xF0);
        fill_rect_rop(d, {r.r - 1, r.t, r.r, r.b}, &b, 0xF0);
    }
    ret(c, 3, 1);
}
static void InvertRect_(KCpu* c) { if (Dc* d = dch(A(0))) fill_rect_rop(d, rd_rc(A(1)), nullptr, 0x55); ret(c, 2, 1); }
static void DrawTextA_(KCpu* c) {
    Dc* d = dch(A(0));
    if (!d) { ret(c, 5, 0); return; }
    int n = (int32_t)A(2);
    std::string s = n < 0 ? gstr(A(1), 65536) : std::string((const char*)KMEM + A(1), (size_t)n);
    Rc r = rd_rc(A(3)), calc = r;
    int h = draw_text(d, s, r, A(4), &calc);
    if (A(4) & 0x400) wr_rc(A(3), calc);
    ret(c, 5, (uint32_t)h);
}
static void DrawEdge_(KCpu* c) {
    if (Dc* d = dch(A(0))) edge3d(d, rd_rc(A(1)), (A(2) & 0x0A) != 0);
    ret(c, 4, 1);
}
static void LoadStringA_(KCpu* c) {
    uint32_t inst = A(0), id = A(1), buf = A(2), max = A(3);
    uint32_t size = 0;
    uint32_t r = resource_find(inst, (id >> 4) + 1, 6);
    uint32_t p = r ? resource_data(inst, r, &size) : 0;
    std::string s;
    bool found = false;
    if (p) {
        uint32_t o = p;
        for (uint32_t i = 0; i < 16 && o + 2 <= p + size; ++i) {
            uint16_t len = rd16(o); o += 2;
            if (i == (id & 15)) {
                for (uint16_t k = 0; k < len; ++k) { uint16_t ch = rd16(o + 2 * k); s += (char)(ch < 256 ? ch : '?'); }
                found = len > 0;
                break;
            }
            o += 2u * len;
        }
    }
    if (!max) { ret(c, 4, 0); return; }
    if (s.size() > max - 1) s.resize(max - 1);
    gputs(buf, s);
    ret(c, 4, found ? (uint32_t)s.size() : 0);
}

// ================================================================== gdi32
static void GetStockObject_(KCpu* c) { uint32_t i = A(0); ret(c, 1, i < 20 ? g_stock[i] : 0); }
static uint32_t font_new(int h, int weight, bool italic, bool underline, const std::string& face) {
    Obj o; o.kind = K_FONT;
    o.font.height = h; o.font.weight = weight ? weight : 400; o.font.italic = italic; o.font.underline = underline; o.font.face = face;
    return obj_new(o);
}
static void CreateFontA_(KCpu* c) { ret(c, 14, font_new((int32_t)A(0), (int32_t)A(4), A(5) & 0xFF, A(6) & 0xFF, A(13) ? gstr(A(13)) : "")); }
static void CreateFontIndirectA_(KCpu* c) {
    uint32_t lf = A(0);
    ret(c, 1, font_new((int32_t)rd32(lf), (int32_t)rd32(lf + 16), rd8(lf + 20), rd8(lf + 21), gstr(lf + 28, 32)));
}
static void GetDeviceCaps_(KCpu* c) {
    uint32_t i = A(1), v = 0;
    Dc* d = dch(A(0));
    Obj* bo = d && d->kind == 0 ? obj(d->bmp_h, K_BMP) : nullptr;
    switch (i) {
    case 2: v = 1; break;                       // TECHNOLOGY: raster display
    case 4: v = 320; break; case 6: v = 240; break;   // HORZSIZE / VERTSIZE (mm)
    case 8: v = (uint32_t)g_sw; break;          // HORZRES
    case 10: v = (uint32_t)g_sh; break;         // VERTRES
    case 12: v = bo && bo->bmp ? (uint32_t)bo->bmp->bpp : (uint32_t)g_screen_bpp; break;   // BITSPIXEL
    case 14: v = 1; break;                      // PLANES
    case 24: v = !bo && g_screen_bpp == 8 ? 20 : 0xFFFFFFFFu; break;   // NUMCOLORS
    case 38: v = 0x7E99 | (!bo && g_screen_bpp == 8 ? 0x100 : 0); break;   // RASTERCAPS (RC_PALETTE in 256 colours)
    case 88: case 90: v = 96; break;            // LOGPIXELSX / Y
    case 104: v = !bo && g_screen_bpp == 8 ? 256 : 0; break;   // SIZEPALETTE
    case 108: v = 24; break;                    // COLORRES
    case 116: v = 60; break;                    // VREFRESH
    case 117: v = (uint32_t)g_sw; break; case 118: v = (uint32_t)g_sh; break;   // DESKTOPVERTRES / HORZRES
    }
    ret(c, 2, v);
}
static void fill_bitmap_struct(uint32_t p, const Bmp& b) {
    wr32(p, 0); wr32(p + 4, (uint32_t)b.w); wr32(p + 8, (uint32_t)b.h); wr32(p + 12, (uint32_t)b.stride);
    wr16(p + 16, 1); wr16(p + 18, (uint16_t)b.bpp); wr32(p + 20, b.dib ? b.bits : 0);
}
static void GetObjectA_(KCpu* c) {
    Obj* o = obj(A(0));
    uint32_t n = A(1), p = A(2);
    if (!o) { ret(c, 3, 0); return; }
    switch (o->kind) {
    case K_BMP: {
        uint32_t sz = o->bmp->dib && n >= 84 ? 84 : 24;
        if (!p) { ret(c, 3, sz); return; }
        fill_bitmap_struct(p, *o->bmp);
        if (sz == 84) {
            const Bmp& b = *o->bmp;
            uint32_t bi = p + 24;
            wr32(bi, 40); wr32(bi + 4, (uint32_t)b.w); wr32(bi + 8, (uint32_t)(b.topdown ? -b.h : b.h)); wr16(bi + 12, 1); wr16(bi + 14, (uint16_t)b.bpp);
            wr32(bi + 16, b.bpp == 16 || b.bpp == 32 ? 3 : 0); wr32(bi + 20, (uint32_t)(b.stride * b.h));
            wr32(bi + 24, 0); wr32(bi + 28, 0); wr32(bi + 32, (uint32_t)b.pal.size()); wr32(bi + 36, 0);
            wr32(p + 64, b.rmask); wr32(p + 68, b.gmask); wr32(p + 72, b.bmask);
            wr32(p + 76, 0); wr32(p + 80, 0);
        }
        ret(c, 3, sz);
        return;
    }
    case K_PEN: if (p && n >= 16) { wr32(p, (uint32_t)o->pen.style); wr32(p + 4, (uint32_t)o->pen.width); wr32(p + 8, 0); wr32(p + 12, to_cref(o->pen.color)); } ret(c, 3, 16); return;
    case K_BRUSH: if (p && n >= 12) { wr32(p, (uint32_t)o->brush.style); wr32(p + 4, to_cref(o->brush.color)); wr32(p + 8, 0); } ret(c, 3, 12); return;
    case K_FONT:
        if (p && n >= 60) {
            for (uint32_t k = 0; k < 60; ++k) wr8(p + k, 0);
            wr32(p, (uint32_t)o->font.height); wr32(p + 16, (uint32_t)o->font.weight); wr8(p + 20, o->font.italic); wr8(p + 21, o->font.underline);
            gputs(p + 28, o->font.face.substr(0, 31));
        }
        ret(c, 3, 60);
        return;
    default: ret(c, 3, 0); return;
    }
}
static void DeleteObject_(KCpu* c) {
    Obj* o = obj(A(0));
    if (!o || o->stock || o->kind == K_DC) { ret(c, 1, o ? 1 : 0); return; }
    // still selected into a DC: Windows refuses
    for (auto& [k, v] : g_objs)
        if (v.kind == K_DC && v.dc && (v.dc->bmp_h == A(0) || v.dc->pen == A(0) || v.dc->brush == A(0) || v.dc->font == A(0))) { ret(c, 1, 0); return; }
    g_objs.erase(A(0));
    ret(c, 1, 1);
}
static void CreateCompatibleDC_(KCpu* c) {
    Dc* d = new Dc();
    d->kind = 0;
    uint32_t h = dc_new(d);
    d->bmp_h = g_default_bitmap;
    ret(c, 1, h);
}
static void DeleteDC_(KCpu* c) { dc_free(A(0)); ret(c, 1, 1); }
static void SelectObject_(KCpu* c) {
    Dc* d = dch(A(0));
    Obj* o = obj(A(1));
    if (!d || !o) { ret(c, 2, 0); return; }
    uint32_t old = 0;
    switch (o->kind) {
    case K_BMP: if (d->kind != 0) { ret(c, 2, 0); return; } old = d->bmp_h; d->bmp_h = A(1); break;
    case K_PEN: old = d->pen; d->pen = A(1); break;
    case K_BRUSH: old = d->brush; d->brush = A(1); break;
    case K_FONT: old = d->font; d->font = A(1); break;
    case K_RGN: d->clip_user = o->rgn; d->has_clip = true; ret(c, 2, o->rgn.empty() ? 1 : o->rgn.size() == 1 ? 2 : 3); return;
    default: break;
    }
    ret(c, 2, old);
}
static void GetCurrentObject_(KCpu* c) {
    Dc* d = dch(A(0));
    uint32_t t = A(1), v = 0;
    if (d) v = t == 1 ? d->pen : t == 2 ? d->brush : t == 6 ? d->font : t == 7 ? d->bmp_h : 0;
    ret(c, 2, v);
}
// a DIB's pixels (BITMAPINFO) into a bitmap of the same or another format
static std::shared_ptr<Bmp> dib_from_info(uint32_t bi, uint32_t usage, bool alloc) {
    uint32_t hs = rd32(bi);
    int w = (int32_t)rd32(bi + 4), h = (int32_t)rd32(bi + 8);
    int bpp = rd16(bi + 14);
    uint32_t comp = rd32(bi + 16), used = rd32(bi + 32);
    if (hs == 12) { w = (int16_t)rd16(bi + 4); h = (int16_t)rd16(bi + 6); bpp = rd16(bi + 10); comp = 0; used = 0; }
    auto b = std::make_shared<Bmp>();
    b->w = std::max(1, w); b->h = std::max(1, std::abs(h)); b->bpp = bpp ? bpp : 24; b->topdown = h < 0; b->dib = true;
    b->stride = ((b->w * b->bpp + 31) / 32) * 4;
    if (alloc) b->bits = galloc((uint32_t)(b->stride * b->h), true);
    uint32_t pal = bi + hs;
    if (b->bpp == 16) { b->rmask = 0x7C00; b->gmask = 0x03E0; b->bmask = 0x001F; }
    if (comp == 3 && (b->bpp == 16 || b->bpp == 32)) {
        uint32_t m = hs >= 52 ? bi + 40 : pal;
        b->rmask = rd32(m); b->gmask = rd32(m + 4); b->bmask = rd32(m + 8);
        if (hs < 52) pal += 12;
    }
    if (b->bpp <= 8) {
        uint32_t n = used ? used : (1u << b->bpp);
        b->pal.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (usage == 1) { uint16_t ix = rd16(pal + 2 * i); b->pal[i] = ((uint32_t)ix * 0x010101u) & 0xFFFFFF; }   // DIB_PAL_COLORS: no palette here
            else if (hs == 12) b->pal[i] = ((uint32_t)rd8(pal + 3 * i + 2) << 16) | ((uint32_t)rd8(pal + 3 * i + 1) << 8) | rd8(pal + 3 * i);
            else b->pal[i] = rd32(pal + 4 * i) & 0xFFFFFF;
        }
    }
    return b;
}
static void CreateDIBSection_(KCpu* c) {
    auto b = dib_from_info(A(1), A(2), true);
    Obj o; o.kind = K_BMP; o.bmp = b;
    uint32_t h = obj_new(o);
    if (A(3)) wr32(A(3), b->bits);
    ret(c, 6, h);
}
static void CreateBitmap_(KCpu* c) {
    int w = (int32_t)A(0), h = (int32_t)A(1), bpp = (int)(A(2) * A(3));
    auto b = bmp_make(w, h, bpp == 1 ? 1 : 32, true);
    uint32_t bits = A(4);
    if (bits) {
        int src_stride = ((w * bpp + 15) / 16) * 2;   // device-dependent bitmaps: rows to a 16-bit boundary
        for (int y = 0; y < b->h; ++y) {
            if (bpp == 1) memcpy(b->row(y), KMEM + bits + (uint32_t)(y * src_stride), (size_t)std::min(src_stride, b->stride));
            else if (bpp == 32) memcpy(b->row(y), KMEM + bits + (uint32_t)(y * src_stride), (size_t)w * 4);
        }
    }
    Obj o; o.kind = K_BMP; o.bmp = b;
    ret(c, 5, obj_new(o));
}
static void CreateCompatibleBitmap_(KCpu* c) {
    Dc* d = dch(A(0));
    int bpp = 32;
    if (d && d->kind == 0) { Obj* bo = obj(d->bmp_h, K_BMP); if (bo && bo->bmp && bo->bmp->bpp == 1) bpp = 1; }
    auto b = bmp_make((int32_t)A(1), (int32_t)A(2), bpp, true);
    Obj o; o.kind = K_BMP; o.bmp = b;
    ret(c, 3, obj_new(o));
}
static void set_dib_bits(Bmp& dst, int y0, int lines, uint32_t bits, uint32_t bi, uint32_t usage) {
    auto src = dib_from_info(bi, usage, false);
    src->bits = bits;
    int h = std::min(lines, src->h);
    for (int y = 0; y < h; ++y) {
        int dy = src->topdown ? y0 + y : dst.h - 1 - (y0 + y);   // bottom-up DIB lines count from the bottom
        int sy = src->topdown ? y : src->h - 1 - y;
        if (dy < 0 || dy >= dst.h) continue;
        for (int x = 0; x < std::min(dst.w, src->w); ++x) px_set(dst, x, dy, px_get(*src, x, sy));
    }
    src->bits = 0;
}
static void CreateDIBitmap_(KCpu* c) {
    uint32_t bih = A(1);
    int w = (int32_t)rd32(bih + 4), h = (int32_t)rd32(bih + 8);
    auto b = bmp_make(w, std::abs(h), 32, true);
    if ((A(2) & 4) && A(3) && A(4)) set_dib_bits(*b, 0, b->h, A(3), A(4), A(5));
    Obj o; o.kind = K_BMP; o.bmp = b;
    ret(c, 6, obj_new(o));
}
static void SetDIBits_(KCpu* c) {
    Obj* o = obj(A(1), K_BMP);
    if (o && o->bmp) set_dib_bits(*o->bmp, (int)A(2), (int)A(3), A(4), A(5), A(6));
    ret(c, 7, A(3));
}
static void GetDIBits_(KCpu* c) {
    Obj* o = obj(A(1), K_BMP);
    uint32_t start = A(2), lines = A(3), bits = A(4), bi = A(5);
    if (!o || !o->bmp) { ret(c, 7, 0); return; }
    const Bmp& sb = *o->bmp;
    if (!bits) {   // just the format
        wr32(bi + 4, (uint32_t)sb.w); wr32(bi + 8, (uint32_t)sb.h); wr16(bi + 12, 1); wr16(bi + 14, (uint16_t)sb.bpp);
        wr32(bi + 16, 0); wr32(bi + 20, (uint32_t)(sb.stride * sb.h));
        ret(c, 7, (uint32_t)sb.h);
        return;
    }
    auto dst = dib_from_info(bi, A(6), false);
    dst->bits = bits;
    for (uint32_t y = 0; y < lines; ++y) {
        int sy = sb.h - 1 - (int)(start + y);                  // DIB lines from the bottom
        int dy = dst->topdown ? (int)y : dst->h - 1 - (int)y;
        if (sy < 0 || sy >= sb.h || dy < 0 || dy >= dst->h) continue;
        for (int x = 0; x < std::min(sb.w, dst->w); ++x) px_set(*dst, x, dy, px_get(sb, x, sy));
    }
    dst->bits = 0;
    ret(c, 7, lines);
}
static void stretch_dib(Dc* d, int x, int y, int w, int h, int sx, int sy, int sw, int sh, uint32_t bits, uint32_t bi, uint32_t usage, uint32_t rop) {
    auto src = dib_from_info(bi, usage, false);
    src->bits = bits;
    // a temporary memory DC on the DIB (DIB coordinates have y up from the bottom for bottom-up ones; a bitmap row()
    // already maps that, so source rectangles are in top-down terms)
    Obj o; o.kind = K_BMP; o.bmp = src;
    uint32_t hb = obj_new(o);
    Dc sd; sd.kind = 0; sd.bmp_h = hb;
    if (!src->topdown) sy = src->h - sy - sh;
    blit(d, x, y, w, h, &sd, sx, sy, sw, sh, rop);
    g_objs[hb].bmp->bits = 0;
    g_objs.erase(hb);
}
static void StretchDIBits_(KCpu* c) {
    if (Dc* d = dch(A(0))) stretch_dib(d, (int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4), (int32_t)A(5), (int32_t)A(6), (int32_t)A(7), (int32_t)A(8), A(9), A(10), A(11), A(12));
    ret(c, 13, A(8));
}
static void SetDIBitsToDevice_(KCpu* c) {
    // (hdc, x, y, w, h, sx, sy, startscan, lines, bits, bmi, usage)
    if (Dc* d = dch(A(0))) {
        int h = (int32_t)A(4), w = (int32_t)A(3);
        stretch_dib(d, (int32_t)A(1), (int32_t)A(2), w, h, (int32_t)A(5), (int32_t)A(6), w, h, A(9), A(10), A(11), 0x00CC0020);
    }
    ret(c, 12, A(8));
}
static void SetTextColor_(KCpu* c) { Dc* d = dch(A(0)); uint32_t o = d ? to_cref(d->text) : 0; if (d) d->text = cref(A(1)); ret(c, 2, o); }
static void SetBkColor_(KCpu* c) { Dc* d = dch(A(0)); uint32_t o = d ? to_cref(d->bk) : 0; if (d) d->bk = cref(A(1)); ret(c, 2, o); }
static void GetTextColor_(KCpu* c) { Dc* d = dch(A(0)); ret(c, 1, d ? to_cref(d->text) : 0); }
static void GetBkColor_(KCpu* c) { Dc* d = dch(A(0)); ret(c, 1, d ? to_cref(d->bk) : 0); }
static void SetBkMode_(KCpu* c) { Dc* d = dch(A(0)); int o = d ? d->bkmode : 0; if (d) d->bkmode = (int)A(1); ret(c, 2, (uint32_t)o); }
static void GetBkMode_(KCpu* c) { Dc* d = dch(A(0)); ret(c, 1, d ? (uint32_t)d->bkmode : 0); }
static void SetROP2_(KCpu* c) { Dc* d = dch(A(0)); int o = d ? d->rop2 : 0; if (d) d->rop2 = (int)A(1); ret(c, 2, (uint32_t)o); }
static void SetStretchBltMode_(KCpu* c) { Dc* d = dch(A(0)); int o = d ? d->stretch : 0; if (d) d->stretch = (int)A(1); ret(c, 2, (uint32_t)o); }
static void SetMapMode_(KCpu* c) { Dc* d = dch(A(0)); int o = d ? d->mapmode : 0; if (d) d->mapmode = (int)A(1); ret(c, 2, (uint32_t)o); }
static void GetMapMode_(KCpu* c) { Dc* d = dch(A(0)); ret(c, 1, d ? (uint32_t)d->mapmode : 1); }
static void SetTextAlign_(KCpu* c) { Dc* d = dch(A(0)); int o = d ? d->align : 0; if (d) d->align = (int)A(1); ret(c, 2, (uint32_t)o); }
static void SetViewportOrgEx_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d && A(3)) { wr32(A(3), (uint32_t)d->vx); wr32(A(3) + 4, (uint32_t)d->vy); }
    if (d) { d->vx = (int32_t)A(1); d->vy = (int32_t)A(2); }
    ret(c, 4, 1);
}
static void SetBrushOrgEx_(KCpu* c) { if (A(3)) { wr32(A(3), 0); wr32(A(3) + 4, 0); } ret(c, 4, 1); }
static void CreatePen_(KCpu* c) { Obj o; o.kind = K_PEN; o.pen.style = (int)A(0) & 15; o.pen.width = (int32_t)A(1); o.pen.color = cref(A(2)); ret(c, 3, obj_new(o)); }
static void CreatePenIndirect_(KCpu* c) { Obj o; o.kind = K_PEN; o.pen.style = (int)rd32(A(0)) & 15; o.pen.width = (int32_t)rd32(A(0) + 4); o.pen.color = cref(rd32(A(0) + 12)); ret(c, 1, obj_new(o)); }
static void CreateSolidBrush_(KCpu* c) { Obj o; o.kind = K_BRUSH; o.brush.color = cref(A(0)); ret(c, 1, obj_new(o)); }
static void CreateHatchBrush_(KCpu* c) { Obj o; o.kind = K_BRUSH; o.brush.color = cref(A(1)); ret(c, 2, obj_new(o)); }
static void CreatePatternBrush_(KCpu* c) {
    Obj o; o.kind = K_BRUSH;
    Obj* bo = obj(A(0), K_BMP);
    if (bo && bo->bmp) {
        // a copy of the bitmap (it may be deleted after)
        auto b = bmp_make(bo->bmp->w, bo->bmp->h, bo->bmp->bpp == 1 ? 1 : 32, true);
        for (int y = 0; y < b->h; ++y) for (int x = 0; x < b->w; ++x) px_set(*b, x, y, px_get(*bo->bmp, x, y));
        o.brush.style = 3; o.brush.pat = b;
    }
    ret(c, 1, obj_new(o));
}
static std::shared_ptr<Bmp> brush_copy(const Bmp& src) {   // a pattern brush keeps its own copy (the bitmap may be deleted)
    auto b = bmp_make(src.w, src.h, src.bpp == 1 ? 1 : 32, true);
    for (int y = 0; y < b->h; ++y) for (int x = 0; x < b->w; ++x) px_set(*b, x, y, px_get(src, x, y));
    return b;
}
static void CreateBrushIndirect_(KCpu* c) {   // LOGBRUSH: style, colour, hatch (or the pattern's bitmap)
    Obj o; o.kind = K_BRUSH;
    uint32_t st = rd32(A(0)), hatch = rd32(A(0) + 8);
    o.brush.style = st == 1 ? 1 : 0; o.brush.color = cref(rd32(A(0) + 4));
    if (st == 2) { o.brush.style = 2; o.brush.hatch = (int)hatch; }
    if (st == 3) {   // BS_PATTERN: a bitmap tiled (WWF With Authority!'s screen backgrounds)
        Obj* bo = obj(hatch, K_BMP);
        if (bo && bo->bmp) { o.brush.style = 3; o.brush.pat = brush_copy(*bo->bmp); }
    }
    if (st == 6 && hatch) {   // BS_DIBPATTERNPT: a packed DIB (header, colours, bits)
        uint32_t hs = rd32(hatch), bpp = rd16(hatch + 14), colors = hs >= 36 ? rd32(hatch + 32) : 0;
        if (!colors && bpp <= 8) colors = 1u << bpp;
        auto b = bmp_make((int32_t)rd32(hatch + 4), std::abs((int32_t)rd32(hatch + 8)), 32, true);
        set_dib_bits(*b, 0, b->h, hatch + hs + colors * 4, hatch, rd32(A(0) + 4) & 0xFFFF);
        o.brush.style = 3; o.brush.pat = b;
    }
    ret(c, 1, obj_new(o));
}
static void MoveToEx_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d && A(3)) { wr32(A(3), (uint32_t)d->curx); wr32(A(3) + 4, (uint32_t)d->cury); }
    if (d) { d->curx = (int32_t)A(1); d->cury = (int32_t)A(2); }
    ret(c, 4, 1);
}
static void LineTo_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) { line(d, d->curx, d->cury, (int32_t)A(1), (int32_t)A(2)); d->curx = (int32_t)A(1); d->cury = (int32_t)A(2); }
    ret(c, 3, 1);
}
static void Polyline_(KCpu* c) {
    Dc* d = dch(A(0));
    uint32_t p = A(1), n = A(2);
    for (uint32_t i = 1; d && i < n; ++i) line(d, (int32_t)rd32(p + 8 * (i - 1)), (int32_t)rd32(p + 8 * (i - 1) + 4), (int32_t)rd32(p + 8 * i), (int32_t)rd32(p + 8 * i + 4));
    ret(c, 3, 1);
}
static void Rectangle_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) {
        int l = (int32_t)A(1), t = (int32_t)A(2), r = (int32_t)A(3), b = (int32_t)A(4);
        Pen* p = dc_pen(d);
        int pw = p && p->style != 5 ? std::max(1, p->width) : 0;
        Brush* br = dc_brush(d);
        if (br && br->style != 1) fill_rect_rop(d, {l + pw, t + pw, r - pw, b - pw}, br, (uint8_t)(d->rop2 == 13 ? 0xF0 : 0xF0));
        if (pw) {
            Brush pb; pb.color = p->color;
            uint8_t op = d->rop2 == 7 ? 0x5A : d->rop2 == 6 ? 0x55 : 0xF0;
            fill_rect_rop(d, {l, t, r, t + pw}, &pb, op);
            fill_rect_rop(d, {l, b - pw, r, b}, &pb, op);
            fill_rect_rop(d, {l, t + pw, l + pw, b - pw}, &pb, op);
            fill_rect_rop(d, {r - pw, t + pw, r, b - pw}, &pb, op);
        }
    }
    ret(c, 5, 1);
}
static void Ellipse_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) {
        int l = (int32_t)A(1), t = (int32_t)A(2), r = (int32_t)A(3), b = (int32_t)A(4);
        Brush* br = dc_brush(d);
        Pen* p = dc_pen(d);
        double cx = (l + r) / 2.0, cy = (t + b) / 2.0, rx = (r - l) / 2.0, ry = (b - t) / 2.0;
        for (int y = t; y < b; ++y) {
            double dy = (y + 0.5 - cy) / ry;
            if (std::fabs(dy) > 1) continue;
            double hw = rx * std::sqrt(1 - dy * dy);
            int x0 = (int)std::lround(cx - hw), x1 = (int)std::lround(cx + hw);
            if (br && br->style != 1) fill_rect_rop(d, {x0, y, x1, y + 1}, br, 0xF0);
            if (p && p->style != 5) { Brush pb; pb.color = p->color; fill_rect_rop(d, {x0, y, x0 + 1, y + 1}, &pb, 0xF0); fill_rect_rop(d, {x1 - 1, y, x1, y + 1}, &pb, 0xF0); }
        }
    }
    ret(c, 5, 1);
}
static void BitBlt_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) blit(d, (int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4), dch(A(5)), (int32_t)A(6), (int32_t)A(7), (int32_t)A(3), (int32_t)A(4), A(8));
    ret(c, 9, 1);
}
static void StretchBlt_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) blit(d, (int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4), dch(A(5)), (int32_t)A(6), (int32_t)A(7), (int32_t)A(8), (int32_t)A(9), A(10));
    ret(c, 11, 1);
}
static void PatBlt_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) {
        int x = (int32_t)A(1), y = (int32_t)A(2), w = (int32_t)A(3), h = (int32_t)A(4);
        if (w < 0) { x += w; w = -w; }
        if (h < 0) { y += h; h = -h; }
        fill_rect_rop(d, {x, y, x + w, y + h}, dc_brush(d), (uint8_t)(A(5) >> 16));
    }
    ret(c, 6, 1);
}
static void TransparentBlt_(KCpu* c) {
    // (hdc, x, y, w, h, hsrc, sx, sy, sw, sh, transparent colour)
    Dc* d = dch(A(0));
    Dc* sd = dch(A(5));
    Target t, st;
    if (d && sd && dc_target(d, t) && dc_target(sd, st)) {
        int x = (int32_t)A(1), y = (int32_t)A(2), w = (int32_t)A(3), h = (int32_t)A(4), sx = (int32_t)A(6), sy = (int32_t)A(7), sw = (int32_t)A(8), sh = (int32_t)A(9);
        uint32_t key = cref(A(10));
        Rc dr = Rc{x, y, x + w, y + h}.off(t.ox, t.oy);
        for (const Rc& v : t.vis) {
            Rc a = dr & v;
            for (int yy = a.t; yy < a.b; ++yy) for (int xx = a.l; xx < a.r; ++xx) {
                int sxx = sx + (xx - dr.l) * sw / std::max(1, w) + st.ox, syy = sy + (yy - dr.t) * sh / std::max(1, h) + st.oy;
                if (sxx < 0 || syy < 0 || sxx >= st.b->w || syy >= st.b->h) continue;
                uint32_t p = px_get(*st.b, sxx, syy);
                if (p != key) px_set(*t.b, xx, yy, p);
            }
        }
        if (d->kind == 1) win_drawn(d->hwnd);
    }
    ret(c, 11, 1);
}
static void SetPixel_(KCpu* c) {
    Dc* d = dch(A(0));
    Target t;
    if (d && dc_target(d, t)) {
        int x = (int32_t)A(1) + t.ox + d->vx, y = (int32_t)A(2) + t.oy + d->vy;
        for (auto& v : t.vis) if (v.has(x, y)) { px_set(*t.b, x, y, cref(A(3))); break; }
        if (d->kind == 1) win_drawn(d->hwnd);
    }
    ret(c, 4, A(3));
}
static void GetPixel_(KCpu* c) {
    Dc* d = dch(A(0));
    Target t;
    uint32_t v = 0xFFFFFFFFu;
    if (d && dc_target(d, t)) {
        int x = (int32_t)A(1) + t.ox + d->vx, y = (int32_t)A(2) + t.oy + d->vy;
        if (x >= 0 && y >= 0 && x < t.b->w && y < t.b->h) v = to_cref(px_get(*t.b, x, y));
    }
    ret(c, 3, v);
}
// regions
static uint32_t rgn_new(Rgn g) { Obj o; o.kind = K_RGN; o.rgn = std::move(g); return obj_new(o); }
static void CreateRectRgn_(KCpu* c) {
    Rc r{(int32_t)A(0), (int32_t)A(1), (int32_t)A(2), (int32_t)A(3)};
    ret(c, 4, rgn_new(r.empty() ? Rgn{} : Rgn{r}));
}
static void CreateRectRgnIndirect_(KCpu* c) { Rc r = rd_rc(A(0)); ret(c, 1, rgn_new(r.empty() ? Rgn{} : Rgn{r})); }
static void SetRectRgn_(KCpu* c) {
    Obj* o = obj(A(0), K_RGN);
    Rc r{(int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4)};
    if (o) o->rgn = r.empty() ? Rgn{} : Rgn{r};
    ret(c, 5, 1);
}
static uint32_t rgn_type(const Rgn& g) { return g.empty() ? 1 : g.size() == 1 ? 2 : 3; }
static void CombineRgn_(KCpu* c) {
    Obj* d = obj(A(0), K_RGN);
    Obj* a = obj(A(1), K_RGN);
    Obj* b = obj(A(2), K_RGN);
    if (!d || !a) { ret(c, 4, 0); return; }
    Rgn ra = a->rgn, rb = b ? b->rgn : Rgn{}, out;
    switch (A(3)) {
    case 1: out = rgn_and(ra, rb); break;
    case 2: out = rgn_or(ra, rb); break;
    case 3: out = rgn_or(rgn_diff(ra, rb), rgn_diff(rb, ra)); break;
    case 4: out = rgn_diff(ra, rb); break;
    default: out = ra; break;
    }
    d->rgn = out;
    ret(c, 4, rgn_type(out));
}
static void OffsetRgn_(KCpu* c) { Obj* o = obj(A(0), K_RGN); if (o) for (auto& r : o->rgn) r = r.off((int32_t)A(1), (int32_t)A(2)); ret(c, 3, o ? rgn_type(o->rgn) : 0); }
static void PtInRegion_(KCpu* c) { Obj* o = obj(A(0), K_RGN); bool in = false; if (o) for (auto& r : o->rgn) if (r.has((int32_t)A(1), (int32_t)A(2))) in = true; ret(c, 3, in); }
static void GetRgnBox_(KCpu* c) { Obj* o = obj(A(0), K_RGN); wr_rc(A(1), o ? rgn_box(o->rgn) : Rc{}); ret(c, 2, o ? rgn_type(o->rgn) : 0); }
static void SelectClipRgn_(KCpu* c) {
    Dc* d = dch(A(0));
    Obj* o = obj(A(1), K_RGN);
    if (d) { if (o) { d->clip_user = o->rgn; d->has_clip = true; } else { d->clip_user.clear(); d->has_clip = false; } }
    ret(c, 2, o ? rgn_type(o->rgn) : 2);
}
static void IntersectClipRect_(KCpu* c) {
    Dc* d = dch(A(0));
    if (!d) { ret(c, 5, 0); return; }
    Rc r{(int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4)};
    if (!d->has_clip) { d->clip_user = {r}; d->has_clip = true; }
    else d->clip_user = rgn_and(d->clip_user, {r});
    ret(c, 5, rgn_type(d->clip_user));
}
static void ExcludeClipRect_(KCpu* c) {
    Dc* d = dch(A(0));
    if (!d) { ret(c, 5, 0); return; }
    Rc r{(int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4)};
    if (!d->has_clip) { d->clip_user = {Rc{-100000, -100000, 100000, 100000}}; d->has_clip = true; }
    d->clip_user = rgn_diff(d->clip_user, {r});
    ret(c, 5, rgn_type(d->clip_user));
}
static void GetClipBox_(KCpu* c) {
    Dc* d = dch(A(0));
    Target t;
    Rc r;
    if (d && dc_target(d, t)) r = rgn_box(t.vis).off(-t.ox, -t.oy);
    wr_rc(A(1), r);
    ret(c, 2, r.empty() ? 1 : 2);
}
// more regions (WWF With Authority!)
static Rgn rgn_polygon(const std::vector<std::pair<int, int>>& pts, bool winding) {
    // scan lines: the spans inside the polygon on each row, then rows with the same spans joined into one rect
    Rgn out;
    if (pts.size() < 3) return out;
    int top = pts[0].second, bot = pts[0].second;
    for (auto& p : pts) { top = std::min(top, p.second); bot = std::max(bot, p.second); }
    std::vector<std::pair<int, int>> prev;   // the last row's spans
    std::vector<int> prev_start;
    auto flush = [&](int y) {
        for (size_t i = 0; i < prev.size(); ++i) out.push_back(Rc{prev[i].first, prev_start[i], prev[i].second, y});
        prev.clear(); prev_start.clear();
    };
    for (int y = top; y < bot; ++y) {
        double cy = y + 0.5;
        std::vector<std::pair<double, int>> xs;   // crossings and their directions
        for (size_t i = 0; i < pts.size(); ++i) {
            auto a = pts[i], b = pts[(i + 1) % pts.size()];
            if (a.second == b.second) continue;
            int dir = b.second > a.second ? 1 : -1;
            if (dir < 0) std::swap(a, b);
            if (cy < a.second || cy >= b.second) continue;
            xs.push_back({a.first + (cy - a.second) * (b.first - a.first) / (double)(b.second - a.second), dir});
        }
        std::sort(xs.begin(), xs.end());
        std::vector<std::pair<int, int>> spans;
        int wind = 0;
        for (size_t i = 0; i + 1 <= xs.size(); ++i) {
            wind = winding ? wind + xs[i].second : wind ^ 1;
            if (i + 1 < xs.size() && wind != 0) {
                int l = (int)std::lround(xs[i].first), r = (int)std::lround(xs[i + 1].first);
                if (r > l) {
                    if (!spans.empty() && spans.back().second >= l) spans.back().second = std::max(spans.back().second, r);
                    else spans.push_back({l, r});
                }
            }
        }
        if (spans != prev) {
            flush(y);
            prev = spans; prev_start.assign(spans.size(), y);
        }
    }
    flush(bot);
    return out;
}
static void CreatePolygonRgn_(KCpu* c) {   // (points, count, fill mode: 1 alternate, 2 winding)
    std::vector<std::pair<int, int>> pts;
    for (uint32_t i = 0; i < A(1); ++i) pts.push_back({(int32_t)rd32(A(0) + 8 * i), (int32_t)rd32(A(0) + 8 * i + 4)});
    ret(c, 3, rgn_new(rgn_polygon(pts, A(2) == 2)));
}
static void FillRgn_(KCpu* c) {   // (hdc, hrgn, hbrush)
    Dc* d = dch(A(0));
    Obj* o = obj(A(1), K_RGN);
    if (d && o) { Brush b = brush_arg(A(2)); if (b.style != 1) for (const Rc& r : o->rgn) fill_rect_rop(d, r, &b, 0xF0); }
    ret(c, 3, d && o);
}
static void FrameRgn_(KCpu* c) {   // (hdc, hrgn, hbrush, width, height): the region less itself shrunk by the frame's size
    Dc* d = dch(A(0));
    Obj* o = obj(A(1), K_RGN);
    if (d && o) {
        int fw = std::max(1, (int32_t)A(3)), fh = std::max(1, (int32_t)A(4));
        Rgn inner = o->rgn;
        for (int k = 0; k < 4; ++k) {
            Rgn moved = o->rgn;
            for (auto& r : moved) r = r.off(k == 0 ? fw : k == 1 ? -fw : 0, k == 2 ? fh : k == 3 ? -fh : 0);
            inner = rgn_and(inner, moved);
        }
        Brush b = brush_arg(A(2));
        for (const Rc& r : rgn_diff(o->rgn, inner)) fill_rect_rop(d, r, &b, 0xF0);
    }
    ret(c, 5, d && o);
}
static void GetClipRgn_(KCpu* c) {   // 1 with the DC's own clipping copied, 0 when it has none
    Dc* d = dch(A(0));
    Obj* o = obj(A(1), K_RGN);
    if (!d || !o) { ret(c, 2, (uint32_t)-1); return; }
    if (!d->has_clip) { ret(c, 2, 0); return; }
    o->rgn = d->clip_user;
    ret(c, 2, 1);
}
// MaskBlt: where the mask bitmap's bit is 1 the foreground raster operation, else the background one
// (MAKEROP4(fore, back) = back << 8 in the top byte, fore below)
static void MaskBlt_(KCpu* c) {
    Dc* d = dch(A(0));
    Dc* sd = dch(A(5));
    int x = (int32_t)A(1), y = (int32_t)A(2), w = (int32_t)A(3), h = (int32_t)A(4), sx = (int32_t)A(6), sy = (int32_t)A(7);
    Obj* mo = obj(A(8), K_BMP);
    int mx = (int32_t)A(9), my = (int32_t)A(10);
    uint32_t rop = A(11), fore = rop & 0xFFFFFF, back = ((rop >> 8) & 0xFF0000) | (rop & 0xFFFF);
    if (!d) { ret(c, 12, 0); return; }
    if (!mo || !mo->bmp) { blit(d, x, y, w, h, sd, sx, sy, w, h, fore); ret(c, 12, 1); return; }
    // row by row: runs of the same mask bit as one blit each
    const Bmp& m = *mo->bmp;
    for (int yy = 0; yy < h; ++yy) {
        int xx = 0;
        while (xx < w) {
            auto bit = [&](int px) { int ax = mx + px, ay = my + yy; return ax >= 0 && ay >= 0 && ax < m.w && ay < m.h && px_get(m, ax, ay) != 0; };
            bool on = bit(xx);
            int e = xx + 1;
            while (e < w && bit(e) == on) ++e;
            uint32_t r = on ? fore : back;
            if ((r >> 16) != 0xAA) blit(d, x + xx, y + yy, e - xx, 1, sd, sx + xx, sy + yy, e - xx, 1, r);   // (0xAA: the destination kept)
            xx = e;
        }
    }
    ret(c, 12, 1);
}
static void GetTextAlign_(KCpu* c) { Dc* d = dch(A(0)); ret(c, 1, d ? (uint32_t)d->align : 0xFFFFFFFF); }
static void GetTextExtentExPointA_(KCpu* c) {   // (hdc, str, n, max extent, &fit, widths, &size)
    Dc* d = dch(A(0));
    FontFace* f = face_for(d ? dc_font(d) : Font{});
    const char* s = (const char*)KMEM + A(1);
    int n = (int32_t)A(2), maxw = (int32_t)A(3), fit = 0;
    for (int i = 1; i <= n; ++i) {
        int wi = text_width(f, s, i);
        if (A(5)) wr32(A(5) + 4 * (uint32_t)(i - 1), (uint32_t)wi);
        if (wi <= maxw) fit = i;
    }
    if (A(4)) wr32(A(4), (uint32_t)fit);
    if (A(6)) { wr32(A(6), (uint32_t)text_width(f, s, n)); wr32(A(6) + 4, (uint32_t)text_height(f)); }
    ret(c, 7, 1);
}
static void GetTabbedTextExtentA_(KCpu* c) {   // (hdc, str, n, tab count, tab stops) -> height << 16 | width
    Dc* d = dch(A(0));
    FontFace* f = face_for(d ? dc_font(d) : Font{});
    const char* s = (const char*)KMEM + A(1);
    int n = (int32_t)A(2), tab = 8 * std::max(1, text_width(f, "x", 1)), wsum = 0, start = 0;
    if (A(3) == 1 && A(4)) tab = std::max(1, (int32_t)rd32(A(4)));
    for (int i = 0; i <= n; ++i) {
        if (i == n || s[i] == '\t') {
            wsum += text_width(f, s + start, i - start);
            if (i < n) wsum = (wsum / tab + 1) * tab;
            start = i + 1;
        }
    }
    ret(c, 5, ((uint32_t)text_height(f) << 16) | ((uint32_t)wsum & 0xFFFF));
}
static void IsChild_(KCpu* c) {
    uint32_t parent = A(0);
    Win* w = win(A(1));
    while (w && is_child(*w)) { if (w->parent == parent) { ret(c, 2, 1); return; } w = win(w->parent); }
    ret(c, 2, 0);
}
static void GetWindowPlacement_(KCpu* c) {   // WINDOWPLACEMENT: length, flags, show, min, max, normal rect
    uint32_t p = A(1), h = A(0);
    Win* w = win(h);
    if (!w) { ret(c, 2, 0); return; }
    int sx, sy, tx, ty;
    origin(h, sx, sy, tx, ty);
    wr32(p, 44); wr32(p + 4, 0); wr32(p + 8, 1);
    for (int k = 12; k < 28; k += 4) wr32(p + (uint32_t)k, 0xFFFFFFFF);
    wr_rc(p + 28, {sx, sy, sx + w->w, sy + w->h});
    ret(c, 2, 1);
}
static void SetWindowPlacement_(KCpu* c) {
    uint32_t p = A(1);
    Rc r = rd_rc(p + 28);
    if (win(A(0))) move(A(0), r.l, r.t, r.r - r.l, r.b - r.t, true, true, true);
    ret(c, 2, 1);
}
// a bitmap from the program's resources (a DIB: header, colours, bits)
static void LoadBitmapA_(KCpu* c) {
    uint32_t mod = A(0), name = A(1);
    if (!mod) { ret(c, 2, 0); return; }   // (the system's own bitmaps: none)
    uint32_t hr = resource_find(mod, name, 2), size = 0;
    uint32_t data = hr ? resource_data(mod, hr, &size) : 0;
    if (!data || size < 40) { ret(c, 2, 0); return; }
    uint32_t hs = rd32(data);
    int w = (int32_t)rd32(data + 4), h = (int32_t)rd32(data + 8), bpp = rd16(data + 14);
    uint32_t colors = hs >= 36 ? rd32(data + 32) : 0;
    if (!colors && bpp <= 8) colors = 1u << bpp;
    uint32_t comp = hs >= 20 ? rd32(data + 16) : 0;
    uint32_t bits = data + hs + colors * 4 + (comp == 3 ? 12 : 0);
    auto b = bmp_make(w, std::abs(h), 32, true);
    set_dib_bits(*b, 0, b->h, bits, data, 0);
    Obj o; o.kind = K_BMP; o.bmp = b;
    ret(c, 2, obj_new(o));
}
// text
static void TextOutA_(KCpu* c) {
    Dc* d = dch(A(0));
    if (d) text_out(d, (int32_t)A(1), (int32_t)A(2), (const char*)KMEM + A(3), (int32_t)A(4), nullptr);
    ret(c, 5, 1);
}
static void ExtTextOutA_(KCpu* c) {
    Dc* d = dch(A(0));
    uint32_t opt = A(3);
    if (d) {
        Rc r;
        bool has_r = A(4) != 0;
        if (has_r) r = rd_rc(A(4));
        if (has_r && (opt & 2)) { Brush b; b.color = d->bk; fill_rect_rop(d, r, &b, 0xF0); }
        if (A(5) && A(6)) text_out(d, (int32_t)A(1), (int32_t)A(2), (const char*)KMEM + A(5), (int32_t)A(6), has_r && (opt & 4) ? &r : nullptr, !(has_r && (opt & 2)));
    }
    ret(c, 8, 1);
}
static void GetTextExtentPoint32A_(KCpu* c) {
    Dc* d = dch(A(0));
    FontFace* f = face_for(d ? dc_font(d) : Font{});
    wr32(A(3), (uint32_t)text_width(f, (const char*)KMEM + A(1), (int32_t)A(2)));
    wr32(A(3) + 4, (uint32_t)text_height(f));
    ret(c, 4, 1);
}
static void GetTextMetricsA_(KCpu* c) {
    Dc* d = dch(A(0));
    Font fnt = d ? dc_font(d) : Font{};
    FontFace* f = face_for(fnt);
    uint32_t p = A(1);
    for (uint32_t k = 0; k < 56; ++k) wr8(p + k, 0);
    const char* az = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    int avg = (text_width(f, az, 52) / 26 + 1) / 2;
    wr32(p, (uint32_t)text_height(f)); wr32(p + 4, (uint32_t)f->ascent); wr32(p + 8, (uint32_t)f->descent);
    wr32(p + 12, (uint32_t)std::max(0, text_height(f) - (int)std::lround(f->scale * 2048 * 0.0))); wr32(p + 16, 0);
    wr32(p + 20, (uint32_t)avg); wr32(p + 24, (uint32_t)(avg * 2)); wr32(p + 28, (uint32_t)fnt.weight);
    wr8(p + 44, 32); wr8(p + 45, 255); wr8(p + 46, '?'); wr8(p + 47, ' ');
    wr8(p + 48, fnt.italic); wr8(p + 49, fnt.underline); wr8(p + 51, 0x26); wr8(p + 52, 0);
    ret(c, 2, 1);
}
static void GetTextFaceA_(KCpu* c) {
    Dc* d = dch(A(0));
    std::string f = d ? dc_font(d).face : "";
    if (f.empty()) f = "Arial";
    if (A(1) && A(2)) gputs(A(2), f.substr(0, A(1) - 1));
    ret(c, 3, (uint32_t)f.size());
}
static void GdiFlush_(KCpu* c) { ret(c, 0, 1); }

// ================================================================== PlaySound
struct Sound { std::vector<float> lr; size_t pos = 0; bool loop = false; };
static std::mutex g_snd_mu;
static std::shared_ptr<Sound> g_snd;
static void snd_mix(float* lr, int frames) {
    std::lock_guard<std::mutex> lk(g_snd_mu);
    if (!g_snd) return;
    for (int i = 0; i < frames; ++i) {
        if (g_snd->pos >= g_snd->lr.size()) {
            if (g_snd->loop && !g_snd->lr.empty()) g_snd->pos = 0;
            else { g_snd.reset(); return; }
        }
        lr[2 * i] += g_snd->lr[g_snd->pos];
        lr[2 * i + 1] += g_snd->lr[g_snd->pos + 1];
        g_snd->pos += 2;
    }
}
static std::shared_ptr<Sound> wav_decode(const uint8_t* p, size_t n) {
    if (n < 12 || memcmp(p, "RIFF", 4) || memcmp(p + 8, "WAVE", 4)) return nullptr;
    int fmt = 0, ch = 1, rate = 22050, bits = 16;
    const uint8_t* data = nullptr;
    size_t dlen = 0;
    for (size_t o = 12; o + 8 <= n;) {
        uint32_t len;
        memcpy(&len, p + o + 4, 4);
        if (!memcmp(p + o, "fmt ", 4) && len >= 16) {
            fmt = p[o + 8] | (p[o + 9] << 8); ch = p[o + 10] | (p[o + 11] << 8);
            memcpy(&rate, p + o + 12, 4); bits = p[o + 22] | (p[o + 23] << 8);
        } else if (!memcmp(p + o, "data", 4)) { data = p + o + 8; dlen = std::min((size_t)len, n - o - 8); }
        o += 8 + len + (len & 1);
    }
    if (!data || fmt != 1 || ch < 1 || rate <= 0 || (bits != 8 && bits != 16)) return nullptr;
    size_t bpf = (size_t)ch * bits / 8, frames = dlen / bpf;
    auto s = std::make_shared<Sound>();
    size_t out = (size_t)((double)frames * 44100 / rate);
    s->lr.resize(out * 2);
    auto sample = [&](size_t f, int c2) -> float {
        if (f >= frames) f = frames - 1;
        const uint8_t* q = data + f * bpf + (size_t)std::min(c2, ch - 1) * bits / 8;
        return bits == 8 ? (q[0] - 128) / 128.0f : (int16_t)(q[0] | (q[1] << 8)) / 32768.0f;
    };
    for (size_t i = 0; i < out; ++i) {
        double t = (double)i * rate / 44100;
        size_t f = (size_t)t;
        float k = (float)(t - f);
        for (int c2 = 0; c2 < 2; ++c2) s->lr[2 * i + c2] = (sample(f, c2) * (1 - k) + sample(f + 1, c2) * k) * 0.8f;
    }
    return s;
}
static void PlaySoundA_(KCpu* c) {
    uint32_t name = A(0), mod = A(1), fl = A(2);
    static bool added = false;
    if (!added) { audio_add_source(snd_mix); added = true; }
    if (!name || (fl & 0x40)) { std::lock_guard<std::mutex> lk(g_snd_mu); g_snd.reset(); ret(c, 3, 1); return; }
    std::shared_ptr<Sound> s;
    if ((fl & 0x40004) == 0x40004) {   // SND_RESOURCE
        uint32_t size = 0;
        uint32_t r = resource_find(mod, name, (uint32_t)gstrdup("WAVE"));
        uint32_t p = r ? resource_data(mod, r, &size) : 0;
        if (p) s = wav_decode(KMEM + p, size);
    } else if (fl & 4) {               // SND_MEMORY
        uint32_t len = rd32(name + 4) + 8;
        s = wav_decode(KMEM + name, len);
    } else {
        std::string path = host_path(gstr(name));
        if (FILE* f = path.empty() ? nullptr : fopen(path.c_str(), "rb")) {
            std::vector<uint8_t> buf;
            uint8_t tmp[65536];
            size_t k;
            while ((k = fread(tmp, 1, sizeof tmp, f)) > 0) buf.insert(buf.end(), tmp, tmp + k);
            fclose(f);
            s = wav_decode(buf.data(), buf.size());
        }
    }
    if (!s) { ret(c, 3, 0); return; }
    s->loop = (fl & 8) != 0;
    {
        std::lock_guard<std::mutex> lk(g_snd_mu);
        if ((fl & 0x10) && g_snd) { ret(c, 3, 0); return; }   // SND_NOSTOP
        g_snd = s;
    }
    ret(c, 3, 1);
}

// ================================================================== open / save file dialogs: a list of the saved files
static std::vector<std::string> list_files(const std::string& ext) {
    std::set<std::string> names;
    for (const std::string& dir : {g_proc.save_dir, g_proc.game_dir}) {
        if (DIR* d = opendir(dir.c_str())) {
            while (dirent* e = readdir(d)) {
                std::string n = e->d_name;
                if (n.size() <= ext.size() + 1) continue;
                std::string tail = n.substr(n.size() - ext.size());
                for (auto& ch : tail) ch = (char)tolower((unsigned char)ch);
                if (n[n.size() - ext.size() - 1] == '.' && tail == ext) names.insert(n);
            }
            closedir(d);
        }
    }
    return std::vector<std::string>(names.begin(), names.end());
}
static std::string filter_ext(uint32_t ofn) {
    std::string ext;
    uint32_t def = rd32(ofn + 60);
    if (def) ext = gstr(def);
    uint32_t flt = rd32(ofn + 12);
    if (ext.empty() && flt) {   // "Saved Games\0*.sav\0"
        std::string pat = gstr(flt + (uint32_t)gstr(flt).size() + 1);
        size_t dot = pat.rfind('.');
        if (dot != std::string::npos && pat.find('*', dot) == std::string::npos) ext = pat.substr(dot + 1);
        size_t semi = ext.find(';');
        if (semi != std::string::npos) ext = ext.substr(0, semi);
    }
    for (auto& ch : ext) ch = (char)tolower((unsigned char)ch);
    return ext;
}
static uint32_t file_dialog(KCpu* c, bool save) {
    (void)c;
    uint32_t ofn = A(0);
    std::string ext = filter_ext(ofn);
    std::vector<std::string> files = list_files(ext.empty() ? "sav" : ext);
    std::vector<Choice> ch;
    for (size_t i = 0; i < files.size() && i < 9; ++i) ch.push_back({files[i], (uint32_t)(100 + i)});
    std::string newname;
    if (save) {
        for (int k = 1; k < 1000; ++k) {
            std::string n = "Save " + std::to_string(k) + "." + (ext.empty() ? "sav" : ext);
            if (std::find(files.begin(), files.end(), n) == files.end()) { newname = n; break; }
        }
        ch.insert(ch.begin(), {"New save (" + newname + ")", 99});
    }
    ch.push_back({"Cancel", 2});
    std::string title = rd32(ofn + 48) ? gstr(rd32(ofn + 48)) : (save ? "Save Game" : "Load Game");
    if (!save && files.empty()) { choice_box(rd32(ofn + 4), title, "There are no saved games yet.", {{"OK", 1}}, false); return 0; }
    uint32_t r = choice_box(rd32(ofn + 4), title, save ? "Save as:" : "Pick a saved game:", ch, true);
    std::string pick;
    if (r == 99) pick = newname;
    else if (r >= 100 && r - 100 < files.size()) pick = files[r - 100];
    else return 0;
    std::string full = "C:\\Game\\" + pick;
    uint32_t buf = rd32(ofn + 28), max = rd32(ofn + 32);
    if (buf && max > full.size()) gputs(buf, full);
    if (uint32_t t = rd32(ofn + 36)) if (rd32(ofn + 40) > pick.size()) gputs(t, pick);
    wr16(ofn + 56, 8);
    size_t dot = full.rfind('.');
    wr16(ofn + 58, (uint16_t)(dot == std::string::npos ? full.size() : dot + 1));
    log("gui: file dialog -> %s", full.c_str());
    return 1;
}
static void GetOpenFileNameA_(KCpu* c) { ret(c, 1, file_dialog(c, false)); }
static void GetSaveFileNameA_(KCpu* c) { ret(c, 1, file_dialog(c, true)); }
static void CommDlgExtendedError_(KCpu* c) { ret(c, 0, 0); }

} // namespace

// A character of the built-in font for the rest of the runtime (rt_vcl.cpp: glyphs a program asks Windows to draw
// for its own font textures). [height] as a LOGFONT's. The coverage is w * h bytes, 0..255; (xoff, yoff) is its
// top left from the pen position on the baseline (yoff negative above it).
bool builtin_glyph(int height, bool bold, uint32_t cp, BuiltinGlyph* out) {
    Font f;
    f.height = height;
    f.weight = bold ? 700 : 400;
    FontFace* fc = face_for(f);
    Glyph& g = glyph(fc, cp);
    out->w = g.w; out->h = g.h; out->xoff = g.xoff; out->yoff = g.yoff; out->advance = g.adv;
    out->coverage = g.a.empty() ? nullptr : g.a.data();
    out->ascent = fc->ascent; out->descent = fc->descent;
    return true;
}

// ================================================================== for DirectDraw (rt_ddraw.cpp)
void gui_set_fullscreen(bool (*src)(uint32_t* screen, int w, int h)) { g_fullscreen_src = src; g_screen_dirty = true; }
void gui_set_screen_bpp(int bpp) { g_screen_bpp = bpp; }
void gui_set_screen_size(int w, int h) {
    if (w <= 0 || h <= 0 || (w == g_sw && h == g_sh)) return;
    g_sw = w; g_sh = h;
    user32_screen_size(w, h);
    g_screen_dirty = true;
}
void gui_post_message(uint32_t h, uint32_t m, uint32_t wp, uint32_t lp) { post(h, m, wp, lp); }
// while a film plays the game reads no messages: this keeps the input coming, and says when the screen has been tapped
bool gui_film_poll() {
    kplat::poll();
    static uint32_t was = ~0u;
    int x, y;
    mouse_cursor(&x, &y);
    uint32_t b = mouse_buttons();
    bool tapped = (b & 1) && !(was & 1);
    was = b;
    return tapped || kplat::quit_requested();
}
void gui_frame_ready() { g_screen_dirty = true; present_tick(); }   // a DirectDraw flip: shown at the next tick
// A DC drawing into a DirectDraw surface's pixels (top-down, `stride` bytes a row); pal: 256 0x00RRGGBB for 8 bits
uint32_t gui_surface_dc(uint32_t bits, int w, int h, int bpp, int stride, const uint32_t* pal, uint32_t rmask, uint32_t gmask, uint32_t bmask) {
    auto b = std::make_shared<Bmp>();
    b->w = w; b->h = h; b->bpp = bpp; b->stride = stride; b->bits = bits; b->topdown = true; b->dib = true; b->ddraw = true;
    if (bpp == 16 || bpp == 32) { b->rmask = rmask; b->gmask = gmask; b->bmask = bmask; }
    if (bpp <= 8 && pal) b->pal.assign(pal, pal + 256);
    Obj o; o.kind = K_BMP; o.bmp = b;
    uint32_t hb = obj_new(o);
    Dc* d = new Dc();
    d->kind = 0;
    uint32_t hdc = dc_new(d);
    d->bmp_h = hb;
    return hdc;
}
void gui_surface_dc_release(uint32_t hdc) {
    Dc* d = dch(hdc);
    if (!d) return;
    if (Obj* o = obj(d->bmp_h, K_BMP)) { o->bmp->bits = 0; g_objs.erase(d->bmp_h); }   // the pixels are the surface's
    dc_free(hdc);
}

// ================================================================== setup
// gdi32 on its own (device contexts, bitmaps, drawing and the stock objects), without this file's windows: for a
// program that draws its game with Direct3D but makes its pictures with GDI bitmaps (Delphi's TBitmap: GameMaker 8)
static bool g_gdi_ready = false;
static void register_gdi() {
    if (g_gdi_ready) return;
    g_gdi_ready = true;
    // stock objects
    auto brush = [](int style, uint32_t rgb) { Obj o; o.kind = K_BRUSH; o.brush.style = style; o.brush.color = rgb; o.stock = true; return obj_new(o); };
    auto pen = [](int style, uint32_t rgb) { Obj o; o.kind = K_PEN; o.pen.style = style; o.pen.color = rgb; o.stock = true; return obj_new(o); };
    auto font = [](int h, int wt) { Obj o; o.kind = K_FONT; o.font.height = h; o.font.weight = wt; o.stock = true; return obj_new(o); };
    g_stock[0] = brush(0, 0xFFFFFF); g_stock[1] = brush(0, 0xC0C0C0); g_stock[2] = brush(0, 0x808080); g_stock[3] = brush(0, 0x404040);
    g_stock[4] = brush(0, 0); g_stock[5] = brush(1, 0); g_stock[6] = pen(0, 0xFFFFFF); g_stock[7] = pen(0, 0); g_stock[8] = pen(5, 0);
    g_stock[10] = font(-13, 400); g_stock[11] = font(-13, 400); g_stock[12] = font(-13, 400); g_stock[13] = font(16, 700);
    g_stock[14] = font(-13, 400); g_stock[16] = font(-13, 400); g_stock[17] = font(-11, 400); g_stock[18] = brush(0, 0xFFFFFF); g_stock[19] = pen(0, 0);
    { Obj o; o.kind = K_BMP; o.bmp = bmp_make(1, 1, 1, true); o.stock = true; g_default_bitmap = obj_new(o); }
#define G(n) reg_import("gdi32.dll", #n, n##_)
    G(CreatePolygonRgn); G(FillRgn); G(FrameRgn); G(GetClipRgn); G(MaskBlt); G(GetTextAlign); G(GetTextExtentExPointA);
    G(GetStockObject); G(CreateFontA); G(CreateFontIndirectA); G(GetDeviceCaps); G(GetObjectA); G(DeleteObject);
    G(CreateCompatibleDC); G(DeleteDC); G(SelectObject); G(GetCurrentObject); G(CreateDIBSection); G(CreateBitmap);
    G(CreateCompatibleBitmap); G(CreateDIBitmap); G(SetDIBits); G(GetDIBits); G(StretchDIBits); G(SetDIBitsToDevice);
    G(SetTextColor); G(SetBkColor); G(GetTextColor); G(GetBkColor); G(SetBkMode); G(GetBkMode); G(SetROP2);
    G(SetStretchBltMode); G(SetMapMode); G(GetMapMode); G(SetTextAlign); G(SetViewportOrgEx); G(SetBrushOrgEx);
    G(CreatePen); G(CreatePenIndirect); G(CreateSolidBrush); G(CreateHatchBrush); G(CreatePatternBrush); G(CreateBrushIndirect);
    G(MoveToEx); G(LineTo); G(Polyline); G(Rectangle); G(Ellipse); G(BitBlt); G(StretchBlt); G(PatBlt); G(SetPixel); G(GetPixel);
    G(CreateRectRgn); G(CreateRectRgnIndirect); G(SetRectRgn); G(CombineRgn); G(OffsetRgn); G(PtInRegion); G(GetRgnBox);
    G(SelectClipRgn); G(IntersectClipRect); G(ExcludeClipRect); G(GetClipBox); G(TextOutA); G(ExtTextOutA);
    G(GetTextExtentPoint32A); G(GetTextMetricsA); G(GetTextFaceA); G(GdiFlush);
    reg_import("gdi32.dll", "GetTextExtentPointA", GetTextExtentPoint32A_);
    reg_import("gdi32.dll", "SetPixelV", SetPixel_);
    reg_import("gdi32.dll", "GetObject", GetObjectA_);
#undef G
    reg_import("msimg32.dll", "TransparentBlt", TransparentBlt_);
}
void register_gdi_only() {
    register_gdi();
    reg_import("gdi32.dll", "GetObjectW", GetObjectA_);   // (the same for bitmaps, pens and brushes)
    log("gdi: bitmaps and drawing in memory");
}

void register_gui(int screen_w, int screen_h) {
    g_sw = screen_w; g_sh = screen_h;
    user32_screen_size(g_sw, g_sh);
    g_proc_def = reg_thunk("user32.dll!DefWindowProcA (gui)", DefWindowProcA_);
    g_proc_dlg = reg_thunk("user32.dll!DefDlgProcA (gui)", DefDlgProcA_);
    g_proc_ctl = reg_thunk("gui: built-in controls", CtlProc_);
    g_proc_builtin_dlg = reg_thunk("gui: built-in dialogs", BuiltinDlgProc_);
    register_gdi();
    g_ctl_font = obj_new([] { Obj o; o.kind = K_FONT; o.font.height = -11; o.font.weight = 400; o.stock = true; return o; }());
    g_last_tick = g_last_full = std::chrono::steady_clock::now();
#define U(n) reg_import("user32.dll", #n, n##_)
    U(RegisterClassA); U(RegisterClassExA); U(CreateWindowExA); U(DestroyWindow); U(ShowWindow); U(UpdateWindow); U(BringWindowToTop);
    U(SetFocus); U(GetFocus); U(SetTimer); U(KillTimer); U(GetMessageA); U(PeekMessageA); U(TranslateMessage); U(DispatchMessageA);
    U(SendMessageA); U(PostMessageA); U(PostQuitMessage); U(CallWindowProcA); U(TranslateAcceleratorA); U(IsDialogMessageA);
    U(GetDesktopWindow); U(GetClientRect); U(GetWindowRect); U(ScreenToClient); U(ClientToScreen); U(MapWindowPoints);
    U(GetWindowLongA); U(SetWindowLongA); U(GetParent); U(IsWindow); U(IsWindowVisible); U(IsWindowEnabled); U(EnableWindow);
    U(GetActiveWindow); U(SetActiveWindow); U(InvalidateRect); U(ValidateRect); U(RedrawWindow); U(BeginPaint); U(EndPaint);
    U(GetDC); U(ReleaseDC); U(MoveWindow); U(SetWindowPos); U(GetWindowTextA); U(GetWindowTextLengthA); U(SetWindowTextA);
    U(GetDlgItem); U(GetDlgItemTextA); U(SetDlgItemTextA); U(SendDlgItemMessageA); U(CheckDlgButton); U(IsDlgButtonChecked);
    U(GetDlgCtrlID); U(CreateDialogParamA); U(CreateDialogIndirectParamA); U(DialogBoxParamA); U(DialogBoxIndirectParamA);
    U(EndDialog); U(GetDialogBaseUnits); U(MapDialogRect); U(MessageBoxA); U(MessageBeep); U(LoadIconA); U(LoadCursorA);
    U(SetCursor); U(ShowCursor); U(SetCapture); U(ReleaseCapture); U(GetCapture); U(GetSystemMetrics); U(GetSysColor);
    U(GetSysColorBrush); U(SetScrollRange); U(GetScrollRange); U(SetScrollPos); U(GetScrollPos); U(ShowScrollBar);
    U(SetScrollInfo); U(GetScrollInfo); U(SetRect); U(SetRectEmpty); U(CopyRect); U(OffsetRect); U(InflateRect);
    U(IntersectRect); U(UnionRect); U(SubtractRect); U(PtInRect); U(IsRectEmpty); U(EqualRect); U(FillRect); U(FrameRect);
    U(InvertRect); U(DrawTextA); U(DrawEdge); U(LoadStringA);
    reg_import("user32.dll", "DefWindowProcA", DefWindowProcA_);
    reg_import("user32.dll", "DefDlgProcA", DefDlgProcA_);
    reg_import("user32.dll", "GetForegroundWindow", GetActiveWindow_);
    reg_import("user32.dll", "SetForegroundWindow", SetActiveWindow_);
    reg_import("user32.dll", "GetWindowDC", GetDC_);
    reg_import("msvfw32.dll", "MCIWndCreateA", MCIWndCreateA_);
    reg_import("winmm.dll", "mciSendCommandA", mciSendCommandA_);
    U(IsChild); U(GetWindowPlacement); U(SetWindowPlacement); U(LoadBitmapA); U(GetTabbedTextExtentA);
#undef U
    reg_import("winmm.dll", "PlaySoundA", PlaySoundA_);
    reg_import("winmm.dll", "PlaySound", PlaySoundA_);
    reg_import("comdlg32.dll", "GetOpenFileNameA", GetOpenFileNameA_);
    reg_import("comdlg32.dll", "GetSaveFileNameA", GetSaveFileNameA_);
    reg_import("comdlg32.dll", "CommDlgExtendedError", CommDlgExtendedError_);
    log("gui: windows, dialogs and GDI drawing on a %dx%d screen", g_sw, g_sh);
}

} // namespace krt
