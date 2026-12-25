// PocketKiln - InstallShield 5 cabinets (see include/kiln/is5.h). The file starts with "ISc(", then the version and where
// the descriptor is; the descriptor lists the directories and files, the file groups (a range of files each) and the
// components (the groups each installs and the folder they go to, "<TARGETDIR>\Sounds"). A compressed file is a run of
// raw deflate pieces, each after its 16-bit size.
// SPDX-License-Identifier: MIT
#include "kiln/is5.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <sys/stat.h>
#include <vector>
#include <zlib.h>

namespace kiln {
namespace {

struct Reader {
    FILE* f = nullptr;
    uint64_t size = 0;
    std::vector<uint8_t> d;   // the descriptor
    ~Reader() { if (f) std::fclose(f); }
    uint32_t u32(uint64_t o) const { uint32_t v = 0; if (o + 4 <= d.size()) std::memcpy(&v, &d[o], 4); return v; }
    uint16_t u16(uint64_t o) const { uint16_t v = 0; if (o + 2 <= d.size()) std::memcpy(&v, &d[o], 2); return v; }
    std::string str(uint64_t o) const { std::string s; while (o < d.size() && d[o]) s += (char)d[o++]; return s; }
    bool open(const std::string& path) {
        f = std::fopen(path.c_str(), "rb");
        uint32_t h[5];
        if (!f || std::fread(h, 4, 5, f) != 5 || h[0] != 0x28635349) return false;
        std::fseek(f, 0, SEEK_END);
        size = (uint64_t)ftello(f);
        uint32_t major = (h[1] >> 12) & 15, kind = h[1] >> 24;
        if (kind != 1 || major > 5) return false;   // (later ones are laid out differently)
        if (h[4] < 0x300 || h[4] > (64u << 20) || (uint64_t)h[3] + h[4] > size) return false;   // the descriptor is in a data1.hdr of its own
        d.resize(h[4]);
        fseeko(f, h[3], SEEK_SET);
        if (std::fread(d.data(), 1, d.size(), f) != d.size()) return false;
        uint64_t need = (uint64_t)u32(0x0C) + u32(0x14);   // its list of files can lie past what its size says
        if (need > d.size()) {
            if (need > (64u << 20) || h[3] + need > size) return false;
            d.resize((size_t)need);
            fseeko(f, h[3], SEEK_SET);
            if (std::fread(d.data(), 1, d.size(), f) != d.size()) return false;
        }
        return true;
    }
};

std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// a path below the game's folder: with / and nothing that leaves it
bool clean(std::string& p) {
    std::replace(p.begin(), p.end(), '\\', '/');
    std::string out;
    for (size_t i = 0; i <= p.size();) {
        size_t e = std::min(p.find('/', i), p.size());
        std::string part = p.substr(i, e - i);
        if (part == ".." || part.find(':') != std::string::npos) return false;
        if (!part.empty() && part != ".") out += (out.empty() ? "" : "/") + part;
        i = e + 1;
    }
    p = out;
    return true;
}

}  // namespace

bool is5_is(const std::string& cab) { Reader r; return r.open(cab); }

std::string is5_extract(const std::string& cab, const std::string& out_dir, const std::function<void(uint64_t, uint64_t)>& progress) {
    Reader r;
    if (!r.open(cab)) return "This isn't an InstallShield 5 cabinet PocketKiln can read";
    uint32_t table = r.u32(0x0C), ndirs = r.u32(0x1C), nfiles = r.u32(0x28);
    if (ndirs > 65536 || nfiles > 1000000 || (uint64_t)table + 4ull * (ndirs + nfiles) > r.d.size()) return "the installer's file list is damaged";
    auto entry = [&](uint32_t i) { return (uint64_t)table + r.u32(table + 4ull * i); };

    // where each file group goes
    std::map<std::string, std::string> to;
    for (int k = 0; k < 71; ++k) {
        int guard = 0;
        for (uint32_t o = r.u32(0x15A + 4 * k); o && guard < 4096; o = r.u32(o + 8), ++guard) {
            uint32_t c = r.u32(o + 4), n = r.u16(c + 0x70), list = r.u32(c + 0x72);
            for (uint32_t g = 0; g < n; ++g) to[r.str(r.u32(list + 4ull * g))] = r.str(r.u32(c + 0x1C));
        }
    }
    struct File { uint32_t at, size, packed; bool deflated; std::string path; };
    std::vector<File> files;
    uint64_t total = 0, done = 0;
    for (int k = 0; k < 71; ++k) {
        int guard = 0;
        for (uint32_t o = r.u32(0x3E + 4 * k); o && guard < 4096; o = r.u32(o + 8), ++guard) {
            std::string dest = to[r.str(r.u32(o))];
            if (lower(dest).rfind("<targetdir>", 0) != 0) continue;
            dest = dest.substr(11);
            uint32_t g = r.u32(o + 4), first = r.u32(g + 0x4C), last = r.u32(g + 0x50);
            for (uint32_t i = first; i <= last && i < nfiles; ++i) {
                uint64_t p = entry(ndirs + i);
                uint32_t dir = r.u32(p + 4);
                uint16_t flags = r.u16(p + 8);
                File f;
                f.size = r.u32(p + 10); f.packed = r.u32(p + 14); f.at = r.u32(p + 38); f.deflated = flags & 4;
                if ((flags & 8) || !f.at) continue;   // (removed from the installer)
                if (flags & 1) return "the installer is in several parts (data2.cab and on), which PocketKiln doesn't read";
                if (flags & 2) return "the installer's files are scrambled in a way PocketKiln doesn't read";
                f.path = dest + "\\" + (dir < ndirs ? r.str(entry(dir)) : "") + "\\" + r.str(table + (uint64_t)r.u32(p));
                if (!clean(f.path) || f.path.empty()) continue;
                total += f.size;
                files.push_back(f);
            }
        }
    }
    if (files.empty()) return "the installer has no files for the game's folder";

    std::vector<uint8_t> in, out(1 << 18);
    for (auto& f : files) {
        std::string p = out_dir + "/" + f.path;
        for (size_t s = out_dir.size(); (s = p.find('/', s + 1)) != std::string::npos;) ::mkdir(p.substr(0, s).c_str(), 0775);
        FILE* w = std::fopen(p.c_str(), "wb");
        if (!w) return "can't write " + f.path;
        fseeko(r.f, f.at, SEEK_SET);
        uint64_t left = f.deflated ? f.packed : f.size, wrote = 0;
        bool ok = true;
        while (ok && left) {
            if (!f.deflated) {
                in.resize((size_t)std::min<uint64_t>(left, 1 << 18));
                ok = std::fread(in.data(), 1, in.size(), r.f) == in.size() && std::fwrite(in.data(), 1, in.size(), w) == in.size();
                left -= in.size(); wrote += in.size();
                continue;
            }
            uint8_t h[2];
            if (left < 2 || std::fread(h, 1, 2, r.f) != 2) { ok = false; break; }
            uint32_t n = h[0] | h[1] << 8;
            left -= 2;
            if (!n || n > left) { ok = false; break; }
            in.resize(n);
            if (std::fread(in.data(), 1, n, r.f) != n) { ok = false; break; }
            left -= n;
            z_stream z{};
            if (inflateInit2(&z, -15) != Z_OK) { ok = false; break; }
            z.next_in = in.data(); z.avail_in = n;
            int st = Z_OK;
            while (st == Z_OK) {
                z.next_out = out.data(); z.avail_out = (uInt)out.size();
                st = inflate(&z, Z_NO_FLUSH);
                size_t got = out.size() - z.avail_out;
                if (got && std::fwrite(out.data(), 1, got, w) != got) st = Z_ERRNO;
                wrote += got;
                if (wrote > f.size || (st == Z_OK && !got && !z.avail_in)) break;
            }
            inflateEnd(&z);
            ok = st == Z_STREAM_END;
        }
        ok = std::fclose(w) == 0 && ok && wrote == f.size;
        if (!ok) return "can't unpack " + f.path + " (the installer is damaged, or there isn't enough space)";
        done += f.size;
        if (progress) progress(done, total);
    }
    return "";
}

}  // namespace kiln
