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

/**
 * Fills a screen (wide = its width by its height) with a camera's picture that is upright when the phone is held as it was
 * made to be (narrow = that picture's width by its height). turn: quarters that the phone is turned from there (Android's
 * rotation). The place in the picture, from its middle, is (dot(s, m.xy), dot(s, m.zw)) for s on the screen from its middle.
 */
inline void cover(int turn, float wide, float narrow, float *m) {
    bool side = turn & 1;
    float w = side ? 1 : wide, h = side ? wide : 1, k = std::fmax(w / narrow, h);     // what the picture must cover, upright; its height then
    float pw = narrow * k, ph = k, s = turn == 1 || turn == 0 ? 1.f : -1.f;
    if (side) { m[0] = 0; m[1] = s / pw; m[2] = -s * wide / ph; m[3] = 0; }
    else { m[0] = s * wide / pw; m[1] = 0; m[2] = 0; m[3] = s / ph; }
}

struct Pose { Q q; V3 p; };
inline Pose operator*(Pose a, Pose b) { return {a.q * b.q, a.p + rot(a.q, b.p)}; }
inline Pose inverse(Pose a) { Q c = conj(a.q); return {c, rot(c, a.p * -1.f)}; }

enum Button : uint32_t {   // the same numbers as VrControls.java
    TRIGGER_L = 1, TRIGGER_R = 2, GRIP_L = 4, GRIP_R = 8, BTN_A = 16, BTN_B = 32, BTN_X = 64, BTN_Y = 128,
    BTN_MENU = 256, CLICK_L = 512, CLICK_R = 1024, JUMP = 2048, CLIMB = 4096
};
enum Style { STICKS = 0, ARMS = 1, HANDS = 2 };   // how the game is played: thumbstick, pushing off with the hands, or bare hands over a small world in front of you

struct Hand {
    Pose aim, grip;             // in the room (floor = 0)
    V3 speed;
    float trigger = 0, squeeze = 0;
    bool tracked = true;
};
/** A bare hand: where its wrist is, how far thumb and forefinger are together (1 = touching), and where it points. */
struct Bare {
    Pose wrist;
    float pinch = 0;
    bool pointing = false;      // only while it clicks something: a hand at rest must not point at a button by chance
    Pose ray;
    bool menu = false;
};
struct Frame {
    Pose head;
    bool bare = false;          // no controllers: bareHand counts, hand doesn't
    Bare bareHand[2];
    Hand hand[2];               // 0 left, 1 right
    float stick[2][2] = {};
    uint32_t buttons = 0;
};

class Controls {
public:
    // ---- told by the touch screen (any thread)
    void style(int s) { std::lock_guard<std::mutex> l(m); if (s == HANDS && mode != HANDS) yaw = 0, pitch = DOWN; mode = s; }   // a small world is looked at from above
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
    /** Bare hands: every finger on the screen as it is (what: 0 down, 1 moved, 2 up, 3 taken away). See touchHands(). */
    void finger(int id, int what, float x, float y);
    void speed(float s) { std::lock_guard<std::mutex> l(m); turnSpeed = s; }

    /** Something the hands are for (the room's metres; half = half its size). */
    struct Thing { V3 c, half; };
    static constexpr int MOST = 12;
    /** All of them, if the game could be asked; n = 0: it couldn't, or there are none now. */
    void targets(const Thing *t, int n) { std::lock_guard<std::mutex> l(m); many = n < MOST ? n : MOST; for (int i = 0; i < many; ++i) things[i] = t[i]; }
    /** What a thing is carried to (planets): it goes to their depth when it's in front of them or behind them on the picture. */
    static constexpr int SPOTS = 24;
    void spots(const V3 *p, int n) { std::lock_guard<std::mutex> l(m); spotted = n < SPOTS ? n : SPOTS; for (int i = 0; i < spotted; ++i) spot[i] = p[i]; }
    /** The middle of the small world the head moves round. */
    void middle(V3 p) { std::lock_guard<std::mutex> l(m); centre = p; }
    bool bare() { std::lock_guard<std::mutex> l(m); return mode == HANDS; }

    // ---- the game's side, once a frame
    const Frame& step(float dt);

    static constexpr float HEAD = 1.6f;   // metres above the floor
private:
    struct Reach { bool on = false, seen = false; float x = 0, y = 0, out = 0; };
    struct Tap { float t = -1, x = 0, y = 0; };
    struct Cam { bool seen = false; V3 p; Q q; float trigger = 0, squeeze = 0, age = 9; };
    /** A finger on the screen while the hands are bare. */
    struct Touch { int id = -1; float x = 0, y = 0, x0 = 0, y0 = 0, age = 0; bool gone = false, moved = false, on = false; int hand = -1, thing = -1; };
    struct Grip { V3 at, to, start, from, about; V3 thing; float pinch = 0, hover = 0, shut = 0, deeper = 1, less = 1, depth = 0; bool want = false, busy = false; };   // to = about + (the finger's place - from) * less
    struct Click { float t = -1, x = 0, y = 0; };
    const Frame &stepHands(float dt, uint32_t b);
    V3 onPlane(float x, float y, float depth) const;
    V3 eye() const { return pivot + pan + rot(yawPitch(yaw, pitch), {0, 0, dist}); }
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
    Touch touches[2];
    Thing things[MOST];
    V3 spot[SPOTS];
    int many = 0, spotted = 0;
    Grip grip[2];
    Click click;
    V3 centre{0, HEAD - .22f, -.45f}, pivot = centre;   // where such games put their world for somebody who sits: then they and we agree
    V3 pan, panTo, lastThing;            // looking at something beside the middle
    float dist = DIST, turnSpeed = 1, apart = 0, midX = 0, midY = 0;
    static constexpr float DIST = .501f, DOWN = -.4547f;    // from the eyes to the middle of a small world, and how far down that is
    Frame f;
    bool first = true;
};

}
