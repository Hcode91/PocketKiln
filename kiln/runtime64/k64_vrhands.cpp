// PocketKiln 64-bit runtime - a player for VR games without a headset: touch controls into head and hand movement.
// SPDX-License-Identifier: MIT
//
// The stand-in headset (k64_openvr.cpp) takes a head and two hands. This works them out each frame from what a player
// can say on a touch screen: walk, look, duck, lean, guard, and throw a punch - straight, hook or uppercut - or touch
// the point tapped. The hands really travel (out, through and back in about a third of a second), since VR games
// judge a hit by the glove's speed and direction. With the camera controls the app gives the hands itself.
#include "k64_host.h"
#include "platform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace k64 {

void vr_set_pose(int dev, const float* m, const float* v, const float* w);   // k64_openvr.cpp
void vr_view_tangents(float* x, float* y);

namespace {
struct V3 { float x = 0, y = 0, z = 0; };
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
V3 mix(V3 a, V3 b, float t) { return a + (b - a) * t; }
float clampf(float v, float lo, float hi) { return std::min(hi, std::max(lo, v)); }
float smooth(float t) { t = clampf(t, 0, 1); return t * t * (3 - 2 * t); }
float toward(float a, float b, float step) { return a < b ? std::min(b, a + step) : std::max(b, a - step); }

// which way the knuckles point, beside where the body faces (radians, left and up positive)
struct Aim { float yaw = 0, pitch = 0; };
struct Punch { bool on = false; int type = 0; bool hold = false; float t = 0; float yaw = 0, pitch = 0, reach = 0; V3 point, push, near; V3 stop[3]; int stops = 0; };   // a tap's, in the play area: where to, the way in, and where on the finger's line it starts
enum { STRAIGHT = 0, HOOK = 1, UPPERCUT = 2, TOUCH = 3 };
const float WAND = 1.05f;              // radians the controller points up from the knuckles
const V3 HAND{0.037f, 0.023f, 0.136f}; // the hand in the controller's space (right hand)
const float LOOK = 0.0015f;             // radians a mouse count
enum { GUARD = 1, DUCK = 2, LEAN_L = 4, LEAN_R = 8 };

std::mutex g_mu;
float g_mx = 0, g_my = 0;                 // the stick, -1..1 (right, forward)
float g_yaw = 0, g_pitch = 0;             // where the head looks (radians, left and up positive)
int g_held = 0;
V3 g_at;                                  // where the player stands, metres from the play area's middle
float g_duck = 0, g_lean = 0, g_guard = 0;
float g_height = 1.7f, g_half = 1.25f;    // eye height; how far from the middle the player may walk
Punch g_punch[2];
bool g_camera = false;                    // the app gives the poses itself (camera controls)
V3 g_nudge{0.02f, -0.12f, 0};           // from the point of a glove that touches to where the hand has to be (measured)
V3 g_last[3], g_head{0, 1.7f, 0};
bool g_have_last = false;

// the hands relative to the head, in the direction the body faces (x right, y up, z back), left hand first
// Menus in VR games hang in the air at the front of the play area, and are pressed by pushing a hand into them. A tap goes
// to where the finger's line meets that: up to the point, then straight in, so what's touched is what was under the
// finger; the body goes along as far as the arm needs. Facing another way: a step along the finger's line.
const float PANEL = 0.90f;             // metres from the middle to the panels
const float ARM = 0.66f;
// where the hand is [t] seconds into a tap, in the play area, from [rest]; *done when it's over
struct Punch;
V3 tap_at(const Punch& p, V3 rest, bool* done);
const V3 REST[2] = {{-0.17f, -0.24f, -0.30f}, {0.19f, -0.27f, -0.25f}};
const V3 COVER[2] = {{-0.115f, -0.15f, -0.27f}, {0.115f, -0.15f, -0.26f}};

V3 yawed(V3 p, float yaw) { float c = std::cos(yaw), s = std::sin(yaw); return {p.x * c + p.z * s, p.y, -p.x * s + p.z * c}; }

// where a hand is [t] seconds into a punch; *done when it's over
V3 punch_at(Punch& p, int hand, V3 from, Aim* aim_out, bool* done) {
    const float side = hand ? 1.0f : -1.0f;
    const float cy = std::cos(p.yaw), sy = std::sin(p.yaw), cp = std::cos(p.pitch), sp = std::sin(p.pitch);
    const V3 dir{-sy * cp, sp, -cy * cp};
    const float reach = p.reach > 0 ? p.reach : 0.70f;
    float out = 0.12f, stay = 0.03f, back = 0.20f;
    // the fist turns the way it's going, and back
    {
        const float wind = p.type == HOOK || p.type == UPPERCUT ? 0.10f : 0.0f, o = p.type == TOUCH ? 0.26f : wind + 0.10f;
        const float hold = p.type == TOUCH ? (p.hold ? 1.95f * (float)p.stops : 2.1f) : wind + 0.16f;
        const float k = p.t < hold ? smooth(p.t / (o * 0.7f)) : 1 - smooth((p.t - hold) / 0.2f);
        const Aim to = p.type == HOOK ? Aim{p.yaw + side * 1.15f, p.pitch * 0.5f} : p.type == UPPERCUT ? Aim{p.yaw, 1.1f} : Aim{p.yaw, p.pitch};
        aim_out->yaw += (to.yaw - aim_out->yaw) * k;
        aim_out->pitch += (to.pitch - aim_out->pitch) * k;
    }
    V3 a = from, b, c;
    if (p.type == HOOK) {           // round from the side, through the middle
        V3 aim = dir * 0.50f;
        a = V3{side * 0.46f, aim.y - 0.02f, -0.26f};
        b = V3{side * 0.30f + aim.x * 0.5f, aim.y, -0.52f};
        c = V3{-side * 0.14f + aim.x, aim.y, -0.46f};
        out = 0.13f;
    } else if (p.type == UPPERCUT) { // from below, up in front
        V3 aim = dir * 0.46f;
        a = V3{side * 0.16f, -0.52f, -0.22f};
        b = V3{side * 0.10f + aim.x * 0.6f, -0.34f, -0.44f};
        c = V3{side * 0.02f + aim.x, aim.y + 0.06f, -0.46f};
        out = 0.13f;
    } else {
        c = dir * reach;
        b = mix(a, c, 0.5f);
    }
    const float wind = p.type == HOOK || p.type == UPPERCUT ? 0.10f : 0.0f;
    float t = p.t;
    if (t < wind) return mix(from, a, smooth(t / wind));
    t -= wind;
    if (t < out) {                  // quickening all the way to the target
        float u = std::pow(t / out, 1.35f);
        return mix(mix(a, b, u), mix(b, c, u), u);
    }
    t -= out;
    if (t < stay) return c;
    t -= stay;
    if (t < back) return mix(c, from, smooth(t / back));
    *done = true;
    return from;
}

// Things that hang in the air and want a hand held on them for a second (the config's "vr_spots": KILN_VR_SPOTS,
// "x,y,z;..." in the play area, metres): a tap on one, or on the thing just below the point, goes there and waits, and so on to the
// next if there are more on the finger's line (which of them is there now isn't known).
const std::vector<V3>& spots() {
    static const std::vector<V3> v = [] {
        std::vector<V3> out;
        for (const char* p = std::getenv("KILN_VR_SPOTS"); p && *p;) {
            V3 a;
            int n = 0;
            if (std::sscanf(p, "%f,%f,%f%n", &a.x, &a.y, &a.z, &n) != 3) break;
            out.push_back(a);
            p += n;
            if (*p == ';') ++p;
        }
        return out;
    }();
    return v;
}
void spots_on(V3 eye, V3 d, Punch* p) {
    auto away = [&](V3 s) { const V3 to = s - eye; return std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z); };
    for (const V3& s : spots()) {
        bool hit = false;
        for (float up : {0.0f, -0.10f}) {
            const V3 to = s + V3{0, up, 0} - eye;
            const float m = away(s + V3{0, up, 0});
            // (within 8 degrees; not at about the distance menus are looked at from, where a panel hangs in the same place)
            if (m > 0.3f && m < 3.0f && (m < 1.3f || m > 1.5f) && (to.x * d.x + to.y * d.y + to.z * d.z) / m > 0.990f) hit = true;
        }
        if (hit && p->stops < 3) p->stop[p->stops++] = s;
    }
    std::sort(p->stop, p->stop + p->stops, [&](V3 a, V3 b) { return away(a) < away(b); });
    p->hold = p->stops > 0;
}

