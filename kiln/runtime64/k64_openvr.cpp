// PocketKiln 64-bit runtime - a headset that isn't there: openvr_api.dll for VR games played on a flat screen.
// SPDX-License-Identifier: MIT
//
// A VR game made with OpenVR asks it for a headset, two tracked controllers and a play area. Here those are three poses
// that the app moves (touch controls or the camera's view of the player's hands): the game draws both eyes from the
// same place with a flat, screen-shaped view, and shows one of them in its window as it does on a PC's monitor.
//
// Interfaces are handed out in both forms OpenVR has: C++ objects (IVRSystem_019: a vtable, `this` first) and flat
// function tables (FnTable:IVRSystem_019, used from C#), with the same functions in the same order. The versions are
// those of OpenVR SDK 1.0.1x (Unity 2017-2019's own OpenVR support and the SteamVR plugin 1.x).
#include "k64_host.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace k64 {

bool g_vr = false;                       // the game's config says it's a VR game to play without a headset
void d3d_vr_picture(uint64_t texture, float u0, float v0, float u1, float v1);   // k64_d3d11.cpp
static std::mutex g_mu;

struct VrPose { float m[12]; float v[3]; float w[3]; };
static VrPose g_pose[3];                 // 0 head, 1 left hand, 2 right hand: OpenVR's standing space (metres, y up, -z ahead)
static uint64_t g_buttons[3], g_touched[3];
static float g_axis[3][5][2];
static uint32_t g_packet = 1;
static float g_pulse[3];                 // vibration asked for, 0-1, until the app takes it
static float g_tan_x = 1.35f, g_tan_y = 0.62f;
static uint32_t g_eye_w = 1560, g_eye_h = 720;
static float g_area = 3.0f;              // the play area's side, metres

static void identity(VrPose& p, float x, float y, float z) {
    std::memset(&p, 0, sizeof p);
    p.m[0] = p.m[5] = p.m[10] = 1;
    p.m[3] = x; p.m[7] = y; p.m[11] = z;
}
static void init_once() {
    static std::once_flag f;
    std::call_once(f, [] { identity(g_pose[0], 0, 1.7f, 0); identity(g_pose[1], -0.2f, 1.35f, -0.35f); identity(g_pose[2], 0.2f, 1.35f, -0.35f); });
}

// ---------------------------------------------------------------- what the app calls
// device 0 head, 1 left hand, 2 right hand; m: 3x4 row-major pose; v, w: velocity (m/s) and turning (rad/s)
void vr_set_pose(int dev, const float* m, const float* v, const float* w) {
    if (dev < 0 || dev > 2) return;
    init_once();
    std::lock_guard<std::mutex> lk(g_mu);
    std::memcpy(g_pose[dev].m, m, sizeof g_pose[dev].m);
    std::memcpy(g_pose[dev].v, v, 12);
    std::memcpy(g_pose[dev].w, w, 12);
}
void vr_set_buttons(int dev, uint64_t pressed, float trigger) {
    if (dev < 1 || dev > 2) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_buttons[dev] != pressed || g_axis[dev][1][0] != trigger) g_packet++;
    g_buttons[dev] = g_touched[dev] = pressed;
    g_axis[dev][1][0] = trigger;
}
void vr_set_view(uint32_t w, uint32_t h, float tan_x, float tan_y) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_eye_w = w; g_eye_h = h; g_tan_x = tan_x; g_tan_y = tan_y;
}
float vr_take_pulse(int dev) {
    std::lock_guard<std::mutex> lk(g_mu);
    float p = dev >= 1 && dev <= 2 ? g_pulse[dev] : 0;
    if (dev >= 1 && dev <= 2) g_pulse[dev] = 0;
    return p;
}

void vr_view_tangents(float* x, float* y) { *x = g_tan_x; *y = g_tan_y; }
void vr_step();                          // k64_vrhands.cpp: touch controls into poses

