// PocketKiln 64-bit runtime - more of Windows, as Unity's player and IL2CPP use it: the registry (where Unity keeps
// PlayerPrefs), known folders, the command line, COM and BSTR basics, random numbers, and stand-ins for Steam and for
// devices and services a phone doesn't have (they report "none" or fail, as they would on a PC without them).
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include <cstdio>
#include <map>
#include <mutex>
#include <random>
#include <sys/stat.h>
#include <unordered_map>

namespace k64 {

#define A(n) arg(c, n)
#define A32(n) ((uint64_t)(uint32_t)arg(c, n))
#define FN(name) static void name(K64* c)

static constexpr uint64_t S_OK = 0, E_FAIL = 0x80004005u, E_NOTIMPL = 0x80004001u;
static constexpr uint32_t ERROR_FILE_NOT_FOUND = 2, ERROR_INVALID_HANDLE = 6, ERROR_MORE_DATA = 234, ERROR_NOT_SUPPORTED = 50;

static std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }

// ================================================================ the registry
// Keys under HKEY_CURRENT_USER (and the other roots, which start empty) are kept in the save folder, in registry.txt:
// one value per line, "key<TAB>name<TAB>type<TAB>hex bytes". Key paths are compared without regard to case.
struct RegValue { uint32_t type = 0; std::vector<uint8_t> data; std::string name; };
static std::mutex g_reg_mu;
static std::map<std::string, std::map<std::string, RegValue>> g_reg;   // key (lowercase) -> name (lowercase) -> value
static std::map<std::string, bool> g_reg_keys;                         // keys that exist
static std::unordered_map<uint64_t, std::string> g_reg_handles;
static uint64_t g_reg_next = 0x7000;
static bool g_reg_loaded = false;
static std::string reg_file() { return g_proc.save_dir + "/registry.txt"; }
static void reg_load() {
    if (g_reg_loaded) return;
    g_reg_loaded = true;
    // settings the game starts with here until the player changes them (the config's "registry"): KILN_REGISTRY holds
    // "key<TAB>name<TAB>number" lines
    if (const char* e = std::getenv("KILN_REGISTRY")) {
        std::string all = e;
        for (size_t p = 0; p < all.size();) {
            size_t n = std::min(all.find('\n', p), all.size());
            std::string l = all.substr(p, n - p);
            p = n + 1;
            size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
            if (b == std::string::npos) continue;
            RegValue v;
            v.type = 4;      // REG_DWORD
            v.name = l.substr(a + 1, b - a - 1);
            uint32_t num = (uint32_t)std::strtol(l.c_str() + b + 1, nullptr, 10);
            for (int k = 0; k < 4; ++k) v.data.push_back((uint8_t)(num >> (8 * k)));
            const std::string key = lower(l.substr(0, a));
            g_reg_keys[key] = true;
            g_reg[key][lower(v.name)] = v;
        }
    }
    FILE* f = std::fopen(reg_file().c_str(), "r");
    if (!f) return;
    char line[1 << 16];
    while (std::fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1), d = b == std::string::npos ? b : l.find('\t', b + 1);
        if (d == std::string::npos) continue;
        std::string key = l.substr(0, a), name = l.substr(a + 1, b - a - 1), hex = l.substr(d + 1);
        RegValue v;
        v.type = (uint32_t)std::strtoul(l.substr(b + 1, d - b - 1).c_str(), nullptr, 10);
        v.name = name;
        for (size_t k = 0; k + 1 < hex.size(); k += 2) v.data.push_back((uint8_t)std::strtoul(hex.substr(k, 2).c_str(), nullptr, 16));
        g_reg[lower(key)][lower(name)] = v;
        g_reg_keys[lower(key)] = true;
    }
    std::fclose(f);
}
static void reg_save() {
    std::string tmp = reg_file() + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return;
    for (auto& [key, vals] : g_reg)
        for (auto& [n, v] : vals) {
            std::fprintf(f, "%s\t%s\t%u\t", key.c_str(), v.name.c_str(), v.type);
            for (uint8_t b : v.data) std::fprintf(f, "%02x", b);
            std::fprintf(f, "\n");
        }
    std::fclose(f);
    std::rename(tmp.c_str(), reg_file().c_str());
}
static std::string reg_root(uint64_t h) {
    switch ((uint32_t)h) {
    case 0x80000000u: return "hkcr";
    case 0x80000001u: return "hkcu";
    case 0x80000002u: return "hklm";
    case 0x80000003u: return "hku";
    }
    auto it = g_reg_handles.find(h);
    return it == g_reg_handles.end() ? std::string() : it->second;
}
static std::string reg_join(const std::string& base, const std::string& sub) {
    std::string s = lower(sub);
    for (auto& ch : s) if (ch == '/') ch = '\\';
    while (!s.empty() && s.back() == '\\') s.pop_back();
    while (!s.empty() && s[0] == '\\') s.erase(0, 1);
    return s.empty() ? base : base + "\\" + s;
}
static uint64_t reg_handle(const std::string& key) {
    uint64_t h = g_reg_next;
    g_reg_next += 4;
    g_reg_handles[h] = key;
    return h;
}
// opens [sub] under [root]; creates it (and its parents) if [create]. Returns 0 or an error code.
static uint32_t reg_open(uint64_t root, const std::string& sub, bool create, uint64_t out, uint64_t disposition) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    reg_load();
    std::string base = reg_root(root);
    if (base.empty()) return ERROR_INVALID_HANDLE;
    std::string key = reg_join(base, sub);
    bool exists = g_reg_keys.count(key) || key == base;
    if (!exists && !create) { if (out) w64(out, 0); return ERROR_FILE_NOT_FOUND; }
    if (!exists) {
        for (size_t p = key.find('\\'); p != std::string::npos; p = key.find('\\', p + 1)) g_reg_keys[key.substr(0, p)] = true;
        g_reg_keys[key] = true;
    }
    if (disposition) w32(disposition, exists ? 2 : 1);   // REG_OPENED_EXISTING_KEY / REG_CREATED_NEW_KEY
    if (out) w64(out, reg_handle(key));
    return 0;
}
FN(RegOpenKeyExW) { ret(c, reg_open(A(0), gwstr8(A(1)), false, A(4), 0)); }
FN(RegOpenKeyExA) { ret(c, reg_open(A(0), gstr(A(1)), false, A(4), 0)); }
FN(RegCreateKeyExW) { ret(c, reg_open(A(0), gwstr8(A(1)), true, A(7), A(8))); }
FN(RegCreateKeyW) { ret(c, reg_open(A(0), gwstr8(A(1)), true, A(2), 0)); }
FN(RegCloseKey) { std::lock_guard<std::mutex> lk(g_reg_mu); g_reg_handles.erase(A(0)); ret(c, 0); }
static uint32_t reg_set(uint64_t h, const std::string& name, uint32_t type, uint64_t data, uint32_t size) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    reg_load();
    std::string key = reg_root(h);
    if (key.empty()) return ERROR_INVALID_HANDLE;
    RegValue v;
    v.type = type;
    v.name = name;
    if (data && size) v.data.assign((const uint8_t*)(uintptr_t)data, (const uint8_t*)(uintptr_t)data + size);
    g_reg[key][lower(name)] = v;
    g_reg_keys[key] = true;
    reg_save();
    return 0;
}
FN(RegSetValueExW) { ret(c, reg_set(A(0), gwstr8(A(1)), (uint32_t)A(3), A(4), (uint32_t)A(5))); }
FN(RegSetValueExA) {
    // string values set through the A function are stored as they'd be read back through the W one
    uint32_t type = (uint32_t)A(3);
    if (type == 1 || type == 2) {
        std::string s((const char*)(uintptr_t)A(4), A32(5));
        while (!s.empty() && s.back() == 0) s.pop_back();
        std::u16string w = utf8_to_utf16(s);
        w.push_back(0);
        ret(c, reg_set(A(0), gstr(A(1)), type, (uint64_t)(uintptr_t)w.data(), (uint32_t)(w.size() * 2)));
        return;
    }
    ret(c, reg_set(A(0), gstr(A(1)), type, A(4), (uint32_t)A(5)));
}
static uint32_t reg_query(uint64_t h, const std::string& name, uint64_t type_out, uint64_t data, uint64_t size_ptr, bool ansi) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    reg_load();
    std::string key = reg_root(h);
    if (key.empty()) return ERROR_INVALID_HANDLE;
    auto k = g_reg.find(key);
    if (k == g_reg.end()) return ERROR_FILE_NOT_FOUND;
    auto it = k->second.find(lower(name));
    if (it == k->second.end()) return ERROR_FILE_NOT_FOUND;
    const RegValue& v = it->second;
    std::vector<uint8_t> bytes = v.data;
    if (ansi && (v.type == 1 || v.type == 2)) {
        std::u16string w((const char16_t*)bytes.data(), bytes.size() / 2);
        while (!w.empty() && w.back() == 0) w.pop_back();
        std::string s = utf16_to_utf8(w);
        bytes.assign(s.begin(), s.end());
        bytes.push_back(0);
    }
    if (type_out) w32(type_out, v.type);
    uint32_t cap = size_ptr ? m32(size_ptr) : 0;
    if (size_ptr) w32(size_ptr, (uint32_t)bytes.size());
    if (!data) return 0;
    if (cap < bytes.size()) return ERROR_MORE_DATA;
    if (!bytes.empty()) std::memcpy((void*)(uintptr_t)data, bytes.data(), bytes.size());
    return 0;
}
FN(RegQueryValueExW) { ret(c, reg_query(A(0), gwstr8(A(1)), A(3), A(4), A(5), false)); }
FN(RegQueryValueExA) { ret(c, reg_query(A(0), gstr(A(1)), A(3), A(4), A(5), true)); }
static uint32_t reg_delete(uint64_t h, const std::string& name) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    reg_load();
    std::string key = reg_root(h);
    auto k = g_reg.find(key);
    if (k == g_reg.end() || !k->second.erase(lower(name))) return ERROR_FILE_NOT_FOUND;
    reg_save();
    return 0;
}
FN(RegDeleteValueW) { ret(c, reg_delete(A(0), gwstr8(A(1)))); }
FN(RegDeleteValueA) { ret(c, reg_delete(A(0), gstr(A(1)))); }
FN(SHDeleteKeyW) {
    std::lock_guard<std::mutex> lk(g_reg_mu);
    reg_load();
    std::string base = reg_root(A(0));
    if (base.empty()) { ret(c, ERROR_INVALID_HANDLE); return; }
    std::string key = reg_join(base, gwstr8(A(1)));
    for (auto it = g_reg.begin(); it != g_reg.end();)
        it = it->first == key || it->first.rfind(key + "\\", 0) == 0 ? g_reg.erase(it) : std::next(it);
    for (auto it = g_reg_keys.begin(); it != g_reg_keys.end();)
        it = it->first == key || it->first.rfind(key + "\\", 0) == 0 ? g_reg_keys.erase(it) : std::next(it);
    reg_save();
    ret(c, 0);
}
FN(RegQueryInfoKeyW) {
    // (key, class, cclass, reserved, subkeys, maxsubkeylen, maxclasslen, values, maxvaluenamelen, maxvaluelen, ...)
    std::lock_guard<std::mutex> lk(g_reg_mu);
    reg_load();
    std::string key = reg_root(A(0));
    if (key.empty()) { ret(c, ERROR_INVALID_HANDLE); return; }
    auto k = g_reg.find(key);
    uint32_t n = 0, maxname = 0, maxval = 0;
    if (k != g_reg.end())
        for (auto& [nm, v] : k->second) {
            n++;
            maxname = std::max<uint32_t>(maxname, (uint32_t)utf8_to_utf16(v.name).size());
            maxval = std::max<uint32_t>(maxval, (uint32_t)v.data.size());
        }
    for (int i = 4; i <= 11; ++i) if (A(i)) w32(A(i), 0);
    if (A(7)) w32(A(7), n);
    if (A(8)) w32(A(8), maxname);
    if (A(9)) w32(A(9), maxval);
    ret(c, 0);
}
FN(RegEnumValueW) {
    // (key, index, name, cchname*, reserved, type*, data, cbdata*)
    std::lock_guard<std::mutex> lk(g_reg_mu);
    reg_load();
    std::string key = reg_root(A(0));
    auto k = g_reg.find(key);
    uint32_t idx = (uint32_t)A(1);
    if (k == g_reg.end() || idx >= k->second.size()) { ret(c, 259); return; }   // ERROR_NO_MORE_ITEMS
    auto it = k->second.begin();
    std::advance(it, idx);
    const RegValue& v = it->second;
    std::u16string w = utf8_to_utf16(v.name);
    uint32_t cap = m32(A(3));
    if (cap <= w.size()) { ret(c, ERROR_MORE_DATA); return; }
    put_wstr(A(2), cap, w);
    w32(A(3), (uint32_t)w.size());
    if (A(5)) w32(A(5), v.type);
    if (A(7)) {
        uint32_t dcap = m32(A(7));
        w32(A(7), (uint32_t)v.data.size());
        if (A(6)) {
            if (dcap < v.data.size()) { ret(c, ERROR_MORE_DATA); return; }
            if (!v.data.empty()) std::memcpy((void*)(uintptr_t)A(6), v.data.data(), v.data.size());
        }
    }
    ret(c, 0);
}