V3 tap_at(const Punch& p, V3 rest, bool* done) {
    if (p.hold) {
        const float go = 0.35f, stay = 1.6f, back = 0.3f;
        float t = p.t;
        V3 from = rest;
        for (int k = 0; k < p.stops; ++k) {
            if (t < go) return mix(from, p.stop[k], smooth(t / go));
            if ((t -= go) < stay) return p.stop[k];
            t -= stay;
            from = p.stop[k];
        }
        if (t < back) return mix(from, rest, smooth(t / back));
        *done = true;
        return rest;
    }
    const V3 before = p.point - p.push * 0.28f, in = p.point + p.push * 0.10f;
    // In twice: these menus take no notice of a hand that has pressed something until it has been in and out of a panel
    // again, and one that has just opened never saw it leave. Whichever time counts, the other doesn't.
    // The second time it stays a moment, for the things that want a hand held on them (another tap or a punch cuts it short).
    static const struct { float secs; int to; } go[] = {{0.16f, 3}, {0.24f, 1}, {0.10f, 2}, {0.06f, 2}, {0.10f, 1}, {0.14f, 1}, {0.10f, 2}, {1.20f, 2}, {0.10f, 1}, {0.18f, 0}};
    const V3 at[4] = {rest, before, in, p.near};      // (along the line on the way: things nearer than a panel are touched too)
    float t = p.t;
    int from = 0;
    for (auto& g : go) {
        if (t < g.secs) return mix(at[from], at[g.to], g.to == 2 ? t / g.secs : smooth(t / g.secs));
        t -= g.secs;
        from = g.to;
    }
    *done = true;
    return rest;
}

