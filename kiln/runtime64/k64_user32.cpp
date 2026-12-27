// PocketKiln 64-bit runtime - USER32 and GDI32: one top-level game window filling the screen, its message
// queue and window procedure, monitors and display modes, keyboard and mouse state, the clipboard.
// SPDX-License-Identifier: MIT
#include "k64_host.h"
#include "platform.h"

#include <chrono>
#include <cwctype>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace k64 {

#define A(n) arg(c, n)
#define A32(n) ((uint64_t)(uint32_t)arg(c, n))
#define AI(n) ((int64_t)(int32_t)arg(c, n))
#define FN(name) static void name(K64* c)

// ================================================================ screen
static int g_sw = 0, g_sh = 0;
static void screen_init() {
    if (g_sw) return;
    int w = 1280, h = 720;
    if (const char* s = std::getenv("KILN_SCREEN")) std::sscanf(s, "%dx%d", &w, &h);
    if (dxvk_enabled()) {
        // DXVK draws to the window with Vulkan: no OpenGL ES surface on it (a window can't have both)
        int a = 0, b = 0;
        if (kplat::display_size(&a, &b) && a > 0 && b > 0) { w = a; h = b; }
        g_sw = w;
        g_sh = h;
        log("screen %dx%d (DXVK)", g_sw, g_sh);
        return;
    }
    if (!kplat::gl_init(w, h)) fatal("couldn't create the OpenGL ES context");
    g_sw = kplat::surface_width();
    g_sh = kplat::surface_height();
    log("screen %dx%d", g_sw, g_sh);
}
int screen_width() { screen_init(); return g_sw; }
int screen_height() { screen_init(); return g_sh; }

// ================================================================ windows
struct Window {
    uint64_t hwnd, wndproc, parent;
    uint32_t style, exstyle;
    int x, y, w, h;
    bool visible = false;
    std::map<int64_t, uint64_t> longs;     // GetWindowLongPtr slots (GWLP_USERDATA and the class's extra bytes)
    std::string title;
};
struct WndClass { std::u16string name; uint64_t wndproc; uint32_t extra; };
static std::recursive_mutex g_wmu;
static std::vector<WndClass> g_classes;
static std::unordered_map<uint64_t, Window> g_windows;
static uint64_t g_next_hwnd = 0x10010, g_focus = 0, g_main = 0;
static uint64_t g_capture = 0;
static constexpr uint64_t DESKTOP = 0x10000;

struct Msg { uint64_t hwnd; uint32_t msg; uint64_t wp, lp; bool touch = false; };
static std::mutex g_qmu;
static std::deque<Msg> g_queue;
static void post(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    std::lock_guard<std::mutex> lk(g_qmu);
    g_queue.push_back({hwnd, msg, wp, lp});
}

static Window* win(uint64_t h) {
    std::lock_guard<std::recursive_mutex> lk(g_wmu);
    auto it = g_windows.find(h);
    return it == g_windows.end() ? nullptr : &it->second;
}
static uint64_t send(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    Window* w = win(hwnd);
    if (!w || !w->wndproc) return 0;
    return call_guest(w->wndproc, {hwnd, msg, wp, lp});
}