// ================================================================ ADVAPI32: the user, tokens
FN(GetUserNameA) {
    std::string n = "Player";
    uint32_t cap = m32(A(1));
    w32(A(1), (uint32_t)n.size() + 1);
    if (cap <= n.size()) { set_last_error(122); ret(c, 0); return; }
    put_str(A(0), cap, n);
    ret(c, 1);
}
FN(GetUserNameW) {
    std::u16string n = u"Player";
    uint32_t cap = m32(A(1));
    w32(A(1), (uint32_t)n.size() + 1);
    if (cap <= n.size()) { set_last_error(122); ret(c, 0); return; }
    put_wstr(A(0), cap, n);
    ret(c, 1);
}
FN(OpenProcessToken) { set_last_error(5); ret(c, 0); }

// ================================================================ random numbers
static std::mt19937_64 g_rng{std::random_device{}()};
static std::mutex g_rng_mu;
static void random_fill(uint64_t p, uint64_t n) {
    std::lock_guard<std::mutex> lk(g_rng_mu);
    for (uint64_t k = 0; k < n; ++k) w8(p + k, (uint8_t)g_rng());
}
FN(BCryptGenRandom) { random_fill(A(1), A32(2)); ret(c, 0); }   // STATUS_SUCCESS

// ================================================================ SHELL32: known folders, the command line
static uint64_t co_alloc(uint64_t n) {
    void* p = std::malloc(n ? n : 1);
    return (uint64_t)p;
}
FN(SHGetKnownFolderPath) {
    uint32_t id = m32(A(0));
    std::string p;
    switch (id) {
    case 0xA520A1A4: p = "C:\\Users\\Player\\AppData\\LocalLow"; break;     // FOLDERID_LocalAppDataLow
    case 0xF1B32785: p = "C:\\Users\\Player\\AppData\\Local"; break;        // FOLDERID_LocalAppData
    case 0x3EB685DB: p = "C:\\Users\\Player\\AppData\\Roaming"; break;      // FOLDERID_RoamingAppData
    case 0xFDD39AD0: p = "C:\\Users\\Player\\Documents"; break;             // FOLDERID_Documents
    case 0x4C5C32FF: p = "C:\\Users\\Player\\Saved Games"; break;           // FOLDERID_SavedGames
    case 0x5E6C858F: p = "C:\\Users\\Player"; break;                         // FOLDERID_Profile
    case 0xB4BFCC3A: p = "C:\\Users\\Player\\Desktop"; break;               // FOLDERID_Desktop
    case 0x62AB5D82: p = "C:\\ProgramData"; break;                           // FOLDERID_ProgramData
    case 0x1AC14E77: p = "C:\\Windows\\System32"; break;                     // FOLDERID_System
    case 0xF38BF404: p = "C:\\Windows"; break;                               // FOLDERID_Windows
    case 0x33E28130: p = "C:\\Users\\Player\\Pictures"; break;              // FOLDERID_Pictures
    case 0x4BD8D571: p = "C:\\Users\\Player\\Music"; break;                 // FOLDERID_Music
    case 0x18989B1D: p = "C:\\Users\\Player\\Videos"; break;                // FOLDERID_Videos
    default:
        log("SHGetKnownFolderPath: folder {%08x-...} isn't known", id);
        if (A(3)) w64(A(3), 0);
        ret(c, E_FAIL);
        return;
    }
    host_path(p + "\\x", true);     // the folder exists, as on Windows
    auto w = utf8_to_utf16(p);
    uint64_t buf = co_alloc((w.size() + 1) * 2);
    put_wstr(buf, w.size() + 1, w);
    w64(A(3), buf);
    ret(c, S_OK);
}
// CommandLineToArgvW: one block, LocalFree'd by the caller: the pointer array, then the strings
FN(CommandLineToArgvW) {
    std::u16string s = gwstr(A(0));
    std::vector<std::u16string> args;
    std::u16string cur;
    bool quoted = false, any = false;
    for (size_t i = 0; i <= s.size(); ++i) {
        char16_t ch = i < s.size() ? s[i] : u' ';
        if (ch == u'"') { quoted = !quoted; any = true; continue; }
        if ((ch == u' ' || ch == u'\t') && !quoted) {
            if (any || !cur.empty()) args.push_back(cur);
            cur.clear();
            any = false;
            continue;
        }
        cur.push_back(ch);
    }
    size_t bytes = 8 * (args.size() + 1);
    for (auto& a : args) bytes += (a.size() + 1) * 2;
    uint64_t blk = local_alloc(bytes, false);     // the caller frees it with LocalFree
    uint64_t str = blk + 8 * (args.size() + 1);
    for (size_t k = 0; k < args.size(); ++k) {
        w64(blk + 8 * k, str);
        put_wstr(str, args[k].size() + 1, args[k]);
        str += (args[k].size() + 1) * 2;
    }
    w64(blk + 8 * args.size(), 0);
    if (A(1)) w32(A(1), (uint32_t)args.size());
    ret(c, blk);
}
FN(PathCanonicalizeW) { std::u16string s = gwstr(A(1)); put_wstr(A(0), 260, s); ret(c, 1); }

