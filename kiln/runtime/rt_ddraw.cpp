// PocketKiln runtime - DirectDraw (1 to 6) for games that draw their own pixels: surfaces in guest memory, flip chains,
// palettes, Blt/BltFast with colour fill, stretching and source colour keys, and GDI drawing on a surface. In exclusive
// mode the front surface is the screen (rt_gui.cpp shows it, converted to 32 bits). Turned on per game ("gui":
// {"ddraw": true}); without it DirectDrawCreate fails as before, so games that can fall back to GDI still do.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

namespace {

constexpr uint32_t DD_OK = 0, DDERR_GENERIC = 0x80004005u, DDERR_NOTFOUND = 0x887600FFu, E_NOINTERFACE = 0x80004002u;

struct Pal { uint32_t rgb[256] = {}; uint8_t raw[256][4] = {}; };   // rgb: 0x00RRGGBB; raw: PALETTEENTRY as given
struct Surf {
    uint32_t obj = 0;
    int w = 0, h = 0, bpp = 16, pitch = 0;
    uint32_t mem = 0;                 // guest address of the pixels
    uint32_t caps = 0;                // DDSCAPS
    uint32_t back = 0;                // the attached back buffer (flip chain), a surface object
    uint32_t pal = 0;                 // palette object
    bool has_key = false;
    uint32_t key_lo = 0, key_hi = 0;  // source colour key
    uint32_t dc = 0;                  // GetDC's DC
};

ComClass g_dd1{"IDirectDraw", {}}, g_dd2{"IDirectDraw2", {}}, g_dd4{"IDirectDraw4", {}}, g_surf{"IDirectDrawSurface", {}}, g_pal{"IDirectDrawPalette", {}},
    g_clip{"IDirectDrawClipper", {}};
std::mutex g_mu;
int g_mode_w = 640, g_mode_h = 480, g_mode_bpp = 8;
bool g_exclusive = false;
uint32_t g_primary = 0;   // the primary surface object (what the screen shows)
int g_flips, g_locks, g_blts;   // for the log

Surf* S(uint32_t o) { return (Surf*)com_host(o); }
Pal* P(uint32_t o) { return (Pal*)com_host(o); }

uint32_t rmask(int bpp) { return bpp == 16 ? 0xF800 : bpp >= 24 ? 0xFF0000 : 0; }
uint32_t gmask(int bpp) { return bpp == 16 ? 0x07E0 : bpp >= 24 ? 0x00FF00 : 0; }
uint32_t bmask(int bpp) { return bpp == 16 ? 0x001F : bpp >= 24 ? 0x0000FF : 0; }

void write_pixfmt(uint32_t p, int bpp) {   // DDPIXELFORMAT
    std::memset(hptr(p), 0, 32);
    wr32(p, 32);
    wr32(p + 4, bpp == 8 ? 0x60 : 0x40);   // DDPF_PALETTEINDEXED8 | DDPF_RGB, or DDPF_RGB
    wr32(p + 12, (uint32_t)bpp);
    wr32(p + 16, rmask(bpp)); wr32(p + 20, gmask(bpp)); wr32(p + 24, bmask(bpp));
}
void write_desc(uint32_t d, const Surf& s, bool with_mem) {   // DDSURFACEDESC (108 bytes)
    uint32_t size = rd32(d);
    std::memset(hptr(d), 0, size >= 108 ? size : 108);
    wr32(d, size ? size : 108);
    wr32(d + 4, 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | (with_mem ? 0x800 : 0) | (s.back ? 0x20 : 0));
    wr32(d + 8, (uint32_t)s.h); wr32(d + 12, (uint32_t)s.w); wr32(d + 16, (uint32_t)s.pitch);
    wr32(d + 20, s.back ? 1 : 0);
    if (with_mem) wr32(d + 36, s.mem);
    write_pixfmt(d + 72, s.bpp);
    wr32(d + 104, s.caps);
}

uint32_t new_surface(int w, int h, int bpp, uint32_t caps) {
    auto* s = new Surf;
    s->w = std::max(1, w); s->h = std::max(1, h); s->bpp = bpp;
    s->pitch = ((s->w * bpp / 8) + 3) & ~3;
    s->mem = galloc((uint32_t)(s->pitch * s->h), true);
    s->caps = caps;
    s->obj = com_new(g_surf, s);
    return s->obj;
}

// the screen: the primary surface's pixels, converted and scaled to w x h
bool show(uint32_t* out, int w, int h) {
    std::lock_guard<std::mutex> lk(g_mu);
    Surf* s = g_primary ? S(g_primary) : nullptr;
    if (!s || !g_exclusive) return false;
    Pal* pal = s->pal ? P(s->pal) : nullptr;
    static const uint32_t grey[256] = {};
    const uint32_t* lut = pal ? pal->rgb : grey;
    for (int y = 0; y < h; ++y) {
        int sy = y * s->h / h;
        const uint8_t* row = hptr(s->mem + (uint32_t)(sy * s->pitch));
        uint32_t* o = out + (size_t)y * w;
        for (int x = 0; x < w; ++x) {
            int sx = x * s->w / w;
            uint32_t v;
            switch (s->bpp) {
            case 8: v = lut[row[sx]]; break;
            case 16: {
                uint16_t p = (uint16_t)(row[2 * sx] | row[2 * sx + 1] << 8);
                v = ((p >> 11) * 255 / 31) << 16 | (((p >> 5) & 63) * 255 / 63) << 8 | (p & 31) * 255 / 31;
                break;
            }
            case 24: v = row[3 * sx] | row[3 * sx + 1] << 8 | row[3 * sx + 2] << 16; break;
            default: v = (uint32_t)(row[4 * sx] | row[4 * sx + 1] << 8 | row[4 * sx + 2] << 16); break;
            }
            o[x] = v;
        }
    }
    return true;
}

}  // namespace

