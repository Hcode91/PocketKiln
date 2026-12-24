// PocketKiln runtime - USER32 replacement (one window, message pump, input).
// SPDX-License-Identifier: MIT
#include <set>
#include <cstring>
#include <vector>
#include "rt_host.h"
#include "platform.h"
#include "kiln/debug_switches.h"

#include <deque>
#include <map>
#include <algorithm>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>

namespace krt {

#define A(n) arg(c, n)

// A queued message, and the thread it's for: as on Windows, a window's messages go to the thread that made the
// window, and a thread message to the thread that posted it (an unset thread: whichever thread asks first). With one
// queue for all, a game's other threads waiting in GetMessage (SWAT 4 has one) took the game window's key presses.
struct Msg { uint32_t hwnd, msg, wp, lp; std::thread::id to{}; uint32_t tid = 0; };   // tid: for the thread with this Windows id (PostThreadMessage)
static std::map<std::string, uint32_t> g_classes;   // class name (lower) -> wndproc
static uint32_t g_hwnd = 0x00010010;
static uint32_t g_wndproc = 0;
static std::deque<Msg> g_msgs;
struct RawPacket { uint32_t id = 0; int dx = 0, dy = 0; uint32_t bflags = 0; int bdata = 0; };
static bool g_raw_mouse = false;          // the game registered for the raw mouse
static RawPacket g_raw_ring[64];          // recent WM_INPUT packets, by handle (0x5249nnnn)
static uint32_t g_raw_seq = 0;
static std::mutex g_msg_mu;
extern std::atomic<uint32_t> g_presents;   // rt_d3d9.cpp: frames shown so far
static std::map<uint32_t, std::thread::id> g_owner;   // window -> the thread that made it (under g_msg_mu)
static std::set<std::thread::id> g_getmsg_waiting;     // threads with a GetMessage loop (under g_msg_mu)
// queues a message for a window (or, hwnd 0, for this thread); call with g_msg_mu held
static void queue_msg(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    std::thread::id to;
    if (hwnd == 0) to = std::this_thread::get_id();
    else if (auto o = g_owner.find(hwnd); o != g_owner.end()) to = o->second;
    g_msgs.push_back({hwnd, msg, wp, lp, to});
}
// this thread's next message (or one for no thread in particular); call with g_msg_mu held
static std::deque<Msg>::iterator next_msg() {
    const std::thread::id me = std::this_thread::get_id(), none{};
    KCpu* cur = cpu_current();
    const uint32_t my_tid = cur ? cur->thread_id : 1;
    for (auto it = g_msgs.begin(); it != g_msgs.end(); ++it)
        if (it->to == me || (it->to == none && (!it->tid || it->tid == my_tid))) return it;
    return g_msgs.end();
}
static bool g_quit = false;
static bool g_prev_keys[256];
static int g_win_w = 640, g_win_h = 480;

uint32_t main_hwnd() { return g_hwnd; }
// the window key presses are queued for, when it isn't the first one (a VCL program's form: see rt_vcl.cpp)
static uint32_t g_key_hwnd = 0;
void set_key_window(uint32_t h) { g_key_hwnd = h; }
static uint32_t key_hwnd() { return g_key_hwnd ? g_key_hwnd : g_hwnd; }
void user32_screen_size(int w, int h) { g_win_w = w; g_win_h = h; }   // rt_gui.cpp: the cursor moves over its screen
void post_window_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    std::lock_guard<std::mutex> lk(g_msg_mu);
    queue_msg(hwnd, msg, wp, lp);
}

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
static void create_window(KCpu* c, bool wide);
static bool g_a_main_made = false;
static uint32_t g_first_a_hwnd = 0, g_first_a_proc = 0;   // the first CreateWindowExA window (see proc_of)
static void CreateWindowExA(KCpu* c) {
    // A later window (GTR2's hidden 1x1 network window, made after its game window) gets its own handle and
    // procedure, as CreateWindowExW's do, instead of taking over the game window's
    if (g_a_main_made) { create_window(c, false); return; }
    g_a_main_made = true;
    uint32_t cls = A(1);
    std::string n = cls < 0x10000 ? "#" + std::to_string(cls) : gstr(cls);
    g_wndproc = g_classes[lower(n)];
    g_first_a_hwnd = g_hwnd; g_first_a_proc = g_wndproc;
    g_win_w = (int)A(6) > 0 ? (int)A(6) : 640;
    g_win_h = (int)A(7) > 0 ? (int)A(7) : 480;
    g_proc.main_hwnd = g_hwnd;
    { std::lock_guard<std::mutex> lk(g_msg_mu); g_owner[g_hwnd] = std::this_thread::get_id(); }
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
    if (msg == 0x0081) r = 1;   // WM_NCCREATE: go on creating the window (as Windows does)
    else if (msg == 0x0010) { // WM_CLOSE: destroy that window (not the game's main one: The Guild 2 closes its splash
        std::lock_guard<std::mutex> lk(g_msg_mu);   // window this way)
        queue_msg(A(0), 0x0002, 0, 0);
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

static void mouse_pump();
static int g_msg_mx = -1, g_msg_my = -1;
static uint32_t g_msg_mbuttons = 0;
static void pump_input() {
    kplat::poll();
    winsock_async_poll();
    // the cursor and buttons as window messages (games' menus follow WM_MOUSEMOVE and the button messages)
    {
        int x, y;
        mouse_cursor(&x, &y);
        uint32_t b = mouse_buttons();
        uint32_t mk = (b & 1 ? 1u : 0u) | (b & 2 ? 2u : 0u) | (b & 4 ? 0x10u : 0u);
        uint32_t lp = ((uint32_t)(y & 0xFFFF) << 16) | (uint32_t)(x & 0xFFFF);
        std::lock_guard<std::mutex> lk(g_msg_mu);
        if (x != g_msg_mx || y != g_msg_my) { queue_msg(g_hwnd, 0x0200, mk, lp); g_msg_mx = x; g_msg_my = y; }
        static const uint32_t down_msg[3] = {0x0201, 0x0204, 0x0207};
        for (int i = 0; i < 3; ++i)
            if (((b ^ g_msg_mbuttons) >> i) & 1) queue_msg(g_hwnd, (b >> i) & 1 ? down_msg[i] : down_msg[i] + 1, mk, lp);
        g_msg_mbuttons = b;
        if (int w = mouse_take_wheel_msgs()) queue_msg(g_hwnd, 0x020A, mk | ((uint32_t)(int16_t)(w * 120) << 16), lp);
    }
    if (g_raw_mouse) {   // the mouse's movement since the last poll as one raw input packet
        static uint32_t raw_buttons = 0;
        MouseMotion mm = mouse_take_motion();
        uint32_t bf = 0, changed = mm.buttons ^ raw_buttons;
        static const uint32_t down_flag[3] = {0x1, 0x4, 0x10};   // RI_MOUSE_LEFT/RIGHT/MIDDLE_BUTTON_DOWN (UP is << 1)
        for (int i = 0; i < 3; ++i) if ((changed >> i) & 1) bf |= (mm.buttons >> i) & 1 ? down_flag[i] : down_flag[i] << 1;
        raw_buttons = mm.buttons;
        if (mm.wheel) bf |= 0x400;
        if (mm.dx || mm.dy || bf) {
            std::lock_guard<std::mutex> lk(g_msg_mu);
            uint32_t id = 0x52490000u | (++g_raw_seq & 0xFFFF);
            RawPacket& p = g_raw_ring[id & 63];
            p.id = id; p.dx = mm.dx; p.dy = mm.dy; p.bflags = bf; p.bdata = mm.wheel * 120;
            queue_msg(g_hwnd, 0x00FF, 0, id);   // WM_INPUT
        }
    }
    if (kplat::quit_requested() && !g_quit) {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        queue_msg(g_hwnd, 0x0010, 0, 0); // WM_CLOSE
        g_quit = true;
    }
    for (int vk = 1; vk < 256; ++vk) {
        bool d = key_held(vk);
        if (d != g_prev_keys[vk]) {
            g_prev_keys[vk] = d;
            std::lock_guard<std::mutex> lk(g_msg_mu);
            queue_msg(key_hwnd(), d ? 0x0100u : 0x0101u, (uint32_t)vk, d ? 1u : 0xC0000001u);
        }
    }
    // typed text (a character from the phone's keyboard) as its WM_CHAR; a key tapped (Enter, Backspace) as the key,
    // which TranslateMessage turns into its WM_CHAR
    for (uint32_t ch; (ch = kplat::text_take()) != 0;) {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        if (ch & kplat::TEXT_KEY) {
            uint32_t vk = ch & 0xFF;
            queue_msg(key_hwnd(), 0x0100, vk, 1);
            queue_msg(key_hwnd(), 0x0101, vk, 0xC0000001u);
        } else {
            queue_msg(key_hwnd(), 0x0102, ch < 0x10000 ? ch : '?', 1);
        }
    }
}

// A thread that polls PeekMessage in a tight loop with nothing coming (DMC4's window thread: ~25,000 times a
// frame, a whole core) gets a 1 ms nap after 64 empty polls in quick succession: same messages, a phone that
// stays cooler. One empty poll a frame (the usual message loop) never gets near it.
static void idle_poll() {
    thread_local std::chrono::steady_clock::time_point last;
    thread_local int streak = 0;
    auto now = std::chrono::steady_clock::now();
    streak = now - last < std::chrono::microseconds(200) ? streak + 1 : 0;
    last = now;
    if (streak >= 64) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        streak = 0;
        last = std::chrono::steady_clock::now();
    }
}
static void PeekMessageA(KCpu* c) {
    uint32_t pmsg = A(0), remove = A(4);
    pump_input();
    Msg m{};
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        auto it = next_msg();
        if (it != g_msgs.end()) {
            m = *it;
            have = true;
            if (remove & 1) g_msgs.erase(it);
        }
    }
    if (!have) { idle_poll(); ret(c, 5, 0); return; }
    if (m.msg == 0x0012 && (remove & 1)) log("PeekMessage: WM_QUIT (thread %u)", cpu_current() ? cpu_current()->thread_id : 0);
    wr32(pmsg + 0, m.hwnd); wr32(pmsg + 4, m.msg); wr32(pmsg + 8, m.wp); wr32(pmsg + 12, m.lp);
    wr32(pmsg + 16, 0); wr32(pmsg + 20, 0); wr32(pmsg + 24, 0);
    ret(c, 5, 1);
}
uint32_t vk_char(uint32_t vk, bool shift);
// WM_KEYDOWN of a typing key -> WM_CHAR, as Windows does with a US keyboard layout. The phone's keyboard button
// sends the keys that type each character (FpsControls), and a game's text box reads WM_CHAR (Cube World's names).
static void TranslateMessage(KCpu* c) {
    uint32_t p = A(0);
    uint32_t m = p ? rd32(p + 4) : 0, vk = p ? rd32(p + 8) : 0;
    if (m != 0x0100) { ret(c, 1, 0); return; }
    bool shift = key_held(0x10) || key_held(0xA0) || key_held(0xA1);
    bool ctrl = key_held(0x11);
    uint32_t ch = 0;
    if (vk >= 'A' && vk <= 'Z') ch = ctrl ? vk - 'A' + 1 : shift ? vk : vk + 32;
    else if (vk >= '0' && vk <= '9') ch = shift ? vk_char(vk, true) : vk;
    else if (vk == 0x20 || vk == 0x08 || vk == 0x0D || vk == 0x1B || vk == 0x09) ch = vk;
    else if (vk >= 0x60 && vk <= 0x69) ch = '0' + (vk - 0x60);   // number pad
    else ch = vk_char(vk, shift);
    if (!ch) { ret(c, 1, 0); return; }
    static std::atomic<int> made{0};
    if (made++ < 3) log("TranslateMessage: key %02X types a character (WM_CHAR)", vk);   // in the log, once typing works
    {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        queue_msg(rd32(p), 0x0102, ch, rd32(p + 12));
    }
    ret(c, 1, 1);
}
static void DispatchMessageA(KCpu* c) {
    uint32_t p = A(0);
    uint32_t r = call_wndproc(g_wndproc, rd32(p), rd32(p + 4), rd32(p + 8), rd32(p + 12));
    ret(c, 1, r);
}
static void PostQuitMessage(KCpu* c) {
    log("PostQuitMessage(%d) (thread %u)", (int)A(0), cpu_current() ? cpu_current()->thread_id : 0);
    std::lock_guard<std::mutex> lk(g_msg_mu);
    queue_msg(0, 0x0012, A(0), 0);
    ret(c, 1, 0);
}
static void FindWindowA(KCpu* c) { ret(c, 2, 0); }
static std::mutex g_mouse_mu;
static double g_cur_x = -1, g_cur_y = -1;
extern std::atomic<int> g_bb_w, g_bb_h;   // rt_d3d9.cpp: the back buffer, shown fitted to the screen
static MouseMotion g_motion;   // not yet read as raw motion
static int g_wheel_msgs = 0;
static uint32_t g_buttons_now = 0;
static uint32_t g_btn_seen = 0, g_btn_hold_until = 0, g_btn_pop_frame = ~0u;
static uint64_t g_btn_hold_ms = 0, g_btn_pop_ms = 0;   // the same in time, for windowed games that draw only on change
static std::deque<uint32_t> g_btn_queue;
static void mouse_pump() {
    kplat::Mouse m = kplat::mouse_take();
    std::lock_guard<std::mutex> lk(g_mouse_mu);
    g_wheel_msgs += m.wheel;
    // A tap jumps the pointer and clicks at once, but games see where the pointer is once a frame (menus highlight the
    // item under it then), so a click in the same frame lands on the item it was over before. After a jump, button
    // changes wait a few frames, then come one per frame in the order they happened.
    uint32_t frame = g_presents.load();
    // (Windowed GDI games present a frame only when something changed, so on a still screen frames may not come:
    // 50 ms after a jump, and 20 ms between changes, count as well.)
    uint64_t ms = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (m.abs) { g_btn_hold_until = frame + 3; g_btn_hold_ms = ms + 50; }
    if (m.buttons != g_btn_seen) { g_btn_seen = m.buttons; g_btn_queue.push_back(m.buttons); }
    bool by_frames = (int32_t)(frame - g_btn_hold_until) >= 0 && frame != g_btn_pop_frame;
    bool by_time = ms >= g_btn_hold_ms && ms >= g_btn_pop_ms + 20;
    if (!g_btn_queue.empty() && (by_frames || by_time)) {
        g_buttons_now = g_btn_queue.front();
        g_btn_queue.pop_front();
        g_btn_pop_frame = g_btn_queue.empty() ? frame - 1 : frame;   // a lone change goes through at once
        g_btn_pop_ms = g_btn_queue.empty() ? 0 : ms;
    }
    int w = g_win_w > 0 ? g_win_w : 640, h = g_win_h > 0 ? g_win_h : 480;
    if (g_cur_x < 0) { g_cur_x = w / 2; g_cur_y = h / 2; }
    if (m.abs) {
        // a tap: the screen point -> the back buffer as it's fitted to the screen -> the window
        float sw, sh;
        screen_size_for_taps(&sw, &sh);   // rt_dxvk9.cpp (the window's, when DXVK draws)
        float bw = (float)g_bb_w.load(), bh = (float)g_bb_h.load();
        if (sw > 0 && sh > 0 && bw > 0 && bh > 0) {
            float s = std::min(sw / bw, sh / bh);
            g_cur_x = (m.ax - (sw - bw * s) / 2) / s * w / bw;
            g_cur_y = (m.ay - (sh - bh * s) / 2) / s * h / bh;
        }
    }
    g_cur_x = std::min(std::max(g_cur_x + m.dx, 0.0), (double)(w - 1));
    g_cur_y = std::min(std::max(g_cur_y + m.dy, 0.0), (double)(h - 1));
    g_motion.dx += m.dx; g_motion.dy += m.dy; g_motion.wheel += m.wheel;
    g_motion.buttons = g_buttons_now;
}
MouseMotion mouse_take_motion() {
    mouse_pump();
    std::lock_guard<std::mutex> lk(g_mouse_mu);
    MouseMotion r = g_motion;
    g_motion.dx = g_motion.dy = g_motion.wheel = 0;
    return r;
}
uint32_t mouse_buttons() { std::lock_guard<std::mutex> lk(g_mouse_mu); return g_buttons_now; }
int mouse_take_wheel_msgs() { std::lock_guard<std::mutex> lk(g_mouse_mu); int w = g_wheel_msgs; g_wheel_msgs = 0; return w; }
void mouse_cursor(int* x, int* y) {
    mouse_pump();
    std::lock_guard<std::mutex> lk(g_mouse_mu);
    *x = (int)g_cur_x; *y = (int)g_cur_y;
}
static void GetCursorPos(KCpu* c) {
    int x, y;
    mouse_cursor(&x, &y);
    wr32(A(0), (uint32_t)x); wr32(A(0) + 4, (uint32_t)y);
    ret(c, 1, 1);
}
// A game that looks around with the mouse puts the hidden pointer back in the middle every frame (Cube World); in its
// menus it stops and draws a pointer of its own that we can't tell apart. For such a game (its config's
// "menus_by_recentring"), the frames with a SetCursorPos tell the touch controls which is up (kiln_cursor_shown).
static std::atomic<bool> g_menus_by_recentring{false};
void cursor_menus_by_recentring() { g_menus_by_recentring = true; }
static std::atomic<uint32_t> g_setpos_frame{~0u};
static void SetCursorPos(KCpu* c) {
    {
        std::lock_guard<std::mutex> lk(g_mouse_mu);
        g_cur_x = (int32_t)A(0); g_cur_y = (int32_t)A(1);
    }
    g_setpos_frame = g_presents.load();
    ret(c, 2, 1);
}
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
// The cursor's state as the game sets it. Unreal Engine games hide and confine the cursor in gameplay and
// show it in their menus, which tells the touch controls whether a tap means a click.
static std::atomic<int> g_show_count{0};
static std::atomic<bool> g_clipped{false}, g_captured{false};
static void cursor_log(const char* what, uint32_t v) {
    static const bool on = kiln_switch("KILN_CURSORLOG") != nullptr;
    if (on) log("cursor: %s %X (shown %d, clipped %d, captured %d) frame %u", what, v, g_show_count.load(), (int)g_clipped, (int)g_captured, g_presents.load());
}
static void ShowCursor(KCpu* c) {
    int n = A(0) ? ++g_show_count : --g_show_count;
    cursor_log("ShowCursor", A(0));
    ret(c, 1, (uint32_t)n);
}
static void ClipCursor(KCpu* c) { g_clipped = A(0) != 0; cursor_log("ClipCursor", A(0)); ret(c, 1, 1); }
static void SetCapture(KCpu* c) { g_captured = true; cursor_log("SetCapture", A(0)); ret(c, 1, 0); }
static void ReleaseCapture(KCpu* c) { g_captured = false; cursor_log("ReleaseCapture", 0); ret(c, 0, 1); }
static void SetCursor(KCpu* c) { cursor_log("SetCursor", A(0)); ret(c, 1, 0); }
// Whether the game shows the cursor (a menu) rather than hiding it (gameplay).
// the Windows pointer is shown, or the game draws its own (rt_d3d9.cpp)
extern "C" int kiln_soft_cursor();
// Once a game has drawn its own pointer (Unreal games, in their menus), only that says whether a menu is up: such a
// game hides the Windows pointer, but it can be shown again by the window being activated (leaving and coming back
// to the app), which would make gameplay look like a menu to the touch controls.
static std::atomic<bool> g_drew_own{false};
// the 64-bit runtime's ShowCursor reports its count here, so the touch controls see a Win64 game's pointer too
extern "C" void kiln_show_count_set(int n) { g_show_count = n; }
extern "C" int kiln_cursor_shown() {
    bool soft = kiln_soft_cursor() != 0;
    if (soft) g_drew_own = true;
    bool os = !g_drew_own && g_show_count.load() >= 0;
    uint32_t since = g_setpos_frame.load() == ~0u ? ~0u : g_presents.load() - g_setpos_frame.load();
    bool recentre_stopped = g_menus_by_recentring && since > 10;
    int v = soft || os || recentre_stopped ? 1 : 0;
    // in the log (Share log): when the touch controls switch between menu and gameplay, and why
    static std::atomic<int> last{-1};
    if (last.exchange(v) != v) {
            log("touch: %s at frame %u (game-drawn pointer %d, Windows pointer count %d, pointer recentred %d frames ago)",
                v ? "menu" : "gameplay", g_presents.load(), (int)soft, g_show_count.load(), (int)since);
    }
    return v;
}
// Whether the game has drawn its own pointer yet (an Unreal game hasn't before its first menu: logos, intro movies).
extern "C" int kiln_pointer_seen() { return g_drew_own.load() || kiln_soft_cursor() ? 1 : 0; }
// MapVirtualKey: key codes <-> scan codes and the characters of letter and digit keys (games show key names with it)
// The character a US keyboard's punctuation key types (0: not one)
uint32_t vk_char(uint32_t vk, bool shift) {
    static const struct { uint8_t vk; char plain, shifted; } t[] = {
        {0xBD, '-', '_'}, {0xBB, '=', '+'}, {0xDB, '[', '{'}, {0xDD, ']', '}'}, {0xBA, ';', ':'}, {0xDE, '\'', '"'},
        {0xC0, '`', '~'}, {0xDC, '\\', '|'}, {0xBC, ',', '<'}, {0xBE, '.', '>'}, {0xBF, '/', '?'},
    };
    for (auto& k : t) if (k.vk == vk) return (uint8_t)(shift ? k.shifted : k.plain);
    if (shift && vk >= '0' && vk <= '9') return (uint8_t)")!@#$%^&*("[vk - '0'];
    return 0;
}
// Scan codes (set 1) and key codes of a US keyboard's typing keys, for MapVirtualKey and ToAscii
static const struct { uint8_t scan, vk; } k_scan_vk[] = {
    {0x01, 0x1B}, {0x0E, 0x08}, {0x0F, 0x09}, {0x1C, 0x0D}, {0x39, 0x20}, {0x2A, 0x10}, {0x36, 0x10}, {0x1D, 0x11}, {0x38, 0x12},
    {0x0C, 0xBD}, {0x0D, 0xBB}, {0x1A, 0xDB}, {0x1B, 0xDD}, {0x27, 0xBA}, {0x28, 0xDE}, {0x29, 0xC0}, {0x2B, 0xDC},
    {0x33, 0xBC}, {0x34, 0xBE}, {0x35, 0xBF},
};
static uint32_t map_vk(uint32_t code, uint32_t type) {
    static const uint8_t scan_letters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                             0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    switch (type) {
    case 0:   // key code -> scan code
        if (code >= 'A' && code <= 'Z') return scan_letters[code - 'A'];
        if (code >= '1' && code <= '9') return code - '1' + 2;
        if (code == '0') return 11;
        for (auto& k : k_scan_vk) if (k.vk == code) return k.scan;
        return 0;
    case 1: case 3:   // scan code -> key code
        for (int k = 0; k < 26; ++k) if (scan_letters[k] == code) return 'A' + k;
        if (code >= 2 && code <= 10) return '1' + code - 2;
        if (code == 11) return '0';
        for (auto& k : k_scan_vk) if (k.scan == code) return k.vk;
        return 0;
    case 2:   // key code -> character (unshifted)
        if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') || code == 0x20 || code == 0x08 || code == 0x0D) return code;
        if (uint32_t ch = vk_char(code, false)) return ch;
        return 0;
    }
    return 0;
}
static void MapVirtualKeyA(KCpu* c) { ret(c, 2, map_vk(A(0), A(1))); }
static void MapVirtualKeyW(KCpu* c) { ret(c, 2, map_vk(A(0), A(1))); }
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
    for (int k = 0; k < 256; ++k) wr8(p + k, key_held(k) ? 0x80 : 0);
    ret(c, 1, 1);
}
static void GetKeyboardLayout(KCpu* c) { ret(c, 1, 0x04090409); }
static void GetKeyNameTextW(KCpu* c) {
    if (A(2)) gputws(A(1), u"Key");
    ret(c, 3, 3);
}
static void MapVirtualKeyExW(KCpu* c) { ret(c, 3, map_vk(A(0), A(1))); }
static void MapVirtualKeyExA(KCpu* c) { ret(c, 3, map_vk(A(0), A(1))); }
static void SetRect(KCpu* c) {
    uint32_t r = A(0);
    wr32(r, A(1)); wr32(r + 4, A(2)); wr32(r + 8, A(3)); wr32(r + 12, A(4));
    ret(c, 5, 1);
}

