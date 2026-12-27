// PocketKiln 64-bit runtime - the smaller DLLs: ole32, RPCRT4, ADVAPI32, SHELL32, WINMM, VERSION, COMCTL32,
// COMDLG32, gdiplus, dwmapi, IMM32, dbghelp, Media Foundation, PROPSYS, and networking (reported as
// unavailable: the games run offline).
// SPDX-License-Identifier: MIT
#include "k64_host.h"
#include "platform.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <random>
#include <thread>

namespace k64 {

#define A(n) arg(c, n)
#define A32(n) ((uint64_t)(uint32_t)arg(c, n))
#define FN(name) static void name(K64* c)

static constexpr uint64_t S_OK = 0, E_NOTIMPL = 0x80004001u, E_FAIL = 0x80004005u, REGDB_E_CLASSNOTREG = 0x80040154u;

// ================================================================ ole32 / RPCRT4
FN(CoInitialize) { ret(c, S_OK); }
uint64_t audio_device_enumerator();
FN(CoCreateInstance) {
    uint32_t clsid = m32(A(0));
    if (clsid == 0xBCDE0395) { w64(A(4), audio_device_enumerator()); ret(c, S_OK); return; }   // MMDeviceEnumerator
    log("CoCreateInstance: class {%08x-...} isn't available", clsid);
    if (A(4)) w64(A(4), 0);
    ret(c, REGDB_E_CLASSNOTREG);
}
FN(CoCreateFreeThreadedMarshaler) { if (A(1)) w64(A(1), 0); ret(c, E_NOTIMPL); }
FN(CoTaskMemFree) { ret(c, 0); }
FN(PropVariantClear) { if (A(0)) std::memset((void*)(uintptr_t)A(0), 0, 24); ret(c, S_OK); }
FN(PropVariantToUInt32) { ret(c, E_FAIL); }
FN(PropVariantToInt64) { ret(c, E_FAIL); }
static std::mt19937_64 g_rng{std::random_device{}()};
FN(UuidCreate) {
    uint64_t a = g_rng(), b = g_rng();
    b = (b & ~(0xF000ull << 48)) | (0x4000ull << 48);
    w64(A(0), a);
    w64(A(0) + 8, b);
    ret(c, 0);
}
FN(UuidToStringW) {
    const uint8_t* u = (const uint8_t*)(uintptr_t)A(0);
    uint32_t d1;
    uint16_t d2, d3;
    std::memcpy(&d1, u, 4); std::memcpy(&d2, u + 4, 2); std::memcpy(&d3, u + 6, 2);
    char s[40];
    std::snprintf(s, sizeof s, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", d1, d2, d3, u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    auto w = utf8_to_utf16(s);
    uint64_t buf = (uint64_t)(uintptr_t)std::calloc(w.size() + 1, 2);
    put_wstr(buf, w.size() + 1, w);
    w64(A(1), buf);
    ret(c, 0);
}

// ================================================================ ADVAPI32: no registry keys; random numbers
FN(CryptAcquireContextA) { if (A(0)) w64(A(0), 0xC0DE); ret(c, 1); }
FN(CryptReleaseContext) { ret(c, 1); }
FN(CryptGenRandom) {
    uint8_t* p = (uint8_t*)(uintptr_t)A(2);
    for (uint32_t k = 0; k < (uint32_t)A(1); ++k) p[k] = (uint8_t)g_rng();
    ret(c, 1);
}

// ================================================================ SHELL32: special folders
FN(SHGetFolderPathW) {
    uint32_t csidl = (uint32_t)A(1) & 0xFF;
    std::string p;
    switch (csidl) {
    case 0x1C: p = "C:\\Users\\Player\\AppData\\Local"; break;      // CSIDL_LOCAL_APPDATA
    case 0x1A: p = "C:\\Users\\Player\\AppData\\Roaming"; break;    // CSIDL_APPDATA
    case 0x23: p = "C:\\ProgramData"; break;                          // CSIDL_COMMON_APPDATA
    case 0x05: p = "C:\\Users\\Player\\Documents"; break;           // CSIDL_PERSONAL
    case 0x28: p = "C:\\Users\\Player"; break;                        // CSIDL_PROFILE
    case 0x10: p = "C:\\Users\\Player\\Desktop"; break;             // CSIDL_DESKTOPDIRECTORY
    case 0x26: p = "C:\\Program Files"; break;
    case 0x24: p = "C:\\Windows"; break;
    case 0x25: p = "C:\\Windows\\System32"; break;
    default: p = "C:\\Users\\Player\\AppData\\Local"; break;
    }
    host_path(p + "\\x", true);   // make sure it exists in the save folder
    put_wstr(A(4), 260, utf8_to_utf16(p));
    ret(c, S_OK);
}
FN(ShellExecuteW) { log("ShellExecuteW(%s, %s) ignored", gwstr8(A(1)).c_str(), gwstr8(A(2)).c_str()); ret(c, 2); }

// ================================================================ WINMM
static uint64_t ms_now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
FN(timeGetTime) { ret(c, (uint32_t)ms_now()); }
FN(timeBeginPeriod) { ret(c, 0); }
FN(timeEndPeriod) { ret(c, 0); }
FN(timeGetDevCaps) { if (A(0)) { w32(A(0), 1); w32(A(0) + 4, 1000000); } ret(c, 0); }
FN(joyGetPos) { ret(c, 167); }       // JOYERR_UNPLUGGED
FN(joyGetPosEx) { ret(c, 167); }
FN(mciSendStringA) { ret(c, 263); }  // MCIERR_INVALID_DEVICE_NAME

// ================================================================ VERSION, COMCTL32, COMDLG32, gdiplus, dwmapi, IMM32, dbghelp
FN(GetFileVersionInfoSizeW) { set_last_error(1813); ret(c, 0); }   // ERROR_RESOURCE_TYPE_NOT_FOUND
FN(GetFileVersionInfoW) { ret(c, 0); }
FN(VerQueryValueW) { ret(c, 0); }
FN(InitCommonControlsEx) { ret(c, 1); }
FN(GetOpenFileNameW) { ret(c, 0); }
FN(GetSaveFileNameW) { ret(c, 0); }
FN(GdiplusStartup) { if (A(0)) w64(A(0), 1); ret(c, 0); }
FN(GdiplusShutdown) { ret(c, 0); }
FN(DwmSetWindowAttribute) { ret(c, S_OK); }
FN(DwmGetWindowAttribute) { ret(c, E_FAIL); }
FN(DwmGetCompositionTimingInfo) { ret(c, E_FAIL); }
FN(DwmEnableMMCSS) { ret(c, S_OK); }
FN(DwmFlush) { ret(c, S_OK); }
FN(DwmIsCompositionEnabled) { if (A(0)) w32(A(0), 1); ret(c, S_OK); }

// ================================================================ XInput: controller 0 is the platform pad (touch controls or a real pad)
static uint32_t g_xi_packet = 0;
static kplat::Pad g_xi_last;
FN(XInputGetState) {
    if (A32(0) != 0) { ret(c, 1167); return; }   // ERROR_DEVICE_NOT_CONNECTED
    kplat::Pad p = kplat::pad();
    if (!p.connected || g_vr) { ret(c, 1167); return; }
    if (p.buttons != g_xi_last.buttons || p.lt != g_xi_last.lt || p.rt != g_xi_last.rt || p.lx != g_xi_last.lx ||
        p.ly != g_xi_last.ly || p.rx != g_xi_last.rx || p.ry != g_xi_last.ry) ++g_xi_packet;
    g_xi_last = p;
    uint64_t st = A(1);
    w32(st, g_xi_packet);
    w16(st + 4, p.buttons); w8(st + 6, p.lt); w8(st + 7, p.rt);
    w16(st + 8, (uint16_t)p.lx); w16(st + 10, (uint16_t)p.ly); w16(st + 12, (uint16_t)p.rx); w16(st + 14, (uint16_t)p.ry);
    ret(c, 0);
}
FN(XInputSetState) { ret(c, A32(0) == 0 ? 0 : 1167); }
FN(XInputGetCapabilities) {
    if (A32(0) != 0 || !kplat::pad().connected) { ret(c, 1167); return; }
    uint64_t cp = A(2);
    std::memset((void*)(uintptr_t)cp, 0, 20);
    w8(cp, 1); w8(cp + 1, 1);   // XINPUT_DEVTYPE_GAMEPAD, XINPUT_DEVSUBTYPE_GAMEPAD
    w16(cp + 4, 0xF3FF); w8(cp + 6, 255); w8(cp + 7, 255);
    w16(cp + 8, 0xFFC0); w16(cp + 10, 0xFFC0); w16(cp + 12, 0xFFC0); w16(cp + 14, 0xFFC0);
    ret(c, 0);
}
FN(XInputEnable) { ret(c, 0); }
// DirectInput: present, with no devices attached (controllers come through XInput)
FN(DI_QI) { w64(A(2), A(0)); com_addref(c); ret(c, S_OK); }
FN(DI_EnumDevices) { ret(c, S_OK); }
FN(DI_GetDeviceStatus) { ret(c, 1); }   // DI_NOTATTACHED
FN(DirectInput8Create) {
    static uint64_t di = 0;
    if (!di) {
        uint64_t vt = com_vtable("IDirectInput8", {{"QueryInterface", DI_QI}, {"AddRef", com_addref}, {"Release", com_release_noop},
            {"CreateDevice", nullptr}, {"EnumDevices", DI_EnumDevices}, {"GetDeviceStatus", DI_GetDeviceStatus},
            {"RunControlPanel", nullptr}, {"Initialize", [](K64* c) { ret(c, S_OK); }}, {"FindDevice", nullptr},
            {"EnumDevicesBySemantics", DI_EnumDevices}, {"ConfigureDevices", nullptr}});
        di = com_new(vt, nullptr);
    }
    w64(A(3), di);
    ret(c, S_OK);
}
FN(ImmGetContext) { ret(c, 0); }
FN(ImmReleaseContext) { ret(c, 1); }
FN(ImmAssociateContext) { ret(c, 0); }
FN(ImmSetCompositionWindow) { ret(c, 1); }
FN(ImmSetCandidateWindow) { ret(c, 1); }
FN(SymInitialize) { ret(c, 0); }
FN(SymFromAddr) { ret(c, 0); }
FN(MiniDumpWriteDump) { ret(c, 0); }

// ================================================================ Media Foundation: video isn't supported yet
FN(MFStartup) { ret(c, S_OK); }
FN(MFShutdown) { ret(c, S_OK); }
FN(MFFail) { ret(c, E_NOTIMPL); }

// ================================================================ networking: offline
static constexpr uint64_t SOCKET_ERROR = 0xFFFFFFFFu, INVALID_SOCKET = ~0ull;
// GameMaker's runner carries on without sockets when this fails. Unity's IL2CPP and UE4's libcurl won't start
// without WSAStartup succeeding, so for those games it succeeds (and sockets themselves still fail, as offline).
FN(WSAStartup) {
    if (!game_module("unityplayer.dll") && !game_module("ucrtbase.dll") && !g_runtime_code) { ret(c, 10091); return; }   // WSASYSNOTREADY
    uint64_t d = A(1);
    if (d) {
        std::memset((void*)(uintptr_t)d, 0, 408);
        w16(d, 0x0202);
        w16(d + 2, 0x0202);
        w16(d + 4, 0);     // iMaxSockets
        put_str(d + 16, 257, "WinSock 2.0");
        put_str(d + 273, 129, "Running");
    }
    ret(c, 0);
}
FN(WSACleanup) { ret(c, 0); }
FN(WSAGetLastError) { ret(c, 10050); }       // WSAENETDOWN
FN(SockFail) { set_last_error(10050); ret(c, SOCKET_ERROR); }
FN(SockInvalid) { set_last_error(10050); ret(c, INVALID_SOCKET); }
FN(SockNull) { set_last_error(10050); ret(c, 0); }
FN(htonl) { ret(c, __builtin_bswap32((uint32_t)A(0))); }
FN(htons) { ret(c, __builtin_bswap16((uint16_t)A(0))); }
FN(getaddrinfo) { if (A(3)) w64(A(3), 0); ret(c, 11001); }   // WSAHOST_NOT_FOUND
FN(freeaddrinfo) { ret(c, 0); }
FN(GetAdaptersAddresses) { ret(c, 232); }   // ERROR_NO_DATA
FN(NotifyIpInterfaceChange) { ret(c, 50); }
FN(CancelMibChangeNotify2) { ret(c, 0); }
FN(InternetGetConnectedState) { if (A(0)) w32(A(0), 0x20); ret(c, 0); }   // INTERNET_CONNECTION_OFFLINE
FN(InternetNull) { set_last_error(12007); ret(c, 0); }   // ERROR_INTERNET_NAME_NOT_RESOLVED
FN(InternetTrue) { ret(c, 1); }
// AVRT: multimedia thread scheduling hints
FN(AvSetMmThreadCharacteristics) { if (A(1)) w32(A(1), 1); ret(c, 0x4156); }   // any non-null handle
FN(AvSetMmThreadPriority) { ret(c, 1); }
FN(AvRevertMmThreadCharacteristics) { ret(c, 1); }

void register_misc() {
#define R(dll, name) reg_import(dll, #name, name)
    R("ole32.dll", CoInitialize); R("ole32.dll", CoCreateInstance); R("ole32.dll", CoCreateFreeThreadedMarshaler);
    R("ole32.dll", CoTaskMemFree); R("ole32.dll", PropVariantClear);
    R("propsys.dll", PropVariantToUInt32); R("propsys.dll", PropVariantToInt64);
    R("rpcrt4.dll", UuidCreate); R("rpcrt4.dll", UuidToStringW);
    R("advapi32.dll", CryptAcquireContextA); R("advapi32.dll", CryptReleaseContext); R("advapi32.dll", CryptGenRandom);
    R("shell32.dll", SHGetFolderPathW); R("shell32.dll", ShellExecuteW);
    R("winmm.dll", timeGetTime); R("winmm.dll", timeBeginPeriod); R("winmm.dll", timeEndPeriod); R("winmm.dll", timeGetDevCaps);
    R("winmm.dll", joyGetPos); R("winmm.dll", joyGetPosEx); R("winmm.dll", mciSendStringA);
    R("version.dll", GetFileVersionInfoSizeW); R("version.dll", GetFileVersionInfoW); R("version.dll", VerQueryValueW);
    R("comctl32.dll", InitCommonControlsEx); R("comdlg32.dll", GetOpenFileNameW); R("comdlg32.dll", GetSaveFileNameW);
    R("gdiplus.dll", GdiplusStartup); R("gdiplus.dll", GdiplusShutdown);
    R("dwmapi.dll", DwmEnableMMCSS); R("dwmapi.dll", DwmFlush); R("dwmapi.dll", DwmIsCompositionEnabled);
    for (const char* x : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"}) {
        R(x, XInputGetState); R(x, XInputSetState); R(x, XInputGetCapabilities); R(x, XInputEnable);
    }
    R("dinput8.dll", DirectInput8Create);
    reg_import("avrt.dll", "AvSetMmThreadCharacteristicsA", AvSetMmThreadCharacteristics);
    reg_import("avrt.dll", "AvSetMmThreadCharacteristicsW", AvSetMmThreadCharacteristics);
    R("avrt.dll", AvSetMmThreadPriority); R("avrt.dll", AvRevertMmThreadCharacteristics);
    R("dwmapi.dll", DwmSetWindowAttribute); R("dwmapi.dll", DwmGetWindowAttribute); R("dwmapi.dll", DwmGetCompositionTimingInfo);
    R("imm32.dll", ImmGetContext); R("imm32.dll", ImmReleaseContext); R("imm32.dll", ImmAssociateContext);
    R("imm32.dll", ImmSetCompositionWindow); R("imm32.dll", ImmSetCandidateWindow);
    R("dbghelp.dll", SymInitialize); R("dbghelp.dll", SymFromAddr); R("dbghelp.dll", MiniDumpWriteDump);
    R("mfplat.dll", MFStartup); R("mfplat.dll", MFShutdown);
    for (const char* n : {"MFCreateWaveFormatExFromMFMediaType", "MFCreateMediaType", "MFGetStrideForBitmapInfoHeader",
                          "MFCreateSourceResolver", "MFCreateAttributes", "MFCreateDXGIDeviceManager"})
        reg_import("mfplat.dll", n, MFFail);
    reg_import("mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource", MFFail);
    // WS2_32 by ordinal: 115 WSAStartup, 116 WSACleanup, 111 WSAGetLastError; the rest fail
    reg_import("ws2_32.dll", "#115", WSAStartup);
    reg_import("ws2_32.dll", "#116", WSACleanup);
    reg_import("ws2_32.dll", "#111", WSAGetLastError);
    reg_import("ws2_32.dll", "#23", SockInvalid);    // socket
    reg_import("ws2_32.dll", "#151", SockFail);      // __WSAFDIsSet
    for (const char* n : {"#1", "#2", "#3", "#4", "#5", "#6", "#7", "#10", "#13", "#16", "#17", "#18", "#19", "#20", "#21", "#57"})
        reg_import("ws2_32.dll", n, SockFail);
    reg_import("ws2_32.dll", "#8", htonl);    // htonl
    reg_import("ws2_32.dll", "#9", htons);    // htons
    reg_import("ws2_32.dll", "#14", htonl);   // ntohl
    reg_import("ws2_32.dll", "#15", htons);   // ntohs
    reg_import("ws2_32.dll", "inet_pton", SockNull);
    reg_import("ws2_32.dll", "inet_ntop", SockNull);
    reg_import("ws2_32.dll", "getnameinfo", SockFail);
    reg_import("ws2_32.dll", "WSAAddressToStringA", SockFail);
    R("ws2_32.dll", getaddrinfo); R("ws2_32.dll", freeaddrinfo);
    R("iphlpapi.dll", GetAdaptersAddresses); R("iphlpapi.dll", NotifyIpInterfaceChange); R("iphlpapi.dll", CancelMibChangeNotify2);
    R("wininet.dll", InternetGetConnectedState);
    for (const char* n : {"InternetOpenA", "InternetConnectA", "HttpOpenRequestA", "InternetCrackUrlA", "InternetCanonicalizeUrlA",
                          "HttpSendRequestA", "HttpQueryInfoA", "HttpEndRequestW", "InternetReadFile", "InternetWriteFile",
                          "InternetSetOptionA"})
        reg_import("wininet.dll", n, InternetNull);
    reg_import("wininet.dll", "InternetCloseHandle", InternetTrue);
#undef R
}

} // namespace k64
