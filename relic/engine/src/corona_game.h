// PocketKiln – runs a 32-bit Corona SDK Android game: libcorona.so with its Lua, sound and picture libraries. Does what
// Corona's own Java classes (CoronaRuntime, Controller, NativeToJavaBridge, InputHandler) did: start-up, the frame
// timer, touches, keys and controllers, pictures and text, and the modules games load from Java - GameStick's service
// (saves kept on the phone; shop and tables offline) and network requests, which fail as they do without a connection.
#pragma once
#include "unity_game.h"

namespace po {

class CoronaGame : public UnityGame {
public:
    using UnityGame::UnityGame;
    void surface(bool available, int width, int height) override;
    void resize(int width, int height) override;
    void resume() override;
    void pause() override;
    bool frame() override;
    void touch(int action, int index, const std::vector<Touch> &points, int64_t time_ms) override;
    void key(int device, int action, int code, int unicode, int repeat, int64_t time_ms) override;
    void joystick(int device, const std::vector<std::pair<int, float>> &axes, int64_t time_ms) override;
    void pads(const std::vector<UnityPad> &p) override;
    void alert_result(int button) override;
    void video_finished() override;

protected:
    bool start() override;
    void install_java() override;
    void audio_start() override {}

    JRef runtime_;
    uint64_t bridge_ = 0;
    gaddr lua_ = 0;                                // the game's lua_State
    bool context_ = false, resumed_ = false, swap_ = false, multitouch_ = false;
    int64_t interval_us_ = 33333, next_us_ = 0;
    std::map<std::string, std::string> meta_;      // the manifest's meta-data
    std::map<std::string, int> sounds_;
    std::map<int, int> sound_of_;                  // Corona's sound number -> the player's
    int video_listener_ = 0;

    // touches
    struct Finger { int x, y, x0, y0; };
    std::map<int, Finger> fingers_;
    int taps_ = 0, tap_x_ = 0, tap_y_ = 0;
    int64_t tap_time_ = 0;

    // controllers: Corona's number for each (from 1), by Android's
    std::map<int, int> device_no_;
    std::map<int, UnityPad> known_;
    std::map<std::pair<int, int>, float> axis_;
    std::set<std::pair<int, int>> held_;           // keys down, by controller
    void send_key(int device, int code, bool down);

    // A native of JavaToNativeShim: the bridge comes first; more arguments follow as 32-bit words.
    uint64_t shim(const char *name, std::vector<uint32_t> args = {}, JRef *object = nullptr);
    uint32_t str(const std::string &s) { return java_->local(java_->string(s)); }
    uint64_t lua(const char *fn, const std::vector<uint32_t> &args = {});  // liblua's own C API, on lua_
    void lua_string(const std::string &s);
    void lua_number(double v);
    bool lua_run(const std::string &code, const char *name, int results, gaddr argument = 0);  // argument: a C function for the chunk
    void describe(int device);
    std::vector<uint8_t> file(const std::string &path);  // a file of the game (an asset) or a full path
    std::string on_disk(const std::string &asset);       // the same as a real file, unpacked if need be
    bool load_bitmap(JCall &c);
    uint64_t copy_bitmap(uint64_t target, const UnityPlatform::Picture &p, bool alpha, float scale);
    int system_info(const std::string &key);
    int media(const char *op, int id, const std::string &path = "", float volume = 1, bool loop = false) {
        return platform.media ? platform.media(op, id, path, volume, loop, 1) : 0;
    }
};

}  // namespace po