// wsprintfA (cdecl, varargs) and wvsprintfA (stdcall, a va_list): the same formatting, arguments from [ap]
static std::string win_sprintf(const std::string& f, uint32_t ap) {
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
        if (conv == 's') {   // (any length: the whole output is cut at wsprintf's 1024 below)
            std::string s = gstr(rd32(ap), 1024); ap += 4; spec += 's';
            std::vector<char> big(s.size() + 300);
            snprintf(big.data(), big.size(), spec.c_str(), s.c_str());
            r += big.data();
            continue;
        }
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
    if (r.size() > 1023) r.resize(1023);   // Windows writes at most 1024 bytes, the NUL included
    return r;
}
static void wsprintfA(KCpu* c) {
    std::string r = win_sprintf(gstr(A(1)), c->esp + 12);
    gputs(A(0), r);
    ret_cdecl(c, (uint32_t)r.size());
}
static void wvsprintfA(KCpu* c) {   // (out, format, va_list)
    std::string r = win_sprintf(gstr(A(1)), A(2));
    gputs(A(0), r);
    ret(c, 3, (uint32_t)r.size());
}
// CharLowerA: a string (lowered where it is) or, with the high word 0, one character
static void CharLowerA(KCpu* c) {
    uint32_t a = A(0);
    if (a < 0x10000) { ret(c, 1, (uint32_t)tolower((int)(a & 0xFF))); return; }
    for (uint32_t p = a; rd8(p); ++p) wr8(p, (uint8_t)tolower(rd8(p)));
    ret(c, 1, a);
}

