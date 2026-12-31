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
    std::function<void()> stop_video;
    // The scene the game has moved to (its number in the game's build; -1 unknown).
    std::function<void(int)> scene;
    // Draw at this size, scaled up to the screen (0, 0: the screen's own). resize() follows once the window has changed.
    std::function<void(int width, int height)> set_screen_size;
    // Achievements: progress in percent, to add to what there was or (absolute) to set. 100 unlocks.
    std::function<void(const std::string &id, float percent, bool absolute)> achievement;
    std::function<void()> show_achievements;
    std::vector<std::string> achievements_done;  // ids unlocked before
    // Sound files played by Android's players (MediaPlayer, SoundPool): "load", "play", "stop", "pause", ... on number `id`.
    std::function<int(const std::string &op, int id, const std::string &path, float volume, bool loop, float pitch)> media;
    // Pictures and text, drawn by Android: RGBA with the colours multiplied by the alpha, or (text) the alpha alone.
    struct Picture { int width = 0, height = 0; bool alpha_only = false; std::vector<uint8_t> pixels; };
    std::function<bool(const std::vector<uint8_t> &file, int sample, Picture &out)> decode_picture;  // sample: 1, 2, 4.. times smaller
    struct Text { std::string text, font, font_file; float size; bool bold; int wrap, clip_width, clip_height; std::string align; };
    std::function<bool(const Text &, Picture &out)> draw_text;
    // A message with buttons over the game; alert_result() has the answer (-1: dismissed).
    std::function<void(const std::string &title, const std::string &text, const std::vector<std::string> &buttons)> show_alert;
    // A checksum of data ("MD5", "SHA-1", ...), or with a key its HMAC; empty if there is no such kind.
    std::function<std::vector<uint8_t>(const std::string &kind, const std::string &key, const std::vector<uint8_t> &data)> digest;
    std::function<void(int ms)> vibrate;
    std::function<void(const std::string &url)> open_url;
    std::function<void(const std::string &text, int type, bool multiline, bool secure, const std::string &hint)> show_keyboard;
    std::function<void()> hide_keyboard;
    std::string model = "Android", manufacturer = "Google", android_id = "0123456789abcdef", language = "en", country = "GB", locale_iso3 = "eng";
    int sdk = 19, dpi = 320, heap_mb = 512;
};

// The Unity host is also the base for other engines' hosts (shiva_game.h): everything that isn't about Unity's own
// classes - files, libraries, Android's answers, preferences, controllers - is the same for them.
class UnityGame {
public:
    UnityGame(std::string apk, std::string data_dir);
    virtual ~UnityGame();

    Runtime rt;
    UnityEgl egl;
    UnityPlatform platform;
    std::function<void(Runtime &)> gl_setup;  // registers OpenGL ES
    std::string package = "com.unity.game";
    int version_code = 1;
    std::string version_name = "1.0";

    // Everything below up to "any thread" is called on one thread, the game's main thread.
    bool boot();
    virtual void surface(bool available, int width, int height);  // a new window, or none
    virtual void resize(int width, int height);                   // the same window at another size
    // The view the window fills on the screen, in the units touches come in. The window can be smaller (setScreenSize).
    void view_size(int width, int height) { view_w_ = width; view_h_ = height; }
    virtual void resume();
    virtual void pause();
    virtual bool frame();  // one game frame; false when the game has ended or stopped
    void close();

    // Any thread.
    struct Touch { int id; float x, y, pressure; };
    virtual void touch(int action, int index, const std::vector<Touch> &points, int64_t time_ms);  // Android action codes
    virtual void key(int device, int action, int code, int unicode, int repeat, int64_t time_ms);
    virtual void joystick(int device, const std::vector<std::pair<int, float>> &axes, int64_t time_ms);
    virtual void pads(const std::vector<UnityPad> &p);
    void text_input(const std::string &text, bool done, bool canceled);
    virtual void video_finished();
    virtual void alert_result(int) {}
    bool video_playing() const { return video_; }
    bool wants_quit() const { return quit_; }

protected:
    virtual bool start();  // after the common part of boot(): load the engine and start it

    std::string apk_path_, dir_;
    std::unique_ptr<Apk> apk_;
    std::unique_ptr<JavaWorld> java_;
    std::unique_ptr<GuestThread> main_;
    JRef player_, activity_, fmod_, surface_ref_;
    std::atomic<bool> quit_{false}, video_{false};
    bool running_ = false, surface_ok_ = false;
    int view_w_ = 0, view_h_ = 0;
    int scene_ = -1;
    uint32_t frames_ = 0;
    gaddr scene_method_ = 0, mono_invoke_ = 0, mono_unbox_ = 0;
    int loaded_scene();

    std::mutex mx_;
    std::deque<std::function<void()>> queue_;  // work for the main thread
    std::vector<UnityPad> pads_;

    std::thread audio_;
    std::atomic<bool> audio_run_{false};
    virtual void audio_start();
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
    virtual void install_java();
    void install_audio_track();  // android.media.AudioTrack, for engines whose OpenAL plays through it
    // An achievement the game reports: its id there, and the progress added (or set) in percent.
    void achievement(const std::string &id, float percent, bool absolute = false) { if (platform.achievement) platform.achievement(id, percent, absolute); }
    void install_reflection();

    // Unity 4.2 and older (unity_old.cpp)
    bool old_ = false, old_context_ = false;
    int old_loaded_ = 0;  // 0 nothing, 1 the splash screen was drawn, 2 the game is loaded
    bool start_old();
    void surface_old(bool available, int width, int height);
    bool frame_old();
    void touch_old(int action, int index, const std::vector<Touch> &points, int64_t time_ms);
    void key_old(int device, int action, int code, int unicode);
    void joystick_old(int device, const std::vector<std::pair<int, float>> &axes);
    void install_java_old();
    int setting(const std::string &name, int def);
    std::vector<int> axes_of(int device), pad_ids();

    void write_proc_files();
    std::string map_path(const std::string &p);
    JRef device_ref(int id);
    JRef list(std::vector<JRef> items);
};

}  // namespace po
