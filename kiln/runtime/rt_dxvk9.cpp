// PocketKiln 32-bit runtime - Direct3D 9 from DXVK (libkilndxvk.so, Vulkan) instead of PocketKiln's own OpenGL ES
// implementation (rt_d3d9.cpp), when the game's renderer is DXVK (KILN_RENDERER=dxvk).
//
// DXVK is 64-bit code and the game is 32-bit: its pointers are 4 bytes into its own memory, its COM calls pass
// arguments on its stack, and a few Direct3D 9 structures have a pointer-sized field. So the game never sees DXVK's
// objects. It gets objects of its own, in its memory, whose methods (rt_dxvk9_tables.inc, generated from DXVK's
// d3d9.h) carry each call across: plain values pass through, data pointers are mapped into the game's memory,
// objects are swapped for DXVK's and back, and the structures with pointers are converted. Locked buffers and
// textures are copies in the game's memory: a buffer keeps one for good (the game only ever reads back what it
// wrote), and Unlock copies the locked range into DXVK; a texture gets one for the length of each lock.
// SPDX-License-Identifier: MIT
#include "rt_host.h"
#include "rt_d3d9.h"
#include "platform.h"
#include "../dxvk/kiln_dxvk_loader.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace krt {

extern std::atomic<int> g_bb_w, g_bb_h;   // rt_d3d9.cpp: the picture's size, which taps and the cursor map onto
extern std::atomic<uint32_t> g_presents;  // and frames shown (the pointer's clicks are paced by them)
HostFn d3d9_builtin(const char* method);  // rt_d3d9.cpp
void d3d9_fill_caps(uint32_t p);          // rt_d3d9.cpp: the device capabilities it reports: its IDirect3D9 methods (adapter identity and modes)

namespace {

struct MethodSig { const char* name; int nargs; char ret; const char* kinds; const char* objs; };
struct IfaceSig { const char* name; const MethodSig* m; int count; };
#include "rt_dxvk9_tables.inc"

enum Iface { I_D3D9, I_DEV, I_SWAP, I_RES, I_BASETEX, I_TEX, I_CUBE, I_VOLTEX, I_SURF, I_VOL, I_VB, I_IB, I_DECL, I_VS, I_PS,
             I_SB, I_QUERY, I_COUNT };
constexpr uint32_t D3DERR_INVALIDCALL = 0x8876086Cu, E_NOINTERFACE = 0x80004002u, OBJ_MAGIC = 0x4B394B44u;   // "DK9K"
constexpr uint32_t LOCK_READONLY = 0x10, LOCK_DISCARD = 0x2000;
constexpr int MAX_SLOTS = 120;

ComClass g_cls[I_COUNT];
void* g_lib = nullptr;
std::mutex g_mu;
std::unordered_map<void*, uint32_t> g_wrap;   // DXVK object -> the game's object for it
int g_frame = 0;
uint32_t g_bb[2] = {640, 480};                // the device's back buffer size, for presenting it letterboxed
void* const k_hwnd = (void*)(uintptr_t)0x4B494C4E;   // the window DXVK is told about (PocketKiln's window system ignores it)

// ---------------------------------------------------------------- objects
// The game's object: [vtable][magic][DXVK object, 8 bytes][interface]
inline void* H(uint32_t obj) {
    if (!obj || rd32(obj + 4) != OBJ_MAGIC) return nullptr;
    uint64_t p; memcpy(&p, KMEM + obj + 8, 8);
    return (void*)(uintptr_t)p;
}
inline int iface_of(uint32_t obj) { return (int)rd32(obj + 16); }
inline void** vt(void* h) { return *(void***)h; }
template <typename R = uint32_t, typename... A> R hcall(void* h, int slot, A... a) { return ((R (*)(void*, A...))vt(h)[slot])(h, a...); }

int slot(int iface, const char* name) {
    for (int s = 0; s < k_ifaces[iface].count; ++s) if (!strcmp(k_ifaces[iface].m[s].name, name)) return s;
    fatal("DXVK: no %s::%s", k_ifaces[iface].name, name);
}
int iface_by_name(const char* n, size_t len) {
    for (int i = 0; i < I_COUNT; ++i) if (strlen(k_ifaces[i].name) == len && !strncmp(k_ifaces[i].name, n, len)) return i;
    return -1;
}
// A resource's own interface, from its type (GetType is slot 10 of every IDirect3DResource9)
int iface_of_resource(void* h) {
    switch (hcall(h, 10)) {
    case 1: return I_SURF;
    case 2: return I_VOL;
    case 3: return I_TEX;
    case 4: return I_VOLTEX;
    case 5: return I_CUBE;
    case 6: return I_VB;
    case 7: return I_IB;
    default: return I_RES;
    }
}

// The game's object for a DXVK object (made the first time). The reference the caller got is the game's.
uint32_t wrap(void* h, int iface) {
    if (!h) return 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_wrap.find(h);
        if (it != g_wrap.end()) return it->second;
    }
    if (iface == I_RES || iface == I_BASETEX) iface = iface_of_resource(h);
    uint32_t obj = com_new(g_cls[iface], nullptr, 16);
    wr32(obj + 4, OBJ_MAGIC);
    uint64_t p = (uint64_t)(uintptr_t)h;
    memcpy(KMEM + obj + 8, &p, 8);
    wr32(obj + 16, (uint32_t)iface);
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_wrap.find(h);
    if (it != g_wrap.end()) return it->second;   // another thread got there first (the new object is left unused)
    g_wrap[h] = obj;
    return obj;
}

