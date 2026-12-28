// PocketKiln - the native half of its XNA (the C# half is kiln/xna): starts the .NET runtime (Mono, MIT licence, from
// Microsoft's packages) with the game, and gives the game's sprites, pad and sound to the platform layer.
// Mono's embedding functions are looked up by name, so nothing here needs its headers.
// SPDX-License-Identifier: MIT
#include "xna_host.h"

#include <GLES3/gl3.h>
#include <dirent.h>
#include <dlfcn.h>
#include <mspack.h>
#include <lzx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "platform.h"
#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace kxna {

static FILE* g_log = nullptr;
void log_set_file(const char* path) { g_log = std::fopen(path, "w"); }
void log(const char* fmt, ...) {
    char b[4096];
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "PocketKiln", b);
#else
    std::fprintf(stderr, "[xna] %s\n", b);
#endif
    if (g_log) { std::fprintf(g_log, "%s\n", b); std::fflush(g_log); }
}

namespace {
Options g_o;

// ---------------------------------------------------------------- Mono, by name
struct Mono {
    int (*monovm_initialize)(int, const char**, const char**);
    void* (*jit_init)(const char*);
    void (*signal_chaining)(int);
    void (*add_internal_call)(const char*, const void*);
    void* (*assembly_open)(void*, const char*);
    void* (*assembly_get_image)(void*);
    void* (*class_from_name)(void*, const char*, const char*);
    void* (*method_from_name)(void*, const char*, int);
    void* (*runtime_invoke)(void*, void*, void**, void**);
    void* (*object_unbox)(void*);
    char* (*string_to_utf8)(void*);
    void* (*string_new)(void*, const char*);
    void* (*domain_get)();
} m;

template <class F> bool get(void* lib, F& f, const char* name) {
    f = (F)dlsym(lib, name);
    if (!f) log("the .NET runtime has no %s", name);
    return f != nullptr;
}

std::string text(void* s) {
    if (!s) return "";
    char* c = m.string_to_utf8(s);
    std::string out = c ? c : "";
    return out;   // (Mono's copy is left: these are few and short)
}

// ---------------------------------------------------------------- the screen: the game draws into a picture of the size
// it asked for, shown as big as fits
GLuint g_fbo = 0, g_pic = 0, g_prog = 0, g_vbo = 0, g_ibo = 0, g_vao = 0;
GLint g_size = -1;
int g_w = 0, g_h = 0, g_frames = 0;
constexpr int BATCH = 2048;   // sprites in one draw

GLuint shader(GLenum kind, const char* src) {
    GLuint s = glCreateShader(kind);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char b[512]; glGetShaderInfoLog(s, sizeof b, nullptr, b); log("shader: %s", b); }
    return s;
}

int GlInit() {
    if (g_prog) return 1;
    int w = 1280, h = 720;
    kplat::display_size(&w, &h);
    if (!kplat::gl_init(w, h)) return 0;
    GLuint a = shader(GL_VERTEX_SHADER,
        "#version 300 es\nuniform vec2 size;\nlayout(location=0) in vec4 p;\nlayout(location=1) in vec4 c;\nout vec2 uv;\nout vec4 col;\n"
        "void main() { uv = p.zw; col = c; gl_Position = vec4(p.x / size.x * 2.0 - 1.0, 1.0 - p.y / size.y * 2.0, 0.0, 1.0); }\n");
    GLuint b = shader(GL_FRAGMENT_SHADER,
        "#version 300 es\nprecision highp float;\nuniform sampler2D t;\nin vec2 uv;\nin vec4 col;\nout vec4 o;\nvoid main() { o = texture(t, uv) * col; }\n");
    g_prog = glCreateProgram();
    glAttachShader(g_prog, a); glAttachShader(g_prog, b);
    glLinkProgram(g_prog);
    glDeleteShader(a); glDeleteShader(b);
    g_size = glGetUniformLocation(g_prog, "size");
    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    glGenBuffers(1, &g_vbo);
    glGenBuffers(1, &g_ibo);
    std::vector<uint16_t> ix(BATCH * 6);
    for (int i = 0; i < BATCH; ++i) { const int k[6] = {0, 1, 2, 2, 1, 3}; for (int j = 0; j < 6; ++j) ix[i * 6 + j] = (uint16_t)(i * 4 + k[j]); }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(ix.size() * 2), ix.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(GL_ARRAY_BUFFER, BATCH * 80, nullptr, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 20, (void*)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 20, (void*)16);
    log("screen %dx%d, %s", kplat::surface_width(), kplat::surface_height(), (const char*)glGetString(GL_RENDERER));
    return 1;
}