// wsprintfW: the same with UTF-16 text (%s is a wide string here, %S a narrow one)
static void wsprintfW(KCpu* c) {
    uint32_t out = A(0);
    std::string f = gwstr_utf8(A(1));
    uint32_t ap = c->esp + 12;
    std::string r;
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i] != '%') { r += f[i]; continue; }
        std::string spec = "%";
        ++i;
        while (i < f.size() && strchr("-+ #0123456789.lh", f[i])) spec += f[i++];
        if (i >= f.size()) break;
        char conv = f[i];
        char buf[512];
        if (conv == '%') { r += '%'; continue; }
        std::string sp;
        for (char ch : spec) if (ch != 'l' && ch != 'h') sp += ch;
        if (conv == 's' || conv == 'S') {
            bool wide = (conv == 's') != (spec.find('h') != std::string::npos);
            std::string s = wide ? gwstr_utf8(rd32(ap)) : gstr(rd32(ap));
            ap += 4;
            snprintf(buf, sizeof buf, (sp + 's').c_str(), s.c_str());
        } else if (conv == 'c' || conv == 'C') { snprintf(buf, sizeof buf, "%c", (int)(rd32(ap) & 0x7F)); ap += 4; }
        else { snprintf(buf, sizeof buf, (sp + conv).c_str(), rd32(ap)); ap += 4; }
        r += buf;
    }
    std::u16string w;
    for (size_t i = 0; i < r.size();) {   // UTF-8 to UTF-16 (the text here is the game's own)
        uint32_t cp = (uint8_t)r[i++];
        if (cp >= 0xC0) {
            int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : 1;
            cp &= 0x3F >> more;
            for (int k = 0; k < more && i < r.size(); ++k) cp = (cp << 6) | ((uint8_t)r[i++] & 0x3F);
        }
        if (cp >= 0x10000) { cp -= 0x10000; w += (char16_t)(0xD800 + (cp >> 10)); w += (char16_t)(0xDC00 + (cp & 0x3FF)); }
        else w += (char16_t)cp;
    }
    gputws(out, w);
    ret_cdecl(c, (uint32_t)w.size());
}
// raw input, mouse tracking and other window extras: no raw input devices here (controllers come through XInput)
static void GetRawInputDeviceList(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 3, 0); }
// A game that registers for the raw mouse (usage page 1, usage 2; Alan Wake's American Nightmare turns its camera
// with it) gets the mouse's movement as WM_INPUT messages, each read back with GetRawInputData.
static void RegisterRawInputDevices(KCpu* c) {
    for (uint32_t i = 0; i < A(1); ++i) {
        uint32_t d = A(0) + i * (A(2) ? A(2) : 12);
        if (rd16(d) == 1 && rd16(d + 2) == 2 && !(rd32(d + 4) & 1)) {   // (not RIDEV_REMOVE)
            if (!g_raw_mouse) log("raw input: the game reads the mouse as raw input");
            g_raw_mouse = true;
        }
    }
    ret(c, 3, 1);
}
static void GetRawInputData(KCpu* c) {
    uint32_t h = A(0), cmd = A(1), data = A(2), psize = A(3);
    const RawPacket* p = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        if ((h >> 16) == 0x5249) { const RawPacket& q = g_raw_ring[h & 63]; if (q.id == h) p = &q; }
    }
    uint32_t need = cmd == 0x10000005 ? 16 : 40;   // RID_HEADER : RID_INPUT (RAWINPUTHEADER + RAWMOUSE)
    if (kiln_switch("KILN_RAWLOG")) { static int n = 0; if (n++ < 8) log("GetRawInputData(%08X, %08X, %08X, size %u) packet %d", h, cmd, data, psize ? rd32(psize) : 0, p ? p->dx : -999); }
    if (!p || !psize) { ret(c, 5, 0xFFFFFFFFu); return; }
    if (!data) { wr32(psize, need); ret(c, 5, 0); return; }
    if (rd32(psize) < need) { wr32(psize, need); ret(c, 5, 0xFFFFFFFFu); return; }
    wr32(data, 0);              // RIM_TYPEMOUSE
    wr32(data + 4, 40);
    wr32(data + 8, 0x52490001); // hDevice
    wr32(data + 12, 0);         // wParam: RIM_INPUT
    if (need == 40) {
        wr16(data + 16, 0);     // MOUSE_MOVE_RELATIVE
        wr16(data + 18, 0);
        wr16(data + 20, (uint16_t)p->bflags);
        wr16(data + 22, (uint16_t)p->bdata);
        wr32(data + 24, 0);
        wr32(data + 28, (uint32_t)p->dx);
        wr32(data + 32, (uint32_t)p->dy);
        wr32(data + 36, 0);
    }
    ret(c, 5, need);
}
static void GetMessageExtraInfo(KCpu* c) { ret(c, 0, 0); }
static void TrackMouseEvent(KCpu* c) { ret(c, 1, 1); }
static void UnregisterClassW(KCpu* c) { ret(c, 2, 1); }
static void PostThreadMessageW(KCpu* c) { ret(c, 4, 1); }
static void GetIconInfo(KCpu* c) {   // (icon, ICONINFO*): a cursor with its hot spot at the top left, and stand-in bitmaps
    if (A(1)) { wr32(A(1), 0); wr32(A(1) + 4, 0); wr32(A(1) + 8, 0); wr32(A(1) + 12, 0x5C000001); wr32(A(1) + 16, 0x5C000002); }
    ret(c, 2, A(1) ? 1 : 0);
}
static void DwmSetWindowAttribute(KCpu* c) { ret(c, 4, 0); }
// the stand-in cursor bitmaps GetIconInfo hands out: 32x32, a 1-bit mask and 32-bit colour, all see-through (there's
// no mouse pointer to draw on a phone); a game that copies the system cursor into its own gets a blank one
static bool cursor_bitmap(uint32_t h) { return h == 0x5C000001 || h == 0x5C000002; }
static void GetObjectBitmap(KCpu* c) {   // (object, size, BITMAP*)
    uint32_t h = A(0), n = A(1), out = A(2);
    if (!cursor_bitmap(h)) { if (out && n) std::memset(hptr(out), 0, n); ret(c, 3, 0); return; }
    bool mask = h == 0x5C000001;
    if (out && n >= 24) {
        wr32(out, 0); wr32(out + 4, 32); wr32(out + 8, 32); wr32(out + 12, mask ? 4 : 128);
        wr32(out + 16, 1 | ((mask ? 1u : 32u) << 16)); wr32(out + 20, 0);
    }
    ret(c, 3, out ? 24 : 24);
}
static void GetDIBits(KCpu* c) {   // (dc, bitmap, start, lines, bits, BITMAPINFO*, usage)
    uint32_t h = A(1), lines = A(3), bits = A(4), bi = A(5);
    if (!cursor_bitmap(h) || !bi) { ret(c, 7, 0); return; }
    bool mask = h == 0x5C000001;
    if (!bits) {   // the format
        uint16_t want = (uint16_t)(rd32(bi + 12) >> 16);
        wr32(bi + 4, 32); wr32(bi + 8, 32);
        uint32_t bpp = want ? want : (mask ? 1 : 32);
        wr32(bi + 12, 1 | (bpp << 16)); wr32(bi + 16, 0); wr32(bi + 20, 32 * ((32 * bpp + 31) / 32) * 4 / 4 * 1);
        ret(c, 7, 32);
        return;
    }
    uint32_t bpp = rd32(bi + 12) >> 16;
    if (!bpp) bpp = mask ? 1 : 32;
    uint32_t stride = ((32 * bpp + 31) / 32) * 4;
    uint32_t n = std::min(lines, 32u);
    std::memset(hptr(bits), mask ? 0xFF : 0x00, stride * n);   // mask bits set: see-through
    ret(c, 7, n);
}