// ---------------------------------------------------------------- structures with a pointer-sized field
// D3DPRESENT_PARAMETERS: 14 DWORDs in the game's memory; DXVK's has hDeviceWindow (field 7) 8 bytes wide, at 32
struct PP64 { uint32_t a[7]; uint32_t pad; void* hwnd; uint32_t b[6]; };
void pp_in(uint32_t g, PP64& p) {
    for (int k = 0; k < 7; ++k) p.a[k] = rd32(g + 4 * k);
    p.pad = 0;
    p.hwnd = k_hwnd;
    for (int k = 0; k < 6; ++k) p.b[k] = rd32(g + 32 + 4 * k);
}
void pp_out(const PP64& p, uint32_t g) {
    for (int k = 0; k < 7; ++k) wr32(g + 4 * k, p.a[k]);
    for (int k = 0; k < 6; ++k) wr32(g + 32 + 4 * k, p.b[k]);
}

// ---------------------------------------------------------------- locks
struct Lock { uint32_t obj, sub; uint8_t* host; uint32_t guest, bytes, flags; void* sys = nullptr; void* dst = nullptr; void* dev = nullptr; int32_t rect[4] = {}; bool has_rect = false; };
std::vector<Lock> g_locks;
struct Shadow { uint32_t guest = 0, size = 0; std::vector<std::pair<uint32_t, uint32_t>> ranges; std::vector<uint32_t> flags; };
std::unordered_map<uint32_t, Shadow> g_shadows;   // vertex and index buffers

// bytes covered by a locked rectangle of `rows` rows (block rows for DXT) of `width` pixels at `pitch`
uint32_t rect_bytes(uint32_t fmt, uint32_t width, uint32_t height, uint32_t pitch) {
    bool dxt = d3d9_format_is_dxt(fmt);
    uint32_t rows = dxt ? (height + 3) / 4 : height;
    uint32_t row = d3d9_format_pitch(fmt, width);
    if (!row || row > pitch) row = pitch;
    return rows ? (rows - 1) * pitch + row : 0;
}
void lock_begin(uint32_t obj, uint32_t sub, uint8_t* host, uint32_t bytes, uint32_t flags, uint32_t* guest_out, const Lock* via = nullptr) {
    uint32_t g = galloc(bytes ? bytes : 16);
    if (!(flags & LOCK_DISCARD) && host && bytes) memcpy(KMEM + g, host, bytes);
    *guest_out = g;
    Lock l{obj, sub, host, g, bytes, flags};
    if (via) { l.sys = via->sys; l.dst = via->dst; l.dev = via->dev; memcpy(l.rect, via->rect, sizeof l.rect); l.has_rect = via->has_rect; }
    std::lock_guard<std::mutex> lk(g_mu);
    g_locks.push_back(l);
}
void unlock_via(const Lock& l);
// 0: no such lock; 1: DXVK's lock (unlock it there too); 2: a refused lock's copy (already put back)
int lock_end(uint32_t obj, uint32_t sub) {
    Lock l{};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (size_t k = g_locks.size(); k-- > 0;)
            if (g_locks[k].obj == obj && g_locks[k].sub == sub) { l = g_locks[k]; g_locks.erase(g_locks.begin() + (long)k); break; }
    }
    if (!l.guest) return 0;
    if (!(l.flags & LOCK_READONLY) && l.host && l.bytes) memcpy(l.host, KMEM + l.guest, l.bytes);
    gfree(l.guest);
    if (l.sys) { unlock_via(l); return 2; }
    return 1;
}

// LockRect on a texture level, a cube face's level or a surface. desc: D3DSURFACE_DESC (Format 0, Width 24, Height 28)
void lock_rect(KCpu* c, int nargs, void* h, uint32_t obj, uint32_t sub, uint32_t lr, uint32_t rect, uint32_t flags,
               const uint32_t desc[8], const std::function<uint32_t(void*, void*, uint32_t)>& host_lock,
               const std::function<void*()>& get_surface = nullptr) {
    struct { int32_t pitch; uint32_t pad; void* bits; } l64{};
    uint32_t hr = host_lock(&l64, rect ? (void*)hptr(rect) : nullptr, flags);
    Lock via{};
    if (hr && get_surface) {
        // DXVK refuses to lock a default-pool texture that isn't dynamic (a render target, say); PocketKiln's own
        // renderer allows it, and games rely on that. So lock a system-memory copy instead, put back on unlock.
        via.dst = get_surface();
        if (via.dst && !hcall(via.dst, slot(I_SURF, "GetDevice"), &via.dev) && via.dev) {
            if (!hcall(via.dev, slot(I_DEV, "CreateOffscreenPlainSurface"), desc[6], desc[7], desc[0], 2u, &via.sys, (void*)nullptr) && via.sys) {
                if ((desc[2] & 1) && !(flags & LOCK_DISCARD)) hcall(via.dev, slot(I_DEV, "GetRenderTargetData"), via.dst, via.sys);
                if (rect) { for (int k = 0; k < 4; ++k) via.rect[k] = (int32_t)rd32(rect + 4 * k); via.has_rect = true; }
                hr = hcall(via.sys, slot(I_SURF, "LockRect"), &l64, rect ? (void*)hptr(rect) : nullptr, flags & ~LOCK_DISCARD);
            }
        }
        if (hr) {
            if (via.sys) hcall(via.sys, 2);
            if (via.dev) hcall(via.dev, 2);
            if (via.dst) hcall(via.dst, 2);
            via = Lock{};
        }
    }
    if (hr) {
        static std::atomic<int> n{0};
        if (n++ < 50) log("DXVK: LockRect failed (%08X): format %u, usage %X, pool %u, %ux%u, flags %X", hr, desc[0], desc[2], desc[3], desc[6], desc[7], flags);
        ret(c, nargs, hr);
        return;
    }
    uint32_t w = desc[6], hgt = desc[7];
    if (rect) { w = rd32(rect + 8) - rd32(rect); hgt = rd32(rect + 12) - rd32(rect + 4); }
    uint32_t g = 0;
    lock_begin(obj, sub, (uint8_t*)l64.bits, rect_bytes(desc[0], w, hgt, (uint32_t)l64.pitch), flags, &g, via.sys ? &via : nullptr);
    wr32(lr, (uint32_t)l64.pitch);
    wr32(lr + 4, g);
    (void)h;
    ret(c, nargs, 0);
}

