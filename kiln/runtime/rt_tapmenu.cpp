// PocketKiln runtime - tapping a 2D game's menus (DirectDraw games), from the game's config.
// SPDX-License-Identifier: MIT
//
// A menu is its items' rectangles and the colour its highlighted item is drawn in. A tap on an item counts that
// colour in each item to find the highlighted one, presses the game's own keys to step towards the tapped item
// (checking the screen after each step), then presses the key that chooses it. A tap that isn't on a menu presses
// the "skip" key (splash screens, "press start"), unless the game is being played (all of the config's "unless"
// points have their colours, such as a fight's timer box).
#include "rt_host.h"
#include "platform.h"
#include "kiln/config.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

namespace krt {

namespace {

std::atomic<uint8_t> g_injected[256];

bool near(uint32_t a, uint32_t b, int tol) {
    for (int sh = 0; sh <= 16; sh += 8)
        if (std::abs((int)((a >> sh) & 255) - (int)((b >> sh) & 255)) > tol) return false;
    return true;
}

// the highlighted item (-1: none stands out, so this menu isn't on screen)
int highlighted(const kiln::GameConfig::TapMenu& m) {
    int best = -1, best_n = 0, second = 0, others = 0;
    for (size_t k = 0; k < m.marks.size(); ++k) {
        const auto& r = m.marks[k];
        int n = 0;
        uint32_t rgb;
        for (int y = r[1]; y < r[3]; ++y)
            for (int x = r[0]; x < r[2]; ++x)
                if (ddraw_pixel(x, y, &rgb)) {
                    if (near(rgb, m.rgb, m.tol)) ++n;
                    else if (m.others_min && near(rgb, m.others_rgb, m.others_tol)) ++others;
                }
        if (n > best_n) { second = best_n; best_n = n; best = (int)k; }
        else if (n > second) second = n;
    }
    if (others < m.others_min) return -1;
    return best_n >= m.min && second * 3 < best_n ? best : -1;
}

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
// the same, looked at for a moment: cursors that blink are seen in their "on" frames
int highlighted_now(const kiln::GameConfig::TapMenu& m) {
    for (int k = 0; k < 12; ++k) {
        int at = highlighted(m);
        if (at >= 0) return at;
        sleep_ms(30);
    }
    return -1;
}
void press(int vk) {   // held long enough for a game that looks at the keys once a frame or less
    if (vk <= 0 || vk > 255) return;
    key_inject(vk, true);
    sleep_ms(90);
    key_inject(vk, false);
    sleep_ms(160);
}

void tapped(const kiln::GameConfig& gc, int x, int y) {
    bool menu_showing = false;
    for (const auto& m : gc.tap_menus) {
        int want = -1;
        for (size_t k = 0; k < m.items.size(); ++k) {
            const auto& r = m.items[k];
            if (x >= r[0] && x < r[2] && y >= r[1] && y < r[3]) want = (int)k;
        }
        int at = highlighted_now(m);
        if (at < 0) continue;   // this menu isn't showing
        menu_showing = true;
        if (want < 0) continue;
        const bool was_there = at == want;
        for (int step = 0; step < (int)m.items.size() * 2 && at != want; ++step) {
            press(at < want ? m.next : m.prev);
            int now = highlighted_now(m);
            if (now < 0) return;   // the screen changed under us
            at = now;
        }
        int ok = (size_t)want < m.oks.size() && m.oks[want] ? m.oks[want] : m.ok;
        if (at == want && (!m.again || was_there)) press(ok);
        log("tap menus: item %d chosen", want);
        return;
    }
    if (menu_showing || !gc.tap_skip_key) return;   // (beside a menu's items: nothing)
    if (!gc.tap_skip_unless.empty()) {
        bool playing = true;
        for (const auto& p : gc.tap_skip_unless) {
            uint32_t rgb;
            if (!ddraw_pixel(p[0], p[1], &rgb) || !near(rgb, (uint32_t)(p[2] << 16 | p[3] << 8 | p[4]), p[5])) { playing = false; break; }
        }
        if (playing) return;
    }
    press(gc.tap_skip_key);
}

}  // namespace

bool key_held(int vk) { return kplat::key_down(vk) || (vk >= 0 && vk < 256 && g_injected[vk].load()); }
void key_inject(int vk, bool down) { if (vk >= 0 && vk < 256) g_injected[vk] = down ? 1 : 0; }

// A thread watching for taps (the game doesn't use the mouse: these games are played with keys)
void start_tap_menus(const kiln::GameConfig& gc) {
    if (gc.tap_menus.empty() && !gc.tap_skip_key) return;
    static kiln::GameConfig cfg;
    cfg = gc;
    std::thread([] {
        uint32_t was = 0;
        while (!kplat::quit_requested()) {
            int x, y;
            mouse_cursor(&x, &y);
            uint32_t b = mouse_buttons();
            if ((b & 1) && !(was & 1)) tapped(cfg, x, y);
            was = b;
            sleep_ms(16);
        }
    }).detach();
}

}  // namespace krt
