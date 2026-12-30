// PocketKiln - the ShiVa3D host (see shiva_game.h).
#include "shiva_game.h"

#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace po {

static uint32_t fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

bool ShivaGame::has_own(const std::string &name) {
    if (owner_.count(name)) return !owner_[name].empty();
    std::string prefix = renderer_.substr(0, renderer_.find_last_of('/') + 1);
    owner_[name] = "";
    for (auto &c : java_->known_classes)
        if (c.rfind(prefix, 0) == 0 && java_->has_native(c, name)) { owner_[name] = c; return true; }
    return false;
}
uint64_t ShivaGame::own(const std::string &name, const std::vector<uint32_t> &args) {
    return has_own(name) ? java_->call_native(main_->cpu(), owner_[name], name, nullptr, args) : 0;
}

bool ShivaGame::start() {
    Cpu &c = main_->cpu();
    try {
        for (const char *lib : {"libopenal.so", "libS3DClient.so"}) {
            uint32_t h = open_library(lib, c);
            if (!h) { rt.stop(StopReason::Exit, std::string("this game has no 32-bit ") + lib); return false; }
            if (gaddr f = rt.modules[h - 0x7F000001].find("JNI_OnLoad")) c.call(f, {java_->vm(), 0});
        }
    } catch (const std::exception &e) {
        rt.stop(StopReason::Exit, std::string("can't load the game's engine: ") + e.what());
        return false;
    }
    if (rt.stop_reason != StopReason::None) return false;
    for (auto &cls : java_->known_classes) {
        size_t s = cls.find_last_of('/');
        if (cls.substr(s + 1) == "S3DRenderer" && java_->has_native(cls, "engineInitialize")) renderer_ = cls;
    }
    if (renderer_.empty()) { rt.stop(StopReason::Exit, "this ShiVa game's start-up isn't one PocketKiln knows"); return false; }
    renderer_ref_ = java_->instance(renderer_);

    // the activity's part
    own("SetVersionCode", {str(version_name)});
    own("SetBuildType", {5});  // GameStick
    own("InitMobileSDK", {java_->local(activity_)});

    // the renderer's constructor
    for (const char *d : {"/cache", "/home", "/pack"}) ::mkdir((dir_ + d).c_str(), 0755);
    engine("engineSetCameraDeviceCount", {1});
    engine("engineSetCameraDeviceName", {0, str("Default")});
    engine("engineSetDeviceModel", {str(platform.model)});
    engine("engineSetSystemVersion", {str("4.4.2")});
    engine("engineSetSystemLanguage", {str(platform.language)});
    engine("engineSetDirectories", {str(dir_ + "/cache"), str(dir_ + "/home"), str(dir_ + "/pack")});
    engine("engineForceDefaultOrientation", {0});
    uint32_t off = 0, size = 0;
    if (apk_->stored("assets/S3DMain.smf", off, size)) {
        pack_fd_ = ::open(apk_path_.c_str(), O_RDONLY);
        JRef fd = java_->instance("java/io/FileDescriptor");
        fd->num["descriptor"] = static_cast<uint32_t>(pack_fd_);
        engine("engineSetPackFileDescriptor", {java_->local(fd), 0, off, 0, size, 0});
    } else if (apk_->has("assets/S3DMain.smf")) {  // compressed: unpacked once beside the saves
        std::string out = dir_ + "/pack/S3DMain.stk";
        std::vector<uint8_t> d = apk_->read("assets/S3DMain.smf");
        struct stat st{};
        if (::stat(out.c_str(), &st) != 0 || static_cast<size_t>(st.st_size) != d.size()) {
            FILE *f = std::fopen(out.c_str(), "wb");
            bool ok = f && std::fwrite(d.data(), 1, d.size(), f) == d.size();
            if (f && std::fclose(f)) ok = false;
            if (!ok) { rt.stop(StopReason::Exit, "there isn't room to unpack the game"); return false; }
        }
    }
    engine("engineSetLocationSupport", {0});
    engine("engineSetHeadingSupport", {0});
    engine("engineSetDeviceIPAddress", {str("")});
    engine("engineSetDeviceUUID", {str("00000000-0000-3000-8000-" + (platform.android_id + "000000000000").substr(0, 12))});
    done_.insert(platform.achievements_done.begin(), platform.achievements_done.end());
    return rt.stop_reason == StopReason::None;
}

