// PocketKiln runtime - Windows functions first needed by old Unity games (Unity 4's player and its Mono): the ones a
// game calls on its way to the first picture. Many only matter on a real PC (security, event log, raw input) and
// answer that there's nothing there.
// SPDX-License-Identifier: MIT
#include "rt_host.h"

#include <sys/stat.h>

#include <cstring>
#include <string>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

void register_vcl_plain();   // rt_vcl.cpp: file mappings and a few more, written for Delphi programs

namespace {

void PathIsDirectoryW(KCpu* c) {
    std::string p = A(0) ? gwstr_utf8(A(0)) : std::string();
    struct stat st;
    ret(c, 1, !p.empty() && stat(host_path(p).c_str(), &st) == 0 && S_ISDIR(st.st_mode) ? 0x10 : 0);
}

// (flags, source, message id, language, buffer, size, arguments): a system error's text. Mono asks for one when a
// library it tried isn't there, and stops if it gets none.
// The caller's own template (FORMAT_MESSAGE_FROM_STRING): "%1!s! (%3!u!)" takes the 1st and 3rd argument.
std::u16string format_template(const std::u16string& t, uint32_t args, bool wide) {
    std::u16string out;
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] != u'%' || i + 1 >= t.size()) { out += t[i]; continue; }
        char16_t n = t[++i];
        if (n < u'1' || n > u'9') {   // %% %n %t %r %0 (stop), or the character itself
            if (n == u'0') break;
            out += n == u'n' ? u"\r\n" : n == u't' ? u"\t" : n == u'r' ? u"\r" : std::u16string(1, n);
            continue;
        }
        uint32_t at = n - u'0';
        if (i + 1 < t.size() && t[i + 1] >= u'0' && t[i + 1] <= u'9') at = at * 10 + (t[++i] - u'0');
        std::string spec = "s";
        if (i + 1 < t.size() && t[i + 1] == u'!') {
            size_t e = t.find(u'!', i + 2);
            if (e != std::u16string::npos) { spec.assign(t.begin() + i + 2, t.begin() + e); i = e; }
        }
        uint32_t v = args ? rd32(args + 4 * (at - 1)) : 0;
        char kind = spec.empty() ? 's' : spec.back();
        if (kind == 's' || kind == 'S') {
            if (!v) out += u"(null)";
            else if (wide == (kind == 's') || spec[0] == 'l') out += gwstr(v);
            else for (char ch : gstr(v)) out += (char16_t)(uint8_t)ch;
        } else if (kind == 'c') out += (char16_t)v;
        else {   // a number: only flags, width and precision are kept from the template's own form
            std::string f = "%";
            for (char ch : spec) if (strchr("0123456789-+ #.", ch)) f += ch;
            f += strchr("duxXo", kind) ? kind : 'u';
            char num[80];
            snprintf(num, sizeof num, f.c_str(), v);
            for (const char* q = num; *q; ++q) out += (char16_t)(uint8_t)*q;
        }
    }
    return out;
}
void format_message(KCpu* c, bool wide) {
    uint32_t flags = A(0), id = A(2), buf = A(4), size = A(5);
    if ((flags & 0x400) && A(1) && buf) {
        std::u16string t;
        if (wide) t = gwstr(A(1)); else for (char ch : gstr(A(1))) t += (char16_t)(uint8_t)ch;
        uint32_t args = flags & 0x200 ? 0 : A(6);              // (IGNORE_INSERTS)
        if (args && !(flags & 0x2000)) args = rd32(args);      // a va_list*, or with ARGUMENT_ARRAY the values themselves
        t = flags & 0x200 ? t : format_template(t, args, wide);
        uint32_t n = (uint32_t)t.size(), to = buf;
        if (flags & 0x100) { to = galloc((n + 1) * (wide ? 2 : 1), true); wr32(buf, to); }
        else if (size <= n) { set_last_error(122); ret(c, 7, 0); return; }
        for (uint32_t i = 0; i <= n; ++i) { uint16_t ch = i < n ? t[i] : 0; if (wide) wr16(to + 2 * i, ch); else wr8(to + i, (uint8_t)ch); }
        ret(c, 7, n);
        return;
    }
    if (!(flags & 0x1000) || !buf) { ret(c, 7, 0); return; }   // (only the system's own messages)
    char text[64];
    snprintf(text, sizeof text, id == 2 ? "The system cannot find the file specified." : id == 126 ? "The specified module could not be found." : "Windows error %u.", id);
    uint32_t n = (uint32_t)strlen(text);
    uint32_t to = buf;
    if (flags & 0x100) {   // FORMAT_MESSAGE_ALLOCATE_BUFFER: the buffer is where the new text's address goes
        to = galloc((n + 1) * (wide ? 2 : 1), true);
        wr32(buf, to);
    } else if (size <= n) { set_last_error(122); ret(c, 7, 0); return; }
    for (uint32_t i = 0; i <= n; ++i) { if (wide) wr16(to + 2 * i, (uint8_t)text[i]); else wr8(to + i, (uint8_t)text[i]); }
    ret(c, 7, n);
}
void FormatMessageW(KCpu* c) { format_message(c, true); }
void FormatMessageA(KCpu* c) { format_message(c, false); }