// ================================================================ OLE32 / OLEAUT32
FN(CoInitializeEx) { ret(c, S_OK); }
FN(CoUninitialize) { ret(c, 0); }
FN(CoTaskMemAlloc) { ret(c, co_alloc(A(0))); }
FN(CoCreateGuid) {
    random_fill(A(0), 16);
    w8(A(0) + 7, (m8(A(0) + 7) & 0x0F) | 0x40);   // version 4
    w8(A(0) + 8, (m8(A(0) + 8) & 0x3F) | 0x80);
    ret(c, S_OK);
}
FN(StringFromGUID2) {
    uint64_t g = A(0);
    char buf[64];
    std::snprintf(buf, sizeof buf, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", m32(g), m16(g + 4), m16(g + 6), m8(g + 8),
                  m8(g + 9), m8(g + 10), m8(g + 11), m8(g + 12), m8(g + 13), m8(g + 14), m8(g + 15));
    auto w = utf8_to_utf16(buf);
    if (A32(2) <= w.size()) { ret(c, 0); return; }
    put_wstr(A(1), A32(2), w);
    ret(c, w.size() + 1);
}
FN(CoGetContextToken) { if (A(0)) w64(A(0), 0); ret(c, E_NOTIMPL); }
FN(CoSetProxyBlanket) { ret(c, S_OK); }
FN(PropVariantCopy) { std::memcpy((void*)(uintptr_t)A(0), (void*)(uintptr_t)A(1), 24); ret(c, S_OK); }
// BSTR: the length in bytes in the 4 bytes before the characters
static uint64_t bstr_alloc(const char16_t* s, uint32_t n) {
    uint64_t p = co_alloc(4 + (n + 1) * 2);
    w32(p, n * 2);
    if (s) std::memcpy((void*)(uintptr_t)(p + 4), s, n * 2);
    else std::memset((void*)(uintptr_t)(p + 4), 0, n * 2);
    w16(p + 4 + n * 2, 0);
    return p + 4;
}
FN(SysAllocString) { if (!A(0)) { ret(c, 0); return; } auto s = gwstr(A(0)); ret(c, bstr_alloc(s.data(), (uint32_t)s.size())); }
FN(SysAllocStringLen) { ret(c, bstr_alloc(A(0) ? (const char16_t*)(uintptr_t)A(0) : nullptr, (uint32_t)A(1))); }
FN(SysFreeString) { if (A(0)) std::free((void*)(uintptr_t)(A(0) - 4)); ret(c, 0); }
FN(SysStringLen) { ret(c, A(0) ? m32(A(0) - 4) / 2 : 0); }
FN(VariantInit) { std::memset((void*)(uintptr_t)A(0), 0, 24); ret(c, 0); }
FN(VariantClear) { std::memset((void*)(uintptr_t)A(0), 0, 24); ret(c, S_OK); }