// ---------------------------------------------------------------- arguments
// o: 1 for a C++ object's method (its own address comes first), 0 for a flat function
static inline uint64_t ai(K64* c, int o, int n) { return arg(c, n + o); }
static inline uint32_t ai32(K64* c, int o, int n) { return (uint32_t)arg(c, n + o); }
static inline float af(K64* c, int o, int n) { n += o; return n < 4 ? c->x[n].f[0] : mf32(c->r[4] + 8 + 8 * (uint64_t)n); }
static inline void retf32(K64* c, float v) { c->x[0].q[0] = c->x[0].q[1] = 0; c->x[0].f[0] = v; }
#define V(name) static void name(K64* c, int o)
template <uint64_t N> static void Const(K64* c, int) { ret(c, N); }
V(Nothing) { (void)o; ret(c, 0); }
static void put_matrix(uint64_t p, const float* m, int n) { for (int k = 0; k < n; ++k) wf32(p + 4 * (uint64_t)k, m[k]); }
static const float IDENTITY34[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};

static void put_pose(uint64_t p, uint32_t dev) {
    std::memset((void*)p, 0, 80);
    if (dev > 2) return;
    put_matrix(p, g_pose[dev].m, 12);
    for (int k = 0; k < 3; ++k) { wf32(p + 48 + 4 * (uint64_t)k, g_pose[dev].v[k]); wf32(p + 60 + 4 * (uint64_t)k, g_pose[dev].w[k]); }
    w32(p + 72, 200);     // TrackingResult_Running_OK
    w8(p + 76, 1);        // the pose is valid
    w8(p + 77, 1);        // the device is connected
}
static void put_poses(uint64_t p, uint32_t n) {
    if (!p) return;
    std::lock_guard<std::mutex> lk(g_mu);
    for (uint32_t k = 0; k < n && k < 64; ++k) put_pose(p + 80 * (uint64_t)k, k);
}

