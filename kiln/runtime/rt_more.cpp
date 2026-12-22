// PocketKiln runtime - more Windows functions, first needed by The Witcher (Enhanced Edition): wide-string and
// path helpers, memory status, file times, folders, rectangles, display modes, more D3DX maths, and stand-ins for
// what a game only uses for crash reports (dbghelp), automation (OLE) or the input method (IMM).
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace krt {

static bool g_user_outside = false;   // the game's config: "user_folders_outside_game"
void user_folders_outside_game(bool on) { g_user_outside = on; }
bool user_folders_outside() { return g_user_outside; }

extern uint32_t g_fill_w, g_fill_h;

#define A(n) arg(c, n)

namespace {

// ------------------------------------------------------------------ kernel32
void lstrlenW(KCpu* c) { ret(c, 1, A(0) ? (uint32_t)gwstr(A(0), 1u << 20).size() : 0); }
void lstrcpyW(KCpu* c) {
    if (!A(0) || !A(1)) { ret(c, 2, 0); return; }
    gputws(A(0), gwstr(A(1), 1u << 20));
    ret(c, 2, A(0));
}
// (src, dst, size): nothing to expand here; the length with its terminator
void ExpandEnvironmentStringsW(KCpu* c) {
    std::u16string s = A(0) ? gwstr(A(0)) : std::u16string();
    if (A(1) && A(2) > s.size()) gputws(A(1), s);
    ret(c, 3, (uint32_t)s.size() + 1);
}
void copy_path_w(KCpu* c) {   // GetLongPathNameW / GetShortPathNameW (src, dst, size): the path as it is
    std::u16string s = A(0) ? gwstr(A(0)) : std::u16string();
    if (!A(1) || A(2) <= s.size()) { ret(c, 3, (uint32_t)s.size() + 1); return; }
    gputws(A(1), s);
    ret(c, 3, (uint32_t)s.size());
}
std::u16string widen(const std::string& s) { std::u16string w; for (unsigned char ch : s) w += (char16_t)ch; return w; }
void make_dirs_host(const std::string& win) {
    std::string h = host_path(win, true);
    for (size_t i = 1; i <= h.size(); ++i)
        if (i == h.size() || h[i] == '/') mkdir(h.substr(0, i).c_str(), 0755);
}
void GetTempPathW(KCpu* c) {
    make_dirs_host("C:\\Game\\Temp");
    std::u16string t = widen("C:\\Game\\Temp\\");
    if (t.size() + 1 > A(0)) { ret(c, 2, (uint32_t)t.size() + 1); return; }
    gputws(A(1), t);
    ret(c, 2, (uint32_t)t.size());
}
void GlobalMemoryStatusEx(KCpu* c) {   // MEMORYSTATUSEX: 2 GB, most of it free
    uint32_t p = A(0);
    if (!p) { ret(c, 1, 0); return; }
    auto w64 = [&](uint32_t at, uint64_t v) { wr32(p + at, (uint32_t)v); wr32(p + at + 4, (uint32_t)(v >> 32)); };
    wr32(p, 64); wr32(p + 4, 25);
    w64(8, 2048ull << 20); w64(16, 1536ull << 20); w64(24, 4096ull << 20); w64(32, 3072ull << 20);
    w64(40, 2048ull << 20); w64(48, 1536ull << 20); w64(56, 0);
    ret(c, 1, 1);
}
// FILETIME of a fixed date (files keep no times here): 2008-10-01
constexpr uint64_t k_filetime = 128673792000000000ull;
void GetFileTime(KCpu* c) {
    for (int i = 1; i <= 3; ++i) if (A(i)) { wr32(A(i), (uint32_t)k_filetime); wr32(A(i) + 4, (uint32_t)(k_filetime >> 32)); }
    ret(c, 4, 1);
}
void FileTimeToDosDateTime(KCpu* c) {   // (filetime, date, time)
    uint64_t ft = (uint64_t)rd32(A(0)) | (uint64_t)rd32(A(0) + 4) << 32;
    time_t t = (time_t)(ft / 10000000ull - 11644473600ull);
    struct tm tm{};
    gmtime_r(&t, &tm);
    if (tm.tm_year < 80) { ret(c, 3, 0); return; }
    uint16_t d = (uint16_t)(((tm.tm_year - 80) << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday);
    uint16_t tt = (uint16_t)((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
    if (A(1)) wr16(A(1), d);
    if (A(2)) wr16(A(2), tt);
    ret(c, 3, 1);
}
void LocalSize(KCpu* c) { ret(c, 1, A(0) ? gsize_requested(A(0)) : 0); }
void OpenMutexA(KCpu* c) { set_last_error(2); ret(c, 3, 0); }   // no other copy of the game is running
void FatalAppExitA(KCpu* c) { fatal("the game stopped: %s", A(1) ? gstr(A(1)).c_str() : ""); }

// ------------------------------------------------------------------ shell32 / shlwapi
std::string user_folder(uint32_t csidl) {
    const std::string root = g_user_outside ? "C:\\Users\\Player" : "C:\\Game\\UserData";
    switch (csidl & 0xFF) {
    case 0x05: return root + "\\Documents";   // My Documents
    case 0x1A: return root + (g_user_outside ? "\\AppData\\Roaming" : "\\AppData");     // Application Data
    case 0x1C: return root + (g_user_outside ? "\\AppData\\Local" : "\\LocalAppData");
    default: return root;
    }
}
void SHGetFolderPathW(KCpu* c) {   // (hwnd, csidl, token, flags, path)
    std::string f = user_folder(A(1));
    make_dirs_host(f);
    if (A(4)) gputws(A(4), widen(f));
    ret(c, 5, 0);
}
void SHGetFolderPathAndSubDirW(KCpu* c) {   // (hwnd, csidl, token, flags, subdir, path)
    std::string f = user_folder(A(1));
    if (A(4)) {
        std::u16string sub = gwstr(A(4));
        for (char16_t ch : sub) f += ch < 0x80 ? (char)ch : '_';
        f.insert(user_folder(A(1)).size(), "\\");
    }
    if (A(1) & 0x8000) make_dirs_host(f);   // CSIDL_FLAG_CREATE
    else make_dirs_host(f);
    if (A(5)) gputws(A(5), widen(f));
    ret(c, 6, 0);
}
void PathFileExistsW(KCpu* c) {
    std::string p = A(0) ? gwstr_utf8(A(0)) : std::string();
    struct stat st;
    ret(c, 1, !p.empty() && stat(host_path(p).c_str(), &st) == 0);
}

// ------------------------------------------------------------------ user32: rectangles and display modes
struct Rect { int32_t l, t, r, b; };
Rect rd_rect(uint32_t a) { return {(int32_t)rd32(a), (int32_t)rd32(a + 4), (int32_t)rd32(a + 8), (int32_t)rd32(a + 12)}; }
void wr_rect(uint32_t a, const Rect& r) { wr32(a, (uint32_t)r.l); wr32(a + 4, (uint32_t)r.t); wr32(a + 8, (uint32_t)r.r); wr32(a + 12, (uint32_t)r.b); }
void EqualRect(KCpu* c) {
    Rect a = rd_rect(A(0)), b = rd_rect(A(1));
    ret(c, 2, a.l == b.l && a.t == b.t && a.r == b.r && a.b == b.b);
}
void IntersectRect(KCpu* c) {   // (out, a, b)
    Rect a = rd_rect(A(1)), b = rd_rect(A(2));
    Rect o{std::max(a.l, b.l), std::max(a.t, b.t), std::min(a.r, b.r), std::min(a.b, b.b)};
    bool any = o.l < o.r && o.t < o.b;
    wr_rect(A(0), any ? o : Rect{0, 0, 0, 0});
    ret(c, 3, any);
}
void OffsetRect(KCpu* c) {
    Rect r = rd_rect(A(0));
    int32_t dx = (int32_t)A(1), dy = (int32_t)A(2);
    wr_rect(A(0), {r.l + dx, r.t + dy, r.r + dx, r.b + dy});
    ret(c, 3, 1);
}
void GetDoubleClickTime(KCpu* c) { ret(c, 0, 500); }
// (device, mode number, DEVMODEA): the usual modes and the screen's own size
void EnumDisplaySettingsA(KCpu* c) {
    uint32_t w = g_fill_w ? g_fill_w : 1280, h = g_fill_h ? g_fill_h : 720;
    static const uint32_t modes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024}, {1600, 900}, {1920, 1080}};
    uint32_t n = A(1), dm = A(2);
    uint32_t mw, mh;
    if (n == 0xFFFFFFFFu || n == 0xFFFFFFFEu) { mw = w; mh = h; }   // current / registry settings
    else if (n < 7) { mw = modes[n][0]; mh = modes[n][1]; }
    else if (n == 7) { mw = w; mh = h; }
    else { ret(c, 3, 0); return; }
    if (dm) {
        wr16(dm + 36, 0x401); wr16(dm + 38, 0); wr16(dm + 40, 156); wr16(dm + 42, 0);
        wr32(dm + 44, 0x5C0000);   // DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY
        wr32(dm + 104, 32); wr32(dm + 108, mw); wr32(dm + 112, mh); wr32(dm + 116, 0); wr32(dm + 120, 60);
    }
    ret(c, 3, 1);
}
static void enum_display_w(KCpu* c, int nargs) {   // the same, in a DEVMODEW (its names are twice as wide)
    uint32_t w = g_fill_w ? g_fill_w : 1280, h = g_fill_h ? g_fill_h : 720;
    static const uint32_t modes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024}, {1600, 900}, {1920, 1080}};
    uint32_t n = A(1), dm = A(2);
    uint32_t mw, mh;
    if (n == 0xFFFFFFFFu || n == 0xFFFFFFFEu || n == 7) { mw = w; mh = h; }
    else if (n < 7) { mw = modes[n][0]; mh = modes[n][1]; }
    else { ret(c, nargs, 0); return; }
    if (dm) {
        wr16(dm + 64, 0x401); wr16(dm + 66, 0); wr16(dm + 68, 220); wr16(dm + 70, 0);
        wr32(dm + 72, 0x5C0000);   // DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY
        wr32(dm + 168, 32); wr32(dm + 172, mw); wr32(dm + 176, mh); wr32(dm + 180, 0); wr32(dm + 184, 60);
    }
    ret(c, nargs, 1);
}
void EnumDisplaySettingsW(KCpu* c) { enum_display_w(c, 3); }
void EnumDisplaySettingsExW(KCpu* c) { enum_display_w(c, 4); }   // (and flags)
void GetMonitorInfoAny(KCpu* c) {   // (monitor, MONITORINFO*): the one screen
    if (uint32_t mi = A(1)) {
        Rect r{0, 0, (int32_t)(g_fill_w ? g_fill_w : 1280), (int32_t)(g_fill_h ? g_fill_h : 720)};
        wr_rect(mi + 4, r);
        wr_rect(mi + 20, r);
        wr32(mi + 36, 1);   // MONITORINFOF_PRIMARY
    }
    ret(c, 2, 1);
}
void GetClipBox(KCpu* c) {   // (dc, rect): SIMPLEREGION of the screen
    if (A(1)) wr_rect(A(1), {0, 0, (int32_t)(g_fill_w ? g_fill_w : 1280), (int32_t)(g_fill_h ? g_fill_h : 720)});
    ret(c, 2, 2);
}

// msvcrt _stat (cdecl: path, struct _stat*): msvcrt.dll's own, with 32-bit times and sizes (what FMOD Ex imports;
// a game's newer CRT has _stat32 instead). 0, or -1 when there's nothing there.
static void crt_stat(KCpu* c) {
    uint32_t p = rd32(c->esp + 4), out = rd32(c->esp + 8);
    std::string hp = host_path(gstr(p));
    struct stat st;
    if (hp.empty() || ::stat(hp.c_str(), &st) != 0) { ret_cdecl(c, 0xFFFFFFFFu); return; }
    memset(KMEM + out, 0, 36);
    uint32_t mode = S_ISDIR(st.st_mode) ? 0x4000u | 0x40u : 0x8000u;
    mode |= 0x100u | ((st.st_mode & S_IWUSR) ? 0x80u : 0);
    mode |= ((mode & 0x1C0u) >> 3) | ((mode & 0x1C0u) >> 6);
    wr32(out + 0, 2);                       // st_dev: drive C:
    wr16(out + 6, (uint16_t)mode);
    wr16(out + 8, 1);                       // st_nlink
    wr32(out + 16, 2);                      // st_rdev
    wr32(out + 20, S_ISDIR(st.st_mode) ? 0 : (uint32_t)std::min<long long>((long long)st.st_size, 0x7FFFFFFF));
    wr32(out + 24, (uint32_t)st.st_atime); wr32(out + 28, (uint32_t)st.st_mtime); wr32(out + 32, (uint32_t)st.st_ctime);
    ret_cdecl(c, 0);
}

// ToAscii (virtual key, scan code, key state[256], char out (WORD*), flags): the character a US keyboard gives
static void ToAscii(KCpu* c) {
    uint32_t vk = A(0) & 0xFF, ks = A(2), out = A(3);
    bool shift = ks && ((rd8(ks + 0x10) & 0x80) != 0), caps = ks && (rd8(ks + 0x14) & 1), ctrl = ks && ((rd8(ks + 0x11) & 0x80) != 0);
    int ch = 0;
    static const char* digits = "0123456789", *shifted = ")!@#$%^&*(";
    if (vk >= 'A' && vk <= 'Z') ch = (shift != caps) ? (int)vk : (int)vk + 32;
    else if (vk >= '0' && vk <= '9') ch = shift ? shifted[vk - '0'] : digits[vk - '0'];
    else if (vk >= 0x60 && vk <= 0x69) ch = '0' + (int)(vk - 0x60);
    else if (vk == 0x20) ch = ' ';
    else if (vk == 0x0D) ch = '\r';
    else if (vk == 0x08) ch = 8;
    else if (vk == 0x09) ch = 9;
    else if (vk == 0x1B) ch = 27;
    else {
        static const struct { uint8_t vk; char n, s; } oem[] = {{0xBA, ';', ':'}, {0xBB, '=', '+'}, {0xBC, ',', '<'}, {0xBD, '-', '_'},
            {0xBE, '.', '>'}, {0xBF, '/', '?'}, {0xC0, '`', '~'}, {0xDB, '[', '{'}, {0xDC, '\\', '|'}, {0xDD, ']', '}'}, {0xDE, '\'', '"'},
            {0x6A, '*', '*'}, {0x6B, '+', '+'}, {0x6D, '-', '-'}, {0x6E, '.', '.'}, {0x6F, '/', '/'}};
        for (auto& o : oem) if (o.vk == vk) ch = shift ? o.s : o.n;
    }
    if (ctrl && ch >= 'a' && ch <= 'z') ch -= 96;
    if (!ch) { ret(c, 5, 0); return; }
    if (out) wr16(out, (uint16_t)ch);
    ret(c, 5, 1);
}
// CharNextExA (code page, string, flags): single-byte text, the next character
static void CharNextExA(KCpu* c) { uint32_t p = A(1); ret(c, 3, rd8(p) ? p + 1 : p); }

// msvcrt _getdrives (cdecl): drive C: only
void getdrives(KCpu* c) { ret_cdecl(c, 4); }

// ------------------------------------------------------------------ D3DX maths
using M = float[16];
void put_m(uint32_t at, const float* m) {
    memcpy(hptr(at), m, 64);
    static bool lg = kiln_switch("KILN_MSLOG") != nullptr;
    static int n = 0;
    if (lg) for (int i = 0; i < 16; ++i) if (m[i] != m[i] && n++ < 10) { log("D3DX maths wrote NaN to %08X (element %d)", at, i); dump_guest_ring(); break; }
}
void get_m(uint32_t at, float* m) { memcpy(m, hptr(at), 64); }
float rdf(uint32_t at) { float f; memcpy(&f, hptr(at), 4); return f; }
void mul(const float* a, const float* b, float* o) {
    float t[16];
    for (int r = 0; r < 4; ++r)
        for (int k = 0; k < 4; ++k) { float s = 0; for (int i = 0; i < 4; ++i) s += a[r * 4 + i] * b[i * 4 + k]; t[r * 4 + k] = s; }
    memcpy(o, t, 64);
}
void ident(float* m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
void quat_matrix(const float* q, float* m) {   // (x, y, z, w)
    float x = q[0], y = q[1], z = q[2], w = q[3];
    ident(m);
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y + z * w); m[2] = 2 * (x * z - y * w);
    m[4] = 2 * (x * y - z * w); m[5] = 1 - 2 * (x * x + z * z); m[6] = 2 * (y * z + x * w);
    m[8] = 2 * (x * z + y * w); m[9] = 2 * (y * z - x * w); m[10] = 1 - 2 * (x * x + y * y);
}
void translation(float* m, float x, float y, float z) { ident(m); m[12] = x; m[13] = y; m[14] = z; }

void D3DXMatrixScaling(KCpu* c) {
    float m[16]; ident(m); m[0] = argf(c, 1); m[5] = argf(c, 2); m[10] = argf(c, 3);
    put_m(A(0), m); ret(c, 4, A(0));
}
void D3DXMatrixRotationZ(KCpu* c) {
    float a = argf(c, 1), s = sinf(a), co = cosf(a), m[16]; ident(m);
    m[0] = co; m[1] = s; m[4] = -s; m[5] = co;
    put_m(A(0), m); ret(c, 2, A(0));
}
// (D3DX 8's share of these: GameMaker 8's runner)
void D3DXMatrixTranslation(KCpu* c) {
    float m[16]; translation(m, argf(c, 1), argf(c, 2), argf(c, 3));
    put_m(A(0), m); ret(c, 4, A(0));
}
void D3DXMatrixRotationX(KCpu* c) {
    float a = argf(c, 1), s = sinf(a), co = cosf(a), m[16]; ident(m);
    m[5] = co; m[6] = s; m[9] = -s; m[10] = co;
    put_m(A(0), m); ret(c, 2, A(0));
}
void D3DXMatrixRotationY(KCpu* c) {
    float a = argf(c, 1), s = sinf(a), co = cosf(a), m[16]; ident(m);
    m[0] = co; m[2] = -s; m[8] = s; m[10] = co;
    put_m(A(0), m); ret(c, 2, A(0));
}
void D3DXMatrixRotationAxis(KCpu* c) {   // (out, axis, angle)
    float v[3]; memcpy(v, KMEM + A(1), 12);
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0) { v[0] /= l; v[1] /= l; v[2] /= l; }
    float a = argf(c, 2), s = sinf(a), co = cosf(a), t = 1 - co, m[16]; ident(m);
    m[0] = t * v[0] * v[0] + co;        m[1] = t * v[0] * v[1] + s * v[2]; m[2] = t * v[0] * v[2] - s * v[1];
    m[4] = t * v[0] * v[1] - s * v[2];  m[5] = t * v[1] * v[1] + co;       m[6] = t * v[1] * v[2] + s * v[0];
    m[8] = t * v[0] * v[2] + s * v[1];  m[9] = t * v[1] * v[2] - s * v[0]; m[10] = t * v[2] * v[2] + co;
    put_m(A(0), m); ret(c, 3, A(0));
}
void D3DXMatrixPerspectiveLH(KCpu* c) {   // (out, width, height, near, far)
    float w = argf(c, 1), h = argf(c, 2), zn = argf(c, 3), zf = argf(c, 4), m[16] = {};
    m[0] = 2 * zn / w; m[5] = 2 * zn / h; m[10] = zf / (zf - zn); m[11] = 1; m[14] = zn * zf / (zn - zf);
    put_m(A(0), m); ret(c, 5, A(0));
}
// (device, width*, height*, mip levels*, usage, format*, pool): what's asked for is what a texture can be here
void D3DXCheckTextureRequirements(KCpu* c) { ret(c, 7, 0); }
void D3DXGetErrorStringA(KCpu* c) {   // (result, buffer, size)
    if (A(1) && A(2) >= 20) { char b[24]; snprintf(b, sizeof b, "error %08X", A(0)); gputs(A(1), b); }
    else if (A(1) && A(2)) wr8(A(1), 0);
    ret(c, 3, 0);
}
void D3DXMatrixTranspose(KCpu* c) {
    float a[16], o[16]; get_m(A(1), a);
    for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) o[k * 4 + r] = a[r * 4 + k];
    put_m(A(0), o); ret(c, 2, A(0));
}
void D3DXMatrixMultiplyTranspose(KCpu* c) {
    float a[16], b[16], t[16], o[16]; get_m(A(1), a); get_m(A(2), b);
    mul(a, b, t);
    for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) o[k * 4 + r] = t[r * 4 + k];
    put_m(A(0), o); ret(c, 3, A(0));
}
void D3DXMatrixRotationQuaternion(KCpu* c) {
    float q[4], m[16]; memcpy(q, hptr(A(1)), 16);
    quat_matrix(q, m);
    put_m(A(0), m); ret(c, 2, A(0));
}
void D3DXMatrixPerspectiveFovRH(KCpu* c) {
    float fovy = argf(c, 1), aspect = argf(c, 2), zn = argf(c, 3), zf = argf(c, 4);
    float ys = 1.0f / tanf(fovy / 2), xs = ys / aspect;
    float m[16] = {xs, 0, 0, 0, 0, ys, 0, 0, 0, 0, zf / (zn - zf), -1, 0, 0, zn * zf / (zn - zf), 0};
    put_m(A(0), m); ret(c, 5, A(0));
}
void D3DXMatrixPerspectiveOffCenterRH(KCpu* c) {
    float l = argf(c, 1), r = argf(c, 2), b = argf(c, 3), t = argf(c, 4), zn = argf(c, 5), zf = argf(c, 6);
    float m[16] = {2 * zn / (r - l), 0, 0, 0, 0, 2 * zn / (t - b), 0, 0,
                   (l + r) / (r - l), (t + b) / (t - b), zf / (zn - zf), -1, 0, 0, zn * zf / (zn - zf), 0};
    put_m(A(0), m); ret(c, 7, A(0));
}
void D3DXMatrixOrthoOffCenterRH(KCpu* c) {
    float l = argf(c, 1), r = argf(c, 2), b = argf(c, 3), t = argf(c, 4), zn = argf(c, 5), zf = argf(c, 6);
    float m[16] = {2 / (r - l), 0, 0, 0, 0, 2 / (t - b), 0, 0, 0, 0, 1 / (zn - zf), 0,
                   (l + r) / (l - r), (t + b) / (b - t), zn / (zn - zf), 1};
    put_m(A(0), m); ret(c, 7, A(0));
}
void D3DXVec3Transform(KCpu* c) {   // (out vec4, vec3, matrix)
    float v[3], m[16], o[4]; memcpy(v, hptr(A(1)), 12); get_m(A(2), m);
    for (int k = 0; k < 4; ++k) o[k] = v[0] * m[k] + v[1] * m[4 + k] + v[2] * m[8 + k] + m[12 + k];
    memcpy(hptr(A(0)), o, 16); ret(c, 3, A(0));
}
// out = (Msc)^-1 (Msr)^-1 Ms Msr Msc (Mrc)^-1 Mr Mrc Mt, with the parts that are null left out
void D3DXMatrixTransformation(KCpu* c) {   // (out, scaling centre, scaling rotation, scaling, rotation centre, rotation, translation)
    float o[16], t[16];
    ident(o);
    float sc[3] = {0, 0, 0}, rc[3] = {0, 0, 0};
    if (A(1)) memcpy(sc, hptr(A(1)), 12);
    if (A(4)) memcpy(rc, hptr(A(4)), 12);
    translation(t, -sc[0], -sc[1], -sc[2]); mul(o, t, o);
    float sr[16], srt[16];
    if (A(2)) {
        float q[4]; memcpy(q, hptr(A(2)), 16);
        quat_matrix(q, sr);
        for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) srt[k * 4 + r] = sr[r * 4 + k];   // inverse of a rotation
        mul(o, srt, o);
    }
    if (A(3)) { float s[3]; memcpy(s, hptr(A(3)), 12); ident(t); t[0] = s[0]; t[5] = s[1]; t[10] = s[2]; mul(o, t, o); }
    if (A(2)) mul(o, sr, o);
    translation(t, sc[0] - rc[0], sc[1] - rc[1], sc[2] - rc[2]); mul(o, t, o);
    if (A(5)) { float q[4], r[16]; memcpy(q, hptr(A(5)), 16); quat_matrix(q, r); mul(o, r, o); }
    float tr[3] = {0, 0, 0};
    if (A(6)) memcpy(tr, hptr(A(6)), 12);
    translation(t, rc[0] + tr[0], rc[1] + tr[1], rc[2] + tr[2]); mul(o, t, o);
    put_m(A(0), o);
    ret(c, 7, A(0));
}
// the same in 2D: rotations are angles about z, vectors have x and y
void D3DXMatrixTransformation2D(KCpu* c) {   // (out, scaling centre, scaling rotation, scaling, rotation centre, rotation, translation)
    float o[16], t[16];
    ident(o);
    float sc[2] = {0, 0}, rc[2] = {0, 0};
    if (A(1)) memcpy(sc, hptr(A(1)), 8);
    if (A(4)) memcpy(rc, hptr(A(4)), 8);
    auto rotz = [](float a, float* m) { ident(m); m[0] = cosf(a); m[1] = sinf(a); m[4] = -sinf(a); m[5] = cosf(a); };
    float sra = argf(c, 2), ra = argf(c, 5);
    translation(t, -sc[0], -sc[1], 0); mul(o, t, o);
    rotz(-sra, t); mul(o, t, o);
    if (A(3)) { float s[2]; memcpy(s, hptr(A(3)), 8); ident(t); t[0] = s[0]; t[5] = s[1]; mul(o, t, o); }
    rotz(sra, t); mul(o, t, o);
    translation(t, sc[0] - rc[0], sc[1] - rc[1], 0); mul(o, t, o);
    rotz(ra, t); mul(o, t, o);
    float tr[2] = {0, 0};
    if (A(6)) memcpy(tr, hptr(A(6)), 8);
    translation(t, rc[0] + tr[0], rc[1] + tr[1], 0); mul(o, t, o);
    put_m(A(0), o);
    ret(c, 7, A(0));
}
// (D3DVERTEXELEMENT9 list, stream): the size of the stream's vertex
void D3DXGetDeclVertexSize(KCpu* c) {
    static const uint8_t sizes[] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 4, 8};
    uint32_t size = 0;
    for (uint32_t e = A(0); e && rd16(e) != 0xFF; e += 8) {
        if (rd16(e) != A(1)) continue;
        uint32_t type = rd8(e + 4);
        if (type < sizeof sizes) size = std::max<uint32_t>(size, rd16(e + 2) + sizes[type]);
    }
    ret(c, 2, size);
}