FN(RegisterClassExW) {
    uint64_t wc = A(0);
    std::lock_guard<std::recursive_mutex> lk(g_wmu);
    uint64_t nm = m64(wc + 64);
    WndClass k;
    k.name = nm < 0x10000 ? std::u16string(u"#") + (char16_t)nm : gwstr(nm);
    k.wndproc = m64(wc + 8);
    k.extra = m32(wc + 20);
    g_classes.push_back(k);
    ret(c, 0xC000 + g_classes.size() - 1);
}
static WndClass* find_class(uint64_t nm) {
    std::lock_guard<std::recursive_mutex> lk(g_wmu);
    if (nm >= 0xC000 && nm < 0xC000 + g_classes.size()) return &g_classes[nm - 0xC000];
    if (nm < 0x10000) return nullptr;
    std::u16string n = gwstr(nm);
    for (auto& k : g_classes) {
        if (k.name.size() != n.size()) continue;
        bool same = true;
        for (size_t i = 0; i < n.size(); ++i) if (towlower(k.name[i]) != towlower(n[i])) { same = false; break; }
        if (same) return &k;
    }
    return nullptr;
}
FN(CreateWindowExW) {
    uint32_t exstyle = (uint32_t)A(0), style = (uint32_t)A(3);
    uint64_t cls = A(1), name = A(2), parent = A(8), menu = A(9), inst = A(10), param = A(11);
    WndClass* k = find_class(cls);
    if (!k) { log("CreateWindowExW: unknown class"); set_last_error(1407); ret(c, 0); return; }
    screen_init();
    Window w{};
    {
        std::lock_guard<std::recursive_mutex> lk(g_wmu);
        w.hwnd = g_next_hwnd;
        g_next_hwnd += 0x10;
    }
    w.wndproc = k->wndproc;
    w.parent = parent;
    w.style = style;
    w.exstyle = exstyle;
    // top-level windows always fill the screen: the game draws into the whole surface
    w.x = 0; w.y = 0; w.w = g_sw; w.h = g_sh;
    if (parent) { w.x = (int32_t)A(4); w.y = (int32_t)A(5); w.w = (int32_t)A(6); w.h = (int32_t)A(7); }
    w.visible = style & 0x10000000;   // WS_VISIBLE
    w.title = gwstr8(name);
    uint64_t h = w.hwnd;
    {
        std::lock_guard<std::recursive_mutex> lk(g_wmu);
        g_windows[h] = w;
        if (!parent && !g_main) {
            std::lock_guard<std::mutex> qlk(g_qmu);
            g_main = h;
        }
    }
    log("CreateWindowExW \"%s\" -> %#llx (%dx%d)", w.title.c_str(), (unsigned long long)h, w.w, w.h);
    // CREATESTRUCTW for WM_NCCREATE / WM_CREATE
    uint64_t cs = vmalloc(80);
    w64(cs, param); w64(cs + 8, inst); w64(cs + 16, menu); w64(cs + 24, parent);
    w32(cs + 32, (uint32_t)w.h); w32(cs + 36, (uint32_t)w.w); w32(cs + 40, (uint32_t)w.y); w32(cs + 44, (uint32_t)w.x);
    w32(cs + 48, style); w64(cs + 56, name); w64(cs + 64, cls); w32(cs + 72, exstyle);
    if (!send(h, 0x81, 0, cs)) {   // WM_NCCREATE
        log("CreateWindowExW: WM_NCCREATE refused");
    }
    if ((int64_t)send(h, 0x01, 0, cs) == -1) {   // WM_CREATE
        std::lock_guard<std::recursive_mutex> lk(g_wmu);
        g_windows.erase(h);
        ret(c, 0);
        return;
    }
    send(h, 0x05, 0, ((uint64_t)(uint16_t)w.h << 16) | (uint16_t)w.w);   // WM_SIZE
    if (!parent) { g_focus = h; send(h, 0x06, 1, 0); send(h, 0x07, 0, 0); }   // WM_ACTIVATE, WM_SETFOCUS
    ret(c, h);
}
FN(DestroyWindow) {
    uint64_t h = A(0);
    send(h, 0x02, 0, 0);    // WM_DESTROY
    send(h, 0x82, 0, 0);    // WM_NCDESTROY
    std::lock_guard<std::recursive_mutex> lk(g_wmu);
    g_windows.erase(h);
    if (g_capture == h) g_capture = 0;
    ret(c, 1);
}
FN(DefWindowProcW) {
    uint32_t msg = (uint32_t)A(1);
    switch (msg) {
    case 0x81: ret(c, 1); return;                      // WM_NCCREATE
    case 0x10: post(A(0), 0x12, 0, 0); ret(c, 0); return;   // WM_CLOSE: quit (the game normally handles it)
    case 0x84: ret(c, 1); return;                      // WM_NCHITTEST: HTCLIENT
    case 0x20: ret(c, 0); return;                      // WM_SETCURSOR
    default: ret(c, 0);
    }
}
FN(ShowWindow) { if (Window* w = win(A(0))) { bool was = w->visible; w->visible = A32(1) != 0; ret(c, was); } else ret(c, 0); }
FN(UpdateWindow) { ret(c, 1); }
FN(IsWindowVisible) { Window* w = win(A(0)); ret(c, w && w->visible); }
FN(SetWindowPos) { ret(c, 1); }
FN(MoveWindow) { ret(c, 1); }
FN(BringWindowToTop) { ret(c, 1); }
FN(SetForegroundWindow) { ret(c, 1); }
FN(GetForegroundWindow) { ret(c, g_main); }
FN(GetActiveWindow) { ret(c, g_main); }
FN(SetFocus) { uint64_t o = g_focus; g_focus = A(0); ret(c, o); }
FN(SetParent) { ret(c, 0); }
FN(SetCapture) { uint64_t old = g_capture; g_capture = A(0); ret(c, old); }
FN(GetCapture) { ret(c, g_capture); }
FN(ReleaseCapture) { g_capture = 0; ret(c, 1); }
FN(WindowFromPoint) {
    // Win64 passes POINT by value in a single register.
    int x = (int32_t)A(0), y = (int32_t)(A(0) >> 32);
    ret(c, x >= 0 && y >= 0 && x < g_sw && y < g_sh ? g_main : 0);
}
FN(SetWindowTextW) { if (Window* w = win(A(0))) w->title = gwstr8(A(1)); ret(c, 1); }
static void put_rect(uint64_t p, int l, int t, int r, int b) { w32(p, (uint32_t)l); w32(p + 4, (uint32_t)t); w32(p + 8, (uint32_t)r); w32(p + 12, (uint32_t)b); }
FN(GetClientRect) {
    Window* w = win(A(0));
    if (!w && A(0) != DESKTOP) { ret(c, 0); return; }
    screen_init();
    put_rect(A(1), 0, 0, w ? w->w : g_sw, w ? w->h : g_sh);
    ret(c, 1);
}
FN(GetWindowRect) {
    Window* w = win(A(0));
    screen_init();
    if (w) put_rect(A(1), w->x, w->y, w->x + w->w, w->y + w->h);
    else put_rect(A(1), 0, 0, g_sw, g_sh);
    ret(c, 1);
}
FN(AdjustWindowRectEx) { ret(c, 1); }   // no borders: client and window rects are the same
FN(ClientToScreen) { ret(c, 1); }
FN(ScreenToClient) { ret(c, 1); }
FN(MapWindowPoints) { ret(c, 0); }
FN(IntersectRect) {
    int32_t a[4], b[4];
    std::memcpy(a, (void*)(uintptr_t)A(1), 16);
    std::memcpy(b, (void*)(uintptr_t)A(2), 16);
    int l = std::max(a[0], b[0]), t = std::max(a[1], b[1]), r = std::min(a[2], b[2]), bo = std::min(a[3], b[3]);
    if (l >= r || t >= bo) { put_rect(A(0), 0, 0, 0, 0); ret(c, 0); return; }
    put_rect(A(0), l, t, r, bo);
    ret(c, 1);
}
FN(GetWindowPlacement) {
    uint64_t p = A(1);
    Window* w = win(A(0));
    w32(p, 44); w32(p + 4, 0); w32(p + 8, 1);   // SW_SHOWNORMAL
    put_rect(p + 28, 0, 0, w ? w->w : g_sw, w ? w->h : g_sh);
    ret(c, 1);
}
FN(SetWindowPlacement) { ret(c, 1); }
FN(GetWindowLongPtrW) {
    Window* w = win(A(0));
    int64_t i = AI(1);
    if (!w) { ret(c, 0); return; }
    switch (i) {
    case -4: ret(c, w->wndproc); return;     // GWLP_WNDPROC
    case -16: ret(c, w->style); return;      // GWL_STYLE
    case -20: ret(c, w->exstyle); return;    // GWL_EXSTYLE
    case -8: ret(c, w->parent); return;      // GWLP_HWNDPARENT
    default: ret(c, w->longs[i]);
    }
}
FN(GetWindowLongW) { GetWindowLongPtrW(c); c->r[0] = (uint32_t)c->r[0]; }
FN(SetWindowLongPtrW) {
    Window* w = win(A(0));
    int64_t i = AI(1);
    uint64_t v = A(2);
    if (!w) { ret(c, 0); return; }
    uint64_t old;
    switch (i) {
    case -4: old = w->wndproc; w->wndproc = v; break;
    case -16: old = w->style; w->style = (uint32_t)v; break;
    case -20: old = w->exstyle; w->exstyle = (uint32_t)v; break;
    default: old = w->longs[i]; w->longs[i] = v; break;
    }
    ret(c, old);
}
FN(GetLayeredWindowAttributes) { ret(c, 0); }
FN(FindWindowA) { ret(c, 0); }
FN(FindWindowExA) { ret(c, 0); }
FN(EnumWindows) { ret(c, 1); }
FN(GetDlgItem) { ret(c, 0); }
FN(SetDlgItemTextW) { ret(c, 1); }
FN(SetDlgItemTextA) { ret(c, 1); }
FN(GetDlgItemTextW) { if (A(2) && A(3)) w16(A(2), 0); ret(c, 0); }
FN(EndDialog) { ret(c, 1); }
FN(DialogBoxParamW) { log("DialogBoxParamW: dialogs aren't shown"); ret(c, ~0ull); }
FN(CreateDialogParamW) { ret(c, 0); }
FN(IsDialogMessageW) { ret(c, 0); }
FN(DrawTextW) { ret(c, 16); }
FN(wsprintfW) {
    // only used for short labels; the format is copied without expanding arguments
    auto f = gwstr(A(1));
    put_wstr(A(0), 1024, f);
    ret(c, f.size());
}
FN(MessageBoxW) { log("MessageBox: %s: %s", gwstr8(A(2)).c_str(), gwstr8(A(1)).c_str()); ret(c, 1); }   // IDOK
FN(MessageBoxA) { log("MessageBox: %s: %s", gstr(A(2)).c_str(), gstr(A(1)).c_str()); ret(c, 1); }
FN(SetProcessDPIAware) { ret(c, 1); }
FN(LoadCursorW) { ret(c, 0x20001); }
FN(LoadImageW) { ret(c, 0x20002); }
FN(SetCursor) { ret(c, 0x20001); }
static int g_mouse_x, g_mouse_y;
FN(GetCursorPos) { w32(A(0), (uint32_t)g_mouse_x); w32(A(0) + 4, (uint32_t)g_mouse_y); ret(c, 1); }
FN(SetCursorPos) { g_mouse_x = (int32_t)A(0); g_mouse_y = (int32_t)A(1); ret(c, 1); }
FN(SetWindowsHookExW) { ret(c, 0x30001); }
FN(UnhookWindowsHookEx) { ret(c, 1); }
FN(CallNextHookEx) { ret(c, 0); }