static void GetKeyState(KCpu* c) { ret(c, 1, key_held((int)(A(0) & 255)) ? 0x8000u : 0u); }
static void GetSystemMetrics(KCpu* c) {
    int32_t i = (int32_t)A(0);
    // 78 / 79: the virtual screen (all monitors), which some games check a window size against (DMC4 falls back to
    // 640x480 when its setting is bigger than that)
    uint32_t v = i == 0 || i == 78 ? 1920 : i == 1 || i == 79 ? 1080 : i == 16 ? 1920 : i == 17 ? 1040 : 0;
    ret(c, 1, v);
}

// ------------------------------------------------------------------ windows of the Unicode / Ex kind (Unreal Engine 2)
// Each window has its own procedure, size, longs and properties. The main window (the one input goes to) is the
// game's last-shown top-level window.
struct ClassInfo { uint32_t proc = 0, style = 0, extra = 0, inst = 0, atom = 0; };
static std::map<std::string, ClassInfo> g_wclasses;   // lower name or "#atom"
static uint32_t g_next_atom = 0xC100;
struct Win {
    uint32_t proc = 0, parent = 0, style = 0, exstyle = 0, id = 0, user = 0, inst = 0;
    int x = 0, y = 0, w = 0, h = 0;
    uint32_t size_state = 0;   // the last WM_SIZE state sent by ShowWindow (show_sends_size)
    std::map<std::string, uint32_t> props;
    std::map<int32_t, uint32_t> longs;
};
static std::map<uint32_t, Win> g_wins;
static uint32_t g_next_hwnd = 0x00010100;