bool ddraw_pixel(int x, int y, uint32_t* rgb) {
    std::lock_guard<std::mutex> lk(g_mu);
    Surf* s = g_primary ? S(g_primary) : nullptr;
    if (!s || x < 0 || y < 0 || x >= s->w || y >= s->h) return false;
    const uint8_t* row = hptr(s->mem + (uint32_t)(y * s->pitch));
    switch (s->bpp) {
    case 8: { Pal* pal = s->pal ? P(s->pal) : nullptr; *rgb = pal ? pal->rgb[row[x]] : 0; break; }
    case 16: {
        uint16_t p = (uint16_t)(row[2 * x] | row[2 * x + 1] << 8);
        *rgb = ((p >> 11) * 255 / 31) << 16 | (((p >> 5) & 63) * 255 / 63) << 8 | (p & 31) * 255 / 31;
        break;
    }
    case 24: *rgb = row[3 * x + 2] << 16 | row[3 * x + 1] << 8 | row[3 * x]; break;
    default: *rgb = (uint32_t)(row[4 * x + 2] << 16 | row[4 * x + 1] << 8 | row[4 * x]); break;
    }
    return true;
}

namespace {

// ---- IDirectDraw / IDirectDraw2
void DD_QueryInterface(KCpu* c) {
    // IDirectDraw2 {B3A6F3E0-2B43-11CF-A2DE-00AA00B93356}; IDirectDraw {6C14DB80-A733-11CE-A521-0020AF0BE560}
    uint32_t iid = A(1), out = A(2);
    uint32_t d1 = rd32(iid);
    if (d1 == 0xB3A6F3E0u) { wr32(out, com_new(g_dd2, nullptr)); ret(c, 3, DD_OK); return; }
    if (d1 == 0x6C14DB80u || d1 == 0) { wr32(out, com_new(g_dd1, nullptr)); ret(c, 3, DD_OK); return; }
    if (d1 == 0x9C59509Au) { wr32(out, com_new(g_dd4, nullptr)); ret(c, 3, DD_OK); return; }   // IDirectDraw4 {9C59509A-39BD-11D1-8C4A-00C04FD930C5}
    log("ddraw: QueryInterface %08X: not offered", d1);
    wr32(out, 0);
    ret(c, 3, E_NOINTERFACE);
}
void DD_SetCooperativeLevel(KCpu* c) {   // (this, hwnd, flags)
    g_exclusive = (A(2) & 0x10) != 0;
    log("ddraw: cooperative level %#x", A(2));
    // taking the screen activates the game's window, as on Windows (some games draw only once told they're active)
    if (g_exclusive && A(1)) gui_post_message(A(1), 0x001C, 1, 0);   // WM_ACTIVATEAPP (TRUE)
    ret(c, 3, DD_OK);
}
void set_mode(int w, int h, int bpp) {
    g_mode_w = w; g_mode_h = h; g_mode_bpp = bpp;
    log("ddraw: display mode %dx%d, %d bits", w, h, bpp);
    gui_set_screen_size(w, h);
    gui_set_screen_bpp(bpp);
}
void DD_SetDisplayMode1(KCpu* c) { set_mode((int)A(1), (int)A(2), (int)A(3)); ret(c, 4, DD_OK); }
void DD_SetDisplayMode2(KCpu* c) { set_mode((int)A(1), (int)A(2), (int)A(3)); ret(c, 6, DD_OK); }
void DD_RestoreDisplayMode(KCpu* c) { ret(c, 1, DD_OK); }
void DD_GetDisplayMode(KCpu* c) {
    Surf s;
    s.w = g_mode_w; s.h = g_mode_h; s.bpp = g_mode_bpp; s.pitch = ((s.w * s.bpp / 8) + 3) & ~3;
    write_desc(A(1), s, false);
    ret(c, 2, DD_OK);
}
void enum_modes(KCpu* c, uint32_t desc_size) {   // (this, flags, desc, context, callback)
    uint32_t ctx = A(3), cb = A(4);
    static const int modes[][2] = {{320, 200}, {320, 240}, {640, 400}, {640, 480}, {800, 600}};
    uint32_t d = galloc(desc_size, true);
    for (int bpp : {8, 16, 32})
        for (auto& m : modes) {
            Surf s;
            s.w = m[0]; s.h = m[1]; s.bpp = bpp; s.pitch = m[0] * bpp / 8;
            wr32(d, desc_size);
            write_desc(d, s, false);
            wr32(d + 4, 0x1000 | 0x2 | 0x4 | 0x8);
            if (call_guest(c, cb, {d, ctx}) == 0) { gfree(d); ret(c, 5, DD_OK); return; }   // DDENUMRET_CANCEL
        }
    gfree(d);
    ret(c, 5, DD_OK);
}
void DD_EnumDisplayModes(KCpu* c) { enum_modes(c, 108); }    // DDSURFACEDESC
void DD_EnumDisplayModes4(KCpu* c) { enum_modes(c, 124); }   // DDSURFACEDESC2: the same up to a longer end
void DD_GetDeviceIdentifier(KCpu* c) {   // (this, DDDEVICEIDENTIFIER*, flags)
    if (uint32_t p = A(1)) {
        std::memset(hptr(p), 0, 1056);
        gputs(p, "display.dll"); gputs(p + 512, "PocketKiln display");
    }
    ret(c, 3, DD_OK);
}
void DD_GetCaps(KCpu* c) {   // DDCAPS: blits, colour fills, colour keys, palettes; video memory to spare
    for (uint32_t p : {A(1), A(2)}) {
        if (!p) continue;
        uint32_t size = rd32(p);
        std::memset(hptr(p), 0, size ? size : 316);
        wr32(p, size ? size : 316);
        wr32(p + 4, 0x40 | 0x400000 | 0x4000000 | 0x8000000 | 0x10000000);   // BLT, COLORKEY, BLTCOLORFILL, PALETTE, BLTSTRETCH
        wr32(p + 12, 0x200);   // DDCKEYCAPS_SRCBLT
        wr32(p + 24, 0x4 | 0x400);   // DDPCAPS_8BIT | DDPCAPS_PRIMARYSURFACE
        wr32(p + 60, 8u << 20);   // dwVidMemTotal
        wr32(p + 64, 8u << 20);   // dwVidMemFree
    }
    ret(c, 3, DD_OK);
}
void DD_GetAvailableVidMem(KCpu* c) { if (A(2)) wr32(A(2), 8u << 20); if (A(3)) wr32(A(3), 8u << 20); ret(c, 4, DD_OK); }
void DD_CreateSurface(KCpu* c) {   // (this, desc, out, outer)
    uint32_t d = A(1), out = A(2);
    uint32_t flags = rd32(d + 4), caps = rd32(d + 104);
    int w = (int)rd32(d + 12), h = (int)rd32(d + 8), bpp = g_mode_bpp;
    if (flags & 0x1000) bpp = (int)rd32(d + 72 + 12);
    if (caps & 0x200) {   // the primary surface: the display mode's size, and its back buffers
        std::lock_guard<std::mutex> lk(g_mu);
        uint32_t o = new_surface(g_mode_w, g_mode_h, g_mode_bpp, caps | 0x8000 | 0x20);
        int backs = (flags & 0x20) ? (int)rd32(d + 20) : 0;
        if (backs > 0) S(o)->back = new_surface(g_mode_w, g_mode_h, g_mode_bpp, 0x4 | 0x4000);
        g_primary = o;
        wr32(out, o);
        log("ddraw: primary surface %dx%d, %d bits, %d back buffer(s)", g_mode_w, g_mode_h, g_mode_bpp, backs);
        gui_set_fullscreen(show);
        ret(c, 4, DD_OK);
        return;
    }
    if (!(flags & 0x2)) h = g_mode_h;
    if (!(flags & 0x4)) w = g_mode_w;
    wr32(out, new_surface(w, h, bpp, caps ? caps : 0x40));
    ret(c, 4, DD_OK);
}
void DD_CreatePalette(KCpu* c) {   // (this, flags, entries, out, outer)
    auto* p = new Pal;
    uint32_t e = A(2);
    if (e)
        for (int i = 0; i < 256; ++i) {
            std::memcpy(p->raw[i], hptr(e + 4 * i), 4);
            p->rgb[i] = (uint32_t)p->raw[i][0] << 16 | (uint32_t)p->raw[i][1] << 8 | p->raw[i][2];
        }
    wr32(A(3), com_new(g_pal, p));
    ret(c, 5, DD_OK);
}
void DD_CreateClipper(KCpu* c) { wr32(A(2), com_new(g_clip, nullptr)); ret(c, 4, DD_OK); }
void DD_WaitForVerticalBlank(KCpu* c) { ret(c, 3, DD_OK); }
void DD_GetMonitorFrequency(KCpu* c) { if (A(1)) wr32(A(1), 60); ret(c, 2, DD_OK); }

// ---- IDirectDrawSurface (1 to 3)
void SF_QueryInterface(KCpu* c) { wr32(A(2), A(0)); ret(c, 3, DD_OK); }   // Surface2/3 share the methods
void SF_Release(KCpu* c) { com_release(c); }
void SF_GetSurfaceDesc(KCpu* c) { write_desc(A(1), *S(A(0)), false); ret(c, 2, DD_OK); }
void SF_GetPixelFormat(KCpu* c) { write_pixfmt(A(1), S(A(0))->bpp); ret(c, 2, DD_OK); }
void SF_GetCaps(KCpu* c) { wr32(A(1), S(A(0))->caps); ret(c, 2, DD_OK); }
void SF_Lock(KCpu* c) {   // (this, rect, desc, flags, event)
    Surf* s = S(A(0));
    g_locks++;
    write_desc(A(2), *s, true);
    if (uint32_t r = A(1)) {
        int l = (int)rd32(r), t = (int)rd32(r + 4);
        wr32(A(2) + 36, s->mem + (uint32_t)(t * s->pitch + l * s->bpp / 8));
    }
    ret(c, 5, DD_OK);
}
void SF_Unlock(KCpu* c) {
    if (A(0) == g_primary && g_exclusive) gui_frame_ready();   // drawn straight to the front
    ret(c, 2, DD_OK);
}
void SF_GetAttachedSurface(KCpu* c) {   // (this, caps, out): the back buffer
    Surf* s = S(A(0));
    if (!s->back) { wr32(A(2), 0); ret(c, 3, DDERR_NOTFOUND); return; }
    wr32(A(2), s->back);
    ret(c, 3, DD_OK);
}
void SF_Flip(KCpu* c) {   // the front and back buffers swap pixels
    if (++g_flips % 300 == 1) {
        Surf* f = S(A(0));
        log("ddraw: flip %d (%d locks, %d blits since start), palette %08X", g_flips, g_locks, g_blts, f->pal);
        if (kiln_switch("KILN_DDRAW_LOG") && f->back && f->bpp == 8) {   // the palette indices of the top third
            Surf* b = S(f->back);
            int hist[256] = {};
            for (int y = 0; y < b->h / 3; ++y) for (int x = 0; x < b->w; ++x) hist[hptr(b->mem)[y * b->pitch + x]]++;
            std::string t;
            for (int i = 0; i < 256; ++i) if (hist[i] > 500) t += " " + std::to_string(i) + ":" + std::to_string(hist[i]);
            log("ddraw: top third indices%s", t.c_str());
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        Surf* f = S(A(0));
        if (f->back) {
            Surf* b = S(f->back);
            std::swap(f->mem, b->mem);
        }
    }
    gui_frame_ready();
    ret(c, 3, DD_OK);
}
void SF_SetPalette(KCpu* c) {
    Surf* s = S(A(0));
    s->pal = A(1);
    if (s->back) S(s->back)->pal = A(1);
    ret(c, 2, DD_OK);
}
void SF_GetPalette(KCpu* c) { Surf* s = S(A(0)); wr32(A(1), s->pal); ret(c, 2, s->pal ? DD_OK : 0x887600FFu); }
void SF_SetColorKey(KCpu* c) {   // (this, flags, DDCOLORKEY*): the source blit key
    Surf* s = S(A(0));
    if ((A(1) & 0x8) && A(2)) { s->has_key = true; s->key_lo = rd32(A(2)); s->key_hi = rd32(A(2) + 4); }
    else if (A(1) & 0x8) s->has_key = false;
    ret(c, 3, DD_OK);
}
void SF_GetColorKey(KCpu* c) { Surf* s = S(A(0)); wr32(A(2), s->key_lo); wr32(A(2) + 4, s->key_hi); ret(c, 3, s->has_key ? DD_OK : 0x887600FFu); }
void SF_GetDC(KCpu* c) {
    Surf* s = S(A(0));
    const uint32_t* pal = s->pal ? P(s->pal)->rgb : nullptr;
    s->dc = gui_surface_dc(s->mem, s->w, s->h, s->bpp, s->pitch, pal, rmask(s->bpp), gmask(s->bpp), bmask(s->bpp));
    wr32(A(1), s->dc);
    ret(c, 2, DD_OK);
}
void SF_ReleaseDC(KCpu* c) {
    Surf* s = S(A(0));
    gui_surface_dc_release(A(1));
    s->dc = 0;
    if (A(0) == g_primary && g_exclusive) gui_frame_ready();
    ret(c, 2, DD_OK);
}

uint32_t px_get(const Surf& s, int x, int y) {
    const uint8_t* p = hptr(s.mem + (uint32_t)(y * s.pitch + x * s.bpp / 8));
    switch (s.bpp) {
    case 8: return p[0];
    case 16: return (uint32_t)(p[0] | p[1] << 8);
    case 24: return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16);
    default: return rd32(s.mem + (uint32_t)(y * s.pitch + x * 4));
    }
}
void px_set(Surf& s, int x, int y, uint32_t v) {
    uint8_t* p = hptr(s.mem + (uint32_t)(y * s.pitch + x * s.bpp / 8));
    switch (s.bpp) {
    case 8: p[0] = (uint8_t)v; break;
    case 16: p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
    case 24: p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); break;
    default: wr32(s.mem + (uint32_t)(y * s.pitch + x * 4), v); break;
    }
}
struct Rect { int l, t, r, b; };
Rect rect_or(uint32_t r, const Surf& s) {
    if (!r) return {0, 0, s.w, s.h};
    return {(int)rd32(r), (int)rd32(r + 4), (int)rd32(r + 8), (int)rd32(r + 12)};
}
// copies src rectangle sr to dst rectangle dr (stretching if their sizes differ), skipping the source colour key
void blit(Surf& d, Rect dr, Surf& s, Rect sr, bool key) {
    int dw = dr.r - dr.l, dh = dr.b - dr.t, sw = sr.r - sr.l, sh = sr.b - sr.t;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    bool same = !key && dw == sw && dh == sh && d.bpp == s.bpp;
    for (int y = 0; y < dh; ++y) {
        int dy = dr.t + y;
        if (dy < 0 || dy >= d.h) continue;
        int sy = sr.t + (same ? y : y * sh / dh);
        if (sy < 0 || sy >= s.h) continue;
        if (same && dr.l >= 0 && dr.r <= d.w && sr.l >= 0 && sr.r <= s.w && (&d != &s || dy != sy)) {
            std::memmove(hptr(d.mem + (uint32_t)(dy * d.pitch + dr.l * d.bpp / 8)), hptr(s.mem + (uint32_t)(sy * s.pitch + sr.l * s.bpp / 8)),
                         (size_t)dw * d.bpp / 8);
            continue;
        }
        for (int x = 0; x < dw; ++x) {
            int dx = dr.l + x, sx = sr.l + x * sw / dw;
            if (dx < 0 || dx >= d.w || sx < 0 || sx >= s.w) continue;
            uint32_t v = px_get(s, sx, sy);
            if (key && v >= s.key_lo && v <= s.key_hi) continue;
            px_set(d, dx, dy, v);
        }
    }
}
void SF_Blt(KCpu* c) {   // (this, dst rect, src, src rect, flags, DDBLTFX)
    Surf& d = *S(A(0));
    g_blts++;
    uint32_t flags = A(4), fx = A(5);
    Rect dr = rect_or(A(1), d);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (flags & 0x400) {   // DDBLT_COLORFILL: DDBLTFX.dwFillColor
            uint32_t v = fx ? rd32(fx + 0x50) : 0;
            for (int y = std::max(0, dr.t); y < std::min(d.h, dr.b); ++y)
                for (int x = std::max(0, dr.l); x < std::min(d.w, dr.r); ++x) px_set(d, x, y, v);
        } else if (A(2)) {
            Surf& s = *S(A(2));
            blit(d, dr, s, rect_or(A(3), s), (flags & 0x8000) && s.has_key);   // DDBLT_KEYSRC
        }
    }
    if (A(0) == g_primary && g_exclusive) gui_frame_ready();
    ret(c, 6, DD_OK);
}
void SF_BltFast(KCpu* c) {   // (this, x, y, src, src rect, trans)
    Surf& d = *S(A(0));
    if (kiln_switch("KILN_DDRAW_LOG")) {
        static int n;
        Surf& s0 = *S(A(3));
        Rect r = rect_or(A(4), s0);
        if (n++ < 20) log("ddraw: BltFast to %08X (%dx%d) at %d,%d from %08X (%dx%d) rect %d,%d-%d,%d trans %u", A(0), d.w, d.h, (int)A(1), (int)A(2), A(3), s0.w, s0.h, r.l, r.t, r.r, r.b, A(5));
    }
    g_blts++;
    Surf& s = *S(A(3));
    Rect sr = rect_or(A(4), s);
    int x = (int)A(1), y = (int)A(2);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        blit(d, {x, y, x + sr.r - sr.l, y + sr.b - sr.t}, s, sr, (A(5) & 1) && s.has_key);   // DDBLTFAST_SRCCOLORKEY
    }
    if (A(0) == g_primary && g_exclusive) gui_frame_ready();
    ret(c, 6, DD_OK);
}
void SF_IsLost(KCpu* c) { ret(c, 1, DD_OK); }
void SF_Restore(KCpu* c) { ret(c, 1, DD_OK); }

