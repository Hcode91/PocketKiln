// PocketKiln runtime - ADVAPI32, SHELL32, GDI32, WINMM, OLE32, steam_api, GDI+, XInput, DirectInput8.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"
#include "rt_d3d9.h"   // com_addref_obj
#include "platform.h"

#include <deque>
#include <condition_variable>
#include <algorithm>
#include <atomic>
#include <map>
#include <vector>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <sched.h>
#include <chrono>
#include <thread>
#include <mutex>
#include <unordered_map>

namespace krt {

#define A(n) arg(c, n)

// ------------------------------------------------------------------ advapi32 / shell32 / gdi32 / winmm
static void SHGetSpecialFolderLocation(KCpu* c) { wr32(A(2), galloc(16, true)); ret(c, 3, 0); }
static void SHGetPathFromIDListA(KCpu* c) { gputs(A(1), "C:\\Game\\UserData"); ret(c, 2, 1); }
static void GetStockObject(KCpu* c) { ret(c, 1, 0x40001); }
static void timeGetTime(KCpu* c) {
    static double t0 = now_seconds();
    ret(c, 0, (uint32_t)((now_seconds() - t0) * 1000.0) + 100000);
}

// ------------------------------------------------------------------ ole32
static void CoInitialize(KCpu* c) { ret(c, 1, 0); }
static void CoUninitialize(KCpu* c) { ret(c, 0, 0); }
bool xaudio2_create(uint32_t clsid, uint32_t out);   // rt_xaudio2.cpp
// CommandLineToArgvW (command line, count*): split on spaces, with "quoted" parts; one block holding the pointers
// and the strings (the game frees it with LocalFree)
static void CommandLineToArgvW(KCpu* c) {
    std::u16string line;
    for (uint32_t p = A(0); p && rd16(p); p += 2) line.push_back((char16_t)rd16(p));
    std::vector<std::u16string> args;
    std::u16string cur; bool quoted = false, any = false;
    for (char16_t ch : line) {
        if (ch == u'"') { quoted = !quoted; any = true; continue; }
        if ((ch == u' ' || ch == u'\t') && !quoted) { if (any || !cur.empty()) args.push_back(cur); cur.clear(); any = false; continue; }
        cur.push_back(ch);
    }
    if (any || !cur.empty()) args.push_back(cur);
    uint32_t bytes = 4 * ((uint32_t)args.size() + 1);
    for (auto& a : args) bytes += 2 * ((uint32_t)a.size() + 1);
    uint32_t blk = galloc(bytes, true), str = blk + 4 * ((uint32_t)args.size() + 1);
    for (size_t i = 0; i < args.size(); ++i) {
        wr32(blk + 4 * (uint32_t)i, str);
        for (char16_t ch : args[i]) { wr16(str, ch); str += 2; }
        wr16(str, 0); str += 2;
    }
    if (A(1)) wr32(A(1), (uint32_t)args.size());
    ret(c, 2, blk);
}
// GetAdaptersInfo (IP_ADAPTER_INFO*, size*): one network adapter with a made-up address (a game that names its
// player or seeds a number from it gets the same one each time)
static void GetAdaptersInfo(KCpu* c) {
    const uint32_t need = 640;   // sizeof(IP_ADAPTER_INFO)
    uint32_t sz = A(1) ? rd32(A(1)) : 0;
    if (!A(0) || sz < need) { if (A(1)) wr32(A(1), need); ret(c, 2, 111); return; }   // ERROR_BUFFER_OVERFLOW
    uint32_t a = A(0);
    memset(KMEM + a, 0, need);
    wr32(a + 4, 1);                          // ComboIndex
    gputs(a + 8, "{4B1D5E2A-7C9F-4E3B-9A61-2D8C0F5B7E34}");   // AdapterName[260]
    gputs(a + 268, "PocketKiln network adapter");             // Description[132]
    wr32(a + 400, 6);                        // AddressLength
    static const uint8_t mac[6] = {0x02, 0x50, 0x4B, 0x4C, 0x4E, 0x01};   // locally administered
    memcpy(KMEM + a + 404, mac, 6);          // Address[8]
    wr32(a + 412, 1);                        // Index
    wr32(a + 416, 6);                        // Type: ethernet
    gputs(a + 428 + 4, "127.0.0.1");         // IpAddressList.IpAddress
    gputs(a + 428 + 20, "255.0.0.0");        // IpAddressList.IpMask
    ret(c, 2, 0);
}
bool amstream_create(uint32_t clsid, uint32_t out);   // rt_amstream.cpp
extern bool g_ddraw_on;                               // rt_ddraw.cpp
static void CoCreateInstance(KCpu* c) {
    if (g_ddraw_on && A(0) && A(4) && amstream_create(A(0), A(4))) { ret(c, 5, 0); return; }
    if (A(0) && A(4) && xaudio2_create(A(0), A(4))) { ret(c, 5, 0); return; }
    if (A(4)) wr32(A(4), 0);
    static int told = 0;
    if (A(0) && told++ < 8)
        log("CoCreateInstance: no class {%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", rd32(A(0)), rd16(A(0) + 4), rd16(A(0) + 6), rd8(A(0) + 8), rd8(A(0) + 9),
            rd8(A(0) + 10), rd8(A(0) + 11), rd8(A(0) + 12), rd8(A(0) + 13), rd8(A(0) + 14), rd8(A(0) + 15));
    ret(c, 5, 0x80040154u);   // REGDB_E_CLASSNOTREG
}
// version.dll: a file's version resource (VS_VERSION_INFO: a tree of { length, value length, text or not, name, value, children })
static std::string version_block(uint32_t name) {
    std::string d;
    if (FILE* f = name ? std::fopen(host_path(gstr(name)).c_str(), "rb") : nullptr) {
        char b[65536];
        for (size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0 && d.size() < (64u << 20);) d.append(b, n);
        std::fclose(f);
    }
    std::string key;
    for (char ch : std::string("VS_VERSION_INFO")) { key += ch; key += '\0'; }
    size_t at = d.find(key);
    if (at == std::string::npos || at < 6) return "";
    size_t len = (uint8_t)d[at - 6] | (uint8_t)d[at - 5] << 8;
    return at - 6 + len <= d.size() ? d.substr(at - 6, len) : "";
}
static void GetFileVersionInfoSizeA(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 2, (uint32_t)version_block(A(0)).size()); }
static void GetFileVersionInfoA(KCpu* c) {   // (file, 0, size, block)
    std::string b = version_block(A(0));
    if (b.empty() || !A(3)) { ret(c, 4, 0); return; }
    memcpy(KMEM + A(3), b.data(), std::min<size_t>(b.size(), A(2)));
    ret(c, 4, 1);
}
static void VerQueryValueA(KCpu* c) {   // (block, "\\StringFileInfo\\040904B0\\FileVersion", value*, length*)
    std::string path = A(1) ? gstr(A(1)) : "";
    uint32_t at = A(0), len, vlen, val;
    bool text;
    auto open = [&] {   // the node at [at]: its value's place
        len = rd16(at); vlen = rd16(at + 2); text = rd16(at + 4) == 1;
        uint32_t p = at + 6;
        while (rd16(p)) p += 2;
        val = (p + 2 - A(0) + 3) / 4 * 4 + A(0);
    };
    if (!at) { ret(c, 4, 0); return; }
    open();
    for (size_t i = 0; i < path.size();) {
        if (path[i] == '\\' || path[i] == '/') { ++i; continue; }
        size_t e = path.find_first_of("\\/", i);
        if (e == std::string::npos) e = path.size();
        std::string want = path.substr(i, e - i);
        i = e;
        uint32_t end = at + len, k = val + (text ? vlen * 2 : vlen);
        bool found = false;
        for (k = (k - A(0) + 3) / 4 * 4 + A(0); k + 6 < end && rd16(k); k += (rd16(k) + 3) / 4 * 4) {
            std::string n = gwstr_utf8(k + 6);
            if (n.size() == want.size() && strcasecmp(n.c_str(), want.c_str()) == 0) { found = true; break; }
        }
        if (!found) { ret(c, 4, 0); return; }
        at = k;
        open();
    }
    if (text) {   // the A functions give text in the game's own 8-bit characters
        std::string v = vlen ? gwstr_utf8(val) : "";
        static std::map<uint32_t, uint32_t> kept;
        uint32_t& g = kept[val];
        if (g) gfree(g);
        g = galloc((uint32_t)v.size() + 1);
        gputs(g, v);
        val = g; vlen = (uint32_t)v.size() + 1;
    }
    if (A(2)) wr32(A(2), val);
    if (A(3)) wr32(A(3), vlen);
    ret(c, 4, 1);
}
// winmm's timers (timeSetEvent): the game's function called every so many milliseconds, on a thread of their own
struct MmTimer { uint32_t id, ms, fn, user; bool again; std::chrono::steady_clock::time_point due; };
void bind_main_thread(KCpu* c);   // rt_core.cpp
static std::mutex g_mmt_mu;
static std::condition_variable g_mmt_cv;
static std::map<uint32_t, MmTimer> g_mmt;
static void mm_timers() {
    KCpu* c = cpu_new(1u << 20);
    bind_main_thread(c);
    std::unique_lock<std::mutex> lk(g_mmt_mu);
    for (;;) {
        if (g_mmt.empty()) { g_mmt_cv.wait(lk); continue; }
        auto it = std::min_element(g_mmt.begin(), g_mmt.end(), [](auto& a, auto& b) { return a.second.due < b.second.due; });
        auto now = std::chrono::steady_clock::now();
        if (it->second.due > now) { auto due = it->second.due; g_mmt_cv.wait_until(lk, due); continue; }
        MmTimer t = it->second;
        if (t.again) it->second.due = std::max(t.due + std::chrono::milliseconds(t.ms), now); else g_mmt.erase(it);
        lk.unlock();
        call_guest(c, t.fn, {t.id, 0, t.user, 0, 0});
        lk.lock();
    }
}
static void timeSetEvent(KCpu* c) {   // (delay, resolution, function, its data, flags: 1 again and again, 0x30 an event instead)
    if (!A(2) || (A(4) & 0x30)) { ret(c, 5, 0); return; }
    static uint32_t next = 0x10;
    std::lock_guard<std::mutex> lk(g_mmt_mu);
    if (next == 0x10) std::thread(mm_timers).detach();
    uint32_t id = ++next, ms = std::max(1u, A(0));
    g_mmt[id] = {id, ms, A(2), A(3), (A(4) & 1) != 0, std::chrono::steady_clock::now() + std::chrono::milliseconds(ms)};
    g_mmt_cv.notify_all();
    ret(c, 5, id);
}
static void timeKillEvent(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_mmt_mu);
    ret(c, 1, g_mmt.erase(A(0)) ? 0 : 97);   // TIMERR_NOCANDO
}
void register_mm_timers() {
    reg_import("winmm.dll", "timeSetEvent", timeSetEvent);
    reg_import("winmm.dll", "timeKillEvent", timeKillEvent);
}
void register_version_info() {
    reg_import("version.dll", "GetFileVersionInfoSizeA", GetFileVersionInfoSizeA);
    reg_import("version.dll", "GetFileVersionInfoA", GetFileVersionInfoA);
    reg_import("version.dll", "VerQueryValueA", VerQueryValueA);
}
static void CoSetProxyBlanket(KCpu* c) { ret(c, 8, 0); }
static void CoTaskMemFree(KCpu* c) { ret(c, 1, 0); }

// ------------------------------------------------------------------ steam_api (cdecl). Run without Steam.
static void SteamAPI_RestartAppIfNecessary(KCpu* c) { ret_cdecl(c, 0); }
// A game that quits without Steam ("steam_running" in its config) finds it running and signed in, with stand-in
// interfaces (rt_steam.cpp) behind SteamInternal_CreateInterface
static bool g_steam_running = false;
static uint32_t g_steam_app = 0;
void steam_running(uint32_t app) { g_steam_running = true; g_steam_app = app; }
static void SteamAPI_Init(KCpu* c) {
    if (g_steam_running) { log("SteamAPI_Init -> true (Steam stand-in)"); ret_cdecl(c, 1); return; }
    log("SteamAPI_Init -> false (running without Steam)");
    ret_cdecl(c, 0);
}
static void SteamRunning(KCpu* c) { ret_cdecl(c, g_steam_running ? 1 : 0); }
static void SteamAPI_Shutdown(KCpu* c) { ret_cdecl(c, 0); }
// Steam callbacks (with the Steam stand-in): the game registers callback objects by callback id; what the stand-in
// posts (stats received, stats stored) reaches them in SteamAPI_RunCallbacks, as from Steam. A callback object is
// CCallbackBase: its vtable's second entry is Run(void* param) (MSVC puts the three-argument Run first), thiscall.
static std::mutex g_cb_mu;
static std::vector<std::pair<uint32_t, int>> g_callbacks;          // (object, callback id)
static std::vector<std::pair<int, std::vector<uint8_t>>> g_posted; // (callback id, data)
void steam_post(int id, const void* data, size_t size) {
    std::lock_guard<std::mutex> l(g_cb_mu);
    g_posted.push_back({id, std::vector<uint8_t>((const uint8_t*)data, (const uint8_t*)data + size)});
}
static void SteamAPI_RunCallbacks(KCpu* c) {
    std::vector<std::pair<int, std::vector<uint8_t>>> q;
    std::vector<std::pair<uint32_t, int>> cbs;
    {
        std::lock_guard<std::mutex> l(g_cb_mu);
        q.swap(g_posted);
        cbs = g_callbacks;
    }
    for (auto& [id, data] : q) {
        uint32_t param = galloc((uint32_t)data.size() + 16, true);
        std::memcpy(hptr(param), data.data(), data.size());
        for (auto& [obj, cid] : cbs) {
            if (cid != id) continue;
            uint32_t saved_ecx = c->ecx;
            c->ecx = obj;
            call_guest(c, rd32(rd32(obj) + 4), {param}, false);
            c->ecx = saved_ecx;
        }
        gfree(param);
    }
    ret_cdecl(c, 0);
}
static void SteamAPI_RegisterCallback(KCpu* c) {   // (callback object, callback id)
    if (getenv("KILN_STEAMLOG")) log("Steam: callback %u registered (object %08X)", A(1), A(0));
    {
        std::lock_guard<std::mutex> l(g_cb_mu);
        g_callbacks.push_back({A(0), (int)A(1)});
    }
    ret_cdecl(c, 0);
}
static void SteamAPI_UnregisterCallback(KCpu* c) {   // (callback object)
    {
        std::lock_guard<std::mutex> l(g_cb_mu);
        for (auto it = g_callbacks.begin(); it != g_callbacks.end();) it = it->first == A(0) ? g_callbacks.erase(it) : it + 1;
    }
    ret_cdecl(c, 0);
}
static void SteamNull(KCpu* c) { ret_cdecl(c, 0); }
static void SteamInternal_CreateInterface(KCpu* c) {   // (version): only ISteamClient is asked for this way
    std::string v = A(0) ? gstr(A(0)) : "";
    uint32_t r = g_steam_running && v.compare(0, 11, "SteamClient") == 0 ? steam_client_interface(g_steam_app) : 0;
    log("SteamInternal_CreateInterface(%s) -> %08X", v.c_str(), r);
    ret_cdecl(c, r);
}
// newer steam_api (SDK 1.37+): the game's SteamUser() and the like go through a context that SteamInternal_ContextInit
// fills by calling the game's own init function; with Steam not there it gets no interfaces (the game checks)
static void SteamInternal_ContextInit(KCpu* c) {   // ({init function, counter, context})
    uint32_t d = A(0);
    if (d && rd32(d + 4) != 1) {
        wr32(d + 4, 1);
        if (rd32(d)) call_guest(c, rd32(d), {d + 8}, true);
    }
    ret_cdecl(c, d ? d + 8 : 0);
}

