// PocketKiln runtime - ADVAPI32, SHELL32, GDI32, WINMM, OLE32, steam_api, GDI+, XInput, DirectInput8.
// SPDX-License-Identifier: MIT
#include "rt_host.h"
#include "platform.h"

#include <mutex>
#include <unordered_map>

namespace krt {

#define A(n) arg(c, n)

// ------------------------------------------------------------------ advapi32 / shell32 / gdi32 / winmm
static void RegQueryValueExW(KCpu* c) { ret(c, 6, 2); } // ERROR_FILE_NOT_FOUND
static void RegOpenKeyW(KCpu* c) { ret(c, 3, 2); }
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
static void CoCreateInstance(KCpu* c) { if (A(4)) wr32(A(4), 0); ret(c, 5, 0x80040154u); } // REGDB_E_CLASSNOTREG
static void CoSetProxyBlanket(KCpu* c) { ret(c, 8, 0); }
static void CoTaskMemFree(KCpu* c) { ret(c, 1, 0); }

// ------------------------------------------------------------------ steam_api (cdecl). Run without Steam.
static void SteamAPI_RestartAppIfNecessary(KCpu* c) { ret_cdecl(c, 0); }
static void SteamAPI_Init(KCpu* c) { log("SteamAPI_Init -> false (running without Steam)"); ret_cdecl(c, 0); }
static void SteamAPI_Shutdown(KCpu* c) { ret_cdecl(c, 0); }
static void SteamAPI_RunCallbacks(KCpu* c) { ret_cdecl(c, 0); }
static void SteamAPI_RegisterCallback(KCpu* c) { ret_cdecl(c, 0); }
static void SteamAPI_UnregisterCallback(KCpu* c) { ret_cdecl(c, 0); }
static void SteamNull(KCpu* c) { ret_cdecl(c, 0); }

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

// ------------------------------------------------------------------ DirectInput8 (keyboard only)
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
    default: return 0;
    }
}
static ComClass g_di8{"IDirectInput8A", {}};
static ComClass g_didev{"IDirectInputDevice8A", {}};
static void DI_CreateDevice(KCpu* c) { wr32(A(2), com_new(g_didev, nullptr)); ret(c, 4, 0); }
static void DIDev_GetDeviceState(KCpu* c) {
    uint32_t size = A(1), data = A(2);
    memset(KMEM + data, 0, size);
    if (size == 256)
        for (int dik = 0; dik < 256; ++dik) {
            int vk = vk_from_dik(dik);
            if (vk && kplat::key_down(vk)) wr8(data + dik, 0x80);
        }
    ret(c, 3, 0);
}
static void DIDev_GetDeviceData(KCpu* c) { if (A(3)) wr32(A(3), 0); ret(c, 5, 0); }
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

void register_misc() {
    reg_import("imm32.dll", "ImmDisableIME", ImmDisableIME);
    reg_import("advapi32.dll", "RegQueryValueExW", RegQueryValueExW);
    reg_import("advapi32.dll", "RegOpenKeyW", RegOpenKeyW);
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
    reg_import("dinput8.dll", "DirectInput8Create", DirectInput8Create);

    g_di8.methods = {{"QueryInterface", 3, unknown_qi}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                     {"CreateDevice", 4, DI_CreateDevice}, {"EnumDevices", 5, nullptr}, {"GetDeviceStatus", 2, nullptr},
                     {"RunControlPanel", 3, nullptr}, {"Initialize", 3, nullptr}, {"FindDevice", 4, nullptr},
                     {"EnumDevicesBySemantics", 6, nullptr}, {"ConfigureDevices", 5, nullptr}};
    g_didev.methods = {{"QueryInterface", 3, unknown_qi}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                       {"GetCapabilities", 2, nullptr}, {"EnumObjects", 4, nullptr}, {"GetProperty", 3, nullptr},
                       {"SetProperty", 3, nullptr}, {"Acquire", 1, nullptr}, {"Unacquire", 1, nullptr},
                       {"GetDeviceState", 3, DIDev_GetDeviceState}, {"GetDeviceData", 5, DIDev_GetDeviceData},
                       {"SetDataFormat", 2, nullptr}, {"SetEventNotification", 2, nullptr},
                       {"SetCooperativeLevel", 3, nullptr}, {"GetObjectInfo", 4, nullptr}, {"GetDeviceInfo", 2, nullptr},
                       {"RunControlPanel", 3, nullptr}, {"Initialize", 4, nullptr}, {"CreateEffect", 5, nullptr, 0x80004001u},
                       {"EnumEffects", 4, nullptr}, {"GetEffectInfo", 3, nullptr}, {"GetForceFeedbackState", 2, nullptr},
                       {"SendForceFeedbackCommand", 2, nullptr}, {"EnumCreatedEffectObjects", 4, nullptr},
                       {"Escape", 2, nullptr}, {"Poll", 1, nullptr}, {"SendDeviceData", 5, nullptr},
                       {"EnumEffectsInFile", 5, nullptr}, {"WriteEffectToFile", 5, nullptr}, {"BuildActionMap", 4, nullptr},
                       {"SetActionMap", 4, nullptr}, {"GetImageInfo", 2, nullptr}};
}

} // namespace krt