// A refused lock's system-memory copy goes into the real surface: UpdateSurface, or (render targets) through a
// default-pool plain surface and StretchRect
void unlock_via(const Lock& l) {
    hcall(l.sys, slot(I_SURF, "UnlockRect"));
    if (!(l.flags & LOCK_READONLY)) {
        const void* r = l.has_rect ? (const void*)l.rect : nullptr;
        int32_t pt[2] = {l.rect[0], l.rect[1]};
        uint32_t hr = hcall(l.dev, slot(I_DEV, "UpdateSurface"), l.sys, r, l.dst, l.has_rect ? (const void*)pt : nullptr);
        if (hr) {
            uint32_t desc[8] = {};
            hcall(l.sys, slot(I_SURF, "GetDesc"), desc);
            void* plain = nullptr;
            if (!hcall(l.dev, slot(I_DEV, "CreateOffscreenPlainSurface"), desc[6], desc[7], desc[0], 0u, &plain, (void*)nullptr) && plain) {
                if (!hcall(l.dev, slot(I_DEV, "UpdateSurface"), l.sys, (const void*)nullptr, plain, (const void*)nullptr))
                    hr = hcall(l.dev, slot(I_DEV, "StretchRect"), plain, r, l.dst, r, 0u);
                hcall(plain, 2);
            }
            if (hr) { static std::atomic<int> n{0}; if (n++ < 20) log("DXVK: couldn't put a locked copy back (%08X)", hr); }
        }
    }
    hcall(l.sys, 2);
    hcall(l.dev, 2);
    hcall(l.dst, 2);
}

// ---------------------------------------------------------------- presenting
void screenshot(void* dev) {
    const char* dir = getenv("KILN_SHOT_DIR");
    if (!dir) return;
    void* bb = nullptr;
    if (hcall(dev, slot(I_DEV, "GetBackBuffer"), 0u, 0u, 0u, &bb) || !bb) return;
    uint32_t desc[8] = {};
    hcall(bb, slot(I_SURF, "GetDesc"), desc);
    void* sys = nullptr;
    if (!hcall(dev, slot(I_DEV, "CreateOffscreenPlainSurface"), desc[6], desc[7], desc[0], 2u, &sys, (void*)nullptr) && sys) {
        if (!hcall(dev, slot(I_DEV, "GetRenderTargetData"), bb, sys)) {
            struct { int32_t pitch; uint32_t pad; void* bits; } l{};
            if (!hcall(sys, slot(I_SURF, "LockRect"), &l, (void*)nullptr, LOCK_READONLY)) {
                std::string path = std::string(dir) + "/now.ppm";
                if (FILE* f = fopen(path.c_str(), "wb")) {
                    fprintf(f, "P6\n%u %u\n255\n", desc[6], desc[7]);
                    std::vector<uint8_t> row(desc[6] * 3);
                    for (uint32_t y = 0; y < desc[7]; ++y) {
                        const uint8_t* s = (const uint8_t*)l.bits + (size_t)y * l.pitch;
                        for (uint32_t x = 0; x < desc[6]; ++x) { row[x * 3] = s[x * 4 + 2]; row[x * 3 + 1] = s[x * 4 + 1]; row[x * 3 + 2] = s[x * 4]; }
                        fwrite(row.data(), 1, row.size(), f);
                    }
                    fclose(f);
                    log("DXVK: screenshot %ux%u written to %s", desc[6], desc[7], path.c_str());
                }
                hcall(sys, slot(I_SURF, "UnlockRect"));
            }
        }
        hcall(sys, 2);
    }
    hcall(bb, 2);
}
// The back buffer goes onto the screen letterboxed (its shape kept), as PocketKiln's own renderer shows it: taps are
// mapped onto it that way.
uint32_t present(void* h, bool device, uint32_t src, uint32_t flags) {
    cheats_apply();
    uint32_t sw = 0, sh = 0;
    kdx::wsi_size(nullptr, &sw, &sh);
    if (!sw || !sh) { sw = g_bb[0]; sh = g_bb[1]; }
    float s = std::min((float)sw / (float)g_bb[0], (float)sh / (float)g_bb[1]);
    int32_t w = (int32_t)(g_bb[0] * s), hh = (int32_t)(g_bb[1] * s);
    int32_t dst[4] = {((int32_t)sw - w) / 2, ((int32_t)sh - hh) / 2, 0, 0};
    dst[2] = dst[0] + w; dst[3] = dst[1] + hh;
    void* srcp = src ? (void*)hptr(src) : nullptr;
    uint32_t hr = device ? hcall(h, slot(I_DEV, "Present"), srcp, (void*)dst, k_hwnd, (void*)nullptr)
                         : hcall(h, slot(I_SWAP, "Present"), srcp, (void*)dst, k_hwnd, (void*)nullptr, flags);
    g_bb_w = (int)g_bb[0]; g_bb_h = (int)g_bb[1];
    g_presents++;
    if (kplat::take_shot_request()) {   // (before on_frame, which would take it with a GL read)
        void* dev = h;
        if (!device) hcall(h, slot(I_SWAP, "GetDevice"), &dev);
        screenshot(dev);
        if (!device && dev) hcall(dev, 2);
    }
    kplat::on_frame(g_frame++);
    return hr;
}