// Stand-ins for ISteamUser and ISteamUserStats so the game's achievement code runs: it unlocks through
// SetAchievement and saves with StoreStats. Unlocks are kept in the save folder (rt_achieve.cpp). The
// methods are C++ virtual calls (thiscall: `this` in ecx, the callee pops its stack arguments).
static void SU_GetHSteamUser(KCpu* c) { ret(c, 0, 1); }
static void SU_BLoggedOn(KCpu* c) { ret(c, 0, 1); }
static ComClass g_steam_user{"ISteamUser", {{"GetHSteamUser", 0, SU_GetHSteamUser}, {"BLoggedOn", 0, SU_BLoggedOn}}};
static void SS_True0(KCpu* c) { ret(c, 0, 1); }
static void SS_Zero0(KCpu* c) { ret(c, 0, 0); }
static void SS_Zero1(KCpu* c) { ret(c, 1, 0); }
static void SS_Zero2(KCpu* c) { ret(c, 2, 0); }
static void SS_Zero3(KCpu* c) { ret(c, 3, 0); }
static void SS_Zero4(KCpu* c) { ret(c, 4, 0); }
static void SS_GetAchievement(KCpu* c) {  // (name, bool* achieved)
    int i = achievement_index(A(0));
    if (A(1)) wr8(A(1), i >= 0 && achievement_unlocked(i) ? 1 : 0);
    ret(c, 2, i >= 0 ? 1 : 0);
}
static void SS_SetAchievement(KCpu* c) {  // (name)
    int i = achievement_index(A(0));
    if (i >= 0) achievement_unlock(i);
    else log("SetAchievement: unknown achievement %08X", A(0));
    ret(c, 1, i >= 0 ? 1 : 0);
}
static void SS_GetAchievementAndUnlockTime(KCpu* c) {  // (name, bool*, uint32*)
    int i = achievement_index(A(0));
    if (A(1)) wr8(A(1), i >= 0 && achievement_unlocked(i) ? 1 : 0);
    if (A(2)) wr32(A(2), 0);
    ret(c, 3, i >= 0 ? 1 : 0);
}
static void SS_DisplayAttribute(KCpu* c) {  // (name, key) -> const char*
    static uint32_t empty = 0;
    if (!empty) empty = galloc(4, true);
    ret(c, 2, empty);
}
static ComClass g_steam_stats{"ISteamUserStats", {
    {"RequestCurrentStats", 0, SS_True0}, {"GetStatInt", 2, SS_Zero2}, {"GetStatFloat", 2, SS_Zero2},
    {"SetStatInt", 2, SS_Zero2}, {"SetStatFloat", 2, SS_Zero2}, {"UpdateAvgRateStat", 4, SS_Zero4},
    {"GetAchievement", 2, SS_GetAchievement}, {"SetAchievement", 1, SS_SetAchievement}, {"ClearAchievement", 1, SS_Zero1},
    {"GetAchievementAndUnlockTime", 3, SS_GetAchievementAndUnlockTime}, {"StoreStats", 0, SS_True0},
    {"GetAchievementIcon", 1, SS_Zero1}, {"GetAchievementDisplayAttribute", 2, SS_DisplayAttribute},
    {"IndicateAchievementProgress", 3, SS_Zero3}, {"GetNumAchievements", 0, SS_Zero0}, {"GetAchievementName", 1, SS_Zero1},
}};
static void SteamUser(KCpu* c) {
    static uint32_t obj = 0;
    if (!obj) obj = com_new(g_steam_user, nullptr);
    ret_cdecl(c, achievements_enabled() ? obj : 0);
}
static void SteamUserStats(KCpu* c) {
    static uint32_t obj = 0;
    if (!obj) obj = com_new(g_steam_stats, nullptr);
    ret_cdecl(c, achievements_enabled() ? obj : 0);
}

// ------------------------------------------------------------------ GDI+ (text drawing for some menus) - minimal
static void GdipOk(KCpu* c, int n) { ret(c, n, 0); }
static uint32_t gdip_obj() { return galloc(64, true); }
static void GdiplusStartup(KCpu* c) { if (A(0)) wr32(A(0), 1); ret(c, 3, 0); }
static void GdiplusShutdown(KCpu* c) { ret(c, 1, 0); }
static void GdipAlloc(KCpu* c) { ret(c, 1, galloc(A(0), true)); }
static void GdipFree(KCpu* c) { gfree(A(0)); ret(c, 1, 0); }
struct GBitmap { uint32_t w, h, scan0; };
static std::mutex g_gdip_mu;
static std::unordered_map<uint32_t, GBitmap> g_bitmaps;
static void GdipCreateBitmapFromScan0(KCpu* c) {
    uint32_t w = A(0), h = A(1), scan0 = A(4);
    uint32_t o = gdip_obj();
    if (!scan0) scan0 = galloc(w * h * 4, true);
    { std::lock_guard<std::mutex> lk(g_gdip_mu); g_bitmaps[o] = {w, h, scan0}; }
    wr32(A(5), o);
    ret(c, 6, 0);
}
static void GdipGetImageGraphicsContext(KCpu* c) { wr32(A(1), gdip_obj()); ret(c, 2, 0); }
static void GdipGetImageWidth(KCpu* c) { std::lock_guard<std::mutex> lk(g_gdip_mu); wr32(A(1), g_bitmaps[A(0)].w); ret(c, 2, 0); }
static void GdipGetImageHeight(KCpu* c) { std::lock_guard<std::mutex> lk(g_gdip_mu); wr32(A(1), g_bitmaps[A(0)].h); ret(c, 2, 0); }
static void GdipBitmapGetPixel(KCpu* c) { wr32(A(3), 0); ret(c, 4, 0); }
static void GdipBitmapSetPixel(KCpu* c) { ret(c, 4, 0); }
static void GdipCloneImage(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_gdip_mu);
    uint32_t o = gdip_obj();
    g_bitmaps[o] = g_bitmaps[A(0)];
    wr32(A(1), o);
    ret(c, 2, 0);
}
static void GdipCreateFontFamilyFromName(KCpu* c) { wr32(A(2), gdip_obj()); ret(c, 3, 0); }
static void GdipGetGenericFontFamilySansSerif(KCpu* c) { wr32(A(0), gdip_obj()); ret(c, 1, 0); }
static void GdipCreateSolidFill(KCpu* c) { wr32(A(1), gdip_obj()); ret(c, 2, 0); }
static void GdipStringFormatGetGenericTypographic(KCpu* c) { wr32(A(0), gdip_obj()); ret(c, 1, 0); }
static void GdipDeleteBrush(KCpu* c) { GdipOk(c, 1); }
static void GdipDeleteFontFamily(KCpu* c) { GdipOk(c, 1); }
static void GdipDeleteGraphics(KCpu* c) { GdipOk(c, 1); }
static void GdipDisposeImage(KCpu* c) { GdipOk(c, 1); }
static void GdipDrawImageRectI(KCpu* c) { GdipOk(c, 6); }
static void GdipDrawString(KCpu* c) { GdipOk(c, 7); }
static void GdipSetTextRenderingHint(KCpu* c) { GdipOk(c, 2); }
static void GdipMeasureString(KCpu* c) {
    // (graphics, string, length, font, layoutRect, format, boundingBox, codepointsFitted, linesFilled)
    uint32_t box = A(6);
    std::u16string s = gwstr(A(1));
    float w = 8.0f * (float)s.size(), h = 16.0f;
    float z = 0;
    memcpy(KMEM + box, &z, 4); memcpy(KMEM + box + 4, &z, 4);
    memcpy(KMEM + box + 8, &w, 4); memcpy(KMEM + box + 12, &h, 4);
    if (A(7)) wr32(A(7), (uint32_t)s.size());
    if (A(8)) wr32(A(8), 1);
    ret(c, 9, 0);
}

void menu_touch_inject(uint32_t* buttons, int16_t* lx, int16_t* ly);
// ------------------------------------------------------------------ XInput 1.3 (ordinals 2,3,4)
static uint32_t g_xi_packet = 0;
static void XInputGetState(KCpu* c) {
    uint32_t idx = A(0), st = A(1);
    if (idx != 0) { ret(c, 2, 1167); return; } // ERROR_DEVICE_NOT_CONNECTED
    if (kiln_switch("KILN_XILOG")) { static int n = 0; if (n++ < 3) log("XInputGetState from %08X, state at %08X", rd32(c->esp), st); }
    kplat::Pad p = kplat::pad();
    { uint32_t b = p.buttons; menu_touch_inject(&b, &p.lx, &p.ly); p.buttons = (uint16_t)b; }
    wr32(st, ++g_xi_packet);
    wr16(st + 4, p.buttons);
    wr8(st + 6, p.lt);
    wr8(st + 7, p.rt);
    wr16(st + 8, (uint16_t)p.lx); wr16(st + 10, (uint16_t)p.ly);
    wr16(st + 12, (uint16_t)p.rx); wr16(st + 14, (uint16_t)p.ry);
    ret(c, 2, 0);
}
static void XInputSetState(KCpu* c) { ret(c, 2, A(0) == 0 ? 0 : 1167); }
static void XInputGetCapabilities(KCpu* c) {
    uint32_t idx = A(0), caps = A(2);
    if (idx != 0) { ret(c, 3, 1167); return; }
    memset(KMEM + caps, 0, 20);
    wr8(caps, 1);      // XINPUT_DEVTYPE_GAMEPAD
    wr8(caps + 1, 1);  // XINPUT_DEVSUBTYPE_GAMEPAD
    wr16(caps + 4, 0xF3FF);
    ret(c, 3, 0);
}