// ================================================================ Steam (steam_api64.dll): signed in, offline
// A Unity game's Steamworks.NET finds Steam running, with an interface object for each part of it; anything it asks of
// them answers "no" or nothing (no stats yet, no items, no friends), as Steam does before it has heard from its
// servers. Some games won't run without Steam there at all (Cats' clicks go through it).
static bool steam_on() { return game_module("unityplayer.dll") != 0; }
FN(SteamInit) { ret(c, steam_on() ? 1 : 0); }
FN(SteamFalse) { ret(c, 0); }
FN(SteamNothing) { ret(c, 0); }
FN(SteamPipe) { ret(c, steam_on() ? 1 : 0); }
FN(SteamObject) { ret(c, steam_on() ? vmalloc(0x1000) : 0); }   // an interface: only ever passed back to Steam
// Stats and achievements are kept on the phone, in steam_stats.txt in the save folder ("name<TAB>value" per line;
// achievements as "ach:<name>")
static std::mutex g_stats_mu;
static std::map<std::string, std::string> g_stats;
static bool g_stats_loaded = false;
static std::string stats_file() { return g_proc.save_dir + "/steam_stats.txt"; }
// Achievements Steam unlocks by itself when a stat reaches a value (from the game's Steam list, which the app keeps in
// steam_progress.txt: "achievement<TAB>stat<TAB>value" per line). They're unlocked here the same way.
struct Progress { std::string ach, stat; double at; };
static std::vector<Progress> g_progress;
static void unlock_locked(const std::string& n);
static void check_progress(const std::string& stat) {
    for (auto& p : g_progress) {
        if (p.stat != stat || g_stats.count("ach:" + p.ach)) continue;
        if (std::strtod(g_stats[stat].c_str(), nullptr) >= p.at) unlock_locked(p.ach);
    }
}
static void stats_load() {
    if (g_stats_loaded) return;
    g_stats_loaded = true;
    if (FILE* f = std::fopen((g_proc.save_dir + "/steam_progress.txt").c_str(), "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
            if (b != std::string::npos) g_progress.push_back({l.substr(0, a), l.substr(a + 1, b - a - 1), std::strtod(l.c_str() + b + 1, nullptr)});
        }
        std::fclose(f);
    }
    if (FILE* f = std::fopen(stats_file().c_str(), "r")) {
        char line[1024];
        while (std::fgets(line, sizeof line, f)) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            size_t t = l.find('\t');
            if (t != std::string::npos) g_stats[l.substr(0, t)] = l.substr(t + 1);
        }
        std::fclose(f);
    }
}
static void stats_save() {
    std::string tmp = stats_file() + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return;
    for (auto& [k, v] : g_stats) std::fprintf(f, "%s\t%s\n", k.c_str(), v.c_str());
    std::fclose(f);
    std::rename(tmp.c_str(), stats_file().c_str());
}
// (g_stats_mu held)
static void unlock_locked(const std::string& n) {
    if (g_stats.count("ach:" + n)) return;
    log("Steam achievement unlocked: %s", n.c_str());
    g_stats["ach:" + n] = "1";
    stats_save();            // kept at once: a game that's ended from outside never reaches StoreStats
    steam_unlocked(n);       // PocketKiln's list and pop-up, when the game's list is known
}
FN(Stats_GetInt) {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    stats_load();
    auto it = g_stats.find(gstr(A(1)));
    w32(A(2), it == g_stats.end() ? 0 : (uint32_t)std::strtol(it->second.c_str(), nullptr, 10));
    ret(c, 1);
}
FN(Stats_SetInt) {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    stats_load();
    std::string n = gstr(A(1));
    g_stats[n] = std::to_string((int32_t)A(2));
    check_progress(n);
    ret(c, 1);
}
FN(Stats_GetFloat) {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    stats_load();
    auto it = g_stats.find(gstr(A(1)));
    float v = it == g_stats.end() ? 0.0f : std::strtof(it->second.c_str(), nullptr);
    wf32(A(2), v);
    ret(c, 1);
}
FN(Stats_SetFloat) {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    stats_load();
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.9g", (double)fargf(c, 2));
    std::string n = gstr(A(1));
    g_stats[n] = buf;
    check_progress(n);
    ret(c, 1);
}
FN(Stats_GetAchievement) {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    stats_load();
    if (A(2)) w8(A(2), g_stats.count("ach:" + gstr(A(1))) ? 1 : 0);
    ret(c, 1);
}
FN(Stats_SetAchievement) {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    stats_load();
    unlock_locked(gstr(A(1)));
    ret(c, 1);
}
FN(Stats_ClearAchievement) { std::lock_guard<std::mutex> lk(g_stats_mu); stats_load(); g_stats.erase("ach:" + gstr(A(1))); ret(c, 1); }
FN(Stats_Store) { std::lock_guard<std::mutex> lk(g_stats_mu); stats_load(); stats_save(); ret(c, 1); }
FN(Stats_Request) { ret(c, 1); }