// ---------------------------------------------------------------- IVRSystem_019
V(GetRecommendedRenderTargetSize) { if (ai(c, o, 0)) w32(ai(c, o, 0), g_eye_w); if (ai(c, o, 1)) w32(ai(c, o, 1), g_eye_h); ret(c, 0); }
// returning a matrix: the caller gives where to put it first (after `this` for a method)
V(GetProjectionMatrix) {
    uint64_t out = ai(c, o, 0);
    float n = af(c, o, 2), f = af(c, o, 3);
    float m[16] = {1 / g_tan_x, 0, 0, 0, 0, 1 / g_tan_y, 0, 0, 0, 0, -f / (f - n), -f * n / (f - n), 0, 0, -1, 0};
    put_matrix(out, m, 16);
    ret(c, out);
}
V(GetProjectionRaw) { wf32(ai(c, o, 1), -g_tan_x); wf32(ai(c, o, 2), g_tan_x); wf32(ai(c, o, 3), -g_tan_y); wf32(ai(c, o, 4), g_tan_y); ret(c, 0); }
V(ComputeDistortion) { uint64_t p = ai(c, o, 3); float u = af(c, o, 1), v = af(c, o, 2); for (int k = 0; k < 3; ++k) { wf32(p + 8 * (uint64_t)k, u); wf32(p + 8 * (uint64_t)k + 4, v); } ret(c, 1); }
V(IdentityMatrix) { uint64_t out = ai(c, o, 0); put_matrix(out, IDENTITY34, 12); ret(c, out); }
V(GetTimeSinceLastVsync) { if (ai(c, o, 0)) wf32(ai(c, o, 0), 0.001f); if (ai(c, o, 1)) w64(ai(c, o, 1), g_packet); ret(c, 1); }
V(GetDXGIOutputInfo) { if (ai(c, o, 0)) w32(ai(c, o, 0), 0); ret(c, 0); }
V(GetOutputDevice) { if (ai(c, o, 0)) w64(ai(c, o, 0), 0); ret(c, 0); }
V(GetDeviceToAbsoluteTrackingPose) { put_poses(ai(c, o, 2), ai32(c, o, 3)); ret(c, 0); }
V(GetSortedTrackedDeviceIndicesOfClass) {   // (class, out, count, relative to)
    uint32_t cls = ai32(c, o, 0), n = cls == 2 ? 2 : cls == 1 ? 1 : 0;
    uint64_t p = ai(c, o, 1);
    for (uint32_t k = 0; p && k < n && k < ai32(c, o, 2); ++k) w32(p + 4 * (uint64_t)k, cls == 2 ? 1 + k : 0);
    ret(c, n);
}
V(GetTrackedDeviceActivityLevel) { ret(c, ai32(c, o, 0) <= 2 ? 1 : 0); }     // being used
V(ApplyTransform) { std::memcpy((void*)ai(c, o, 0), (void*)ai(c, o, 1), 80); ret(c, 0); }
V(GetTrackedDeviceIndexForControllerRole) { uint32_t r = ai32(c, o, 0); ret(c, r == 1 || r == 2 ? r : 0xFFFFFFFFu); }
V(GetControllerRoleForTrackedDeviceIndex) { uint32_t d = ai32(c, o, 0); ret(c, d == 1 || d == 2 ? d : 0); }
V(GetTrackedDeviceClass) { uint32_t d = ai32(c, o, 0); ret(c, d == 0 ? 1 : d <= 2 ? 2 : 0); }
V(IsTrackedDeviceConnected) { ret(c, ai32(c, o, 0) <= 2); }
static void perr(uint64_t p, uint32_t e) { if (p) w32(p, e); }
static constexpr uint32_t UNKNOWN_PROPERTY = 4;
V(GetBoolTrackedDeviceProperty) { perr(ai(c, o, 2), 0); ret(c, 0); }
V(GetFloatTrackedDeviceProperty) {
    uint32_t p = ai32(c, o, 1);
    float v = p == 2002 ? 60.0f : p == 2001 ? 0.011f : p == 2003 ? 0.063f : p == 1012 ? 1.0f : 0.0f;   // refresh rate, vsync to photons, IPD, battery
    perr(ai(c, o, 2), v ? 0 : UNKNOWN_PROPERTY);
    retf32(c, v);
}
V(GetInt32TrackedDeviceProperty) {
    uint32_t d = ai32(c, o, 0), p = ai32(c, o, 1);
    uint32_t v = p == 1029 ? (d == 0 ? 1 : 2) : p == 3002 ? 1 : p == 3003 ? 3 : p == 3007 ? d : 0;     // class; a trackpad and a trigger; role hint
    perr(ai(c, o, 2), v ? 0 : UNKNOWN_PROPERTY);
    ret(c, v);
}
V(GetUint64TrackedDeviceProperty) {
    uint64_t v = ai32(c, o, 1) == 3001 ? (1ull | 2ull | 4ull | 1ull << 32 | 1ull << 33) : 0;           // the buttons there are
    perr(ai(c, o, 2), v ? 0 : UNKNOWN_PROPERTY);
    ret(c, v);
}
V(GetMatrix34TrackedDeviceProperty) { uint64_t out = ai(c, o, 0); perr(ai(c, o, 3), UNKNOWN_PROPERTY); put_matrix(out, IDENTITY34, 12); ret(c, out); }
V(GetArrayTrackedDeviceProperty) { perr(ai(c, o, 5), UNKNOWN_PROPERTY); ret(c, 0); }
V(GetStringTrackedDeviceProperty) {   // (device, property, buffer, size, error)
    uint32_t d = ai32(c, o, 0), p = ai32(c, o, 1), size = ai32(c, o, 3);
    std::string s;
    switch (p) {
    case 1000: s = "flat"; break;                                      // tracking system
    case 1001: s = d == 0 ? "Flat screen" : "Hand"; break;             // model
    case 1002: s = d == 0 ? "KILN-0" : d == 1 ? "KILN-1" : "KILN-2"; break;
    case 1005: s = "PocketKiln"; break;                                // manufacturer
    default: break;
    }
    if (d > 2 || s.empty()) { perr(ai(c, o, 4), UNKNOWN_PROPERTY); ret(c, 0); return; }
    if (ai(c, o, 2) && size > s.size()) { std::memcpy((void*)ai(c, o, 2), s.c_str(), s.size() + 1); perr(ai(c, o, 4), 0); }
    else perr(ai(c, o, 4), 3);                                         // the buffer is too small
    ret(c, s.size() + 1);
}
static uint64_t empty_string() { static uint64_t p = [] { uint64_t a = vmalloc(64); std::memcpy((void*)a, "Unknown", 8); return a; }(); return p; }
V(SomeName) { (void)o; ret(c, empty_string()); }
V(GetHiddenAreaMesh) { uint64_t out = ai(c, o, 0); w64(out, 0); w64(out + 8, 0); ret(c, out); }        // {vertices, triangles}: none
static void put_state(uint64_t p, uint32_t d, uint32_t size) {
    if (!p) return;
    uint8_t s[64] = {};
    std::lock_guard<std::mutex> lk(g_mu);
    std::memcpy(s, &g_packet, 4);
    std::memcpy(s + 8, &g_buttons[d], 8);
    std::memcpy(s + 16, &g_touched[d], 8);
    std::memcpy(s + 24, g_axis[d], 40);
    std::memcpy((void*)p, s, std::min<uint32_t>(size, 64));
}
V(GetControllerState) { uint32_t d = ai32(c, o, 0); if (d < 1 || d > 2) { ret(c, 0); return; } put_state(ai(c, o, 1), d, ai32(c, o, 2)); ret(c, 1); }
V(GetControllerStateWithPose) {
    uint32_t d = ai32(c, o, 1);         // (the head too: it has a pose and no buttons)
    if (d > 2) { ret(c, 0); return; }
    put_state(ai(c, o, 2), d, ai32(c, o, 3));
    if (ai(c, o, 4)) { std::lock_guard<std::mutex> lk(g_mu); put_pose(ai(c, o, 4), d); }
    ret(c, 1);
}
V(TriggerHapticPulse) {   // (device, axis, microseconds)
    uint32_t d = ai32(c, o, 0);
    if (d == 1 || d == 2) { std::lock_guard<std::mutex> lk(g_mu); g_pulse[d] = std::max(g_pulse[d], std::min(1.0f, (float)(ai(c, o, 2) & 0xFFFF) / 3999.0f)); }
    ret(c, 0);
}

