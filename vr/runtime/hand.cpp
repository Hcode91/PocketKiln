// See hand.h.
#include "hand.h"
#include <algorithm>

namespace vr {
const float RADIUS[JOINTS] = {.016f, .018f, .017f, .013f, .010f, .008f, .016f, .011f, .008f, .007f, .006f, .016f, .011f, .008f, .007f, .006f,
    .015f, .010f, .008f, .007f, .006f, .014f, .009f, .007f, .006f, .005f};

int parentOf(int j) {
    if (j == WRIST) return -1;
    if (j == PALM || j == THUMB || (j >= INDEX && (j - INDEX) % 5 == 0)) return WRIST;
    return j - 1;
}

namespace {
constexpr float DEG = 3.14159265f / 180;
/** A right hand seen from its back, metres: where each finger starts (metacarpal, knuckle) and how long its parts are. */
struct Finger { int first; V3 root, knuckle; float length[3]; float open[3], shut[3], spread; };
const Finger FINGERS[4] = {
    {INDEX, {-.015f, 0, -.035f}, {-.023f, .003f, -.095f}, {.038f, .024f, .022f}, {18, 22, 12}, {52, 52, 22}, -3},
    {MIDDLE, {-.003f, 0, -.034f}, {-.002f, .004f, -.096f}, {.043f, .028f, .023f}, {18, 24, 14}, {26, 30, 18}, 0},
    {RING, {.009f, 0, -.033f}, {.017f, .002f, -.088f}, {.039f, .027f, .023f}, {20, 26, 16}, {28, 34, 20}, 3},
    {LITTLE, {.020f, -.002f, -.031f}, {.034f, -.003f, -.079f}, {.031f, .019f, .021f}, {22, 26, 16}, {30, 36, 20}, 7},
};
const V3 THUMB_ROOT{-.020f, -.012f, -.030f};
constexpr float THUMB_LENGTH[3] = {.040f, .032f, .027f};
const V3 THUMB_OPEN{-.072f, -.030f, -.100f};          // the thumb's tip when the hand is open

Q bent(float deg) { return axis({1, 0, 0}, -deg * DEG); }
/** -Z along d, +Y as near to up as it goes. */
Q along(V3 d, V3 up) {
    V3 z = norm(d) * -1.f, x = norm(cross(up, z)), y = cross(z, x);
    float t = x.x + y.y + z.z; Q q;
    if (t > 0) { float s = std::sqrt(t + 1) * 2; q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, s / 4}; }
    else if (x.x > y.y && x.x > z.z) { float s = std::sqrt(1 + x.x - y.y - z.z) * 2; q = {s / 4, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s}; }
    else if (y.y > z.z) { float s = std::sqrt(1 + y.y - x.x - z.z) * 2; q = {(y.x + x.y) / s, s / 4, (z.y + y.z) / s, (z.x - x.z) / s}; }
    else { float s = std::sqrt(1 + z.z - x.x - y.y) * 2; q = {(z.x + x.z) / s, (z.y + y.z) / s, s / 4, (x.y - y.x) / s}; }
    return q;
}
void finger(Pose *at, const Finger &f, float shut) {
    Q q = axis({0, 1, 0}, -f.spread * DEG);
    at[f.first] = {along(f.knuckle - f.root, {0, 1, 0}), f.root};
    V3 p = f.knuckle;
    for (int i = 0; i < 3; ++i) {
        q = q * bent(f.open[i] + (f.shut[i] - f.open[i]) * shut);
        at[f.first + 1 + i] = {q, p};
        p = p + rot(q, {0, 0, -f.length[i]});
    }
    at[f.first + 4] = {q, p};
}
}

V3 pinchPoint(int hand, float pinch) { Fingers f = bend(hand, pinch); return (f.at[THUMB + 3].p + f.at[INDEX + 4].p) * .5f; }

Fingers bend(int hand, float pinch) {
    Fingers f;
    pinch = std::clamp(pinch, 0.f, 1.f);
    f.at[WRIST] = {};
    f.at[PALM] = {{}, {-.001f, -.008f, -.055f}};
    for (auto &x : FINGERS) finger(f.at, x, pinch);
    // the thumb reaches for the tip of the forefinger: its first part turns, the other two bend to make up the distance
    V3 tip = mix(THUMB_OPEN, f.at[INDEX + 4].p + V3{-.003f, -.005f, .002f}, pinch), side{-.6f, .8f, 0};
    V3 knuckle = THUMB_ROOT + norm(mix(tip - THUMB_ROOT, {-.05f, -.01f, -.03f}, .45f)) * THUMB_LENGTH[0];
    V3 d = tip - knuckle; float a = THUMB_LENGTH[1], b = THUMB_LENGTH[2], l = std::clamp(len(d), std::fabs(a - b) + .001f, a + b - .0005f);
    V3 to = norm(d); tip = knuckle + to * l;
    V3 out = norm(cross(cross(to, {-1, 0, -.4f}), to));
    float x = (a * a - b * b + l * l) / (2 * l), y = std::sqrt(std::max(0.f, a * a - x * x));
    V3 bendAt = knuckle + to * x + out * y;
    f.at[THUMB] = {along(knuckle - THUMB_ROOT, side), THUMB_ROOT};
    f.at[THUMB + 1] = {along(bendAt - knuckle, side), knuckle};
    f.at[THUMB + 2] = {along(tip - bendAt, side), bendAt};
    f.at[THUMB + 3] = {f.at[THUMB + 2].q, tip};
    if (!hand) for (auto &j : f.at) { j.p.x = -j.p.x; j.q.y = -j.q.y; j.q.z = -j.q.z; }   // the left hand is the right one in a mirror
    return f;
}
}