// ================================================================ messages
// Direct touch input for Win64 games using the window procedure. Keep both
// edges even when Android delivers a complete tap between two game frames.
static std::atomic<bool> g_touch_down[256]{};
void window_input(int vk, int value, int x, int y) {
    std::lock_guard<std::mutex> lk(g_qmu);
    if (!g_main) return;
    static uint32_t flags = 0, pos = 0;
    if (vk == 0) {
        pos = (uint16_t)x | ((uint32_t)(uint16_t)y << 16);
        if (!g_queue.empty() && g_queue.back().touch && g_queue.back().msg == 0x200)
            g_queue.back().lp = pos;
        else g_queue.push_back({g_main, 0x200, flags, pos, true});
        return;
    }
    if (vk == -1) {
        g_queue.push_back({g_main, 0x20a, flags | ((uint32_t)(uint16_t)(value * 120) << 16), pos, true});
        return;
    }
    if (vk == 1 || vk == 2) {
        uint32_t mask = (uint32_t)vk;
        flags = value ? flags | mask : flags & ~mask;
        uint32_t msg = vk == 1 ? 0x201 : 0x204;
        g_queue.push_back({g_main, msg + (value ? 0u : 1u), flags, pos, true});
        return;
    }
    uint32_t scan;
    switch (vk) {
    case 'W': scan = 0x11; break;
    case 'A': scan = 0x1e; break;
    case 'S': scan = 0x1f; break;
    case 'D': scan = 0x20; break;
    case 'E': scan = 0x12; break;
    case 'R': scan = 0x13; break;
    case 0x1b: scan = 1; break;
    case 0x10: scan = 0x2a; flags = value ? flags | 4u : flags & ~4u; break; // left Shift
    default: return;
    }
    uint32_t lp = 1u | (scan << 16) | (value ? 0 : 0xc0000000u);
    g_queue.push_back({g_main, value ? 0x100u : 0x101u, (uint64_t)vk, lp, true});
}

