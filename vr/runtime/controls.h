// Turns touches (or hands seen by the camera) into the head and hand positions a VR game expects.
// No Android or OpenXR in here, so it is tested on a computer (vr/tests).
#pragma once
#include <cmath>
#include <cstdint>
#include <mutex>

namespace vr {

struct V3 { float x = 0, y = 0, z = 0; };
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float len(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 norm(V3 a) { float l = len(a); return l > 1e-6f ? a * (1 / l) : V3{0, 0, -1}; }
inline V3 mix(V3 a, V3 b, float t) { return a + (b - a) * t; }

struct Q { float x = 0, y = 0, z = 0, w = 1; };
inline Q operator*(Q a, Q b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
inline Q conj(Q q) { return {-q.x, -q.y, -q.z, q.w}; }
inline V3 rot(Q q, V3 v) { V3 u{q.x, q.y, q.z}; V3 t = cross(u, v) * 2; return v + t * q.w + cross(u, t); }
inline Q axis(V3 a, float r) { float s = std::sin(r / 2); return {a.x * s, a.y * s, a.z * s, std::cos(r / 2)}; }
inline Q yawPitch(float yaw, float pitch) { return axis({0, 1, 0}, yaw) * axis({1, 0, 0}, pitch); }
/** The turn that points -Z along d, with no roll. */
inline Q facing(V3 d) { d = norm(d); return yawPitch(std::atan2(-d.x, -d.z), std::asin(std::fmax(-1.f, std::fmin(1.f, d.y)))); }

struct Pose { Q q; V3 p; };
inline Pose operator*(Pose a, Pose b) { return {a.q * b.q, a.p + rot(a.q, b.p)}; }
inline Pose inverse(Pose a) { Q c = conj(a.q); return {c, rot(c, a.p * -1.f)}; }

enum Button : uint32_t {   // the same numbers as VrControls.java
    TRIGGER_L = 1, TRIGGER_R = 2, GRIP_L = 4, GRIP_R = 8, BTN_A = 16, BTN_B = 32, BTN_X = 64, BTN_Y = 128,
    BTN_MENU = 256, CLICK_L = 512, CLICK_R = 1024, JUMP = 2048, CLIMB = 4096
};
enum Style { STICKS = 0, ARMS = 1 };   // how the game is walked: thumbstick, or pushing off with the hands

struct Hand {
    Pose aim, grip;             // in the room (floor = 0)
    V3 speed;
    float trigger = 0, squeeze = 0;
    bool tracked = true;
};
struct Frame {
    Pose head;
    Hand hand[2];               // 0 left, 1 right
    float stick[2][2] = {};
    uint32_t buttons = 0;
};

class Controls {
public:
    // ---- told by the touch screen (any thread)
    void style(int s) { std::lock_guard<std::mutex> l(m); mode = s; }
    void tapClicks(bool b) { std::lock_guard<std::mutex> l(m); clicks = b; }
    void move(float x, float y) { std::lock_guard<std::mutex> l(m); mx = x; my = y; }
    void turnStick(float x, float y) { std::lock_guard<std::mutex> l(m); rx = x; ry = y; }
    void look(float dyaw, float dpitch);
    void press(uint32_t b, bool down) { std::lock_guard<std::mutex> l(m); buttons = down ? buttons | b : buttons & ~b; if (down) pressed |= b; }
    /** A finger held on the picture: that hand goes there (x, y from -1 to 1, right and up). */
    void reach(int hand, bool on, float x, float y);
    /** A quick tap on the picture: touch or click what is there. */
    void tap(int hand, float x, float y);
    /** Camera hands: where the hand is from the head (metres, right/up/back), which way it points, how closed it is. */
    void cameraHand(int hand, bool seen, V3 fromHead, Q turn, float trigger, float squeeze);
    void camera(bool on) { std::lock_guard<std::mutex> l(m); cam = on; }
    void view(float tanHalfWidth, float tanHalfHeight) { std::lock_guard<std::mutex> l(m); tw = tanHalfWidth; th = tanHalfHeight; }
    void release();             // every finger is up (the game was left)

    // ---- the game's side, once a frame
    const Frame& step(float dt);

    static constexpr float HEAD = 1.6f;   // metres above the floor
private:
    struct Reach { bool on = false, seen = false; float x = 0, y = 0, out = 0; };
    struct Tap { float t = -1, x = 0, y = 0; };
    struct Cam { bool seen = false; V3 p; Q q; float trigger = 0, squeeze = 0, age = 9; };
    V3 ray(float x, float y) const;
    V3 armTarget(int h, float dt);
    std::mutex m;
    int mode = STICKS;
    bool clicks = true, cam = false;
    float mx = 0, my = 0, rx = 0, ry = 0, yaw = 0, pitch = 0, tw = 1.1f, th = .55f;
    uint32_t buttons = 0, pressed = 0;
    Reach reaching[2];
    Tap taps[2];
    Cam seen[2];
    V3 local[2] = {{-.2f, -.35f, -.35f}, {.2f, -.35f, -.35f}};   // hands from the head, turned with the body
    float phase = 0, climb = 0, climbTime = 0, jump = -1, jumpWait = 0, moving = 0, again = .3f, lastYaw = 0, lift[2] = {-1, -1};
    int other = 0;
    float wx = 0, wz = 0;            // which way the hands push, and how far (1 = a full push)
    Frame f;
    bool first = true;
};

}