void give(int dev, V3 p, float yaw, float pitch, float roll, float dt) {
    const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch), cr = std::cos(roll), sr = std::sin(roll);
    const float m[12] = {cy * cr + sy * sp * sr, -cy * sr + sy * sp * cr, sy * cp, p.x, cp * sr, cp * cr, -sp, p.y,
                         -sy * cr + cy * sp * sr, sy * sr + cy * sp * cr, cy * cp, p.z};
    V3 v = g_have_last && dt > 0 ? (p - g_last[dev]) * (1 / dt) : V3{};
    g_last[dev] = p;
    const float vv[3] = {v.x, v.y, v.z}, w[3] = {};
    vr_set_pose(dev, m, vv, w);
}

void punch(int hand, int type, float yaw, float pitch, float reach) {
    Punch& p = g_punch[hand & 1];
    if (p.on && p.t < 0.12f) return;    // that hand has only just gone
    p = Punch{true, type, false, 0, yaw, pitch, reach, {}, {}, {}, {}, 0};
    if (type == TOUCH) {
        const V3 eye = g_head;
        const float cp = std::cos(pitch);
        const V3 d = yawed({-std::sin(yaw) * cp, std::sin(pitch), -std::cos(yaw) * cp}, g_yaw);
        const float far = d.z < -0.25f ? (eye.z + PANEL) / -d.z : 0;
        const V3 hit = eye + d * far;
        if (far > 0.2f && std::fabs(hit.x) < 2.2f && hit.y > 0.2f && hit.y < 2.6f) { p.point = hit; p.push = {0, 0, -1}; }
        else {
            const float m = std::max(0.2f, std::hypot(d.x, d.z));
            p.push = {d.x / m, 0, d.z / m};
            p.point = eye + d * (1.0f / m);
        }
        spots_on(eye, d, &p);
        p.near = eye + d * 0.42f + V3{0, g_nudge.y, 0};
        p.point = p.point + V3{hand ? g_nudge.x : -g_nudge.x, g_nudge.y, 0};
        p.yaw = p.pitch = 0;           // (the fist goes in level)
    }
}