// Set 1 scan codes for the keys a touch layout presses (bit 8: an extended key)
static uint32_t vk_scan(int vk) {
    static const uint8_t letters[26] = {0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                        0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c};
    if (vk >= 'A' && vk <= 'Z') return letters[vk - 'A'];
    if (vk >= '1' && vk <= '9') return 0x02 + (vk - '1');
    if (vk == '0') return 0x0b;
    if (vk >= 0x70 && vk <= 0x79) return 0x3b + (vk - 0x70);   // F1-F10
    switch (vk) {
    case 0x7a: return 0x57; case 0x7b: return 0x58;           // F11, F12
    case 0x08: return 0x0e; case 0x09: return 0x0f; case 0x0d: return 0x1c; case 0x1b: return 0x01; case 0x20: return 0x39;
    case 0x10: case 0xa0: return 0x2a; case 0xa1: return 0x36; case 0x11: case 0xa2: return 0x1d; case 0x12: case 0xa4: return 0x38;
    case 0x25: return 0x14b; case 0x26: return 0x148; case 0x27: return 0x14d; case 0x28: return 0x150;   // arrows
    case 0x2d: return 0x152; case 0x2e: return 0x153; case 0x24: return 0x147; case 0x23: return 0x14f;
    case 0x21: return 0x149; case 0x22: return 0x151;
    case 0xbd: return 0x0c; case 0xbb: return 0x0d; case 0xbc: return 0x33; case 0xbe: return 0x34; case 0xbf: return 0x35;
    }
    return 0;
}
static int vk_char(int vk) {   // MAPVK_VK_TO_CHAR: the unshifted character a key types
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || vk == ' ' || vk == 0x0d || vk == 0x08 || vk == 0x09 || vk == 0x1b) return vk;
    switch (vk) { case 0xbd: return '-'; case 0xbb: return '='; case 0xbc: return ','; case 0xbe: return '.'; case 0xbf: return '/'; }
    return 0;
}
static bool g_key_msgs = false;
void set_key_messages(bool on) { g_key_msgs = on; }
static void key_messages() {   // keys the platform reports pressed or released, as the window messages Windows sends
    if (!g_main) return;
    // the on-screen keyboard (for every game that has a window, Unity's included): characters as WM_CHAR, and
    // Backspace / Enter tapped as down, character, up
    for (uint32_t v; (v = kplat::text_take()) != 0;) {
        if (v & kplat::TEXT_KEY) {
            int vk = (int)(v & 0xff);
            uint32_t sc = vk_scan(vk);
            uint64_t lp = 1u | ((sc & 0xff) << 16);
            post(g_main, 0x100, (uint64_t)vk, lp);
            if (vk == 0x08 || vk == 0x0d || vk == 0x09) post(g_main, 0x102, (uint64_t)vk, lp);
            post(g_main, 0x101, (uint64_t)vk, lp | 0xc0000000u);
        } else {
            post(g_main, 0x102, (uint64_t)(v & 0xffff), 1);
        }
    }
    if (!g_key_msgs) return;
    static bool down[256];
    for (int vk = 8; vk < 0xff; ++vk) {
        if (vk == 0x10 || vk == 0x11 || vk == 0x12) continue;   // sent as their left-hand keys
        int ask = vk == 0xa0 ? 0x10 : vk == 0xa2 ? 0x11 : vk == 0xa4 ? 0x12 : vk;
        bool is = kplat::key_down(ask);
        if (is == down[vk]) continue;
        down[vk] = is;
        uint32_t sc = vk_scan(vk);
        int send_vk = vk == 0xa0 ? 0x10 : vk == 0xa2 ? 0x11 : vk == 0xa4 ? 0x12 : vk;   // WM_KEYDOWN carries VK_SHIFT etc.
        uint64_t lp = 1u | ((sc & 0xff) << 16) | (sc & 0x100 ? 1u << 24 : 0) | (is ? 0 : 0xc0000000u);
        bool sys = vk == 0xa4;   // Alt: WM_SYSKEYDOWN
        post(g_main, is ? (sys ? 0x104u : 0x100u) : (sys ? 0x105u : 0x101u), (uint64_t)send_vk, lp);
        if (is) {
            int ch = vk_char(vk);
            if (ch >= 'A' && ch <= 'Z' && !kplat::key_down(0x10)) ch += 32;
            if (ch && vk != 0x1b) post(g_main, 0x102, (uint64_t)ch, lp);   // WM_CHAR
        }
    }
}
static bool g_quit_posted = false;
// The mouse as window messages (WM_MOUSEMOVE and the button messages), for games that read it that way (Unity):
// a touch puts the cursor where it lands and holds the left button
static bool g_mouse_msgs = false;
static uint32_t g_mouse_buttons = 0;
void set_mouse_messages(bool on) { g_mouse_msgs = on; }
static void mouse_messages() {
    if (!g_mouse_msgs || !g_main || g_vr) return;      // (a VR game: drags turn the player's head, k64_vrhands.cpp)
    kplat::Mouse m = kplat::mouse_take();
    int x = g_mouse_x, y = g_mouse_y;
    if (m.abs) { x = (int)m.ax; y = (int)m.ay; }
    else { x += m.dx; y += m.dy; }
    if (g_sw) { x = std::max(0, std::min(x, g_sw - 1)); y = std::max(0, std::min(y, g_sh - 1)); }
    uint64_t lp = ((uint64_t)(uint16_t)y << 16) | (uint16_t)x;
    auto keys = [&](uint32_t b) { return (uint64_t)((b & 1 ? 1 : 0) | (b & 2 ? 2 : 0) | (b & 4 ? 0x10 : 0)); };   // MK_LBUTTON, MK_RBUTTON, MK_MBUTTON
    if (x != g_mouse_x || y != g_mouse_y) {
        g_mouse_x = x;
        g_mouse_y = y;
        post(g_main, 0x200, keys(g_mouse_buttons), lp);    // WM_MOUSEMOVE
    }
    static const uint32_t down[3] = {0x201, 0x204, 0x207}, up[3] = {0x202, 0x205, 0x208};
    for (int b = 0; b < 3; ++b) {
        bool was = g_mouse_buttons >> b & 1, is = m.buttons >> b & 1;
        if (was == is) continue;
        g_mouse_buttons ^= 1u << b;
        post(g_main, is ? down[b] : up[b], keys(g_mouse_buttons), lp);
    }
    if (m.wheel) post(g_main, 0x20A, ((uint64_t)(uint16_t)(int16_t)(m.wheel * 120) << 16) | keys(g_mouse_buttons), lp);   // WM_MOUSEWHEEL
}
static void pump_platform() {
    kplat::poll();
    mouse_messages();
    key_messages();
    if (kplat::quit_requested() && !g_quit_posted && g_main) {
        g_quit_posted = true;
        post(g_main, 0x10, 0, 0);   // WM_CLOSE
    }
}
static bool take(uint64_t msg, uint64_t hwnd, uint32_t lo, uint32_t hi, bool remove) {
    std::lock_guard<std::mutex> lk(g_qmu);
    for (auto it = g_queue.begin(); it != g_queue.end(); ++it) {
        if (hwnd && it->hwnd != hwnd) continue;
        if ((lo || hi) && (it->msg < lo || it->msg > hi)) continue;
        if (it->touch && remove) {
            if (it->msg == 0x100 || it->msg == 0x101) {
                g_touch_down[it->wp] = it->msg == 0x100;
                if (it->wp == 0x10) g_touch_down[0xa0] = it->msg == 0x100;
            } else {
                g_mouse_x = (uint16_t)it->lp;
                g_mouse_y = (uint16_t)(it->lp >> 16);
                g_touch_down[1] = it->wp & 1;
                g_touch_down[2] = it->wp & 2;
            }
        }
        w64(msg, it->hwnd); w32(msg + 8, it->msg); w64(msg + 16, it->wp); w64(msg + 24, it->lp);
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        w32(msg + 32, (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
        w32(msg + 36, (uint32_t)g_mouse_x); w32(msg + 40, (uint32_t)g_mouse_y);
        if (remove) g_queue.erase(it);
        return true;
    }
    return false;
}
FN(PeekMessageW) {
    pump_platform();
    ret(c, take(A(0), A(1), (uint32_t)A(2), (uint32_t)A(3), A32(4) & 1));
}
FN(TranslateMessage) { ret(c, 0); }
FN(DispatchMessageW) {
    uint64_t m = A(0);
    ret(c, send(m64(m), m32(m + 8), m64(m + 16), m64(m + 24)));
}
FN(SendMessageW) { ret(c, send(A(0), (uint32_t)A(1), A(2), A(3))); }
FN(SendMessageA) { ret(c, send(A(0), (uint32_t)A(1), A(2), A(3))); }
FN(PostMessageW) { post(A(0), (uint32_t)A(1), A(2), A(3)); ret(c, 1); }
FN(PostThreadMessageW) { post(0, (uint32_t)A(1), A(2), A(3)); ret(c, 1); }
FN(MsgWaitForMultipleObjectsEx) {
    uint32_t n = (uint32_t)A(0), ms = (uint32_t)A(2);
    pump_platform();
    { std::lock_guard<std::mutex> lk(g_qmu); if (!g_queue.empty()) { ret(c, n); return; } }
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(ms, 2)));
    ret(c, 0x102);   // WAIT_TIMEOUT
}

