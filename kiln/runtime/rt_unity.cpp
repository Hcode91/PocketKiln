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
void format_message(KCpu* c, bool wide) {
    uint32_t flags = A(0), id = A(2), buf = A(4), size = A(5);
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
}

}  // namespace krt