// ---------------------------------------------------------------- the generic crossing
uint32_t ret_code(char rk, uint64_t r) { return rk == 'v' ? 0 : rk == 'm' ? 1 : (uint32_t)r; }

void call(KCpu* c, int I, int S) {
    const MethodSig& m = k_ifaces[I].m[S];
    uint32_t self = arg(c, 0);
    void* h = H(self);
    if (!h) { log("DXVK: %s::%s on an object that isn't DXVK's (%08X)", k_ifaces[I].name, m.name, self); ret(c, m.nargs, D3DERR_INVALIDCALL); return; }
    uint64_t a[12] = {};
    int n = 0, gi = 1, oi = 0;
    a[n++] = (uint64_t)(uintptr_t)h;
    void* outs[6] = {}; uint32_t out_g[6] = {}; int out_if[6] = {}; int nouts = 0;
    PP64 pp{}; uint32_t pp_g = 0;
    uint32_t cp64[6] = {}; uint32_t cp_g = 0;
    const char* on = m.objs;
    for (const char* k = m.kinds; *k; ++k) {
        uint32_t g = arg(c, gi++);
        switch (*k) {
        case 'u': a[n++] = g; break;
        case 'i': a[n++] = (uint64_t)(int64_t)(int32_t)g; break;
        case 'p': a[n++] = g ? (uint64_t)(uintptr_t)hptr(g) : 0; break;
        case 'o': a[n++] = (uint64_t)(uintptr_t)H(g); break;
        case 'O': {
            const char* e = strchr(on, ',');
            size_t len = e ? (size_t)(e - on) : strlen(on);
            out_if[nouts] = iface_by_name(on, len);
            on = e ? e + 1 : on + len;
            out_g[nouts] = g;
            a[n++] = g ? (uint64_t)(uintptr_t)&outs[nouts] : 0;
            ++nouts;
            ++oi;
            break;
        }
        case 'w': a[n++] = g ? (uint64_t)(uintptr_t)k_hwnd : 0; break;
        case 'h': case 'n': a[n++] = 0; break;
        case 'P': pp_g = g; if (g) pp_in(g, pp); a[n++] = g ? (uint64_t)(uintptr_t)&pp : 0; break;
        case 'C': cp_g = g; a[n++] = g ? (uint64_t)(uintptr_t)cp64 : 0; break;
        default:
            log("DXVK: %s::%s: argument kind '%c' not handled", k_ifaces[I].name, m.name, *k);
            ret(c, m.nargs, D3DERR_INVALIDCALL);
            return;
        }
    }
    using F = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    uint64_t r = ((F)vt(h)[S])(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
    uint32_t hr = ret_code(m.ret, r);
    static std::atomic<int> failures{0};
    if (m.ret == 'h' && (int32_t)hr < 0 && failures++ < 100 && hr != 0x8876086Au /* D3DERR_NOTAVAILABLE: capability checks */)
        log("DXVK: %s::%s failed (%08X)", k_ifaces[I].name, m.name, hr);
    for (int k = 0; k < nouts; ++k)
        if (out_g[k]) wr32(out_g[k], (m.ret == 'h' && (int32_t)hr < 0) ? 0 : wrap(outs[k], out_if[k] < 0 ? I_RES : out_if[k]));
    if (pp_g) pp_out(pp, pp_g);
    if (cp_g) { wr32(cp_g, cp64[0]); wr32(cp_g + 4, cp64[1]); wr32(cp_g + 8, 1); wr32(cp_g + 12, cp64[4]); }
    ret(c, m.nargs, hr);
}

// ---------------------------------------------------------------- methods that need more than the crossing
uint32_t A(KCpu* c, int k) { return arg(c, k); }

void m_query_interface(KCpu* c, int I) {
    uint32_t self = A(c, 0), riid = A(c, 1), out = A(c, 2);
    void* h = H(self);
    void* r = nullptr;
    uint32_t hr = h ? hcall(h, 0, (void*)hptr(riid), &r) : D3DERR_INVALIDCALL;
    if (hr || !r) { if (out) wr32(out, 0); ret(c, 3, hr ? hr : E_NOINTERFACE); return; }
    uint32_t obj = 0;
    if (r == h) obj = self;   // IUnknown, the interface itself or one it derives from: the same object
    else { std::lock_guard<std::mutex> lk(g_mu); auto it = g_wrap.find(r); if (it != g_wrap.end()) obj = it->second; }
    if (!obj) { hcall(r, 2); if (out) wr32(out, 0); ret(c, 3, E_NOINTERFACE); return; }   // an interface the game can't have here
    (void)I;
    if (out) wr32(out, obj);
    ret(c, 3, 0);
}
void m_release(KCpu* c, int I) {
    uint32_t self = A(c, 0);
    void* h = H(self);
    if (!h) { ret(c, 1, 0); return; }
    uint32_t r = hcall(h, 2);
    if (r == 0) {
        // gone (or a texture's surface, kept by the texture): forget the pairing; the game's object stays readable
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_wrap.find(h);
        if (it != g_wrap.end() && it->second == self) g_wrap.erase(it);
        if (I == I_VB || I == I_IB) {
            auto s = g_shadows.find(self);
            if (s != g_shadows.end()) { gfree(s->second.guest); g_shadows.erase(s); }
        }
    }
    ret(c, 1, r);
}
void m_get_container(KCpu* c) {
    uint32_t self = A(c, 0), riid = A(c, 1), out = A(c, 2);
    void* h = H(self);
    void* r = nullptr;
    uint32_t hr = h ? hcall(h, slot(iface_of(self), "GetContainer"), (void*)hptr(riid), &r) : D3DERR_INVALIDCALL;
    if (hr || !r) { if (out) wr32(out, 0); ret(c, 3, hr ? hr : E_NOINTERFACE); return; }
    // a texture, or the device (a surface of its own); a swap chain's back buffer is the device's here
    uint32_t obj;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_wrap.find(r);
        obj = it != g_wrap.end() ? it->second : 0;
    }
    if (!obj) obj = wrap(r, I_BASETEX);
    if (out) wr32(out, obj);
    ret(c, 3, 0);
}
void m_refuse(KCpu* c, int nargs) { ret(c, nargs, D3DERR_INVALIDCALL); }

