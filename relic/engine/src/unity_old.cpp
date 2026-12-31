// PocketKiln – Unity 3.5 to 4.2, before Unity had its own window and input code: Java owns the OpenGL window and calls
// the engine to draw, every touch, key and stick movement is a native call of its own, and the engine asks UnityPlayer
// (not Android) about the phone. The rest is unity_game.cpp's.
#include "unity_game.h"

#include <algorithm>

namespace po {

static uint32_t fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

// <integer name="gles_mode">2</integer> in the game's settings.xml
int UnityGame::setting(const std::string &name, int def) {
    if (!apk_->has("assets/bin/Data/settings.xml")) return def;
    std::vector<uint8_t> d = apk_->read("assets/bin/Data/settings.xml");
    std::string s(d.begin(), d.end()), key = "name=\"" + name + "\">";
    size_t at = s.find(key);
    return at == std::string::npos ? def : std::atoi(s.c_str() + at + key.size());
}

bool UnityGame::start_old() {
    if (setting("gles_mode", 1) == 1) { rt.stop(StopReason::Exit, "this game draws with OpenGL ES 1, which isn't supported here yet"); return false; }
    install_java_old();
    auto str = [this](const std::string &s) { return java_->local(java_->string(s)); };
    native("nativeFile", {str(apk_path_)});
    native("initJni");
    JRef prefs = java_->instance("com/unity3d/player/PlayerPrefs");
    java_->call_native(main_->cpu(), "com/unity3d/player/PlayerPrefs", "InitPlayerPrefs", prefs, {});
    native("nativeInitWWW", {java_->local(java_->klass("com/unity3d/player/WWW"))});
    if (java_->has_native("com/unity3d/player/UnityPlayer", "nativeSetDefaultDisplay"))
        native("nativeSetDefaultDisplay", {java_->local(java_->instance("android/view/Display"))});
    native("nativeInit", {static_cast<uint32_t>(setting("gles_mode", 1)), static_cast<uint32_t>(setting("splash_mode", 0))});
    native("nativeSetExtras", {0});
    return rt.stop_reason == StopReason::None;
}

void UnityGame::surface_old(bool available, int width, int height) {
    if (!available) {
        if (surface_ok_ && egl.detach) egl.detach();
        surface_ok_ = false;
        return;
    }
    egl.width = width;
    egl.height = height;
    if (egl.attach && !egl.attach()) { rt.stop(StopReason::Exit, "the game's window could not be opened"); return; }
    if (!old_context_) native("nativeRecreateGfxState");  // the context outlives the window, so the pictures stay loaded
    old_context_ = true;
    resize(width, height);
    native("nativeSetTouchDeltaY", {fbits(0)});
    surface_ok_ = true;
}

// GLSurfaceView's onDrawFrame: the splash screen first, then the game is loaded, then a frame each time.
bool UnityGame::frame_old() {
    if (!(native("nativeRender") & 0xff)) { quit_ = true; return false; }
    if (old_loaded_ == 0) old_loaded_ = 1;
    else if (old_loaded_ == 1) {
        native("unityAndroidInit", {java_->local(java_->string("assets/bin/")), java_->local(java_->string("/data/app-lib/" + package))});
        resize(egl.width, egl.height);
        native("unityAndroidPrepareGameLoop");
        if (rt.stop_reason != StopReason::None) return false;
        old_loaded_ = 2;
        // The game's own Google Play licence check: Java would ask Google, which nobody can here.
        JRef key;
        java_->call_native(main_->cpu(), "com/unity3d/player/UnityPlayer", "nativeGetGLContext", player_, {}, &key);
        if (key && !key->text.empty()) rt.log("note: the game was built to check its Google Play licence");
        native("nativeResume");
        native("nativeFocusChanged", {1});
        audio_start();
    }
    if (egl.present) egl.present();
    return true;
}

void UnityGame::touch_old(int action, int index, const std::vector<Touch> &pts, int64_t t) {
    for (size_t i = 0; i < pts.size(); i++)
        native("nativeTouch", {static_cast<uint32_t>(pts[i].id), fbits(pts[i].x), fbits(pts[i].y), static_cast<uint32_t>(static_cast<int>(i) == index ? action : 2),
                               static_cast<uint32_t>(t), static_cast<uint32_t>(t >> 32), 0x1002});
}
void UnityGame::key_old(int device, int action, int code, int unicode) {
    // A controller's buttons are told apart by Linux's number for them (BTN_SOUTH = 304...), not Android's.
    static const std::map<int, uint32_t> scan = {{96, 304}, {97, 305}, {98, 306}, {99, 307}, {100, 308}, {101, 309}, {102, 310}, {103, 311},
                                                 {104, 312}, {105, 313}, {109, 314}, {108, 315}, {110, 316}, {106, 317}, {107, 318}};
    auto it = scan.find(code);
    std::vector<uint32_t> a = {static_cast<uint32_t>(code), static_cast<uint32_t>(unicode), action == 0, device && it != scan.end() ? it->second : 0};
    if (java_->native_sig("com/unity3d/player/UnityPlayer", "nativeKeyState") == "(IIZIII)V") a.push_back(0);  // shift, alt...
    a.push_back(static_cast<uint32_t>(device));
    native("nativeKeyState", a);
}
std::vector<int> UnityGame::axes_of(int device) {
    std::lock_guard<std::mutex> lk(mx_);
    std::vector<int> v;
    for (auto &p : pads_) if (p.id == device) for (auto &a : p.axes) v.push_back(a.axis);
    std::sort(v.begin(), v.end());
    return v;
}
std::vector<int> UnityGame::pad_ids() {
    std::lock_guard<std::mutex> lk(mx_);
    std::vector<int> v;
    for (auto &p : pads_) v.push_back(p.id);
    std::sort(v.begin(), v.end());
    return v;
}
void UnityGame::joystick_old(int device, const std::vector<std::pair<int, float>> &axes) {
    std::vector<int> ids = pad_ids(), have = axes_of(device);
    auto at = std::find(ids.begin(), ids.end(), device);
    if (at == ids.end()) return;
    for (size_t i = 0; i < have.size(); i++) {
        float v = 0;
        for (auto &a : axes) if (a.first == have[i]) v = a.second;
        native("nativeSetJoystickPosition", {static_cast<uint32_t>(at - ids.begin()) + 1, static_cast<uint32_t>(i), fbits(v)});
    }
}

void UnityGame::install_java_old() {
    JavaWorld &j = *java_;
    auto num = [](uint64_t v) { return [v](JCall &) -> uint64_t { return v; }; };
    auto text = [](std::string s) { return [s](JCall &c) -> uint64_t { return c.string(s); }; };
    const std::string U = "UnityPlayer.", P = "PlayerPrefs.";
    j.on(U + "getFilesDir", text(dir_ + "/files"));
    j.on(U + "getCacheDir", text(dir_ + "/cache"));
    j.on(U + "getPackageName", text(package));
    j.on(U + "getCPUType", text("ARMv7 VFPv3 NEON"));
    j.on(U + "getTotalMemory", num(1024));
    j.on(U + "getDeviceUniqueIdentifier", text(platform.android_id));
    j.on(U + "getScreenDPI", num(fbits(static_cast<float>(platform.dpi))));
    auto orient = [this](JCall &) -> uint64_t { return egl.width >= egl.height ? 0 : 1; };
    j.on(U + "getOrientation", orient);
    j.on(U + "getDeviceOrientation", orient);
    j.on(U + "getScreenOrientationAngle", num(0));
    j.on(U + "getDisplaySize", [this](JCall &c) -> uint64_t { c.ret = c.java.ints({egl.width, egl.height}); return 0; });
    j.on(U + "getConnectedJoysticks", [this](JCall &c) -> uint64_t { std::vector<int> v = pad_ids(); c.ret = c.java.ints({v.begin(), v.end()}); return 0; });
    j.on(U + "getJoystickAxes", [this](JCall &c) -> uint64_t { std::vector<int> v = axes_of(c.i(0)); c.ret = c.java.ints({v.begin(), v.end()}); return 0; });
    j.on(U + "getJoystickName", [this](JCall &c) -> uint64_t {
        std::lock_guard<std::mutex> lk(mx_);
        for (auto &p : pads_) if (p.id == c.i(0)) return c.string(p.name);
        return c.string("");
    });
    j.on(U + "openURL", [this](JCall &c) -> uint64_t { if (platform.open_url) platform.open_url(c.str(0)); return 0; });
    j.on(U + "vibrate", [this](JCall &c) -> uint64_t { if (platform.vibrate) platform.vibrate(c.i(0) > 0 ? c.i(0) : 500); return 0; });
    j.on(U + "vibrationSupported", num(1));
    for (const char *n : {"getIsGyroAvailable", "getIsGyroEnabled", "getGyroUpdateDelay", "hasWakeLock", "isCompassAvailable", "isCompassEnabled",
                          "isSensorCompensationEnabled", "enableSensorCompensation", "setCompassEnabled", "setGyroEnabled", "setGyroUpdateDelay",
                          "setOrientation", "setWakeLock", "showBuildSetup", "showRuntimeSetup", "nativeEnableTouchpad"})
        j.on(U + n, num(0));

    auto put = [this](char type) {
        return [this, type](JCall &c) -> uint64_t {
            std::string v = type == 's' ? c.str(1) : std::to_string(c.i(1));  // a float is kept as its bits
            std::lock_guard<std::mutex> lk(mx_);
            prefs_[c.str(0)] = {type, v};
            return 1;
        };
    };
    auto get = [this](char type) {
        return [this, type](JCall &c) -> uint64_t {
            std::lock_guard<std::mutex> lk(mx_);
            auto it = prefs_.find(c.str(0));
            bool have = it != prefs_.end() && it->second.type == type;
            if (type == 's') { if (have) return c.string(it->second.value); c.ret = c.o[1]; return 0; }
            return have ? static_cast<uint32_t>(std::stol(it->second.value)) : c.n[1];
        };
    };
    j.on(P + "SetInt", put('i'));
    j.on(P + "SetFloat", put('f'));
    j.on(P + "SetString", put('s'));
    j.on(P + "GetInt", get('i'));
    j.on(P + "GetFloat", get('f'));
    j.on(P + "GetString", get('s'));
    j.on(P + "HasKey", [this](JCall &c) -> uint64_t { std::lock_guard<std::mutex> lk(mx_); return prefs_.count(c.str(0)); });
    j.on(P + "DeleteKey", [this](JCall &c) -> uint64_t { std::lock_guard<std::mutex> lk(mx_); prefs_.erase(c.str(0)); return 0; });
    j.on(P + "DeleteAll", [this](JCall &) -> uint64_t { std::lock_guard<std::mutex> lk(mx_); prefs_.clear(); return 0; });
    j.on(P + "Sync", [this](JCall &) -> uint64_t { std::lock_guard<std::mutex> lk(mx_); prefs_save(); return 0; });
}

}  // namespace po
