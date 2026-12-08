// PocketKiln runtime - USER32 replacement (one window, message pump, input).
// SPDX-License-Identifier: MIT
#include "rt_host.h"
#include "platform.h"

#include <deque>
#include <map>
#include <mutex>

namespace krt {

#define A(n) arg(c, n)

struct Msg { uint32_t hwnd, msg, wp, lp; };
static std::map<std::string, uint32_t> g_classes;   // class name (lower) -> wndproc
static uint32_t g_hwnd = 0x00010010;
static uint32_t g_wndproc = 0;
static std::deque<Msg> g_msgs;
static std::mutex g_msg_mu;
static bool g_quit = false;
static bool g_prev_keys[256];
static int g_win_w = 640, g_win_h = 480;

uint32_t main_hwnd() { return g_hwnd; }

static std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }

static uint32_t call_wndproc(uint32_t proc, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!proc) return 0;
    return call_guest(cpu_current(), proc, {hwnd, msg, wp, lp});
}

static void RegisterClassA(KCpu* c) {
    uint32_t wc = A(0);
    uint32_t proc = rd32(wc + 4);
    uint32_t name = rd32(wc + 36);
    std::string n = name < 0x10000 ? "#" + std::to_string(name) : gstr(name);
    g_classes[lower(n)] = proc;
    log("RegisterClassA(%s) wndproc=%08X", n.c_str(), proc);
    ret(c, 1, 0xC001 + (uint32_t)g_classes.size());
}
static void CreateWindowExA(KCpu* c) {
    uint32_t cls = A(1);
    std::string n = cls < 0x10000 ? "#" + std::to_string(cls) : gstr(cls);
    g_wndproc = g_classes[lower(n)];
    g_win_w = (int)A(6) > 0 ? (int)A(6) : 640;
    g_win_h = (int)A(7) > 0 ? (int)A(7) : 480;
    g_proc.main_hwnd = g_hwnd;
    log("CreateWindowExA(class=%s, title=\"%s\", %dx%d) -> %08X", n.c_str(), A(2) ? gstr(A(2)).c_str() : "", g_win_w, g_win_h, g_hwnd);
    // WM_CREATE with a minimal CREATESTRUCT
    uint32_t cs = galloc(48, true);
    wr32(cs + 0, A(11));
    wr32(cs + 20, (uint32_t)g_win_h); wr32(cs + 24, (uint32_t)g_win_w);
    uint32_t saved_eax = c->eax;
    call_wndproc(g_wndproc, g_hwnd, 0x0001, 0, cs);
    (void)saved_eax;
    ret(c, 12, g_hwnd);
}
static void DefWindowProcA(KCpu* c) {
    uint32_t msg = A(1);
    uint32_t r = 0;
    if (msg == 0x0010) { // WM_CLOSE
        std::lock_guard<std::mutex> lk(g_msg_mu);
        g_msgs.push_back({g_hwnd, 0x0002, 0, 0});
    }
    ret(c, 4, r);
}
static void CallWindowProcA(KCpu* c) {
    uint32_t r = call_wndproc(A(0), A(1), A(2), A(3), A(4));
    ret(c, 5, r);
}
static void SendMessageA(KCpu* c) { ret(c, 4, call_wndproc(g_wndproc, A(0), A(1), A(2), A(3))); }
static void SetWindowLongA(KCpu* c) {
    int32_t idx = (int32_t)A(1);
    uint32_t old = 0;
    if (idx == -4) { old = g_wndproc; g_wndproc = A(2); }
    ret(c, 3, old);
}

static void pump_input() {
    kplat::poll();
    if (kplat::quit_requested() && !g_quit) {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        g_msgs.push_back({g_hwnd, 0x0010, 0, 0}); // WM_CLOSE
        g_quit = true;
    }
    for (int vk = 1; vk < 256; ++vk) {
        bool d = kplat::key_down(vk);
        if (d != g_prev_keys[vk]) {
            g_prev_keys[vk] = d;
            std::lock_guard<std::mutex> lk(g_msg_mu);
            g_msgs.push_back({g_hwnd, d ? 0x0100u : 0x0101u, (uint32_t)vk, d ? 1u : 0xC0000001u});
        }
    }
}