static Win* win(uint32_t h) { auto it = g_wins.find(h); return it == g_wins.end() ? nullptr : &it->second; }
// a window's procedure. The first CreateWindowExA window isn't in g_wins; it keeps its own procedure even after a later
// window becomes the main one (The Guild 2's splash window, closed with WM_CLOSE once the game window exists: sent to
// the game window's procedure, that quit the game)
static uint32_t proc_of(uint32_t h) {
    if (Win* w = win(h)) return w->proc;
    if (h && h == g_first_a_hwnd && g_hwnd != h && g_first_a_proc) return g_first_a_proc;
    return g_wndproc;
}
// The game window becomes the active, focused window when it is first shown, as on Windows: WM_ACTIVATE
// (WA_ACTIVE), WM_ACTIVATEAPP and WM_SETFOCUS, queued for its message loop. Games that only take input while
// active wait for them (Devil May Cry 4's controllers stay ignored without).
static void activate_once(uint32_t h) {   // once per main window (The Guild 2 shows a splash window first)
    static uint32_t done = 0;
    if (done == h || !h) return;
    done = h;
    if (kiln_switch("KILN_WINLOG")) log("window %08X activated", h);
    std::lock_guard<std::mutex> lk(g_msg_mu);
    // WM_ACTIVATE first: Devil May Cry 4 treats a WM_ACTIVATE that comes while it is already active as leaving
    queue_msg(h, 0x0006, 1, 0);    // WM_ACTIVATE (WA_ACTIVE)
    queue_msg(h, 0x001C, 1, 0);    // WM_ACTIVATEAPP (active)
    queue_msg(h, 0x0007, 0, 0);    // WM_SETFOCUS
}
static void make_main(uint32_t h) {
    Win* w = win(h);
    if (!w || w->parent || (w->style & 0x40000000)) return;   // not a child
    g_hwnd = h;
    g_wndproc = w->proc;
    g_proc.main_hwnd = h;
    if (w->w > 0 && w->h > 0) { g_win_w = w->w; g_win_h = w->h; }
}
static std::string class_key(uint32_t name, bool wide) {
    if (name < 0x10000) return "#" + std::to_string(name);
    return lower(wide ? gwstr_utf8(name) : gstr(name));
}
static void register_class_ex(KCpu* c, bool wide) {   // WNDCLASSEX
    uint32_t wc = A(0);
    ClassInfo ci;
    ci.style = rd32(wc + 4); ci.proc = rd32(wc + 8); ci.extra = rd32(wc + 16); ci.inst = rd32(wc + 20);
    ci.atom = g_next_atom++;
    std::string key = class_key(rd32(wc + 40), wide);
    g_wclasses[key] = ci;
    g_wclasses["#" + std::to_string(ci.atom)] = ci;
    g_classes[key] = ci.proc;   // for CreateWindowExA too
    log("RegisterClassEx(%s) wndproc=%08X", key.c_str(), ci.proc);
    ret(c, 1, ci.atom);
}
static void RegisterClassExA(KCpu* c) { register_class_ex(c, false); }
static void RegisterClassW(KCpu* c) {   // WNDCLASSW: style, proc, class extra, window extra, instance, ..., name at +36
    uint32_t wc = A(0);
    ClassInfo ci;
    ci.style = rd32(wc); ci.proc = rd32(wc + 4); ci.extra = rd32(wc + 12); ci.inst = rd32(wc + 16);
    ci.atom = g_next_atom++;
    std::string key = class_key(rd32(wc + 36), true);
    g_wclasses[key] = ci;
    g_wclasses["#" + std::to_string(ci.atom)] = ci;
    g_classes[key] = ci.proc;
    log("RegisterClassW(%s) wndproc=%08X", key.c_str(), ci.proc);
    ret(c, 1, ci.atom);
}
static void RegisterClassExW(KCpu* c) { register_class_ex(c, true); }
static void class_info_ex(KCpu* c, bool wide) {
    std::string key = class_key(A(1), wide);
    auto it = g_wclasses.find(key);
    if (it == g_wclasses.end()) {
        // Windows' own classes (BUTTON, EDIT, STATIC, ...): windows that only do what DefWindowProc does
        static const char* const builtin[] = {"button", "edit", "static", "listbox", "combobox", "scrollbar", "mdiclient",
            "richedit", "richedit20a", "richedit20w", "systreeview32", "syslistview32", "msctls_trackbar32", "msctls_progress32",
            "systabcontrol32", "toolbarwindow32", "msctls_statusbar32", "comboboxex32", "tooltips_class32", "msctls_updown32"};
        bool known = false;
        for (const char* b : builtin) if (key == b) known = true;
        if (!known) { set_last_error(1411); ret(c, 3, 0); return; }
        ClassInfo ci;
        ci.proc = resolve_import("user32.dll", "DefWindowProcW");
        ci.atom = g_next_atom++;
        it = g_wclasses.emplace(key, ci).first;
        g_classes[key] = ci.proc;
    }
    uint32_t wc = A(2);
    wr32(wc + 4, it->second.style); wr32(wc + 8, it->second.proc); wr32(wc + 16, it->second.extra); wr32(wc + 20, it->second.inst);
    ret(c, 3, it->second.atom);
}
static void GetClassInfoExA(KCpu* c) { class_info_ex(c, false); }
static void GetClassInfoExW(KCpu* c) { class_info_ex(c, true); }