// ------------------------------------------------------------------ DirectInput8 (keyboard and mouse)
static int vk_from_dik(int dik) {
    static const int map[256] = {
        /*00*/0, 0x1B, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xBD, 0xBB, 0x08, 0x09,
        /*10*/'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', 0xDB, 0xDD, 0x0D, 0x11, 'A', 'S',
        /*20*/'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xBA, 0xDE, 0xC0, 0x10, 0xDC, 'Z', 'X', 'C', 'V',
        /*30*/'B', 'N', 'M', 0xBC, 0xBE, 0xBF, 0x10, 0x6A, 0x12, 0x20, 0x14, 0x70, 0x71, 0x72, 0x73, 0x74,
    };
    if (dik < 64) return map[dik];
    switch (dik) {
    case 0xC8: return 0x26; case 0xD0: return 0x28; case 0xCB: return 0x25; case 0xCD: return 0x27;
    case 0x9C: return 0x0D; case 0x9D: return 0x11; case 0xB8: return 0x12;
    case 0x40: return 0x75; case 0x41: return 0x76; case 0x42: return 0x77; case 0x43: return 0x78; case 0x44: return 0x79;
    case 0x57: return 0x7A; case 0x58: return 0x7B;   // F6-F12
    case 0xC7: return 0x24; case 0xC9: return 0x21; case 0xCF: return 0x23; case 0xD1: return 0x22;   // Home PgUp End PgDn
    case 0xD2: return 0x2D; case 0xD3: return 0x2E;   // Insert Delete
    // the number pad, Pause and Print Screen (The Guild 2's game speed and pause keys)
    case 0x47: return 0x67; case 0x48: return 0x68; case 0x49: return 0x69; case 0x4A: return 0x6D;   // 7 8 9 -
    case 0x4B: return 0x64; case 0x4C: return 0x65; case 0x4D: return 0x66; case 0x4E: return 0x6B;   // 4 5 6 +
    case 0x4F: return 0x61; case 0x50: return 0x62; case 0x51: return 0x63; case 0x52: return 0x60;   // 1 2 3 0
    case 0x53: return 0x6E; case 0xB5: return 0x6F; case 0xC5: return 0x13; case 0xB7: return 0x2C;   // . / Pause PrtSc
    default: return 0;
    }
}
// The game controller DirectInput lists: the phone's controller (or on-screen controls), laid out as the Xbox 360
// controller's DirectInput driver does, so a game's ready-made settings for that pad fit: left stick X/Y, right
// stick Rx/Ry, both triggers on Z (RT towards the top, LT towards the bottom), buttons A B X Y LB RB Back Start
// LS RS, the d-pad as POV 0.
static constexpr uint32_t kPadGuid1 = 0x504B4B50u;   // instance and product GUID: {504B4B50-0000-4B49-4C4E-504F434B4554}
static ComClass g_di8{"IDirectInput8A", {}};
static ComClass g_didev{"IDirectInputDevice8A", {}};
// A device: the system keyboard (GetDeviceState: 256 key bytes) or the system mouse (motion since the last read,
// buttons), with buffered events for GetDeviceData built from what changed between reads.
struct DIDevice {
    bool mouse = false;
    bool pad = false;                                 // the game controller (see di_pad_state)
    int32_t rmin[8] = {0, 0, 0, 0, 0, 0, 0, 0};       // axis ranges (DIPROP_RANGE): X Y Z Rx Ry Rz Slider0 Slider1
    int32_t rmax[8] = {65535, 65535, 65535, 65535, 65535, 65535, 65535, 65535};
    std::vector<std::pair<uint32_t, uint32_t>> queue;   // (offset, data)
    uint32_t seq = 0;
    uint32_t buttons = 0;
    uint8_t keys[256] = {};
    uint32_t coop = 0;
    bool acquired = false;
};
static DIDevice* didev(uint32_t obj) { return (DIDevice*)com_host(obj); }
static void di_note(const char* what, DIDevice* d) {
    static bool on = getenv("KILN_CURSORLOG") != nullptr;
    extern std::atomic<uint32_t> g_presents;
    if (on) log("dinput: %s %s (coop %X, acquired %d) frame %u", d->mouse ? "mouse" : "keyboard", what, d->coop, (int)d->acquired, g_presents.load());
}
static void DIDev_SetCooperativeLevel(KCpu* c) { DIDevice* d = didev(A(0)); d->coop = A(2); di_note("SetCooperativeLevel", d); ret(c, 3, 0); }
static void DIDev_Acquire(KCpu* c) { DIDevice* d = didev(A(0)); d->acquired = true; di_note("Acquire", d); ret(c, 1, 0); }
static void DIDev_Unacquire(KCpu* c) { DIDevice* d = didev(A(0)); d->acquired = false; di_note("Unacquire", d); ret(c, 1, 0); }
static void DI_CreateDevice(KCpu* c) {
    DIDevice* d = new DIDevice();
    // GUID_SysMouse {6F1D2B60-...}, GUID_SysKeyboard {6F1D2B61-...}
    d->mouse = A(1) && rd32(A(1)) == 0x6F1D2B60u;
    d->pad = A(1) && rd32(A(1)) == kPadGuid1;
    log("DirectInput device: %s (%08X)", d->pad ? "game controller" : d->mouse ? "mouse" : "keyboard", A(1) ? rd32(A(1)) : 0);
    wr32(A(2), com_new(g_didev, d));
    ret(c, 4, 0);
}
// gathers input since the last read into the device's event queue; returns the mouse motion for state reads
static MouseMotion di_gather(DIDevice* d) {
    MouseMotion m{};
    if (d->mouse) {
        m = mouse_take_motion();
        if (m.dx) d->queue.push_back({0, (uint32_t)m.dx});          // DIMOFS_X
        if (m.dy) d->queue.push_back({4, (uint32_t)m.dy});          // DIMOFS_Y
        if (m.wheel) d->queue.push_back({8, (uint32_t)(m.wheel * 120)});   // DIMOFS_Z
        for (int b = 0; b < 3; ++b)
            if (((m.buttons ^ d->buttons) >> b) & 1) d->queue.push_back({12u + (uint32_t)b, (m.buttons >> b) & 1 ? 0x80u : 0u});
        d->buttons = m.buttons;
    } else {
        for (int dik = 0; dik < 256; ++dik) {
            int vk = vk_from_dik(dik);
            uint8_t v = vk && key_held(vk) ? 0x80 : 0;
            if (v != d->keys[dik]) { d->queue.push_back({(uint32_t)dik, v}); d->keys[dik] = v; }
        }
    }
    if (d->queue.size() > 256) d->queue.erase(d->queue.begin(), d->queue.begin() + (long)(d->queue.size() - 256));
    return m;
}
// DIJOYSTATE (80 bytes) / DIJOYSTATE2 (272): lX lY lZ lRx lRy lRz rglSlider[2] rgdwPOV[4] rgbButtons[32] ...
static void di_pad_state(DIDevice* d, uint32_t data, uint32_t size) {
    kplat::Pad p = kplat::pad();
    { uint32_t b = p.buttons; menu_touch_inject(&b, &p.lx, &p.ly); p.buttons = (uint16_t)b; }
    auto axis = [&](int k, double v) {   // v in -1..1, 0 = centre
        double t = (std::max(-1.0, std::min(1.0, v)) + 1.0) / 2.0;
        return (uint32_t)(int32_t)std::lround(d->rmin[k] + t * ((double)d->rmax[k] - d->rmin[k]));
    };
    if (size < 80) return;
    wr32(data, axis(0, p.lx / 32767.0));
    wr32(data + 4, axis(1, -p.ly / 32767.0));
    wr32(data + 8, axis(2, (p.lt - p.rt) / 255.0));   // as the Xbox 360 driver: RT up from the centre, LT down
    wr32(data + 12, axis(3, p.rx / 32767.0));
    wr32(data + 16, axis(4, -p.ry / 32767.0));
    wr32(data + 20, axis(5, 0));
    wr32(data + 24, axis(6, 0));
    wr32(data + 28, axis(7, 0));
    bool up = p.buttons & 1, down = p.buttons & 2, left = p.buttons & 4, right = p.buttons & 8;
    int pov = up ? (right ? 4500 : left ? 31500 : 0) : down ? (right ? 13500 : left ? 22500 : 18000) : right ? 9000 : left ? 27000 : -1;
    wr32(data + 32, (uint32_t)pov);
    for (int k = 1; k < 4; ++k) wr32(data + 32 + 4 * k, 0xFFFFFFFFu);
    static const uint16_t bits[10] = {0x1000, 0x2000, 0x4000, 0x8000, 0x100, 0x200, 0x20, 0x10, 0x40, 0x80};
    for (int k = 0; k < 10; ++k) wr8(data + 48 + k, (p.buttons & bits[k]) ? 0x80 : 0);
}
static void DIDev_GetDeviceState(KCpu* c) {
    DIDevice* d = didev(A(0));
    uint32_t size = A(1), data = A(2);
    memset(KMEM + data, 0, size);
    if (d && d->pad) {
        di_pad_state(d, data, size);
    } else if (d && d->mouse) {
        // DIMOUSESTATE(2): lX, lY, lZ, then button bytes
        MouseMotion m = di_gather(d);
        d->queue.clear();   // a state read takes the motion
        if (size >= 16) {
            wr32(data, (uint32_t)m.dx); wr32(data + 4, (uint32_t)m.dy); wr32(data + 8, (uint32_t)(m.wheel * 120));
            for (int b = 0; b < 3; ++b) wr8(data + 12 + b, (m.buttons >> b) & 1 ? 0x80 : 0);
        }
    } else if (size == 256) {
        for (int dik = 0; dik < 256; ++dik) {
            int vk = vk_from_dik(dik);
            if (vk && key_held(vk)) wr8(data + dik, 0x80);
        }
    }
    ret(c, 3, 0);
}
// (this, cbObjectData, rgdod, pdwInOut, dwFlags): buffered events, oldest first; DIGDD_PEEK (1) leaves them queued
static void DIDev_GetDeviceData(KCpu* c) {
    DIDevice* d = didev(A(0));
    uint32_t cb = A(1), out = A(2), inout = A(3), flags = A(4);
    if (!d || !inout) { ret(c, 5, 0); return; }
    if (d->pad) { wr32(inout, 0); ret(c, 5, 0); return; }   // no buffered events: games poll the state
    di_gather(d);
    uint32_t want = rd32(inout), n = 0;
    if (!out) {   // flush (or count)
        n = (uint32_t)std::min<size_t>(want, d->queue.size());
        if (!(flags & 1)) d->queue.erase(d->queue.begin(), d->queue.begin() + n);
        wr32(inout, n);
        ret(c, 5, 0);
        return;
    }
    uint32_t t = (uint32_t)(now_seconds() * 1000.0);
    for (; n < want && n < d->queue.size(); ++n) {
        uint32_t e = out + n * (cb ? cb : 20);
        memset(KMEM + e, 0, cb ? cb : 20);
        wr32(e, d->queue[n].first);
        wr32(e + 4, d->queue[n].second);
        wr32(e + 8, t);
        wr32(e + 12, ++d->seq);
    }
    if (!(flags & 1)) d->queue.erase(d->queue.begin(), d->queue.begin() + n);
    wr32(inout, n);
    ret(c, 5, 0);
}
// The devices DirectInput lists: the system keyboard and mouse (GUID_SysKeyboard / GUID_SysMouse as both instance and
// product), as DIDEVICEINSTANCEA: dwSize, guidInstance, guidProduct, dwDevType, tszInstanceName[260],
// tszProductName[260], guidFFDriver, wUsagePage, wUsage
static void di_put_guid(uint32_t p, uint32_t d1) {
    // {6F1D2B60-D5A0-11CF-BFC7-444553540000} (mouse) / {6F1D2B61-...} (keyboard)
    static const uint8_t rest[12] = {0xA0, 0xD5, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
    wr32(p, d1);
    memcpy(KMEM + p + 4, rest, 12);
}
static void di_fill_pad_instance(uint32_t p) {
    uint32_t size = rd32(p) ? rd32(p) : 580;
    memset(KMEM + p + 4, 0, std::min<uint32_t>(size, 580) - 4);
    static const uint8_t g[16] = {0x50, 0x4B, 0x4B, 0x50, 0x00, 0x00, 0x49, 0x4B, 0x4C, 0x4E, 0x50, 0x4F, 0x43, 0x4B, 0x45, 0x54};
    memcpy(KMEM + p + 4, g, 16);
    memcpy(KMEM + p + 20, g, 16);
    wr32(p + 36, 0x0215u);   // DI8DEVTYPE_GAMEPAD, standard subtype
    gputs(p + 40, "Controller (XBOX 360 For Windows)");
    gputs(p + 300, "Controller (XBOX 360 For Windows)");
    if (size >= 580) { wr16(p + 576, 1); wr16(p + 578, 5); }   // HID generic desktop: game pad
}
static void di_fill_instance(uint32_t p, bool mouse) {
    uint32_t size = rd32(p) ? rd32(p) : 580;
    memset(KMEM + p + 4, 0, std::min<uint32_t>(size, 580) - 4);
    uint32_t guid = mouse ? 0x6F1D2B60u : 0x6F1D2B61u;
    di_put_guid(p + 4, guid);
    di_put_guid(p + 20, guid);
    wr32(p + 36, mouse ? 0x0112u : 0x0413u);   // DI8DEVTYPE_MOUSE (unknown subtype) / DI8DEVTYPE_KEYBOARD (PC enhanced)
    const char* name = mouse ? "Mouse" : "Keyboard";
    gputs(p + 40, name);
    gputs(p + 300, name);
    if (size >= 580) { wr16(p + 576, 1); wr16(p + 578, mouse ? 2 : 6); }   // HID generic desktop: mouse / keyboard
}
// QueryInterface on a device: IUnknown and the DirectInputDevice interfaces (all versions, A and W) are the device
static void DIDev_QueryInterface(KCpu* c) {
    uint32_t iid = A(1), out = A(2);
    uint32_t d1 = iid ? rd32(iid) : 0;
    bool ok = d1 == 0 /* IUnknown */ || d1 == 0x54D41080u || d1 == 0x54D41081u /* IDirectInputDevice8A/W */ ||
              d1 == 0x5944E680u || d1 == 0x5944E683u || d1 == 0x5944E682u || d1 == 0x5944E684u /* Device2/7 */ ||
              d1 == 0x57D7C6BCu || d1 == 0x57D7C6BDu /* Device7 A/W */ || d1 == 0x5944E681u /* Device(W) */;
    if (!ok) { if (out) wr32(out, 0); ret(c, 3, 0x80004002u); return; }
    com_addref_obj(A(0));
    if (out) wr32(out, A(0));
    ret(c, 3, 0);
}
// The pad's objects: what EnumObjects lists and what DIPROP_RANGE's offsets / ids name
struct PadObj { uint32_t guid1; uint32_t ofs, type; const char* name; int axis; };
static const PadObj k_pad_objs[] = {
    {0xA36D02E0u, 0, 0x00000002u, "X Axis", 0}, {0xA36D02E1u, 4, 0x00000102u, "Y Axis", 1},
    {0xA36D02E2u, 8, 0x00000202u, "Z Axis", 2}, {0xA36D02F4u, 12, 0x00000302u, "X Rotation", 3},
    {0xA36D02F5u, 16, 0x00000402u, "Y Rotation", 4},
    {0xA36D02F2u, 32, 0x00000010u, "Hat Switch", -1},
    {0xA36D02F0u, 48, 0x00000004u, "Button 0", -1}, {0xA36D02F0u, 49, 0x00000104u, "Button 1", -1},
    {0xA36D02F0u, 50, 0x00000204u, "Button 2", -1}, {0xA36D02F0u, 51, 0x00000304u, "Button 3", -1},
    {0xA36D02F0u, 52, 0x00000404u, "Button 4", -1}, {0xA36D02F0u, 53, 0x00000504u, "Button 5", -1},
    {0xA36D02F0u, 54, 0x00000604u, "Button 6", -1}, {0xA36D02F0u, 55, 0x00000704u, "Button 7", -1},
    {0xA36D02F0u, 56, 0x00000804u, "Button 8", -1}, {0xA36D02F0u, 57, 0x00000904u, "Button 9", -1},
};
// EnumObjects(this, callback(const DIDEVICEOBJECTINSTANCEA*, pvRef), pvRef, dwFlags)
static void DIDev_EnumObjects(KCpu* c) {
    DIDevice* d = didev(A(0));
    uint32_t cb = A(1), ref = A(2), flags = A(3);
    if (!d || !d->pad) { ret(c, 4, 0); return; }
    uint32_t o = galloc(316, true);
    for (const PadObj& k : k_pad_objs) {
        bool is_axis = (k.type & 3) != 0, is_button = (k.type & 0xC) != 0, is_pov = (k.type & 0x10) != 0;
        uint32_t want = flags & 0xFF;
        if (want && !((want & 3) && is_axis) && !((want & 0xC) && is_button) && !((want & 0x10) && is_pov)) continue;
        memset(KMEM + o, 0, 316);
        wr32(o, 316);
        wr32(o + 4, k.guid1);
        static const uint8_t rest[12] = {0xF3, 0xC9, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
        memcpy(KMEM + o + 8, rest, 12);
        wr32(o + 20, k.ofs);
        wr32(o + 24, k.type);
        wr32(o + 28, is_axis ? 0x100u : 0u);   // DIDOI_ASPECTPOSITION
        gputs(o + 32, k.name);
        if (call_guest(cpu_current(), cb, {o, ref}) == 0) break;
    }
    gfree(o);
    ret(c, 4, 0);
}
// the pad axis a DIPROPHEADER names (dwObj, dwHow): -1 for the whole device
static int di_prop_axis(uint32_t hdr) {
    uint32_t obj = rd32(hdr + 8), how = rd32(hdr + 12);
    if (how == 0) return -1;   // DIPH_DEVICE
    for (const PadObj& k : k_pad_objs)
        if (k.axis >= 0 && (how == 1 ? k.ofs == obj : (k.type & 0xFFFF03u) == (obj & 0xFFFF03u))) return k.axis;
    if (how == 1 && (obj == 20 || obj == 24 || obj == 28)) return obj == 20 ? 5 : obj == 24 ? 6 : 7;
    return -2;
}
// SetProperty(this, rguidProp, pdiph): DIPROP_RANGE (4) sets axis ranges; the rest (buffer size, dead zone...) are taken
static void DIDev_SetProperty(KCpu* c) {
    DIDevice* d = didev(A(0));
    uint32_t prop = A(1), hdr = A(2);
    if (d && d->pad && prop == 4 && hdr) {
        int ax = di_prop_axis(hdr);
        int32_t lo = (int32_t)rd32(hdr + 16), hi = (int32_t)rd32(hdr + 20);
        for (int k = 0; k < 8; ++k) if (ax == -1 || ax == k) { d->rmin[k] = lo; d->rmax[k] = hi; }
    }
    ret(c, 3, 0);
}
static void DIDev_GetProperty(KCpu* c) {
    DIDevice* d = didev(A(0));
    uint32_t prop = A(1), hdr = A(2);
    if (d && hdr && prop == 4) {   // DIPROP_RANGE
        int ax = di_prop_axis(hdr);
        int k = ax < 0 ? 0 : ax;
        wr32(hdr + 16, (uint32_t)d->rmin[k]); wr32(hdr + 20, (uint32_t)d->rmax[k]);
        ret(c, 3, 0);
        return;
    }
    if (hdr && prop == 1) { wr32(hdr + 16, 0); ret(c, 3, 0); return; }   // DIPROP_BUFFERSIZE
    ret(c, 3, 0x80070002u);   // DIERR_NOTFOUND
}
static void DIDev_Poll(KCpu* c) { ret(c, 1, 0); }

static bool g_hide_dinput_pad = false;
void dinput_hide_pad(bool on) { g_hide_dinput_pad = on; }

// EnumDevices(this, dwDevType, lpCallback, pvRef, dwFlags): callback(const DIDEVICEINSTANCEA*, pvRef) per device
static void DI_EnumDevices(KCpu* c) {
    uint32_t type = A(1), cb = A(2), ref = A(3);
    if (kiln_switch("KILN_CURSORLOG")) log("dinput: EnumDevices type %X flags %X", type, A(4));
    uint32_t cls = type & 0xFF;
    // DI8DEVCLASS_ALL 0, DEVICE 1, POINTER 2, KEYBOARD 3, GAMECTRL 4; or a DI8DEVTYPE_* (0x11-0x1D)
    bool want_mouse = cls == 0 || cls == 2 || cls == 0x12;
    bool want_keyboard = cls == 0 || cls == 3 || cls == 0x13;
    bool want_pad = !g_hide_dinput_pad && (cls == 0 || cls == 4 || cls == 0x14 || cls == 0x15 || cls == 0x16);
    uint32_t inst = galloc(580, true);
    for (int k = 0; k < 3; ++k) {
        if (k == 0 ? !want_keyboard : k == 1 ? !want_mouse : !want_pad) continue;
        wr32(inst, 580);
        if (k == 2) di_fill_pad_instance(inst);
        else di_fill_instance(inst, k == 1);
        if (call_guest(cpu_current(), cb, {inst, ref}) == 0) break;   // DIENUM_STOP
    }
    gfree(inst);
    ret(c, 5, 0);
}
static void DIDev_GetDeviceInfo(KCpu* c) {
    DIDevice* d = didev(A(0));
    if (A(1)) { if (d && d->pad) di_fill_pad_instance(A(1)); else di_fill_instance(A(1), d && d->mouse); }
    ret(c, 2, 0);
}
// DIDEVCAPS: dwSize, dwFlags, dwDevType, dwAxes, dwButtons, dwPOVs, ...
static void DIDev_GetCapabilities(KCpu* c) {
    DIDevice* d = didev(A(0));
    uint32_t p = A(1);
    if (p) {
        uint32_t size = rd32(p) ? rd32(p) : 44;
        memset(KMEM + p + 4, 0, std::min<uint32_t>(size, 44) - 4);
        wr32(p + 4, d && d->pad ? 5u : 1u);   // DIDC_ATTACHED (| DIDC_POLLEDDEVICE for the pad)
        wr32(p + 8, d && d->pad ? 0x0215u : d && d->mouse ? 0x0112u : 0x0413u);
        wr32(p + 12, d && d->pad ? 5 : d && d->mouse ? 3 : 0);
        wr32(p + 16, d && d->pad ? 10 : d && d->mouse ? 3 : 128);
        wr32(p + 20, d && d->pad ? 1 : 0);   // POVs
    }
    ret(c, 2, 0);
}

// waveOut: no playback here (games' sound goes through DirectSound or OpenAL), but a device exists. SWAT 4's
// expansion quits with "No sound device was found" unless it can query and open one. Opening gives a handle,
// and a buffer written to it counts as played at once (WHDR_DONE), so nothing waits on it.
// mmio: reading RIFF files (WAV sounds) a chunk at a time; the whole file is read at the start
struct MmioFile { std::vector<uint8_t> d; size_t pos = 0; };
static std::map<uint32_t, MmioFile> g_mmio;
static uint32_t g_mmio_next = 0x7A000001;
static MmioFile* mmio_of(uint32_t h) { auto it = g_mmio.find(h); return it == g_mmio.end() ? nullptr : &it->second; }
static void mmioOpenA(KCpu* c) {   // (file name, MMIOINFO, flags)
    MmioFile f;
    uint32_t info = A(1);
    if (A(0)) {
        if (A(2) & 0x3) { ret(c, 3, 0); return; }   // (writing: not here)
        FILE* fp = fopen(host_path(gstr(A(0))).c_str(), "rb");
        if (!fp) { if (info) wr32(info + 12, 257); ret(c, 3, 0); return; }   // MMIOERR_CANNOTOPEN
        uint8_t buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, fp)) > 0) f.d.insert(f.d.end(), buf, buf + n);
        fclose(fp);
    } else if (info && rd32(info + 4) == 0x204D454D && rd32(info + 24)) {   // a memory file ('MEM ')
        uint32_t n = rd32(info + 20), p = rd32(info + 24);
        f.d.assign(KMEM + p, KMEM + p + n);
    } else { ret(c, 3, 0); return; }
    uint32_t h = g_mmio_next++;
    g_mmio[h] = std::move(f);
    ret(c, 3, h);
}
static void mmioClose(KCpu* c) { g_mmio.erase(A(0)); ret(c, 2, 0); }
static void mmioRead(KCpu* c) {   // (h, buffer, bytes) -> bytes read
    MmioFile* f = mmio_of(A(0));
    if (!f) { ret(c, 3, (uint32_t)-1); return; }
    size_t n = std::min((size_t)(int32_t)A(2), f->d.size() - std::min(f->pos, f->d.size()));
    if (n) memcpy(KMEM + A(1), f->d.data() + f->pos, n);
    f->pos += n;
    ret(c, 3, (uint32_t)n);
}
static uint32_t mm_rd32(const MmioFile& f, size_t p) { uint32_t v = 0; if (p + 4 <= f.d.size()) memcpy(&v, f.d.data() + p, 4); return v; }
// MMCKINFO: ckid, cksize, fccType, dwDataOffset, dwFlags
static void mmioDescend(KCpu* c) {   // (h, chunk, parent, flags)
    MmioFile* f = mmio_of(A(0));
    uint32_t ck = A(1), parent = A(2), flags = A(3);
    if (!f || !ck) { ret(c, 4, 256); return; }
    size_t end = f->d.size();
    if (parent) end = std::min(end, (size_t)rd32(parent + 12) + rd32(parent + 4));
    uint32_t want_id = rd32(ck), want_type = rd32(ck + 8);
    if (flags & 0x20) want_id = 0x46464952;        // MMIO_FINDRIFF: 'RIFF'
    else if (flags & 0x40) want_id = 0x5453494C;   // MMIO_FINDLIST: 'LIST'
    size_t p = f->pos;
    while (p + 8 <= end) {
        uint32_t id = mm_rd32(*f, p), size = mm_rd32(*f, p + 4);
        bool list = id == 0x46464952 || id == 0x5453494C;
        uint32_t type = list ? mm_rd32(*f, p + 8) : 0;
        bool match = !(flags & 0x70) || (id == want_id && (!(flags & 0x60) || type == want_type));
        if (match) {
            wr32(ck, id); wr32(ck + 4, size); wr32(ck + 8, type); wr32(ck + 12, (uint32_t)(p + 8)); wr32(ck + 16, 0);
            f->pos = p + 8 + (list ? 4 : 0);
            ret(c, 4, 0);
            return;
        }
        p += 8 + size + (size & 1);
    }
    ret(c, 4, 265);   // MMIOERR_CHUNKNOTFOUND
}
static void mmioAscend(KCpu* c) {   // (h, chunk, flags): past the chunk
    MmioFile* f = mmio_of(A(0));
    if (!f || !A(1)) { ret(c, 3, 256); return; }
    uint32_t size = rd32(A(1) + 4);
    f->pos = (size_t)rd32(A(1) + 12) + size + (size & 1);
    ret(c, 3, 0);
}
static void mmioSeek(KCpu* c) {   // (h, offset, origin) -> the new position
    MmioFile* f = mmio_of(A(0));
    if (!f) { ret(c, 3, (uint32_t)-1); return; }
    int64_t base = A(2) == 1 ? (int64_t)f->pos : A(2) == 2 ? (int64_t)f->d.size() : 0;
    int64_t np = base + (int32_t)A(1);
    if (np < 0) np = 0;
    f->pos = (size_t)np;
    ret(c, 3, (uint32_t)np);
}
static void mmioGetInfo(KCpu* c) {   // the MMIOINFO: no buffer of its own here
    for (uint32_t k = 0; k < 72; k += 4) wr32(A(1) + k, 0);
    wr32(A(1) + 64, A(0));
    ret(c, 3, 0);
}