// ================================================================ keyboard and mouse state
static bool key_pressed(int vk) {
    return (vk >= 0 && vk < 256 && g_touch_down[vk]) || kplat::key_down(vk);
}
FN(GetAsyncKeyState) { ret(c, key_pressed((int)A32(0)) ? 0x8000 : 0); }
FN(GetKeyState) { ret(c, key_pressed((int)A32(0)) ? 0xFF80 : 0); }
FN(keybd_event) { ret(c, 0); }
FN(GetRawInputDeviceList) { if (A(1)) w32(A(1), 0); ret(c, 0); }
FN(GetRawInputDeviceInfoA) { ret(c, ~0ull); }

// ================================================================ monitors and display modes
static constexpr uint64_t MONITOR = 0x50001;
FN(MonitorFromWindow) { ret(c, MONITOR); }
FN(MonitorFromPoint) { ret(c, MONITOR); }
FN(IsIconic) { ret(c, 0); }   // never minimised
FN(InvalidateRect) { ret(c, 1); }
FN(SetLayeredWindowAttributes) { ret(c, 1); }
FN(GetMonitorInfoW) {
    screen_init();
    uint64_t p = A(1);
    uint32_t size = m32(p);
    put_rect(p + 4, 0, 0, g_sw, g_sh);
    put_rect(p + 20, 0, 0, g_sw, g_sh);
    w32(p + 36, 1);   // MONITORINFOF_PRIMARY
    if (size >= 104) put_wstr(p + 40, 32, u"\\\\.\\DISPLAY1");
    ret(c, 1);
}
static bool display_mode(int64_t mode, uint64_t dm, bool wide) {
    screen_init();
    if (mode != -1 && mode != -2 && mode != 0) return false;
    int name = wide ? 64 : 32, form = wide ? 64 : 32;
    uint64_t base = dm + name;        // dmSpecVersion
    uint64_t after_form = base + 38 + form;   // dmLogPixels
    w16(base + 4, wide ? 220 : 156);   // dmSize
    w32(base + 8, 0x5C0000);        // dmFields: BITSPERPEL | PELSWIDTH | PELSHEIGHT | DISPLAYFREQUENCY
    w32(after_form + 2, 32);        // dmBitsPerPel
    w32(after_form + 6, (uint32_t)g_sw);
    w32(after_form + 10, (uint32_t)g_sh);
    w32(after_form + 18, 60);       // dmDisplayFrequency
    return true;
}
FN(EnumDisplaySettingsW) { ret(c, display_mode(AI(1), A(2), true)); }
FN(EnumDisplaySettingsA) { ret(c, display_mode(AI(1), A(2), false)); }
FN(EnumDisplayDevicesW) {
    if (A32(1) != 0) { ret(c, 0); return; }
    uint64_t p = A(2);
    put_wstr(p + 4, 32, u"\\\\.\\DISPLAY1");
    put_wstr(p + 68, 128, u"PocketKiln Display");
    w32(p + 324, 5);   // ATTACHED_TO_DESKTOP | PRIMARY_DEVICE
    ret(c, 1);
}
FN(GetSystemMetrics) {
    screen_init();
    switch (A32(0)) {
    case 0: case 16: case 78: ret(c, g_sw); return;    // SM_CXSCREEN, SM_CXFULLSCREEN, SM_CXVIRTUALSCREEN
    case 1: case 17: case 79: ret(c, g_sh); return;
    case 80: ret(c, 1); return;                        // SM_CMONITORS
    case 43: ret(c, 3); return;                        // SM_CMOUSEBUTTONS
    default: ret(c, 0);
    }
}