void BackBuffer(int w, int h) {
    w = std::clamp(w, 1, 4096); h = std::clamp(h, 1, 4096);
    if (w == g_w && h == g_h) return;
    if (!g_fbo) { glGenFramebuffers(1, &g_fbo); glGenTextures(1, &g_pic); }
    glBindTexture(GL_TEXTURE_2D, g_pic);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_pic, 0);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    g_w = w; g_h = h;
    log("the game's picture: %dx%d", w, h);
}

void Present() {
    if (!g_fbo) return;
    const int sw = kplat::surface_width(), sh = kplat::surface_height();
    int w = sw, h = sw * g_h / g_w;
    if (h > sh) { h = sh; w = sh * g_w / g_h; }
    const int x = (sw - w) / 2, y = (sh - h) / 2;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
    glBlitFramebuffer(0, 0, g_w, g_h, x, y, x + w, y + h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    kplat::on_frame(g_frames++);
    kplat::gl_swap();
    kplat::poll();   // (waits here while the app is in the background)
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, g_w, g_h);
    if (GLenum e = glGetError()) { static int n = 0; if (n++ < 5) log("GL error %#x", e); }
}

void Clear(float r, float g, float b, float a) { glClearColor(r, g, b, a); glClear(GL_COLOR_BUFFER_BIT); }

uint32_t TexCreate(uint8_t* rgba, int w, int h) {
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}
void TexDelete(uint32_t t) { GLuint g = t; glDeleteTextures(1, &g); }

void Quads(uint32_t tex, void* vertices, int quads, int blend) {
    glUseProgram(g_prog);
    glUniform2f(g_size, (float)g_w, (float)g_h);
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    if (blend) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, blend == 1 ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE); }
    else glDisable(GL_BLEND);
    const uint8_t* v = (const uint8_t*)vertices;
    for (int at = 0; at < quads; at += BATCH) {
        const int n = std::min(BATCH, quads - at);
        glBufferData(GL_ARRAY_BUFFER, n * 80, v + (size_t)at * 80, GL_STREAM_DRAW);
        glDrawElements(GL_TRIANGLES, n * 6, GL_UNSIGNED_SHORT, nullptr);
    }
}

// ---------------------------------------------------------------- pad and keys
int Pad(int* s) {
    kplat::Pad p = kplat::pad();
    s[0] = p.buttons; s[1] = p.lt; s[2] = p.rt; s[3] = p.lx; s[4] = p.ly; s[5] = p.rx; s[6] = p.ry;
    return 1;
}
int Key(int vk) { return kplat::key_down(vk) ? 1 : 0; }
int Quit() { return kplat::quit_requested() ? 1 : 0; }

// ---------------------------------------------------------------- sound: a mixer
constexpr int RATE = 48000;
struct Sound { std::vector<int16_t> s; int frames, channels, rate; };
struct Playing {
    std::shared_ptr<Sound> sound;
    double at = 0, step = 1;
    int loops = 0, from = 0, to = 0;
    float volume = 1;
    bool paused = false, on = false;
};
std::mutex g_mix;
std::vector<std::shared_ptr<Sound>> g_sounds{nullptr};
std::vector<Playing> g_voices;
std::vector<uint32_t> g_tickets;   // how often each voice has been used: an old handle doesn't touch what plays there now
std::atomic<bool> g_stop{false};
std::thread g_mixer;