void m_clear(KCpu* c) {
    void* h = H(A(c, 0));
    if (!h) { ret(c, 7, D3DERR_INVALIDCALL); return; }
    float z; uint32_t zu = A(c, 5); memcpy(&z, &zu, 4);
    uint32_t hr = ((uint32_t (*)(void*, uint32_t, const void*, uint32_t, uint32_t, float, uint32_t))vt(h)[slot(I_DEV, "Clear")])(
        h, A(c, 1), A(c, 2) ? (void*)hptr(A(c, 2)) : nullptr, A(c, 3), A(c, 4), z, A(c, 6));
    ret(c, 7, hr);
}
void m_set_npatch(KCpu* c) {
    void* h = H(A(c, 0));
    float v; uint32_t u = A(c, 1); memcpy(&v, &u, 4);
    ret(c, 2, h ? ((uint32_t (*)(void*, float))vt(h)[slot(I_DEV, "SetNPatchMode")])(h, v) : D3DERR_INVALIDCALL);
}
void m_present(KCpu* c, bool device) {
    void* h = H(A(c, 0));
    if (!h) { ret(c, device ? 5 : 6, D3DERR_INVALIDCALL); return; }
    ret(c, device ? 5 : 6, present(h, device, A(c, 1), device ? 0 : A(c, 5)));
}
void remember_backbuffer(uint32_t pp) { if (pp && rd32(pp) && rd32(pp + 4)) { g_bb[0] = rd32(pp); g_bb[1] = rd32(pp + 4); } }
// Texture, cube and surface locks
void m_tex_lock(KCpu* c, int I) {
    uint32_t self = A(c, 0);
    void* h = H(self);
    int nargs = I == I_TEX ? 5 : I == I_CUBE ? 6 : 4;
    if (!h) { ret(c, nargs, D3DERR_INVALIDCALL); return; }
    uint32_t desc[8] = {};
    if (I == I_TEX) {
        uint32_t lvl = A(c, 1), lr = A(c, 2), rect = A(c, 3), flags = A(c, 4);
        hcall(h, slot(I_TEX, "GetLevelDesc"), lvl, desc);
        lock_rect(c, nargs, h, self, lvl, lr, rect, flags, desc,
                  [&](void* l, void* r, uint32_t f) { return hcall(h, slot(I_TEX, "LockRect"), lvl, l, r, f); },
                  [&]() { void* s = nullptr; hcall(h, slot(I_TEX, "GetSurfaceLevel"), lvl, &s); return s; });
    } else if (I == I_CUBE) {
        uint32_t face = A(c, 1), lvl = A(c, 2), lr = A(c, 3), rect = A(c, 4), flags = A(c, 5);
        hcall(h, slot(I_CUBE, "GetLevelDesc"), lvl, desc);
        lock_rect(c, nargs, h, self, face << 16 | lvl, lr, rect, flags, desc,
                  [&](void* l, void* r, uint32_t f) { return hcall(h, slot(I_CUBE, "LockRect"), face, lvl, l, r, f); },
                  [&]() { void* s = nullptr; hcall(h, slot(I_CUBE, "GetCubeMapSurface"), face, lvl, &s); return s; });
    } else {
        uint32_t lr = A(c, 1), rect = A(c, 2), flags = A(c, 3);
        hcall(h, slot(I_SURF, "GetDesc"), desc);
        lock_rect(c, nargs, h, self, 0, lr, rect, flags, desc,
                  [&](void* l, void* r, uint32_t f) { return hcall(h, slot(I_SURF, "LockRect"), l, r, f); },
                  [&]() { hcall(h, 1); return h; });   // the surface itself (AddRef: released with the copy)
    }
}
void m_tex_unlock(KCpu* c, int I) {
    uint32_t self = A(c, 0);
    void* h = H(self);
    int nargs = I == I_TEX ? 2 : I == I_CUBE ? 3 : 1;
    if (!h) { ret(c, nargs, D3DERR_INVALIDCALL); return; }
    uint32_t hr;
    if (I == I_TEX) hr = lock_end(self, A(c, 1)) == 2 ? 0 : hcall(h, slot(I_TEX, "UnlockRect"), A(c, 1));
    else if (I == I_CUBE) hr = lock_end(self, A(c, 1) << 16 | A(c, 2)) == 2 ? 0 : hcall(h, slot(I_CUBE, "UnlockRect"), A(c, 1), A(c, 2));
    else hr = lock_end(self, 0) == 2 ? 0 : hcall(h, slot(I_SURF, "UnlockRect"));
    ret(c, nargs, hr);
}
// Volume locks. desc: D3DVOLUME_DESC (Format 0, Width 16, Height 20, Depth 24)
void m_box_lock(KCpu* c, int I) {
    uint32_t self = A(c, 0);
    void* h = H(self);
    int nargs = I == I_VOLTEX ? 5 : 4;
    if (!h) { ret(c, nargs, D3DERR_INVALIDCALL); return; }
    uint32_t lvl = I == I_VOLTEX ? A(c, 1) : 0, base = I == I_VOLTEX ? 2 : 1;
    uint32_t lb = A(c, base), box = A(c, base + 1), flags = A(c, base + 2);
    uint32_t desc[7] = {};
    if (I == I_VOLTEX) hcall(h, slot(I_VOLTEX, "GetLevelDesc"), lvl, desc); else hcall(h, slot(I_VOL, "GetDesc"), desc);
    struct { int32_t row, slice; void* bits; } l64{};
    void* bp = box ? (void*)hptr(box) : nullptr;
    uint32_t hr = I == I_VOLTEX ? hcall(h, slot(I_VOLTEX, "LockBox"), lvl, &l64, bp, flags) : hcall(h, slot(I_VOL, "LockBox"), &l64, bp, flags);
    if (hr) { log("DXVK: LockBox failed (%08X)", hr); ret(c, nargs, hr); return; }
    uint32_t depth = box ? rd32(box + 20) - rd32(box + 16) : desc[6];
    uint32_t g = 0;
    lock_begin(self, lvl, (uint8_t*)l64.bits, (uint32_t)l64.slice * (depth ? depth : 1), flags, &g);
    wr32(lb, (uint32_t)l64.row); wr32(lb + 4, (uint32_t)l64.slice); wr32(lb + 8, g);
    ret(c, nargs, 0);
}
void m_box_unlock(KCpu* c, int I) {
    uint32_t self = A(c, 0);
    void* h = H(self);
    int nargs = I == I_VOLTEX ? 2 : 1;
    if (!h) { ret(c, nargs, D3DERR_INVALIDCALL); return; }
    uint32_t lvl = I == I_VOLTEX ? A(c, 1) : 0;
    lock_end(self, lvl);
    ret(c, nargs, I == I_VOLTEX ? hcall(h, slot(I_VOLTEX, "UnlockBox"), lvl) : hcall(h, slot(I_VOL, "UnlockBox")));
}
// Vertex and index buffers: Lock(offset, size, void** data, flags). Size at offset 16 of either buffer's desc.
void m_buf_lock(KCpu* c, int I) {
    uint32_t self = A(c, 0), off = A(c, 1), size = A(c, 2), out = A(c, 3), flags = A(c, 4);
    void* h = H(self);
    if (!h) { ret(c, 5, D3DERR_INVALIDCALL); return; }
    std::lock_guard<std::mutex> lk(g_mu);
    Shadow& s = g_shadows[self];
    if (!s.guest) {
        uint32_t desc[6] = {};
        hcall(h, slot(I, "GetDesc"), desc);
        s.size = desc[4];
        s.guest = galloc(s.size ? s.size : 16, true);
    }
    if (off > s.size) off = s.size;
    if (!size || off + size > s.size) size = s.size - off;
    s.ranges.push_back({off, size});
    s.flags.push_back(flags);
    if (out) wr32(out, s.guest + off);
    ret(c, 5, 0);
}
void m_buf_unlock(KCpu* c, int I) {
    uint32_t self = A(c, 0);
    void* h = H(self);
    if (!h) { ret(c, 1, D3DERR_INVALIDCALL); return; }
    uint32_t off = 0, size = 0, flags = 0, guest = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_shadows.find(self);
        if (it == g_shadows.end() || it->second.ranges.empty()) { ret(c, 1, D3DERR_INVALIDCALL); return; }
        Shadow& s = it->second;
        off = s.ranges.back().first; size = s.ranges.back().second; flags = s.flags.back();
        s.ranges.pop_back(); s.flags.pop_back();
        guest = s.guest;
    }
    uint32_t hr = 0;
    if (!(flags & LOCK_READONLY) && size) {
        void* p = nullptr;
        hr = hcall(h, slot(I, "Lock"), off, size, &p, flags);
        if (!hr && p) { memcpy(p, KMEM + guest + off, size); hcall(h, slot(I, "Unlock")); }
    }
    ret(c, 1, hr);
}