// ================================================================ clipboard (game-local)
static std::u16string g_clip;
FN(OpenClipboard) { ret(c, 1); }
FN(CloseClipboard) { ret(c, 1); }
FN(EmptyClipboard) { g_clip.clear(); ret(c, 1); }
FN(IsClipboardFormatAvailable) { ret(c, A32(0) == 13 && !g_clip.empty()); }   // CF_UNICODETEXT
FN(GetClipboardData) { ret(c, 0); }
FN(SetClipboardData) { ret(c, A(1)); }

// ================================================================ GDI32
FN(GetDC) { ret(c, 0x60001); }
FN(ReleaseDC) { ret(c, 1); }
FN(GetDeviceCaps) {
    screen_init();
    switch (A32(1)) {
    case 88: case 90: ret(c, 96); return;   // LOGPIXELSX/Y
    case 8: ret(c, g_sw); return;           // HORZRES
    case 10: ret(c, g_sh); return;          // VERTRES
    case 12: ret(c, 32); return;            // BITSPIXEL
    case 116: ret(c, 60); return;           // VREFRESH
    default: ret(c, 0);
    }
}
FN(SelectObject) { ret(c, 0x60002); }
struct Region { int left, top, right, bottom; };
static std::mutex g_region_mu;
static std::unordered_map<uint64_t, Region> g_regions;
FN(CreateRectRgn) {
    std::lock_guard<std::mutex> lk(g_region_mu);
    static uint64_t next = 0x61000;
    g_regions[next] = {(int)A(0), (int)A(1), (int)A(2), (int)A(3)};
    ret(c, next++);
}
FN(PtInRegion) {
    std::lock_guard<std::mutex> lk(g_region_mu);
    auto it = g_regions.find(A(0));
    if (it == g_regions.end()) { ret(c, 0); return; }
    auto& r = it->second;
    int x = (int)A(1), y = (int)A(2);
    ret(c, x >= r.left && x < r.right && y >= r.top && y < r.bottom);
}
FN(DeleteObject) {
    std::lock_guard<std::mutex> lk(g_region_mu);
    g_regions.erase(A(0));
    ret(c, 1);
}
FN(GetStockObject) { ret(c, 0x60003); }
FN(CreateRectRgnIndirect) { ret(c, 0x60004); }
FN(CombineRgn) { ret(c, 2); }   // SIMPLEREGION
FN(GetRgnBox) { put_rect(A(1), 0, 0, g_sw, g_sh); ret(c, 2); }

