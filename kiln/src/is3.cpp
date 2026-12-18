// PocketKiln - InstallShield 3 installer reader (see include/kiln/is3.h).
// SPDX-License-Identifier: MIT
#include "kiln/is3.h"

#include <dirent.h>
#include <fnmatch.h>
#include <sys/stat.h>

#include <strings.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>

extern "C" {
#include "blast.h"
}

namespace kiln {
namespace {

struct Entry { std::string group, name; uint32_t size, packed; uint64_t offset; };

uint16_t u16(const std::vector<uint8_t>& d, size_t p) { return p + 2 <= d.size() ? d[p] | d[p + 1] << 8 : 0; }
uint32_t u32(const std::vector<uint8_t>& d, size_t p) { return p + 4 <= d.size() ? u16(d, p) | (uint32_t)u16(d, p + 2) << 16 : 0; }

// The archive's directory and file tables, read from [d] (the whole archive from its signature on).
bool read_tables(const std::vector<uint8_t>& d, uint64_t base, uint64_t limit, std::vector<Entry>& out) {
    uint16_t nfiles = u16(d, 0xc), ndirs = u16(d, 0x31);
    uint32_t dirs_at = u32(d, 0x29), files_at = u32(d, 0x33);
    if (!nfiles || !ndirs || dirs_at >= d.size() || files_at >= d.size()) return false;
    std::vector<std::string> dirs;
    size_t p = dirs_at;
    for (unsigned i = 0; i < ndirs; ++i) {
        uint16_t esz = u16(d, p + 2), nl = u16(d, p + 4);
        if (!esz || p + 6 + nl > d.size()) return false;
        dirs.emplace_back((const char*)&d[p + 6], nl);
        p += esz;
    }
    p = files_at;
    for (unsigned i = 0; i < nfiles; ++i) {
        if (p + 0x1e > d.size()) return false;
        uint16_t di = u16(d, p + 1), esz = u16(d, p + 0x17);
        uint8_t nl = d[p + 0x1d];
        if (!esz || di >= dirs.size() || p + 0x1e + nl > d.size()) return false;
        Entry e{dirs[di], std::string((const char*)&d[p + 0x1e], nl), u32(d, p + 3), u32(d, p + 7), base + u32(d, p + 0xb)};
        if (e.offset + e.packed > limit || e.name.empty() || e.name.find('/') != std::string::npos || e.name == ".." ) return false;
        out.push_back(e);
        p += esz;
    }
    return true;
}

// The game's archive: of the archives in the setup .exe, the one with the most data.
bool find_archive(const std::string& path, std::vector<Entry>& best, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { err = "Couldn't open the installer"; return false; }
    std::fseek(f, 0, SEEK_END);
    long size = std::ftell(f);
    std::vector<uint8_t> buf(1 << 20);
    uint64_t best_bytes = 0;
    static const uint8_t sig[4] = {0x13, 0x5D, 0x65, 0x8C};
    for (long at = 0; at < size; at += (long)buf.size() - 3) {
        std::fseek(f, at, SEEK_SET);
        size_t n = std::fread(buf.data(), 1, buf.size(), f);
        for (size_t i = 0; i + 4 <= n; ++i) {
            if (std::memcmp(&buf[i], sig, 4)) continue;
            // the tables are at the archive's end: read everything from here (capped: they are small and near the end)
            uint64_t base = at + i;
            std::vector<uint8_t> hdr(0x40);
            std::fseek(f, (long)base, SEEK_SET);
            if (std::fread(hdr.data(), 1, hdr.size(), f) != hdr.size()) continue;
            uint32_t dirs_at = u32(hdr, 0x29);
            if (dirs_at < 0x40 || base + dirs_at >= (uint64_t)size) continue;
            uint64_t tbl = std::min<uint64_t>((uint64_t)size - base - dirs_at, 4u << 20);
            std::vector<uint8_t> d(dirs_at + tbl);
            std::memcpy(d.data(), hdr.data(), hdr.size());
            std::fseek(f, (long)(base + dirs_at), SEEK_SET);
            if (std::fread(&d[dirs_at], 1, tbl, f) != tbl) continue;
            std::vector<Entry> e;
            if (!read_tables(d, base, (uint64_t)size, e)) continue;
            uint64_t bytes = 0;
            for (auto& x : e) bytes += x.size;
            if (bytes > best_bytes) { best_bytes = bytes; best = std::move(e); }
            std::fseek(f, at, SEEK_SET);
        }
        if (n < buf.size()) break;
    }
    std::fclose(f);
    if (best.empty()) { err = "This isn't an InstallShield 3 installer PocketKiln can read"; return false; }
    return true;
}

struct In { FILE* f; uint32_t left; uint8_t buf[65536]; };
unsigned blast_in(void* h, unsigned char** b) {
    In* in = (In*)h;
    unsigned n = (unsigned)std::fread(in->buf, 1, std::min<uint32_t>(in->left, sizeof in->buf), in->f);
    in->left -= n;
    *b = in->buf;
    return n;
}
struct Out { FILE* f; uint64_t written; };
int blast_out(void* h, unsigned char* b, unsigned n) {
    Out* o = (Out*)h;
    o->written += n;
    return std::fwrite(b, 1, n, o->f) != n;
}

std::string lower(std::string s) { for (auto& c : s) c = (char)std::tolower((unsigned char)c); return s; }

bool mkdirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i)
        if (i == path.size() || path[i] == '/') {
            std::string p = path.substr(0, i);
            if (mkdir(p.c_str(), 0755) && errno != EEXIST) return false;
        }
    return true;
}