// ---- waveOut: PCM buffers the program queues, played through the mixer ----
// One output (programs open one: Creative's software OpenAL, which GameMaker sound libraries sit on, plays everything
// through it). A buffer that has been played is marked done and the program is told the way it asked to be: its
// callback function (called on a thread of the runtime's, as Windows calls it on one of its own), an event, a window
// or a thread message.
namespace {
struct WaveBuf { uint32_t hdr, data, len, pos; };
struct WaveOut {
    std::mutex m;
    std::condition_variable cv;
    std::deque<WaveBuf> q;
    std::deque<uint32_t> done;
    int ch = 2, rate = 44100, bits = 16;
    uint32_t cb = 0, inst = 0, cbtype = 0;
    double frac = 0;
    uint64_t played = 0;   // bytes
    bool open = false, paused = false, teller = false;
} g_wo;
const uint32_t WO_HANDLE = 0x00070001;
}
static void wo_mix(float* lr, int frames) {
    WaveOut& w = g_wo;
    std::lock_guard<std::mutex> lk(w.m);
    if (!w.open || w.paused) return;
    const int bps = w.bits / 8 * w.ch;
    const double step = w.rate / 44100.0;
    bool finished = false;
    for (int f = 0; f < frames && !w.q.empty(); ++f) {
        WaveBuf& b = w.q.front();
        if (b.pos + (uint32_t)bps <= b.len) {
            const uint8_t* p = KMEM + b.data + b.pos;
            float l, r;
            if (w.bits == 8) { l = (p[0] - 128) / 128.0f; r = w.ch > 1 ? (p[1] - 128) / 128.0f : l; }
            else { int16_t a, bb; memcpy(&a, p, 2); if (w.ch > 1) memcpy(&bb, p + 2, 2); else bb = a; l = a / 32768.0f; r = bb / 32768.0f; }
            lr[2 * f] += l; lr[2 * f + 1] += r;
        }
        w.frac += step;
        while (w.frac >= 1.0 && !w.q.empty()) {
            w.frac -= 1.0;
            WaveBuf& c = w.q.front();
            c.pos += (uint32_t)bps;
            w.played += (uint64_t)bps;
            if (c.pos + (uint32_t)bps > c.len) {
                wr32(c.hdr + 16, (rd32(c.hdr + 16) | 1u) & ~0x10u);   // WHDR_DONE, no longer WHDR_INQUEUE
                w.done.push_back(c.hdr);
                w.q.pop_front();
                finished = true;
            }
        }
    }
    if (finished) w.cv.notify_all();
}
// the thread that tells the program (a guest thread: it runs the program's callback)
static void wo_teller(KCpu* c) {
    WaveOut& w = g_wo;
    for (;;) {
        uint32_t hdr = 0, cb, inst, type;
        {
            std::unique_lock<std::mutex> lk(w.m);
            w.cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return !w.done.empty(); });
            if (w.done.empty()) continue;
            hdr = w.done.front();
            w.done.pop_front();
            cb = w.cb; inst = w.inst; type = w.cbtype;
        }
        if (type == 0x30000 && cb) call_guest(c, cb, {WO_HANDLE, 0x3BD /* WOM_DONE */, inst, hdr, 0});
        else if (type == 0x50000 && cb) { if (uint32_t f = resolve_import("kernel32.dll", "SetEvent")) call_guest(c, f, {cb}); }
        else if (type == 0x10000 && cb) post_window_message(cb, 0x3BD, WO_HANDLE, hdr);
        else if (type == 0x20000 && cb) { if (uint32_t f = resolve_import("user32.dll", "PostThreadMessageA")) call_guest(c, f, {cb, 0x3BD, WO_HANDLE, hdr}); }
    }
}
static void waveOutOpen(KCpu* c) {   // (handle*, device, format*, callback, instance, flags)
    uint32_t flags = A(5), fmt = A(2);
    int tag = fmt ? rd16(fmt) : 0, ch = fmt ? rd16(fmt + 2) : 0, rate = fmt ? (int)rd32(fmt + 4) : 0, bits = fmt ? rd16(fmt + 14) : 0;
    log("waveOutOpen(device %d, flags %X): format %d, %d channels, %d Hz, %d bits", (int)A(1), flags, tag, ch, rate, bits);
    if (tag != 1 || ch < 1 || ch > 2 || rate < 4000 || (bits != 8 && bits != 16)) { ret(c, 6, 32); return; }   // WAVERR_BADFORMAT
    if (flags & 1) { ret(c, 6, 0); return; }   // WAVE_FORMAT_QUERY
    WaveOut& w = g_wo;
    bool start_teller = false;
    {
        std::lock_guard<std::mutex> lk(w.m);
        w.q.clear(); w.done.clear();
        w.ch = ch; w.rate = rate; w.bits = bits;
        w.cb = A(3); w.inst = A(4); w.cbtype = flags & 0x70000;
        w.frac = 0; w.played = 0; w.paused = false; w.open = true;
        if (!w.teller) { w.teller = true; start_teller = true; }
    }
    if (A(0)) wr32(A(0), WO_HANDLE);
    if (start_teller) {
        reg_import("kiln.dll", "waveout_teller", wo_teller);
        uint32_t tid = 0;
        create_thread(resolve_import("kiln.dll", "waveout_teller"), 0, false, &tid);
        audio_add_source(wo_mix);
    }
    ret(c, 6, 0);
}
static void waveOutPrepareHeader(KCpu* c) { if (A(1)) wr32(A(1) + 16, rd32(A(1) + 16) | 2u); ret(c, 3, 0); }     // WHDR_PREPARED
static void waveOutUnprepareHeader(KCpu* c) { if (A(1)) wr32(A(1) + 16, rd32(A(1) + 16) & ~2u); ret(c, 3, 0); }
static void waveOutWrite(KCpu* c) {   // (handle, WAVEHDR*, size): {data, length, recorded, user, flags, loops, next, reserved}
    uint32_t h = A(1);
    WaveOut& w = g_wo;
    std::lock_guard<std::mutex> lk(w.m);
    if (!h || !w.open) { ret(c, 3, 5); return; }   // MMSYSERR_INVALHANDLE
    wr32(h + 16, (rd32(h + 16) & ~1u) | 0x10u);    // not done, in the queue
    w.q.push_back({h, rd32(h), rd32(h + 4), 0});
    ret(c, 3, 0);
}
static void waveOutReset(KCpu* c) {   // everything queued comes back as done
    WaveOut& w = g_wo;
    std::lock_guard<std::mutex> lk(w.m);
    for (WaveBuf& b : w.q) { wr32(b.hdr + 16, (rd32(b.hdr + 16) | 1u) & ~0x10u); w.done.push_back(b.hdr); }
    w.q.clear();
    w.played = 0; w.paused = false;
    w.cv.notify_all();
    ret(c, 1, 0);
}
static void waveOutClose(KCpu* c) { std::lock_guard<std::mutex> lk(g_wo.m); g_wo.open = false; g_wo.q.clear(); ret(c, 1, 0); }
static void waveOutPause(KCpu* c) { std::lock_guard<std::mutex> lk(g_wo.m); g_wo.paused = true; ret(c, 1, 0); }
static void waveOutRestart(KCpu* c) { std::lock_guard<std::mutex> lk(g_wo.m); g_wo.paused = false; ret(c, 1, 0); }
static void waveOutGetPosition(KCpu* c) {   // (handle, MMTIME*, size): in the unit asked for where that is bytes or samples
    uint32_t t = A(1);
    std::lock_guard<std::mutex> lk(g_wo.m);
    if (t) {
        uint32_t bps = (uint32_t)(g_wo.bits / 8 * g_wo.ch);
        if (rd32(t) == 2) wr32(t + 4, (uint32_t)(g_wo.played / (bps ? bps : 1)));   // TIME_SAMPLES
        else { wr32(t, 4); wr32(t + 4, (uint32_t)g_wo.played); }                    // TIME_BYTES
    }
    ret(c, 3, 0);
}
static void DirectInput8Create(KCpu* c) { wr32(A(3), com_new(g_di8, nullptr)); ret(c, 5, 0); }