// ------------------------------------------------------------------ ID3DXMatrixStack
// A stack of matrices; operations change the top one, either after it (M) or before it ("Local"). GetTop returns
// a pointer the game reads, so the top is kept in guest memory too.
const char* g_msop = "";
uint32_t g_msargs[4];
struct MatStack { std::vector<std::array<float, 16>> st; uint32_t top = 0; };
MatStack* ms(KCpu* c) { for (int k = 0; k < 4; ++k) g_msargs[k] = A(k + 1); return (MatStack*)com_host(A(0)); }
void ms_sync(MatStack* m) {
    put_m(m->top, m->st.back().data());
    static bool lg = kiln_switch("KILN_MSLOG") != nullptr;   // debug: matrix stack changes that leave NaN
    if (lg) {
        const float* t = m->st.back().data();
        static int n = 0;
        for (int i = 0; i < 16; ++i) if (t[i] != t[i] && n++ < 20) {
            log("matrix stack %08X: NaN after %s(%08X %08X %08X %08X):", m->top, g_msop, g_msargs[0], g_msargs[1], g_msargs[2], g_msargs[3]); log("   %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", m->top, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9], t[10], t[11], t[12], t[13], t[14], t[15]);
            if (g_msargs[0] > 0x10000) {
                float a[16]; get_m(g_msargs[0], a);
                log("  input: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
            }
            dump_guest_ring();
            break;
        }
    }
}
void ms_apply(KCpu* c, const float* r, bool local, int nargs) {   // top = top*r, or r*top for the Local forms
    MatStack* m = ms(c);
    float* t = m->st.back().data();
    if (local) mul(r, t, t); else mul(t, r, t);
    ms_sync(m);
    ret(c, nargs, 0);
}
void axis_matrix(float* m, float x, float y, float z, float a) {
    float l = sqrtf(x * x + y * y + z * z);
    if (l > 0) { x /= l; y /= l; z /= l; }
    float s = sinf(a), co = cosf(a), t = 1 - co;
    ident(m);
    m[0] = t * x * x + co; m[1] = t * x * y + s * z; m[2] = t * x * z - s * y;
    m[4] = t * x * y - s * z; m[5] = t * y * y + co; m[6] = t * y * z + s * x;
    m[8] = t * x * z + s * y; m[9] = t * y * z - s * x; m[10] = t * z * z + co;
}
void ypr_matrix(float* m, float yaw, float pitch, float roll) {   // roll (z), then pitch (x), then yaw (y)
    float rz[16], rx[16], ry[16];
    ident(rz); ident(rx); ident(ry);
    rz[0] = cosf(roll); rz[1] = sinf(roll); rz[4] = -sinf(roll); rz[5] = cosf(roll);
    rx[5] = cosf(pitch); rx[6] = sinf(pitch); rx[9] = -sinf(pitch); rx[10] = cosf(pitch);
    ry[0] = cosf(yaw); ry[2] = -sinf(yaw); ry[8] = sinf(yaw); ry[10] = cosf(yaw);
    mul(rz, rx, m); mul(m, ry, m);
}
void MS_QueryInterface(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, 0x80004002u); }
void MS_Pop(KCpu* c) { g_msop = "Pop"; ms(c); MatStack* m = ms(c); if (m->st.size() > 1) m->st.pop_back(); ms_sync(m); ret(c, 1, 0); }
void MS_Push(KCpu* c) { g_msop = "Push"; ms(c); MatStack* m = ms(c); m->st.push_back(m->st.back()); ret(c, 1, 0); }
void MS_LoadIdentity(KCpu* c) { g_msop = "LoadIdentity"; ms(c); MatStack* m = ms(c); ident(m->st.back().data()); ms_sync(m); ret(c, 1, 0); }
void MS_LoadMatrix(KCpu* c) { g_msop = "LoadMatrix"; ms(c); MatStack* m = ms(c); get_m(A(1), m->st.back().data()); ms_sync(m); ret(c, 2, 0); }
void MS_MultMatrix(KCpu* c) { g_msop = "MultMatrix"; ms(c); float r[16]; get_m(A(1), r); ms_apply(c, r, false, 2); }
void MS_MultMatrixLocal(KCpu* c) { g_msop = "MultMatrixLocal"; ms(c); float r[16]; get_m(A(1), r); ms_apply(c, r, true, 2); }
void MS_RotateAxis(KCpu* c) { g_msop = "RotateAxis"; ms(c); float r[16]; axis_matrix(r, rdf(A(1)), rdf(A(1) + 4), rdf(A(1) + 8), argf(c, 2)); ms_apply(c, r, false, 3); }
void MS_RotateAxisLocal(KCpu* c) { g_msop = "RotateAxisLocal"; ms(c); float r[16]; axis_matrix(r, rdf(A(1)), rdf(A(1) + 4), rdf(A(1) + 8), argf(c, 2)); ms_apply(c, r, true, 3); }
void MS_RotateYPR(KCpu* c) { g_msop = "RotateYPR"; ms(c); float r[16]; ypr_matrix(r, argf(c, 1), argf(c, 2), argf(c, 3)); ms_apply(c, r, false, 4); }
void MS_RotateYPRLocal(KCpu* c) { g_msop = "RotateYPRLocal"; ms(c); float r[16]; ypr_matrix(r, argf(c, 1), argf(c, 2), argf(c, 3)); ms_apply(c, r, true, 4); }
void MS_Scale(KCpu* c) { g_msop = "Scale"; ms(c); float r[16]; ident(r); r[0] = argf(c, 1); r[5] = argf(c, 2); r[10] = argf(c, 3); ms_apply(c, r, false, 4); }
void MS_ScaleLocal(KCpu* c) { g_msop = "ScaleLocal"; ms(c); float r[16]; ident(r); r[0] = argf(c, 1); r[5] = argf(c, 2); r[10] = argf(c, 3); ms_apply(c, r, true, 4); }
void MS_Translate(KCpu* c) { g_msop = "Translate"; ms(c); float r[16]; translation(r, argf(c, 1), argf(c, 2), argf(c, 3)); ms_apply(c, r, false, 4); }
void MS_TranslateLocal(KCpu* c) { g_msop = "TranslateLocal"; ms(c); float r[16]; translation(r, argf(c, 1), argf(c, 2), argf(c, 3)); ms_apply(c, r, true, 4); }
void MS_GetTop(KCpu* c) { ret(c, 1, ms(c)->top); }
ComClass g_matstack = {"ID3DXMatrixStack", {
    {"QueryInterface", 3, MS_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
    {"Pop", 1, MS_Pop}, {"Push", 1, MS_Push}, {"LoadIdentity", 1, MS_LoadIdentity}, {"LoadMatrix", 2, MS_LoadMatrix},
    {"MultMatrix", 2, MS_MultMatrix}, {"MultMatrixLocal", 2, MS_MultMatrixLocal},
    {"RotateAxis", 3, MS_RotateAxis}, {"RotateAxisLocal", 3, MS_RotateAxisLocal},
    {"RotateYawPitchRoll", 4, MS_RotateYPR}, {"RotateYawPitchRollLocal", 4, MS_RotateYPRLocal},
    {"Scale", 4, MS_Scale}, {"ScaleLocal", 4, MS_ScaleLocal}, {"Translate", 4, MS_Translate},
    {"TranslateLocal", 4, MS_TranslateLocal}, {"GetTop", 1, MS_GetTop},
}};
// D3DXCreateMatrixStack (flags, out): one identity matrix on it
void D3DXCreateMatrixStack(KCpu* c) {
    if (!A(1)) { ret(c, 2, 0x8876086Cu); return; }
    MatStack* m = new MatStack;
    m->st.emplace_back();
    ident(m->st.back().data());
    m->top = galloc(64);
    ms_sync(m);
    wr32(A(1), com_new(g_matstack, m));
    ret(c, 2, 0);
}

// ------------------------------------------------------------------ DirectDraw (device list and video memory only)
// The Witcher lists the display devices and asks DirectDraw how much video memory there is before it starts
// Direct3D 9, and stops (with a C runtime error) if the list is empty. One device and a memory figure is all.
constexpr uint32_t kVidMem = 1024u << 20;   // what the game is told it has (it picks its texture budget from this)

void DD_QueryInterface(KCpu* c) { if (A(2)) wr32(A(2), 0); ret(c, 3, 0x80004002u); }
void DD_ok(KCpu* c) { ret(c, 3, 0); }   // SetCooperativeLevel (this, hwnd, flags)
// GetAvailableVidMem (this, caps, total, free)
void DD_GetAvailableVidMem(KCpu* c) {
    if (A(2)) wr32(A(2), kVidMem);
    if (A(3)) wr32(A(3), kVidMem - (64u << 20));
    ret(c, 4, 0);
}
// GetDeviceIdentifier (this, DDDEVICEIDENTIFIER2*, flags): driver and description strings, the rest zero
void DD_GetDeviceIdentifier(KCpu* c) {
    if (A(1)) {
        for (uint32_t k = 0; k < 1072; k += 4) wr32(A(1) + k, 0);
        gputs(A(1), "pocketkiln.dll");
        gputs(A(1) + 512, "PocketKiln Graphics");
    }
    ret(c, 3, 0);
}
ComClass g_dd7 = {"IDirectDraw7", {
    {"QueryInterface", 3, DD_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
    {"Compact", 1, nullptr}, {"CreateClipper", 4, nullptr, 0x80004001u}, {"CreatePalette", 5, nullptr, 0x80004001u},
    {"CreateSurface", 4, nullptr, 0x80004001u}, {"DuplicateSurface", 3, nullptr, 0x80004001u},
    {"EnumDisplayModes", 5, nullptr}, {"EnumSurfaces", 5, nullptr}, {"FlipToGDISurface", 1, nullptr},
    {"GetCaps", 3, nullptr, 0x80004001u}, {"GetDisplayMode", 2, nullptr, 0x80004001u}, {"GetFourCCCodes", 3, nullptr, 0x80004001u},
    {"GetGDISurface", 2, nullptr, 0x80004001u}, {"GetMonitorFrequency", 2, nullptr, 0x80004001u},
    {"GetScanLine", 2, nullptr, 0x80004001u}, {"GetVerticalBlankStatus", 2, nullptr, 0x80004001u}, {"Initialize", 2, nullptr},
    {"RestoreDisplayMode", 1, nullptr}, {"SetCooperativeLevel", 3, DD_ok}, {"SetDisplayMode", 6, nullptr},
    {"WaitForVerticalBlank", 3, nullptr}, {"GetAvailableVidMem", 4, DD_GetAvailableVidMem},
    {"GetSurfaceFromDC", 3, nullptr, 0x80004001u}, {"RestoreAllSurfaces", 1, nullptr}, {"TestCooperativeLevel", 1, nullptr},
    {"GetDeviceIdentifier", 3, DD_GetDeviceIdentifier}, {"StartModeTest", 4, nullptr, 0x80004001u},
    {"EvaluateMode", 3, nullptr, 0x80004001u},
}};
// DirectDrawCreateEx (guid, out, iid, outer)
void DirectDrawCreateEx(KCpu* c) {
    if (!A(1)) { ret(c, 4, 0x80070057u); return; }
    wr32(A(1), com_new(g_dd7, nullptr));
    ret(c, 4, 0);
}
// DirectDrawEnumerateExA (callback, context, flags): the one primary display (no GUID), callback(guid, desc,
// name, context, monitor)
void DirectDrawEnumerateExA(KCpu* c) {
    if (A(0)) {
        uint32_t desc = galloc(32), name = galloc(16);
        gputs(desc, "Primary Display Driver");
        gputs(name, "display");
        call_guest(c, A(0), {0, desc, name, A(1), 0});
        gfree(desc); gfree(name);
    }
    ret(c, 3, 0);
}
void DirectDrawEnumerateA(KCpu* c) {   // (callback, context): callback(guid, desc, name, context)
    if (A(0)) {
        uint32_t desc = galloc(32), name = galloc(16);
        gputs(desc, "Primary Display Driver");
        gputs(name, "display");
        call_guest(c, A(0), {0, desc, name, A(1)});
        gfree(desc); gfree(name);
    }
    ret(c, 2, 0);
}

} // namespace

// VkKeyScanA: the virtual key (low byte) and shift state (high byte) that type a character
static void VkKeyScanA(KCpu* c) {
    int ch = (int)(A(0) & 0xff);
    uint32_t r = 0xFFFFu;
    if (ch >= 'a' && ch <= 'z') r = (uint32_t)(ch - 32);
    else if (ch >= 'A' && ch <= 'Z') r = 0x100u | (uint32_t)ch;
    else if (ch >= '0' && ch <= '9') r = (uint32_t)ch;
    else if (ch == ' ') r = 0x20;
    else if (ch == '\r') r = 0x0D;
    else if (ch == '\t') r = 0x09;
    else if (ch == 8) r = 0x08;
    else if (ch == 27) r = 0x1B;
    else {
        static const struct { char ch; uint8_t vk; bool shift; } t[] = {
            {'+', 0xBB, true}, {'=', 0xBB, false}, {'-', 0xBD, false}, {'_', 0xBD, true}, {',', 0xBC, false}, {'<', 0xBC, true},
            {'.', 0xBE, false}, {'>', 0xBE, true}, {'/', 0xBF, false}, {'?', 0xBF, true}, {';', 0xBA, false}, {':', 0xBA, true},
            {'\'', 0xDE, false}, {'"', 0xDE, true}, {'[', 0xDB, false}, {'{', 0xDB, true}, {']', 0xDD, false}, {'}', 0xDD, true},
            {'\\', 0xDC, false}, {'|', 0xDC, true}, {'`', 0xC0, false}, {'~', 0xC0, true}, {'!', '1', true}, {'@', '2', true},
            {'#', '3', true}, {'$', '4', true}, {'%', '5', true}, {'^', '6', true}, {'&', '7', true}, {'*', '8', true},
            {'(', '9', true}, {')', '0', true}};
        for (auto& e : t) if (e.ch == ch) { r = (e.shift ? 0x100u : 0u) | e.vk; break; }
    }
    ret(c, 1, r);
}
// GetKeyNameTextA: a key's name from the scan code in bits 16-23 of the key message's lParam (US layout)
static void GetKeyNameTextA(KCpu* c) {
    uint32_t sc = (A(0) >> 16) & 0xff, ext = (A(0) >> 24) & 1, buf = A(1);
    int size = (int)A(2);
    static const char* row[] = {nullptr, "Esc", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", "Backspace", "Tab",
        "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "[", "]", "Enter", "Ctrl", "A", "S", "D", "F", "G", "H", "J", "K",
        "L", ";", "'", "`", "Shift", "\\", "Z", "X", "C", "V", "B", "N", "M", ",", ".", "/", "Right Shift", "Num *", "Alt",
        "Space", "Caps Lock", "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "Pause", "Scroll Lock", "Num 7",
        "Num 8", "Num 9", "Num -", "Num 4", "Num 5", "Num 6", "Num +", "Num 1", "Num 2", "Num 3", "Num 0", "Num Del"};
    std::string n;
    if (ext) {
        switch (sc) {
        case 0x1C: n = "Num Enter"; break; case 0x1D: n = "Right Ctrl"; break; case 0x35: n = "Num /"; break;
        case 0x38: n = "Right Alt"; break; case 0x47: n = "Home"; break; case 0x48: n = "Up"; break; case 0x49: n = "Page Up"; break;
        case 0x4B: n = "Left"; break; case 0x4D: n = "Right"; break; case 0x4F: n = "End"; break; case 0x50: n = "Down"; break;
        case 0x51: n = "Page Down"; break; case 0x52: n = "Insert"; break; case 0x53: n = "Delete"; break;
        }
    } else if (sc == 0x57) n = "F11";
    else if (sc == 0x58) n = "F12";
    else if (sc < sizeof row / sizeof row[0] && row[sc]) n = row[sc];
    if (!buf || size <= 0) { ret(c, 3, 0); return; }
    if ((int)n.size() >= size) n.resize((size_t)size - 1);
    for (size_t i = 0; i < n.size(); ++i) wr8(buf + (uint32_t)i, (uint8_t)n[i]);
    wr8(buf + (uint32_t)n.size(), 0);
    ret(c, 3, (uint32_t)n.size());
}
static void CharLowerBuffA(KCpu* c) {
    uint32_t p = A(0), n = A(1);
    for (uint32_t i = 0; i < n; ++i) { uint8_t ch = rd8(p + i); if (ch >= 'A' && ch <= 'Z') wr8(p + i, (uint8_t)(ch + 32)); }
    ret(c, 2, n);
}

void register_more() {
    reg_import("user32.dll", "VkKeyScanA", VkKeyScanA);
    reg_import("user32.dll", "GetKeyNameTextA", GetKeyNameTextA);
    reg_import("user32.dll", "CharLowerBuffA", CharLowerBuffA);
    reg_import("d3dx9_43.dll", "D3DXCreateMatrixStack", D3DXCreateMatrixStack);
    reg_import("ddraw.dll", "DirectDrawCreateEx", DirectDrawCreateEx);
    reg_import("ddraw.dll", "DirectDrawEnumerateExA", DirectDrawEnumerateExA);
    reg_import("ddraw.dll", "DirectDrawEnumerateA", DirectDrawEnumerateA);
    reg_import("kernel32.dll", "lstrlenW", lstrlenW);
    reg_import("kernel32.dll", "lstrcpyW", lstrcpyW);
    reg_import("kernel32.dll", "ExpandEnvironmentStringsW", ExpandEnvironmentStringsW);
    reg_import("kernel32.dll", "GetLongPathNameW", copy_path_w);
    reg_import("kernel32.dll", "GetShortPathNameW", copy_path_w);
    reg_import("kernel32.dll", "GetTempPathW", GetTempPathW);
    reg_import("kernel32.dll", "GlobalMemoryStatusEx", GlobalMemoryStatusEx);
    reg_import("kernel32.dll", "GetFileTime", GetFileTime);
    reg_import("kernel32.dll", "FileTimeToDosDateTime", FileTimeToDosDateTime);
    reg_import("kernel32.dll", "LocalSize", LocalSize);
    reg_import("kernel32.dll", "OpenMutexA", OpenMutexA);
    reg_import("kernel32.dll", "FatalAppExitA", FatalAppExitA);
    reg_import("shell32.dll", "SHGetFolderPathW", SHGetFolderPathW);
    reg_import("shell32.dll", "SHGetFolderPathAndSubDirW", SHGetFolderPathAndSubDirW);
    reg_import("shlwapi.dll", "PathFileExistsW", PathFileExistsW);
    reg_import("user32.dll", "EqualRect", EqualRect);
    reg_import("user32.dll", "IntersectRect", IntersectRect);
    reg_import("user32.dll", "OffsetRect", OffsetRect);
    reg_import("user32.dll", "GetDoubleClickTime", GetDoubleClickTime);
    reg_import("user32.dll", "EnumDisplaySettingsA", EnumDisplaySettingsA);
    reg_import("gdi32.dll", "GetClipBox", GetClipBox);
    reg_import("user32.dll", "EnumDisplaySettingsW", EnumDisplaySettingsW);
    reg_import("user32.dll", "EnumDisplaySettingsExW", EnumDisplaySettingsExW);
    reg_import("user32.dll", "GetMonitorInfoW", GetMonitorInfoAny);
    reg_import("user32.dll", "GetMonitorInfoA", GetMonitorInfoAny);
    // what a GameMaker: Studio runner imports and does without here: (name, arguments, value)
    static const struct { const char* d; const char* n; int a; uint32_t v; } gm_stubs[] = {
        {"comctl32.dll", "InitCommonControlsEx", 1, 1}, {"kernel32.dll", "GetConsoleWindow", 0, 0},
        {"kernel32.dll", "RtlCaptureStackBackTrace", 4, 0}, {"user32.dll", "GetRawInputDeviceInfoA", 4, 0xFFFFFFFFu},
        {"user32.dll", "ChangeDisplaySettingsW", 2, 0},
        {"user32.dll", "EnumDisplayDevicesA", 4, 0}, {"user32.dll", "IsDialogMessageW", 2, 0}, {"user32.dll", "LoadImageW", 6, 0x20003},
        {"user32.dll", "GetDlgItemTextW", 4, 0}, {"user32.dll", "SetDlgItemTextW", 3, 1}, {"user32.dll", "CallNextHookEx", 4, 0},
        {"comdlg32.dll", "GetSaveFileNameW", 1, 0}, {"comdlg32.dll", "GetOpenFileNameW", 1, 0},
        {"winmm.dll", "mciSendStringA", 4, 277 /* MCIERR_INTERNAL */}, {"ws2_32.dll", "WSAAddressToStringA", 5, 0xFFFFFFFFu},
        {"d3dx9_43.dll", "D3DXCreateTextureFromFileW", 3, 0x80004005u},
        {"dwmapi.dll", "DwmEnableMMCSS", 1, 0}, {"dwmapi.dll", "DwmFlush", 0, 0}, {"dwmapi.dll", "DwmIsCompositionEnabled", 1, 0x80004005u},
        {"dwmapi.dll", "DwmGetCompositionTimingInfo", 2, 0x80004005u},
        // no internet: every request fails at once
        {"wininet.dll", "InternetOpenA", 5, 0}, {"wininet.dll", "HttpEndRequestW", 4, 0}, {"wininet.dll", "InternetWriteFile", 4, 0},
        {"wininet.dll", "HttpQueryInfoA", 5, 0}, {"wininet.dll", "InternetReadFile", 4, 0}, {"wininet.dll", "InternetCloseHandle", 1, 1},
        {"wininet.dll", "InternetCrackUrlA", 4, 0}, {"wininet.dll", "InternetCanonicalizeUrlA", 4, 0},
        {"wininet.dll", "HttpSendRequestA", 5, 0}, {"wininet.dll", "InternetGetConnectedState", 2, 0},
        {"wininet.dll", "InternetConnectA", 8, 0}, {"wininet.dll", "HttpOpenRequestA", 8, 0},
    };
    for (auto& g : gm_stubs) reg_import_stub(g.d, g.n, g.a, g.v);
    reg_import("msvcrt.dll", "_getdrives", getdrives);
    reg_import("msvcrt.dll", "_stat", crt_stat);
    reg_import("user32.dll", "ToAscii", ToAscii);
    reg_import("user32.dll", "CharNextExA", CharNextExA);
    reg_import_stub("ole32.dll", "PropVariantClear", 1, 0);
    reg_import_stub("iphlpapi.dll", "IcmpCreateFile", 0, 0xFFFFFFFFu);   // no network: no ICMP handle
    reg_import_stub("iphlpapi.dll", "IcmpSendEcho", 8, 0);
    reg_data_import("msvcrt.dll", "_adjust_fdiv", 4);   // 0: no Pentium FDIV bug to work around
    for (const char* d : {"d3dx9_43.dll"}) {
        reg_import(d, "D3DXMatrixScaling", D3DXMatrixScaling);
        reg_import(d, "D3DXMatrixRotationZ", D3DXMatrixRotationZ);
        reg_import(d, "D3DXMatrixTranslation", D3DXMatrixTranslation);
        reg_import(d, "D3DXMatrixRotationX", D3DXMatrixRotationX);
        reg_import(d, "D3DXMatrixRotationY", D3DXMatrixRotationY);
        reg_import(d, "D3DXMatrixRotationAxis", D3DXMatrixRotationAxis);
        reg_import(d, "D3DXMatrixPerspectiveLH", D3DXMatrixPerspectiveLH);
        reg_import(d, "D3DXCheckTextureRequirements", D3DXCheckTextureRequirements);
        reg_import(d, "D3DXGetErrorStringA", D3DXGetErrorStringA);
        reg_import(d, "D3DXMatrixTranspose", D3DXMatrixTranspose);
        reg_import(d, "D3DXMatrixMultiplyTranspose", D3DXMatrixMultiplyTranspose);
        reg_import(d, "D3DXMatrixRotationQuaternion", D3DXMatrixRotationQuaternion);
        reg_import(d, "D3DXMatrixPerspectiveFovRH", D3DXMatrixPerspectiveFovRH);
        reg_import(d, "D3DXMatrixPerspectiveOffCenterRH", D3DXMatrixPerspectiveOffCenterRH);
        reg_import(d, "D3DXMatrixOrthoOffCenterRH", D3DXMatrixOrthoOffCenterRH);
        reg_import(d, "D3DXVec3Transform", D3DXVec3Transform);
        reg_import(d, "D3DXMatrixTransformation", D3DXMatrixTransformation);
        reg_import(d, "D3DXMatrixTransformation2D", D3DXMatrixTransformation2D);
        reg_import(d, "D3DXGetDeclVertexSize", D3DXGetDeclVertexSize);
    }

    struct S { const char* d; const char* n; int a; uint32_t v; };
    static const S stubs[] = {
        // kernel32: other processes, heaps and modules (crash reports, the launcher's checks)
        {"kernel32.dll", "IsDBCSLeadByte", 1, 0}, {"kernel32.dll", "HeapLock", 1, 1}, {"kernel32.dll", "HeapUnlock", 1, 1},
        {"kernel32.dll", "GetProcessHeaps", 2, 0}, {"kernel32.dll", "GetProcessId", 1, 1000}, {"kernel32.dll", "OpenProcess", 3, 0},
        {"kernel32.dll", "ReadProcessMemory", 5, 0}, {"kernel32.dll", "VirtualAllocEx", 5, 0}, {"kernel32.dll", "VirtualFreeEx", 4, 0},
        {"kernel32.dll", "VirtualQueryEx", 4, 0}, {"kernel32.dll", "CreateToolhelp32Snapshot", 2, 0xFFFFFFFFu},
        {"kernel32.dll", "Module32First", 2, 0}, {"kernel32.dll", "Module32Next", 2, 0},
        {"kernel32.dll", "CreateFileMappingW", 6, 0}, {"kernel32.dll", "WritePrivateProfileStringW", 4, 1},
        {"psapi.dll", "GetModuleBaseNameA", 4, 0},
        // version information of files: none
        {"version.dll", "GetFileVersionInfoSizeW", 2, 0}, {"version.dll", "GetFileVersionInfoW", 4, 0}, {"version.dll", "VerQueryValueW", 4, 0},
        // advapi32
        {"advapi32.dll", "AdjustTokenPrivileges", 6, 1}, {"advapi32.dll", "LookupPrivilegeValueA", 3, 1},
        {"advapi32.dll", "RegEnumKeyExA", 8, 259 /* ERROR_NO_MORE_ITEMS */}, {"shlwapi.dll", "SHDeleteKeyA", 2, 2},
        // GDI regions and mapping modes (windows are drawn with Direct3D)
        {"gdi32.dll", "CreateRectRgn", 4, 0x50020}, {"gdi32.dll", "CreateRectRgnIndirect", 1, 0x50020}, {"gdi32.dll", "GdiFlush", 0, 1},
        {"gdi32.dll", "OffsetViewportOrgEx", 4, 1}, {"gdi32.dll", "SelectClipRgn", 2, 2}, {"gdi32.dll", "SetViewportExtEx", 4, 1},
        {"gdi32.dll", "SetViewportOrgEx", 4, 1}, {"gdi32.dll", "SetWindowExtEx", 4, 1}, {"gdi32.dll", "SetWindowOrgEx", 4, 1},
        // user32
        {"user32.dll", "InvertRect", 2, 1}, {"user32.dll", "IsClipboardFormatAvailable", 1, 0},
        {"user32.dll", "RedrawWindow", 4, 1}, {"user32.dll", "SetWindowRgn", 3, 1}, {"user32.dll", "SetWindowTextW", 2, 1},
        {"user32.dll", "WinHelpA", 4, 0},
        // the input method: none
        {"imm32.dll", "ImmIsIME", 1, 0}, {"imm32.dll", "ImmGetConversionStatus", 3, 0}, {"imm32.dll", "ImmSetConversionStatus", 3, 0},
        {"imm32.dll", "ImmGetOpenStatus", 1, 0}, {"imm32.dll", "ImmSetOpenStatus", 2, 0}, {"imm32.dll", "ImmNotifyIME", 4, 0},
        // crash reports (dbghelp): no symbols
        {"dbghelp.dll", "SymInitialize", 3, 1}, {"dbghelp.dll", "SymCleanup", 1, 1}, {"dbghelp.dll", "SymGetOptions", 0, 0},
        {"dbghelp.dll", "SymSetOptions", 1, 0}, {"dbghelp.dll", "SymSetContext", 3, 0}, {"dbghelp.dll", "SymEnumSymbols", 6, 0},
        {"dbghelp.dll", "SymFromAddr", 5, 0}, {"dbghelp.dll", "SymFunctionTableAccess", 2, 0}, {"dbghelp.dll", "SymGetModuleBase", 2, 0},
        {"dbghelp.dll", "SymGetLineFromAddr", 4, 0}, {"dbghelp.dll", "SymGetLineFromAddr64", 5, 0}, {"dbghelp.dll", "SymGetSymFromAddr", 4, 0},
        {"dbghelp.dll", "SymGetSymFromAddr64", 5, 0}, {"dbghelp.dll", "SymGetModuleInfo64", 4, 0}, {"dbghelp.dll", "SymLoadModule", 6, 0},
        {"dbghelp.dll", "SymLoadModule64", 7, 0}, {"dbghelp.dll", "SymUnloadModule64", 3, 0}, {"dbghelp.dll", "StackWalk", 9, 0},
        {"dbghelp.dll", "EnumerateLoadedModules64", 3, 0},
        // OLE automation (the editor's): not available
        {"ole32.dll", "CLSIDFromProgID", 2, 0x800401F3u}, {"ole32.dll", "CoLockObjectExternal", 3, 0}, {"ole32.dll", "CoRegisterClassObject", 5, 0x80004005u},
        {"ole32.dll", "CoRevokeClassObject", 1, 0}, {"ole32.dll", "CreateBindCtx", 2, 0x80004005u}, {"ole32.dll", "CreateOleAdviseHolder", 1, 0x80004005u},
        {"ole32.dll", "MkParseDisplayName", 4, 0x80004005u}, {"ole32.dll", "OleRegGetUserType", 3, 0x80004005u},
        {"ole32.dll", "ProgIDFromCLSID", 2, 0x80004005u}, {"ole32.dll", "StringFromIID", 2, 0x80004005u},
        {"oleaut32.dll", "#7", 1, 0}, {"oleaut32.dll", "#10", 2, 0x80004005u}, {"oleaut32.dll", "#11", 2, 0x80004005u},
        {"oleaut32.dll", "#12", 4, 0x80004005u}, {"oleaut32.dll", "#15", 3, 0}, {"oleaut32.dll", "#16", 1, 0},
        {"oleaut32.dll", "#17", 1, 0}, {"oleaut32.dll", "#23", 2, 0x80004005u}, {"oleaut32.dll", "#24", 1, 0},
        {"oleaut32.dll", "#25", 3, 0x80004005u}, {"oleaut32.dll", "#26", 3, 0x80004005u}, {"oleaut32.dll", "#29", 4, 0x80004005u},
        {"oleaut32.dll", "#35", 3, 0x800401E3u}, {"oleaut32.dll", "#162", 5, 0x80004005u}, {"oleaut32.dll", "#165", 3, 0},
        {"oleaut32.dll", "#183", 3, 0x80004005u}, {"oleaut32.dll", "#184", 2, 0}, {"oleaut32.dll", "#185", 3, 0},
        {"oleaut32.dll", "#186", 5, 0x80004005u}, {"oleaut32.dll", "#411", 3, 0},
        // asynchronous host lookups (WSAAsyncGetHostByName, WSACancelAsyncRequest), also through the old wsock32.dll
        {"ws2_32.dll", "#103", 5, 0}, {"ws2_32.dll", "#108", 1, 0}, {"wsock32.dll", "#103", 5, 0}, {"wsock32.dll", "#108", 1, 0},
        // Winsock 2 overlapped and event sockets (online play, which isn't here): they fail
        {"ws2_32.dll", "WSASocketA", 6, 0xFFFFFFFFu}, {"ws2_32.dll", "WSACreateEvent", 0, 0}, {"ws2_32.dll", "WSACloseEvent", 1, 1},
        {"ws2_32.dll", "WSAResetEvent", 1, 0}, {"ws2_32.dll", "WSAEventSelect", 3, 0xFFFFFFFFu},
        {"ws2_32.dll", "WSAWaitForMultipleEvents", 5, 0xFFFFFFFFu}, {"ws2_32.dll", "WSASendTo", 9, 0xFFFFFFFFu},
        {"ws2_32.dll", "WSARecvFrom", 9, 0xFFFFFFFFu}, {"ws2_32.dll", "WSAIoctl", 9, 0xFFFFFFFFu},
        {"ws2_32.dll", "WSAGetOverlappedResult", 5, 0}, {"ws2_32.dll", "#51", 3, 0},   // gethostbyaddr
        // PIX markers, the file dialog, debug-symbol types, memory locking and device control: nothing to do
        {"d3d9.dll", "D3DPERF_BeginEvent", 2, 0}, {"d3d9.dll", "D3DPERF_EndEvent", 0, 0}, {"d3d9.dll", "D3DPERF_SetMarker", 2, 0},
        {"comdlg32.dll", "GetOpenFileNameA", 1, 0}, {"dbghelp.dll", "SymGetTypeInfo", 6, 0},
        {"advapi32.dll", "RegEnumKeyA", 4, 259},   // ERROR_NO_MORE_ITEMS
        {"kernel32.dll", "IsBadStringPtrA", 2, 0}, {"kernel32.dll", "VirtualLock", 2, 1}, {"kernel32.dll", "DeviceIoControl", 8, 0},
        // dialog boxes aren't shown, so their items are empty
        {"user32.dll", "GetDlgItemTextA", 4, 0}, {"user32.dll", "SetDlgItemTextA", 3, 1}, {"user32.dll", "GetDlgItemInt", 4, 0},
        {"user32.dll", "SetDlgItemInt", 4, 1},
        // sound: one output device (playback goes through DirectSound), no recording devices
        {"winmm.dll", "waveOutGetNumDevs", 0, 1}, {"winmm.dll", "waveOutGetPosition", 3, 0}, {"winmm.dll", "waveInGetNumDevs", 0, 0},
        {"winmm.dll", "waveInGetDevCapsA", 3, 2}, {"winmm.dll", "mciGetErrorStringA", 3, 0},
        // D3DX: fonts, matrix stacks, preprocessing and saving pictures aren't here
        {"d3dx9_43.dll", "D3DXCreateFontIndirectA", 3, 0x80004005u}, 
        {"d3dx9_43.dll", "D3DXPreprocessShader", 6, 0x80004005u}, {"d3dx9_43.dll", "D3DXSaveSurfaceToFileInMemory", 5, 0x80004005u},
    };
    for (auto& s : stubs) reg_import_stub(s.d, s.n, s.a, s.v);
}

} // namespace krt
