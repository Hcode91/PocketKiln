// PocketKiln runtime - DirectX Media's multimedia streams (amstream.dll: IAMMultiMediaStream), which games of 1998-2000
// play their .avi films with: the game opens a file, takes the picture stream's sample (a DirectDraw surface), and each
// Update waits for the next picture to be due and puts it there for the game to blit. The film is decoded by
// libkilnmovie.so (FFmpeg's decoders: Indeo, Cinepak and the like) when it is there; without it OpenFile fails, and games
// go on without their films. The filter graph (quartz.dll) can be made, for games that only look whether it exists.
// SPDX-License-Identifier: MIT
#include "rt_host.h"

#include <chrono>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <mutex>
#include <thread>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

// rt_ddraw.cpp
uint32_t ddraw_new_surface(int w, int h);
void ddraw_put_rgba(uint32_t surface, const uint8_t* rgba, int w, int h);
void com_addref_obj(uint32_t obj);   // rt_core.cpp
bool gui_film_poll();                // rt_gui.cpp
void key_inject(int vk, bool down);  // rt_tapmenu.cpp

namespace {

constexpr uint32_t E_FAIL_ = 0x80004005u, MS_E_NOSTREAM = 0x80040406u, MS_S_ENDOFSTREAM = 0x40003u;

struct Lib {
    void* (*open)(const char*, int*, int*, int*, int*) = nullptr;
    int (*next)(void*, uint8_t*, float*, int, int*) = nullptr;
    int (*rate)(void*) = nullptr;
    void (*close)(void*) = nullptr;
};
const Lib* lib() {
    static Lib l;
    static const bool ok = [] {
        void* h = dlopen("libkilnmovie.so", RTLD_NOW);
        if (!h) { log("films: libkilnmovie.so isn't there (%s)", dlerror()); return false; }
        l.open = (decltype(l.open))dlsym(h, "kiln_movie_open");
        l.next = (decltype(l.next))dlsym(h, "kiln_movie_next");
        l.rate = (decltype(l.rate))dlsym(h, "kiln_movie_rate");
        l.close = (decltype(l.close))dlsym(h, "kiln_movie_close");
        return l.open && l.next && l.rate && l.close;
    }();
    return ok ? &l : nullptr;
}

using Clock = std::chrono::steady_clock;
struct Film {   // one IAMMultiMediaStream; its stream and sample objects share it
    void* m = nullptr;
    int w = 0, h = 0, num = 15, den = 1, rate = 0;
    bool running = false, ended = false;
    Clock::time_point t0;
    int64_t shown = 0;                // pictures given so far
    uint32_t surface = 0;
    std::vector<uint8_t> rgba;
    std::vector<float> snd;
    int refs = 0;                     // guest objects that point here
};

// the film's sound (one film plays at a time), taken by the mixer at 44.1 kHz
std::mutex g_mu;
std::deque<float> g_snd;
int g_rate = 0;
double g_frac = 0;
Film* g_sound_of = nullptr;
void mix(float* lr, int frames) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_rate) return;
    double step = g_rate / 44100.0;
    for (int i = 0; i < frames && g_snd.size() >= 4; ++i) {
        float t = (float)g_frac;
        lr[2 * i] += g_snd[0] + (g_snd[2] - g_snd[0]) * t;
        lr[2 * i + 1] += g_snd[1] + (g_snd[3] - g_snd[1]) * t;
        for (g_frac += step; g_frac >= 1 && g_snd.size() >= 4; g_frac -= 1) { g_snd.pop_front(); g_snd.pop_front(); }
    }
}

ComClass g_ms{"IAMMultiMediaStream", {}}, g_st{"IDirectDrawMediaStream", {}}, g_sm{"IDirectDrawStreamSample", {}}, g_graph{"IGraphBuilder", {}};
Film* F(uint32_t o) { return (Film*)com_host(o); }