// Mono takes hardware faults (a null object used by managed code) through a vectored handler: the interpreter gives
// them the faults of the code it runs (rt_x86interp.cpp). The handle is the handler's own address.
std::vector<uint32_t> g_vectored;
void AddVectoredExceptionHandler(KCpu* c) {   // (first, handler)
    if (A(0)) g_vectored.insert(g_vectored.begin(), A(1)); else g_vectored.push_back(A(1));
    ret(c, 2, A(1));
}
void RemoveVectoredExceptionHandler(KCpu* c) {
    for (size_t i = 0; i < g_vectored.size(); ++i) if (g_vectored[i] == A(0)) { g_vectored.erase(g_vectored.begin() + i); break; }
    ret(c, 1, 1);
}

}  // namespace

namespace {
// HID (joysticks read directly): the class's GUID, and nothing found
void HidD_GetHidGuid(KCpu* c) {
    static const uint8_t guid[16] = {0xB2, 0x55, 0x1E, 0x4D, 0x6F, 0xF1, 0xCF, 0x11, 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30};
    memcpy(KMEM + A(0), guid, 16);
    ret(c, 1, 0);
}
template <int N, uint32_t R> void answer(KCpu* c) { ret(c, N, R); }
void CryptAcquireContextW(KCpu* c) { if (A(0)) wr32(A(0), 0x70003); ret(c, 5, 1); }   // (as the A one: for random numbers)
// (token, what, buffer, size, needed): nothing about who's running it (the game then takes a plain user)
void GetTokenInformation(KCpu* c) { if (A(4)) wr32(A(4), 0); set_last_error(5); ret(c, 5, 0); }

// (object, what, buffer, size, needed): the desktop's name ("Default": an ordinary desktop, not the lock screen's)
void user_object_info(KCpu* c, bool wide) {
    const std::string name = "Default";
    uint32_t need = A(1) == 2 ? (uint32_t)(name.size() + 1) * (wide ? 2 : 1) : 12;   // UOI_NAME; or USEROBJECTFLAGS
    if (A(4)) wr32(A(4), need);
    if (!A(2) || A(3) < need) { set_last_error(122); ret(c, 5, 0); return; }
    if (A(1) != 2) { wr32(A(2), 0); wr32(A(2) + 4, 0); wr32(A(2) + 8, 1); }   // WSF_VISIBLE
    else for (size_t i = 0; i <= name.size(); ++i) { if (wide) wr16(A(2) + 2 * i, (uint8_t)name[i]); else wr8(A(2) + i, (uint8_t)name[i]); }
    ret(c, 5, 1);
}
void GetUserObjectInformationA(KCpu* c) { user_object_info(c, false); }
void GetUserObjectInformationW(KCpu* c) { user_object_info(c, true); }

void RegCreateKeyW(KCpu* c) {   // (key, name, out): the plain form of RegCreateKeyExW
    ret(c, 3, call_guest(c, resolve_import("advapi32.dll", "RegCreateKeyExW"), {A(0), A(1), 0, 0, 0, 0xF003F, 0, A(2), 0}));
}

// Which modules a process has loaded (Mono asks about its own process): the game's program
void EnumProcessModules(KCpu* c) {   // (process, list, bytes, needed)
    if (A(1) && A(2) >= 4) wr32(A(1), call_guest(c, resolve_import("kernel32.dll", "GetModuleHandleA"), {0}));
    if (A(3)) wr32(A(3), 4);
    ret(c, 4, 1);
}
void GetModuleInformation(KCpu* c) {   // (process, module, {base, size, entry}, bytes): from the module's own header
    uint32_t m = A(1) ? A(1) : call_guest(c, resolve_import("kernel32.dll", "GetModuleHandleA"), {0}), pe = m + rd32(m + 0x3C);
    wr32(A(2), m); wr32(A(2) + 4, rd32(pe + 0x50)); wr32(A(2) + 8, m + rd32(pe + 0x28));
    ret(c, 4, 1);
}
void GetModuleFileNameExW(KCpu* c) { ret(c, 4, call_guest(c, resolve_import("kernel32.dll", "GetModuleFileNameW"), {A(1), A(2), A(3)})); }
void GetModuleBaseNameW(KCpu* c) {   // (process, module, text, room)
    uint32_t n = call_guest(c, resolve_import("kernel32.dll", "GetModuleFileNameW"), {A(1), A(2), A(3)});
    std::u16string f = gwstr(A(2));
    size_t at = f.rfind(u'\\');
    if (n && at != std::u16string::npos) { f = f.substr(at + 1); gputws(A(2), f); n = (uint32_t)f.size(); }
    ret(c, 4, n);
}

// (to, from): the path without "." and ".." steps
void PathCanonicalizeW(KCpu* c) {
    std::u16string in = gwstr(A(1));
    std::vector<std::u16string> parts;
    size_t i = 0;
    for (;;) {
        size_t e = in.find(u'\\', i);
        std::u16string part = in.substr(i, e == std::u16string::npos ? e : e - i);
        if (part == u"..") { if (parts.size() > 1) parts.pop_back(); }   // (never above the drive)
        else if (part != u".") parts.push_back(part);
        if (e == std::u16string::npos) break;
        i = e + 1;
    }
    std::u16string out;
    for (size_t k = 0; k < parts.size(); ++k) { if (k) out += u'\\'; out += parts[k]; }
    if (parts.size() == 1 && out.size() == 2 && out[1] == u':') out += u'\\';
    if (out.empty()) out = u"\\";
    if (out.size() > 259) { ret(c, 2, 0); return; }
    gputws(A(0), out);
    ret(c, 2, 1);
}

// (replaced, replacement, backup, flags, 0, 0): how .NET's File.Replace swaps a finished save in
void ReplaceFileW(KCpu* c) {
    std::string to = host_path(gwstr_utf8(A(0)), true), from = host_path(gwstr_utf8(A(1)));
    struct stat st;
    if (stat(to.c_str(), &st) != 0 || stat(from.c_str(), &st) != 0) { set_last_error(2); ret(c, 6, 0); return; }
    if (A(2)) ::rename(to.c_str(), host_path(gwstr_utf8(A(2)), true).c_str());
    bool ok = ::rename(from.c_str(), to.c_str()) == 0;
    if (!ok) set_last_error(1176);   // ERROR_UNABLE_TO_MOVE_REPLACEMENT
    ret(c, 6, ok ? 1 : 0);
}

const uint32_t MONITOR = 0x50001;   // the one screen (as MonitorFromPoint gives it)
void EnumDisplayMonitors(KCpu* c) {   // (dc, clip, callback, data): the callback gets (monitor, dc, rect, data)
    static uint32_t rc = 0;
    if (!rc) rc = galloc(16, true);
    wr32(rc, 0); wr32(rc + 4, 0);
    wr32(rc + 8, call_guest(c, resolve_import("user32.dll", "GetSystemMetrics"), {0}));
    wr32(rc + 12, call_guest(c, resolve_import("user32.dll", "GetSystemMetrics"), {1}));
    call_guest(c, A(2), {MONITOR, 0, rc, A(3)});
    ret(c, 4, 1);
}
// (device, number, DISPLAY_DEVICEA*, flags): one screen, on one adapter. Only games that make code at run time (Unity
// with Mono) are told: others are used to hearing there's nothing to list.
void EnumDisplayDevicesA(KCpu* c) {
    uint32_t dd = A(2);
    if (!g_runtime_code || A(1) != 0 || !dd) { ret(c, 4, 0); return; }
    bool monitor = A(0) != 0;
    gputs(dd + 4, monitor ? "\\\\.\\DISPLAY1\\Monitor0" : "\\\\.\\DISPLAY1");
    gputs(dd + 36, monitor ? "Generic PnP Monitor" : "PocketKiln");
    wr32(dd + 164, monitor ? 3 : 5);   // attached (and active); the adapter: attached to the desktop, primary
    wr8(dd + 168, 0); wr8(dd + 296, 0);
    ret(c, 4, 1);
}
// (monitor, MONITORINFO*): the one screen, with its device's name when there's room for it (MONITORINFOEXA)
void GetMonitorInfoA(KCpu* c) {
    uint32_t mi = A(1);
    if (mi) {
        for (int k = 0; k < 2; ++k) {
            wr32(mi + 4 + 16 * k, 0); wr32(mi + 8 + 16 * k, 0);
            wr32(mi + 12 + 16 * k, call_guest(c, resolve_import("user32.dll", "GetSystemMetrics"), {0}));
            wr32(mi + 16 + 16 * k, call_guest(c, resolve_import("user32.dll", "GetSystemMetrics"), {1}));
        }
        wr32(mi + 36, 1);   // MONITORINFOF_PRIMARY
        if (rd32(mi) >= 72) gputs(mi + 40, "\\\\.\\DISPLAY1");
    }
    ret(c, 2, 1);
}
void GetWindowPlacement(KCpu* c) {   // (window, WINDOWPLACEMENT*)
    uint32_t p = A(1);
    wr32(p + 4, 0); wr32(p + 8, 1);   // SW_SHOWNORMAL
    for (int i = 0; i < 4; ++i) wr32(p + 12 + 4 * i, 0xFFFFFFFFu);
    call_guest(c, resolve_import("user32.dll", "GetWindowRect"), {A(0), p + 28});
    ret(c, 2, 1);
}
void PtInRect(KCpu* c) {   // (rect, x, y)
    int32_t x = (int32_t)A(1), y = (int32_t)A(2); uint32_t r = A(0);
    ret(c, 3, r && x >= (int32_t)rd32(r) && y >= (int32_t)rd32(r + 4) && x < (int32_t)rd32(r + 8) && y < (int32_t)rd32(r + 12));
}
void CopyRect(KCpu* c) { for (int i = 0; i < 4; ++i) wr32(A(0) + 4 * i, rd32(A(1) + 4 * i)); ret(c, 2, 1); }
void GetAncestor(KCpu* c) {   // (window, which): the parent, or the topmost window
    uint32_t w = A(0), which = A(1), get = resolve_import("user32.dll", "GetParent");
    if (which == 1) { ret(c, 2, call_guest(c, get, {w})); return; }
    for (int i = 0; w && i < 32; ++i) { uint32_t up = call_guest(c, get, {w}); if (!up) break; w = up; }
    ret(c, 2, w);
}
void StringFromGUID2(KCpu* c) {   // (guid, text, room)
    uint32_t g = A(0);
    char t[48];
    snprintf(t, sizeof t, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", rd32(g), rd16(g + 4), rd16(g + 6), rd8(g + 8), rd8(g + 9),
             rd8(g + 10), rd8(g + 11), rd8(g + 12), rd8(g + 13), rd8(g + 14), rd8(g + 15));
    if ((int32_t)A(2) < 39) { ret(c, 3, 0); return; }
    for (int i = 0; i < 39; ++i) wr16(A(1) + 2 * i, (uint8_t)t[i]);
    ret(c, 3, 39);
}
}  // namespace