// ---------------------------------------------------------------- IVRCompositor_022
static float g_grid = 0;
static uint64_t g_frame = 0;
// the game's frame: held to the screen's 60 a second, then the poses to draw it with
V(WaitGetPoses) {
    static auto next = std::chrono::steady_clock::now();
    const auto step = std::chrono::nanoseconds(16666667);
    auto now = std::chrono::steady_clock::now();
    if (next > now) std::this_thread::sleep_until(next);
    next = std::max(next + step, now);
    g_frame++;
    vr_step();
    put_poses(ai(c, o, 0), ai32(c, o, 1));
    put_poses(ai(c, o, 2), ai32(c, o, 3));
    ret(c, 0);
}
// the picture for an eye, (eye, Texture_t { D3D11 texture, type, color space }, bounds, flags): the left one is what the
// screen shows (k64_d3d11.cpp's Present), whole, rather than the game's own window: its mirror cuts the edges off
V(Submit) {
    uint64_t t = ai(c, o, 1);
    uint64_t b = ai(c, o, 2);            // which part of it: half each, when both eyes share a texture
    if (ai32(c, o, 0) == 0 && t && m32(t + 8) == 0) d3d_vr_picture(m64(t), b ? mf32(b) : 0, b ? mf32(b + 4) : 0, b ? mf32(b + 8) : 1, b ? mf32(b + 12) : 1);
    ret(c, 0);
}
V(GetLastPoses) { put_poses(ai(c, o, 0), ai32(c, o, 1)); put_poses(ai(c, o, 2), ai32(c, o, 3)); ret(c, 0); }
V(GetLastPoseForTrackedDeviceIndex) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (int k = 1; k <= 2; ++k) if (ai(c, o, k)) put_pose(ai(c, o, k), ai32(c, o, 0));
    ret(c, 0);
}
V(FadeGrid) { g_grid = ai(c, o, 1) & 0xFF ? 1.0f : 0.0f; ret(c, 0); }
V(GetCurrentGridAlpha) { (void)o; retf32(c, g_grid); }
V(GetFrameTimeRemaining) { (void)o; retf32(c, 0.01f); }
V(GetCurrentFadeColor) { uint64_t out = ai(c, o, 0); std::memset((void*)out, 0, 16); ret(c, out); }

// ---------------------------------------------------------------- IVRChaperone_003
V(GetPlayAreaSize) { wf32(ai(c, o, 0), g_area); wf32(ai(c, o, 1), g_area); ret(c, 1); }
V(GetPlayAreaRect) {
    const float h = g_area / 2;
    const float q[12] = {h, 0, h, -h, 0, h, -h, 0, -h, h, 0, -h};
    put_matrix(ai(c, o, 0), q, 12);
    ret(c, 1);
}
V(GetBoundsColor) { uint64_t p = ai(c, o, 0); for (uint32_t k = 0; p && k < ai32(c, o, 1); ++k) std::memset((void*)(p + 16 * (uint64_t)k), 0, 16); if (ai(c, o, 3)) std::memset((void*)ai(c, o, 3), 0, 16); ret(c, 0); }