void film_close(Film* f) {
    { std::lock_guard<std::mutex> lk(g_mu); if (g_sound_of == f) { g_sound_of = nullptr; g_snd.clear(); g_rate = 0; } }
    if (f->m) { lib()->close(f->m); key_inject(0x1B, false); }
    f->m = nullptr;
}
uint32_t obj_for(ComClass& k, Film* f) { ++f->refs; return com_new(k, f); }
void Release(KCpu* c) {
    uint32_t o = A(0);
    if (com_refcount(o) == 1) {
        Film* f = F(o);
        if (f && --f->refs == 0) { film_close(f); delete f; }
        com_set_host(o, nullptr);
    }
    com_release(c);
}
void QueryInterface(KCpu* c) { wr32(A(2), A(0)); com_addref_obj(A(0)); ret(c, 3, 0); }

// decodes the next picture, and the sound up to it
bool step(Film* f) {
    if (f->ended || !f->m) return false;
    int n = 0;
    f->rgba.resize((size_t)f->w * f->h * 4);
    f->snd.resize(96000 * 2);
    bool got = lib()->next(f->m, f->rgba.data(), f->snd.data(), 96000, &n) != 0;
    if (n) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_sound_of == f) g_snd.insert(g_snd.end(), f->snd.begin(), f->snd.begin() + 2 * n);
    }
    if (got) ++f->shown; else f->ended = true;
    return got;
}

void MS_GetMediaStream(KCpu* c) {   // (this, purpose, out)
    Film* f = F(A(0));
    bool video = rd32(A(1)) == 0xA35FF56Au;   // MSPID_PrimaryVideo (…56B: PrimaryAudio)
    if (!video || !f->m) { wr32(A(2), 0); ret(c, 3, MS_E_NOSTREAM); return; }
    wr32(A(2), obj_for(g_st, f));
    ret(c, 3, 0);
}
void MS_OpenFile(KCpu* c) {   // (this, wide name, flags)
    Film* f = F(A(0));
    std::string win = gwstr_utf8(A(1)), path = host_path(win);
    const Lib* l = lib();
    film_close(f);
    if (l) f->m = l->open(path.c_str(), &f->w, &f->h, &f->num, &f->den);
    if (!f->m) { log("films: can't play %s", win.c_str()); ret(c, 3, E_FAIL_); return; }
    f->rate = l->rate(f->m);
    f->shown = 0; f->ended = false; f->running = false;
    log("films: %s, %dx%d, %.2f pictures a second, sound %d Hz", win.c_str(), f->w, f->h, (double)f->num / f->den, f->rate);
    ret(c, 3, 0);
}
void MS_SetState(KCpu* c) {   // (this, STREAMSTATE_STOP / RUN)
    Film* f = F(A(0));
    bool run = A(1) != 0;
    if (run && !f->running) {
        f->t0 = Clock::now() - std::chrono::microseconds(f->shown * 1000000 * f->den / f->num);
        static bool mixing = false;
        if (!mixing) { mixing = true; audio_add_source(mix); }
        std::lock_guard<std::mutex> lk(g_mu);
        g_sound_of = f; g_rate = f->rate; g_snd.clear(); g_frac = 0;
    } else if (!run) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_sound_of == f) { g_sound_of = nullptr; g_snd.clear(); g_rate = 0; }
    }
    f->running = run;
    ret(c, 2, 0);
}
void MS_GetState(KCpu* c) { if (A(1)) wr32(A(1), F(A(0))->running ? 1 : 0); ret(c, 2, 0); }
void put_time(uint32_t p, int64_t t) { if (p) { wr32(p, (uint32_t)t); wr32(p + 4, (uint32_t)(t >> 32)); } }
void MS_GetTime(KCpu* c) { Film* f = F(A(0)); put_time(A(1), f->shown * 10000000 * f->den / f->num); ret(c, 2, 0); }
void ST_GetTimePerFrame(KCpu* c) { Film* f = F(A(0)); put_time(A(1), (int64_t)10000000 * f->den / f->num); ret(c, 2, 0); }
void ST_CreateSample(KCpu* c) {   // (this, surface, rect, flags, out): with no surface it makes its own
    Film* f = F(A(0));
    f->surface = A(1) ? A(1) : ddraw_new_surface(f->w, f->h);
    wr32(A(4), obj_for(g_sm, f));
    ret(c, 5, 0);
}
void SM_GetSurface(KCpu* c) {   // (this, surface*, rect*)
    Film* f = F(A(0));
    if (A(1)) wr32(A(1), f->surface);
    if (A(2)) { wr32(A(2), 0); wr32(A(2) + 4, 0); wr32(A(2) + 8, (uint32_t)f->w); wr32(A(2) + 12, (uint32_t)f->h); }
    ret(c, 3, 0);
}
void SM_Update(KCpu* c) {   // (this, flags, event, function, its data)
    Film* f = F(A(0));
    if (!f->running) { ret(c, 5, 0x40001u); return; }   // MS_S_PENDING
    bool got = step(f);
    // pictures that are already late are passed over
    int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - f->t0).count();
    while (got && (f->shown) * 1000000 * f->den / f->num < now) got = step(f);
    if (!got) { ret(c, 5, MS_S_ENDOFSTREAM); return; }
    auto due = f->t0 + std::chrono::microseconds((f->shown - 1) * 1000000 * f->den / f->num);
    do {
        if (gui_film_poll()) key_inject(0x1B, true);   // a tap skips the film: Esc, held until the game closes it
        std::this_thread::sleep_until(std::min(due, Clock::now() + std::chrono::milliseconds(15)));
    } while (Clock::now() < due);
    ddraw_put_rgba(f->surface, f->rgba.data(), f->w, f->h);
    ret(c, 5, 0);
}

}  // namespace