// Who's signed in and in what language: the newer flat interface functions games call directly. A game reading
// "no language" (0) fails to load its text (PvZ Replanted: ArgumentNullException for a dictionary key).
static uint64_t steam_str(const char* text) {
    size_t n = std::strlen(text) + 1;
    uint64_t p = local_alloc(n, true);
    std::memcpy((void*)(uintptr_t)p, text, n);
    return p;
}
// SteamInternal_SteamAPI_Init: ESteamAPIInitResult, 0 = OK
FN(SteamInitResult) { ret(c, steam_on() ? 0 : 1); }
FN(SteamLanguage) { static uint64_t s = steam_str("english"); ret(c, s); }
FN(SteamPersonaName) { static uint64_t s = steam_str("Player"); ret(c, s); }
// a CSteamID for an individual account in the public universe (76561197960265729)
FN(SteamUserID) { ret(c, 0x0110000100000001ull); }
FN(SteamTrue) { ret(c, steam_on() ? 1 : 0); }

// what steam_api64.dll hands out for a name GetProcAddress asks for and nothing above implements: an interface
// object for the functions that make them, otherwise nothing (the call returns 0)
HostFn steam_api_function(const std::string& n) {
    if (n == "SteamInternal_CreateInterface" || n == "SteamInternal_FindOrCreateUserInterface" ||
        n == "SteamInternal_FindOrCreateGameServerInterface" || n.rfind("SteamAPI_ISteamClient_GetISteam", 0) == 0 ||
        (n.rfind("SteamAPI_Steam", 0) == 0 && n.find("_v0") != std::string::npos))
        return SteamObject;
    static const std::map<std::string, HostFn> stats = {
        {"SteamAPI_ISteamUserStats_GetStatInt32", Stats_GetInt}, {"SteamAPI_ISteamUserStats_SetStatInt32", Stats_SetInt},
        {"SteamAPI_ISteamUserStats_GetStatFloat", Stats_GetFloat}, {"SteamAPI_ISteamUserStats_SetStatFloat", Stats_SetFloat},
        {"SteamAPI_ISteamUserStats_GetAchievement", Stats_GetAchievement}, {"SteamAPI_ISteamUserStats_SetAchievement", Stats_SetAchievement},
        {"SteamAPI_ISteamUserStats_ClearAchievement", Stats_ClearAchievement}, {"SteamAPI_ISteamUserStats_StoreStats", Stats_Store},
        {"SteamAPI_ISteamUserStats_RequestCurrentStats", Stats_Request},
        {"SteamInternal_SteamAPI_Init", SteamInitResult}, {"SteamAPI_InitFlat", SteamInitResult},
        {"SteamAPI_ISteamApps_GetCurrentGameLanguage", SteamLanguage}, {"SteamAPI_ISteamApps_GetAvailableGameLanguages", SteamLanguage},
        {"SteamAPI_ISteamUtils_GetSteamUILanguage", SteamLanguage}, {"SteamAPI_ISteamFriends_GetPersonaName", SteamPersonaName},
        {"SteamAPI_ISteamUser_GetSteamID", SteamUserID}, {"SteamAPI_ISteamUser_BLoggedOn", SteamTrue},
        {"SteamAPI_ISteamApps_BIsSubscribed", SteamTrue}, {"SteamAPI_ISteamApps_BIsSubscribedApp", SteamTrue},
        {"SteamAPI_ISteamApps_BIsAppInstalled", SteamTrue}};
    auto it = stats.find(n);
    return it == stats.end() ? nullptr : it->second;
}