// ---------------------------------------------------------------- IVROverlay_018
V(FindOverlay) { if (ai(c, o, 1)) w64(ai(c, o, 1), 0x0E1); ret(c, 0); }
V(CreateOverlay) { if (ai(c, o, 2)) w64(ai(c, o, 2), 0x0E1); ret(c, 0); }

// ---------------------------------------------------------------- IVRSettings_002 (section, key, error)
V(SettingsFloat) { perr(ai(c, o, 2), 0); retf32(c, 0); }
V(SettingsInt) { perr(ai(c, o, 2), 0); ret(c, 0); }

// ---------------------------------------------------------------- handing the interfaces out
using VFn = void (*)(K64*, int);
template <VFn F> struct Th { static void flat(K64* c) { F(c, 0); } static void method(K64* c) { F(c, 1); } };
struct Entry { HostFn flat, method; };
#define E(F) Entry{Th<F>::flat, Th<F>::method}
#define OK Entry{Th<Const<0>>::flat, Th<Const<0>>::method}
#define YES Entry{Th<Const<1>>::flat, Th<Const<1>>::method}

static const std::vector<Entry>& interface_table(const std::string& n) {
    static const std::vector<Entry> none;
    static const std::vector<Entry> sys = {E(GetRecommendedRenderTargetSize), E(GetProjectionMatrix), E(GetProjectionRaw), E(ComputeDistortion),
        E(IdentityMatrix), E(GetTimeSinceLastVsync), OK, E(GetDXGIOutputInfo), E(GetOutputDevice), YES, YES, E(GetDeviceToAbsoluteTrackingPose),
        OK, E(IdentityMatrix), E(IdentityMatrix), E(GetSortedTrackedDeviceIndicesOfClass), E(GetTrackedDeviceActivityLevel), E(ApplyTransform),
        E(GetTrackedDeviceIndexForControllerRole), E(GetControllerRoleForTrackedDeviceIndex), E(GetTrackedDeviceClass), E(IsTrackedDeviceConnected),
        E(GetBoolTrackedDeviceProperty), E(GetFloatTrackedDeviceProperty), E(GetInt32TrackedDeviceProperty), E(GetUint64TrackedDeviceProperty),
        E(GetMatrix34TrackedDeviceProperty), E(GetArrayTrackedDeviceProperty), E(GetStringTrackedDeviceProperty), E(SomeName), OK, OK, E(SomeName),
        E(GetHiddenAreaMesh), E(GetControllerState), E(GetControllerStateWithPose), E(TriggerHapticPulse), E(SomeName), E(SomeName),
        YES, OK, OK, OK, OK, OK, OK, OK};
    static const std::vector<Entry> comp = {OK, YES, E(WaitGetPoses), E(GetLastPoses), E(GetLastPoseForTrackedDeviceIndex), E(Submit), OK, OK, OK, OK,
        E(GetFrameTimeRemaining), OK, OK, E(GetCurrentFadeColor), E(FadeGrid), E(GetCurrentGridAlpha), OK, OK, OK, OK, OK, YES, OK, OK, YES,
        OK, OK, OK, OK, OK, OK, OK, OK, YES, OK, YES, OK, OK, OK, OK, OK, OK, OK};
    static const std::vector<Entry> chap = {YES, E(GetPlayAreaSize), E(GetPlayAreaRect), OK, OK, E(GetBoundsColor), OK, OK};
    static const std::vector<Entry> chaps = [] { std::vector<Entry> v(20, OK); v[2] = E(GetPlayAreaSize); v[3] = E(GetPlayAreaRect); return v; }();
    static const std::vector<Entry> over = [] { std::vector<Entry> v(82, OK); v[0] = E(FindOverlay); v[1] = E(CreateOverlay); v[9] = E(SomeName); return v; }();
    static const std::vector<Entry> models = [] { std::vector<Entry> v(18, OK); v[0] = v[2] = Entry{Th<Const<301>>::flat, Th<Const<301>>::method}; v[17] = E(SomeName); return v; }();
    static const std::vector<Entry> sett = [] { std::vector<Entry> v(12, OK); v[0] = E(SomeName); v[6] = v[7] = E(SettingsInt); v[8] = E(SettingsFloat); return v; }();
    static const std::vector<Entry> apps = [] { std::vector<Entry> v(31, OK); v[13] = v[27] = E(SomeName); return v; }();
    static const std::vector<Entry> shots(7, OK), camera(12, OK);
    if (n == "IVRScreenshots_001") return shots;
    if (n == "IVRTrackedCamera_003") return camera;
    if (n == "IVRSystem_019") return sys;
    if (n == "IVRCompositor_022") return comp;
    if (n == "IVRChaperone_003") return chap;
    if (n == "IVRChaperoneSetup_005") return chaps;
    if (n == "IVROverlay_018") return over;
    if (n == "IVRRenderModels_005") return models;
    if (n == "IVRSettings_002") return sett;
    if (n == "IVRApplications_006") return apps;
    return none;
}
static uint64_t interface_object(const std::string& asked) {
    static std::mutex mu;
    static std::map<std::string, uint64_t> made;
    std::lock_guard<std::mutex> lk(mu);
    auto it = made.find(asked);
    if (it != made.end()) return it->second;
    bool flat = asked.rfind("FnTable:", 0) == 0;
    std::string n = flat ? asked.substr(8) : asked;
    const auto& t = interface_table(n);
    if (t.empty()) { log("OpenVR: %s isn't one of the interfaces here", asked.c_str()); return made[asked] = 0; }
    uint64_t p = vmalloc(16 + 8 * (t.size() + 1));      // an object: its vtable's address, then the vtable
    w64(p, p + 16);
    for (size_t k = 0; k < t.size(); ++k) w64(p + 16 + 8 * k, make_thunk("OpenVR " + n + " " + std::to_string(k), flat ? t[k].flat : t[k].method));
    return made[asked] = flat ? p + 16 : p;
}

