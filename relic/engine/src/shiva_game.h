// PocketKiln – runs a 32-bit ShiVa3D (StoneTrip) Android game: libS3DClient.so with its pack S3DMain.smf. Does what the
// game's own Java classes (S3DRenderer, S3DSurfaceView, the activity) did: start-up, frames, touches, keys, sound and
// video, and GameStick's service, whose achievements are kept on the phone and whose shop and tables are offline.
#pragma once
#include "unity_game.h"

namespace po {

class ShivaGame : public UnityGame {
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
    void video_finished() override;

protected:
    bool start() override;
    void install_java() override;
    void audio_start() override {}

private:
    std::string renderer_;                         // "com/ubisoft/pop2/S3DRenderer"
    std::map<std::string, std::string> owner_;     // native method of the game's other classes -> its class
    JRef renderer_ref_;
    int pack_fd_ = -1;
    bool initialised_ = false, first_frame_ = false, movie_shown_ = false, context_ = false;
    std::string movie_;
    std::map<int, std::string> music_;
    std::map<int, bool> stick_;                    // d-pad keys held by a stick or hat
    std::set<std::string> done_;                   // achievements unlocked

    uint64_t engine(const char *name, const std::vector<uint32_t> &args = {}, JRef *object = nullptr) {
        return java_->call_native(main_->cpu(), renderer_, name, renderer_ref_, args, object);
    }
    bool has_own(const std::string &name);
    uint64_t own(const std::string &name, const std::vector<uint32_t> &args = {});  // a native of the game's activity
    uint32_t str(const std::string &s) { return java_->local(java_->string(s)); }
    void send_key(int code, bool down, int unicode);
    int media(const char *op, int id, const std::string &path = "", float volume = 1, bool loop = false, float pitch = 1) {
        return platform.media ? platform.media(op, id, path, volume, loop, pitch) : 0;
    }
};

}  // namespace po
