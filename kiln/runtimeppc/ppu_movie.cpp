// PocketKiln PS3 runtime - a game's full-screen Bink movies shown by the player itself. Run through the game's own
// decoder (PPU and SPU code) a 720p movie plays far too slowly on a phone, so when the game opens one, the player
// decodes and shows it (libkilnmovie.so: FFmpeg's Bink decoders, loaded if it is there) with its sound, and the
// game is handed the same movie cut down to its first picture: it "plays" that in a moment and carries on with
// whatever it does behind its movie (loading), while the real one is on the screen. The game's own pictures are held
// back until the movie has ended. Small Bink movies (textures: a TV screen in the game) are left to the game.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <thread>

namespace ps3 {

void audio_start();   // ppu_audio.cpp

namespace {

struct Lib {
    void* (*open)(const char*, int*, int*, int*, int*) = nullptr;
    int (*next)(void*, uint8_t*, float*, int, int*) = nullptr;
    int (*rate)(void*) = nullptr;
    void (*close)(void*) = nullptr;
};
const Lib* lib() {
    static Lib l;
    static const bool ok = [] {
        if (getenv("KILN_PS3_NO_MOVIES")) return false;   // (desktop: the game's own decoder, for comparing)
        void* h = dlopen("libkilnmovie.so", RTLD_NOW);
        if (!h) { log("movies: libkilnmovie.so isn't there (%s); the game plays its own", dlerror()); return false; }
        l.open = (decltype(l.open))dlsym(h, "kiln_movie_open");
        l.next = (decltype(l.next))dlsym(h, "kiln_movie_next");
        l.rate = (decltype(l.rate))dlsym(h, "kiln_movie_rate");
        l.close = (decltype(l.close))dlsym(h, "kiln_movie_close");
        return l.open && l.next && l.rate && l.close;
    }();
    return ok ? &l : nullptr;
}

uint32_t le32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
void put32(std::vector<uint8_t>& v, size_t o, uint32_t x) { memcpy(v.data() + o, &x, 4); }

std::mutex g_m;
std::condition_variable g_cv;
std::deque<std::string> g_queue;        // movies waiting to be shown
std::string g_playing;                  // the one on the screen
std::map<std::string, std::chrono::steady_clock::time_point> g_shown;   // when each was last asked for
std::atomic<bool> g_showing{false};     // a movie is on the screen (or about to be): the game's pictures wait
bool g_thread = false;
// the picture to show next (the RSX thread takes it)
std::vector<uint8_t> g_frame;
int g_fw = 0, g_fh = 0;
bool g_frame_new = false;
// the movie's sound, 48 kHz stereo, waiting for the sound thread
std::mutex g_snd_m;
std::deque<float> g_snd;

void player() {
    adopt_host_thread("movie");
    const Lib* l = lib();
    for (;;) {
        std::string path;
        {
            std::unique_lock<std::mutex> lk(g_m);
            if (g_queue.empty()) {
                g_playing.clear();
                g_showing = false;
                g_cv.wait(lk, [] { return !g_queue.empty(); });
            }
            path = g_queue.front();
            g_queue.pop_front();
            g_playing = path;
            g_showing = true;
        }
        int w = 0, h = 0, num = 30, den = 1;
        void* m = l->open(path.c_str(), &w, &h, &num, &den);
        if (!m) { log("movies: couldn't open %s", path.c_str()); continue; }
        int rate = l->rate(m);
        log("movie %s: %dx%d, %.2f pictures a second, shown by the player", path.c_str(), w, h, (double)num / den);
        std::vector<uint8_t> px((size_t)w * h * 4);
        std::vector<float> snd(2 * 48000);
        double spos = 0;   // (for sound not at 48 kHz: where the next output sample falls)
        auto t0 = std::chrono::steady_clock::now();
        uint32_t pad0 = g_pad_buttons.load();
        long n = 0, late = 0;
        for (;; ++n) {
            int sf = 0;
            if (!l->next(m, px.data(), snd.data(), 48000, &sf)) break;
            if (sf && rate > 0) {
                std::lock_guard<std::mutex> lk(g_snd_m);
                if (rate == 48000) g_snd.insert(g_snd.end(), snd.begin(), snd.begin() + 2 * sf);
                else {
                    double step = rate / 48000.0;
                    for (; spos < sf - 1; spos += step) {
                        int i = (int)spos; float f = (float)(spos - i);
                        g_snd.push_back(snd[2 * i] + (snd[2 * i + 2] - snd[2 * i]) * f);
                        g_snd.push_back(snd[2 * i + 1] + (snd[2 * i + 3] - snd[2 * i + 1]) * f);
                    }
                    spos -= sf;
                }
                while (g_snd.size() > 2 * 48000) g_snd.pop_front();   // (no sound output running: a second is kept)
            }
            auto due = t0 + std::chrono::microseconds((long long)(1e6 * n * den / num));
            auto now = std::chrono::steady_clock::now();
            if (now > due + std::chrono::milliseconds(100)) { ++late; t0 += now - due; }   // behind: the movie slows, sound and all
            else std::this_thread::sleep_until(due);
            {
                std::lock_guard<std::mutex> lk(g_m);
                g_frame.swap(px);
                g_fw = w; g_fh = h;
                g_frame_new = true;
            }
            if (px.size() != (size_t)w * h * 4) px.resize((size_t)w * h * 4);
            // START or CROSS, newly pressed, skips it
            uint32_t pad = g_pad_buttons.load();
            if ((pad & ~pad0) & 0x0840) break;
            pad0 = pad;
        }
        l->close(m);
        { std::lock_guard<std::mutex> lk(g_snd_m); g_snd.clear(); }
        log("movie %s: %ld pictures shown%s", path.c_str(), n, late ? " (the decoder fell behind at times)" : "");
        // the last picture stays up a moment: the game is about to open its next movie, or show its own picture
        std::unique_lock<std::mutex> lk(g_m);
        g_cv.wait_for(lk, std::chrono::milliseconds(700), [] { return !g_queue.empty(); });
    }
}

}  // namespace

// A Bink movie the game is opening at [host]: true when the player shows it, with [stub] the file the game gets in
// its place (the header, and the first picture alone)
bool movie_stub(const std::string& host, std::vector<uint8_t>& stub) {
    size_t n = host.size();
    if (n < 4 || strcasecmp(host.c_str() + n - 4, ".bik") != 0) return false;
    FILE* f = fopen(host.c_str(), "rb");
    if (!f) return false;
    uint8_t hd[44];
    bool ok = fread(hd, 1, 44, f) == 44 && memcmp(hd, "BIK", 3) == 0 && hd[3] >= 'b' && hd[3] <= 'k';
    uint32_t frames = ok ? le32(hd + 8) : 0, w = ok ? le32(hd + 20) : 0, h = ok ? le32(hd + 24) : 0, tracks = ok ? le32(hd + 40) : 0;
    // full-screen movies only (the game draws small ones onto things in its world), and ones with more than a moment to show
    ok = ok && frames >= 30 && w >= 640 && h >= 360 && tracks <= 32 && lib();
    std::vector<uint8_t> out;
    if (ok) {
        size_t head = 44 + 12 * (size_t)tracks;
        out.resize(head + 8);
        memcpy(out.data(), hd, 44);
        uint8_t offs[8];
        ok = (tracks == 0 || fread(out.data() + 44, 1, 12 * tracks, f) == 12 * tracks) && fread(offs, 1, 8, f) == 8;
        uint32_t a = ok ? le32(offs) & ~1u : 0, b = ok ? le32(offs + 4) & ~1u : 0;
        ok = ok && b > a && b - a < (32u << 20);
        if (ok) {
            out.resize(head + 8 + (b - a));
            ok = fseek(f, a, SEEK_SET) == 0 && fread(out.data() + head + 8, 1, b - a, f) == b - a;
            put32(out, 4, (uint32_t)out.size() - 8);          // the file's size, less these 8 bytes
            put32(out, 8, 1);                                  // pictures
            put32(out, 12, b - a);                             // the largest picture's size
            put32(out, 16, 1);
            put32(out, head, (uint32_t)(head + 8) | 1);        // the first picture (a key picture), and where it ends
            put32(out, head + 4, (uint32_t)out.size());
        }
    }
    fclose(f);
    if (!ok) return false;
    stub.swap(out);
    return true;
}

// The game has opened the movie at [host] (one movie_stub accepted): it goes on the screen, after any already there
void movie_play(const std::string& host) {
    std::lock_guard<std::mutex> lk(g_m);
    auto now = std::chrono::steady_clock::now();
    // a file is opened more than once as it starts (to measure it, then to read it): one showing
    auto it = g_shown.find(host);
    bool again = it != g_shown.end() && now - it->second < std::chrono::seconds(3);
    g_shown[host] = now;
    if (again || g_playing == host) return;
    for (const std::string& q : g_queue) if (q == host) return;
    g_queue.push_back(host);
    g_showing = true;
    audio_start();
    if (!g_thread) { g_thread = true; std::thread(player).detach(); }
    g_cv.notify_all();
}

bool movie_showing() { return g_showing.load(std::memory_order_relaxed); }

// the RSX thread: a new picture to put on the screen (RGBA rows, top first)
bool movie_take_frame(std::vector<uint8_t>& rgba, int& w, int& h) {
    if (!movie_showing()) return false;
    std::lock_guard<std::mutex> lk(g_m);
    if (!g_frame_new) return false;
    g_frame_new = false;
    rgba.swap(g_frame);
    w = g_fw; h = g_fh;
    return true;
}

// the sound thread: the movie's sound added to [out] (48 kHz stereo)
void movie_audio(float* out, int frames) {
    std::lock_guard<std::mutex> lk(g_snd_m);
    size_t n = std::min<size_t>((size_t)frames * 2, g_snd.size());
    for (size_t i = 0; i < n; ++i) out[i] += g_snd[i];
    g_snd.erase(g_snd.begin(), g_snd.begin() + n);
}

}  // namespace ps3