void mix_thread() {
    constexpr int N = 480;
    std::vector<float> f(N * 2);
    std::vector<int16_t> out(N * 2);
    while (!g_stop) {
        if (kplat::paused() || kplat::audio_queued_frames() > RATE / 20) { std::this_thread::sleep_for(std::chrono::milliseconds(3)); continue; }
        std::fill(f.begin(), f.end(), 0.0f);
        {
            std::lock_guard<std::mutex> l(g_mix);
            for (auto& v : g_voices) {
                if (!v.on || v.paused) continue;
                const Sound& s = *v.sound;
                const int ch = s.channels;
                for (int i = 0; i < N; ++i) {
                    const int end = v.loops ? v.to : s.frames;
                    if (v.at >= end) {
                        if (!v.loops) { v.on = false; break; }
                        if (v.loops > 0) --v.loops;
                        v.at = v.from + (v.at - end);
                    }
                    const int k = (int)v.at;
                    const float t = (float)(v.at - k);
                    const int n = k + 1 < end ? k + 1 : v.loops ? v.from : k;
                    for (int c = 0; c < 2; ++c) {
                        const int o = ch == 2 ? c : 0;
                        f[i * 2 + c] += ((float)s.s[(size_t)k * ch + o] * (1 - t) + (float)s.s[(size_t)n * ch + o] * t) * v.volume;
                    }
                    v.at += v.step;
                }
                if (!v.on) v.sound.reset();
            }
        }
        for (int i = 0; i < N * 2; ++i) out[i] = (int16_t)std::clamp(f[i], -32768.0f, 32767.0f);
        kplat::audio_write(out.data(), N);
    }
}

int Wave(int16_t* samples, int frames, int channels, int rate) {
    if (frames <= 0 || channels < 1 || channels > 2 || rate <= 0) return -1;
    auto s = std::make_shared<Sound>();
    s->s.assign(samples, samples + (size_t)frames * channels);
    s->frames = frames; s->channels = channels; s->rate = rate;
    std::lock_guard<std::mutex> l(g_mix);
    g_sounds.push_back(s);
    return (int)g_sounds.size() - 1;
}

// The Xbox 360's XMA sounds: FFmpeg's decoder, in libkilnmovie.so with the movies'
int Xma(const uint8_t* data, int size, int channels, int rate, int16_t* to, int most) {
    static int (*decode)(const uint8_t*, int, int, int, int16_t*, int) = [] {
        void* h = dlopen("libkilnmovie.so", RTLD_NOW);
        void* f = h ? dlsym(h, "kiln_xma_decode") : nullptr;
        if (!f) log("the game's XMA sounds can't be played: %s", dlerror());
        return (int (*)(const uint8_t*, int, int, int, int16_t*, int))f;
    }();
    return decode ? decode(data, size, channels, rate, to, most) : -1;
}

int Voice(int wave, int loops, float volume, float pitch, int from, int count) {
    std::lock_guard<std::mutex> l(g_mix);
    if (wave <= 0 || wave >= (int)g_sounds.size()) return 0;
    if (!g_mixer.joinable()) { kplat::audio_init(RATE); g_mixer = std::thread(mix_thread); }
    size_t k = 0;
    while (k < g_voices.size() && g_voices[k].on) ++k;
    if (k == g_voices.size()) {
        if (k == 256) return 0;
        g_voices.emplace_back();
        g_tickets.push_back(0);
    }
    Playing& v = g_voices[k];
    v = Playing{};
    v.sound = g_sounds[(size_t)wave];
    v.step = (double)v.sound->rate / RATE * pitch;
    v.loops = loops;
    v.from = std::clamp(from, 0, v.sound->frames - 1);
    v.to = count > 0 ? std::min(v.from + count, v.sound->frames) : v.sound->frames;
    v.volume = volume;
    v.on = true;
    g_tickets[k] = (g_tickets[k] + 1) & 0x3FFFFF;
    return (int)(g_tickets[k] << 8 | k) + 1;
}
Playing* voice(int id) {
    const uint32_t k = (uint32_t)(id - 1) & 255, t = (uint32_t)(id - 1) >> 8;
    return id > 0 && k < g_voices.size() && g_tickets[k] == t && g_voices[k].on ? &g_voices[k] : nullptr;
}
void VoiceSet(int id, int what, float value) {
    std::lock_guard<std::mutex> l(g_mix);
    Playing* v = voice(id);
    if (!v) return;
    if (what == 0) v->paused = true;
    else if (what == 1) v->paused = false;
    else if (what == 2) { v->on = false; v->sound.reset(); }
    else if (what == 3) v->volume = value;
}
int VoicePlaying(int id) {
    std::lock_guard<std::mutex> l(g_mix);
    return voice(id) ? 1 : 0;
}