// ================================================================ more of USER32 (Unity's player)
FN(RegisterClassW) { RegisterClassExW(c); }     // WNDCLASSW has the same layout from lpfnWndProc on
FN(UnregisterClassW) { ret(c, 1); }
FN(PeekMessageA) { PeekMessageW(c); }
FN(DispatchMessageA) { DispatchMessageW(c); }
FN(GetMessageW) {
    // waits for a message; 0 for WM_QUIT
    for (;;) {
        pump_platform();
        if (take(A(0), A(1), (uint32_t)A(2), (uint32_t)A(3), true)) { ret(c, m32(A(0) + 8) == 0x12 ? 0 : 1); return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}
FN(GetMessageA) { GetMessageW(c); }
FN(GetWindowLongA) { GetWindowLongW(c); }
FN(SetWindowLongPtrA) { SetWindowLongPtrW(c); }
FN(SetWindowLongA) { SetWindowLongPtrW(c); c->r[0] = (uint32_t)c->r[0]; }
FN(SetWindowLongW) { SetWindowLongPtrW(c); c->r[0] = (uint32_t)c->r[0]; }
FN(LoadCursorA) { ret(c, 0x20001); }
FN(LoadIconA) { ret(c, 0x20003); }
FN(LoadIconW) { ret(c, 0x20003); }
FN(DestroyCursor) { ret(c, 1); }
FN(DestroyIcon) { ret(c, 1); }
static int g_cursor_count = 0;
extern "C" void kiln_show_count_set(int n) __attribute__((weak));   // rt_user32.cpp, when it's linked in (the app)
FN(ShowCursor) {
    g_cursor_count += A32(0) ? 1 : -1;
    if (kiln_show_count_set) kiln_show_count_set(g_cursor_count);
    ret(c, (uint32_t)g_cursor_count);
}
FN(ClipCursor) { ret(c, 1); }
FN(TrackMouseEvent) { ret(c, 1); }
FN(GetKeyboardLayout) { ret(c, 0x04090409); }
FN(GetKeyboardLayoutNameW) { put_wstr(A(0), 9, u"00000409"); ret(c, 1); }
FN(MapVirtualKeyW) {   // (code, type): 0 VK to scan code, 1/3 scan code to VK, 2 VK to character
    uint32_t code = (uint32_t)A(0), type = (uint32_t)A(1);
    if (type == 0 || type == 4) { ret(c, vk_scan((int)code) & 0xff); return; }
    if (type == 2) { ret(c, (uint64_t)vk_char((int)code)); return; }
    if (type == 1 || type == 3) {
        for (int vk = 8; vk < 0xff; ++vk) if ((vk_scan(vk) & 0xff) == (code & 0xff) && vk_scan(vk)) { ret(c, (uint64_t)vk); return; }
        ret(c, 0);
        return;
    }
    ret(c, 0);
}
FN(ToUnicode) { ret(c, 0); }
FN(GetKeyNameTextW) { if (A(1) && A32(2)) w16(A(1), 0); ret(c, 0); }
FN(SystemParametersInfoW) {
    uint32_t action = (uint32_t)A(0);
    screen_init();
    if (action == 0x30 && A(2)) { put_rect(A(2), 0, 0, g_sw, g_sh); ret(c, 1); return; }   // SPI_GETWORKAREA
    if (A(2) && A32(1) && A32(1) <= 4096) std::memset((void*)(uintptr_t)A(2), 0, A32(1));
    else if (A(2) && (action & 0xF000) == 0) w32(A(2), 0);
    ret(c, 1);
}
FN(GetDesktopWindow) { ret(c, DESKTOP); }
FN(GetFocus) { ret(c, g_focus); }
FN(GetParent) { Window* w = win(A(0)); ret(c, w ? w->parent : 0); }
FN(GetMonitorInfoA) {
    screen_init();
    uint64_t p = A(1);
    uint32_t size = m32(p);
    put_rect(p + 4, 0, 0, g_sw, g_sh);
    put_rect(p + 20, 0, 0, g_sw, g_sh);
    w32(p + 36, 1);
    if (size >= 72) put_str(p + 40, 32, "\\\\.\\DISPLAY1");
    ret(c, 1);
}
FN(EnumDisplayMonitors) {
    screen_init();
    uint64_t r = vmalloc(16);
    put_rect(r, 0, 0, g_sw, g_sh);
    if (A(2)) call_guest(A(2), {MONITOR, 0, r, A(3)});
    ret(c, 1);
}
FN(EnumDisplayDevicesA) {
    if (A32(1) != 0) { ret(c, 0); return; }
    uint64_t p = A(2);
    put_str(p + 4, 32, "\\\\.\\DISPLAY1");
    put_str(p + 36, 128, "PocketKiln Display");
    w32(p + 164, 5);
    ret(c, 1);
}
FN(MonitorFromRect) { ret(c, MONITOR); }
FN(RegisterRawInputDevices) { ret(c, 1); }
FN(GetRawInputData) { ret(c, ~0u); }
FN(GetRawInputBuffer) { ret(c, 0); }
FN(GetRawInputDeviceInfoW) { ret(c, ~0u); }
FN(RegisterDeviceNotificationW) { ret(c, 0x70001); }
FN(UnregisterDeviceNotification) { ret(c, 1); }
FN(MsgWaitForMultipleObjects) {
    uint32_t n = (uint32_t)A(0), ms = (uint32_t)A(3);
    pump_platform();
    { std::lock_guard<std::mutex> lk(g_qmu); if (!g_queue.empty()) { ret(c, n); return; } }
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(ms, 2)));
    ret(c, 0x102);
}
FN(PostQuitMessage) { log("PostQuitMessage(%u) from %#llx", (unsigned)A32(0), (unsigned long long)m64(c->r[4])); post(0, 0x12, A32(0), 0); ret(c, 0); }
static std::atomic<uint64_t> g_timer_id{1};
FN(SetTimer) { ret(c, A(1) ? A(1) : g_timer_id++); }
FN(KillTimer) { ret(c, 1); }
FN(ValidateRect) { ret(c, 1); }
FN(PtInRect) {
    int x = (int32_t)(A(1) & 0xFFFFFFFF), y = (int32_t)(A(1) >> 32);
    uint64_t r = A(0);
    ret(c, x >= (int32_t)m32(r) && x < (int32_t)m32(r + 8) && y >= (int32_t)m32(r + 4) && y < (int32_t)m32(r + 12));
}
FN(OffsetRect) {
    uint64_t r = A(0);
    int dx = (int32_t)A(1), dy = (int32_t)A(2);
    put_rect(r, (int32_t)m32(r) + dx, (int32_t)m32(r + 4) + dy, (int32_t)m32(r + 8) + dx, (int32_t)m32(r + 12) + dy);
    ret(c, 1);
}
FN(CopyRect) { if (A(0) && A(1)) std::memcpy((void*)(uintptr_t)A(0), (void*)(uintptr_t)A(1), 16); ret(c, 1); }
FN(GetDoubleClickTime) { ret(c, 500); }
FN(GetCaretBlinkTime) { ret(c, 530); }
FN(GetMessageExtraInfo) { ret(c, 0); }
FN(GetThreadDesktop) { ret(c, 0x80001); }
FN(GetUserObjectInformationA) { ret(c, 0); }
FN(AllowSetForegroundWindow) { ret(c, 1); }
FN(DragDetect) { ret(c, 0); }
FN(SendDlgItemMessageW) { ret(c, 0); }
FN(SendMessageTimeoutA) { uint64_t r = send(A(0), (uint32_t)A(1), A(2), A(3)); if (A(6)) w64(A(6), r); ret(c, 1); }
static std::atomic<uint32_t> g_wm_next{0xC100};
FN(RegisterWindowMessageA) { ret(c, g_wm_next++); }
FN(RegisterWindowMessageW) { ret(c, g_wm_next++); }
FN(IsWindow) { ret(c, win(A(0)) != nullptr); }
FN(GetWindowThreadProcessId) { if (A(1)) w32(A(1), 1); ret(c, 1); }

