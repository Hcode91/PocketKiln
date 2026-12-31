// PocketKiln - runs a 32-bit Unity Android game (see unity_game.h): loads its libraries, then does what Unity's Java
// classes do: start-up, frames, input, sound, saved preferences and the questions the engine asks Android.
#include "unity_game.h"

#include "unity_shims.h"

#include <cerrno>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace po {

namespace {
const char *kPlayer = "com/unity3d/player/UnityPlayer";
uint32_t fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
uint32_t le32(const std::vector<uint8_t> &d, size_t o) { uint32_t v = 0; if (o + 4 <= d.size()) std::memcpy(&v, &d[o], 4); return v; }

// The classes defined in a DEX file, as "com/foo/Bar".
void dex_classes(const std::vector<uint8_t> &d, std::set<std::string> &out, std::map<std::string, std::string> &supers) {
    if (d.size() < 0x70 || std::memcmp(d.data(), "dex\n", 4)) return;
    uint32_t strings = le32(d, 0x3c), types = le32(d, 0x44), n = le32(d, 0x60), defs = le32(d, 0x64);
    auto type = [&](uint32_t t) {
        uint32_t s = le32(d, strings + 4 * le32(d, types + 4 * t));
        while (s < d.size() && (d[s] & 0x80)) s++;
        std::string r;
        for (s++; s < d.size() && d[s]; s++) r += static_cast<char>(d[s]);
        return r.size() > 2 && r[0] == 'L' ? r.substr(1, r.size() - 2) : r;
    };
    for (uint32_t i = 0; i < n; i++) {
        std::string c = type(le32(d, defs + 32 * i));
        uint32_t sup = le32(d, defs + 32 * i + 8);
        out.insert(c);
        if (sup != 0xffffffff) supers[c] = type(sup);
    }
}

std::string escape(const std::string &s) {
    std::string r;
    char b[4];
    for (unsigned char c : s) {
        if (c > 32 && c != '%' && c != 127) r += static_cast<char>(c);
        else { std::snprintf(b, sizeof b, "%%%02x", c); r += b; }
    }
    return r;
}
std::string unescape(const std::string &s) {
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) { r += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)); i += 2; }
        else r += s[i];
    }
    return r;
}
}  // namespace

UnityGame::UnityGame(std::string apk, std::string data_dir) : apk_path_(std::move(apk)), dir_(std::move(data_dir)) {}
UnityGame::~UnityGame() { close(); }

std::string UnityGame::map_path(const std::string &p) {
    if (p.rfind("/proc/", 0) == 0) {
        std::string f = dir_ + "/proc/" + p.substr(p.find_last_of('/') + 1);
        // Never the real ones: they describe the 64-bit process, not the game's memory.
        return f;
    }
    return p;
}

void UnityGame::write_proc_files() {
    ::mkdir((dir_ + "/proc").c_str(), 0755);
    std::ofstream(dir_ + "/proc/cpuinfo") <<
        "Processor\t: ARMv7 Processor rev 2 (v7l)\nprocessor\t: 0\nBogoMIPS\t: 38.40\n\nprocessor\t: 1\nBogoMIPS\t: 38.40\n\n"
        "processor\t: 2\nBogoMIPS\t: 38.40\n\nprocessor\t: 3\nBogoMIPS\t: 38.40\n\n"
        "Features\t: swp half thumb fastmult vfp edsp neon vfpv3 tls vfpv4\nCPU implementer\t: 0x51\nCPU architecture: 7\n"
        "CPU variant\t: 0x1\nCPU part\t: 0x06f\nCPU revision\t: 2\n\nHardware\t: Android\n";
    std::ofstream(dir_ + "/proc/meminfo") << "MemTotal:        2097152 kB\nMemFree:         1048576 kB\nBuffers:           16384 kB\nCached:           262144 kB\n";
    std::ofstream(dir_ + "/proc/stat") << "cpu  1 0 1 1 0 0 0 0 0 0\ncpu0 1 0 1 1 0 0 0 0 0 0\ncpu1 1 0 1 1 0 0 0 0 0 0\ncpu2 1 0 1 1 0 0 0 0 0 0\ncpu3 1 0 1 1 0 0 0 0 0 0\nintr 0\n";
    std::ofstream maps(dir_ + "/proc/maps");
    char line[256];
    for (const Module &m : rt.modules) {
        uint32_t text = (m.text_size + 0xfff) & ~0xfffu;
        std::snprintf(line, sizeof line, "%08x-%08x r-xp 00000000 b3:17 1000       /data/app-lib/%s/%s\n", m.base, m.base + text, package.c_str(), m.name.c_str());
        maps << line;
        std::snprintf(line, sizeof line, "%08x-%08x rw-p %08x b3:17 1000       /data/app-lib/%s/%s\n", m.base + text, m.base + ((m.size + 0xfff) & ~0xfffu), text, package.c_str(), m.name.c_str());
        maps << line;
    }
}

// ---- libraries

void UnityGame::run_constructors(size_t from, Cpu &c) {
    for (size_t i = from; i < rt.modules.size(); i++) {
        std::vector<gaddr> init = rt.modules[i].init_array;
        for (gaddr f : init) {
            c.call(f);
            if (rt.stop_reason != StopReason::None) return;
        }
    }
}

uint32_t UnityGame::open_library(const std::string &path, Cpu &c) {
    std::string n = path.substr(path.find_last_of('/') + 1);
    if (n.size() < 3 || n.substr(n.size() - 3) != ".so") n += ".so";
    if (n.rfind("lib", 0) != 0) n = "lib" + n;
    auto it = libs_.find(n);
    if (it != libs_.end()) return it->second;
    // Unity 4.2 and older: the libraries in lib/ only load the real ones from assets/libs/.
    for (const char *dir : {"assets/libs/armeabi-v7a/", "lib/armeabi-v7a/", "assets/libs/armeabi/", "lib/armeabi/"}) {
        if (!apk_->has(dir + n)) continue;
        size_t from = rt.modules.size();
        Module &m = rt.load(n, apk_->read(dir + n));
        libs_[n] = 0x7F000000 + static_cast<uint32_t>(from) + 1;
        rt.log("loaded %s at 0x%08x", n.c_str(), m.base);
        write_proc_files();
        run_constructors(from, c);
        return libs_[n];
    }
    return 0;
}

void UnityGame::install_libdl() {
    static const std::set<std::string> system = {"libc.so", "libm.so", "libdl.so", "liblog.so", "libandroid.so", "libEGL.so", "libGLESv2.so", "libstdc++.so", "libz.so"};
    constexpr uint32_t kSystem = 0x7E000000;
    rt.def("dlopen", [this](Cpu &c) {
        if (!c.arg(0)) { c.ret(kSystem); return; }
        std::string p = rt.read_string(c.arg(0)), n = p.substr(p.find_last_of('/') + 1);
        uint32_t h = system.count(n) ? kSystem : open_library(p, c);
        if (!h && rt.trace_calls) rt.log("dlopen(%s): not there", p.c_str());
        c.ret(h);
    });
    rt.def("dlsym", [this](Cpu &c) {
        uint32_t h = c.arg(0);
        std::string n = rt.read_string(c.arg(1));
        uint32_t idx = h - 0x7F000001;
        gaddr a = idx < rt.modules.size() ? rt.modules[idx].find(n) : rt.symbol(n);
        if (!a && idx >= rt.modules.size() && rt.thunks.has(n) && rt.host_fn(n)) a = rt.thunks.function(n, true);
        if (!a && rt.trace_calls) rt.log("dlsym(%s): not there", n.c_str());
        c.ret(a);
    });
    rt.def("dladdr", [](Cpu &c) { c.ret(0); });
}