// ================================================================ Windows Runtime (WinRT)
// No WinRT classes here: activation fails with "class not registered", as on a Windows without the class, so Unity
// falls back to what it uses there (for controllers: XInput and raw input, instead of Windows.Gaming.Input). A failing
// call must not come back as S_OK (0) with its result unset: Unity would call into the missing object.
static constexpr uint64_t REGDB_E_CLASSNOTREG = 0x80040154u, E_INVALIDARG = 0x80070057u;
FN(RoInitialize) { ret(c, S_OK); }
FN(RoUninitialize) { ret(c, 0); }
FN(RoSetErrorReportingFlags) { ret(c, S_OK); }
FN(RoGetActivationFactory) { if (A(2)) w64(A(2), 0); ret(c, REGDB_E_CLASSNOTREG); }
FN(RoActivateInstance) { if (A(1)) w64(A(1), 0); ret(c, REGDB_E_CLASSNOTREG); }
FN(RoGetAgileReference) { if (A(3)) w64(A(3), 0); ret(c, E_NOTIMPL); }

// HSTRINGs: a 24-byte record, +0 flags (1 = made by WindowsCreateString, freed by WindowsDeleteString), +4 length in
// UTF-16 units, +8 the characters. A reference string's record is the caller's HSTRING_HEADER; a null HSTRING is "".
static uint64_t g_empty_wstr = 0;
static uint64_t hstring_make(uint64_t src, uint32_t len) {
    uint64_t h = local_alloc(24 + (uint64_t)(len + 1) * 2, true);
    w32(h, 1); w32(h + 4, len); w64(h + 8, h + 24);
    for (uint32_t k = 0; k < len; ++k) w16(h + 24 + k * 2, m16(src + k * 2));
    w16(h + 24 + (uint64_t)len * 2, 0);
    return h;
}
FN(WindowsCreateString) {
    uint64_t src = A(0), out = A(2);
    uint32_t len = (uint32_t)A(1);
    if (!out || (!src && len)) { ret(c, E_INVALIDARG); return; }
    w64(out, len ? hstring_make(src, len) : 0);
    ret(c, S_OK);
}
FN(WindowsCreateStringReference) {
    uint64_t src = A(0), hdr = A(2), out = A(3);
    uint32_t len = (uint32_t)A(1);
    if (!out || !hdr || (!src && len)) { ret(c, E_INVALIDARG); return; }
    if (!len) { w64(out, 0); ret(c, S_OK); return; }
    w32(hdr, 0); w32(hdr + 4, len); w64(hdr + 8, src);
    w64(out, hdr);
    ret(c, S_OK);
}
FN(WindowsDeleteString) { ret(c, S_OK); }   // the record is left (it's small); reference strings belong to the caller
FN(WindowsDuplicateString) {
    uint64_t h = A(0), out = A(1);
    if (!out) { ret(c, E_INVALIDARG); return; }
    w64(out, h ? hstring_make(m64(h + 8), m32(h + 4)) : 0);
    ret(c, S_OK);
}
FN(WindowsGetStringRawBuffer) {
    uint64_t h = A(0), len = A(1);
    if (!h) {
        if (!g_empty_wstr) g_empty_wstr = vmalloc(16);
        if (len) w32(len, 0);
        ret(c, g_empty_wstr);
        return;
    }
    if (len) w32(len, m32(h + 4));
    ret(c, m64(h + 8));
}
FN(WindowsGetStringLen) { ret(c, A(0) ? m32(A(0) + 4) : 0); }
FN(WindowsIsStringEmpty) { ret(c, !A(0) || m32(A(0) + 4) == 0); }
FN(WindowsCompareStringOrdinal) {
    uint64_t a = A(0), b = A(1), res = A(2);
    uint32_t la = a ? m32(a + 4) : 0, lb = b ? m32(b + 4) : 0;
    uint64_t pa = a ? m64(a + 8) : 0, pb = b ? m64(b + 8) : 0;
    int r = 0;
    for (uint32_t k = 0; k < la && k < lb && !r; ++k) {
        uint16_t x = m16(pa + k * 2), y = m16(pb + k * 2);
        r = x < y ? -1 : x > y ? 1 : 0;
    }
    if (!r) r = la < lb ? -1 : la > lb ? 1 : 0;
    if (res) w32(res, (uint32_t)r);
    ret(c, S_OK);
}

