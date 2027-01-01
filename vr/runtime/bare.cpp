// The part of Controls for games played with bare hands over a small world in front of you (see controls.h).
//
// On the thing the game is about (its cube): one finger is one hand that pinches it and carries it along, two fingers
// are both hands pinching it, so that moving them apart or together stretches or shrinks it. Beside it: one finger
// turns the small world (really the head goes round it), two bring it nearer or further and push it aside. A tap points and clicks.
#include "controls.h"
#include "hand.h"
#include <algorithm>

namespace vr {
namespace {
constexpr float SLOP = .03f, HOLD = .16f;             // a finger that went this far, or stayed this long, isn't a tap
constexpr float HOVER = .09f, CLOSE = .07f, OPEN = .08f;   // the hand is there before it pinches: games look for that
constexpr float CLICK_DOWN = .14f, CLICK_UP = .28f, CLICK_END = .42f;
constexpr float REACH = 1.7f;                         // how far from its middle two hands may take it, in halves of its size
constexpr float PI = 3.14159265f;
/** How a hand is held to take something in front of it: a little inwards, fingers down a bit. */
Q hold(int h) { return axis({0, 1, 0}, (h ? 1 : -1) * .35f) * axis({1, 0, 0}, .12f); }
}

void Controls::finger(int id, int what, float x, float y) {
    std::lock_guard<std::mutex> l(m);
    Touch *t = nullptr;
    for (auto &k : touches) if (k.id == id && !k.gone) t = &k;
    if (what == 0) {
        if (!t) for (auto &k : touches) if (k.id < 0) { t = &k; break; }
        if (!t) return;                                // a third finger does nothing
        *t = {}; t->id = id; t->x = t->x0 = x; t->y = t->y0 = y;
        return;
    }
    if (!t) return;
    if (what == 1) { t->x = x; t->y = y; if (std::hypot((x - t->x0) * tw / th, y - t->y0) > SLOP * 2) t->moved = true; }
    else { t->gone = true; if (what == 3) t->moved = true; }
}

/** The point under a finger, this far in front of the eyes (straight ahead, not along the line). */
V3 Controls::onPlane(float x, float y, float depth) const { return eye() + rot(yawPitch(yaw, pitch), {x * tw * depth, y * th * depth, -depth}); }

const Frame &Controls::stepHands(float dt, uint32_t b) {
    Q turn = yawPitch(yaw, pitch);
    V3 e = eye(), ahead = rot(turn, {0, 0, -1});
    bool holding = grip[0].want || grip[1].want;

    // is a finger on the thing? Looked at once, when it comes down; a finger is thick, so a little beside it counts
    auto onThing = [&](const Touch &t) {
        if (!thing.known) return std::hypot(t.x * tw / th, t.y) < .45f;       // the game can't be asked: the middle of the picture
        V3 d = ray(t.x, t.y); float half = std::max({thing.half.x, thing.half.y, thing.half.z}) * 1.1f + .012f;
        V3 to = thing.c - e; float along = dot(to, d);
        return along > 0 && len(to - d * along) < half * 1.25f;
    };
    float depth = thing.known ? std::max(.08f, dot(thing.c - e, ahead)) : dist;
    for (int i = 0; i < 2; ++i) {
        Touch &t = touches[i], &o = touches[1 - i];
        if (t.id < 0) continue;
        if (t.age == 0) {
            bool pair = o.id >= 0 && !o.gone && !(o.hand >= 0 && grip[o.hand].want);   // both are new
            if (pair && o.moved && !o.on) pair = false;
            Touch between; between.x = (t.x + o.x) * .5f; between.y = (t.y + o.y) * .5f;
            bool second = o.id >= 0 && o.on && !o.gone;                       // it joins the first wherever it lands
            t.on = second || onThing(t) || (pair && onThing(between));        // or they lie on either side of it
            if (t.on && !t.gone) {
                V3 p = onPlane(t.x, t.y, depth);
                auto take = [&](int h, V3 from, V3 about, float less, V3 now) { Grip &g = grip[h]; float pinch = g.pinch; g = {}; g.busy = true; g.pinch = pinch; g.depth = depth; g.from = from; g.about = about; g.less = less; g.at = g.to = about + (now - from) * less; };
                if (pair) {                                                   // the left one is the left hand, and the thing lies between them, or nothing would stretch
                    if (o.hand >= 0) grip[o.hand] = {};
                    t.hand = t.x >= o.x ? 1 : 0; o.hand = 1 - t.hand; o.on = true;
                    V3 q = onPlane(o.x, o.y, depth), mid = (p + q) * .5f, about = thing.known ? thing.c : mid;
                    float reach = thing.known ? std::max({thing.half.x, thing.half.y, thing.half.z}) * REACH : 1e9f, less = std::min(1.f, reach / std::max(.001f, len(p - q) * .5f));
                    take(t.hand, mid, about, less, p); take(o.hand, mid, about, less, q);
                } else {
                    t.hand = second ? 1 - o.hand : t.x >= -.15f ? 1 : 0;
                    V3 at = p;
                    if (thing.known && !second) {                             // on the thing, not just beside it
                        V3 q = p - thing.c, half = thing.half * .8f;
                        at = thing.c + V3{std::clamp(q.x, -half.x, half.x), std::clamp(q.y, -half.y, half.y), std::clamp(q.z, -half.z, half.z)};
                    }
                    take(t.hand, p, at, 1, p);
                }
            }
        }
        t.age += dt;
        if (t.on && t.hand >= 0) {
            Grip &g = grip[t.hand];
            g.to = g.about + (onPlane(t.x, t.y, g.depth) - g.from) * g.less;
            bool together = o.id >= 0 && o.on && !o.gone;
            if (!t.gone && !g.want && g.hover >= HOVER && (t.moved || t.age > HOLD || together)) g.want = true;
        }
        if (t.gone) {
            if (!t.moved && t.age < HOLD + .1f && !(t.hand >= 0 && grip[t.hand].want) && click.t < 0) click = {0, t.x0, t.y0};
            if (t.hand >= 0) { grip[t.hand].want = false; if (grip[t.hand].pinch <= 0) grip[t.hand].busy = false; }
            t = {};
        }
    }

    // fingers beside it turn and move the small world
    Touch &p = touches[0], &q = touches[1];
    bool a = p.id >= 0 && !p.on, c = q.id >= 0 && !q.on;
    if (a && c) {
        float now = std::hypot((p.x - q.x) * tw / th, p.y - q.y);
        float x = (p.x + q.x) * .5f, y = (p.y + q.y) * .5f;
        if (apart > 0) {
            dist = std::clamp(dist * std::exp((apart - now) * .9f), .22f, 1.6f);
            panTo = panTo + rot(yawPitch(yaw, pitch), {(midX - x) * tw * dist, (midY - y) * th * dist, 0});   // and carry it along
            if (len(panTo) > .8f) panTo = panTo * (.8f / len(panTo));
            pan = panTo;
        }
        apart = std::max(now, .01f); midX = x; midY = y; p.moved = q.moved = true;
    } else {
        apart = 0;
        Touch &t = a ? p : q;
        if ((a || c) && t.moved && !holding) {
            yaw = std::remainder(yaw - (t.x - t.x0) * tw / th * .75f * turnSpeed, 2 * PI);
            pitch = std::clamp(pitch + (t.y - t.y0) * .75f * turnSpeed, -1.45f, .9f);
        }
    }
    for (auto &t : touches) if (t.moved && !t.on) t.x0 = t.x, t.y0 = t.y;
    if (rx || ry) { yaw = std::remainder(yaw - rx * dt * 2, 2 * PI); pitch = std::clamp(pitch + ry * dt * 1.5f, -1.45f, .9f); }
    // the thing turned up somewhere else (a map's next place): look there, if it's far from the middle
    if (grip[0].busy || grip[1].busy) lastThing = thing.c;
    else if (thing.known && len(thing.c - lastThing) > .06f) { lastThing = thing.c; V3 d = thing.c - centre; panTo = len(d) > .25f ? d * .8f : V3{}; }
    if (!holding) pan = pan + (panTo - pan) * (1 - std::exp(-dt * 4));
    V3 off = centre - pivot;                           // the game put its world somewhere else: follow when nothing is held
    if (!holding && len(off) > .002f) pivot = pivot + off * (1 - std::exp(-dt * 6));

    turn = yawPitch(yaw, pitch); e = eye();
    Frame n;
    n.head = {turn, e};
    n.bare = true;
    n.buttons = b;
    if (click.t >= 0 && (click.t += dt) > CLICK_END) click.t = -1;
    for (int h = 0; h < 2; ++h) {
        Grip &g = grip[h];
        Bare &out = n.bareHand[h];
        float side = h ? 1.f : -1.f;
        if (g.busy) {
            g.hover += dt;
            if (g.want || g.hover < HOVER) g.at = mix(g.at, g.to, 1 - std::exp(-dt * 30));   // stays where it lets go
            g.pinch = std::clamp(g.pinch + (g.want ? dt / CLOSE : -dt / OPEN), 0.f, 1.f);
            bool touched = false; for (auto &t : touches) touched |= t.id >= 0 && t.hand == h;
            if (!g.want && g.pinch <= 0 && !touched) g.busy = false;
        } else g.pinch = 0;
        V3 meet = g.at;                                // where thumb and forefinger meet
        if (!g.busy) meet = e + rot(turn, {side * .24f, -.40f, .02f});   // at rest: below the picture, and not where hands on a table would be
        Q way = axis({0, 1, 0}, yaw) * hold(h);
        out.pinch = g.pinch;
        if (h == 1 && click.t >= 0 && !g.busy) {       // point from the eyes, so that the click lands exactly on what was tapped
            V3 d = ray(click.x, click.y);
            out.pointing = true; out.ray = {facing(d), e + d * .02f};
            out.pinch = click.t > CLICK_DOWN && click.t < CLICK_UP ? 1.f : 0.f;
        }
        Cam &cm = seen[h];
        cm.age += dt;
        if (cam && cm.seen && cm.age < 1.2f && !g.busy) {          // a real hand: a small world is within its reach
            way = axis({0, 1, 0}, yaw) * cm.q * axis({0, 0, 1}, h ? -PI / 2 : PI / 2);   // it comes as a controller lies in a hand, thumb up
            meet = e + rot(axis({0, 1, 0}, yaw), cm.p);
            out.pinch = std::max(cm.trigger, cm.squeeze);
            out.pointing = true; out.ray = {axis({0, 1, 0}, yaw) * cm.q, meet};
        }
        out.wrist = {way, meet - rot(way, pinchPoint(h, out.pinch))};
        out.menu = h == 0 && (b & BTN_MENU);
        Hand &hand = n.hand[h];
        hand.tracked = false; hand.aim = out.pointing ? out.ray : Pose{way, meet}; hand.grip = {way, meet};
    }
    f = n;
    first = false;
    return f;
}
}