static void unknown_qi(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, 0x80004002u); }

static void SysAllocString(KCpu* c) {
    std::u16string w = gwstr(A(0));
    uint32_t p = galloc(4 + 2 * (uint32_t)w.size() + 2, true);
    wr32(p, 2 * (uint32_t)w.size());
    gputws(p + 4, w);
    ret(c, 1, p + 4);
}
static void SysFreeString(KCpu* c) { ret(c, 1, 0); }
static void GdipCreateFont(KCpu* c) { wr32(A(4), gdip_obj()); ret(c, 5, 0); }
static void GdipDeleteFont(KCpu* c) { GdipOk(c, 1); }

static void ImmDisableIME(KCpu* c) { ret(c, 1, 1); }

#undef A


// ------------------------------------------------------------------ the smaller DLLs, for Unreal Engine 2 games
#define A(n) arg(c, n)
// registry: only the values the game's config gives (GameConfig::registry); writes are accepted and forgotten
static std::mutex g_reg_mu;
static std::map<std::string, std::map<std::string, std::string>> g_reg;   // key path (lower case) -> value name -> text
static std::map<uint32_t, std::string> g_reg_open;
static uint32_t g_reg_next = 0x71000;
static std::string reg_lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
static std::string reg_root(const std::string& r) {
    std::string l = reg_lower(r);
    if (l == "hkcr" || l == "hkey_classes_root") return "hkcr";
    if (l == "hkcu" || l == "hkey_current_user") return "hkcu";
    if (l == "hklm" || l == "hkey_local_machine") return "hklm";
    if (l == "hku" || l == "hkey_users") return "hku";
    return l;
}
// What the game writes (RegSetValueEx) is kept in the game's save folder, so its options last between runs, as
// they would in the Windows registry. Only for games whose config gives registry values, and Unity's (their
// PlayerPrefs live there); the others keep writes accepted and forgotten. One value a line: key path, tab, value name, tab, value.
static bool g_reg_writable = false;
static std::string reg_file() { return g_proc.save_dir.empty() ? std::string() : g_proc.save_dir + "/kiln_registry.txt"; }
static void reg_save_locked() {
    std::string f = reg_file();
    if (f.empty()) return;
    std::string tmp = f + ".tmp";
    FILE* o = fopen(tmp.c_str(), "w");
    if (!o) return;
    for (auto& [k, vals] : g_reg)
        for (auto& [n, v] : vals)
            if (k.compare(0, 4, "hkcu") == 0) fprintf(o, "%s\t%s\t%s\n", k.c_str(), n.c_str(), v.c_str());
    fclose(o);
    rename(tmp.c_str(), f.c_str());
}
void registry_configure(const std::map<std::string, std::string>& values) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    g_reg_writable = true;
    if (FILE* in = fopen(reg_file().c_str(), "r")) {   // what the game wrote in earlier runs (its own settings)
        char line[4096];
        int n = 0;
        while (fgets(line, sizeof line, in)) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
            if (b == std::string::npos) continue;
            g_reg[l.substr(0, a)][l.substr(a + 1, b - a - 1)] = l.substr(b + 1);
            ++n;
        }
        fclose(in);
        log("registry: %d values the game saved before", n);
    }
    for (auto& [path, v] : values) {
        size_t a = path.find('\\'), b = path.rfind('\\');
        if (a == std::string::npos || b <= a) continue;
        const std::string root = reg_root(path.substr(0, a));
        auto& vals = g_reg[root + reg_lower(path.substr(a, b - a))];
        // (a setting of the player's own, HKCU, is only a first value: what the game saved since stays)
        if (root == "hkcu" && vals.count(reg_lower(path.substr(b + 1)))) continue;
        vals[reg_lower(path.substr(b + 1))] = v;
        log("registry: %s = \"%s\"", path.c_str(), v.c_str());
    }
}
static std::string reg_key_path(uint32_t hk, const std::string& sub) {
    std::string base;
    switch (hk) {
    case 0x80000000u: base = "hkcr"; break;
    case 0x80000001u: base = "hkcu"; break;
    case 0x80000002u: base = "hklm"; break;
    case 0x80000003u: base = "hku"; break;
    default: { auto it = g_reg_open.find(hk); if (it == g_reg_open.end()) return std::string(); base = it->second; }
    }
    std::string s = reg_lower(sub);
    while (!s.empty() && s.back() == '\\') s.pop_back();
    return s.empty() ? base : base + "\\" + s;
}
// a key is there when a value under it (or under a key inside it) was given
static uint32_t reg_open(uint32_t hk, const std::string& sub) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    std::string p = reg_key_path(hk, sub);
    static int logged = 0;
    if (logged < 40 && !g_reg.empty()) { ++logged; log("registry: open %s", p.c_str()); }
    if (p.empty()) return 0;
    auto it = g_reg.lower_bound(p);
    if (it == g_reg.end() || (it->first != p && it->first.compare(0, p.size() + 1, p + "\\") != 0)) return 0;
    g_reg_open[g_reg_next] = p;
    return g_reg_next++;
}
static void RegOpenKeyAny(KCpu* c, int n, uint32_t hk, uint32_t sub, uint32_t out) {
    uint32_t h = reg_open(hk, sub ? gstr(sub) : std::string());
    if (out) wr32(out, h);
    if (!h) { set_last_error(2); ret(c, n, 2); return; }   // ERROR_FILE_NOT_FOUND
    ret(c, n, 0);
}
static void RegOpenKeyExA(KCpu* c) { RegOpenKeyAny(c, 5, A(0), A(1), A(4)); }
static void RegOpenKeyA(KCpu* c) { RegOpenKeyAny(c, 3, A(0), A(1), A(2)); }
// (key, name, reserved, type, data, size): string values, as REG_SZ
static void reg_query(KCpu* c, bool wide) {
    std::string val;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_reg_mu);
        auto k = g_reg_open.find(A(0));
        if (k != g_reg_open.end()) {
            auto key = g_reg.find(k->second);
            std::string name = reg_lower(A(1) ? (wide ? gwstr_utf8(A(1)) : gstr(A(1))) : std::string());
            if (key != g_reg.end()) { auto v = key->second.find(name); if (v != key->second.end()) { val = v->second; found = true; } }
        }
    }
    static int logged = 0;
    if (logged < 40) { ++logged; log("registry: read %s -> %s", A(1) ? (wide ? gwstr_utf8(A(1)) : gstr(A(1))).c_str() : "(default)", found ? val.c_str() : "(none)"); }
    if (!found) { ret(c, 6, 2); return; }
    if (val.compare(0, 6, "dword:") == 0) {   // REG_DWORD
        uint32_t v = (uint32_t)strtoul(val.c_str() + 6, nullptr, 0);
        if (A(3)) wr32(A(3), 4);
        uint32_t have = A(5) ? rd32(A(5)) : 0;
        if (A(5)) wr32(A(5), 4);
        if (!A(4)) { ret(c, 6, 0); return; }
        if (have < 4) { ret(c, 6, 234); return; }
        wr32(A(4), v);
        ret(c, 6, 0);
        return;
    }
    if (val.compare(0, 7, "dword8:") == 0) {   // a REG_DWORD of 8 bytes, as Unity writes its floats
        if (A(3)) wr32(A(3), 4);
        uint32_t have = A(5) ? rd32(A(5)) : 0;
        if (A(5)) wr32(A(5), 8);
        if (!A(4)) { ret(c, 6, 0); return; }
        if (have < 8) { ret(c, 6, 234); return; }
        wr64(A(4), strtoull(val.c_str() + 7, nullptr, 16));
        ret(c, 6, 0);
        return;
    }
    if (val.compare(0, 4, "bin:") == 0) {   // REG_BINARY (as the game wrote it)
        std::vector<uint8_t> b;
        for (size_t i = 4; i + 1 < val.size(); i += 2) b.push_back((uint8_t)strtoul(val.substr(i, 2).c_str(), nullptr, 16));
        if (A(3)) wr32(A(3), 3);
        uint32_t have = A(5) ? rd32(A(5)) : 0;
        if (A(5)) wr32(A(5), (uint32_t)b.size());
        if (!A(4)) { ret(c, 6, 0); return; }
        if (have < b.size()) { ret(c, 6, 234); return; }
        if (!b.empty()) memcpy(KMEM + A(4), b.data(), b.size());
        ret(c, 6, 0);
        return;
    }
    uint32_t need = (uint32_t)(val.size() + 1) * (wide ? 2 : 1);
    if (A(3)) wr32(A(3), 1);   // REG_SZ
    uint32_t have = A(5) ? rd32(A(5)) : 0;
    if (A(5)) wr32(A(5), need);
    if (!A(4)) { ret(c, 6, 0); return; }
    if (have < need) { ret(c, 6, 234); return; }   // ERROR_MORE_DATA
    if (wide) { std::u16string w; for (unsigned char ch : val) w += (char16_t)ch; gputws(A(4), w); }
    else gputs(A(4), val);
    ret(c, 6, 0);
}
static void RegQueryValueExA(KCpu* c) { reg_query(c, false); }
static void RegOpenKeyW(KCpu* c) {
    uint32_t h = reg_open(A(0), A(1) ? gwstr_utf8(A(1)) : std::string());
    if (A(2)) wr32(A(2), h);
    ret(c, 3, h ? 0 : 2);
}
static void RegOpenKeyExW(KCpu* c) {
    uint32_t h = reg_open(A(0), A(1) ? gwstr_utf8(A(1)) : std::string());
    if (A(4)) wr32(A(4), h);
    ret(c, 5, h ? 0 : 2);
}
static void RegQueryValueExW2(KCpu* c) { reg_query(c, true); }
static void RegCreateKeyAny(KCpu* c, int nargs, const std::string& sub, uint32_t out, uint32_t disp) {
    if (!g_reg_writable) { if (out) wr32(out, 0x70002); if (disp) wr32(disp, 1); ret(c, nargs, 0); return; }
    std::lock_guard<std::mutex> lk(g_reg_mu);
    std::string p = reg_key_path(A(0), sub);
    if (p.empty()) { if (out) wr32(out, 0); ret(c, nargs, 2); return; }
    bool had = g_reg.count(p) != 0;
    g_reg[p];   // the key is there from now on
    g_reg_open[g_reg_next] = p;
    if (out) wr32(out, g_reg_next);
    ++g_reg_next;
    if (disp) wr32(disp, had ? 2u : 1u);   // REG_OPENED_EXISTING_KEY / REG_CREATED_NEW_KEY
    ret(c, nargs, 0);
}
static void RegCreateKeyExA(KCpu* c) { RegCreateKeyAny(c, 9, A(1) ? gstr(A(1)) : std::string(), A(7), A(8)); }
static void RegCreateKeyExW(KCpu* c) { RegCreateKeyAny(c, 9, A(1) ? gwstr_utf8(A(1)) : std::string(), A(7), A(8)); }
// (key, name, reserved, type, data, size): REG_SZ / REG_EXPAND_SZ as text, REG_DWORD as "dword:N", others as "bin:<hex>"
static void reg_set(KCpu* c, bool wide) {
    if (!g_reg_writable) { ret(c, 6, 0); return; }
    std::lock_guard<std::mutex> lk(g_reg_mu);
    auto k = g_reg_open.find(A(0));
    std::string key = k != g_reg_open.end() ? k->second : reg_key_path(A(0), std::string());
    if (key.empty()) { ret(c, 6, 6); return; }   // ERROR_INVALID_HANDLE
    std::string name = reg_lower(A(1) ? (wide ? gwstr_utf8(A(1)) : gstr(A(1))) : std::string());
    uint32_t type = A(3), data = A(4), size = A(5);
    std::string v;
    if ((type == 1 || type == 2) && data) v = wide ? gwstr_utf8(data, size / 2) : gstr(data, size);
    else if (type == 4 && data && size == 8) {   // (Unity keeps a float as a REG_DWORD of 8 bytes: a double)
        char q[24];
        snprintf(q, sizeof q, "%016llx", (unsigned long long)rd64(data));
        v = std::string("dword8:") + q;
    }
    else if (type == 4 && data && size >= 4) v = "dword:" + std::to_string(rd32(data));
    else { static const char* hx = "0123456789abcdef"; v = "bin:"; for (uint32_t i = 0; data && i < size; ++i) { v += hx[rd8(data + i) >> 4]; v += hx[rd8(data + i) & 15]; } }
    if (v.find('\n') != std::string::npos || v.find('\t') != std::string::npos) v = v.substr(0, v.find_first_of("\n\t"));
    auto& slot = g_reg[key][name];
    if (slot != v) { slot = v; reg_save_locked(); }
    ret(c, 6, 0);
}
static void RegSetValueExA(KCpu* c) { reg_set(c, false); }
static void RegSetValueExW(KCpu* c) { reg_set(c, true); }
static void reg_delete_value(KCpu* c, bool wide) {
    if (!g_reg_writable) { ret(c, 2, 2); return; }
    std::lock_guard<std::mutex> lk(g_reg_mu);
    auto k = g_reg_open.find(A(0));
    if (k == g_reg_open.end()) { ret(c, 2, 2); return; }
    auto key = g_reg.find(k->second);
    size_t erased = key == g_reg.end() ? 0 : key->second.erase(reg_lower(A(1) ? (wide ? gwstr_utf8(A(1)) : gstr(A(1))) : std::string()));
    if (erased) reg_save_locked();
    ret(c, 2, erased ? 0 : 2);
}
static void RegDeleteValueA(KCpu* c) { reg_delete_value(c, false); }
static void RegDeleteValueW(KCpu* c) { reg_delete_value(c, true); }
static void GetUserNameAny(KCpu* c, bool wide) {
    std::string n = "Player";
    if (A(1) && rd32(A(1)) <= n.size()) { wr32(A(1), (uint32_t)n.size() + 1); set_last_error(122); ret(c, 2, 0); return; }
    if (wide) { for (size_t k = 0; k <= n.size(); ++k) wr16(A(0) + 2 * (uint32_t)k, k < n.size() ? (uint16_t)n[k] : 0); }
    else gputs(A(0), n);
    if (A(1)) wr32(A(1), (uint32_t)n.size() + 1);
    ret(c, 2, 1);
}
static void GetUserNameA(KCpu* c) { GetUserNameAny(c, false); }
static void GetUserNameW(KCpu* c) { GetUserNameAny(c, true); }
static void CryptGenRandom(KCpu* c) {
    static uint64_t s = 0x9E3779B97F4A7C15ull ^ (uint64_t)time(nullptr);
    for (uint32_t k = 0; k < A(1); ++k) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; wr8(A(2) + k, (uint8_t)s); }
    ret(c, 3, 1);
}
static void CryptAcquireContextA(KCpu* c) { if (A(0)) wr32(A(0), 0x70003); ret(c, 5, 1); }
// winmm timers: periods accepted; timer events and wave output aren't available
// the wave output's volume: full on both channels (games keep their own volume in their own settings)
static void waveOutGetVolume(KCpu* c) { if (arg(c, 1)) wr32(arg(c, 1), 0xFFFFFFFFu); ret(c, 2, 0); }
static void waveOutSetVolume(KCpu* c) { ret(c, 2, 0); }
static void timeGetDevCaps(KCpu* c) { if (A(0)) { wr32(A(0), 1); wr32(A(0) + 4, 1000000); } ret(c, 2, 0); }
// COM bits
static void CoCreateGuid(KCpu* c) {
    static uint64_t s = 0x2545F4914F6CDD1Dull ^ (uint64_t)time(nullptr);
    for (int k = 0; k < 16; ++k) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; wr8(A(0) + k, (uint8_t)s); }
    ret(c, 1, 0);
}
static void GetDeviceCaps(KCpu* c) {
    switch (A(1)) {
    case 8: ret(c, 2, 1920); return;    // HORZRES
    case 10: ret(c, 2, 1080); return;   // VERTRES
    case 12: ret(c, 2, 32); return;     // BITSPIXEL
    case 14: ret(c, 2, 1); return;      // PLANES
    case 24: ret(c, 2, 0xFFFFFFFFu); return;   // NUMCOLORS
    case 88: case 90: ret(c, 2, 96); return;   // LOGPIXELSX / Y
    case 116: ret(c, 2, 60); return;    // VREFRESH
    default: ret(c, 2, 0);
    }
}
static void VariantInit(KCpu* c) { memset(KMEM + A(0), 0, 16); ret(c, 1, 0); }
static void VariantClear(KCpu* c) { memset(KMEM + A(0), 0, 16); ret(c, 1, 0); }
#undef A