// ---- preferences: Unity's PlayerPrefs are Android SharedPreferences

void UnityGame::prefs_load() {
    std::ifstream f(dir_ + "/prefs.txt");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream s(line);
        std::string t, k, v;
        s >> t >> k >> v;
        if (t.size() == 1 && !k.empty()) prefs_[unescape(k)] = {t[0], unescape(v)};
    }
}
void UnityGame::prefs_save() {
    std::string tmp = dir_ + "/prefs.txt.new";
    {
        std::ofstream f(tmp, std::ios::trunc);
        for (auto &p : prefs_) f << p.second.type << ' ' << escape(p.first) << ' ' << escape(p.second.value) << '\n';
        if (!f.good()) { rt.log("could not write the game's preferences"); return; }
    }
    ::rename(tmp.c_str(), (dir_ + "/prefs.txt").c_str());
}

// ---- start-up

bool UnityGame::boot() {
    ::mkdir(dir_.c_str(), 0755);
    for (const char *d : {"/files", "/cache"}) ::mkdir((dir_ + d).c_str(), 0755);
    try {
        apk_ = std::make_unique<Apk>(apk_path_);
    } catch (const std::exception &e) {
        rt.stop(StopReason::Exit, std::string("can't read the game: ") + e.what());
        return false;
    }
    rt.precise_faults = true;
    rt.set_heap_end(0xC0000000);
    rt.map_path = [this](const std::string &p) { return map_path(p); };
    register_libc(rt);
    register_stdio(rt);
    register_misc(rt);
    register_unity_threads(rt);
    register_unity_shims(rt, {{"ro.build.version.sdk", std::to_string(platform.sdk)}, {"ro.product.model", platform.model},
                              {"ro.product.manufacturer", platform.manufacturer}, {"ro.product.brand", platform.manufacturer},
                              {"ro.product.cpu.abi", "armeabi-v7a"}, {"ro.hardware", "android"}});
    register_unity_egl(rt, egl);
    if (gl_setup) gl_setup(rt);
    install_libdl();

    main_ = std::make_unique<GuestThread>(rt, "UnityMain", 8 << 20, true);
    Cpu &c = main_->cpu();
    java_ = std::make_unique<JavaWorld>(rt);
    prefs_load();
    install_java();
    return start();
}

bool UnityGame::start() {
    Cpu &c = main_->cpu();
    rt.on_game_log = [this](const std::string &, const std::string &text) {
        // Games built with a "log" achievement platform instead of a store's say what they unlock (Back to Bed):
        // "Grant achievement: Name (id)", "Increase Achievement Progress for Name (id) by 10".
        size_t at = text.find("[Log Achievements] ");
        if (at == std::string::npos) { if (text.rfind("Show Achievements UI", 0) == 0 && platform.show_achievements) platform.show_achievements(); return; }
        size_t open = text.find('(', at), close = text.find(')', open == std::string::npos ? at : open);
        if (open == std::string::npos || close == std::string::npos) return;
        std::string id = text.substr(open + 1, close - open - 1), rest = text.substr(close + 1);
        if (text.compare(at + 19, 6, "Grant ") == 0) { achievement(id, 100, true); return; }
        size_t by = rest.find("by ");
        if (by == std::string::npos) return;
        std::string v = rest.substr(by + 3);
        for (char &ch : v) if (ch == ',') ch = '.';
        achievement(id, std::strtof(v.c_str(), nullptr), text.compare(at + 19, 4, "Set ") == 0);
    };
    try {
        for (const char *lib : {"libmain.so", "libmono.so", "libunity.so"})
            if (!open_library(lib, c)) {
                if (!std::strcmp(lib, "libmain.so")) continue;  // Unity 3 has none
 rt.stop(StopReason::Exit, std::string("this game has no 32-bit ") + lib); return false; }
    } catch (const std::exception &e) {
        rt.stop(StopReason::Exit, std::string("can't load the game's engine: ") + e.what());
        return false;
    }
    if (rt.stop_reason != StopReason::None) return false;

    bool loader = libs_.count("libmain.so");
    gaddr onload = (loader ? rt.modules[0] : rt.modules[libs_["libunity.so"] - 0x7F000001]).find("JNI_OnLoad");
    if (onload) c.call(onload, {java_->vm(), 0});
    auto str = [this](const std::string &s) { return java_->local(java_->string(s)); };
    uint64_t ok = !loader || java_->call_native(c, "com/unity3d/player/NativeLoader", "load", nullptr, {str("/data/app-lib/" + package)});
    if (!(ok & 0xff)) { rt.stop(StopReason::Exit, "Unity's loader refused to start"); return false; }

    player_ = java_->instance(kPlayer);
    java_->static_obj["UnityPlayer.currentActivity"] = activity_;
    old_ = !java_->has_native("com/unity3d/player/UnityPlayer", "nativeInjectEvent");
    if (old_) return start_old();
    native("nativeForwardEventsToDalvik", {0});
    native("nativeFile", {str(apk_path_)});
    native("initJni", {java_->local(activity_)});
    native("nativeInitWWW", {java_->local(java_->klass("com/unity3d/player/WWW"))});
    native("nativeSetDefaultDisplay", {0});
    return rt.stop_reason == StopReason::None;
}

void UnityGame::surface(bool available, int width, int height) {
    if (old_) { surface_old(available, width, height); return; }
    if (!available) {
        if (surface_ok_) native("nativeRecreateGfxState", {0});
        surface_ok_ = false;
        return;
    }
    egl.width = width;
    egl.height = height;
    surface_ref_ = java_->instance("android/view/Surface");
    native("nativeRecreateGfxState", {java_->local(surface_ref_)});
    resize(width, height);
    native("nativeSetTouchDeltaY", {fbits(0)});
    surface_ok_ = true;
}

void UnityGame::resize(int width, int height) {
    egl.width = width;
    egl.height = height;
    uint32_t w = static_cast<uint32_t>(width), h = static_cast<uint32_t>(height);
    native("nativeResize", {w, h, view_w_ ? static_cast<uint32_t>(view_w_) : w, view_h_ ? static_cast<uint32_t>(view_h_) : h});
}

void UnityGame::resume() {
    if (running_ || video_) return;  // after a video, video_finished resumes
    if (old_ && old_loaded_ < 2) { running_ = true; return; }  // frame_old does the rest once the game is loaded
    native("nativeResume");
    native("nativeFocusChanged", {1});
    audio_start();
    running_ = true;
}
void UnityGame::pause() {
    if (!running_) return;
    if (old_ && old_loaded_ < 2) { running_ = false; return; }
    native("nativeFocusChanged", {0});
    if (native("nativePause") & 0xff) quit_ = true;
    audio_stop();
    prefs_save();
    running_ = false;
}

void UnityGame::run_queue() {
    std::deque<std::function<void()>> q;
    { std::lock_guard<std::mutex> lk(mx_); q.swap(queue_); }
    for (auto &f : q) {
        if (rt.stop_reason != StopReason::None) return;
        f();
    }
}

bool UnityGame::frame() {
    run_queue();
    if (quit_ || rt.stop_reason != StopReason::None) return false;
    if (!running_ || !surface_ok_ || video_) return true;
    if (old_ && (!frame_old() || old_loaded_ < 2)) return !quit_ && rt.stop_reason == StopReason::None;
    if (!old_ && !(native("nativeRender") & 0xff)) quit_ = true;
    if (platform.scene && !quit_ && rt.stop_reason == StopReason::None && ++frames_ % 8 == 0) {
        int s = loaded_scene();
        if (s != scene_) { scene_ = s; platform.scene(s); }
    }
    return !quit_ && rt.stop_reason == StopReason::None;
}