void ShivaGame::surface(bool available, int width, int height) {
    if (!available) {
        if (surface_ok_ && egl.detach) egl.detach();
        surface_ok_ = false;
        return;
    }
    egl.width = width;
    egl.height = height;
    if (egl.attach && !egl.attach()) { rt.stop(StopReason::Exit, "the game's window could not be opened"); return; }
    if (!context_) engine("engineOnSurfaceCreated");  // the context outlives the window, so its pictures stay loaded
    context_ = true;
    resize(width, height);
    surface_ok_ = true;
}
void ShivaGame::resize(int width, int height) {
    egl.width = width;
    egl.height = height;
    engine("engineOnSurfaceChanged", {static_cast<uint32_t>(width), static_cast<uint32_t>(height)});
}

void ShivaGame::resume() {
    if (running_) return;
    running_ = true;
    if (!initialised_) return;
    engine("enginePause", {0});
    own("windowFocusChange", {1});
    media("resume_all", 0);
}
void ShivaGame::pause() {
    if (!running_) return;
    if (initialised_) {
        own("windowFocusChange", {0});
        engine("enginePause", {1});
        media("pause_all", 0);
    }
    prefs_save();
    running_ = false;
}

bool ShivaGame::frame() {
    run_queue();
    if (quit_ || rt.stop_reason != StopReason::None) return false;
    if (!running_ || !surface_ok_) return true;
    if (!initialised_) {
        engine("engineShutdown");
        engine("engineInitialize");
        initialised_ = true;
    }
    for (int tries = 0; tries < 1000 && rt.stop_reason == StopReason::None; tries++) {
        if (!(engine("engineRunOneFrame") & 0xff)) { quit_ = true; return false; }
        if (engine("engineGetOverlayMovieHasChanged") & 0xff) {
            JRef s;
            engine("engineGetOverlayMovie", {}, &s);
            std::string m = s ? s->text : "";
            if (m != movie_) {
                movie_ = m;
                rt.log("video: %s", m.empty() ? "stop" : m.c_str());
                if (m.empty()) { if (platform.stop_video) platform.stop_video(); }
                else if (platform.play_video) {
                    video_ = true;
                    platform.play_video({m.rfind("file://", 0) == 0 ? m.substr(7) : m, m.find("://") != std::string::npos && m.rfind("file://", 0) != 0, 0, 0, 0, 2, 1});
                } else video_finished();
            }
        }
        if (engine("engineGetWantSwapBuffers") & 0xff) break;
    }
    if (egl.present) egl.present();
    if (!first_frame_ && (engine("engineDidPassFirstFrame") & 0xff)) {
        first_frame_ = true;
        std::lock_guard<std::mutex> lk(mx_);
        bool pad = !pads_.empty();
        queue_.push_back([this, pad] { own("UpdateLuaConfig", {pad}); });
    }
    return !quit_ && rt.stop_reason == StopReason::None;
}

void ShivaGame::video_finished() {
    post([this] {
        video_ = false;
        engine("engineOnOverlayMovieStopped");
    });
}

// ---- input

void ShivaGame::touch(int action, int index, const std::vector<Touch> &pts, int64_t) {
    post([=, this] {
        if (!initialised_ || pts.empty()) return;
        bool lifted = false;
        if (pts.size() == 1) {
            std::vector<uint32_t> at = {fbits(pts[0].x), fbits(pts[0].y)};
            if (action == 0) engine("engineOnMouseButtonDown", at);
            else if (action == 1 || action == 3 || action == 6) { engine("engineOnMouseButtonUp", at); lifted = true; }
            else if (action == 2) engine("engineOnMouseMove", at);
        }
        std::vector<uint32_t> a(15, 0);
        if (!lifted && action != 3)
            for (size_t i = 0; i < pts.size() && i < 5; i++) {
                a[i * 3] = !(action == 6 && static_cast<int>(i) == index);
                a[i * 3 + 1] = fbits(pts[i].x);
                a[i * 3 + 2] = fbits(pts[i].y);
            }
        engine("engineOnTouchesChange", a);
    });
}