// ---- IDirectDrawPalette
void PL_GetEntries(KCpu* c) {   // (this, flags, base, count, entries)
    Pal* p = P(A(0));
    for (uint32_t i = 0; i < A(3) && A(2) + i < 256; ++i) std::memcpy(hptr(A(4) + 4 * i), p->raw[A(2) + i], 4);
    ret(c, 5, DD_OK);
}
void PL_SetEntries(KCpu* c) {   // (this, flags, start, count, entries)
    Pal* p = P(A(0));
    if (kiln_switch("KILN_DDRAW_LOG")) { static int n; if (n++ < 20) log("ddraw: palette SetEntries %u..%u", A(2), A(2) + A(3)); }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (uint32_t i = 0; i < A(3) && A(2) + i < 256; ++i) {
            uint32_t k = A(2) + i;
            std::memcpy(p->raw[k], hptr(A(4) + 4 * i), 4);
            p->rgb[k] = (uint32_t)p->raw[k][0] << 16 | (uint32_t)p->raw[k][1] << 8 | p->raw[k][2];
        }
    }
    if (g_exclusive) gui_frame_ready();
    ret(c, 5, DD_OK);
}

void DirectDrawCreate(KCpu* c) {   // (guid, out, outer)
    wr32(A(1), com_new(g_dd1, nullptr));
    log("ddraw: DirectDrawCreate");
    ret(c, 3, DD_OK);
}
void DirectDrawEnumerateA(KCpu* c) {   // (callback, context): the one display driver, no GUID
    uint32_t desc = galloc(32), name = galloc(16);
    gputs(desc, "Display");
    gputs(name, "display");
    call_guest(c, A(0), {0, desc, name, A(1)});
    gfree(desc); gfree(name);
    ret(c, 2, DD_OK);
}

}  // namespace