// CoCreateInstance: true when [clsid] is one of these
bool amstream_create(uint32_t clsid, uint32_t out) {
    uint32_t d1 = rd32(clsid);
    if (d1 == 0x49C47CE5u) { wr32(out, obj_for(g_ms, new Film)); return true; }   // CLSID_AMMultiMediaStream
    if (d1 == 0xE436EBB3u) { wr32(out, com_new(g_graph, nullptr)); return true; }  // CLSID_FilterGraph
    return false;
}

void register_amstream() {
    std::vector<ComMethod> u = {{"QueryInterface", 3, QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, Release}};
    auto with = [&](std::initializer_list<ComMethod> l) { auto v = u; v.insert(v.end(), l); return v; };
    g_ms.methods = with({
        {"GetInformation", 3, nullptr}, {"GetMediaStream", 3, MS_GetMediaStream}, {"EnumMediaStreams", 3, nullptr, 1},
        {"GetState", 2, MS_GetState}, {"SetState", 2, MS_SetState}, {"GetTime", 2, MS_GetTime}, {"GetDuration", 2, nullptr, 1},
        {"Seek", 3, nullptr, E_FAIL_}, {"GetEndOfStreamEventHandle", 2, nullptr, E_FAIL_}, {"Initialize", 4, nullptr},
        {"GetFilterGraph", 2, nullptr, E_FAIL_}, {"GetFilter", 2, nullptr, E_FAIL_}, {"AddMediaStream", 5, nullptr},
        {"OpenFile", 3, MS_OpenFile}, {"OpenMoniker", 4, nullptr, E_FAIL_}, {"Render", 2, nullptr}});
    g_st.methods = with({
        {"GetMultiMediaStream", 2, nullptr, E_FAIL_}, {"GetInformation", 3, nullptr}, {"SetSameFormat", 3, nullptr},
        {"AllocateSample", 3, nullptr, E_FAIL_}, {"CreateSharedSample", 4, nullptr, E_FAIL_}, {"SendEndOfStream", 2, nullptr},
        {"GetFormat", 5, nullptr, E_FAIL_}, {"SetFormat", 3, nullptr}, {"GetDirectDraw", 2, nullptr, E_FAIL_}, {"SetDirectDraw", 2, nullptr},
        {"CreateSample", 5, ST_CreateSample}, {"GetTimePerFrame", 2, ST_GetTimePerFrame}});
    g_sm.methods = with({
        {"GetMediaStream", 2, nullptr, E_FAIL_}, {"GetSampleTimes", 4, nullptr}, {"SetSampleTimes", 3, nullptr}, {"Update", 5, SM_Update},
        {"CompletionStatus", 3, nullptr}, {"GetSurface", 3, SM_GetSurface}, {"SetRect", 2, nullptr}});
    g_graph.methods = {{"QueryInterface", 3, nullptr, 0x80004002u}, {"AddRef", 1, com_addref}, {"Release", 1, com_release}};
}

#undef A

}  // namespace krt