static void PeekMessageA(KCpu* c) {
    uint32_t pmsg = A(0), remove = A(4);
    pump_input();
    Msg m{};
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        if (!g_msgs.empty()) {
            m = g_msgs.front();
            have = true;
            if (remove & 1) g_msgs.pop_front();
        }
    }
    if (!have) { ret(c, 5, 0); return; }
    wr32(pmsg + 0, m.hwnd); wr32(pmsg + 4, m.msg); wr32(pmsg + 8, m.wp); wr32(pmsg + 12, m.lp);
    wr32(pmsg + 16, 0); wr32(pmsg + 20, 0); wr32(pmsg + 24, 0);
    ret(c, 5, 1);
}
static void TranslateMessage(KCpu* c) { ret(c, 1, 0); }
static void DispatchMessageA(KCpu* c) {
    uint32_t p = A(0);
    uint32_t r = call_wndproc(g_wndproc, rd32(p), rd32(p + 4), rd32(p + 8), rd32(p + 12));
    ret(c, 1, r);
}
static void PostQuitMessage(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_msg_mu);
    g_msgs.push_back({0, 0x0012, A(0), 0});
    ret(c, 1, 0);
}
static void FindWindowA(KCpu* c) { ret(c, 2, 0); }
static void GetCursorPos(KCpu* c) { wr32(A(0), 0); wr32(A(0) + 4, 0); ret(c, 1, 1); }
static void GetWindowRect(KCpu* c) {
    uint32_t r = A(1);
    wr32(r, 0); wr32(r + 4, 0); wr32(r + 8, (uint32_t)g_win_w); wr32(r + 12, (uint32_t)g_win_h);
    ret(c, 2, 1);
}
static void LoadCursorA(KCpu* c) { ret(c, 2, 0x20001); }
static void LoadIconA(KCpu* c) { ret(c, 2, 0x20002); }
static void MessageBoxA(KCpu* c) {
    log("MessageBox: [%s] %s", A(2) ? gstr(A(2)).c_str() : "", A(1) ? gstr(A(1)).c_str() : "");
    ret(c, 4, 1);
}
static void RegisterDeviceNotificationA(KCpu* c) { ret(c, 3, 0x30001); }
static void UnregisterDeviceNotification(KCpu* c) { ret(c, 1, 1); }
static void ShowCursor(KCpu* c) { ret(c, 1, A(0) ? 1 : 0xFFFFFFFFu); }
static void ShowWindow(KCpu* c) { ret(c, 2, 0); }
static void UpdateWindow(KCpu* c) { ret(c, 1, 1); }
static void SetForegroundWindow(KCpu* c) { ret(c, 1, 1); }
static void SetWindowPos(KCpu* c) { ret(c, 7, 1); }
static void SystemParametersInfoA(KCpu* c) {
    uint32_t action = A(0), pv = A(2);
    if (action == 0x0030 && pv) { // SPI_GETWORKAREA
        wr32(pv, 0); wr32(pv + 4, 0); wr32(pv + 8, 1920); wr32(pv + 12, 1080);
    }
    ret(c, 4, 1);
}
static void GetKeyboardState(KCpu* c) {
    uint32_t p = A(0);
    for (int k = 0; k < 256; ++k) wr8(p + k, kplat::key_down(k) ? 0x80 : 0);
    ret(c, 1, 1);
}
static void GetKeyboardLayout(KCpu* c) { ret(c, 1, 0x04090409); }
static void GetKeyNameTextW(KCpu* c) {
    if (A(2)) gputws(A(1), u"Key");
    ret(c, 3, 3);
}
static void MapVirtualKeyExW(KCpu* c) { ret(c, 3, 0); }
static void SetRect(KCpu* c) {
    uint32_t r = A(0);
    wr32(r, A(1)); wr32(r + 4, A(2)); wr32(r + 8, A(3)); wr32(r + 12, A(4));
    ret(c, 5, 1);
}

// wsprintfA is cdecl with varargs
static void wsprintfA(KCpu* c) {
    uint32_t out = A(0);
    std::string f = gstr(A(1));
    uint32_t ap = c->esp + 12;
    std::string r;
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i] != '%') { r += f[i]; continue; }
        std::string spec = "%";
        ++i;
        while (i < f.size() && strchr("-+ #0123456789.l", f[i])) spec += f[i++];
        if (i >= f.size()) break;
        char conv = f[i];
        char buf[256];
        if (conv == '%') { r += '%'; continue; }
        if (conv == 's') { std::string s = gstr(rd32(ap)); ap += 4; spec += 's'; snprintf(buf, sizeof buf, spec.c_str(), s.c_str()); }
        else if (conv == 'c') { spec += 'c'; snprintf(buf, sizeof buf, spec.c_str(), (int)rd32(ap)); ap += 4; }
        else {
            std::string sp;
            for (char ch : spec) if (ch != 'l') sp += ch;
            sp += conv;
            snprintf(buf, sizeof buf, sp.c_str(), rd32(ap));
            ap += 4;
        }
        r += buf;
    }
    gputs(out, r);
    ret_cdecl(c, (uint32_t)r.size());
}

static void GetKeyState(KCpu* c) { ret(c, 1, kplat::key_down((int)(A(0) & 255)) ? 0x8000u : 0u); }
static void GetSystemMetrics(KCpu* c) {
    int32_t i = (int32_t)A(0);
    uint32_t v = i == 0 ? 1920 : i == 1 ? 1080 : i == 16 ? 1920 : i == 17 ? 1040 : 0;
    ret(c, 1, v);
}

#undef A

void register_user32() {
#define R(n) reg_import("user32.dll", #n, n)
    R(RegisterClassA); R(CreateWindowExA); R(DefWindowProcA); R(CallWindowProcA); R(SendMessageA); R(SetWindowLongA);
    R(PeekMessageA); R(TranslateMessage); R(DispatchMessageA); R(PostQuitMessage); R(FindWindowA); R(GetCursorPos);
    R(GetWindowRect); R(LoadCursorA); R(LoadIconA); R(MessageBoxA); R(RegisterDeviceNotificationA);
    R(UnregisterDeviceNotification); R(ShowCursor); R(ShowWindow); R(UpdateWindow); R(SetForegroundWindow);
    R(SetWindowPos); R(SystemParametersInfoA); R(GetKeyboardState); R(GetKeyboardLayout); R(GetKeyNameTextW);
    R(MapVirtualKeyExW); R(SetRect); R(wsprintfA); R(GetKeyState); R(GetSystemMetrics);
#undef R
}

} // namespace krt