// ---------------------------------------------------------------- content files' compression (LZX), with libmspack
void no_message(struct mspack_file*, const char*, ...) {}
struct Mem { struct mspack_file base; uint8_t* p; size_t size, at; };
int Lzx(uint8_t* data, int size, uint8_t* to, int length) {
    struct mspack_system s = {};
    s.read = [](struct mspack_file* h, void* b, int n) { Mem* f = (Mem*)h; n = (int)std::min((size_t)n, f->size - f->at); std::memcpy(b, f->p + f->at, (size_t)n); f->at += (size_t)n; return n; };
    s.write = [](struct mspack_file* h, void* b, int n) { Mem* f = (Mem*)h; if ((size_t)n > f->size - f->at) return -1; std::memcpy(f->p + f->at, b, (size_t)n); f->at += (size_t)n; return n; };
    s.alloc = [](struct mspack_system*, size_t n) { return std::calloc(1, n); };
    s.free = [](void* p) { std::free(p); };
    s.copy = [](void* a, void* b, size_t n) { std::memcpy(b, a, n); };
    s.message = no_message;
    Mem in{{}, data, (size_t)size, 0}, out{{}, to, (size_t)length, 0};
    struct lzxd_stream* z = lzxd_init(&s, &in.base, &out.base, 16, 0, 4096, length, 0);
    if (!z) return 1;
    int err = lzxd_decompress(z, length);
    lzxd_free(z);
    return err || out.at != (size_t)length;
}

void* GameDir() { return m.string_new(m.domain_get(), g_o.game_dir.c_str()); }
void* SaveDir() { return m.string_new(m.domain_get(), g_o.save_dir.c_str()); }
int Trial() { return g_o.trial; }
void Log(void* s) { log("%s", text(s).c_str()); }

// ---------------------------------------------------------------- achievements: kept in the save folder as PC games' are
std::mutex g_ach_mu;
std::set<int> g_unlocked;
std::deque<int> g_new;   // for the app's pop-up

void read_unlocked() {
    if (FILE* f = std::fopen((g_o.save_dir + "/achievements.txt").c_str(), "r")) {
        char line[64];
        while (std::fgets(line, sizeof line, f)) { int i; if (std::sscanf(line, "%d", &i) == 1) g_unlocked.insert(i); }
        std::fclose(f);
    }
}
void* AchievementRule(int i) {
    return i >= 0 && i < (int)g_o.achievements.size() ? m.string_new(m.domain_get(), g_o.achievements[i].c_str()) : nullptr;
}
int Unlocked(int i) { return g_unlocked.count(i) != 0; }
void Unlock(int i) {
    if (!g_unlocked.insert(i).second) return;
    log("achievement unlocked: %d", i);
    if (FILE* f = std::fopen((g_o.save_dir + "/achievements.txt").c_str(), "a")) {
        std::fprintf(f, "%d %lld\n", i, (long long)std::time(nullptr));
        std::fclose(f);
    } else log("couldn't write achievements.txt");
    std::lock_guard<std::mutex> lk(g_ach_mu);
    g_new.push_back(i);
}
} // namespace