// for rt_amstream.cpp: a surface of the screen's depth, and a picture put on one (scaled if it's another size)
uint32_t ddraw_new_surface(int w, int h) { return new_surface(w, h, g_mode_bpp >= 16 ? g_mode_bpp : 16, 0x840); }
void ddraw_put_rgba(uint32_t surface, const uint8_t* rgba, int w, int h) {
    Surf* s = S(surface);
    if (!s) return;
    std::lock_guard<std::mutex> lk(g_mu);
    for (int y = 0; y < s->h; ++y) {
        const uint8_t* row = rgba + (size_t)(y * h / s->h) * w * 4;
        for (int x = 0; x < s->w; ++x) {
            const uint8_t* p = row + (size_t)(x * w / s->w) * 4;
            px_set(*s, x, y, s->bpp == 16 ? (uint32_t)((p[0] >> 3) << 11 | (p[1] >> 2) << 5 | p[2] >> 3) : (uint32_t)(p[0] << 16 | p[1] << 8 | p[2]));
        }
    }
}

bool g_ddraw_on = false;
void register_amstream();   // rt_amstream.cpp
void register_version_info();   // rt_misc.cpp
void register_mm_timers();

void register_ddraw() {
    g_ddraw_on = true;
    register_amstream();
    register_version_info();
    register_mm_timers();
    reg_import("ddraw.dll", "DirectDrawCreate", DirectDrawCreate);
    reg_import("ddraw.dll", "DirectDrawEnumerateA", DirectDrawEnumerateA);
    // (looked for by games that work out which DirectX there is from what its DLLs offer; it isn't used here)
    reg_import("dinput.dll", "DirectInputCreateA", [](KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 4, DDERR_GENERIC); });
    std::vector<ComMethod> dd = {
        {"QueryInterface", 3, DD_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
        {"Compact", 1, nullptr}, {"CreateClipper", 4, DD_CreateClipper}, {"CreatePalette", 5, DD_CreatePalette},
        {"CreateSurface", 4, DD_CreateSurface}, {"DuplicateSurface", 3, nullptr, DDERR_GENERIC},
        {"EnumDisplayModes", 5, DD_EnumDisplayModes}, {"EnumSurfaces", 5, nullptr}, {"FlipToGDISurface", 1, nullptr},
        {"GetCaps", 3, DD_GetCaps}, {"GetDisplayMode", 2, DD_GetDisplayMode}, {"GetFourCCCodes", 3, nullptr},
        {"GetGDISurface", 2, nullptr, DDERR_GENERIC}, {"GetMonitorFrequency", 2, DD_GetMonitorFrequency},
        {"GetScanLine", 2, nullptr}, {"GetVerticalBlankStatus", 2, nullptr}, {"Initialize", 2, nullptr},
        {"RestoreDisplayMode", 1, DD_RestoreDisplayMode}, {"SetCooperativeLevel", 3, DD_SetCooperativeLevel},
        {"SetDisplayMode", 4, DD_SetDisplayMode1}, {"WaitForVerticalBlank", 3, DD_WaitForVerticalBlank}};
    g_dd1.methods = dd;
    dd[21] = {"SetDisplayMode", 6, DD_SetDisplayMode2};   // IDirectDraw2: refresh rate and flags too
    dd.push_back({"GetAvailableVidMem", 4, DD_GetAvailableVidMem});
    g_dd2.methods = dd;
    dd[8] = {"EnumDisplayModes", 5, DD_EnumDisplayModes4};
    dd.push_back({"GetSurfaceFromDC", 3, nullptr, DDERR_NOTFOUND});
    dd.push_back({"RestoreAllSurfaces", 1, nullptr});
    dd.push_back({"TestCooperativeLevel", 1, nullptr});
    dd.push_back({"GetDeviceIdentifier", 3, DD_GetDeviceIdentifier});
    g_dd4.methods = dd;
    g_surf.methods = {
        {"QueryInterface", 3, SF_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, SF_Release},
        {"AddAttachedSurface", 2, nullptr}, {"AddOverlayDirtyRect", 2, nullptr}, {"Blt", 6, SF_Blt}, {"BltBatch", 4, nullptr},
        {"BltFast", 6, SF_BltFast}, {"DeleteAttachedSurface", 3, nullptr}, {"EnumAttachedSurfaces", 3, nullptr},
        {"EnumOverlayZOrders", 4, nullptr}, {"Flip", 3, SF_Flip}, {"GetAttachedSurface", 3, SF_GetAttachedSurface},
        {"GetBltStatus", 2, nullptr}, {"GetCaps", 2, SF_GetCaps}, {"GetClipper", 2, nullptr, DDERR_NOTFOUND},
        {"GetColorKey", 3, SF_GetColorKey}, {"GetDC", 2, SF_GetDC}, {"GetFlipStatus", 2, nullptr},
        {"GetOverlayPosition", 3, nullptr}, {"GetPalette", 2, SF_GetPalette}, {"GetPixelFormat", 2, SF_GetPixelFormat},
        {"GetSurfaceDesc", 2, SF_GetSurfaceDesc}, {"Initialize", 3, nullptr}, {"IsLost", 1, SF_IsLost},
        {"Lock", 5, SF_Lock}, {"ReleaseDC", 2, SF_ReleaseDC}, {"Restore", 1, SF_Restore}, {"SetClipper", 2, nullptr},
        {"SetColorKey", 3, SF_SetColorKey}, {"SetOverlayPosition", 3, nullptr}, {"SetPalette", 2, SF_SetPalette},
        {"Unlock", 2, SF_Unlock}, {"UpdateOverlay", 6, nullptr}, {"UpdateOverlayDisplay", 2, nullptr},
        {"UpdateOverlayZOrder", 3, nullptr}, {"GetDDInterface", 2, nullptr}, {"PageLock", 2, nullptr},
        {"PageUnlock", 2, nullptr}, {"SetSurfaceDesc", 3, nullptr},
        {"SetPrivateData", 5, nullptr}, {"GetPrivateData", 4, nullptr, DDERR_NOTFOUND}, {"FreePrivateData", 2, nullptr},   // IDirectDrawSurface4
        {"GetUniquenessValue", 2, nullptr}, {"ChangeUniquenessValue", 1, nullptr}};
    g_pal.methods = {{"QueryInterface", 3, nullptr, E_NOINTERFACE}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                     {"GetCaps", 2, nullptr}, {"GetEntries", 5, PL_GetEntries}, {"Initialize", 4, nullptr},
                     {"SetEntries", 5, PL_SetEntries}};
    g_clip.methods = {{"QueryInterface", 3, nullptr, E_NOINTERFACE}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                      {"GetClipList", 4, nullptr}, {"GetHWnd", 2, nullptr}, {"Initialize", 3, nullptr},
                      {"IsClipListChanged", 2, nullptr}, {"SetClipList", 3, nullptr}, {"SetHWnd", 3, nullptr}};
}

#undef A

}  // namespace krt