// IDirect3D9: the adapter's identity, display modes and device capabilities are PocketKiln's (the same as with its
// own renderer, so a game's saved settings stay valid and it takes the same paths); the rest is DXVK's
HostFn builtin(const char* name) { return d3d9_builtin(name); }

// ---------------------------------------------------------------- per-slot entry points
void dispatch2(KCpu* c, int I, int S);
void dispatch(KCpu* c, int I, int S) {
    const char* n = k_ifaces[I].m[S].name;
    static const bool trace = getenv("KILN_DXVK9_TRACE") != nullptr;   // debugging: object calls, not state or draws
    if (!trace || !strncmp(n, "Set", 3) || !strncmp(n, "Draw", 4) || !strcmp(n, "AddRef") || !strcmp(n, "Release")) { dispatch2(c, I, S); return; }
    uint32_t a0 = arg(c, 0), a1 = arg(c, 1), a2 = arg(c, 2), a3 = arg(c, 3), a4 = arg(c, 4);
    dispatch2(c, I, S);
    log("dxvk9 %s::%s(%08X, %08X, %08X, %08X, %08X) -> %08X%s", k_ifaces[I].name, n, a0, a1, a2, a3, a4, c->eax,
        (strstr(k_ifaces[I].m[S].kinds, "O") && a1 >= 0x10000 && rd32(a1) == 0) ? " (null out)" : "");
}
void dispatch2(KCpu* c, int I, int S) {
    const char* n = k_ifaces[I].m[S].name;
    if (S == 0) { m_query_interface(c, I); return; }
    if (S == 2) { m_release(c, I); return; }
    switch (I) {
    case I_DEV:
        if (!strcmp(n, "Clear")) { m_clear(c); return; }
        if (!strcmp(n, "SetNPatchMode")) { m_set_npatch(c); return; }
        if (!strcmp(n, "GetNPatchMode")) { ret(c, 1, 0); return; }
        if (!strcmp(n, "Present")) { m_present(c, true); return; }
        if (!strcmp(n, "GetDeviceCaps")) { d3d9_fill_caps(A(c, 1)); ret(c, 2, 0); return; }   // as IDirect3D9's
        if (!strcmp(n, "GetAvailableTextureMem")) {
            // at most 512 MB, as PocketKiln's own renderer says: 32-bit games of the time can take ~4 GB as negative
            void* h = H(A(c, 0));
            uint32_t v = h ? hcall(h, S) : 0;
            ret(c, 1, std::min<uint32_t>(v, 512u << 20));
            return;
        }
        if (!strcmp(n, "Reset")) {
            uint32_t pp = A(c, 1);
            call(c, I, S);
            if (c->eax == 0) remember_backbuffer(pp);
            return;
        }
        break;
    case I_SWAP:
        if (!strcmp(n, "Present")) { m_present(c, false); return; }
        break;
    case I_D3D9:
        if (!strcmp(n, "CreateDevice")) {
            uint32_t flags = A(c, 4), pp = A(c, 5), focus = A(c, 3);
            // Without D3DCREATE_FPU_PRESERVE, Direct3D 9 switches the calling thread's x87 FPU to single precision
            if (!(flags & 0x2u)) c->fcw = (uint16_t)(c->fcw & ~0xF00u);
            call(c, I, S);
            if (c->eax == 0) {
                remember_backbuffer(pp);
                log("DXVK: Direct3D 9 device made, back buffer %ux%u", g_bb[0], g_bb[1]);
                if (rd32(pp + 32)) window_fit_windowed(rd32(pp + 28) ? rd32(pp + 28) : focus, (int)g_bb[0], (int)g_bb[1]);
            } else {
                log("DXVK: CreateDevice failed (%08X)", c->eax);
            }
            return;
        }
        break;
    case I_TEX: case I_CUBE: case I_SURF:
        if (!strcmp(n, "LockRect")) { m_tex_lock(c, I); return; }
        if (!strcmp(n, "UnlockRect")) { m_tex_unlock(c, I); return; }
        if (I == I_SURF && !strcmp(n, "GetContainer")) { m_get_container(c); return; }
        if (I == I_SURF && (!strcmp(n, "GetDC") || !strcmp(n, "ReleaseDC"))) { m_refuse(c, 2); return; }
        break;
    case I_VOLTEX: case I_VOL:
        if (!strcmp(n, "LockBox")) { m_box_lock(c, I); return; }
        if (!strcmp(n, "UnlockBox")) { m_box_unlock(c, I); return; }
        if (I == I_VOL && !strcmp(n, "GetContainer")) { m_get_container(c); return; }
        break;
    case I_VB: case I_IB:
        if (!strcmp(n, "Lock")) { m_buf_lock(c, I); return; }
        if (!strcmp(n, "Unlock")) { m_buf_unlock(c, I); return; }
        break;
    }
    call(c, I, S);
}

