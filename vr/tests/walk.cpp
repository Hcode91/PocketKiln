// Plays the touch controls against the hand physics such games use (hands that stick to what they touch and push the
// player the other way), with the numbers of a real one: does the stick walk, does Jump jump, does Climb climb?
//   g++ -std=c++17 -I../runtime walk.cpp ../runtime/controls.cpp ../runtime/hand.cpp ../runtime/bare.cpp -o walk && ./walk
#include "controls.h"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
using namespace vr;

struct World { float wall = -1e9f; float R = .05f;
    /** Moves a hand from a to b, stopping at the floor (y=0) or the wall (z=wall). */
    bool cast(V3 a, V3 b, V3 &hit) const {
        float t = 2;
        if (b.y < R && a.y >= R - 1e-4f) t = std::min(t, (a.y - R) / std::max(1e-6f, a.y - b.y));
        if (b.z < wall + R && a.z >= wall + R - 1e-4f) t = std::min(t, (a.z - wall - R) / std::max(1e-6f, a.z - b.z));
        if (t > 1) { hit = b; return false; }
        hit = mix(a, b, std::max(0.f, t)); return true;
    }
};
struct Player {
    World w; V3 head{0, .49f, 0}, vel, last[2], hist[8]; int hi = 0; bool was[2] = {}, init = false; float top = 0;
    int touches = 0;
    void step(const Frame &f, float dt) {
        V3 cur[2], fin[2], move[2]; bool touch[2];
        for (int h = 0; h < 2; ++h) cur[h] = head + (f.hand[h].grip.p - f.head.p);
        if (!init) { last[0] = cur[0]; last[1] = cur[1]; init = true; }
        for (int h = 0; h < 2; ++h) {
            V3 g{0, -2 * 9.8f * dt * dt, 0};
            touch[h] = w.cast(last[h], cur[h] + g, fin[h]);
            if (touch[h]) { V3 slide = (cur[h] - fin[h]) * .03f; if (fin[h].y <= w.R + .001f) slide.y = 0; if (fin[h].z <= w.wall + w.R + .001f) slide.z = 0; fin[h] = fin[h] + slide; }
            move[h] = touch[h] ? (was[h] ? last[h] - cur[h] : fin[h] - cur[h]) : V3{};
        }
        if (touch[0] || touch[1]) { vel = {}; ++touches; }
        V3 mv = (touch[0] || was[0]) && (touch[1] || was[1]) ? (move[0] + move[1]) * .5f : move[0] + move[1];
        V3 before = head;
        head = head + mv;
        for (int h = 0; h < 2; ++h) {
            cur[h] = cur[h] + mv;
            V3 p; bool t = w.cast(last[h], cur[h], p);
            last[h] = t ? p : cur[h];
            was[h] = touch[h] || t;
            if (was[h] && len(cur[h] - last[h]) > 1) { last[h] = cur[h]; was[h] = false; }
        }
        V3 v = (head - before + vel * dt) * (1 / dt);
        V3 avg; hist[hi++ % 8] = v; for (V3 x : hist) avg = avg + x * .125f;
        if (was[0] || was[1]) { float s = len(avg); if (s > .4f) vel = s * 1.1f > 6.5f ? norm(avg) * 6.5f : avg * 1.1f; }
        vel.y -= 9.8f * dt;
        head = head + vel * dt;
        if (head.y < .49f) { head.y = .49f; if (vel.y < 0) vel.y = 0; }   // the body lands, and slides like ice
        if (head.z < w.wall + .15f) { head.z = w.wall + .15f; vel.z = std::max(0.f, vel.z); }
        top = std::max(top, head.y);
    }
};
static int bad = 0;
static void check(bool ok, const char *what, float v) { printf("%s %-46s %.2f\n", ok ? "ok  " : "FAIL", what, v); bad += !ok; }