// Asks the game's own Mono which scene is loaded: UnityEngine.Application.loadedLevel.
int UnityGame::loaded_scene() {
    if (scene_method_ == 1) return -1;
    auto fn = [this](const char *name) -> gaddr {
        for (Module &m : rt.modules) if (gaddr a = m.find(name)) return a;
        return 0;
    };
    Cpu &cpu = main_->cpu();
    if (!scene_method_) {
        scene_method_ = 1;  // not there
        gaddr loaded = fn("mono_image_loaded"), cls = fn("mono_class_from_name"), method = fn("mono_class_get_method_from_name");
        mono_invoke_ = fn("mono_runtime_invoke");
        mono_unbox_ = fn("mono_object_unbox");
        if (!loaded || !cls || !method || !mono_invoke_ || !mono_unbox_) return -1;
        auto str = [this](const char *s) {
            uint32_t n = static_cast<uint32_t>(std::strlen(s)) + 1;
            gaddr p = rt.malloc(n);
            std::memcpy(rt.mem.ptr<char>(p), s, n);
            return p;
        };
        gaddr image = static_cast<gaddr>(cpu.call(loaded, {str("UnityEngine")}));
        gaddr app = image ? static_cast<gaddr>(cpu.call(cls, {image, str("UnityEngine"), str("Application")})) : 0;
        gaddr m = app ? static_cast<gaddr>(cpu.call(method, {app, str("get_loadedLevel"), 0})) : 0;
        if (!m) { rt.log("the game doesn't tell which scene it's in"); return -1; }
        scene_method_ = m;
    }
    gaddr boxed = static_cast<gaddr>(cpu.call(mono_invoke_, {scene_method_, 0, 0, 0}));
    gaddr v = boxed ? static_cast<gaddr>(cpu.call(mono_unbox_, {boxed})) : 0;
    return v ? static_cast<int>(rt.mem.read32(v)) : -1;
}

void UnityGame::close() {
    if (!main_) return;
    audio_stop();
    if (rt.stop_reason == StopReason::None) {
        if (running_) native("nativePause");
        prefs_save();
        rt.stop(StopReason::Finished, "closed");
    }
}

// ---- sound: org.fmod.FMODAudioDevice

void UnityGame::audio_start() {
    if (audio_run_ || !platform.audio_open) return;
    java_->call_native(main_->cpu(), "org/fmod/FMODAudioDevice", "fmodInitJni", fmod_, {});
    audio_run_ = true;
    audio_ = std::thread([this] { audio_main(); });
}
void UnityGame::audio_stop() {
    audio_run_ = false;
    if (audio_.joinable()) audio_.join();
}
void UnityGame::audio_main() {
    GuestThread self(rt, "FMODAudioDevice", 512 << 10);
    const char *cls = "org/fmod/FMODAudioDevice";
    auto info = [&](uint32_t what) { return static_cast<int32_t>(java_->call_native(self.cpu(), cls, "fmodGetInfo", fmod_, {what})); };
    bool open = false;
    JRef buf;
    int frames = 0;
    while (audio_run_ && rt.stop_reason == StopReason::None) {
        int rate = info(0);
        if (rate <= 0) { usleep(10000); continue; }
        if (!open) {
            frames = info(1);
            open = platform.audio_open(rate, frames);
            if (!open) { rt.log("sound: could not be opened at %d Hz", rate); break; }
            rt.log("sound: %d Hz, blocks of %d", rate, frames);
            buf = java_->buffer(static_cast<uint32_t>(frames) * 4);
        }
        if (info(3) != 1) { usleep(5000); continue; }
        java_->call_native(self.cpu(), cls, "fmodProcess", fmod_, {java_->local(buf)});
        platform.audio_write(rt.mem.ptr<const int16_t>(buf->data), frames);
    }
    if (open && platform.audio_close) platform.audio_close();
}

// ---- input

void UnityGame::inject(const JRef &e) { native("nativeInjectEvent", {java_->local(e)}); }

void UnityGame::touch(int action, int index, const std::vector<Touch> &pts, int64_t t) {
    post([=, this] {
        if (old_) { if (old_loaded_ == 2) touch_old(action, index, pts, t); return; }
        JRef e = java_->instance("android/view/MotionEvent");
        e->num["action"] = static_cast<uint64_t>(action | index << 8);
        e->num["source"] = 0x1002;
        e->num["time"] = static_cast<uint64_t>(t);
        e->num["count"] = pts.size();
        for (size_t i = 0; i < pts.size(); i++) {
            std::string k = std::to_string(i);
            e->num["id" + k] = static_cast<uint64_t>(pts[i].id);
            e->num["0," + k] = fbits(pts[i].x);
            e->num["1," + k] = fbits(pts[i].y);
            e->num["2," + k] = fbits(pts[i].pressure);
        }
        inject(e);
    });
}
void UnityGame::key(int device, int action, int code, int unicode, int repeat, int64_t t) {
    post([=, this] {
        if (old_) { if (old_loaded_ == 2) key_old(device, action, code, unicode); return; }
        JRef e = java_->instance("android/view/KeyEvent");
        e->num["action"] = static_cast<uint64_t>(action);
        e->num["source"] = device ? 0x501 : 0x101;
        e->num["device"] = static_cast<uint64_t>(device);
        e->num["code"] = static_cast<uint64_t>(code);
        e->num["unicode"] = static_cast<uint64_t>(unicode);
        e->num["repeat"] = static_cast<uint64_t>(repeat);
        e->num["time"] = static_cast<uint64_t>(t);
        inject(e);
    });
}
void UnityGame::joystick(int device, const std::vector<std::pair<int, float>> &axes, int64_t t) {
    post([=, this] {
        if (old_) { if (old_loaded_ == 2) joystick_old(device, axes); return; }
        JRef e = java_->instance("android/view/MotionEvent");
        e->num["action"] = 2;
        e->num["source"] = 0x01000010;
        e->num["device"] = static_cast<uint64_t>(device);
        e->num["time"] = static_cast<uint64_t>(t);
        e->num["count"] = 1;
        for (auto &a : axes) e->num[std::to_string(a.first) + ",0"] = fbits(a.second);
        inject(e);
    });
}
void UnityGame::pads(const std::vector<UnityPad> &p) { std::lock_guard<std::mutex> lk(mx_); pads_ = p; }
void UnityGame::text_input(const std::string &text, bool done, bool canceled) {
    post([=, this] {
        if (canceled) native("nativeSetInputCanceled", {1});
        else native("nativeSetInputString", {java_->local(java_->string(text))});
        if (done || canceled) native("nativeSoftInputClosed");
    });
}
void UnityGame::video_finished() {
    post([this] {
        video_ = false;
        native("nativeResume");
        native("nativeFocusChanged", {1});
        audio_start();
        running_ = true;
    });
}

JRef UnityGame::device_ref(int id) {
    std::lock_guard<std::mutex> lk(mx_);
    for (auto &p : pads_) if (p.id == id) { JRef d = java_->instance("android/view/InputDevice"); d->num["id"] = static_cast<uint64_t>(id); return d; }
    return nullptr;
}

JRef UnityGame::list(std::vector<JRef> items) {
    JRef l = java_->instance("java/util/ArrayList");
    l->items = std::move(items);
    return l;
}

