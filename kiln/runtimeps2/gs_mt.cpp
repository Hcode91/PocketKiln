// PocketKiln PS2 runtime - VU1 and the GIF on a thread of their own. What the game sends them (VIF1 and GIF transfers,
// the display registers) and each vertical blank's picture go through a queue, in order, copied: to the game a transfer
// is over when it's started, as before. When the game looks at something the other side makes (GS memory it reads back,
// VU1's memory, the FINISH event) it waits until all it sent has been done.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace ps2 {

std::atomic<bool> g_gs_irq{false};
std::atomic<uint64_t> g_us_wait{0}, g_n_sync{0};

namespace {

enum Kind : uint32_t { VIF1, VIF1_WORDS, GIF, PRIV, SHOW };
struct Head { uint32_t kind, n; uint64_t v; };   // then n bytes, padded to 16
using Batch = std::vector<uint8_t>;

std::mutex g_mu;
std::condition_variable g_cv, g_done;
std::deque<Batch> g_queue;
std::vector<Batch> g_spare;
Batch g_batch;                    // being filled (the game's side)
int g_shows = 0;                  // pictures queued, and in the batch being filled
int g_batch_shows = 0;
std::atomic<bool> g_idle{true};
bool g_started = false;
bool g_events = false;            // a FINISH is in what was sent since the last wait
uint64_t g_priv_now[0x80];        // the display registers as the game last wrote them
constexpr int MAX_SHOWS = 2;
constexpr size_t MAX_BATCHES = 256;

void work() {
    std::unique_lock<std::mutex> lk(g_mu);
    for (;;) {
        if (g_queue.empty()) {
            g_idle = true;
            g_done.notify_all();
            g_cv.wait(lk, [] { return !g_queue.empty(); });
        }
        g_idle = false;
        Batch b = std::move(g_queue.front());
        g_queue.pop_front();
        lk.unlock();
        int shows = 0;
        for (size_t at = 0; at < b.size();) {
            Head h;
            std::memcpy(&h, &b[at], sizeof h);
            const uint8_t* p = b.data() + at + sizeof h;
            switch (h.kind) {
            case VIF1: vif_transfer(1, p, h.n / 16); break;
            case VIF1_WORDS: vif_words(1, (const uint32_t*)p, h.n / 4); break;
            case GIF: gif_transfer(p, h.n / 16, 3); break;
            case PRIV: { uint64_t v; std::memcpy(&v, p, 8); gs_write_priv((uint32_t)h.v, v); break; }
            case SHOW: gs_present(); ++shows; break;
            }
            at += sizeof h + ((h.n + 15u) & ~15u);
        }
        b.clear();
        lk.lock();
        g_shows -= shows;
        if (g_spare.size() < 8) g_spare.push_back(std::move(b));
        g_done.notify_all();
    }
}

void hand_over() {
    if (g_batch.empty()) return;
    std::unique_lock<std::mutex> lk(g_mu);
    if (!g_started) { g_started = true; std::thread(work).detach(); }
    if (g_shows + g_batch_shows > MAX_SHOWS || g_queue.size() >= MAX_BATCHES) {   // that side is behind
        auto t0 = std::chrono::steady_clock::now();
        g_done.wait(lk, [] { return g_shows + g_batch_shows <= MAX_SHOWS && g_queue.size() < MAX_BATCHES; });
        g_us_wait += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    }
    g_shows += g_batch_shows;
    g_batch_shows = 0;
    g_queue.push_back(std::move(g_batch));
    g_batch = Batch();
    if (!g_spare.empty()) { g_batch = std::move(g_spare.back()); g_spare.pop_back(); }
    g_idle = false;
    lk.unlock();
    g_cv.notify_one();
}

void put(Kind k, uint64_t v, const void* p, size_t n) {
    size_t at = g_batch.size();
    Head h{k, (uint32_t)n, v};
    g_batch.resize(at + sizeof h + ((n + 15) & ~(size_t)15));
    std::memcpy(&g_batch[at], &h, sizeof h);
    if (n) std::memcpy(&g_batch[at + sizeof h], p, n);
    if (g_batch.size() >= (256u << 10)) hand_over();
}
// A write to the FINISH register, as games usually make it: a game that then looks for the event is about to wait for it,
// so it's waited for here. Anything else that sets an event is seen when it has been done, as on the hardware.
void look_for_events(const uint8_t* p, size_t nqw) {
    if (g_events) return;
    for (size_t i = 0; i < nqw; ++i) {
        uint64_t r[2];
        std::memcpy(r, p + i * 16, 16);
        if (r[1] == 0x61 && r[0] <= 1) { g_events = true; return; }
    }
}

} // namespace

void mt_vif1(const uint8_t* p, size_t nqw) { look_for_events(p, nqw); put(VIF1, 0, p, nqw * 16); }
void mt_vif1_words(const uint32_t* w, size_t n) { put(VIF1_WORDS, 0, w, n * 4); }
void mt_gif(const uint8_t* p, size_t nqw) { look_for_events(p, nqw); put(GIF, 0, p, nqw * 16); }
void mt_sent() { if (g_idle || g_batch.size() >= (32u << 10)) hand_over(); }   // the end of a transfer
void mt_sync() {
    hand_over();
    g_events = false;
    std::unique_lock<std::mutex> lk(g_mu);
    if (g_queue.empty() && g_idle) return;
    ++g_n_sync;
    auto t0 = std::chrono::steady_clock::now();
    g_done.wait(lk, [] { return g_queue.empty() && g_idle; });
    g_us_wait += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
}
void mt_present() {
    ++g_batch_shows;
    put(SHOW, 0, nullptr, 0);
    hand_over();
}
void mt_write_priv(uint32_t a, uint64_t v) {
    if (a >= 0x12001000) {   // CSR and IMR: the game's side has them
        if ((a & 0xFF0) == 0 && (v & 0x200)) mt_sync();   // a reset
        gs_write_priv(a, v);
        return;
    }
    g_priv_now[(a >> 4) & 0x7F] = v;
    put(PRIV, a, &v, 8);
}
uint64_t mt_read_priv(uint32_t a) {
    if (a >= 0x12001000) {
        if ((a & 0xFF0) == 0) { if (g_events) mt_sync(); else if (g_idle) hand_over(); }
        return gs_read_priv(a);
    }
    return g_priv_now[(a >> 4) & 0x7F];
}

} // namespace ps2