#undef E
#define FN(name) static void name(K64* c)
static uint32_t g_token = 0;
FN(VR_InitInternal) { init_once(); if (arg(c, 0)) w32(arg(c, 0), 0); g_token++; log("OpenVR: a flat screen for a headset"); ret(c, g_token); }
FN(VR_ShutdownInternal) { ret(c, 0); }
FN(VR_True) { ret(c, g_vr); }
FN(VR_GetGenericInterface) {
    uint64_t p = arg(c, 0) ? interface_object(gstr(arg(c, 0))) : 0;
    if (arg(c, 1)) w32(arg(c, 1), p ? 0 : 105);         // VRInitError_Init_InterfaceNotFound
    ret(c, p);
}
FN(VR_IsInterfaceVersionValid) { std::string n = gstr(arg(c, 0)); ret(c, !interface_table(n.rfind("FnTable:", 0) == 0 ? n.substr(8) : n).empty()); }
FN(VR_GetInitToken) { ret(c, g_token); }
FN(VR_ErrorText) { ret(c, empty_string()); }

// a Unity player told how big its picture is: the shape of the view above, so nothing is cut off
std::string vr_game_args() {
    if (!g_vr) return "";
    return " -screen-width " + std::to_string(g_eye_w) + " -screen-height " + std::to_string(g_eye_h) + " -screen-fullscreen 0";
}

void register_openvr() {
    if (std::getenv("KILN_VR")) g_vr = true;
    if (const char* v = std::getenv("KILN_VR_VIEW")) std::sscanf(v, "%u,%u,%f,%f", &g_eye_w, &g_eye_h, &g_tan_x, &g_tan_y);
    const char* dll = "openvr_api.dll";
    reg_import(dll, "VR_InitInternal", VR_InitInternal);
    reg_import(dll, "VR_InitInternal2", VR_InitInternal);
    reg_import(dll, "VR_ShutdownInternal", VR_ShutdownInternal);
    reg_import(dll, "VR_IsHmdPresent", VR_True);
    reg_import(dll, "VR_IsRuntimeInstalled", VR_True);
    reg_import(dll, "VR_GetGenericInterface", VR_GetGenericInterface);
    reg_import(dll, "VR_IsInterfaceVersionValid", VR_IsInterfaceVersionValid);
    reg_import(dll, "VR_GetInitToken", VR_GetInitToken);
    reg_import(dll, "VR_GetStringForHmdError", VR_ErrorText);
    reg_import(dll, "VR_GetVRInitErrorAsSymbol", VR_ErrorText);
    reg_import(dll, "VR_GetVRInitErrorAsEnglishDescription", VR_ErrorText);
}

} // namespace k64
