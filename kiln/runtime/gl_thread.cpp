// PocketKiln runtime - the drawing thread's command lists (see gl_thread.h)
// SPDX-License-Identifier: MIT
#include "gl_thread.h"

#include "rt_host.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace kgt {

bool g_on = false;
thread_local bool t_direct = false;
thread_local int t_copies = 0;

namespace {

// A list of commands: chunks of memory filled one after another; a command never spans two chunks.
constexpr size_t k_chunk = 1 << 20;
struct Chunk { uint8_t* mem; size_t cap, used; };
struct List {
    std::vector<Chunk> chunks;
    size_t cur = 0;   // the chunk being filled
    bool frame_end = false;
    size_t bytes() const { size_t n = 0; for (size_t i = 0; i <= cur && i < chunks.size(); ++i) n += chunks[i].used; return n; }
};

std::mutex g_mu;
std::condition_variable g_cv;          // the drawing thread: a list arrived; the game thread: a frame finished
std::deque<List*> g_queue;             // lists to play, in order
std::vector<List*> g_free;             // played lists, to fill again
std::atomic<int> g_frames_queued{0};   // frames handed over and not yet played to their end
List* g_rec = nullptr;                 // the list being recorded (game thread only)
GLint g_unpack = 4;
std::atomic<uint64_t> g_played_cmds{0}, g_play_ns{0};

List* new_list() {
    List* l;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_free.empty()) { l = g_free.back(); g_free.pop_back(); }
        else l = new List();
    }
    for (auto& c : l->chunks) c.used = 0;
    l->cur = 0;
    l->frame_end = false;
    return l;
}

void play(List* l) {
    auto t0 = std::chrono::steady_clock::now();
    uint64_t n = 0;
    for (size_t i = 0; i <= l->cur && i < l->chunks.size(); ++i) {
        Chunk& c = l->chunks[i];
        for (size_t at = 0; at < c.used;) {
            Cmd* cmd = (Cmd*)(c.mem + at);
            void* body = c.mem + at + sizeof(Cmd);
            cmd->run(body);
            cmd->kill(body);
            at += cmd->size;
            ++n;
        }
    }
    // only now, with the whole list played: a copy can be read by a command in the next chunk (a big upload's data fills
    // a chunk of its own, and its command follows in a new one), so no chunk is freed or reused before the end
    for (size_t i = 0; i <= l->cur && i < l->chunks.size(); ++i) {
        Chunk& c = l->chunks[i];
        // a big chunk made for one large copy goes back to the normal size
        if (c.cap > k_chunk) { free(c.mem); c.mem = (uint8_t*)malloc(k_chunk); c.cap = k_chunk; }
        c.used = 0;
    }
    g_played_cmds += n;
    g_play_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

void thread_main(bool (*acquire)(), std::atomic<int>* ready) {
    t_direct = true;
    bool ok = acquire();
    ready->store(ok ? 1 : 2);
    if (!ok) return;
    for (;;) {
        List* l;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return !g_queue.empty(); });
            l = g_queue.front();
            g_queue.pop_front();
        }
        play(l);
        bool fe = l->frame_end;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_free.push_back(l);
        }
        if (fe) g_frames_queued.fetch_sub(1);
        g_cv.notify_all();
    }
}

// pooled names
std::vector<GLuint> g_pool[6];

} // namespace

void* alloc(uint32_t bytes) {
    if (!g_rec) g_rec = new_list();
    List* l = g_rec;
    if (l->chunks.empty()) l->chunks.push_back({(uint8_t*)malloc(k_chunk), k_chunk, 0});
    Chunk* c = &l->chunks[l->cur];
    if (c->used + bytes > c->cap) {
        ++l->cur;
        if (l->cur >= l->chunks.size()) l->chunks.push_back({nullptr, 0, 0});
        c = &l->chunks[l->cur];
        size_t need = std::max(k_chunk, (size_t)bytes);
        if (c->cap < need) { free(c->mem); c->mem = (uint8_t*)malloc(need); c->cap = need; }
        c->used = 0;
    }
    void* p = c->mem + c->used;
    c->used += bytes;
    return p;
}

// A long list is handed over as it grows, so the drawing thread starts on it while the game goes on. Only between
// commands: never between a copy (kgt::copy) and the command that reads it, which must be played from the same list
// (a list is reused as soon as it has been played).
void split_if_long() {
    if (g_rec && g_rec->bytes() >= (4u << 20)) submit(false);
}

void submit(bool frame_end) {
    List* l = g_rec;
    if (!l) { if (!frame_end) return; l = new_list(); }
    g_rec = nullptr;
    l->frame_end = frame_end;
    if (frame_end) g_frames_queued.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_queue.push_back(l);
    }
    g_cv.notify_all();
    if (frame_end) {   // one frame ahead at most: wait until the frame before this one has been played
        std::unique_lock<std::mutex> lk(g_mu);
        g_cv.wait(lk, [] { return g_frames_queued.load() <= 1; });
    }
}

void wait_done(std::atomic<bool>& done) {
    std::unique_lock<std::mutex> lk(g_mu);
    g_cv.wait(lk, [&] { return done.load(std::memory_order_acquire); });
}

bool start(bool (*release)(), bool (*acquire)()) {
    if (g_on) return true;
    release();
    static std::atomic<int> ready{0};
    std::thread(thread_main, acquire, &ready).detach();
    while (!ready.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (ready.load() != 1) {   // the drawing thread couldn't take the context: everything stays on the game thread
        acquire();
        krt::log("drawing thread: couldn't move the GL context to it; drawing stays on the game thread");
        return false;
    }
    g_on = true;
    krt::log("drawing thread: on (GL calls are recorded on the game thread and played on their own thread)");
    return true;
}

void log_stats() {
    static auto last = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(now - last).count();
    if (secs < 5) return;
    last = now;
    krt::log("drawing thread: busy %.0f%% of the time, %.0f GL calls a second", 100.0 * (double)g_play_ns.exchange(0) * 1e-9 / secs,
             (double)g_played_cmds.exchange(0) / secs);
}

GLint unpack_alignment() { return g_unpack; }
void set_unpack_alignment(GLint a) { g_unpack = a; }

GLuint pooled_name(int kind) {
    auto& p = g_pool[kind];
    if (p.empty()) {
        GLuint names[128];
        sync([&] {
            switch (kind) {
            case 0: ::glGenTextures(128, names); break;
            case 1: ::glGenBuffers(128, names); break;
            case 2: ::glGenFramebuffers(128, names); break;
            case 3: ::glGenRenderbuffers(128, names); break;
            case 4: ::glGenSamplers(128, names); break;
            default: ::glGenVertexArrays(128, names); break;
            }
        });
        for (int i = 127; i >= 0; --i) p.push_back(names[i]);
    }
    GLuint n = p.back();
    p.pop_back();
    return n;
}

} // namespace kgt