// COM apartments: every thread is in the multithreaded apartment
FN(CoGetApartmentType) {
    if (A(0)) w32(A(0), 1);   // APTTYPE_MTA
    if (A(1)) w32(A(1), 0);   // APTTYPEQUALIFIER_NONE
    ret(c, S_OK);
}

// ================================================================ devices and services that aren't there
FN(NotSupported) { ret(c, ERROR_NOT_SUPPORTED); }
FN(ReturnZero) { ret(c, 0); }
FN(InvalidHandle) { ret(c, ~0ull); }

void register_winmore() {
#define R(dll, name) reg_import(dll, #name, name)
    R("advapi32.dll", RegOpenKeyExW); R("advapi32.dll", RegOpenKeyExA); R("advapi32.dll", RegCreateKeyExW);
    R("advapi32.dll", RegCreateKeyW); R("advapi32.dll", RegCloseKey); R("advapi32.dll", RegSetValueExW);
    R("advapi32.dll", RegSetValueExA); R("advapi32.dll", RegQueryValueExW); R("advapi32.dll", RegQueryValueExA);
    R("advapi32.dll", RegDeleteValueW); R("advapi32.dll", RegDeleteValueA); R("advapi32.dll", RegQueryInfoKeyW);
    R("advapi32.dll", RegEnumValueW); R("shlwapi.dll", SHDeleteKeyW); R("shlwapi.dll", PathCanonicalizeW);
    R("advapi32.dll", GetUserNameA); R("advapi32.dll", GetUserNameW); R("advapi32.dll", OpenProcessToken);
    R("bcrypt.dll", BCryptGenRandom);
    R("shell32.dll", SHGetKnownFolderPath); R("shell32.dll", CommandLineToArgvW);
    R("ole32.dll", CoInitializeEx); R("ole32.dll", CoUninitialize); R("ole32.dll", CoTaskMemAlloc); R("ole32.dll", CoCreateGuid);
    R("ole32.dll", StringFromGUID2); R("ole32.dll", CoGetContextToken); R("ole32.dll", CoSetProxyBlanket); R("ole32.dll", PropVariantCopy);
    // Windows Runtime (api-ms-win-core-winrt-* resolve to kernel32's table)
    R("kernel32.dll", RoInitialize); R("kernel32.dll", RoUninitialize); R("kernel32.dll", RoSetErrorReportingFlags);
    R("kernel32.dll", RoGetActivationFactory); R("kernel32.dll", RoActivateInstance); R("ole32.dll", RoGetAgileReference);
    R("kernel32.dll", WindowsCreateString); R("kernel32.dll", WindowsCreateStringReference); R("kernel32.dll", WindowsDeleteString);
    R("kernel32.dll", WindowsDuplicateString); R("kernel32.dll", WindowsGetStringRawBuffer); R("kernel32.dll", WindowsGetStringLen);
    R("kernel32.dll", WindowsIsStringEmpty); R("kernel32.dll", WindowsCompareStringOrdinal);
    R("ole32.dll", CoGetApartmentType); R("oleaut32.dll", VariantInit); R("oleaut32.dll", VariantClear);
    reg_import("oleaut32.dll", "SysAllocString", SysAllocString);
    reg_import("oleaut32.dll", "SysAllocStringLen", SysAllocStringLen);
    reg_import("oleaut32.dll", "SysFreeString", SysFreeString);
    reg_import("oleaut32.dll", "SysStringLen", SysStringLen);
    reg_import("oleaut32.dll", "#2", SysAllocString);
    reg_import("oleaut32.dll", "#4", SysAllocStringLen);
    reg_import("oleaut32.dll", "#6", SysFreeString);
    reg_import("oleaut32.dll", "#7", SysStringLen);
    reg_import("oleaut32.dll", "#8", VariantInit);
    reg_import("oleaut32.dll", "#9", VariantClear);
    reg_import("steam_api64.dll", "SteamAPI_RestartAppIfNecessary", SteamFalse);
    for (const char* n : {"SteamInternal_SteamAPI_Init", "SteamAPI_InitFlat", "SteamAPI_ISteamApps_GetCurrentGameLanguage",
                          "SteamAPI_ISteamApps_GetAvailableGameLanguages", "SteamAPI_ISteamUtils_GetSteamUILanguage",
                          "SteamAPI_ISteamFriends_GetPersonaName", "SteamAPI_ISteamUser_GetSteamID", "SteamAPI_ISteamUser_BLoggedOn",
                          "SteamAPI_ISteamApps_BIsSubscribed", "SteamAPI_ISteamApps_BIsSubscribedApp", "SteamAPI_ISteamApps_BIsAppInstalled"})
        reg_import("steam_api64.dll", n, steam_api_function(n));
    for (const char* n : {"SteamAPI_Init", "SteamAPI_InitSafe", "SteamAPI_IsSteamRunning"}) reg_import("steam_api64.dll", n, SteamInit);
    for (const char* n : {"SteamAPI_GetHSteamPipe", "SteamAPI_GetHSteamUser"}) reg_import("steam_api64.dll", n, SteamPipe);
    for (const char* n : {"SteamAPI_Shutdown", "SteamAPI_RunCallbacks", "SteamAPI_ReleaseCurrentThreadMemory",
                          "SteamAPI_SetMiniDumpComment", "SteamAPI_SetBreakpadAppID", "SteamAPI_SetTryCatchCallbacks",
                          "SteamAPI_RegisterCallback", "SteamAPI_UnregisterCallback", "SteamAPI_RegisterCallResult",
                          "SteamAPI_UnregisterCallResult", "SteamAPI_ManualDispatch_Init", "SteamAPI_ManualDispatch_RunFrame",
                          "SteamAPI_ManualDispatch_GetNextCallback", "SteamAPI_ManualDispatch_FreeLastCallback"})
        reg_import("steam_api64.dll", n, SteamNothing);
    // no networks, displays, HID devices or GL here: each reports that, as on a PC without them
    for (const char* n : {"GetNetworkParams", "GetIfEntry"}) reg_import("iphlpapi.dll", n, NotSupported);
    for (const char* n : {"QueryDisplayConfig", "GetDisplayConfigBufferSizes", "DisplayConfigGetDeviceInfo"}) reg_import("user32.dll", n, NotSupported);
    reg_import("setupapi.dll", "SetupDiGetClassDevsA", InvalidHandle);
    reg_import("setupapi.dll", "SetupDiGetClassDevsW", InvalidHandle);
    for (const char* n : {"SetupDiEnumDeviceInterfaces", "SetupDiEnumDeviceInfo", "SetupDiGetDeviceInterfaceDetailW", "SetupDiDestroyDeviceInfoList"})
        reg_import("setupapi.dll", n, ReturnZero);
    reg_import("hid.dll", "HidD_GetHidGuid", ReturnZero);
    for (const char* n : {"ChoosePixelFormat", "SetPixelFormat", "SwapBuffers"}) reg_import("gdi32.dll", n, ReturnZero);
    for (const char* n : {"wglCreateContext", "wglDeleteContext", "wglGetCurrentContext", "wglGetCurrentDC", "wglGetProcAddress", "wglMakeCurrent"})
        reg_import("opengl32.dll", n, ReturnZero);
    for (const char* n : {"waveOutGetNumDevs", "waveInGetNumDevs"}) reg_import("winmm.dll", n, ReturnZero);
    for (const char* n : {"WinHttpOpen", "WinHttpGetIEProxyConfigForCurrentUser", "WinHttpGetProxyForUrl"}) reg_import("winhttp.dll", n, ReturnZero);
    reg_import("winhttp.dll", "WinHttpCloseHandle", ReturnZero);
#undef R
}

} // namespace k64