// ------------------------------------------------------------------ for gMotor2 games (GTR2): the rest of what they ask
#define A(n) arg(c, n)
static void RegCreateKeyA(KCpu* c) { if (A(2)) wr32(A(2), 0x70002); ret(c, 3, 0); }
// the security checks the game makes on its own folders: the process may do anything
static void OpenProcessToken(KCpu* c) { if (A(2)) wr32(A(2), 0x70004); ret(c, 3, 1); }
static void OpenThreadToken(KCpu* c) { if (A(3)) wr32(A(3), 0x70004); ret(c, 4, 1); }
static void AllocateAndInitializeSid(KCpu* c) { if (A(10)) wr32(A(10), galloc(16, true)); ret(c, 11, 1); }
static void AccessCheck(KCpu* c) {   // (descriptor, token, desired, mapping, privileges, privileges size, granted, status)
    if (A(6)) wr32(A(6), A(2));
    if (A(7)) wr32(A(7), 1);
    ret(c, 8, 1);
}
static void LocalAlloc(KCpu* c) { ret(c, 2, galloc(A(1) ? A(1) : 1, (A(0) & 0x40) != 0)); }
static void GlobalFree(KCpu* c) { gfree(A(0)); ret(c, 1, 0); }
static void SleepEx(KCpu* c) {   // (ms, alertable): queued completion routines end an alertable sleep
    if (A(1) && run_apcs(c)) { ret(c, 2, 0xC0); return; }
    if (A(0) == 0) sched_yield(); else std::this_thread::sleep_for(std::chrono::milliseconds(A(0)));
    ret(c, 2, 0);
}
static void CompareFileTime(KCpu* c) {
    uint64_t a = rd32(A(0)) | (uint64_t)rd32(A(0) + 4) << 32, b = rd32(A(1)) | (uint64_t)rd32(A(1) + 4) << 32;
    ret(c, 2, a < b ? 0xFFFFFFFFu : a > b ? 1 : 0);
}
static void GetProfileStringA(KCpu* c) {   // win.ini: nothing there, so the default
    std::string d = A(2) ? gstr(A(2)) : "";
    uint32_t n = A(4);
    if (!n || !A(3)) { ret(c, 5, 0); return; }
    if (d.size() >= n) d.resize(n - 1);
    gputs(A(3), d);
    ret(c, 5, (uint32_t)d.size());
}
static void lstrcatA(KCpu* c) {
    if (A(0) && A(1)) gputs(A(0) + (uint32_t)strnlen((const char*)KMEM + A(0), GSTR_ALL), gstr(A(1), GSTR_ALL));
    ret(c, 2, A(0));
}
static void SHGetSpecialFolderPathA(KCpu* c) { gputs(A(1), "C:\\Game\\UserData"); ret(c, 4, 1); }
// (window, CSIDL, token, flags, path): every user folder is the save folder's UserData, as above
static void SHGetFolderPathA(KCpu* c) { gputs(A(4), "C:\\Game\\UserData"); ret(c, 5, 0); }
static void CoTaskMemAlloc(KCpu* c) { ret(c, 1, galloc(A(0), true)); }
// the character a key makes (letters, digits, space), shifted by the key state's Shift
static void ToAsciiEx(KCpu* c) {
    uint32_t vk = A(0), state = A(2);
    bool shift = state && (rd8(state + 0x10) & 0x80);
    uint32_t ch = 0;
    if (vk >= 'A' && vk <= 'Z') ch = shift ? vk : vk + 32;
    else if (vk >= '0' && vk <= '9') ch = shift ? vk_char(vk, true) : vk;
    else if (vk == ' ' || vk == 0x08 || vk == 0x0D || vk == 0x1B) ch = vk;
    else ch = vk_char(vk, shift);
    if (!ch || !A(3)) { ret(c, 6, 0); return; }
    wr16(A(3), (uint16_t)ch);
    ret(c, 6, 1);
}
static void UuidCreate(KCpu* c) {
    static uint64_t s = 0x9E3779B97F4A7C15ull ^ (uint64_t)time(nullptr);
    for (int k = 0; k < 16; ++k) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; wr8(A(0) + k, (uint8_t)s); }
    ret(c, 1, 0);
}
static void UuidToStringA(KCpu* c) {
    char b[40];
    uint32_t u = A(0);
    snprintf(b, sizeof b, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", rd32(u), rd16(u + 4), rd16(u + 6), rd8(u + 8),
             rd8(u + 9), rd8(u + 10), rd8(u + 11), rd8(u + 12), rd8(u + 13), rd8(u + 14), rd8(u + 15));
    uint32_t p = galloc(40, true);
    gputs(p, b);
    wr32(A(1), p);
    ret(c, 2, 0);
}
#undef A