void ShivaGame::send_key(int code, bool down, int unicode) {
    if (code == 0) code = 82;
    if (down && code == 82) own("InformMenuKeyPress");
    if (code == 96) code = 23;        // A / the bottom button: select
    else if (code == 97) code = 255;  // B
    engine(down ? "engineOnKeyboardKeyDown" : "engineOnKeyboardKeyUp", {static_cast<uint32_t>(code), static_cast<uint32_t>(unicode)});
}
void ShivaGame::key(int, int action, int code, int unicode, int repeat, int64_t) {
    if (repeat) return;
    post([=, this] { if (initialised_) send_key(code, action == 0, unicode); });
}
void ShivaGame::joystick(int, const std::vector<std::pair<int, float>> &axes, int64_t) {
    // Android turned the stick and the d-pad into arrow keys for these games.
    float x = 0, y = 0;
    for (auto &a : axes) {
        if ((a.first == 0 || a.first == 15) && std::abs(a.second) > std::abs(x)) x = a.second;
        if ((a.first == 1 || a.first == 16) && std::abs(a.second) > std::abs(y)) y = a.second;
    }
    post([=, this] {
        if (!initialised_) return;
        const std::pair<int, bool> want[] = {{21, x < -0.5f}, {22, x > 0.5f}, {19, y < -0.5f}, {20, y > 0.5f}};
        for (auto &w : want) if (stick_[w.first] != w.second) { stick_[w.first] = w.second; send_key(w.first, w.second, 0); }
    });
}
void ShivaGame::pads(const std::vector<UnityPad> &p) {
    UnityGame::pads(p);
    bool any = !p.empty();
    post([this, any] { if (first_frame_) own("UpdateLuaConfig", {any}); });
}

// ---- the questions the engine and the game ask