static bool g_create_no_size = false;   // the game's config: "create_sends_no_size"
void user32_create_sends_no_size(bool on) { g_create_no_size = on; }
static void send_size(uint32_t h, Win& w) {
    call_wndproc(w.proc, h, 0x0005, 0, ((uint32_t)(uint16_t)w.h << 16) | (uint16_t)w.w);   // WM_SIZE
}
static void create_window(KCpu* c, bool wide) {
    uint32_t exstyle = A(0), cls = A(1), name = A(2), style = A(3);
    std::string key = class_key(cls, wide);
    auto it = g_wclasses.find(key);
    uint32_t proc = it != g_wclasses.end() ? it->second.proc : g_classes[key];
    uint32_t h = g_next_hwnd;
    g_next_hwnd += 4;
    Win w;
    w.proc = proc; w.style = style; w.exstyle = exstyle; w.parent = A(8); w.id = A(9); w.inst = A(10);
    int32_t x = (int32_t)A(4), y = (int32_t)A(5), cx = (int32_t)A(6), cy = (int32_t)A(7);
    w.x = x == (int32_t)0x80000000 ? 0 : x; w.y = y == (int32_t)0x80000000 ? 0 : y;
    w.w = cx == (int32_t)0x80000000 || cx <= 0 ? 640 : cx; w.h = cy == (int32_t)0x80000000 || cy <= 0 ? 480 : cy;
    g_wins[h] = w;
    { std::lock_guard<std::mutex> lk(g_msg_mu); g_owner[h] = std::this_thread::get_id(); }
    std::string title = name ? (wide ? gwstr_utf8(name) : gstr(name)) : "";
    log("CreateWindowEx%s(class=%s, \"%s\", style %08X, %dx%d, parent %X) -> %08X", wide ? "W" : "A", key.c_str(), title.c_str(), style, w.w, w.h, w.parent, h);
    // CREATESTRUCT
    uint32_t cs = galloc(48, true);
    wr32(cs + 0, A(11)); wr32(cs + 4, w.inst); wr32(cs + 8, w.id); wr32(cs + 12, w.parent);
    wr32(cs + 16, (uint32_t)w.h); wr32(cs + 20, (uint32_t)w.w); wr32(cs + 24, (uint32_t)w.y); wr32(cs + 28, (uint32_t)w.x);
    wr32(cs + 32, style); wr32(cs + 36, name); wr32(cs + 40, cls); wr32(cs + 44, exstyle);
    if (!call_wndproc(proc, h, 0x0081, 0, cs)) {   // WM_NCCREATE
        log("  WM_NCCREATE refused");
        g_wins.erase(h);
        ret(c, 12, 0);
        return;
    }
    if (Win* cur = win(h)) proc = cur->proc;   // the window may have subclassed itself during WM_NCCREATE
    if (call_wndproc(proc, h, 0x0001, 0, cs) == 0xFFFFFFFFu) {   // WM_CREATE
        log("  WM_CREATE refused");
        g_wins.erase(h);
        ret(c, 12, 0);
        return;
    }
    if (Win* p = win(h)) if (!g_create_no_size || (style & 0x10000000)) send_size(h, *p);
    if (style & 0x10000000) { make_main(h); if (g_hwnd == h) activate_once(h); }   // WS_VISIBLE
    ret(c, 12, h);
}
static void CreateWindowExW(KCpu* c) { create_window(c, true); }
static void DestroyWindow(KCpu* c) {
    uint32_t h = A(0);
    static std::set<uint32_t> destroying;   // a window's own WM_DESTROY handler destroying it again
    if (destroying.count(h)) { ret(c, 1, 1); return; }
    if (Win* w = win(h)) {
        destroying.insert(h);
        uint32_t p = w->proc;
        call_wndproc(p, h, 0x0002, 0, 0);   // WM_DESTROY
        call_wndproc(p, h, 0x0082, 0, 0);   // WM_NCDESTROY
        g_wins.erase(h);
        destroying.erase(h);
        if (g_hwnd == h) for (auto& [k, v] : g_wins) if (!v.parent && !(v.style & 0x40000000)) { make_main(k); break; }
    }
    ret(c, 1, 1);
}
static void DefWindowProcW(KCpu* c) {
    uint32_t msg = A(1);
    uint32_t r = 0;
    if (msg == 0x0081) r = 1;   // WM_NCCREATE
    else if (msg == 0x0010) {   // WM_CLOSE: destroy
        std::lock_guard<std::mutex> lk(g_msg_mu);
        queue_msg(A(0), 0x0002, 0, 0);
    }
    ret(c, 4, r);
}
static bool g_show_sends_size = false;
void user32_show_sends_size(bool on) { g_show_sends_size = on; }
static void ShowWindowW(KCpu* c) {   // registered as ShowWindow: SW_HIDE (0) hides, anything else shows
    uint32_t h = A(0);
    if (kiln_switch("KILN_WINLOG")) log("ShowWindow(%08X, %u), main %08X", h, A(1), g_hwnd);
    if (Win* w = win(h)) {
        bool was = (w->style & 0x10000000) != 0;
        if (A(1)) { w->style |= 0x10000000; make_main(h); if (g_hwnd == h) activate_once(h); } else w->style &= ~0x10000000u;
        // Windows sends WM_SIZE when a window is first shown, maximized or restored: SIZE_MAXIMIZED (2) for
        // SW_MAXIMIZE, SIZE_RESTORED (0) for the others that show it (not minimizing ones: 2, 6, 7, 11)
        uint32_t cmd = A(1);
        if (g_show_sends_size && cmd && cmd != 2 && cmd != 6 && cmd != 7 && cmd != 11) {
            uint32_t state = cmd == 3 ? 2u : 0u;
            if (!was || state != w->size_state) {
                w->size_state = state;
                call_wndproc(w->proc, h, 0x0005, state, ((uint32_t)(uint16_t)w->h << 16) | (uint16_t)w->w);
            }
        }
        ret(c, 2, was);
        return;
    }
    if (A(1) && A(0) && A(0) == g_hwnd) {   // the window CreateWindowExA made
        activate_once(A(0));
        static bool shown = false;
        static uint32_t state = 0;
        uint32_t cmd = A(1);
        if (g_show_sends_size && cmd != 2 && cmd != 6 && cmd != 7 && cmd != 11) {   // as above
            uint32_t st = cmd == 3 ? 2u : 0u;
            if (!shown || st != state) {
                shown = true;
                state = st;
                call_wndproc(g_wndproc, g_hwnd, 0x0005, st, ((uint32_t)(uint16_t)g_win_h << 16) | (uint16_t)g_win_w);
            }
        }
    }
    ret(c, 2, 0);
}
static void IsWindowVisible(KCpu* c) { Win* w = win(A(0)); ret(c, 1, w ? (w->style & 0x10000000) != 0 : A(0) == g_hwnd); }
static void IsWindow(KCpu* c) { ret(c, 1, win(A(0)) != nullptr || (A(0) && A(0) == g_hwnd)); }
static uint32_t get_long(uint32_t h, int32_t idx) {
    Win* w = win(h);
    if (!w) return idx == -4 ? g_wndproc : 0;
    switch (idx) {
    case -4: return w->proc;         // GWL_WNDPROC
    case -6: return w->inst;         // GWL_HINSTANCE
    case -8: return w->parent;       // GWL_HWNDPARENT
    case -12: return w->id;          // GWL_ID
    case -16: return w->style;       // GWL_STYLE
    case -20: return w->exstyle;     // GWL_EXSTYLE
    case -21: return w->user;        // GWL_USERDATA
    default: return w->longs[idx];
    }
}
static uint32_t set_long(uint32_t h, int32_t idx, uint32_t v) {
    Win* w = win(h);
    if (!w) {   // a window made by CreateWindowExA (one-window games)
        uint32_t old = 0;
        if (idx == -4) { old = g_wndproc; g_wndproc = v; }
        return old;
    }
    uint32_t old = get_long(h, idx);
    switch (idx) {
    case -4: w->proc = v; if (h == g_hwnd) g_wndproc = v; break;
    case -6: w->inst = v; break;
    case -8: w->parent = v; break;
    case -12: w->id = v; break;
    case -16: w->style = v; break;
    case -20: w->exstyle = v; break;
    case -21: w->user = v; break;
    default: w->longs[idx] = v;
    }
    return old;
}
static void GetWindowLongA(KCpu* c) { ret(c, 2, get_long(A(0), (int32_t)A(1))); }
static void GetWindowLongW(KCpu* c) { ret(c, 2, get_long(A(0), (int32_t)A(1))); }
static void SetWindowLongAny(KCpu* c) { ret(c, 3, set_long(A(0), (int32_t)A(1), A(2))); }
static std::string prop_key(uint32_t n, bool wide) { return n < 0x10000 ? "#" + std::to_string(n) : wide ? gwstr_utf8(n) : gstr(n); }
static void GetPropA(KCpu* c) { Win* w = win(A(0)); ret(c, 2, w ? w->props[prop_key(A(1), false)] : 0); }
static void GetPropW(KCpu* c) { Win* w = win(A(0)); ret(c, 2, w ? w->props[prop_key(A(1), true)] : 0); }
static void SetPropA(KCpu* c) { Win* w = win(A(0)); if (w) w->props[prop_key(A(1), false)] = A(2); ret(c, 3, w != nullptr); }
static void SetPropW(KCpu* c) { Win* w = win(A(0)); if (w) w->props[prop_key(A(1), true)] = A(2); ret(c, 3, w != nullptr); }
static void remove_prop(KCpu* c, bool wide) {
    Win* w = win(A(0));
    uint32_t v = 0;
    if (w) { auto it = w->props.find(prop_key(A(1), wide)); if (it != w->props.end()) { v = it->second; w->props.erase(it); } }
    ret(c, 2, v);
}
static void RemovePropA(KCpu* c) { remove_prop(c, false); }
static void RemovePropW(KCpu* c) { remove_prop(c, true); }
static void SendMessageAny(KCpu* c) {
    if (A(1) == 0x0010) log("SendMessage(%08X, WM_CLOSE) (thread %u)", A(0), cpu_current() ? cpu_current()->thread_id : 0);
    // a window made by another thread that's waiting for its messages (The Guild 2's splash window, closed with
    // WM_CLOSE from the game's thread): on Windows the message runs on that thread. Run here, the splash window's
    // PostQuitMessage quit the game's own thread instead, so it's posted to that thread (the result isn't waited for)
    {
        std::lock_guard<std::mutex> lk(g_msg_mu);
        auto o = g_owner.find(A(0));
        if (o != g_owner.end() && o->second != std::this_thread::get_id() && g_getmsg_waiting.count(o->second)) {
            queue_msg(A(0), A(1), A(2), A(3));
            ret(c, 4, 0);
            return;
        }
    }
    ret(c, 4, call_wndproc(proc_of(A(0)), A(0), A(1), A(2), A(3)));
}
static void PostMessageAny(KCpu* c) {
    if (A(1) == 0x0010) log("PostMessage(%08X, WM_CLOSE)", A(0));
    std::lock_guard<std::mutex> lk(g_msg_mu);
    queue_msg(A(0), A(1), A(2), A(3));
    ret(c, 4, 1);
}
static void PostThreadMessageA(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_msg_mu);
    // for the thread with that Windows id: a sound library's own thread waits for its buffers this way, and the main
    // thread's message loop used to take them
    Msg m{0, A(1), A(2), A(3)};
    m.tid = A(0);
    g_msgs.push_back(m);
    ret(c, 4, 1);
}
static void DispatchMessageAny(KCpu* c) {
    uint32_t p = A(0);
    uint32_t h = rd32(p);
    uint32_t r = h || !g_wins.empty() ? call_wndproc(proc_of(h), h, rd32(p + 4), rd32(p + 8), rd32(p + 12)) : 0;
    ret(c, 1, r);
}
static void GetMessageA(KCpu* c) {   // (msg, hwnd, min, max): waits for one
    uint32_t pmsg = A(0);
    { std::lock_guard<std::mutex> lk(g_msg_mu); g_getmsg_waiting.insert(std::this_thread::get_id()); }
    for (;;) {
        pump_input();
        Msg m{};
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(g_msg_mu);
            auto it = next_msg();
            if (it != g_msgs.end()) { m = *it; g_msgs.erase(it); have = true; }
        }
        if (have) {
            wr32(pmsg, m.hwnd); wr32(pmsg + 4, m.msg); wr32(pmsg + 8, m.wp); wr32(pmsg + 12, m.lp);
            ret(c, 4, m.msg != 0x0012);   // WM_QUIT ends the loop
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
static void GetClientRect(KCpu* c) {
    Win* w = win(A(0));
    uint32_t r = A(1);
    wr32(r, 0); wr32(r + 4, 0); wr32(r + 8, (uint32_t)(w ? w->w : g_win_w)); wr32(r + 12, (uint32_t)(w ? w->h : g_win_h));
    ret(c, 2, 1);
}
static void GetWindowRectAny(KCpu* c) {
    Win* w = win(A(0));
    uint32_t r = A(1);
    int x = w ? w->x : 0, y = w ? w->y : 0, cw = w ? w->w : g_win_w, ch = w ? w->h : g_win_h;
    wr32(r, (uint32_t)x); wr32(r + 4, (uint32_t)y); wr32(r + 8, (uint32_t)(x + cw)); wr32(r + 12, (uint32_t)(y + ch));
    ret(c, 2, 1);
}
static void GetWindowInfo(KCpu* c) {   // (hwnd, pwi)
    uint32_t h = A(0), p = A(1);
    if (!p) { ret(c, 2, 0); return; }
    Win* w = win(h);
    int x = w ? w->x : 0, y = w ? w->y : 0, cw = w ? w->w : g_win_w, ch = w ? w->h : g_win_h;
    wr32(p + 0, 60);
    wr32(p + 4, (uint32_t)x); wr32(p + 8, (uint32_t)y); wr32(p + 12, (uint32_t)(x + cw)); wr32(p + 16, (uint32_t)(y + ch));
    wr32(p + 20, (uint32_t)x); wr32(p + 24, (uint32_t)y); wr32(p + 28, (uint32_t)(x + cw)); wr32(p + 32, (uint32_t)(y + ch));
    wr32(p + 36, w ? w->style : 0x90000000u);   // WS_POPUP | WS_VISIBLE
    wr32(p + 40, w ? w->exstyle : 0u);
    wr32(p + 44, h == g_hwnd ? 1u : 0u);        // WS_ACTIVECAPTION
    wr32(p + 48, 0);
    wr32(p + 52, 0);
    wr16(p + 56, 0xC001);
    wr16(p + 58, 0x0501);
    ret(c, 2, 1);
}
static void resize(uint32_t h, int x, int y, int cx, int cy, bool move, bool size) {
    Win* w = win(h);
    if (!w) return;
    if (move) { w->x = x; w->y = y; }
    if (size && cx > 0 && cy > 0 && (cx != w->w || cy != w->h)) {
        w->w = cx; w->h = cy;
        if (h == g_hwnd) { g_win_w = cx; g_win_h = cy; }
        send_size(h, *w);
    }
}
static void SetWindowPosAny(KCpu* c) {
    uint32_t f = A(6);
    resize(A(0), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4), (int32_t)A(5), !(f & 2), !(f & 1));   // SWP_NOMOVE, SWP_NOSIZE
    if (f & 0x40) if (Win* w = win(A(0))) { w->style |= 0x10000000; make_main(A(0)); }   // SWP_SHOWWINDOW
    ret(c, 7, 1);
}
static void MoveWindow(KCpu* c) { resize(A(0), (int32_t)A(1), (int32_t)A(2), (int32_t)A(3), (int32_t)A(4), true, true); ret(c, 6, 1); }
// A full-screen Direct3D device covers the screen at the mode it set, so its window is that size: games take mouse
// positions in that window as back buffer pixels. Only the size is recorded (no WM_SIZE), as nothing else changes.
void window_fit_mode(uint32_t h, int cx, int cy) {
    if (!h) h = g_hwnd;
    if (cx <= 0 || cy <= 0) return;
    if (Win* w = win(h)) { w->x = 0; w->y = 0; w->w = cx; w->h = cy; }
    if (h == g_hwnd) { g_win_w = cx; g_win_h = cy; }
}
// A windowed device whose back buffer has another shape than its window (Cube World: an 800x600 window, a 1920x1080
// back buffer) is shown filling the phone's screen, so its window takes the back buffer's size: the game's
// projection and layout follow the window, which would otherwise draw a 4:3 picture in the middle of a 16:9 one.
void window_fit_windowed(uint32_t h, int cx, int cy) {
    if (!h) h = g_hwnd;
    if (cx <= 0 || cy <= 0) return;
    Win* w = win(h);
    int ww = w ? w->w : (h == g_hwnd ? g_win_w : 0), wh = w ? w->h : (h == g_hwnd ? g_win_h : 0);
    if (ww <= 0 || wh <= 0 || (int64_t)ww * cy == (int64_t)wh * cx) return;
    log("window %08X is %dx%d, its back buffer %dx%d: the window takes the back buffer's size", h, ww, wh, cx, cy);
    window_fit_mode(h, cx, cy);
}
static void AdjustWindowRect(KCpu* c) { ret(c, 3, 1); }     // no borders
static void AdjustWindowRectEx(KCpu* c) { ret(c, 4, 1); }
static void ClientToScreen(KCpu* c) { ret(c, 2, 1); }       // windows sit at the screen's corner
static void ScreenToClient(KCpu* c) { ret(c, 2, 1); }
static void MapWindowPoints(KCpu* c) { ret(c, 4, 0); }
static void GetParent(KCpu* c) { Win* w = win(A(0)); ret(c, 1, w ? w->parent : 0); }
static void main_window(KCpu* c) { ret(c, 0, g_hwnd); }
static void focus_window(KCpu* c) { ret(c, 1, g_hwnd); }
static void GetWindowThreadProcessId(KCpu* c) { if (A(1)) wr32(A(1), 1); ret(c, 2, 1); }
static void GetAsyncKeyState(KCpu* c) { ret(c, 1, key_held((int)(A(0) & 255)) ? 0x8000u : 0u); }
static void GetMessageTime(KCpu* c) { ret(c, 0, (uint32_t)(now_seconds() * 1000)); }
static void MessageBoxW(KCpu* c) {
    log("MessageBox: [%s] %s", A(2) ? gwstr_utf8(A(2)).c_str() : "", A(1) ? gwstr_utf8(A(1)).c_str() : "");
    ret(c, 4, 1);
}
static std::atomic<uint32_t> g_wmsg{0xC200};
static void RegisterWindowMessageAny(KCpu* c) { ret(c, 1, g_wmsg++); }
static void BeginPaint(KCpu* c) { memset(KMEM + A(1), 0, 64); wr32(A(1), 0x40001); ret(c, 2, 0x40001); }
static void GetWindowTextA(KCpu* c) { if (A(2)) wr8(A(1), 0); ret(c, 3, 0); }
static void keybd_event(KCpu* c) { ret(c, 4, 0); }
static void DefMDIChildProc(KCpu* c) { ret(c, 4, A(1) == 0x0081 ? 1 : 0); }

void register_user32_more() {
    reg_import("user32.dll", "wsprintfW", wsprintfW);
    reg_import("user32.dll", "GetRawInputDeviceList", GetRawInputDeviceList);
    reg_import("user32.dll", "RegisterRawInputDevices", RegisterRawInputDevices);
    reg_import("user32.dll", "GetRawInputData", GetRawInputData);
    reg_import("user32.dll", "GetMessageExtraInfo", GetMessageExtraInfo);
    reg_import("user32.dll", "TrackMouseEvent", TrackMouseEvent);
    reg_import("user32.dll", "UnregisterClassW", UnregisterClassW);
    reg_import("user32.dll", "PostThreadMessageW", PostThreadMessageW);
    reg_import("user32.dll", "GetIconInfo", GetIconInfo);
    reg_import("dwmapi.dll", "DwmSetWindowAttribute", DwmSetWindowAttribute);
    reg_import("gdi32.dll", "GetObjectW", GetObjectBitmap);
    reg_import("gdi32.dll", "GetObjectA", GetObjectBitmap);
    reg_import("gdi32.dll", "GetDIBits", GetDIBits);
#define R(n) reg_import("user32.dll", #n, n)
    R(RegisterClassExA); R(RegisterClassExW); R(GetClassInfoExA); R(GetClassInfoExW); R(CreateWindowExW); R(DestroyWindow);
    R(DefWindowProcW); R(IsWindowVisible); R(IsWindow); R(GetWindowLongA); R(GetWindowLongW);
    R(GetPropA); R(GetPropW); R(SetPropA); R(SetPropW); R(RemovePropA); R(RemovePropW); R(PostThreadMessageA);
    R(GetMessageA); R(RegisterClassW); reg_import("user32.dll", "GetMessageW", GetMessageA); R(GetClientRect); R(GetWindowInfo); R(MoveWindow); R(AdjustWindowRect); R(AdjustWindowRectEx); R(ClientToScreen);
    R(ScreenToClient); R(MapWindowPoints); R(GetParent); R(GetWindowThreadProcessId); R(GetAsyncKeyState); R(GetMessageTime);
    R(MessageBoxW); R(BeginPaint); R(GetWindowTextA); R(keybd_event);
#undef R
    reg_import("user32.dll", "ShowWindow", ShowWindowW);
    reg_import("user32.dll", "SetWindowLongA", SetWindowLongAny);
    reg_import("user32.dll", "SetWindowLongW", SetWindowLongAny);
    reg_import("user32.dll", "SendMessageA", SendMessageAny);
    reg_import("user32.dll", "SendMessageW", SendMessageAny);
    reg_import("user32.dll", "PostMessageA", PostMessageAny);
    reg_import("user32.dll", "PostMessageW", PostMessageAny);
    reg_import("user32.dll", "DispatchMessageA", DispatchMessageAny);
    reg_import("user32.dll", "DispatchMessageW", DispatchMessageAny);
    reg_import("user32.dll", "PeekMessageW", PeekMessageA);
    reg_import("user32.dll", "CallWindowProcW", CallWindowProcA);
    reg_import("user32.dll", "GetWindowRect", GetWindowRectAny);
    reg_import("user32.dll", "SetWindowPos", SetWindowPosAny);
    reg_import("user32.dll", "SystemParametersInfoW", SystemParametersInfoA);
    reg_import("user32.dll", "LoadCursorW", LoadCursorA);
    reg_import("user32.dll", "LoadIconW", LoadIconA);
    reg_import("user32.dll", "RegisterWindowMessageA", RegisterWindowMessageAny);
    reg_import("user32.dll", "RegisterWindowMessageW", RegisterWindowMessageAny);
    reg_import("user32.dll", "DefMDIChildProcA", DefMDIChildProc);
    reg_import("user32.dll", "DefMDIChildProcW", DefMDIChildProc);
    for (const char* n : {"GetActiveWindow", "GetForegroundWindow", "GetFocus"}) reg_import("user32.dll", n, main_window);
    for (const char* n : {"SetActiveWindow", "SetFocus"}) reg_import("user32.dll", n, focus_window);
    // the rest only need an answer: (name, arguments, value)
    static const struct { const char* n; int a; uint32_t v; } stubs[] = {
        {"IsWindowEnabled", 1, 1}, {"IsIconic", 1, 0}, {"IsZoomed", 1, 0}, {"EnableWindow", 2, 0}, {"GetWindow", 2, 0},
        {"GetTopWindow", 1, 0}, {"GetDesktopWindow", 0, 0x10014}, {"GetCapture", 0, 0}, {"GetCursor", 0, 0},
        {"LoadImageA", 6, 0x20003}, {"GetDC", 1, 0x40001}, {"ReleaseDC", 2, 1}, {"EndPaint", 2, 1}, {"InvalidateRect", 3, 1},
        {"ValidateRect", 2, 1}, {"GetUpdateRect", 3, 0}, {"WindowFromPoint", 2, 0}, {"AttachThreadInput", 3, 1},
        {"FindWindowExA", 4, 0}, {"FindWindowExW", 4, 0}, {"EnumChildWindows", 3, 0}, {"SetParent", 2, 0},
        {"GetDlgItem", 2, 0}, {"GetDlgCtrlID", 1, 0}, {"SetTimer", 4, 1}, {"KillTimer", 2, 1}, {"SetKeyboardState", 1, 1}, {"MessageBeep", 1, 1}, {"ChangeDisplaySettingsA", 2, 0}, {"GetSysColor", 1, 0x808080},
        {"GetSysColorBrush", 1, 0x50001}, {"UnregisterHotKey", 2, 1}, {"UnregisterClassA", 2, 1}, {"GetClassLongA", 2, 0},
        {"DrawTextA", 5, 16}, {"DrawTextW", 5, 16}, {"DrawTextExA", 6, 16}, {"DrawTextExW", 6, 16}, {"FillRect", 3, 1},
        {"FrameRect", 3, 1}, {"DrawEdge", 4, 1}, {"DrawFocusRect", 2, 1},
        {"CreatePopupMenu", 0, 0x60001}, {"AppendMenuW", 4, 1}, {"DestroyMenu", 1, 1}, {"GetMenu", 1, 0}, {"SetMenu", 2, 1},
        {"GetSubMenu", 2, 0}, {"GetMenuItemCount", 1, 0}, {"GetMenuItemInfoA", 4, 0}, {"GetMenuItemInfoW", 4, 0},
        {"SetMenuItemInfoA", 4, 1}, {"SetMenuItemInfoW", 4, 1}, {"InsertMenuItemA", 4, 1}, {"GetMenuState", 3, 0xFFFFFFFFu},
        {"LoadMenuA", 2, 0}, {"LoadMenuW", 2, 0}, {"TrackPopupMenu", 7, 0},
        {"CreateDialogParamA", 5, 0}, {"CreateDialogParamW", 5, 0}, {"CreateDialogIndirectParamA", 5, 0},
        {"DialogBoxParamA", 5, 0xFFFFFFFFu}, {"DialogBoxParamW", 5, 0xFFFFFFFFu}, {"EndDialog", 2, 1},
        {"OpenClipboard", 1, 0}, {"CloseClipboard", 0, 1}, {"EmptyClipboard", 0, 1}, {"GetClipboardData", 1, 0},
        {"SetClipboardData", 2, 0}, {"BeginDeferWindowPos", 1, 0x70001}, {"EndDeferWindowPos", 1, 1}, {"BringWindowToTop", 1, 1},
        // the one keyboard layout, US English
        {"LoadKeyboardLayoutA", 2, 0x04090409}, {"LoadKeyboardLayoutW", 2, 0x04090409}, {"ActivateKeyboardLayout", 2, 0x04090409},
        {"UnloadKeyboardLayout", 1, 1},
    };
    for (auto& s : stubs) reg_import_stub("user32.dll", s.n, s.a, s.v);
}

#undef A

void register_user32() {
#define R(n) reg_import("user32.dll", #n, n)
    R(RegisterClassA); R(CreateWindowExA); R(DefWindowProcA); R(CallWindowProcA); R(SendMessageA); R(SetWindowLongA);
    R(PeekMessageA); R(TranslateMessage); R(DispatchMessageA); R(PostQuitMessage); R(FindWindowA); R(GetCursorPos);
    R(GetWindowRect); R(LoadCursorA); R(LoadIconA); R(MessageBoxA); R(RegisterDeviceNotificationA);
    R(UnregisterDeviceNotification); R(ShowCursor); R(ClipCursor); R(SetCapture); R(ReleaseCapture); R(SetCursor);
    R(MapVirtualKeyA); R(MapVirtualKeyW); R(ShowWindow); R(UpdateWindow); R(SetForegroundWindow);
    R(SetWindowPos); R(SystemParametersInfoA); R(GetKeyboardState); R(GetKeyboardLayout); R(GetKeyNameTextW);
    R(MapVirtualKeyExW); R(MapVirtualKeyExA); R(SetRect); R(wsprintfA); R(wvsprintfA); R(CharLowerA); R(GetKeyState); R(GetSystemMetrics); R(SetCursorPos);
#undef R
    register_user32_more();   // after the one-window functions: these replace some of them
}

} // namespace krt