static void register_misc_gmotor() {
    reg_import("advapi32.dll", "RegCreateKeyA", RegCreateKeyA);
    reg_import("advapi32.dll", "OpenProcessToken", OpenProcessToken);
    reg_import("advapi32.dll", "OpenThreadToken", OpenThreadToken);
    reg_import("advapi32.dll", "AllocateAndInitializeSid", AllocateAndInitializeSid);
    reg_import("advapi32.dll", "AccessCheck", AccessCheck);
    reg_import("kernel32.dll", "LocalAlloc", LocalAlloc);
    reg_import("kernel32.dll", "GlobalFree", GlobalFree);
    reg_import("kernel32.dll", "SleepEx", SleepEx);
    reg_import("kernel32.dll", "CompareFileTime", CompareFileTime);
    reg_import("kernel32.dll", "GetProfileStringA", GetProfileStringA);
    reg_import("kernel32.dll", "lstrcatA", lstrcatA);
    reg_import("shell32.dll", "CommandLineToArgvW", CommandLineToArgvW);
    reg_import("iphlpapi.dll", "GetAdaptersInfo", GetAdaptersInfo);
    reg_import("shell32.dll", "SHGetSpecialFolderPathA", SHGetSpecialFolderPathA);
    reg_import("shell32.dll", "SHGetFolderPathA", SHGetFolderPathA);
    reg_import("ole32.dll", "CoTaskMemAlloc", CoTaskMemAlloc);
    reg_import("user32.dll", "ToAsciiEx", ToAsciiEx);
    reg_import("rpcrt4.dll", "UuidCreate", UuidCreate);
    reg_import("rpcrt4.dll", "UuidToStringA", UuidToStringA);
    static const struct { const char* d; const char* n; int a; uint32_t v; } stubs[] = {
        // event tracing (the Concurrency Runtime's): none, so registering fails and nothing is traced
        {"advapi32.dll", "RegisterTraceGuidsW", 8, 50}, {"advapi32.dll", "UnregisterTraceGuids", 2, 0}, {"advapi32.dll", "TraceEvent", 3, 0},
        {"advapi32.dll", "GetTraceLoggerHandle", 1, 0}, {"advapi32.dll", "GetTraceEnableLevel", 2, 0}, {"advapi32.dll", "GetTraceEnableFlags", 2, 0},
        {"advapi32.dll", "ImpersonateSelf", 1, 1}, {"advapi32.dll", "RevertToSelf", 0, 1},
        {"advapi32.dll", "FreeSid", 1, 0}, {"advapi32.dll", "InitializeSecurityDescriptor", 2, 1}, {"advapi32.dll", "GetLengthSid", 1, 12},
        {"advapi32.dll", "InitializeAcl", 3, 1}, {"advapi32.dll", "AddAccessAllowedAce", 4, 1},
        {"advapi32.dll", "SetSecurityDescriptorDacl", 4, 1}, {"advapi32.dll", "SetSecurityDescriptorGroup", 3, 1},
        {"advapi32.dll", "SetSecurityDescriptorOwner", 3, 1}, {"advapi32.dll", "IsValidSecurityDescriptor", 1, 1},
        {"kernel32.dll", "SetPriorityClass", 2, 1}, {"kernel32.dll", "GetPriorityClass", 1, 0x20}, {"kernel32.dll", "SetProcessAffinityMask", 2, 1},
        {"kernel32.dll", "QueueUserAPC", 3, 1}, {"kernel32.dll", "OpenFile", 3, 0xFFFFFFFFu},
        {"user32.dll", "DestroyCursor", 1, 1}, {"user32.dll", "GetScrollInfo", 3, 0}, {"user32.dll", "SendDlgItemMessageA", 5, 0},
        {"user32.dll", "SetWindowTextA", 2, 1}, {"user32.dll", "EnumWindows", 2, 1}, {"user32.dll", "IsDialogMessageA", 2, 0},
        {"gdi32.dll", "SetMapMode", 2, 1}, {"gdi32.dll", "CreateFontIndirectA", 1, 0x50013}, {"gdi32.dll", "SetTextAlign", 2, 0},
        {"gdi32.dll", "Polyline", 3, 1}, {"gdi32.dll", "SetMapperFlags", 2, 0}, {"gdi32.dll", "GetCharABCWidthsA", 4, 0},
        {"gdi32.dll", "GetCharABCWidthsFloatA", 4, 0}, {"gdi32.dll", "GetCharWidth32A", 4, 0},
        {"shell32.dll", "SHFileOperationA", 1, 1}, {"rpcrt4.dll", "RpcStringFreeA", 1, 0}, {"dbghelp.dll", "MiniDumpWriteDump", 7, 0},
        {"ws2_32.dll", "#101", 4, 0},   // WSAAsyncSelect
        // WINMM devices besides wave output (Miles Sound System asks about them): none there
        {"winmm.dll", "waveOutGetDevCapsA", 3, 2}, {"winmm.dll", "waveOutGetID", 2, 2},
        {"winmm.dll", "waveInOpen", 6, 2}, {"winmm.dll", "waveInClose", 1, 0}, {"winmm.dll", "waveInPrepareHeader", 3, 0},
        {"winmm.dll", "waveInUnprepareHeader", 3, 0}, {"winmm.dll", "waveInAddBuffer", 3, 0}, {"winmm.dll", "waveInReset", 1, 0},
        {"winmm.dll", "waveInStart", 1, 0},
        {"winmm.dll", "midiOutOpen", 5, 2}, {"winmm.dll", "midiOutClose", 1, 0}, {"winmm.dll", "midiOutShortMsg", 2, 0},
        {"winmm.dll", "midiOutLongMsg", 3, 0}, {"winmm.dll", "midiOutReset", 1, 0}, {"winmm.dll", "midiOutPrepareHeader", 3, 0},
        {"version.dll", "GetFileVersionInfoSizeA", 2, 0}, {"version.dll", "GetFileVersionInfoA", 4, 0}, {"version.dll", "VerQueryValueA", 4, 0},
        {"winmm.dll", "midiOutUnprepareHeader", 3, 0}, {"winmm.dll", "mciSendCommandA", 4, 0x113},
        // joysticks: none plugged in (touch and pads reach games as keys); JOYERR_UNPLUGGED
        {"winmm.dll", "joyGetNumDevs", 0, 0}, {"winmm.dll", "joyGetDevCapsA", 3, 167}, {"winmm.dll", "joyGetPosEx", 2, 167},
        {"winmm.dll", "joyGetPos", 2, 167},
        {"winmm.dll", "mixerGetNumDevs", 0, 0}, {"winmm.dll", "mixerOpen", 5, 2}, {"winmm.dll", "mixerClose", 1, 0},
        {"winmm.dll", "mixerGetLineInfoA", 3, 2}, {"winmm.dll", "mixerGetLineControlsA", 3, 2},
        {"winmm.dll", "mixerGetControlDetailsA", 3, 2}, {"winmm.dll", "mixerSetControlDetails", 3, 2},
        {"winmm.dll", "auxGetNumDevs", 0, 0}, {"winmm.dll", "auxGetDevCapsA", 3, 2}, {"winmm.dll", "auxGetVolume", 2, 2},
        {"winmm.dll", "auxSetVolume", 2, 2},
    };
    for (auto& s : stubs) reg_import_stub(s.d, s.n, s.a, s.v);
}

static std::mutex g_dib_mu;
static std::unordered_map<uint32_t, uint32_t> g_dib_bits;
static uint32_t g_dib_next = 0x51000;

static void Gdi_CreateDIBSection(KCpu* c) {   // (hdc, pbmi, usage, ppvBits, hSection, offset)
    uint32_t pbmi = arg(c, 1), ppv = arg(c, 3);
    int32_t w = pbmi ? (int32_t)rd32(pbmi + 4) : 16;
    int32_t h = pbmi ? (int32_t)rd32(pbmi + 8) : 16;
    uint16_t bpp = pbmi ? rd16(pbmi + 14) : 32;
    uint32_t aw = (uint32_t)(w < 0 ? -w : w), ah = (uint32_t)(h < 0 ? -h : h);
    if (!aw) aw = 1;
    if (!ah) ah = 1;
    if (!bpp) bpp = 32;
    uint64_t stride = ((uint64_t)aw * bpp + 31) / 32 * 4;
    uint64_t bytes = stride * ah;
    if (bytes < 64) bytes = 64;
    if (bytes > (64ull << 20)) { if (ppv) wr32(ppv, 0); ret(c, 6, 0); return; }
    uint32_t bits = galloc((uint32_t)bytes, true);
    if (!bits) { if (ppv) wr32(ppv, 0); ret(c, 6, 0); return; }
    if (ppv) wr32(ppv, bits);
    uint32_t hbm;
    { std::lock_guard<std::mutex> lk(g_dib_mu); hbm = g_dib_next++; g_dib_bits[hbm] = bits; }
    ret(c, 6, hbm);
}

static void Gdi_DeleteObject(KCpu* c) {
    uint32_t h = arg(c, 0), bits = 0;
    {
        std::lock_guard<std::mutex> lk(g_dib_mu);
        auto it = g_dib_bits.find(h);
        if (it != g_dib_bits.end()) { bits = it->second; g_dib_bits.erase(it); }
    }
    if (bits) gfree(bits);
    ret(c, 1, 1);
}

void register_misc_more() {
    register_misc_gmotor();
    reg_import("advapi32.dll", "RegOpenKeyExA", RegOpenKeyExA);
    reg_import("advapi32.dll", "RegQueryValueExA", RegQueryValueExA);
    reg_import("advapi32.dll", "RegOpenKeyA", RegOpenKeyA);
    reg_import("advapi32.dll", "RegCreateKeyExA", RegCreateKeyExA);
    reg_import("advapi32.dll", "RegCreateKeyExW", RegCreateKeyExW);
    reg_import("advapi32.dll", "RegSetValueExA", RegSetValueExA);
    reg_import("advapi32.dll", "RegSetValueExW", RegSetValueExW);
    reg_import("advapi32.dll", "RegDeleteValueA", RegDeleteValueA);
    reg_import("advapi32.dll", "GetUserNameA", GetUserNameA);
    reg_import("advapi32.dll", "GetUserNameW", GetUserNameW);
    reg_import("advapi32.dll", "CryptGenRandom", CryptGenRandom);
    reg_import("advapi32.dll", "CryptAcquireContextA", CryptAcquireContextA);
    reg_import("winmm.dll", "timeGetDevCaps", timeGetDevCaps);
    reg_import("winmm.dll", "waveOutGetVolume", waveOutGetVolume);
    reg_import("winmm.dll", "waveOutSetVolume", waveOutSetVolume);
    reg_import("ole32.dll", "CoCreateGuid", CoCreateGuid);
    reg_import("gdi32.dll", "GetDeviceCaps", GetDeviceCaps);
    reg_import("gdi32.dll", "CreateDIBSection", Gdi_CreateDIBSection);
    reg_import("gdi32.dll", "DeleteObject", Gdi_DeleteObject);
    reg_import("oleaut32.dll", "#8", VariantInit);
    reg_import("oleaut32.dll", "#9", VariantClear);
    // winsock: rt_winsock.cpp
    static const struct { const char* d; const char* n; int a; uint32_t v; } stubs[] = {
        // registry writes and the rest of ADVAPI32
        {"advapi32.dll", "RegCloseKey", 1, 0}, 
        {"advapi32.dll", "RegDeleteKeyA", 2, 2}, {"advapi32.dll", "CryptReleaseContext", 2, 1},
        // WINMM
        {"winmm.dll", "timeBeginPeriod", 1, 0}, {"winmm.dll", "timeEndPeriod", 1, 0}, {"winmm.dll", "timeSetEvent", 5, 0},
        {"winmm.dll", "timeKillEvent", 1, 0}, {"winmm.dll", "waveOutClose", 1, 0},
        {"winmm.dll", "waveOutPause", 1, 0}, {"winmm.dll", "waveOutRestart", 1, 0}, {"winmm.dll", "waveOutReset", 1, 0},
        {"winmm.dll", "waveOutSetVolume", 2, 0},
        // GDI: drawing on window DCs does nothing (the game draws with Direct3D)
        {"gdi32.dll", "BitBlt", 9, 1}, {"gdi32.dll", "CreateBitmap", 5, 0x50010}, {"gdi32.dll", "CreateCompatibleBitmap", 3, 0x50011},
        {"gdi32.dll", "CreateCompatibleDC", 1, 0x40002}, {"gdi32.dll", "CreateDCA", 4, 0x40003},
        {"gdi32.dll", "CreateDIBitmap", 6, 0x50012}, {"gdi32.dll", "CreateFontA", 14, 0x50013}, {"gdi32.dll", "CreateFontW", 14, 0x50013},
        {"gdi32.dll", "CreatePen", 3, 0x50014}, {"gdi32.dll", "CreateSolidBrush", 1, 0x50015}, {"gdi32.dll", "DeleteDC", 1, 1},
        {"gdi32.dll", "ExtTextOutA", 8, 1}, {"gdi32.dll", "GetDIBits", 7, 0},
        {"gdi32.dll", "GetObjectA", 3, 0}, {"gdi32.dll", "GetPixel", 3, 0}, {"gdi32.dll", "GetTextExtentPoint32A", 4, 0},
        {"gdi32.dll", "GetTextExtentPoint32W", 4, 0}, {"gdi32.dll", "LineTo", 3, 1}, {"gdi32.dll", "MoveToEx", 4, 1},
        {"gdi32.dll", "PatBlt", 6, 1}, {"gdi32.dll", "Polygon", 3, 1}, {"gdi32.dll", "Rectangle", 5, 1},
        {"gdi32.dll", "SelectObject", 2, 0x50001}, {"gdi32.dll", "SetBkColor", 2, 0}, {"gdi32.dll", "SetBkMode", 2, 1},
        {"gdi32.dll", "SetDeviceGammaRamp", 2, 1}, {"gdi32.dll", "SetPixel", 4, 0}, {"gdi32.dll", "SetROP2", 2, 13},
        {"gdi32.dll", "SetStretchBltMode", 2, 1}, {"gdi32.dll", "SetTextColor", 2, 0}, {"gdi32.dll", "StretchBlt", 11, 1},
        {"gdi32.dll", "TextOutW", 5, 1},
        // COM and the shell
        {"ole32.dll", "CoInitializeEx", 2, 0}, {"ole32.dll", "StringFromCLSID", 2, 0x80004005u}, {"ole32.dll", "CLSIDFromString", 2, 0x80004005u},
        {"shell32.dll", "ShellExecuteA", 6, 2}, {"shell32.dll", "ShellExecuteW", 6, 2}, {"shell32.dll", "Shell_NotifyIconA", 2, 1},
        {"imm32.dll", "ImmGetContext", 1, 0x1C0}, {"imm32.dll", "ImmReleaseContext", 2, 1}, {"imm32.dll", "ImmAssociateContext", 2, 0},
        {"imm32.dll", "ImmCreateContext", 0, 1}, {"imm32.dll", "ImmDestroyContext", 1, 1}, {"imm32.dll", "ImmGetCompositionStringW", 4, 0},
        {"comctl32.dll", "#17", 0, 0}, {"comctl32.dll", "_TrackMouseEvent", 1, 1}, {"msimg32.dll", "TransparentBlt", 11, 1},
        {"comdlg32.dll", "GetSaveFileNameA", 1, 0}, {"comdlg32.dll", "ChooseColorA", 1, 0},
        {"ddraw.dll", "DirectDrawCreate", 3, 0x80004005u},
        // WWF With Authority!: its menus, palettes (the screen has none), its help/browser buttons, a video window
        {"user32.dll", "AppendMenuA", 4, 1}, {"user32.dll", "CheckMenuItem", 3, 0}, {"user32.dll", "FlashWindow", 2, 0},
        {"user32.dll", "LockWindowUpdate", 1, 1}, {"gdi32.dll", "RemoveFontResourceA", 1, 1},
        {"gdi32.dll", "SelectPalette", 3, 0}, {"gdi32.dll", "RealizePalette", 1, 0}, {"gdi32.dll", "GetSystemPaletteEntries", 4, 0},
        {"gdi32.dll", "SetSystemPaletteUse", 2, 1}, {"winmm.dll", "mciGetDeviceIDA", 1, 0},
        {"gdi32.dll", "CreatePalette", 1, 0x00080001}, {"gdi32.dll", "SetPaletteEntries", 4, 1}, {"gdi32.dll", "GetPaletteEntries", 4, 0},
        {"shell32.dll", "FindExecutableA", 3, 31}, {"shell32.dll", "SHBrowseForFolderA", 1, 0}, {"shell32.dll", "SHGetMalloc", 1, 0x80004005u},
        // Devil May Cry 4 Special Edition: window menus and hot keys, the IME, network adapters
        {"user32.dll", "RegisterHotKey", 4, 1}, {"user32.dll", "FindWindowW", 2, 0}, {"user32.dll", "DeleteMenu", 3, 1},
        {"user32.dll", "EnableMenuItem", 3, 0}, {"user32.dll", "GetSystemMenu", 2, 0x60001}, {"user32.dll", "LoadAcceleratorsA", 2, 0x60002},
        {"shell32.dll", "DragAcceptFiles", 2, 0}, {"imm32.dll", "ImmGetCompositionStringA", 4, 0}, {"imm32.dll", "ImmGetDefaultIMEWnd", 1, 0},
        {"iphlpapi.dll", "GetIfEntry", 1, 50}, {"iphlpapi.dll", "GetAdaptersAddresses", 5, 232},
        {"xinput1_3.dll", "#5", 1, 0}, {"xinput1_3.dll", "XInputEnable", 1, 0},
        // its movie capture (AVI files) and Windows Media writer: not available
        {"msvfw32.dll", "ICCompressorFree", 1, 0}, {"msvfw32.dll", "ICCompressorChoose", 6, 0},
        {"avifil32.dll", "AVIFileInit", 0, 0}, {"avifil32.dll", "AVIFileExit", 0, 0}, {"avifil32.dll", "AVIFileOpenA", 4, 0x80040154u},
        {"avifil32.dll", "AVIFileRelease", 1, 0}, {"avifil32.dll", "AVIStreamRelease", 1, 0}, {"avifil32.dll", "AVIStreamSetFormat", 4, 0x80004005u},
        {"avifil32.dll", "AVIStreamWrite", 8, 0x80004005u}, {"avifil32.dll", "AVIMakeCompressedStream", 4, 0x80004005u},
        {"avifil32.dll", "AVIFileCreateStreamA", 3, 0x80004005u},
        {"wmvcore.dll", "WMCreateWriter", 2, 0x80004005u}, {"wmvcore.dll", "WMCreateProfileManager", 1, 0x80004005u},
        {"wmvcore.dll", "WMCreateSyncReader", 3, 0x80004005u},
        // GDI+ image files (screenshots): not available
        {"gdiplus.dll", "GdipLoadImageFromFile", 2, 10}, {"gdiplus.dll", "GdipSaveImageToFile", 4, 1},
        {"gdiplus.dll", "GdipGetImageEncodersSize", 2, 1}, {"gdiplus.dll", "GdipGetImageEncoders", 3, 1},
    };
    for (auto& s : stubs) reg_import_stub(s.d, s.n, s.a, s.v);
}

