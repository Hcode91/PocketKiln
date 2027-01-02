// The part of Controls for games played with bare hands over a small world in front of you (see controls.h).
//
// On a thing the game is about (a cube, and some puzzles have two): one finger is one hand that pinches it and carries it along, two fingers
// are both hands pinching it, so that moving them apart or together stretches or shrinks it. Beside it: one finger
// turns the small world (really the head goes round it), two bring it nearer or further and push it aside. A tap points and clicks.
#include "controls.h"
#include "hand.h"
#include <algorithm>

namespace vr {
namespace {
constexpr float SLOP = .03f, HOLD = .16f;             // a finger that went this far, or stayed this long, isn't a tap
constexpr float HOVER = .09f, CLOSE = .07f, SETTLE = .04f, OPEN = .08f;   // the hand is there before it pinches: games look for that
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

    // which thing is a finger on? Looked at once, when it comes down. A finger is thick, and things can be small: the nearest
    // one counts, a little beside it too. Two fingers mean what lies between them, and are less exact the further apart
    auto pick = [&](float x, float y, float apart) {
        if (!many) return std::hypot(x * tw / th, y) < .45f ? 0 : -1;         // the game can't be asked: the middle of the picture
        V3 d = ray(x, y); int best = -1; float least = 1;
        for (int i = 0; i < many; ++i) {
            V3 to = things[i].c - e; float along = dot(to, d);
            if (along <= 0) continue;
            float half = std::max({things[i].half.x, things[i].half.y, things[i].half.z}), near = std::max((half * 1.1f + .012f) * 1.25f, (apart > 0 ? .11f : .085f) * along) + apart * .12f * along;
            float off = len(to - d * along) / near;
            if (off < least) least = off, best = i;
        }
        return best;
    };
    auto depthOf = [&](int i) { return many ? std::max(.08f, dot(things[i].c - e, ahead)) : dist; };
    for (int i = 0; i < 2; ++i) {
        Touch &t = touches[i], &o = touches[1 - i];
        if (t.id < 0) continue;
        if (t.age == 0 && !t.gone) {
            int own = pick(t.x, t.y, 0);
            bool other = o.id >= 0 && !o.gone;
            if (other && o.on && own >= 0 && own != o.thing) other = false;   // one hand on each of two things
            if (other && (o.on || !o.moved)) {                                // or both on one: what lies between them, or what the first has
                int mid = pick((t.x + o.x) * .5f, (t.y + o.y) * .5f, std::hypot((t.x - o.x) * tw, (t.y - o.y) * th));
                own = o.on ? o.thing : mid >= 0 ? mid : own;
            } else other = false;
            t.on = own >= 0; t.thing = own;
            if (t.on) {
                float depth = depthOf(own);
                V3 p = onPlane(t.x, t.y, depth);
                // a hand that still holds something lets go of it first, where it is
                auto take = [&](int h, V3 from, V3 about, float less, V3 now) { Grip &g = grip[h]; Grip was = g; g = {}; g.busy = true; g.pinch = was.pinch; g.depth = depth; g.from = from; g.about = about; g.less = less; g.to = about + (now - from) * less; g.start = g.to; g.at = was.pinch > 0 ? was.at : g.to; };
                if (other) {                                                  // the left one is the left hand, and the thing lies between them, or nothing would stretch
                    int mine = t.x >= o.x ? 1 : 0;
                    if (o.hand == mine) { if (grip[mine].pinch > 0) mine = 1 - mine; else grip[mine] = {}; }   // unless it holds something already
                    t.hand = mine; o.hand = 1 - mine; o.on = true; o.thing = own;
                    V3 q = onPlane(o.x, o.y, depth), mid = (p + q) * .5f, about = many ? things[own].c : mid, half = many ? things[own].half : V3{};
                    float reach = many ? std::max({half.x, half.y, half.z}) * REACH : 1e9f, less = std::min(1.f, reach / std::max(.001f, len(p - q) * .5f));
                    take(t.hand, mid, about, less, p); take(o.hand, mid, about, less, q);
                } else {
                    bool taken = o.id >= 0 && o.on && o.hand >= 0;
                    t.hand = taken ? 1 - o.hand : t.x >= -.15f ? 1 : 0;
                    V3 at = p;
                    if (many) {                                               // on the thing, not just beside it
                        V3 c = things[own].c, q = p - c, half = things[own].half * .8f;
                        at = c + V3{std::clamp(q.x, -half.x, half.x), std::clamp(q.y, -half.y, half.y), std::clamp(q.z, -half.z, half.z)};
                    }
                    take(t.hand, p, at, 1, p);
                    if (many) grip[t.hand].thing = things[own].c - at, grip[t.hand].deeper = 1;
                }
            }
        }
        t.age += dt;
        if (t.on && t.hand >= 0) {
            Grip &g = grip[t.hand];
            g.to = g.about + (onPlane(t.x, t.y, g.depth) - g.from) * g.less;
            bool together = o.id >= 0 && o.on && !o.gone && o.thing == t.thing;
            if (many && !together && t.moved && t.thing >= 0 && t.thing < many) {
                // a finger says where across the picture, not how deep: over a planet the thing goes to the planet's depth, and stays there
                V3 c = g.to + g.thing - e; float half = std::max({things[t.thing].half.x, things[t.thing].half.y, things[t.thing].half.z}), now = len(c), least = half * 1.1f + .01f, want = g.deeper; V3 d = c * (1 / std::max(.01f, now));
                for (int k = 0; k < spotted; ++k) { V3 s = spot[k] - e; float along = dot(s, d), off = len(s - d * along); if (along > .05f && off < least) least = off, want = along / now; }
                g.deeper += (std::clamp(want, .4f, 2.5f) - g.deeper) * (1 - std::exp(-dt * 10));
                g.to = g.to + c * (g.deeper - 1);
            }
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
    V3 among; for (int i = 0; i < many; ++i) among = among + things[i].c * (1.f / many);
    if (grip[0].busy || grip[1].busy) lastThing = among;
    else if (many && len(among - lastThing) > .06f) { lastThing = among; V3 d = among - centre; panTo = len(d) > .25f ? d * .8f : V3{}; }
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
            if (g.want || g.pinch <= 0) g.hover += dt;  // open first, then there
            // it takes hold where the finger came down, however fast that went on, and stays where it lets go
            g.shut = g.want && g.pinch >= 1 ? g.shut + dt : 0;
            if (g.want || (g.pinch <= 0 && g.hover < HOVER + dt)) g.at = mix(g.at, g.shut > SETTLE ? g.to : g.start, 1 - std::exp(-dt * 30));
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