// desktop testing: KILN_VR_CMD, a file lines are added to: move x y | look yaw pitch (degrees, added) | hold bits |
// punch hand type | tap x y hand (-1..1, y down) | reach x y z | at x z yaw
void read_commands() {
    static const char* path = std::getenv("KILN_VR_CMD");
    static long done = 0;
    if (!path) return;
    FILE* f = std::fopen(path, "r");
    if (!f) return;
    std::fseek(f, done, SEEK_SET);
    char line[200];
    while (std::fgets(line, sizeof line, f)) {
        if (!std::strchr(line, '\n')) break;
        done = std::ftell(f);
        float a = 0, b = 0, d = 0;
        int i = 0, j = 0;
        const float k = 3.14159265f / 180;
        if (std::sscanf(line, "move %f %f", &a, &b) == 2) { g_mx = a; g_my = b; }
        else if (std::sscanf(line, "look %f %f", &a, &b) == 2) { g_yaw += a * k; g_pitch = clampf(g_pitch + b * k, -1.3f, 1.3f); }
        else if (std::sscanf(line, "at %f %f %f", &a, &b, &d) == 3) { g_at = {a, 0, b}; g_yaw = d * k; g_pitch = 0; }
        else if (std::sscanf(line, "nudge %f %f", &a, &b) == 2) g_nudge = {a, b, 0};
        else if (float x, y, z; std::sscanf(line, "reach %f %f %f", &x, &y, &z) == 3) {
            punch(1, TOUCH, 0, 0, 0);
            g_punch[1].hold = true;
            g_punch[1].stop[0] = {x, y, z};
            g_punch[1].stops = 1;
        }
        else if (std::sscanf(line, "hold %d", &i) == 1) g_held = i;
        else if (std::sscanf(line, "punch %d %d", &i, &j) == 2) punch(i, j, 0, g_pitch, 0);
        else if (std::sscanf(line, "tap %f %f %d", &a, &b, &i) == 3) {
            float tx, ty;
            vr_view_tangents(&tx, &ty);
            punch(i, TOUCH, -std::atan(a * tx), g_pitch - std::atan(b * ty), 0.75f);
        }
    }
    std::fclose(f);
}
// A controller, or the touch buttons (which press one): left stick walks, right stick looks; X and B straight punches,
// the bumpers hooks, Y and A uppercuts (left hand, right hand); left trigger guards, right trigger ducks; d-pad left and
// right lean.
void read_pad(float dt, float* mx, float* my, int* held) {
    static uint32_t before = 0;
    kplat::Pad p = kplat::pad();
    if (!p.connected) { before = 0; return; }
    auto stick = [](int v) { float f = clampf((float)v / 32767.0f, -1, 1); return std::fabs(f) < 0.12f ? 0.0f : f; };
    const float lx = stick(p.lx), ly = stick(p.ly), rx = stick(p.rx), ry = stick(p.ry);
    if (lx != 0 || ly != 0) { *mx = lx; *my = ly; }
    g_yaw -= rx * std::fabs(rx) * 3.2f * dt;
    g_pitch = clampf(g_pitch + ry * std::fabs(ry) * 2.2f * dt, -1.3f, 1.3f);
    if (p.lt > 60) *held |= GUARD;
    if (p.rt > 60) *held |= DUCK;
    if (p.buttons & 0x0004) *held |= LEAN_L;
    if (p.buttons & 0x0008) *held |= LEAN_R;
    const uint32_t down = p.buttons & ~before;
    before = p.buttons;
    static const struct { uint32_t bit; int hand, type; } what[] = {{0x4000, 0, STRAIGHT}, {0x2000, 1, STRAIGHT}, {0x0100, 0, HOOK}, {0x0200, 1, HOOK},
                                                                   {0x8000, 0, UPPERCUT}, {0x1000, 1, UPPERCUT}};
    for (auto& w : what) if (down & w.bit) punch(w.hand, w.type, 0, g_pitch, 0);
}
} // namespace

// ---------------------------------------------------------------- what the app calls
// the stick; how far the view turned since the last call (radians, left and up positive); GUARD 1, DUCK 2, lean 4 / 8
void vr_touch(float mx, float my, float dyaw, float dpitch, int held) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_mx = clampf(mx, -1, 1);
    g_my = clampf(my, -1, 1);
    g_yaw += dyaw;
    g_pitch = clampf(g_pitch + dpitch, -1.3f, 1.3f);
    g_held = held;
}
// hand 0 left, 1 right; type 0 straight, 1 hook, 2 uppercut: where the player looks
void vr_punch(int hand, int type) {
    std::lock_guard<std::mutex> lk(g_mu);
    punch(hand, type, 0, g_pitch, 0);
}
// a tap at x, y of the picture (-1..1, y down): the nearer hand goes there
void vr_tap(float x, float y) {
    std::lock_guard<std::mutex> lk(g_mu);
    float tx, ty;
    vr_view_tangents(&tx, &ty);
    int hand = x < 0 ? 0 : 1;
    if (g_punch[hand].on) hand ^= 1;
    punch(hand, TOUCH, -std::atan(x * tx), g_pitch - std::atan(y * ty), 0.75f);
}
void vr_use_camera(bool on) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_camera = on;
    g_have_last = false;
}