int run(const Options& o) {
    g_o = o;
    read_unlocked();
    void* lib = dlopen(o.runtime.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) { log("couldn't load the .NET runtime: %s", dlerror()); return 1; }
    bool ok = get(lib, m.monovm_initialize, "monovm_initialize") & get(lib, m.jit_init, "mono_jit_init") &
              get(lib, m.signal_chaining, "mono_set_signal_chaining") & get(lib, m.add_internal_call, "mono_add_internal_call") &
              get(lib, m.assembly_open, "mono_domain_assembly_open") & get(lib, m.assembly_get_image, "mono_assembly_get_image") &
              get(lib, m.class_from_name, "mono_class_from_name") & get(lib, m.method_from_name, "mono_class_get_method_from_name") &
              get(lib, m.runtime_invoke, "mono_runtime_invoke") & get(lib, m.object_unbox, "mono_object_unbox") &
              get(lib, m.string_to_utf8, "mono_string_to_utf8") & get(lib, m.string_new, "mono_string_new") & get(lib, m.domain_get, "mono_domain_get");
    if (!ok) return 1;

    // every library the game may use, by its path
    std::string all;
    if (DIR* d = opendir(o.libs.c_str())) {
        while (dirent* e = readdir(d)) {
            const size_t n = std::strlen(e->d_name);
            if (n > 4 && !std::strcmp(e->d_name + n - 4, ".dll")) { if (!all.empty()) all += ':'; all += o.libs + "/" + e->d_name; }
        }
        closedir(d);
    }
    if (all.empty()) { log("no .NET libraries in %s", o.libs.c_str()); return 1; }
    const std::string native = o.native + "/", app = o.game_dir;
    const char* keys[] = {"TRUSTED_PLATFORM_ASSEMBLIES", "APP_PATHS", "NATIVE_DLL_SEARCH_DIRECTORIES", "System.Globalization.Invariant", "RUNTIME_IDENTIFIER"};
    const char* values[] = {all.c_str(), app.c_str(), native.c_str(), "true",
#ifdef __ANDROID__
        "android-arm64"
#else
        "linux-x64"
#endif
    };
    m.monovm_initialize(5, keys, values);
    m.signal_chaining(1);   // crashes still reach PocketKiln's crash report
    if (!m.jit_init("PocketKiln")) { log("the .NET runtime didn't start"); return 1; }

    const struct { const char* name; const void* fn; } calls[] = {
        {"GameDir", (void*)GameDir}, {"SaveDir", (void*)SaveDir}, {"Trial", (void*)Trial}, {"Log", (void*)Log}, {"GlInit", (void*)GlInit},
        {"BackBuffer", (void*)BackBuffer}, {"Present", (void*)Present}, {"Quit", (void*)Quit}, {"Clear", (void*)Clear}, {"TexCreate", (void*)TexCreate},
        {"TexDelete", (void*)TexDelete}, {"Quads", (void*)Quads}, {"Pad", (void*)Pad}, {"Key", (void*)Key}, {"Lzx", (void*)Lzx}, {"Wave", (void*)Wave}, {"Xma", (void*)Xma},
        {"Voice", (void*)Voice}, {"VoiceSet", (void*)VoiceSet}, {"VoicePlaying", (void*)VoicePlaying},
        {"AchievementRule", (void*)AchievementRule}, {"Unlocked", (void*)Unlocked}, {"Unlock", (void*)Unlock},
    };
    for (auto& c : calls) m.add_internal_call((std::string("Microsoft.Xna.Framework.Host::") + c.name).c_str(), c.fn);

    const std::string xna = o.libs + "/Microsoft.Xna.Framework.dll";
    void* a = m.assembly_open(m.domain_get(), xna.c_str());
    void* host = a ? m.class_from_name(m.assembly_get_image(a), "Microsoft.Xna.Framework", "Host") : nullptr;
    void* start = host ? m.method_from_name(host, "Start", 1) : nullptr;
    if (!start) { log("PocketKiln's XNA library is missing: %s", xna.c_str()); return 1; }
    log("starting %s%s", o.exe.substr(o.exe.rfind('/') + 1).c_str(), o.trial ? " (trial)" : "");
    void* args[] = {m.string_new(m.domain_get(), o.exe.c_str())};
    void* thrown = nullptr;
    void* result = m.runtime_invoke(start, nullptr, args, &thrown);
    const int rc = thrown || !result ? 1 : *(int*)m.object_unbox(result);
    g_stop = true;
    if (g_mixer.joinable()) g_mixer.join();
    log("the game ended (%d)", rc);
    return rc;
}

int poll_achievement() {
    std::lock_guard<std::mutex> lk(g_ach_mu);
    if (g_new.empty()) return -1;
    const int i = g_new.front();
    g_new.pop_front();
    return i;
}

} // namespace kxna
