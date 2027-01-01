// See controls.h.
#include "controls.h"
#include <algorithm>

namespace vr {
namespace {
constexpr float PI = 3.14159265f;
/** A holds its grip pose tilted against where it points, as a real controller does. */
const Pose GRIP{axis({1, 0, 0}, .6f), {0, -.01f, .04f}};
/** Walking with the arms: how far under the eyes the hands press the floor, how long a push is, how high a hand is lifted
 *  (above the floor even for a player lying on it: the game only feels a hand that comes down from above),
 *  how much deeper it presses towards the end of a push (or going uphill it would leave the ground and push nothing). */
constexpr float STAND = .60f, STRIDE = .84f, LIFT = .32f, PRESS = .2f;
constexpr float CLIMB_IN = .15f;
float ease(float t) { t = std::clamp(t, 0.f, 1.f); return t * t * (3 - 2 * t); }
}

void Controls::look(float dy, float dp) {
    std::lock_guard<std::mutex> l(m);
    yaw = std::remainder(yaw + dy, 2 * PI);
    pitch = std::clamp(pitch + dp, -1.45f, 1.45f);
}

void Controls::reach(int h, bool on, float x, float y) {
    std::lock_guard<std::mutex> l(m);
    reaching[h & 1].on = on;
    if (on) reaching[h & 1].seen = true, reaching[h & 1].x = x, reaching[h & 1].y = y;
}

void Controls::tap(int h, float x, float y) {
    std::lock_guard<std::mutex> l(m);
    if (taps[h & 1].t < 0) taps[h & 1] = {0, x, y};
}

void Controls::cameraHand(int h, bool s, V3 p, Q q, float trigger, float squeeze) {
    std::lock_guard<std::mutex> l(m);
    Cam &c = seen[h & 1];
    if (!s) return;                      // a hand lost for a moment stays where it was (age says for how long)
    c.seen = true; c.p = p; c.q = q; c.trigger = trigger; c.squeeze = squeeze; c.age = 0;
}

void Controls::release() {
    std::lock_guard<std::mutex> l(m);
    mx = my = rx = ry = 0;
    buttons = pressed = 0;
    for (auto &r : reaching) r.on = false;
    for (auto &t : touches) { if (t.hand >= 0) grip[t.hand].want = false; t = {}; }
}

/** The way a point of the picture lies from the eyes, in the room. */
V3 Controls::ray(float x, float y) const { return norm(rot(yawPitch(yaw, pitch), {x * tw, y * th, -1})); }

/**
 * Where a hand goes when nothing holds it, from the head and turned with the body, for games walked with the arms:
 * the stick makes both hands push the floor back in turn, Jump pushes down with both, Climb pulls down on what is in
 * front. The game does the rest: its own physics turn that into speed. Such a player has no feet and slides like ice,
 * so standing still means leaning on both hands: that stops a walk, holds on a slope, and lets turning turn on the spot.
 */
V3 Controls::armTarget(int h, float) {
    float side = h ? 1.f : -1.f;
    V3 rest{side * .24f, -STAND, -.02f};
    if (lift[h] >= 0) rest.y += LIFT * .5f * (1 - std::cos(lift[h] * 2 * PI));
    if (jump >= 0) {                                     // up, then hard down and a little back
        float a = std::clamp(jump / .10f, 0.f, 1.f), b = std::clamp((jump - .10f) / .13f, 0.f, 1.f);
        V3 up{side * .25f, -.45f, -.12f}, down{side * .25f, -1.12f, -.12f};
        V3 p = mix(mix(rest, up, a), down, b);
        float push = .55f * (b - .5f) * (jump > .10f ? 1 : 0);
        p.x -= mx * push; p.z += my * push;              // forwards when the stick is forward
        return p;
    }
    float u = phase + (h ? .5f : 0);
    u -= std::floor(u);
    if (climb > .01f) {                                  // one hand holds and pulls while the other goes up for the next
        float v = climb - (h ? .5f : 0);
        v -= std::floor(v);
        // reaching out slowly: a hand that hits the wall fast throws the player off it
        float out = .12f + 1.4f * (1 - std::exp(-climbTime / 4));
        V3 high{side * .18f, .42f, -out}, low{side * .2f, -.42f, -out};
        float s = std::max(0.f, (v - .56f) / .44f);
        V3 p = v < .56f ? mix(high, low, v / .56f) : mix(low, high, ease(s));
        if (v >= .56f) p.z += .8f * out * std::min(1.f, 2.5f * std::sin(s * PI));   // well clear of the wall, or it would push the player back down
        return mix({rest.x, p.y, rest.z}, p, ease(climbTime / CLIMB_IN));                  // from the body up, and only then to the wall
    }
    if (moving > .01f) {
        float along, height = -STAND;
        if (u < .55f) { along = .5f - u / .55f; height -= PRESS * u / .55f; }
        else {                                           // up, forwards while well clear of steps and slopes, down
            float s = (u - .55f) / .45f;
            along = -.5f + ease((s - .1f) / .7f); height += LIFT * std::min(ease(s / .3f), ease((1 - s) / .3f)) - PRESS * (1 - ease(s / .3f));
        }
        return {rest.x + wx * along * STRIDE, mix(rest, {0, height, 0}, moving).y, rest.z + wz * along * STRIDE};
    }
    return rest;
}

const Frame &Controls::step(float dt) {
    std::lock_guard<std::mutex> l(m);
    dt = std::clamp(dt, .001f, .05f);
    uint32_t b = buttons | pressed;                      // a press shorter than a frame still counts
    pressed = 0;
    if (mode == HANDS) return stepHands(dt, b);

    // time passing for the arm movements
    float want = std::min(1.f, std::hypot(mx, my));
    if (mode == ARMS) {
        bool go = want > .12f;
        // the push grows and turns smoothly: whatever a hand on the floor does, the player does the other way
        float grow = 1 - std::exp(-dt / (go ? .07f : .04f)), size = go ? std::min(1.f, .25f + .75f * want) / std::max(want, .01f) : 0;
        wx += (mx * size - wx) * grow; wz += (-my * size - wz) * grow;
        if (go) { moving = std::min(1.f, moving + dt / .14f); phase += dt * (1.1f + 1.1f * want); phase -= std::floor(phase); }
        else { moving = std::max(0.f, moving - dt / .10f); if (moving == 0) phase = .275f, wx = wz = 0; }   // one hand mid push, the other passing it
        if (b & CLIMB) { climb += dt * 2; if (climb > 1) climb -= 1; climb = std::max(climb, .02f); climbTime += dt; } else climb = climbTime = 0;
        jumpWait -= dt;
        // Standing still, one hand and then the other is lifted and put down again now and then: after the game moved
        // the player somewhere else both may be under the floor, holding nothing. While turning it is both at once,
        // because on one hand the player would swing round it.
        bool turning = std::fabs(std::remainder(yaw - lastYaw, 2 * PI)) > 1e-4f; lastYaw = yaw;
        for (float &l : lift) if (l >= 0 && (l += dt / .4f) >= 1) l = -1;
        if (moving > 0 || climb > 0 || jump >= 0) again = 2;
        else if ((again -= dt) <= 0) { again = 2; if (turning) lift[0] = lift[1] = 0; else lift[other] = 0, other = 1 - other; }
        if ((b & JUMP) && jump < 0 && jumpWait <= 0) jump = 0;
        if (jump >= 0) { jump += dt; if (jump > .245f) { jump = -1; jumpWait = .22f; } }
    } else moving = climb = wx = wz = 0, jump = -1;

    Q body = axis({0, 1, 0}, yaw), headTurn = yawPitch(yaw, pitch);
    Pose head{headTurn, {0, HEAD, 0}};
    Frame n;
    n.head = head;
    for (int h = 0; h < 2; ++h) {
        float side = h ? 1.f : -1.f;
        Hand &out = n.hand[h];
        out.trigger = b & (h ? TRIGGER_R : TRIGGER_L) ? 1.f : 0.f;
        out.squeeze = b & (h ? GRIP_R : GRIP_L) ? 1.f : 0.f;
        Pose aim;
        Reach &r = reaching[h];
        Tap &t = taps[h];
        Cam &c = seen[h];
        c.age += dt;
        bool busy = mode == ARMS && (moving > .01f || climb > 0 || jump >= 0);
        V3 to; Q turn;
        if (mode == ARMS) { to = armTarget(h, dt); turn = body; }          // looking up or down moves no hand off the floor
        else { to = rot(conj(body), rot(headTurn, {side * .17f, -.2f, -.42f})); turn = headTurn; }   // held up in front, pointing where you look
        // follow quickly, but never jump: a hand is thrown by its speed
        float follow = busy ? 1.f : 1 - std::exp(-dt * 18);
        local[h] = first ? to : mix(local[h], to, follow);
        V3 at = rot(body, local[h]) + head.p;

        if (mode == STICKS && clicks && t.t >= 0) {      // point from the eyes, so the click lands exactly on what was tapped
            V3 d = ray(t.x, t.y);
            aim = {facing(d), head.p + d * .05f};
            t.t += dt;
            if (t.t > .07f && t.t < .17f) out.trigger = 1;
            if (t.t > .24f) t.t = -1;
            r.out = 0;
        } else {
            float goal = r.on ? 1.f : 0.f;
            V3 d = ray(r.x, r.y);
            float dist = .85f;
            if (t.t >= 0) {                              // poke it
                d = ray(t.x, t.y); dist = 1.0f;
                t.t += dt;
                r.out = t.t < .16f ? ease(t.t / .16f) : t.t < .24f ? 1.f : ease(1 - (t.t - .24f) / .14f);
                if (t.t > .38f) t.t = -1, r.out = 0;
                r.x = t.x; r.y = t.y;
            } else r.out += std::clamp(goal - r.out, -dt / .16f, dt / .18f);
            if (r.out > 0) {
                float e = ease(r.out);
                at = mix(at, head.p + d * dist + rot(headTurn, {0, -.03f, 0}), e);
                turn = facing(mix(rot(turn, {0, 0, -1}), d, e));
            }
            aim = {turn, at};
        }
        if (cam && c.seen && c.age < 1.2f) {
            aim = {body * c.q, head.p + rot(body, c.p)};
            out.trigger = std::max(out.trigger, c.trigger);
            out.squeeze = std::max(out.squeeze, c.squeeze);
        }
        out.aim = aim;
        out.grip = aim * GRIP;
        out.speed = first ? V3{} : (out.grip.p - f.hand[h].grip.p) * (1 / dt);
    }
    if (mode == STICKS) { n.stick[0][0] = mx; n.stick[0][1] = my; }
    n.stick[1][0] = rx; n.stick[1][1] = ry;
    n.buttons = b;
    f = n;
    first = false;
    return f;
}
}
