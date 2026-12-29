// PocketKiln - Wii U RPX/RPL files (see rpl.h).
// SPDX-License-Identifier: MIT
#include "kiln/rpl.h"

#include <zlib.h>

#include <cstring>
#include <fstream>
#include <iterator>

namespace kiln {
namespace {
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
enum : uint32_t { SHT_SYMTAB = 2, SHT_RELA = 4, SHT_NOBITS = 8, SHT_EXPORTS = 0x80000001, SHT_IMPORTS = 0x80000002, SHT_FILEINFO = 0x80000004,
                  SHF_DEFLATED = 0x08000000 };
}

bool Rpl::load(const std::string& path, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "can't open " + path; return false; }
    return load(std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {}), err);
}

bool Rpl::load(const std::vector<uint8_t>& b, std::string& err) {
    if (b.size() < 52 || memcmp(b.data(), "\x7f" "ELF", 4) != 0) { err = "not a decrypted Wii U executable"; return false; }
    if (b[4] != 1 || b[5] != 2 || be16(&b[16]) != 0xFE01 || be16(&b[18]) != 20) { err = "not a Wii U executable (RPX/RPL)"; return false; }
    entry = be32(&b[24]);
    uint32_t shoff = be32(&b[32]), n = be16(&b[48]), strx = be16(&b[50]);
    if (n == 0 || strx >= n || shoff > b.size() || (uint64_t)n * 40 > b.size() - shoff) { err = "damaged section table"; return false; }
    std::vector<uint32_t> names(n), links(n), infos(n);
    secs.assign(n, {});
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t* h = &b[shoff + 40 * i];
        RplSection& s = secs[i];
        names[i] = be32(h); s.type = be32(h + 4); s.flags = be32(h + 8); s.va = be32(h + 12);
        uint32_t off = be32(h + 16), size = be32(h + 20);
        links[i] = be32(h + 24); infos[i] = be32(h + 28);
        s.size = size;
        if (s.type == SHT_NOBITS || size == 0 || off == 0) continue;
        if (off > b.size() || size > b.size() - off) { err = "a section goes past the end of the file"; return false; }
        if (s.flags & SHF_DEFLATED) {
            if (size < 4) { err = "damaged packed section"; return false; }
            uint32_t full = be32(&b[off]);
            if (full > 512u << 20) { err = "damaged packed section"; return false; }
            s.data.resize(full);
            uLongf got = full;
            if (full && (uncompress(s.data.data(), &got, &b[off + 4], size - 4) != Z_OK || got != full)) { err = "a packed section doesn't unpack"; return false; }
            s.size = full;
        } else s.data.assign(b.begin() + off, b.begin() + off + size);
    }
    auto str = [&](uint32_t sec, uint32_t o) -> std::string {
        if (sec >= n) return "";
        const auto& d = secs[sec].data;
        std::string r;
        for (; o < d.size() && d[o]; ++o) r += (char)d[o];
        return r;
    };
    for (uint32_t i = 0; i < n; ++i) secs[i].name = str(strx, names[i]);
    struct Sym { uint32_t name, value; uint16_t shndx; uint8_t type; };
    std::map<uint32_t, std::vector<Sym>> syms;
    for (uint32_t i = 0; i < n; ++i) {
        const RplSection& s = secs[i];
        if (s.name == ".text") { text_start = s.va; text_end = s.va + s.size; }
        if (s.type == SHT_FILEINFO && s.data.size() >= 0x44) { sda = be32(&s.data[0x24]); sda2 = be32(&s.data[0x28]); }
        if (s.type == SHT_EXPORTS && !s.data.empty()) {
            uint32_t cnt = be32(&s.data[0]);
            for (uint32_t k = 0; k < cnt && 8 + 8 * (k + 1) <= s.data.size(); ++k) {
                uint32_t v = be32(&s.data[8 + 8 * k]), o = be32(&s.data[12 + 8 * k]) & 0x7FFFFFFF;
                std::string nm;
                for (; o < s.data.size() && s.data[o]; ++o) nm += (char)s.data[o];
                exports[nm] = v;
            }
        }
        if (s.type != SHT_SYMTAB) continue;
        auto& v = syms[i];
        for (size_t k = 0; k + 16 <= s.data.size(); k += 16) {
            const uint8_t* p = &s.data[k];
            v.push_back({be32(p), be32(p + 4), be16(p + 14), (uint8_t)(p[12] & 15)});
            const Sym& y = v.back();
            if (y.shndx < n && secs[y.shndx].type == SHT_IMPORTS && y.type != 3 && y.name) {
                RplImport im;
                const std::string& sn = secs[y.shndx].name;   // ".fimport_gx2"
                im.data = sn.compare(0, 9, ".dimport_") == 0;
                im.module = sn.size() > 9 ? sn.substr(9) : sn;
                im.name = str(links[i], y.name);
                im.va = y.value;
                if (im.name != sn) imports.push_back(im);
            }
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        const RplSection& s = secs[i];
        if (s.type != SHT_RELA || !syms.count(links[i])) continue;
        const auto& v = syms[links[i]];
        for (size_t k = 0; k + 12 <= s.data.size(); k += 12) {
            uint32_t info = be32(&s.data[k + 4]), y = info >> 8;
            if (y >= v.size() || !(info & 0xFF)) continue;
            RplReloc rl{be32(&s.data[k]), (uint8_t)info, v[y].value + be32(&s.data[k + 8])};
            relocs.push_back(rl);
            // The file is linked for its own addresses, but where an import ends up is left to the console's loader:
            // here it stays where the file lists it.
            if (v[y].shndx >= n || secs[v[y].shndx].type != SHT_IMPORTS) continue;
            uint32_t t = rl.target;
            uint8_t* p = nullptr;
            for (auto& q : secs)
                if (q.va && q.va < 0xC0000000u && !q.data.empty() && rl.va >= q.va && rl.va - q.va + 4 <= q.data.size()) p = &q.data[rl.va - q.va];
            if (!p) continue;
            auto half = [&](uint32_t h) { p[0] = (uint8_t)(h >> 8); p[1] = (uint8_t)h; };
            if (rl.type == 1) { half(t >> 16); p[2] = (uint8_t)(t >> 8); p[3] = (uint8_t)t; }   // ADDR32
            else if (rl.type == 4) half(t);                                                      // ADDR16_LO
            else if (rl.type == 5) half(t >> 16);                                                // ADDR16_HI
            else if (rl.type == 6) half((t + 0x8000) >> 16);                                     // ADDR16_HA
        }
    }
    if (text_end == text_start) { err = "no code in it"; return false; }
    return true;
}

const uint8_t* Rpl::ptr(uint32_t va, uint32_t len) const {
    for (auto& s : secs)
        if (s.va && !s.data.empty() && va >= s.va && va - s.va < s.data.size() && len <= s.data.size() - (va - s.va)) return &s.data[va - s.va];
    return nullptr;
}
uint32_t Rpl::u32(uint32_t va) const { const uint8_t* p = ptr(va, 4); return p ? be32(p) : 0; }

} // namespace kiln