// once a frame, from the compositor's wait (k64_openvr.cpp): the head and hands move on
void vr_step() {
    std::lock_guard<std::mutex> lk(g_mu);
    static auto then = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const float dt = clampf(std::chrono::duration<float>(now - then).count(), 0.001f, 0.05f);
    then = now;
    read_commands();
    if (g_camera) return;
    float mx = g_mx, my = g_my;
    int held = g_held;
    read_pad(dt, &mx, &my, &held);
    const kplat::Mouse drag = kplat::mouse_take();                 // a finger dragged over the picture: looking around
    if (!drag.abs) { g_yaw -= (float)drag.dx * LOOK; g_pitch = clampf(g_pitch - (float)drag.dy * LOOK, -1.3f, 1.3f); }
    const float speed = held & (GUARD | DUCK) ? 0.8f : 1.4f;       // m/s
    V3 step = yawed({mx * speed * dt, 0, -my * speed * dt}, g_yaw);
    g_at.x = clampf(g_at.x + step.x, -g_half, g_half);
    g_at.z = clampf(g_at.z + step.z, -g_half, g_half);
    g_duck = toward(g_duck, held & DUCK ? 1.0f : 0.0f, dt * 5);
    g_lean = toward(g_lean, held & LEAN_L ? -1.0f : held & LEAN_R ? 1.0f : 0.0f, dt * 6);
    g_guard = toward(g_guard, held & GUARD ? 1.0f : 0.0f, dt * 9);
    V3 head = g_at + yawed({smooth(std::fabs(g_lean)) * (g_lean < 0 ? -0.32f : 0.32f), 0, 0}, g_yaw);
    head.y = g_height - 0.48f * smooth(g_duck) - 0.10f * smooth(std::fabs(g_lean));
    g_head = head;
    // (where the hands are is worked out first: a tap moves the body as well)
    V3 rel[2];
    Aim aim[2];
    for (int h = 0; h < 2; ++h) {
        rel[h] = mix(REST[h], COVER[h], smooth(g_guard));
        aim[h] = Aim{(h ? 0.25f : -0.25f), 0.75f + 0.45f * smooth(g_guard)};     // knuckles up and a little in
        if (!g_punch[h].on) continue;
        // walking off, or covering up, ends a reach for something
        if (g_punch[h].type == TOUCH && (std::hypot(mx, my) > 0.3f || held)) { g_punch[h].on = false; continue; }
        g_punch[h].t += dt;
        bool done = false;
        const V3 rest = rel[h];
        bool over = false;
        rel[h] = punch_at(g_punch[h], h, rest, &aim[h], &over);       // (for a tap: how the fist turns)
        if (g_punch[h].type == TOUCH) {
            const V3 at = tap_at(g_punch[h], head + yawed(rest, g_yaw), &done);
            over = false;
            const V3 to = at - head;
            const float m = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z);
            if (m > ARM) head = head + to * ((m - ARM) / m);
            rel[h] = yawed(at - head, -g_yaw);
        }
        if (done || over) g_punch[h].on = false;
    }
    give(0, head, g_yaw, g_pitch, -g_lean * 0.12f, dt);
    // A glove is worn as if a wand were held upright in the fist: the controller points up from the knuckles, and its
    // middle is above the hand's (the hand's place in it, metres: what games made for such wands take off).
    for (int h = 0; h < 2; ++h) {
        const float yaw = g_yaw + aim[h].yaw, pitch = aim[h].pitch + WAND;
        const V3 in{h ? HAND.x : -HAND.x, HAND.y, HAND.z};
        const float cp = std::cos(pitch), sp = std::sin(pitch);
        const V3 turned = yawed({in.x, in.y * cp - in.z * sp, in.y * sp + in.z * cp}, yaw);
        give(1 + h, head + yawed(rel[h], g_yaw) - turned, yaw, pitch, 0, dt);
    }
    g_have_last = true;
}

} // namespace k64