const std::vector<uint32_t>& vectored_handlers() { return g_vectored; }

void register_unity() {
    register_vcl_plain();
    reg_import("advapi32.dll", "CryptAcquireContextW", CryptAcquireContextW);
    reg_import("hid.dll", "HidD_GetHidGuid", HidD_GetHidGuid);
    reg_import("hid.dll", "HidD_GetPreparsedData", answer<2, 0>);
    reg_import("hid.dll", "HidD_FreePreparsedData", answer<1, 1>);
    reg_import("hid.dll", "HidD_GetProductString", answer<3, 0>);
    reg_import("hid.dll", "HidP_GetCaps", answer<2, 0xC0110001u>);          // HIDP_STATUS_INVALID_PREPARSED_DATA
    reg_import("hid.dll", "HidP_GetButtonCaps", answer<4, 0xC0110001u>);
    reg_import("hid.dll", "HidP_GetValueCaps", answer<4, 0xC0110001u>);
    reg_import("hid.dll", "HidP_MaxDataListLength", answer<2, 0>);
    reg_import("hid.dll", "HidP_GetData", answer<6, 0xC0110001u>);
    reg_import("user32.dll", "GetRawInputDeviceInfoW", answer<4, 0xFFFFFFFFu>);
    reg_import("user32.dll", "RegisterDeviceNotificationW", answer<3, 0x44455631>);
    reg_import("kernel32.dll", "FormatMessageW", FormatMessageW);
    reg_import("kernel32.dll", "FormatMessageA", FormatMessageA);
    reg_import("kernel32.dll", "AddVectoredExceptionHandler", AddVectoredExceptionHandler);
    reg_import("kernel32.dll", "RemoveVectoredExceptionHandler", RemoveVectoredExceptionHandler);
    reg_import("shlwapi.dll", "PathIsDirectoryW", PathIsDirectoryW);

    // Unity 5
    reg_import("advapi32.dll", "RegCreateKeyW", RegCreateKeyW);
    reg_import("advapi32.dll", "CryptCreateHash", answer<5, 0>);   // (hashes hardware numbers for Unity's statistics: none given)
    for (const char* dll : {"psapi.dll", "kernel32.dll"}) {
        reg_import(dll, "EnumProcessModules", EnumProcessModules);
        reg_import(dll, "GetModuleInformation", GetModuleInformation);
        reg_import(dll, "GetModuleFileNameExW", GetModuleFileNameExW);
        reg_import(dll, "GetModuleBaseNameW", GetModuleBaseNameW);
    }
    reg_import("user32.dll", "GetThreadDesktop", answer<1, 0x60010>);
    reg_import("user32.dll", "GetProcessWindowStation", answer<0, 0x60011>);
    reg_import("user32.dll", "GetUserObjectInformationA", GetUserObjectInformationA);
    reg_import("user32.dll", "GetUserObjectInformationW", GetUserObjectInformationW);
    reg_import("advapi32.dll", "GetTokenInformation", GetTokenInformation);
    reg_import("shlwapi.dll", "PathCanonicalizeW", PathCanonicalizeW);
    reg_import("kernel32.dll", "ReplaceFileW", ReplaceFileW);
    reg_import("kernel32.dll", "SetDllDirectoryW", answer<1, 1>);
    reg_import("kernel32.dll", "FlushInstructionCache", answer<3, 1>);
    reg_import("kernel32.dll", "SetProcessWorkingSetSize", answer<3, 1>);
    reg_import("kernel32.dll", "VerifyVersionInfoW", answer<4, 1>);   // (asks "at least this Windows?")
    reg_import("user32.dll", "EnumDisplayDevicesA", EnumDisplayDevicesA);
    if (g_runtime_code) reg_import("user32.dll", "GetMonitorInfoA", GetMonitorInfoA);
    reg_import("user32.dll", "EnumDisplayMonitors", EnumDisplayMonitors);
    reg_import("user32.dll", "MonitorFromWindow", answer<2, MONITOR>);
    reg_import("user32.dll", "GetWindowPlacement", GetWindowPlacement);
    reg_import("user32.dll", "PtInRect", PtInRect);
    reg_import("user32.dll", "CopyRect", CopyRect);
    reg_import("user32.dll", "GetAncestor", GetAncestor);
    reg_import("user32.dll", "CopyImage", answer<5, 0>);
    reg_import("user32.dll", "CreateIconIndirect", answer<1, 0x60001>);   // (the cursor's picture: a finger has none)
    reg_import("user32.dll", "DestroyIcon", answer<1, 1>);
    reg_import("user32.dll", "GetCaretBlinkTime", answer<0, 530>);
    reg_import("imm32.dll", "ImmAssociateContextEx", answer<3, 1>);
    reg_import("ole32.dll", "StringFromGUID2", StringFromGUID2);
    // .NET's networking: offline, as the rest of ws2_32 is here (rt_winsock.cpp)
    for (const char* n : {"WSASocketW"}) reg_import_stub("ws2_32.dll", n, 6, 0xFFFFFFFFu);
    for (const char* n : {"WSASend", "WSARecv"}) reg_import_stub("ws2_32.dll", n, 7, 0xFFFFFFFFu);
    reg_import_stub("ws2_32.dll", "WSAEnumNetworkEvents", 3, 0xFFFFFFFFu);
    reg_import_stub("ws2_32.dll", "WSASetEvent", 1, 0);
    reg_import_stub("ws2_32.dll", "#53", 1, 0);     // getprotobyname, getservbyname, getservbyport: unknown
    reg_import_stub("ws2_32.dll", "#55", 2, 0);
    reg_import_stub("ws2_32.dll", "#56", 2, 0);
    reg_import_stub("iphlpapi.dll", "GetIpAddrTable", 3, 232);   // ERROR_NO_DATA
    reg_import("winhttp.dll", "WinHttpGetIEProxyConfigForCurrentUser", answer<1, 0>);   // (no proxy set)
}

}  // namespace krt