// The special cases are found once per slot; the common path is the generic crossing
HostFn g_fn[I_COUNT][MAX_SLOTS];
template <int I, int S> void entry(KCpu* c) { dispatch(c, I, S); }
template <int I, size_t... S> void fill(std::index_sequence<S...>) {
    HostFn fns[] = {entry<I, (int)S>...};
    for (size_t s = 0; s < sizeof...(S); ++s) g_fn[I][s] = fns[s];
}
template <size_t... I> void fill_all(std::index_sequence<I...>) { (fill<(int)I>(std::make_index_sequence<MAX_SLOTS>{}), ...); }

void build_classes() {
    fill_all(std::make_index_sequence<I_COUNT>{});
    for (int i = 0; i < I_COUNT; ++i) {
        if (k_ifaces[i].count > MAX_SLOTS) fatal("DXVK: %s has too many methods", k_ifaces[i].name);
        g_cls[i].name = std::string("DXVK.") + k_ifaces[i].name;
        for (int s = 0; s < k_ifaces[i].count; ++s) {
            const MethodSig& m = k_ifaces[i].m[s];
            HostFn fn = g_fn[i][s];
            if (i == I_D3D9 && (!strcmp(m.name, "GetAdapterIdentifier") || !strcmp(m.name, "GetAdapterModeCount") ||
                                !strcmp(m.name, "EnumAdapterModes") || !strcmp(m.name, "GetAdapterDisplayMode") ||
                                !strcmp(m.name, "GetDeviceCaps")))
                if (HostFn b = builtin(m.name)) fn = b;
            g_cls[i].methods.push_back({m.name, m.nargs, fn});
        }
    }
}

int g_state = -1;   // -1 not decided, 0 PocketKiln's own Direct3D 9, 1 DXVK's
using Create9 = void* (*)(uint32_t);

} // namespace