// ---- the questions Unity asks

void UnityGame::install_audio_track() {
    JavaWorld &j = *java_;
    j.known_classes.insert("android/media/AudioTrack");
    auto num = [](uint64_t v) { return [v](JCall &) -> uint64_t { return v; }; };
    j.on("AudioTrack.getMinBufferSize", num(8192));
    j.on("AudioTrack.<init>", [](JCall &c) -> uint64_t {
        c.self->num["rate"] = static_cast<uint64_t>(c.i(1));
        c.self->num["channels"] = c.i(2) == 4 || c.i(2) == 2 ? 1 : 2;
        c.self->num["bytes"] = c.i(3) == 3 ? 1 : 2;
        return 0;
    });
    j.on("AudioTrack.getState", num(1));
    j.on("AudioTrack.play", [this](JCall &c) -> uint64_t {
        int rate = static_cast<int>(c.self->num["rate"]);
        rt.log("sound: %d Hz, %d channels", rate, static_cast<int>(c.self->num["channels"]));
        c.self->num["open"] = platform.audio_open && platform.audio_open(rate, 1024);
        return 0;
    });
    j.on("AudioTrack.write", [this](JCall &c) -> uint64_t {
        int len = c.i(2), ch = static_cast<int>(c.self->num["channels"]), bytes = static_cast<int>(c.self->num["bytes"]);
        if (!c.o[0] || len <= 0) return 0;
        int frames = len / (ch * bytes);
        if (!running_ || !c.self->num["open"]) {  // in the background: time passes, in silence
            usleep(static_cast<useconds_t>(1000000ll * frames / std::max<int>(static_cast<int>(c.self->num["rate"]), 8000)));
            return static_cast<uint64_t>(len);
        }
        const uint8_t *p = rt.mem.host(c.o[0]->data + static_cast<uint32_t>(c.i(1)));
        std::vector<int16_t> out(static_cast<size_t>(frames) * 2);
        for (int f = 0; f < frames; f++)
            for (int k = 0; k < 2; k++) {
                int at = f * ch + (ch == 2 ? k : 0);
                int16_t v;
                if (bytes == 1) v = static_cast<int16_t>((p[at] - 128) << 8);
                else std::memcpy(&v, p + at * 2, 2);
                out[static_cast<size_t>(f * 2 + k)] = v;
            }
        platform.audio_write(out.data(), frames);
        return static_cast<uint64_t>(len);
    });
    j.on("AudioTrack.stop", [this](JCall &c) -> uint64_t { if (c.self->num["open"] && platform.audio_close) platform.audio_close(); c.self->num["open"] = 0; return 0; });
    for (const char *n : {"release", "flush", "pause", "setStereoVolume"}) j.on(std::string("AudioTrack.") + n, num(0));
}

