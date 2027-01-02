// Plays a small puzzle box with the bare hands that touch makes, by the rules such a game has (taken with a pinch near
// it; stretched by two pinches whose middle is inside): does a finger carry it, do two stretch it, does the view turn?
//   g++ -std=c++17 -I../runtime bare.cpp ../runtime/controls.cpp ../runtime/hand.cpp ../runtime/bare.cpp -o bare && ./bare
#include "controls.h"
#include "hand.h"
#include <cstdio>
#include <initializer_list>
#include <functional>
using namespace vr;
static int bad = 0;
static void check(bool ok, const char *w) { printf("%s %s\n", ok ? "ok  " : "FAIL", w); bad += !ok; }

struct Box {                                       // the game's side
    V3 c{0, 1.38f, -.45f}; float half = .09f, scale = 1; bool was[2] = {}, held[2] = {}; V3 from[2], start; float apart = 0, at = 1; bool two = false;
    int clicks = 0, grabs = 0; V3 clicked; bool pinching = false;
    void step(const Frame &f) {
        V3 p[2]; bool now[2];
        for (int h = 0; h < 2; ++h) {
            Fingers g = bend(h, f.bareHand[h].pinch);
            V3 a = (f.bareHand[h].wrist * g.at[THUMB + 3]).p, b = (f.bareHand[h].wrist * g.at[INDEX + 4]).p;
            p[h] = (a + b) * .5f; now[h] = len(a - b) < .015f;
            V3 d = p[h] - c;
            if (now[h] && !was[h] && !f.bareHand[h].pointing && std::fmax(std::fabs(d.x), std::fmax(std::fabs(d.y), std::fabs(d.z))) < half * 1.6f) held[h] = true, ++grabs, from[h] = p[h], start = c;
            if (!now[h]) held[h] = false;
            was[h] = now[h];
        }
        V3 mid = (p[0] + p[1]) * .5f - c; bool in = std::fabs(mid.x) < half && std::fabs(mid.y) < half && std::fabs(mid.z) < half;
        if (now[0] && now[1] && !two && in) two = true, apart = len(p[0] - p[1]), at = scale;
        if (!now[0] || !now[1]) two = false;
        if (two) scale = at * len(p[0] - p[1]) / apart;
        else for (int h = 0; h < 2; ++h) if (held[h]) c = start + (p[h] - from[h]);
        bool click = f.bareHand[1].pointing && f.bareHand[1].pinch > .9f;
        if (click && !pinching) ++clicks, clicked = rot(f.bareHand[1].ray.q, {0, 0, -1});
        pinching = click;
    }
};
int main() {
    for (int h : {0, 1}) for (float t : {0.f, 1.f}) {
        Fingers f = bend(h, t); float gap = len(f.at[THUMB + 3].p - f.at[INDEX + 4].p);
        check(t ? gap < .008f : gap > .06f, t ? "thumb and forefinger meet" : "an open hand is open");
        check(len((f.at[INDEX + 4].p + f.at[THUMB + 3].p) * .5f - pinchPoint(h, t)) < .001f, "where the hand says they do");
        for (int j = 0; j < JOINTS; ++j) { Q q = f.at[j].q; if (std::fabs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1) > .001f) check(false, "a turn is a turn"); }
    }
    for (float dt : {1 / 30.f, 1 / 60.f, 1 / 120.f}) for (bool known : {true, false}) {
        printf("-- %d a second, the game %s\n", int(1 / dt + .5f), known ? "says where its box is" : "can't be asked");
        Controls c; Box b; c.style(HANDS); c.view(1.3f, .6f); Frame f;
        auto run = [&](float secs, std::function<void(float)> each = nullptr) { for (float t = 0; t < secs; t += dt) { if (each) each(t / secs); if (known) { Controls::Thing t{b.c, {b.half, b.half, b.half}}; c.targets(&t, 1); } f = c.step(dt); b.step(f); } };
        auto seen = [&](V3 p) { V3 q = rot(conj(f.head.q), p - f.head.p); return V3{q.x / -q.z / 1.3f, q.y / -q.z / .6f, -q.z}; };
        run(1); V3 s = seen(b.c); check(std::fabs(s.x) < .1f && std::fabs(s.y) < .3f && s.z > .3f, "the box is in the middle of the picture"); check(b.grabs == 0, "hands at rest take nothing");
        check(!f.hand[0].tracked && f.bare, "there are no controllers");
        V3 from = b.c; c.finger(1, 0, s.x, s.y); run(.5f, [&](float t) { c.finger(1, 1, s.x + .3f * t, s.y + .2f * t); }); run(.2f); V3 now = seen(b.c); c.finger(1, 2, 0, 0); run(.6f);
        check(std::fabs(now.x - s.x - .3f) < .09f && std::fabs(now.y - s.y - .2f) < .09f, "one finger carries it"); check(len(seen(b.c) - now) < .03f, "and it stays where it's let go"); check(len(b.c - from) > .05f, "it really moved");
        check(std::fabs(b.scale - 1) < .001f, "without stretching it");
        s = seen(b.c); c.finger(1, 0, s.x - .12f, s.y); c.finger(2, 0, s.x + .12f, s.y); run(.4f); run(.6f, [&](float t) { c.finger(1, 1, s.x - .12f - .14f * t, s.y); c.finger(2, 1, s.x + .12f + .14f * t, s.y); }); run(.2f);
        float big = b.scale; c.finger(1, 2, 0, 0); c.finger(2, 2, 0, 0); run(.5f); check(big > 1.7f && big < 2.6f, "two fingers stretch what is inside"); check(len(seen(b.c) - s) < .1f, "and it stays there");
        s = seen(b.c); c.finger(1, 0, s.x - .28f, s.y); c.finger(2, 0, s.x + .28f, s.y); run(.3f); run(.6f, [&](float t) { c.finger(1, 1, s.x - .28f + .14f * t, s.y); c.finger(2, 1, s.x + .28f - .14f * t, s.y); });
        check(b.scale < big * .75f, "and squeeze it"); c.finger(1, 2, 0, 0); c.finger(2, 2, 0, 0); run(.5f);
        int grabs = b.grabs; Pose was = f.head; c.finger(1, 0, -.9f, .8f); run(.5f, [&](float t) { c.finger(1, 1, -.9f + .5f * t, .8f - .6f * t); }); c.finger(1, 2, 0, 0); run(.3f);
        check(b.grabs == grabs && len(f.head.p - was.p) > .15f && f.head.p.y > was.p.y + .05f, "beside it a finger turns the view, and down looks from above");
        V3 middle = f.head.p + rot(f.head.q, {0, 0, -.5f}), then = was.p + rot(was.q, {0, 0, -.5f}); check(len(middle - then) < .02f, "round the middle of the small world");
        was = f.head; c.finger(1, 0, -.9f, .8f); c.finger(2, 0, -.7f, .8f); run(.5f, [&](float t) { c.finger(1, 1, -.9f - .1f * t, .8f); c.finger(2, 1, -.7f + .5f * t, .8f); }); c.finger(1, 2, 0, 0); c.finger(2, 2, 0, 0); run(.4f);
        check(len(f.head.p - middle) < .4f && b.grabs == grabs, "two beside it come nearer");
        was = f.head; c.finger(1, 0, -.9f, .8f); c.finger(2, 0, -.6f, .8f); run(.5f, [&](float t) { c.finger(1, 1, -.9f + .4f * t, .8f); c.finger(2, 1, -.6f + .4f * t, .8f); }); c.finger(1, 2, 0, 0); c.finger(2, 2, 0, 0); run(.5f);
        V3 slid = rot(conj(was.q), f.head.p - was.p); check(slid.x < -.08f && std::fabs(slid.z) < .02f && b.grabs == grabs, "and push it aside");
        if (known) { V3 home = b.c; V3 to{-.4f, 1.38f, -.35f}, go = home; run(.5f, [&](float t) { b.c = mix(go, to, t); }); run(2); V3 v = seen(b.c); check(std::fabs(v.x) < .45f, "what turns up at the side is looked at"); b.c = home; run(2); }
        c.finger(1, 0, .5f, .7f); run(.08f); c.finger(1, 2, 0, 0); run(.6f); V3 d = norm(rot(f.head.q, {.5f * 1.3f, .7f * .6f, -1}));
        check(b.clicks == 1 && dot(d, b.clicked) > .9999f, "a tap clicks once, exactly there"); check(b.grabs == grabs, "and takes nothing");
        c.press(BTN_MENU, true); run(.1f); check(f.bareHand[0].menu && !f.bareHand[1].menu, "Menu is the left hand's"); c.press(BTN_MENU, false);
        {   // the camera's hands
            Controls e; e.style(HANDS); e.camera(true); for (int i = 0; i < 30; ++i) { e.cameraHand(1, true, {.1f, -.2f, -.45f}, {}, i > 10 ? 1.f : 0.f, 0); f = e.step(dt); }
            V3 back = rot(f.bareHand[1].wrist.q, {0, 1, 0}), at = (f.bareHand[1].wrist * Pose{{}, pinchPoint(1, 1)}).p - f.head.p;
            check(back.x > .99f && f.bareHand[1].pinch == 1 && f.bareHand[0].pinch == 0, "a hand seen by the camera pinches, thumb up"); check(len(at - V3{.1f, -.2f, -.45f}) < .01f, "where it is");
        }
        c.finger(1, 0, seen(b.c).x, seen(b.c).y); run(.4f); c.release(); run(.5f); check(!b.held[0] && !b.held[1], "leaving the game lets go");
    }
    for (float half : {.045f, .013f}) {               // a puzzle with two boxes, big and small
        printf("-- two boxes, %.0f cm\n", half * 200);
        Controls c; Box b[2]; c.style(HANDS); c.view(1.5f, .7f); Frame f; const float dt = 1 / 60.f;
        b[0].c = {-.15f, 1.40f, -.50f}; b[1].c = {.14f, 1.35f, -.38f}; b[0].half = b[1].half = half;
        auto run = [&](float secs, std::function<void(float)> each = nullptr) { for (float t = 0; t < secs; t += dt) { if (each) each(t / secs); Controls::Thing all[2]; for (int i = 0; i < 2; ++i) all[i] = {b[i].c, {half, half, half}}; c.targets(all, 2); f = c.step(dt); for (auto &x : b) x.step(f); } };
        auto seen = [&](V3 p) { V3 q = rot(conj(f.head.q), p - f.head.p); return V3{q.x / -q.z / 1.5f, q.y / -q.z / .7f, -q.z}; };
        run(1);
        for (int i : {0, 1}) {
            V3 s = seen(b[i].c), other = b[1 - i].c, was = b[i].c; float still = b[1 - i].scale, at = b[i].scale;
            c.finger(1, 0, s.x, s.y); run(.5f, [&](float t) { c.finger(1, 1, s.x, s.y + .25f * t); }); c.finger(1, 2, 0, 0); run(.5f);
            check(len(b[i].c - was) > .04f && len(b[1 - i].c - other) < .001f, i ? "one finger carries the second box alone" : "one finger carries the first box alone");
            s = seen(b[i].c); c.finger(1, 0, s.x - .08f, s.y + .02f); run(.05f); c.finger(2, 0, s.x + .1f, s.y); run(.4f); run(.5f, [&](float t) { c.finger(1, 1, s.x - .08f - .1f * t, s.y + .02f); c.finger(2, 1, s.x + .1f + .1f * t, s.y); });
            check(b[i].scale > at * 1.6f && b[1 - i].scale == still, "two fingers stretch it alone"); c.finger(1, 2, 0, 0); c.finger(2, 2, 0, 0); run(.5f);
            s = seen(b[i].c); at = b[i].scale; c.finger(1, 0, s.x, s.y); run(.6f, [&](float t) { c.finger(1, 1, s.x - .1f * t, s.y); }); V3 held = b[i].c; c.finger(2, 0, s.x + .1f, s.y); run(.4f); check(len(b[i].c - held) < .02f, "a second finger doesn't pull it away");
            run(.5f, [&](float t) { c.finger(1, 1, s.x - .1f - .1f * t, s.y); c.finger(2, 1, s.x + .1f + .1f * t, s.y); }); check(b[i].scale > at * 1.5f, "and stretches what the first one held"); c.finger(1, 2, 0, 0); c.finger(2, 2, 0, 0); run(.5f);
        }
    }
    {
        printf("-- a planet further away\n");
        Controls c; Box b; b.half = .045f; c.style(HANDS); c.view(1.5f, .7f); Frame f; const float dt = 1 / 60.f; V3 planet{.16f, 1.42f, -.66f}, start = b.c;
        auto run = [&](float secs, std::function<void(float)> each = nullptr) { for (float t = 0; t < secs; t += dt) { if (each) each(t / secs); Controls::Thing one{b.c, {b.half, b.half, b.half}}; c.targets(&one, 1); c.spots(&planet, 1); f = c.step(dt); b.step(f); } };
        auto seen = [&](V3 p) { V3 q = rot(conj(f.head.q), p - f.head.p); return V3{q.x / -q.z / 1.5f, q.y / -q.z / .7f, -q.z}; };
        run(1); V3 s = seen(b.c), to = seen(planet); c.finger(1, 0, s.x + .03f, s.y); run(.3f); check(len(b.c - start) < .003f, "taken, it stays where it is");
        run(.8f, [&](float t) { c.finger(1, 1, s.x + .03f + (to.x - s.x) * t, s.y + (to.y - s.y) * t); }); run(.5f); check(len(b.c - planet) < .02f, "carried over a planet it goes round the planet, not in front of it"); V3 there = b.c; c.finger(1, 2, 0, 0); run(.5f); check(len(b.c - there) < .006f, "and stays there");
    }
    for (int turn = 0; turn < 4; ++turn) {            // the room's camera: covers the screen, the right way up, not stretched
        float wide = turn & 1 ? 2.17f : .46f, narrow = .5625f, m[4]; cover(turn, wide, narrow, m);
        auto at = [&](float x, float y) { return V3{(x * m[0] + y * m[1]) * narrow, x * m[2] + y * m[3], 0}; };   // in the picture, its height 1
        float most = 0; for (float x : {-.5f, .5f}) for (float y : {-.5f, .5f}) most = std::fmax(most, std::fmax(std::fabs(at(x, y).x) / narrow, std::fabs(at(x, y).y)));
        check(std::fabs(most - .5f) < .001f, "the camera fills the screen"); check(std::fabs(len(at(.5f, 0)) / wide - len(at(0, .5f))) < .001f, "and isn't stretched");
        const V3 up[] = {{0, 1, 0}, {1, 0, 0}, {0, -1, 0}, {-1, 0, 0}};   // where the screen's top is on the phone: turned a quarter, its right-hand side
        check(dot(norm(at(0, .5f)), up[turn]) > .999f, "the right way up");
    }
    printf("%d wrong\n", bad); return bad;
}