int main() {
    const float dt = 1 / 72.f;
    auto run = [&](Player &p, Controls &c, float secs) { for (float t = 0; t < secs; t += dt) p.step(c.step(dt), dt); };
    for (float amount : {1.f, .4f}) {
        Player p; Controls c; c.style(ARMS); run(p, c, .5f); c.move(0, amount); run(p, c, 5);
        check(-p.head.z / 5 > (amount == 1 ? 2.f : .8f), "walks forward, metres a second", -p.head.z / 5);
        check(std::fabs(p.head.x) < .8f, "keeps straight, metres aside", p.head.x);
        check(p.top < 1.6f, "doesn't bounce about, highest head", p.top);
        c.move(0, 0); run(p, c, 1); float z = p.head.z; run(p, c, 1); check(std::fabs(p.head.z - z) < .1f, "stops, metres after", p.head.z - z);
    }
    for (float down : {0.f, -.04f, .04f}) {              // standing still, looking about: nobody may go anywhere
        Player p; Controls c; c.style(ARMS); run(p, c, 1); V3 from = p.head;
        for (int i = 0; i < 400; ++i) { c.look(.03f, i < 30 ? down : 0); p.step(c.step(dt), dt); }
        run(p, c, 5); check(std::hypot(p.head.x - from.x, p.head.z - from.z) < .5f && len(p.vel) < .3f, "looks about without going anywhere, metres", std::hypot(p.head.x - from.x, p.head.z - from.z));
    }
    { Player p; Controls c; c.style(ARMS); c.look(-1.5707963f, 0); c.move(0, 1); run(p, c, 3); check(p.head.x > 4, "walks where it looks (right)", p.head.x); }
    { Player p; Controls c; c.style(ARMS); c.move(-1, 0); run(p, c, 3); check(p.head.x < -4, "steps left", p.head.x); }
    { Player p; Controls c; c.style(ARMS); c.move(0, -1); run(p, c, 3); check(p.head.z > 4, "walks back", p.head.z); }
    { Player p; Controls c; c.style(ARMS); run(p, c, .5f); c.press(JUMP, true); run(p, c, .1f); c.press(JUMP, false); run(p, c, 1); check(p.top > 1.3f && p.top < 3.5f, "jumps, head height", p.top); }
    { Player p; Controls c; c.style(ARMS); run(p, c, .5f); c.move(0, 1); run(p, c, .6f); float z = p.head.z; c.press(JUMP, true); run(p, c, .1f); c.press(JUMP, false); run(p, c, .7f); check(p.head.z - z < -1.6f && p.top > 1.0f, "jumps forward, metres", z - p.head.z); }
    for (float away : {.2f, .4f, .6f}) {
        Player p; p.w.wall = -away; Controls c; c.style(ARMS); run(p, c, .5f); c.press(CLIMB, true);
        run(p, c, 4); float y = p.head.y; check(y > 3, "climbs a wall in 4 s, metres", y);
        run(p, c, 6); check(p.head.y > y + 4, "and keeps climbing, metres after 10 s", p.head.y);
    }
    { Controls c; c.style(ARMS); c.step(dt); c.tap(1, .5f, .2f); V3 far{}; for (int i = 0; i < 40; ++i) { auto &f = c.step(dt); V3 d = f.hand[1].aim.p - f.head.p; if (len(d) > len(far)) far = d; }
      V3 want = norm({.5f * 1.1f, .2f * .55f, -1}); check(dot(norm(far), want) > .995f && len(far) > .9f, "a tap pokes what was tapped", len(far)); }
    { Controls c; c.step(dt); c.look(.4f, -.3f); c.tap(1, -.6f, .7f); bool pulled = false; float worst = 1; Q h = yawPitch(.4f, -.3f);
      for (int i = 0; i < 40; ++i) { auto &f = c.step(dt); if (f.hand[1].trigger > .5f) { pulled = true; worst = std::min(worst, dot(rot(f.hand[1].aim.q, {0, 0, -1}), norm(rot(h, {-.6f * 1.1f, .7f * .55f, -1})))); } }
      check(pulled && worst > .9999f, "a tap clicks exactly there", worst); check(c.step(dt).hand[1].trigger == 0, "and lets go", 0); }
    { Controls c; c.move(.5f, 1); auto &f = c.step(dt); check(f.stick[0][1] == 1 && f.stick[0][0] == .5f, "the stick is the thumbstick", f.stick[0][1]); }
    { Controls c; c.press(BTN_A, true); c.press(BTN_A, false); check(c.step(dt).buttons & BTN_A, "a very short press counts", 1); check(!(c.step(dt).buttons & BTN_A), "once", 0); }
    { Controls c; c.press(GRIP_R, true); c.move(1, 1); c.release(); auto &f = c.step(dt); check(!f.buttons && !f.stick[0][0], "leaving the game lets go of everything", 0); }
    { Controls c; c.camera(true); c.cameraHand(1, true, {.3f, 0, -.5f}, {}, 1, 0); auto &f = c.step(dt); check(len(f.hand[1].aim.p - V3{.3f, 1.6f, -.5f}) < .001f && f.hand[1].trigger == 1, "a camera hand is where it's seen", 0); }
    return bad;
}
