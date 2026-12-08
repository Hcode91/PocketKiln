// PocketKiln runtime - tapping menu items on a touch screen.
// SPDX-License-Identifier: MIT
//
// Menus are drawn as flat quads. A menu's items show up as a run of same-sized quads with the same texture
// (the button bars), and the highlight as a different quad sitting exactly on one of them, or as the one
// item drawn in a different colour. A tap on an item flicks the stick towards it one step at a time,
// checking where the highlight went after each step, then presses A once it's there.
#include "rt_host.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <thread>
#include <tuple>
#include <vector>

namespace krt {

struct MenuQuad { float x0, y0, x1, y1; const void* tex; uint32_t col; };
std::vector<MenuQuad> menu_quads_snapshot();
extern std::atomic<int> g_bb_w, g_bb_h;
extern std::atomic<uint32_t> g_presents;

namespace {

std::atomic<uint32_t> g_inj_buttons{0};
std::atomic<int> g_inj_lx{0}, g_inj_ly{0};
std::atomic<bool> g_busy{false};
std::vector<uint32_t> g_highlight_cols;  // vertex colours the game draws its menu highlights with (game config)

float iou(const MenuQuad& a, const MenuQuad& b) {
    float ix = std::max(0.f, std::min(a.x1, b.x1) - std::max(a.x0, b.x0));
    float iy = std::max(0.f, std::min(a.y1, b.y1) - std::max(a.y0, b.y0));
    float in = ix * iy, ua = (a.x1 - a.x0) * (a.y1 - a.y0) + (b.x1 - b.x0) * (b.y1 - b.y0) - in;
    return ua > 0 ? in / ua : 0;
}
float dist(const MenuQuad& q, float x, float y) {
    float dx = std::max({q.x0 - x, 0.f, x - q.x1}), dy = std::max({q.y0 - y, 0.f, y - q.y1});
    return std::sqrt(dx * dx + dy * dy);
}

// The menu as drawn: the highlighted item and the item nearest the tap. Items are the quads drawn
// with the same texture as the one under the highlight (the game's button bars).
struct Menu { bool ok = false; MenuQuad cur{}, target{}; };
Menu read_menu(const std::vector<MenuQuad>& qs, float x, float y) {
    Menu m;
    // the highlight drawn last is the one on top (a pop-up's, rather than the menu behind it)
    const MenuQuad* h = nullptr;
    for (auto& q : qs)
        if (std::find(g_highlight_cols.begin(), g_highlight_cols.end(), q.col) != g_highlight_cols.end()) h = &q;
    if (!h) return m;
    const MenuQuad* under = nullptr;
    float best = 0.6f;
    for (auto& q : qs) if (&q != h && q.tex != h->tex && iou(q, *h) > best) { best = iou(q, *h); under = &q; }
    if (!under) return m;
    const MenuQuad* target = nullptr;
    float near = 0.12f;  // taps on an item's picture just above its label still count
    for (auto& q : qs) {
        if (q.tex != under->tex) continue;
        float dd = dist(q, x, y);
        if (dd < near || (dd == 0 && target && dist(*target, x, y) == 0 && (q.x1 - q.x0) * (q.y1 - q.y0) < (target->x1 - target->x0) * (target->y1 - target->y0))) {
            near = dd; target = &q;
        }
    }
    if (!target) return m;
    m.ok = true; m.cur = *under; m.target = *target;
    return m;
}
bool same(const MenuQuad& a, const MenuQuad& b) { return iou(a, b) > 0.8f; }

// Screen pixel -> 0..1 of the 4:3 menu picture centred in the back buffer.
bool to_menu(float sx, float sy, float* x, float* y) {
    float sw = (float)kplat::surface_width(), sh = (float)kplat::surface_height();
    float bw = (float)g_bb_w.load(), bh = (float)g_bb_h.load();
    if (sw <= 0 || sh <= 0 || bw <= 0 || bh <= 0) return false;
    float s = std::min(sw / bw, sh / bh);
    float bx = (sx - (sw - bw * s) / 2) / s, by = (sy - (sh - bh * s) / 2) / s;
    float pw = std::min(bw, bh * 4.f / 3.f), ph = std::min(bh, bw * 3.f / 4.f);
    *x = (bx - (bw - pw) / 2) / pw;
    *y = (by - (bh - ph) / 2) / ph;
    return *x >= 0 && *x <= 1 && *y >= 0 && *y <= 1;
}

// Waits for the game to show n more frames (gives up after 2 s, e.g. if it's paused).
void frames(int n) {
    uint32_t end = g_presents.load() + n;
    for (int i = 0; i < 400 && (int32_t)(g_presents.load() - end) < 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
}
// Presses for a few frames then lets go, counted in frames so it works the same at any frame rate.
void hold(uint32_t buttons, int lx, int ly) {
    g_inj_buttons = buttons; g_inj_lx = lx; g_inj_ly = ly;
    frames(6);
    g_inj_buttons = 0; g_inj_lx = 0; g_inj_ly = 0;
    frames(8);
}

void walk(float x, float y) {
    bool flip = false;  // after a step that didn't move the highlight, try the other direction once
    MenuQuad last{};
    bool have_last = false;
    for (int step = 0; step < 20; ++step) {
        Menu m = read_menu(menu_quads_snapshot(), x, y);
        if (!m.ok) { krt::log("menu walk: lost the menu"); break; }
        krt::log("menu walk %d: highlight %.2f,%.2f target %.2f,%.2f", step, m.cur.x0, m.cur.y0, m.target.x0, m.target.y0);
        if (same(m.cur, m.target)) { hold(0x1000, 0, 0); break; }  // A
        if (have_last && same(last, m.cur)) {
            if (flip) break;  // stuck: leave it where it is
            flip = true;
        } else {
            flip = false;
        }
        last = m.cur; have_last = true;
        float dx = (m.target.x0 + m.target.x1 - m.cur.x0 - m.cur.x1) / 2;
        float dy = (m.target.y0 + m.target.y1 - m.cur.y0 - m.cur.y1) / 2;
        bool vertical = std::fabs(dy) > 0.6f * (m.cur.y1 - m.cur.y0);
        if (flip) vertical = !vertical;
        if (vertical) hold(0, 0, dy > 0 ? -32767 : 32767);  // stick down is negative y
        else hold(0, dx > 0 ? 32767 : -32767, 0);
    }
    g_busy = false;
}

} // namespace

// Called from the touch side with a tap in screen pixels. Returns 1 if the tap was on a menu item
// (the cursor is walked there and A pressed), 0 otherwise (the caller treats it as a plain tap).
extern "C" int kiln_menu_tap(float sx, float sy) {
    float x, y;
    if (!to_menu(sx, sy, &x, &y)) return 0;
    if (g_highlight_cols.empty()) return 0;
    Menu m = read_menu(menu_quads_snapshot(), x, y);
    if (!m.ok) return 0;
    if (g_busy.exchange(true)) return 1;
    krt::log("menu tap at %.2f,%.2f: item %.2f,%.2f, highlight on %.2f,%.2f", x, y, m.target.x0, m.target.y0, m.cur.x0, m.cur.y0);
    std::thread(walk, x, y).detach();
    return 1;
}

void menu_touch_configure(const std::vector<uint32_t>& highlight_cols) { g_highlight_cols = highlight_cols; }

void menu_touch_inject(uint32_t* buttons, int16_t* lx, int16_t* ly) {
    *buttons |= (uint16_t)g_inj_buttons.load();
    int ix = g_inj_lx.load(), iy = g_inj_ly.load();
    if (ix || iy) { *lx = (int16_t)ix; *ly = (int16_t)iy; }
}

} // namespace krt