// msvcr80 / msvcr90's pointer encoding, which later C run-time libraries do with Windows' own functions: a DLL built
// for one of those that is bound to a game's newer msvcr (a "module_aliases" entry) still asks for these by name
static void crt_same_pointer(KCpu* c) { ret_cdecl(c, arg(c, 0)); }
static void crt_encoded_null(KCpu* c) { ret_cdecl(c, 0); }
void register_more();   // rt_more.cpp
void register_unity();  // rt_unity.cpp

void register_misc() {
    for (const char* d : {"msvcr80.dll", "msvcr90.dll"}) {
        reg_import(d, "_encode_pointer", crt_same_pointer);
        reg_import(d, "_decode_pointer", crt_same_pointer);
        reg_import(d, "_encoded_null", crt_encoded_null);
        reg_data_import(d, "_adjust_fdiv", 4);
    }
    register_more();
    register_unity();
    reg_import("advapi32.dll", "RegDeleteValueW", RegDeleteValueW);
    reg_import("imm32.dll", "ImmDisableIME", ImmDisableIME);
    reg_import("advapi32.dll", "RegQueryValueExW", RegQueryValueExW2);
    reg_import("advapi32.dll", "RegOpenKeyW", RegOpenKeyW);
    reg_import("advapi32.dll", "RegOpenKeyExW", RegOpenKeyExW);
    reg_import("shell32.dll", "SHGetSpecialFolderLocation", SHGetSpecialFolderLocation);
    reg_import("shell32.dll", "SHGetPathFromIDListA", SHGetPathFromIDListA);
    reg_import("gdi32.dll", "GetStockObject", GetStockObject);
    reg_import("winmm.dll", "timeGetTime", timeGetTime);
    reg_import("ole32.dll", "CoInitialize", CoInitialize);
    reg_import("ole32.dll", "CoUninitialize", CoUninitialize);
    reg_import("ole32.dll", "CoCreateInstance", CoCreateInstance);
    reg_import("ole32.dll", "CoSetProxyBlanket", CoSetProxyBlanket);
    reg_import("ole32.dll", "CoTaskMemFree", CoTaskMemFree);
    reg_import("oleaut32.dll", "#2", SysAllocString);
    reg_import("oleaut32.dll", "#6", SysFreeString);
    reg_import("steam_api.dll", "SteamAPI_RestartAppIfNecessary", SteamAPI_RestartAppIfNecessary);
    reg_import("steam_api.dll", "SteamAPI_Init", SteamAPI_Init);
    reg_import("steam_api.dll", "SteamAPI_Shutdown", SteamAPI_Shutdown);
    reg_import("steam_api.dll", "SteamAPI_RunCallbacks", SteamAPI_RunCallbacks);
    reg_import("steam_api.dll", "SteamAPI_RegisterCallback", SteamAPI_RegisterCallback);
    // Steam isn't running: no pipe, no user, no interfaces, and call results never come
    for (const char* n : {"SteamAPI_IsSteamRunning", "SteamAPI_GetHSteamPipe", "SteamAPI_GetHSteamUser"})
        reg_import("steam_api.dll", n, SteamRunning);
    reg_import("steam_api.dll", "SteamInternal_CreateInterface", SteamInternal_CreateInterface);
    for (const char* n : {"SteamAPI_RegisterCallResult", "SteamAPI_UnregisterCallResult"})
        reg_import("steam_api.dll", n, SteamNull);
    reg_import("steam_api.dll", "SteamInternal_ContextInit", SteamInternal_ContextInit);
    reg_import("steam_api.dll", "SteamAPI_UnregisterCallback", SteamAPI_UnregisterCallback);
    reg_import("steam_api.dll", "SteamUtils", SteamNull);
    reg_import("steam_api.dll", "SteamUser", SteamUser);
    reg_import("steam_api.dll", "SteamUserStats", SteamUserStats);
#define G(n) reg_import("gdiplus.dll", #n, n)
    G(GdiplusStartup); G(GdiplusShutdown); G(GdipAlloc); G(GdipFree); G(GdipCreateBitmapFromScan0);
    G(GdipGetImageGraphicsContext); G(GdipGetImageWidth); G(GdipGetImageHeight); G(GdipBitmapGetPixel);
    G(GdipBitmapSetPixel); G(GdipCloneImage); G(GdipCreateFontFamilyFromName); G(GdipGetGenericFontFamilySansSerif);
    G(GdipCreateSolidFill); G(GdipStringFormatGetGenericTypographic); G(GdipDeleteBrush); G(GdipDeleteFontFamily);
    G(GdipDeleteGraphics); G(GdipDisposeImage); G(GdipDrawImageRectI); G(GdipDrawString); G(GdipSetTextRenderingHint);
    G(GdipMeasureString); G(GdipCreateFont); G(GdipDeleteFont);
#undef G
    reg_import("xinput1_3.dll", "#2", XInputGetState);
    reg_import("xinput1_3.dll", "#3", XInputSetState);
    reg_import("xinput1_3.dll", "#4", XInputGetCapabilities);
    reg_import("xinput1_3.dll", "XInputGetState", XInputGetState);
    reg_import("xinput1_3.dll", "XInputSetState", XInputSetState);
    reg_import("xinput1_3.dll", "XInputGetCapabilities", XInputGetCapabilities);
    for (const char* dll : {"xinput9_1_0.dll", "xinput1_4.dll"}) {
        reg_import(dll, "XInputGetState", XInputGetState);
        reg_import(dll, "XInputSetState", XInputSetState);
        reg_import(dll, "XInputGetCapabilities", XInputGetCapabilities);
    }
    reg_import("dinput8.dll", "DirectInput8Create", DirectInput8Create);
    reg_import("winmm.dll", "waveOutOpen", waveOutOpen);
    reg_import("winmm.dll", "mmioOpenA", mmioOpenA); reg_import("winmm.dll", "mmioClose", mmioClose);
    reg_import("winmm.dll", "mmioRead", mmioRead); reg_import("winmm.dll", "mmioDescend", mmioDescend);
    reg_import("winmm.dll", "mmioAscend", mmioAscend); reg_import("winmm.dll", "mmioSeek", mmioSeek);
    reg_import("winmm.dll", "mmioGetInfo", mmioGetInfo);
    reg_import("winmm.dll", "waveOutPrepareHeader", waveOutPrepareHeader);
    reg_import("winmm.dll", "waveOutUnprepareHeader", waveOutUnprepareHeader);
    reg_import("winmm.dll", "waveOutWrite", waveOutWrite);
    reg_import("winmm.dll", "waveOutReset", waveOutReset);
    reg_import("winmm.dll", "waveOutClose", waveOutClose);
    reg_import("winmm.dll", "waveOutPause", waveOutPause);
    reg_import("winmm.dll", "waveOutRestart", waveOutRestart);
    reg_import("winmm.dll", "waveOutGetPosition", waveOutGetPosition);

    g_di8.methods = {{"QueryInterface", 3, unknown_qi}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                     {"CreateDevice", 4, DI_CreateDevice}, {"EnumDevices", 5, DI_EnumDevices}, {"GetDeviceStatus", 2, nullptr},
                     {"RunControlPanel", 3, nullptr}, {"Initialize", 3, nullptr}, {"FindDevice", 4, nullptr},
                     {"EnumDevicesBySemantics", 6, nullptr}, {"ConfigureDevices", 5, nullptr}};
    g_didev.methods = {{"QueryInterface", 3, DIDev_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                       {"GetCapabilities", 2, DIDev_GetCapabilities}, {"EnumObjects", 4, DIDev_EnumObjects}, {"GetProperty", 3, DIDev_GetProperty},
                       {"SetProperty", 3, DIDev_SetProperty}, {"Acquire", 1, DIDev_Acquire}, {"Unacquire", 1, DIDev_Unacquire},
                       {"GetDeviceState", 3, DIDev_GetDeviceState}, {"GetDeviceData", 5, DIDev_GetDeviceData},
                       {"SetDataFormat", 2, nullptr}, {"SetEventNotification", 2, nullptr},
                       {"SetCooperativeLevel", 3, DIDev_SetCooperativeLevel}, {"GetObjectInfo", 4, nullptr}, {"GetDeviceInfo", 2, DIDev_GetDeviceInfo},
                       {"RunControlPanel", 3, nullptr}, {"Initialize", 4, nullptr}, {"CreateEffect", 5, nullptr, 0x80004001u},
                       {"EnumEffects", 4, nullptr}, {"GetEffectInfo", 3, nullptr}, {"GetForceFeedbackState", 2, nullptr},
                       {"SendForceFeedbackCommand", 2, nullptr}, {"EnumCreatedEffectObjects", 4, nullptr},
                       {"Escape", 2, nullptr}, {"Poll", 1, DIDev_Poll}, {"SendDeviceData", 5, nullptr},
                       {"EnumEffectsInFile", 5, nullptr}, {"WriteEffectToFile", 5, nullptr}, {"BuildActionMap", 4, nullptr},
                       {"SetActionMap", 4, nullptr}, {"GetImageInfo", 2, nullptr}};
    register_misc_more();
}

} // namespace krt

// ------------------------------------------------------------------ replacements for game functions (config "hle")
// A game's own memcpy(dst, src, n), cdecl: for hand-optimised copies that jump into unrolled code by computed address
extern "C" void kiln_hle_memcpy(KCpu* c) {
    uint32_t dst = krt::arg(c, 0), src = krt::arg(c, 1), n = krt::arg(c, 2);
    memmove(KMEM + dst, KMEM + src, n);
    krt::ret_cdecl(c, dst);
}
