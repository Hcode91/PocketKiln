// PocketKiln – runs a 32-bit Unity Android game (libunity.so + libmono.so, Unity 4) on a 64-bit phone: what Unity's
// own Java classes (UnityPlayer, FMODAudioDevice, WWW, ...) do on Android is done here.
#pragma once
#include "apk.h"
#include "unity_egl.h"
#include "unity_java.h"
#include "unity_threads.h"

#include <deque>
#include <thread>

namespace po {

struct UnityPad {  // a connected controller
    int id = 0;
    std::string name, descriptor;
    int sources = 0x01000611;  // joystick, gamepad, d-pad and buttons
    struct Axis { int axis; float min, max, flat, fuzz; };
    std::vector<Axis> axes;
};

struct UnityPlatform {
    // Sound: 16-bit stereo; write() blocks until the sound is queued.
    std::function<bool(int rate, int frames)> audio_open;
    std::function<void(const int16_t *, int frames)> audio_write;
    std::function<void()> audio_close;
    // A full-screen video from the game's assets (or a file path); the game waits until video_finished().
    struct Video { std::string path; bool url; uint32_t offset, length; uint32_t background; int control, scaling; };  // length 0: whole file
    std::function<void(const Video &)> play_video;
    std::function<void(int ms)> vibrate;
    std::function<void(const std::string &url)> open_url;
    std::function<void(const std::string &text, int type, bool multiline, bool secure, const std::string &hint)> show_keyboard;
    std::function<void()> hide_keyboard;
    std::string model = "Android", manufacturer = "Google", android_id = "0123456789abcdef", language = "en", country = "GB", locale_iso3 = "eng";
    int sdk = 19, dpi = 320, heap_mb = 512;
};

class UnityGame {
public:
    UnityGame(std::string apk, std::string data_dir);
    ~UnityGame();

    Runtime rt;
    UnityEgl egl;
    UnityPlatform platform;
    std::function<void(Runtime &)> gl_setup;  // registers OpenGL ES
    std::string package = "com.unity.game";
    int version_code = 1;

    // Everything below up to "any thread" is called on one thread, the game's main thread.
    bool boot();
    void surface(bool available, int width, int height);  // a new window, or none
    void resize(int width, int height);                   // the same window at another size
    void resume();
    void pause();
    bool frame();  // one game frame; false when the game has ended or stopped
    void close();

    // Any thread.
    struct Touch { int id; float x, y, pressure; };
    void touch(int action, int index, const std::vector<Touch> &points, int64_t time_ms);  // Android action codes
    void key(int device, int action, int code, int unicode, int repeat, int64_t time_ms);
    void joystick(int device, const std::vector<std::pair<int, float>> &axes, int64_t time_ms);
    void pads(const std::vector<UnityPad> &p);
    void text_input(const std::string &text, bool done, bool canceled);
    void video_finished();
    bool video_playing() const { return video_; }
    bool wants_quit() const { return quit_; }

private:
    std::string apk_path_, dir_;
    std::unique_ptr<Apk> apk_;
    std::unique_ptr<JavaWorld> java_;
    std::unique_ptr<GuestThread> main_;
    JRef player_, activity_, fmod_, surface_ref_;
    std::atomic<bool> quit_{false}, video_{false};
    bool running_ = false, surface_ok_ = false;

    std::mutex mx_;
    std::deque<std::function<void()>> queue_;  // work for the main thread
    std::vector<UnityPad> pads_;

    std::thread audio_;
    std::atomic<bool> audio_run_{false};
    void audio_start();
    void audio_stop();
    void audio_main();

    struct Pref { char type; std::string value; };
    std::map<std::string, Pref> prefs_;
    void prefs_load();
    void prefs_save();

    std::map<std::string, uint32_t> libs_;  // loaded libraries: name -> handle
    uint32_t open_library(const std::string &path, Cpu &c);
    void run_constructors(size_t from, Cpu &c);

    uint64_t native(const char *name, const std::vector<uint32_t> &args = {}) { return java_->call_native(main_->cpu(), "com/unity3d/player/UnityPlayer", name, player_, args); }
    void post(std::function<void()> f) { std::lock_guard<std::mutex> lk(mx_); queue_.push_back(std::move(f)); }
    void run_queue();
    void inject(const JRef &event);
    void install_libdl();
    void install_java();
    void install_reflection();
    void write_proc_files();
    std::string map_path(const std::string &p);
    JRef device_ref(int id);
    JRef list(std::vector<JRef> items);
};

}  // namespace po
