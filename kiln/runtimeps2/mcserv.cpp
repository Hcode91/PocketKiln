// PocketKiln PS2 runtime - memory cards (HLE of SCE's mcserv, as libmc 2.x calls it): card 1 is a folder on the host
// (<save dir>/mc0, one folder a save like the real card's), card 2 is left out. Request layouts were read off the
// game's libmc (the 48-byte request, the end parameters it copies back, the result word).
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>

namespace ps2 {

std::string g_save_dir = ".";

namespace {

namespace fs = std::filesystem;

constexpr int MC_NO_CARD = -10;
bool g_seen[2];   // getInfo has reported the card (it reports a new card once)

fs::path card_root(int port) {
    fs::path p = fs::path(g_save_dir) / ("mc" + std::to_string(port));
    std::error_code ec;
    fs::create_directories(p, ec);
    return p;
}

uint32_t used_kb(const fs::path& root) {
    uint64_t n = 0;
    std::error_code ec;
    for (auto& e : fs::recursive_directory_iterator(root, ec)) {
        n += 1;   // the directory entry itself
        if (e.is_regular_file(ec)) n += (e.file_size(ec) + 1023) / 1024;
    }
    return (uint32_t)n;
}

void ee_w32(uint32_t a, uint32_t v) { std::memcpy(ram(a), &v, 4); }

// a card path ("/BESLES-54489SVR07/file", relative to the current directory) on the host
std::string g_cwd[2] = {"/", "/"};
std::string card_path(int port, const std::string& name) {
    std::string p = name.empty() || name[0] != '/' ? g_cwd[port] + "/" + name : name;
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        std::string s = p.substr(i, j - i);
        if (s == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!s.empty() && s != ".") parts.push_back(s);
        i = j + 1;
    }
    std::string r;
    for (auto& s : parts) r += "/" + s;
    return r.empty() ? "/" : r;
}
fs::path host_path(int port, const std::string& card) { return card_root(port) / card.substr(1); }

bool wild_match(const char* p, const char* s) {
    if (!*p) return !*s;
    if (*p == '*') return wild_match(p + 1, s) || (*s && wild_match(p, s + 1));
    if (*s && (*p == '?' || *p == *s)) return wild_match(p + 1, s + 1);
    return false;
}

// a directory entry as sceMcTblGetDir has it (64 bytes)
void put_date(uint8_t* d, fs::file_time_type t) {
    auto sys = std::chrono::time_point_cast<std::chrono::seconds>(t - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    std::time_t tt = std::chrono::system_clock::to_time_t(sys);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    // the card keeps Japan's time
    tt += 9 * 3600;
    gmtime_r(&tt, &tm);
    d[0] = 0; d[1] = (uint8_t)tm.tm_sec; d[2] = (uint8_t)tm.tm_min; d[3] = (uint8_t)tm.tm_hour;
    d[4] = (uint8_t)tm.tm_mday; d[5] = (uint8_t)(tm.tm_mon + 1);
    uint16_t y = (uint16_t)(tm.tm_year + 1900);
    std::memcpy(d + 6, &y, 2);
}
void dir_entry(uint8_t* e, const std::string& name, const fs::path& host) {
    std::memset(e, 0, 64);
    std::error_code ec;
    bool dir = fs::is_directory(host, ec);
    auto t = fs::last_write_time(host, ec);
    put_date(e, t);
    put_date(e + 8, t);
    uint32_t size = 0;
    if (dir) { size = 0; for (auto& x : fs::directory_iterator(host, ec)) { (void)x; ++size; } size += 2; }
    else size = (uint32_t)fs::file_size(host, ec);
    std::memcpy(e + 16, &size, 4);
    uint16_t attr = dir ? 0x8427 : 0x8497;
    std::memcpy(e + 20, &attr, 2);
    std::strncpy((char*)e + 32, name.c_str(), 31);
}

// open files (descriptors are their index)
struct McFile { FILE* f = nullptr; fs::path host; size_t rd = 0, wr = 0; };
McFile g_files[16];

// getDir: what's left of the last listing (flags != 0 carries on)
std::vector<std::pair<std::string, fs::path>> g_list;
size_t g_list_at = 0;

} // namespace

// a call to mcserv: fills [out] (its first word is the result) and anything the request points at in EE memory
void mc_rpc(uint32_t fn, const uint8_t* in, uint32_t in_size, std::vector<uint8_t>& out) {
    auto in32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= in_size) std::memcpy(&v, in + o, 4); return v; };
    auto result = [&](int32_t r) { if (out.size() >= 4) std::memcpy(out.data(), &r, 4); };
    std::fill(out.begin(), out.end(), 0);
    if (g_trace >= 1) {
        std::string h;
        for (size_t o = 0; o < std::min<size_t>(in_size, 64); o += 4) { char b[12]; snprintf(b, sizeof b, "%08X ", in32(o)); h += b; }
        log("mcserv: function %X (%u bytes in, %zu out): [%s]", fn, in_size, out.size(), h.c_str());
    }
    switch (fn) {
    case 0xFE:   // init: result, mcserv's version, mcman's version
        result(0);
        if (out.size() >= 12) { uint32_t v = 0x20F; std::memcpy(out.data() + 4, &v, 4); std::memcpy(out.data() + 8, &v, 4); }
        return;
    case 0x01: {   // getInfo {?, port, slot, format?, free?, type?, ?, end param}: end param 0 type, 4 free, 0x90 format
        int port = (int)in32(4);
        uint32_t end = in32(0x1C) & 0x1FFFFFFF;
        if (port != 0) { result(MC_NO_CARD); return; }
        uint32_t free_kb = 8 * 1024 - std::min<uint32_t>(8 * 1024, used_kb(card_root(0)) + 8);
        if (end) {
            ee_w32(end + 0x00, 2);          // a PS2 card
            ee_w32(end + 0x04, free_kb);    // free space (1 KB clusters)
            ee_w32(end + 0x90, 1);          // formatted
        }
        result(g_seen[0] ? 0 : -1);         // -1: a (formatted) card new since last asked
        g_seen[0] = true;
        if (g_trace >= 1) log("memory card 1: %u KB free", free_kb);
        return;
    }
    case 0x0D: {   // getDir {port, slot, flags, max entries, table, name[1024]}: entries written, their count
        int port = (int)in32(0);
        if (port != 0) { result(MC_NO_CARD); return; }
        uint32_t flags = in32(8), maxent = in32(12), table = in32(16) & 0x1FFFFFFF;
        std::string name((const char*)in + 20, strnlen((const char*)in + 20, std::min<size_t>(1024, in_size > 20 ? in_size - 20 : 0)));
        if (flags == 0) {
            g_list.clear();
            g_list_at = 0;
            std::string path = card_path(port, name);
            size_t slash = path.rfind('/');
            std::string dir = path.substr(0, slash ? slash : 1), pat = path.substr(slash + 1);
            fs::path hd = host_path(port, dir);
            std::error_code ec;
            if (!fs::is_directory(hd, ec)) { result(-4); return; }   // no such directory
            if (pat.empty()) {   // just the directory ("/"): nothing matches an empty name
            } else if (fs::is_directory(hd, ec)) {
                if (wild_match(pat.c_str(), ".")) g_list.push_back({".", hd});
                if (wild_match(pat.c_str(), "..") && dir != "/") g_list.push_back({"..", hd.parent_path()});
                std::vector<std::pair<std::string, fs::path>> v;
                for (auto& e : fs::directory_iterator(hd, ec)) {
                    std::string n = e.path().filename().string();
                    if (wild_match(pat.c_str(), n.c_str())) v.push_back({n, e.path()});
                }
                std::sort(v.begin(), v.end());
                g_list.insert(g_list.end(), v.begin(), v.end());
            }
            if (g_trace >= 1) log("memory card 1: listing %s: %zu entries", path.c_str(), g_list.size());
        }
        int n = 0;
        while (g_list_at < g_list.size() && (uint32_t)n < maxent) {
            dir_entry(ram(table + 64 * (uint32_t)n), g_list[g_list_at].first, g_list[g_list_at].second);
            ++n;
            ++g_list_at;
        }
        result(n);
        return;
    }
    case 0x02: {   // open {port, slot, flags, -, -, name}: a descriptor; flags 0x40 makes a directory (libmc's mkdir)
        int port = (int)in32(0);
        if (port != 0) { result(MC_NO_CARD); return; }
        uint32_t flags = in32(8);
        std::string name((const char*)in + 20, strnlen((const char*)in + 20, std::min<size_t>(1024, in_size > 20 ? in_size - 20 : 0)));
        std::string path = card_path(port, name);
        fs::path h = host_path(port, path);
        std::error_code ec;
        if (!fs::is_directory(h.parent_path(), ec)) { result(-4); return; }   // its directory isn't there
        if (flags & 0x40) {   // a directory
            if (fs::exists(h, ec)) { result(-4); return; }
            fs::create_directory(h, ec);
            result(ec ? -5 : 0);
            log("memory card 1: made %s%s", path.c_str(), ec ? ": failed" : "");
            return;
        }
        bool exists = fs::is_regular_file(h, ec);
        if (!exists && !(flags & 0x200)) { result(-4); return; }   // not there, not to be created
        int fd = -1;
        for (int i = 0; i < 16; ++i) if (!g_files[i].f) { fd = i; break; }
        if (fd < 0) { result(-7); return; }   // too many open
        const char* mode = (flags & 3) == 1 ? "rb" : ((flags & 0x400) || !exists) ? "w+b" : "r+b";
        FILE* f = std::fopen(h.string().c_str(), mode);
        if (!f) { log("memory card 1: couldn't open %s", h.string().c_str()); result(-5); return; }
        g_files[fd] = {f, h};
        log("memory card 1: opened %s (flags %X)", path.c_str(), flags);
        result(fd);
        return;
    }
    case 0x03: {   // close {fd}
        uint32_t fd = in32(0);
        if (fd >= 16 || !g_files[fd].f) { result(-4); return; }
        log("memory card 1: closed %s (%zu bytes read, %zu written)", g_files[fd].host.filename().string().c_str(), g_files[fd].rd, g_files[fd].wr);
        std::fclose(g_files[fd].f);
        g_files[fd] = {};
        result(0);
        return;
    }
    case 0x05: case 0x06: {   // read / write {fd, -, -, size, -, -, EE buffer, end parameter}: bytes moved
        uint32_t fd = in32(0), size = in32(12), buf = in32(24) & 0x1FFFFFFF, end = in32(28) & 0x1FFFFFFF;
        if (fd >= 16 || !g_files[fd].f) { result(-4); return; }
        if (buf + (uint64_t)size > 0x2000000) { result(-5); return; }
        size_t n;
        if (fn == 0x05) {
            n = std::fread(ram(buf), 1, size, g_files[fd].f);
            // the data went straight into the buffer: nothing for libmc to copy afterwards (the end parameter's two
            // unaligned pieces)
            if (end) { ee_w32(end, 0); ee_w32(end + 4, 0); }
        } else {
            // the first bytes up to a 16-byte boundary come in the request (+32, their count at +20), on top of the
            // size, which counts only what follows them in the (aligned) buffer; the result counts both
            uint32_t head = std::min<uint32_t>(in32(20), 16);
            n = std::fwrite(in + 32, 1, head, g_files[fd].f);
            if (n == head && size) n += std::fwrite(ram(buf), 1, size, g_files[fd].f);
            size += head;
            std::fflush(g_files[fd].f);
        }
        (fn == 0x05 ? g_files[fd].rd : g_files[fd].wr) += n;
        if (n != size) log("memory card 1: %s only %zu of %u bytes of %s", fn == 0x05 ? "read" : "wrote", n, size, g_files[fd].host.filename().string().c_str());
        result((int32_t)n);
        return;
    }
    case 0x04: {   // seek {fd, -, -, origin (0 start, 1 current, 2 end), offset}: the new position
        uint32_t fd = in32(0);
        if (fd >= 16 || !g_files[fd].f) { result(-4); return; }
        int origin = (int)in32(12);
        long off = (int32_t)in32(16);
        if (std::fseek(g_files[fd].f, off, origin == 1 ? SEEK_CUR : origin == 2 ? SEEK_END : SEEK_SET) != 0) { result(-5); return; }
        result((int32_t)std::ftell(g_files[fd].f));
        return;
    }
    case 0x0A: result(0); return;   // flush
    case 0x12: {   // getEntSpace {port, slot, -, -, -, name}: free entries in a directory
        int port = (int)in32(0);
        if (port != 0) { result(MC_NO_CARD); return; }
        std::string name((const char*)in + 20, strnlen((const char*)in + 20, std::min<size_t>(1024, in_size > 20 ? in_size - 20 : 0)));
        fs::path hd = host_path(port, card_path(port, name));
        std::error_code ec;
        if (!fs::is_directory(hd, ec)) { result(-4); return; }
        int n = 2;
        for (auto& e : fs::directory_iterator(hd, ec)) { (void)e; ++n; }
        result(std::max(0, 1024 - n));
        return;
    }
    default: {
        std::string h;
        for (size_t o = 0; o < std::min<size_t>(in_size, 48); o += 4) { char b[12]; snprintf(b, sizeof b, "%08X ", in32(o)); h += b; }
        log("mcserv: function %X not done yet: in [%s]", fn, h.c_str());
        result(-1);
        return;
    }
    }
}

} // namespace ps2