void ShivaGame::install_java() {
    UnityGame::install_java();
    JavaWorld &j = *java_;
    for (const char *c : {"android/media/AudioTrack", "java/io/FileDescriptor", "android/view/ViewGroup", "android/widget/RelativeLayout",
                          "android/os/Looper", "android/app/NativeActivity", "java/util/TimeZone", "android/content/SharedPreferences$Editor"}) j.known_classes.insert(c);
    auto num = [](uint64_t v) { return [v](JCall &) -> uint64_t { return v; }; };

    // OpenAL's output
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

    // music and sounds by Android's own players
    j.on("onInitSound", num(1));
    j.on("onShutdownSound", [this](JCall &) -> uint64_t { media("sound_shutdown", 0); return 0; });
    j.on("onSuspendSound", num(0));
    j.on("onLoadSound", [this](JCall &c) -> uint64_t { return static_cast<uint32_t>(media("sound_load", 0, c.str(0))); });
    j.on("onUnloadSound", [this](JCall &c) -> uint64_t { media("sound_unload", c.i(0)); return 0; });
    j.on("onPlaySound", [this](JCall &c) -> uint64_t { int r = media("sound_play", c.i(0), "", c.f(1), c.i(2), c.f(3)); return static_cast<uint32_t>(r > 0 ? r : -1); });
    j.on("onPauseSound", [this](JCall &c) -> uint64_t { media("sound_pause", c.i(0)); return 0; });
    j.on("onResumeSound", [this](JCall &c) -> uint64_t { media("sound_resume", c.i(0)); return 0; });
    j.on("onStopSound", [this](JCall &c) -> uint64_t { media("sound_stop", c.i(0)); return 0; });
    j.on("onSetSoundVolume", [this](JCall &c) -> uint64_t { media("sound_volume", c.i(0), "", c.f(1)); return 0; });
    j.on("onSetSoundPitch", [this](JCall &c) -> uint64_t { media("sound_pitch", c.i(0), "", 1, false, c.f(1)); return 0; });
    j.on("onSetSoundLooping", [this](JCall &c) -> uint64_t { media("sound_loop", c.i(0), "", 1, c.i(1)); return 0; });
    j.on("onLoadMusic", [this](JCall &c) -> uint64_t {
        for (int i = 1; i < 64; i++) if (!music_.count(i)) { music_[i] = c.str(0); return static_cast<uint32_t>(i); }
        return 0;
    });
    j.on("onUnloadMusic", [this](JCall &c) -> uint64_t { music_.erase(c.i(0)); return 0; });
    j.on("onPlayMusic", [this](JCall &c) -> uint64_t {
        auto it = music_.find(c.i(0));
        return it == music_.end() ? static_cast<uint32_t>(-1) : static_cast<uint32_t>(media("music_play", 0, it->second, c.f(1), c.i(2)));
    });
    j.on("onStopMusic", [this](JCall &) -> uint64_t { media("music_stop", 0); return 0; });
    j.on("onPauseMusic", [this](JCall &) -> uint64_t { media("music_pause", 0); return 0; });
    j.on("onResumeMusic", [this](JCall &) -> uint64_t { media("music_resume", 0); return 0; });
    j.on("onSetMusicVolume", [this](JCall &c) -> uint64_t { media("music_volume", 0, "", c.f(1)); return 0; });

    j.on("onVibrate", [this](JCall &c) -> uint64_t { if (c.i(0) && platform.vibrate) platform.vibrate(200); return 0; });
    j.on("onOpenURL", [this](JCall &c) -> uint64_t { if (platform.open_url) platform.open_url(c.str(0)); return 0; });
    for (const char *n : {"onEnableAccelerometerUpdates", "onEnableHeadingUpdates", "onEnableLocationUpdates", "onEnableWakeLock", "onOpenCameraDevice",
                          "onCloseCameraDevice", "onNewCameraFrame", "areHeadingUpdatesSupported", "areLocationUpdatesSupported",
                          // news, sharing and stores: offline
                          "CanShowUrgentNews", "HasNewWebNews", "ShowUrgentNews", "ShowWebNews", "ShowInfoBadge", "HideInfoBadge", "IsConnectedToNetwork",
                          "LaunchAppRater", "ShowAlertInfo", "isGPGSSignedIn", "gpgsSignIn", "gpgsSignOut", "gpgSubmitScore", "displayGPGSLeaderboard", "runTimecheckBtDevice"})
        j.on(n, num(0));
    j.on("getMainActivity", [this](JCall &c) -> uint64_t { c.ret = activity_; return 0; });
    j.on("getMainLayout", [](JCall &c) -> uint64_t { c.ret = c.java.instance("android/widget/RelativeLayout"); return 0; });
    j.on("IsDeviceZeus", num(1));  // what the GameStick build always sets
    j.on("GetDevicedensity", num(3));
    // the publisher's library in the game
    auto text = [](const std::string &s) { return [s](JCall &c) -> uint64_t { c.ret = c.java.string(s); return 0; }; };
    j.on("getDeviceGameVersion", text(version_name));
    j.on("getCountry", text(platform.country));
    j.on("SetGameActivity", num(0));
    j.on("TimeZone.getDefault", [](JCall &c) -> uint64_t { c.ret = c.java.instance("java/util/TimeZone"); return 0; });
    j.on("TimeZone.getID", text("GMT"));
    j.on("GetDiagonalScreenSize", [](JCall &) -> uint64_t { double d = 6.8; uint64_t u; std::memcpy(&u, &d, 8); return u; });
    j.on("GetDeviceLanguage", [this](JCall &) -> uint64_t {
        const char *l[] = {"eng", "fra", "deu", "ita", "spa", "por", "rus", "jpn", "zho", "kor", "ara", "tur"};
        for (uint32_t i = 0; i < 12; i++) if (platform.locale_iso3 == l[i]) return i == 8 && platform.country != "CN" ? 0 : i;
        return 0;
    });

    // GameStick's service. The shop and score tables are gone, and say so; achievements are kept on the phone.
    auto fails = [this](const char *native) { std::string n = native; return [this, n](JCall &) -> uint64_t { post([this, n] { own(n, {static_cast<uint32_t>(-1)}); }); return 0; }; };
    j.on("getItemsList", fails("resultStatus"));
    j.on("startPurchase", fails("resultStatus"));
    for (const char *n : {"leaderBoardScores", "leaderBoardMyScore", "leaderBoardSaveScore"}) j.on(n, fails("setLeaderBoardFetchReqStatus"));
    auto send_all = [this] {
        uint32_t i = 0;
        for (auto &id : done_) own("achievementStatus", {str(id), 1, i++});
        own("setAchievemeGetReqStatus", {0});
    };
    j.on("getAllAchievements", [this, send_all](JCall &) -> uint64_t { post(send_all); return 0; });
    auto unlock = [this, send_all](JCall &c) -> uint64_t {
        std::string id = c.str(0);
        rt.log("achievement: %s", id.c_str());
        done_.insert(id);
        achievement(id, 100, true);
        post(send_all);
        return 0;
    };
    j.on("setAchievementCompleted", unlock);
    j.on("gpgsUnlockAchievement", unlock);
    j.on("displayGPGSAchievement", [this](JCall &) -> uint64_t { if (platform.show_achievements) platform.show_achievements(); return 0; });
}

}  // namespace po