// called by the D3D11 layer after each Present, so the window gets input and the platform its frame hook
void user32_frame() { pump_platform(); }

void register_user32() {
#define R(name) reg_import("user32.dll", #name, name)
    R(RegisterClassExW); R(CreateWindowExW); R(DestroyWindow); R(DefWindowProcW); R(ShowWindow); R(UpdateWindow);
    R(IsWindowVisible); R(SetWindowPos); R(MoveWindow); R(BringWindowToTop); R(SetForegroundWindow); R(GetForegroundWindow);
    R(GetActiveWindow); R(SetFocus); R(SetParent); R(WindowFromPoint); R(GetCapture); R(SetCapture); R(ReleaseCapture); R(SetWindowTextW); R(GetClientRect);
    R(GetWindowRect); R(AdjustWindowRectEx); R(ClientToScreen); R(ScreenToClient); R(MapWindowPoints); R(IntersectRect);
    R(GetWindowPlacement); R(SetWindowPlacement); R(GetWindowLongPtrW); R(GetWindowLongW); R(SetWindowLongPtrW);
    R(GetLayeredWindowAttributes); R(FindWindowA); R(FindWindowExA); R(EnumWindows); R(GetDlgItem); R(SetDlgItemTextW);
    R(SetDlgItemTextA); R(GetDlgItemTextW); R(EndDialog); R(DialogBoxParamW); R(CreateDialogParamW); R(IsDialogMessageW);
    R(DrawTextW); R(wsprintfW); R(MessageBoxW); R(MessageBoxA); R(SetProcessDPIAware); R(LoadCursorW); R(LoadImageW);
    R(SetCursor); R(GetCursorPos); R(SetCursorPos); R(SetWindowsHookExW); R(UnhookWindowsHookEx); R(CallNextHookEx);
    R(PeekMessageW); R(TranslateMessage); R(DispatchMessageW); R(SendMessageW); R(SendMessageA); R(PostMessageW);
    R(PostThreadMessageW); R(MsgWaitForMultipleObjectsEx); R(GetAsyncKeyState); R(GetKeyState); R(keybd_event);
    R(GetRawInputDeviceList); R(GetRawInputDeviceInfoA); R(MonitorFromWindow); R(MonitorFromPoint); R(IsIconic); R(InvalidateRect); R(SetLayeredWindowAttributes); R(GetMonitorInfoW); R(EnumDisplaySettingsW);
    R(EnumDisplaySettingsA); R(EnumDisplayDevicesW); R(GetSystemMetrics); R(OpenClipboard); R(CloseClipboard); R(EmptyClipboard);
    R(IsClipboardFormatAvailable); R(GetClipboardData); R(SetClipboardData);
    R(RegisterClassW); R(UnregisterClassW); R(PeekMessageA); R(DispatchMessageA); R(GetMessageW); R(GetMessageA);
    R(GetWindowLongA); R(SetWindowLongPtrA); R(SetWindowLongA); R(SetWindowLongW); R(LoadCursorA); R(LoadIconA); R(LoadIconW);
    R(DestroyCursor); R(DestroyIcon); R(ShowCursor); R(ClipCursor); R(TrackMouseEvent); R(GetKeyboardLayout);
    R(GetKeyboardLayoutNameW); R(MapVirtualKeyW); R(ToUnicode); R(GetKeyNameTextW); R(SystemParametersInfoW);
    R(GetDesktopWindow); R(GetFocus); R(GetParent); R(GetMonitorInfoA); R(EnumDisplayMonitors); R(EnumDisplayDevicesA);
    R(MonitorFromRect); R(RegisterRawInputDevices); R(GetRawInputData); R(GetRawInputBuffer); R(GetRawInputDeviceInfoW);
    R(RegisterDeviceNotificationW); R(UnregisterDeviceNotification); R(MsgWaitForMultipleObjects); R(PostQuitMessage);
    R(SetTimer); R(KillTimer); R(ValidateRect); R(PtInRect); R(OffsetRect); R(CopyRect); R(GetDoubleClickTime);
    R(GetCaretBlinkTime); R(GetMessageExtraInfo); R(GetThreadDesktop); R(GetUserObjectInformationA); R(AllowSetForegroundWindow);
    R(DragDetect); R(SendDlgItemMessageW); R(SendMessageTimeoutA); R(RegisterWindowMessageA); R(RegisterWindowMessageW);
    R(IsWindow); R(GetWindowThreadProcessId);
    reg_import("user32.dll", "MapVirtualKeyA", MapVirtualKeyW);
    reg_import("user32.dll", "MapVirtualKeyExA", MapVirtualKeyW);
    reg_import("user32.dll", "MapVirtualKeyExW", MapVirtualKeyW);
#undef R
#define G(name) reg_import("gdi32.dll", #name, name)
    G(SelectObject); G(DeleteObject); G(GetStockObject); G(CreateRectRgn); G(PtInRegion); G(CreateRectRgnIndirect); G(CombineRgn); G(GetRgnBox); G(GetDeviceCaps);
#undef G
    reg_import("user32.dll", "GetDC", GetDC);
    reg_import("user32.dll", "ReleaseDC", ReleaseDC);
}

} // namespace k64