// Whether this game's Direct3D 9 is DXVK's: chosen, the library loads, and DXVK finds a GPU it can use.
bool dxvk9_enabled() {
    static std::once_flag once;
    std::call_once(once, [] {
        g_state = 0;
        bool custom = false;
        g_lib = kdx::open(log, &custom);
        if (!g_lib) return;
        auto create = (Create9)dlsym(g_lib, "Direct3DCreate9");
        void* d3d = create ? create(32) : nullptr;
        uint32_t adapters = d3d ? hcall(d3d, 4) : 0;   // GetAdapterCount: DXVK lists only GPUs it can run on
        if (d3d) hcall(d3d, 2);
        if (!adapters) { kdx::log_no_device(log, "Direct3D 9", (int32_t)0x8876086Au, custom); return; }
        build_classes();
        g_state = 1;
        log("DXVK renderer: Direct3D 9 from DXVK (Vulkan), %s", custom ? "custom Vulkan driver" : "the phone's own Vulkan driver");
    });
    return g_state == 1;
}

uint32_t dxvk9_create(uint32_t sdk) {
    auto create = (Create9)dlsym(g_lib, "Direct3DCreate9");
    void* d3d = create ? create(sdk) : nullptr;
    log("Direct3DCreate9(%u) (DXVK): %s", sdk, d3d ? "ok" : "failed");
    return wrap(d3d, I_D3D9);
}

bool dxvk9_owns(uint32_t obj) { return g_state == 1 && H(obj) != nullptr; }

// The screen that taps are mapped from: with DXVK there's no OpenGL ES surface (its size is never set), so the window's
void screen_size_for_taps(float* w, float* h) {
    int a = 0, b = 0;
    if (g_state == 1 && kplat::display_size(&a, &b) && a > 0 && b > 0) { *w = (float)a; *h = (float)b; return; }
    *w = (float)kplat::surface_width();
    *h = (float)kplat::surface_height();
}

// What D3DX needs from a DXVK device (rt_d3dx9.cpp, through rt_d3d9.cpp's d3d9_* functions)
void dxvk9_set_constants(uint32_t dev, bool pixel, int kind, uint32_t reg, const void* data, uint32_t count) {
    void* h = H(dev);
    if (!h) return;
    static const char* names[2][3] = {{"SetVertexShaderConstantF", "SetVertexShaderConstantI", "SetVertexShaderConstantB"},
                                      {"SetPixelShaderConstantF", "SetPixelShaderConstantI", "SetPixelShaderConstantB"}};
    hcall(h, slot(I_DEV, names[pixel ? 1 : 0][kind < 0 || kind > 2 ? 0 : kind]), reg, data, count);
}
uint32_t dxvk9_create_texture(uint32_t dev, int kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage,
                              uint32_t fmt, uint32_t pool) {
    void* d = H(dev);
    if (!d) return 0;
    void* t = nullptr;
    uint32_t hr = kind == 1 ? hcall(d, slot(I_DEV, "CreateCubeTexture"), w, levels, usage, fmt, pool, &t, (void*)nullptr)
                : kind == 2 ? hcall(d, slot(I_DEV, "CreateVolumeTexture"), w, h, depth, levels, usage, fmt, pool, &t, (void*)nullptr)
                            : hcall(d, slot(I_DEV, "CreateTexture"), w, h, levels, usage, fmt, pool, &t, (void*)nullptr);
    if (hr || !t) { log("DXVK: D3DX texture %ux%u format %u: failed (%08X)", w, h, fmt, hr); return 0; }
    return wrap(t, kind == 1 ? I_CUBE : kind == 2 ? I_VOLTEX : I_TEX);
}
void dxvk9_texture_info(uint32_t tex, uint32_t* w, uint32_t* h, uint32_t* levels, uint32_t* fmt) {
    void* t = H(tex);
    if (!t) return;
    int I = iface_of(tex);
    uint32_t desc[8] = {};
    if (I == I_TEX || I == I_CUBE) hcall(t, slot(I, "GetLevelDesc"), 0u, desc);
    if (w) *w = desc[6];
    if (h) *h = desc[7];
    if (fmt) *fmt = desc[0];
    if (levels) *levels = hcall(t, slot(I_BASETEX, "GetLevelCount"));
}
void dxvk9_fill_texture_rgba(uint32_t tex, int face, int level, const uint8_t* rgba, uint32_t w, uint32_t h) {
    void* t = H(tex);
    if (!t) return;
    int I = iface_of(tex);
    uint32_t desc[8] = {};
    hcall(t, slot(I, "GetLevelDesc"), (uint32_t)level, desc);
    struct { int32_t pitch; uint32_t pad; void* bits; } l{};
    uint32_t hr = I == I_CUBE ? hcall(t, slot(I_CUBE, "LockRect"), (uint32_t)face, (uint32_t)level, &l, (void*)nullptr, 0u)
                              : hcall(t, slot(I_TEX, "LockRect"), (uint32_t)level, &l, (void*)nullptr, 0u);
    if (hr) return;
    uint32_t lw = std::min(w, desc[6]), lh = std::min(h, desc[7]);
    std::vector<uint8_t> src;
    if (lw == w) src.assign(rgba, rgba + (size_t)w * lh * 4);
    else { src.resize((size_t)lw * lh * 4); for (uint32_t y = 0; y < lh; ++y) memcpy(&src[(size_t)y * lw * 4], rgba + (size_t)y * w * 4, (size_t)lw * 4); }
    if (!d3d9_from_rgba(desc[0], src.data(), lw, lh, (uint8_t*)l.bits, (uint32_t)l.pitch))
        log("DXVK: D3DX texture fill: format %u not converted", desc[0]);
    if (I == I_CUBE) hcall(t, slot(I_CUBE, "UnlockRect"), (uint32_t)face, (uint32_t)level);
    else hcall(t, slot(I_TEX, "UnlockRect"), (uint32_t)level);
}

} // namespace krt