// The name a file already has in [dir] if one matches [name] without regard to case, else [name].
std::string existing_name(const std::string& dir, const std::string& name) {
    DIR* d = opendir(dir.c_str());
    if (!d) return name;
    std::string got = name;
    while (dirent* e = readdir(d))
        if (strcasecmp(e->d_name, name.c_str()) == 0) { got = e->d_name; break; }
    closedir(d);
    return got;
}

} // namespace

bool is3_list(const std::string& setup_exe, std::vector<Is3File>& files, std::string& err) {
    std::vector<Entry> e;
    if (!find_archive(setup_exe, e, err)) return false;
    for (auto& x : e) files.push_back({x.group, x.name, x.size});
    return true;
}

bool is3_extract(const std::string& setup_exe, const std::string& out_dir, const std::map<std::string, std::string>& groups,
                 const std::vector<std::string>& keep, std::string& err,
                 const std::function<bool(uint64_t, uint64_t, const std::string&)>& progress) {
    std::vector<Entry> e;
    if (!find_archive(setup_exe, e, err)) return false;
    uint64_t total = 0, done = 0;
    for (auto& x : e) total += x.size;
    FILE* f = std::fopen(setup_exe.c_str(), "rb");
    if (!f) { err = "Couldn't open the installer"; return false; }
    bool ok = true;
    for (auto& x : e) {
        std::string sub = x.group;
        for (auto& c : sub) if (c == '\\') c = '/';
        auto g = groups.find(x.group);
        if (g != groups.end()) sub = g->second;
        if (sub.find("..") != std::string::npos) { err = "Bad folder in the installer"; ok = false; break; }
        std::string dir = sub.empty() ? out_dir : out_dir + "/" + sub;
        if (!mkdirs(dir)) { err = "Couldn't make " + dir; ok = false; break; }
        std::string name = existing_name(dir, x.name), path = dir + "/" + name;
        std::string rel = lower(sub.empty() ? name : sub + "/" + name);
        struct stat st;
        bool kept = false;
        if (stat(path.c_str(), &st) == 0)
            for (auto& k : keep) if (fnmatch(k.c_str(), rel.c_str(), 0) == 0) { kept = true; break; }
        if (!kept) {
            std::string tmp = path + ".part";
            FILE* o = std::fopen(tmp.c_str(), "wb");
            if (!o) { err = "Couldn't write " + path; ok = false; break; }
            std::fseek(f, (long)x.offset, SEEK_SET);
            In in{f, x.packed, {}};
            Out out{o, 0};
            int r = x.packed ? blast(blast_in, &in, blast_out, &out, nullptr, nullptr) : 0;
            std::fclose(o);
            if (r || out.written != x.size) {
                std::remove(tmp.c_str());
                err = "Couldn't unpack " + x.name + " (the installer may be damaged)";
                ok = false;
                break;
            }
            if (std::rename(tmp.c_str(), path.c_str())) { err = "Couldn't write " + path; ok = false; break; }
        }
        done += x.size;
        if (progress && !progress(done, total, x.name)) { err = "Cancelled"; ok = false; break; }
    }
    std::fclose(f);
    return ok;
}

} // namespace kiln