void UnityGame::install_java() {
    JavaWorld &j = *java_;
    // classes: the game's own, and the parts of Android Unity uses
    std::map<std::string, std::string> supers;
    for (const char *n : {"classes.dex", "classes2.dex"}) if (apk_->has(n)) dex_classes(apk_->read(n), j.known_classes, supers);
    for (auto &s : supers) j.set_super(s.first, s.second);
    for (const char *c : {"java/lang/Object", "java/lang/Class", "java/lang/String", "java/lang/Error", "java/lang/Throwable", "java/lang/ClassLoader",
             "java/lang/ClassCastException", "java/lang/NoSuchMethodError", "java/lang/NoSuchFieldError", "java/lang/StackTraceElement", "java/lang/System",
             "java/lang/Integer", "java/lang/Float", "java/lang/Double", "java/lang/Boolean", "java/lang/Long", "java/lang/Byte", "java/lang/Character",
             "java/lang/Short", "java/lang/Runnable", "java/lang/Thread", "java/util/Iterator", "java/util/List", "java/util/ArrayList", "java/util/HashMap",
             "java/util/Map", "java/util/Locale", "java/util/TimeZone", "java/util/Calendar", "java/io/File", "java/nio/ByteBuffer", "java/net/URL", "java/lang/reflect/Method",
             "android/Manifest$permission", "android/app/Activity", "android/app/ApplicationErrorReport", "android/content/Context", "android/content/ContextWrapper",
             "android/content/Intent", "android/content/SharedPreferences", "android/content/SharedPreferences$Editor", "android/content/ComponentName",
             "android/content/pm/ActivityInfo", "android/content/pm/PackageItemInfo", "android/content/pm/PackageManager", "android/content/pm/PackageInfo",
             "android/content/pm/ApplicationInfo", "android/hardware/display/DisplayManager", "android/net/Uri", "android/os/Build", "android/os/Build$VERSION", "android/os/Bundle",
             "android/os/Environment", "android/os/PowerManager", "android/os/PowerManager$WakeLock", "android/os/Vibrator", "android/provider/Settings$Secure",
             "android/telephony/TelephonyManager", "android/util/DisplayMetrics", "android/util/Log", "android/view/Display", "android/view/InputDevice", "android/view/InputDevice$MotionRange",
             "android/view/InputEvent", "android/view/KeyEvent", "android/view/MotionEvent", "android/view/KeyCharacterMap", "android/view/WindowManager",
             "android/webkit/MimeTypeMap", "android/media/AudioSystem", "android/media/AudioManager", "android/view/View", "android/view/Window"})
        j.known_classes.insert(c);
    j.set_super("android/view/MotionEvent", "android/view/InputEvent");
    j.set_super("android/view/KeyEvent", "android/view/InputEvent");
    j.set_super("android/app/Activity", "android/content/ContextWrapper");
    j.set_super("android/content/ContextWrapper", "android/content/Context");
    j.set_super("java/util/ArrayList", "java/util/List");

    std::string act = "android/app/Activity";
    for (const char *a : {"com/unity3d/player/UnityPlayerActivity", "com/unity3d/player/UnityPlayerNativeActivity"}) if (j.known_classes.count(a)) { act = a; break; }
    activity_ = j.instance(act);
    fmod_ = j.instance("org/fmod/FMODAudioDevice");

    auto num = [](uint64_t v) { return [v](JCall &) -> uint64_t { return v; }; };
    auto text = [](std::string s) { return [s](JCall &c) -> uint64_t { return c.string(s); }; };
    auto self = [](JCall &c) -> uint64_t { c.ret = c.self; return 0; };
    auto obj = [](const char *cls) { std::string s = cls; return [s](JCall &c) -> uint64_t { c.ret = c.java.instance(s); return 0; }; };
    auto null = [](JCall &) -> uint64_t { return 0; };

    // UnityPlayer
    const std::string U = "UnityPlayer.";
    j.on(U + "Location_IsServiceEnabledByUser", num(0));
    for (const char *n : {"Location_SetDesiredAccuracy", "Location_SetDistanceFilter", "Location_StartUpdatingLocation", "Location_StopUpdatingLocation",
                          "closeCamera", "disableLogger", "executeGLThreadJobs", "forwardMotionEventToDalvik", "setHideInputField",
                          "setSoftInputStr", "startActivityIndicator", "stopActivityIndicator", "reportSoftInputStr", "setSurfaceSize"})
        j.on(U + n, null);
    j.on(U + "getInternetReachability", num(0));
    j.on(U + "getNumCameras", num(0));
    j.on(U + "getCameraOrientation", num(0));
    j.on(U + "isCameraFrontFacing", num(0));
    j.on(U + "initCamera", null);
    j.on(U + "getScreenTimeout", num(600));
    j.on(U + "getSplashMode", num(0));
    j.on(U + "isFinishing", [this](JCall &) -> uint64_t { return quit_; });
    j.on(U + "kill", [this](JCall &) -> uint64_t { quit_ = true; return 0; });
    j.on(U + "loadLibrary", [this](JCall &c) -> uint64_t {
        uint32_t h = open_library(c.str(0), c.cpu);
        if (!h) { rt.log("the game asked for library %s, which it doesn't have", c.str(0).c_str()); return 0; }
        if (gaddr f = rt.modules[h - 0x7F000001].find("JNI_OnLoad")) c.cpu.call(f, {java_->vm(), 0});
        return 1;
    });
    j.on(U + "getSettings", obj("android/os/Bundle"));
    j.on(U + "restartFMODAudioDevice", [this](JCall &) -> uint64_t { audio_stop(); audio_start(); return 0; });
    j.on(U + "showVideoPlayer", [this](JCall &c) -> uint64_t {
        // Unity's Java side pauses the engine, shows the video on top, and resumes it afterwards.
        UnityPlatform::Video v{c.str(0), c.i(4) != 0, static_cast<uint32_t>(c.i(5)), static_cast<uint32_t>(c.i(6)),
                               static_cast<uint32_t>(c.i(1)), c.i(2), c.i(3)};
        if (!platform.play_video) { rt.log("video %s: skipped (no player here)", v.path.c_str()); return 0; }
        post([=, this] {
            native("nativeFocusChanged", {0});
            native("nativePause");
            audio_stop();
            running_ = false;
            video_ = true;
            platform.play_video(v);
        });
        return 0;
    });
    j.on(U + "triggerResizeCall", [this](JCall &) -> uint64_t {
        UnityGame::resize(egl.width, egl.height);
        return 0;
    });
    j.on(U + "setScreenSize", [this](JCall &c) -> uint64_t {
        int w = c.i(0), h = c.i(1);
        if (w == -1 && h == -1) return 0;  // only about full screen
        if (view_w_ && w == view_w_ && h == view_h_) w = h = 0;
        rt.log("the game draws at %dx%d", w, h);
        if (platform.set_screen_size) platform.set_screen_size(w, h);
        return 0;
    });
    j.on(U + "hideVideoPlayer", null);
    j.on(U + "showSoftInput", [this](JCall &c) -> uint64_t {
        if (platform.show_keyboard) platform.show_keyboard(c.str(0), c.i(1), c.i(3), c.i(4), c.str(6));
        return 0;
    });
    j.on(U + "hideSoftInput", [this](JCall &) -> uint64_t { if (platform.hide_keyboard) platform.hide_keyboard(); return 0; });

    // sound
    j.on("FMODAudioDevice.audioTrackInitialized", null);
    j.on("FMODAudioDevice.startAudioRecord", num(0));
    j.on("FMODAudioDevice.stopAudioRecord", null);
    j.on("AudioSystem.getPrimaryOutputSamplingRate", num(48000));
    j.on("AudioSystem.getPrimaryOutputFrameCount", num(240));

    // the app
    j.on("getPackageName", text(package));
    j.on("getPackageCodePath", text(apk_path_));
    j.on("getPackageManager", obj("android/content/pm/PackageManager"));
    j.on("getInstallerPackageName", text("com.android.vending"));
    j.on("checkCallingOrSelfPermission", num(static_cast<uint32_t>(-1)));
    j.on("checkSelfPermission", num(static_cast<uint32_t>(-1)));
    j.on("getApplicationInfo", [this](JCall &c) -> uint64_t {
        c.ret = c.java.instance("android/content/pm/ApplicationInfo");
        c.ret->obj["metaData"] = c.java.instance("android/os/Bundle");
        c.ret->obj["sourceDir"] = c.java.string(apk_path_);
        c.ret->obj["nativeLibraryDir"] = c.java.string("/data/app-lib/" + package);
        c.ret->obj["dataDir"] = c.java.string(dir_);
        return 0;
    });
    j.on("getActivityInfo", [](JCall &c) -> uint64_t { c.ret = c.java.instance("android/content/pm/ActivityInfo"); c.ret->obj["metaData"] = c.java.instance("android/os/Bundle"); return 0; });
    j.on("getPackageInfo", [this](JCall &c) -> uint64_t {
        c.ret = c.java.instance("android/content/pm/PackageInfo");
        c.ret->num["versionCode"] = static_cast<uint64_t>(version_code);
        c.ret->obj["versionName"] = c.java.string(version_name);
        return 0;
    });
    j.on("getIntent", obj("android/content/Intent"));
    j.on("getComponentName", obj("android/content/ComponentName"));
    j.on("getExtras", null);
    j.on("getErrorReportReceiver", null);
    j.on("resolveActivity", null);
    j.on("Intent.<init>", [](JCall &c) -> uint64_t { if (c.o.size() > 1 && c.o[1]) c.self->obj["uri"] = c.o[1]; return 0; });
    j.on("Intent.setData", [](JCall &c) -> uint64_t { c.self->obj["uri"] = c.o[0]; c.ret = c.self; return 0; });
    for (const char *n : {"setDataAndType", "setPackage", "setFlags", "addFlags", "putExtra", "setType", "setAction"}) j.on(std::string("Intent.") + n, self);
    j.on("startActivity", [this](JCall &c) -> uint64_t {
        JRef u = c.o.empty() || !c.o[0] ? nullptr : c.o[0]->obj["uri"];
        if (u && platform.open_url) platform.open_url(u->text);
        return 0;
    });
    j.on("Uri.parse", [](JCall &c) -> uint64_t { c.ret = c.java.instance("android/net/Uri"); c.ret->text = c.str(0); return 0; });
    j.on("Uri.fromFile", [](JCall &c) -> uint64_t { c.ret = c.java.instance("android/net/Uri"); c.ret->text = "file://" + c.str(0); return 0; });
    j.on("Bundle.getBoolean", [](JCall &c) -> uint64_t { return c.n.size() > 1 ? c.n[1] : 0; });
    j.on("Bundle.getInt", [](JCall &c) -> uint64_t { return c.n.size() > 1 ? c.n[1] : 0; });
    j.on("Bundle.getString", null);
    j.on("Bundle.containsKey", num(0));
    j.on("getSystemService", [](JCall &c) -> uint64_t {
        static const std::map<std::string, std::string> k = {{"window", "android/view/WindowManager"}, {"vibrator", "android/os/Vibrator"}, {"power", "android/os/PowerManager"},
            {"phone", "android/telephony/TelephonyManager"}, {"display", "android/hardware/display/DisplayManager"}, {"audio", "android/media/AudioManager"},
            {"sensor", "android/hardware/SensorManager"}, {"connectivity", "android/net/ConnectivityManager"}, {"uimode", "android/app/UiModeManager"}, {"input_method", "android/view/inputmethod/InputMethodManager"}};
        auto it = k.find(c.str(0));
        if (it != k.end()) c.ret = c.java.instance(it->second);
        return 0;
    });
    j.on("UiModeManager.getCurrentModeType", num(1));  // not a TV
    j.on("runOnUiThread", [](JCall &c) -> uint64_t {
        // Work handed to Android's UI thread by the game's scripts (a proxy object): run at once.
        if (!c.o.empty() && c.o[0]) c.java.run_proxy(c.cpu, c.o[0], "run");
        return 0;
    });
    j.on("finish", [this](JCall &) -> uint64_t { quit_ = true; return 0; });
    j.on("moveTaskToBack", num(1));
    j.on("setRequestedOrientation", null);
    j.on("getRequestedOrientation", num(6));
    j.on("getResources", obj("android/content/res/Resources"));
    j.on("getContentResolver", obj("android/content/ContentResolver"));
    j.on("getApplicationContext", [this](JCall &c) -> uint64_t { c.ret = activity_; return 0; });
    j.on("getWindow", obj("android/view/Window"));
    j.on("getWindowManager", obj("android/view/WindowManager"));

    // files
    auto file = [](std::string p) { return [p](JCall &c) -> uint64_t { c.ret = c.java.instance("java/io/File"); c.ret->text = p; return 0; }; };
    j.on("getFilesDir", file(dir_ + "/files"));
    j.on("getCacheDir", file(dir_ + "/cache"));
    j.on("getExternalFilesDir", file(dir_ + "/files"));
    j.on("getExternalCacheDir", file(dir_ + "/cache"));
    j.on("getObbDir", file(dir_ + "/obb"));
    j.on("getExternalStorageDirectory", file(dir_ + "/sdcard"));
    j.on("getExternalStorageState", text("mounted"));
    for (const char *n : {"getPath", "getAbsolutePath", "getCanonicalPath"}) j.on(std::string("File.") + n, [](JCall &c) -> uint64_t { return c.string(c.self ? c.self->text : ""); });
    j.on("File.<init>", [](JCall &c) -> uint64_t { c.self->text = c.str(0) + (c.o.size() > 1 ? "/" + c.str(1) : ""); return 0; });
    j.on("File.exists", [](JCall &c) -> uint64_t { return c.self && ::access(c.self->text.c_str(), F_OK) == 0; });

    // preferences
    j.on("getSharedPreferences", obj("android/content/SharedPreferences"));
    j.on("SharedPreferences.edit", obj("android/content/SharedPreferences$Editor"));
    auto put = [this, self](char type) {
        return [this, type](JCall &c) -> uint64_t {
            std::string v = type == 's' ? c.str(1) : std::to_string(c.i(1));  // a float is kept as its bits
            { std::lock_guard<std::mutex> lk(mx_); prefs_[c.str(0)] = {type, v}; }
            c.ret = c.self;
            return 0;
        };
    };
    const std::string E = "SharedPreferences$Editor.", G = "SharedPreferences.";
    j.on(E + "putInt", put('i'));
    j.on(E + "putFloat", put('f'));
    j.on(E + "putString", put('s'));
    j.on(E + "remove", [this](JCall &c) -> uint64_t { std::lock_guard<std::mutex> lk(mx_); prefs_.erase(c.str(0)); c.ret = c.self; return 0; });
    j.on(E + "clear", [this](JCall &c) -> uint64_t { std::lock_guard<std::mutex> lk(mx_); prefs_.clear(); c.ret = c.self; return 0; });
    auto commit = [this](JCall &) -> uint64_t { std::lock_guard<std::mutex> lk(mx_); prefs_save(); return 1; };
    j.on(E + "commit", commit);
    j.on(E + "apply", commit);
    auto get = [this](char type) {
        return [this, type](JCall &c) -> uint64_t {
            std::lock_guard<std::mutex> lk(mx_);
            auto it = prefs_.find(c.str(0));
            bool have = it != prefs_.end();
            if (have && it->second.type != type) {  // Android throws; Unity then uses the default
                c.java.throw_new("java/lang/ClassCastException", c.str(0));
                return 0;
            }
            if (type == 's') { if (have) c.string(it->second.value); else c.ret = c.o[1]; return 0; }
            return have ? static_cast<uint32_t>(std::stol(it->second.value)) : c.n[1];
        };
    };
    j.on(G + "getInt", get('i'));
    j.on(G + "getFloat", get('f'));
    j.on(G + "getString", get('s'));
    j.on(G + "contains", [this](JCall &c) -> uint64_t { std::lock_guard<std::mutex> lk(mx_); return prefs_.count(c.str(0)); });

    // the phone
    j.static_num["Build$VERSION.SDK_INT"] = static_cast<uint64_t>(platform.sdk);
    j.static_obj["Build$VERSION.RELEASE"] = j.string("4.4.2");
    j.static_obj["Build$VERSION.INCREMENTAL"] = j.string("1");
    j.static_obj["Build$VERSION.CODENAME"] = j.string("REL");
    for (auto &p : std::map<std::string, std::string>{{"MODEL", platform.model}, {"MANUFACTURER", platform.manufacturer}, {"BRAND", platform.manufacturer}, {"DEVICE", "android"},
             {"PRODUCT", "android"}, {"HARDWARE", "android"}, {"BOARD", "android"}, {"CPU_ABI", "armeabi-v7a"}, {"CPU_ABI2", "armeabi"}, {"DISPLAY", "KOT49H"}, {"ID", "KOT49H"},
             {"FINGERPRINT", "android/android/android:4.4.2/KOT49H/1:user/release-keys"}, {"TAGS", "release-keys"}, {"TYPE", "user"}, {"SERIAL", "unknown"}})
        j.static_obj["Build." + p.first] = j.string(p.second);
    for (const char *n : {"INTERNET", "ACCESS_NETWORK_STATE", "WAKE_LOCK", "VIBRATE", "READ_PHONE_STATE", "WRITE_EXTERNAL_STORAGE", "CAMERA", "ACCESS_FINE_LOCATION", "RECORD_AUDIO"})
        j.static_obj[std::string("Manifest$permission.") + n] = j.string(std::string("android.permission.") + n);
    for (auto &p : std::map<std::string, std::string>{{"WINDOW_SERVICE", "window"}, {"VIBRATOR_SERVICE", "vibrator"}, {"POWER_SERVICE", "power"}, {"TELEPHONY_SERVICE", "phone"},
             {"DISPLAY_SERVICE", "display"}, {"AUDIO_SERVICE", "audio"}, {"SENSOR_SERVICE", "sensor"}, {"CONNECTIVITY_SERVICE", "connectivity"}})
        j.static_obj["Context." + p.first] = j.string(p.second);
    j.static_obj["Settings$Secure.ANDROID_ID"] = j.string("android_id");
    j.static_obj["Intent.ACTION_VIEW"] = j.string("android.intent.action.VIEW");
    j.static_num["PackageManager.PERMISSION_GRANTED"] = 0;
    j.static_num["PackageManager.GET_META_DATA"] = 128;
    j.static_num["Context.MODE_PRIVATE"] = 0;
    j.static_num["PowerManager.SCREEN_BRIGHT_WAKE_LOCK"] = 10;
    j.static_num["PowerManager.PARTIAL_WAKE_LOCK"] = 1;
    j.static_num["PowerManager.FULL_WAKE_LOCK"] = 26;
    j.static_num["PowerManager.ON_AFTER_RELEASE"] = 0x20000000;
    j.on("newWakeLock", obj("android/os/PowerManager$WakeLock"));
    j.on("WakeLock.acquire", null);
    j.on("PowerManager$WakeLock.acquire", null);
    j.on("PowerManager$WakeLock.release", null);
    j.on("PowerManager$WakeLock.isHeld", num(0));
    j.on("PowerManager$WakeLock.setReferenceCounted", null);
    j.on("Settings$Secure.getString", text(platform.android_id));
    j.on("TelephonyManager.getDeviceId", null);
    j.on("Vibrator.hasVibrator", num(1));
    j.on("Vibrator.vibrate", [this](JCall &c) -> uint64_t { if (platform.vibrate && !c.n.empty()) platform.vibrate(static_cast<int>(c.n[0])); return 0; });
    j.on("Locale.getDefault", obj("java/util/Locale"));
    j.on("Locale.getLanguage", text(platform.language));
    j.on("Locale.getISO3Language", text(platform.locale_iso3));
    j.on("Locale.getCountry", text(platform.country));
    j.on("Locale.toString", text(platform.language + "_" + platform.country));
    j.on("getDefaultDisplay", obj("android/view/Display"));
    j.on("getDisplay", obj("android/view/Display"));
    j.on("getDisplays", null);
    j.on("Display.getDisplayId", num(0));
    j.on("Display.getRotation", [this](JCall &) -> uint64_t { return egl.width >= egl.height ? 1 : 0; });
    j.on("Display.getWidth", [this](JCall &) -> uint64_t { return static_cast<uint64_t>(egl.width); });
    j.on("Display.getHeight", [this](JCall &) -> uint64_t { return static_cast<uint64_t>(egl.height); });
    j.on("Display.getRefreshRate", num(fbits(60)));
    auto metrics = [this](JCall &c) -> uint64_t {
        if (c.o.empty() || !c.o[0]) return 0;
        auto &n = c.o[0]->num;
        float dpi = static_cast<float>(platform.dpi);
        n["widthPixels"] = static_cast<uint64_t>(egl.width);
        n["heightPixels"] = static_cast<uint64_t>(egl.height);
        n["densityDpi"] = static_cast<uint64_t>(platform.dpi);
        n["density"] = n["scaledDensity"] = fbits(dpi / 160);
        n["xdpi"] = n["ydpi"] = fbits(dpi);
        return 0;
    };
    j.on("Display.getMetrics", metrics);
    j.on("Display.getRealMetrics", metrics);
    j.on("MimeTypeMap.getSingleton", obj("android/webkit/MimeTypeMap"));
    j.on("System.currentTimeMillis", [](JCall &) -> uint64_t { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return static_cast<uint64_t>(t.tv_sec) * 1000 + static_cast<uint64_t>(t.tv_nsec) / 1000000; });

    // java.lang / java.util
    j.on("getClass", [](JCall &c) -> uint64_t { if (c.self) c.ret = c.java.klass(c.self->cls); return 0; });
    j.on("getClassLoader", obj("java/lang/ClassLoader"));
    auto load_class = [](JCall &c) -> uint64_t {
        std::string n = c.str(0);
        for (char &ch : n) if (ch == '.') ch = '/';
        if (c.java.known_classes.count(n)) c.ret = c.java.klass(n);
        else c.java.throw_new("java/lang/ClassNotFoundException", n);
        return 0;
    };
    j.on("loadClass", load_class);
    j.on("findClass", load_class);
    j.on("Class.forName", load_class);
    j.on("Class.getName", [](JCall &c) -> uint64_t { std::string n = c.self ? c.self->cls : ""; for (char &ch : n) if (ch == '/') ch = '.'; return c.string(n); });
    j.on("Class.getSimpleName", [](JCall &c) -> uint64_t { std::string n = c.self ? c.self->cls : ""; return c.string(n.substr(n.find_last_of("/$") + 1)); });
    j.on("toString", [](JCall &c) -> uint64_t {
        if (!c.self) return c.string("null");
        if (c.self->kind == JObject::Class) { std::string n = c.self->cls; for (char &ch : n) if (ch == '/') ch = '.'; return c.string("class " + n); }
        if (!c.self->text.empty() || c.self->kind == JObject::String) return c.string(c.self->text);
        std::string n = c.self->cls;
        for (char &ch : n) if (ch == '/') ch = '.';
        return c.string(n);
    });
    j.on("getMessage", [](JCall &c) -> uint64_t { return c.string(c.self ? c.self->text : ""); });
    j.on("equals", [](JCall &c) -> uint64_t {
        JRef o = c.o.empty() ? nullptr : c.o[0];
        return c.self == o || (c.self && o && c.self->kind == JObject::String && o->kind == JObject::String && c.self->text == o->text) ||
               (c.self && o && c.self->kind == JObject::Class && o->kind == JObject::Class && c.self->cls == o->cls);
    });
    j.on("hashCode", [](JCall &c) -> uint64_t { return c.self ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(c.self.get()) >> 4) : 0; });
    j.on("String.getBytes", [this](JCall &c) -> uint64_t {
        c.ret = c.java.bytes(static_cast<uint32_t>(c.self->text.size()));
        std::memcpy(rt.mem.host(c.ret->data), c.self->text.data(), c.self->text.size());
        return 0;
    });
    // boxed numbers
    for (const char *n : {"Integer", "Boolean", "Float", "Double", "Long", "Byte", "Short", "Character"}) {
        std::string s = n;
        j.on(s + ".<init>", [](JCall &c) -> uint64_t { if (!c.n.empty()) c.self->num["value"] = c.n[0]; return 0; });
        j.on(s + ".valueOf", [s](JCall &c) -> uint64_t { c.ret = c.java.instance("java/lang/" + s); if (!c.n.empty()) c.ret->num["value"] = c.n[0]; return 0; });
    }
    for (const char *n : {"intValue", "booleanValue", "floatValue", "doubleValue", "longValue", "byteValue", "shortValue", "charValue"})
        j.on(n, [](JCall &c) -> uint64_t { return c.self ? c.self->num["value"] : 0; });
    // collections
    j.on("ArrayList.size", [](JCall &c) -> uint64_t { return c.self->items.size(); });
    j.on("ArrayList.get", [](JCall &c) -> uint64_t { if (static_cast<size_t>(c.i(0)) < c.self->items.size()) c.ret = c.self->items[static_cast<size_t>(c.i(0))]; return 0; });
    j.on("ArrayList.add", [](JCall &c) -> uint64_t { c.self->items.push_back(c.o[0]); return 1; });
    j.on("iterator", [](JCall &c) -> uint64_t { c.ret = c.java.instance("java/util/Iterator"); if (c.self) c.ret->items = c.self->items; c.ret->num["at"] = 0; return 0; });
    j.on("Iterator.hasNext", [](JCall &c) -> uint64_t { return c.self && c.self->num["at"] < c.self->items.size(); });
    j.on("Iterator.next", [](JCall &c) -> uint64_t { auto &at = c.self->num["at"]; if (at < c.self->items.size()) c.ret = c.self->items[at++]; return 0; });
    j.on("HashMap.put", [](JCall &c) -> uint64_t { c.self->obj[c.str(0)] = c.o[1]; return 0; });
    j.on("HashMap.get", [](JCall &c) -> uint64_t { auto it = c.self->obj.find(c.str(0)); if (it != c.self->obj.end()) c.ret = it->second; return 0; });

    // web requests: there is no server to ask any more; report that quickly so the game carries on
    j.on("WWW.<init>", [this](JCall &c) -> uint64_t {
        int id = c.i(0);
        std::string url = c.str(1);
        rt.log("web request to %s: offline", url.substr(0, 80).c_str());
        post([this, id] {
            java_->call_native(main_->cpu(), "com/unity3d/player/WWW", "errorCallback", nullptr,
                               {static_cast<uint32_t>(id), java_->local(java_->string("java.net.UnknownHostException: offline"))});
        });
        return 0;
    });

    // input events and controllers
    auto field = [](const char *k) { std::string s = k; return [s](JCall &c) -> uint64_t { auto it = c.self->num.find(s); return it == c.self->num.end() ? 0 : it->second; }; };
    for (const char *cls : {"MotionEvent.", "KeyEvent.", "InputEvent."}) {
        std::string s = cls;
        j.on(s + "getSource", field("source"));
        j.on(s + "getDeviceId", field("device"));
        j.on(s + "getEventTime", field("time"));
        j.on(s + "getDownTime", field("time"));
        j.on(s + "getAction", field("action"));
        j.on(s + "getMetaState", null);
        j.on(s + "getDevice", [this](JCall &c) -> uint64_t { c.ret = device_ref(static_cast<int>(c.self->num["device"])); return 0; });
        j.on(s + "recycle", null);
    }
    j.on("KeyEvent.getKeyCode", field("code"));
    j.on("KeyEvent.getUnicodeChar", field("unicode"));
    j.on("KeyEvent.getRepeatCount", field("repeat"));
    j.on("KeyEvent.getScanCode", null);
    j.on("KeyEvent.getFlags", null);
    j.on("KeyEvent.getCharacters", null);
    const std::string M = "MotionEvent.";
    j.on(M + "getActionMasked", [](JCall &c) -> uint64_t { return c.self->num["action"] & 0xff; });
    j.on(M + "getActionIndex", [](JCall &c) -> uint64_t { return c.self->num["action"] >> 8 & 0xff; });
    j.on(M + "getPointerCount", field("count"));
    j.on(M + "getPointerId", [](JCall &c) -> uint64_t { return c.self->num["id" + std::to_string(c.i(0))]; });
    auto axis = [](JCall &c, int a, int p) -> uint64_t { auto it = c.self->num.find(std::to_string(a) + "," + std::to_string(p)); return it == c.self->num.end() ? 0 : it->second; };
    j.on(M + "getX", [axis](JCall &c) { return axis(c, 0, c.i(0)); });
    j.on(M + "getY", [axis](JCall &c) { return axis(c, 1, c.i(0)); });
    j.on(M + "getRawX", [axis](JCall &c) { return axis(c, 0, 0); });
    j.on(M + "getRawY", [axis](JCall &c) { return axis(c, 1, 0); });
    j.on(M + "getPressure", [axis](JCall &c) { return axis(c, 2, c.i(0)); });
    j.on(M + "getAxisValue", [axis](JCall &c) { return axis(c, c.i(0), c.i(1)); });
    j.on(M + "getHistorySize", null);
    j.on(M + "getButtonState", null);
    j.on(M + "getEdgeFlags", null);
    j.on(M + "getFlags", null);
    j.on(M + "getToolType", num(1));
    j.on(M + "getXPrecision", num(fbits(1)));
    j.on(M + "getYPrecision", num(fbits(1)));
    for (const char *n : {"getSize", "getOrientation", "getTouchMajor", "getTouchMinor", "getToolMajor", "getToolMinor"}) j.on(M + n, null);

    j.on("InputDevice.getDeviceIds", [this](JCall &c) -> uint64_t {
        std::vector<int32_t> ids;
        { std::lock_guard<std::mutex> lk(mx_); for (auto &p : pads_) ids.push_back(p.id); }
        c.ret = c.java.ints(ids);
        return 0;
    });
    j.on("InputDevice.getDevice", [this](JCall &c) -> uint64_t { c.ret = device_ref(c.i(0)); return 0; });
    auto pad = [this](JCall &c) -> UnityPad {
        std::lock_guard<std::mutex> lk(mx_);
        for (auto &p : pads_) if (p.id == static_cast<int>(c.self->num["id"])) return p;
        return {};
    };
    j.on("InputDevice.getId", field("id"));
    j.on("InputDevice.getName", [pad](JCall &c) -> uint64_t { return c.string(pad(c).name); });
    j.on("InputDevice.getDescriptor", [pad](JCall &c) -> uint64_t { return c.string(pad(c).descriptor); });
    j.on("InputDevice.getSources", [pad](JCall &c) -> uint64_t { return static_cast<uint32_t>(pad(c).sources); });
    j.on("InputDevice.getKeyboardType", num(1));
    j.on("InputDevice.isVirtual", num(0));
    j.on("InputDevice.getMotionRanges", [this, pad](JCall &c) -> uint64_t {
        std::vector<JRef> v;
        UnityPad p = pad(c);
        for (auto &a : p.axes) {
            JRef r = c.java.instance("android/view/InputDevice$MotionRange");
            r->num = {{"axis", static_cast<uint64_t>(a.axis)}, {"min", fbits(a.min)}, {"max", fbits(a.max)}, {"flat", fbits(a.flat)}, {"fuzz", fbits(a.fuzz)}, {"source", 0x01000010}};
            v.push_back(r);
        }
        c.ret = list(v);
        return 0;
    });
    j.on("InputDevice.getMotionRange", [pad](JCall &c) -> uint64_t {
        for (auto &a : pad(c).axes) if (a.axis == c.i(0)) {
            c.ret = c.java.instance("android/view/InputDevice$MotionRange");
            c.ret->num = {{"axis", static_cast<uint64_t>(a.axis)}, {"min", fbits(a.min)}, {"max", fbits(a.max)}, {"flat", fbits(a.flat)}, {"fuzz", fbits(a.fuzz)}, {"source", 0x01000010}};
            break;
        }
        return 0;
    });
    const std::string R = "InputDevice$MotionRange.";
    j.on(R + "getAxis", field("axis"));
    j.on(R + "getMin", field("min"));
    j.on(R + "getMax", field("max"));
    j.on(R + "getFlat", field("flat"));
    j.on(R + "getFuzz", field("fuzz"));
    j.on(R + "getSource", field("source"));
    j.on(R + "getRange", [](JCall &c) -> uint64_t { float a, b; uint32_t x = static_cast<uint32_t>(c.self->num["min"]), y = static_cast<uint32_t>(c.self->num["max"]); std::memcpy(&a, &x, 4); std::memcpy(&b, &y, 4); return fbits(b - a); });
    j.on("KeyCharacterMap.load", obj("android/view/KeyCharacterMap"));
    j.on("KeyCharacterMap.get", [](JCall &c) -> uint64_t {
        int k = c.i(0);
        bool shift = c.i(1) & 1;
        if (k >= 29 && k <= 54) return static_cast<uint64_t>((shift ? 'A' : 'a') + k - 29);
        if (k >= 7 && k <= 16) return static_cast<uint64_t>('0' + k - 7);
        if (k == 62) return ' ';
        if (k == 55) return ',';
        if (k == 56) return '.';
        return 0;
    });
    install_reflection();
}

// com.unity3d.player.ReflectionHelper: how scripts find Java methods (AndroidJavaObject)
void UnityGame::install_reflection() {
    JavaWorld &j = *java_;
    auto find = [](bool field) {
        return [field](JCall &c) -> uint64_t {
            JRef k = c.o[0];
            if (!k) return 0;
            bool ctor = c.n.size() == 2;
            c.ret = c.java.instance(field ? "java/lang/reflect/Field" : "java/lang/reflect/Method");
            c.ret->kind = JObject::Method;
            c.ret->member = ctor ? c.java.reflect(k->cls, "<init>", c.str(1), false, false) : c.java.reflect(k->cls, c.str(1), c.str(2), c.i(3), field);
            return 0;
        };
    };
    j.on("ReflectionHelper.getMethodID", find(false));
    j.on("ReflectionHelper.getConstructorID", find(false));
    j.on("ReflectionHelper.getFieldID", find(true));
    j.on("ReflectionHelper.newProxyInstance", [](JCall &c) -> uint64_t {
        c.ret = c.java.instance(c.o[1] ? c.o[1]->cls : "java/lang/Object");
        c.ret->num["proxy"] = c.n[0];
        return 0;
    });
}

}  // namespace po
