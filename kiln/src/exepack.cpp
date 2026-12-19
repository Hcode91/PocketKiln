// PocketKiln - unpacking DOS programs packed with Microsoft EXEPACK (PC-98 games' engines, such as Mink's AVS96):
// the program as it was, an MZ file with its relocations, for the 16-bit recompiler.
//
// The format (as public descriptions of it give it): the packed image runs from the start up to the unpacker at
// CS:0, whose header holds the real IP, CS, SP, SS, the unpacked size in paragraphs and "RB". The image is unpacked
// from its end backwards: a command byte (0xB0 fill / 0xB2 copy, bit 0 set on the last), a 16-bit length, then a fill
// byte or the bytes to copy. The relocations follow the unpacker's "Packed file is corrupt" message: for each of 16
// 64 KB parts, a count and that many offsets.
// SPDX-License-Identifier: MIT
#include "kiln/exepack.h"

#include <cstring>

namespace kiln {

namespace {
uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
void put16(std::vector<uint8_t>& v, size_t at, uint32_t x) { v[at] = (uint8_t)x; v[at + 1] = (uint8_t)(x >> 8); }
}

bool exepack_packed(const std::vector<uint8_t>& exe) {
    if (exe.size() < 0x40 || exe[0] != 'M' || exe[1] != 'Z') return false;
    size_t hdr = (size_t)u16(&exe[8]) * 16, at = hdr + (size_t)u16(&exe[0x16]) * 16;
    return u16(&exe[0x14]) == 0x10 || u16(&exe[0x14]) == 0x12
               ? at + 18 <= exe.size() && (u16(&exe[at + 14]) == 0x4252 || u16(&exe[at + 16]) == 0x4252)
               : false;
}

bool exepack_unpack(const std::vector<uint8_t>& exe, std::vector<uint8_t>& out, std::string& err) {
    if (!exepack_packed(exe)) { err = "not an EXEPACK file"; return false; }
    const size_t hdr = (size_t)u16(&exe[8]) * 16;
    const size_t file_end = u16(&exe[4]) * (size_t)512 - (u16(&exe[2]) ? 512 - u16(&exe[2]) : 0);
    std::vector<uint8_t> img(exe.begin() + (long)hdr, exe.begin() + (long)std::min(exe.size(), std::max(file_end, hdr)));
    const size_t xo = (size_t)u16(&exe[0x16]) * 16;
    if (xo + 18 > img.size()) { err = "the unpacker is cut short"; return false; }
    const uint8_t* h = &img[xo];
    const bool skip = u16(h + 16) == 0x4252;   // the 18-byte header has a skip length before "RB"
    uint16_t rip = u16(h), rcs = u16(h + 2), xsize = u16(h + 6), rsp = u16(h + 8), rss = u16(h + 10), dlen = u16(h + 12);
    size_t skip_len = skip ? u16(h + 14) : 1;
    const size_t packed_end = xo - (skip_len - 1) * 16;
    std::vector<uint8_t> buf(std::max((size_t)dlen * 16, xo) + 16, 0);
    memcpy(buf.data(), img.data(), xo);
    size_t src = packed_end, dst = (size_t)dlen * 16;
    for (int k = 0; k < 16 && src > 0 && buf[src - 1] == 0xFF; ++k) --src;
    for (;;) {
        if (src < 3) { err = "the packed data is damaged"; return false; }
        uint8_t cmd = buf[--src];
        size_t len = (size_t)buf[src - 1] << 8 | buf[src - 2];
        src -= 2;
        if ((cmd & 0xFE) == 0xB0) {
            if (src < 1 || dst < len) { err = "the packed data is damaged"; return false; }
            uint8_t fill = buf[--src];
            dst -= len;
            memset(&buf[dst], fill, len);
        } else if ((cmd & 0xFE) == 0xB2) {
            if (src < len || dst < len) { err = "the packed data is damaged"; return false; }
            for (size_t i = 0; i < len; ++i) buf[--dst] = buf[--src];
        } else {
            err = "the packed data is damaged (command " + std::to_string(cmd) + ")";
            return false;
        }
        if (cmd & 1) break;
    }
    // the relocations, after the unpacker's message
    if (xo + xsize > img.size()) { err = "the unpacker is cut short"; return false; }
    static const char msg[] = "Packed file is corrupt";
    const uint8_t* stub = &img[xo];
    const uint8_t* m = nullptr;
    for (size_t i = 0; i + sizeof msg - 1 <= xsize; ++i)
        if (memcmp(stub + i, msg, sizeof msg - 1) == 0) { m = stub + i + sizeof msg - 1; break; }
    if (!m) { err = "the relocations weren't found"; return false; }
    std::vector<std::pair<uint16_t, uint16_t>> rel;   // (segment, offset)
    const uint8_t* p = m;
    const uint8_t* end = stub + xsize;
    for (int part = 0; part < 16; ++part) {
        if (p + 2 > end) { err = "the relocations are cut short"; return false; }
        uint16_t n = u16(p);
        p += 2;
        if (p + 2 * (size_t)n > end) { err = "the relocations are cut short"; return false; }
        for (uint16_t k = 0; k < n; ++k, p += 2) rel.push_back({(uint16_t)(part * 0x1000), u16(p)});
    }
    // the program: trailing zeros (its uninitialised data) left to the header's minimum allocation
    size_t size = (size_t)dlen * 16;
    while (size > 0 && buf[size - 1] == 0) --size;
    size = (size + 15) & ~(size_t)15;
    const size_t extra = (size_t)dlen * 16 - size;
    const size_t new_hdr = ((0x1C + 4 * rel.size()) + 15) & ~(size_t)15;
    const size_t total = new_hdr + size;
    out.assign(total, 0);
    out[0] = 'M'; out[1] = 'Z';
    put16(out, 2, (uint32_t)(total % 512));
    put16(out, 4, (uint32_t)((total + 511) / 512));
    put16(out, 6, (uint32_t)rel.size());
    put16(out, 8, (uint32_t)(new_hdr / 16));
    // the memory the packed program reserved (its image + its minimum), less the unpacked image, and at least the
    // unpacked program's own zeroed data
    uint32_t total_paras = (uint32_t)((img.size() + 15) / 16) + u16(&exe[0x0A]);
    uint32_t minalloc = total_paras > size / 16 ? total_paras - (uint32_t)(size / 16) : 0;
    if (minalloc < (extra + 15) / 16) minalloc = (uint32_t)((extra + 15) / 16);
    put16(out, 0x0A, minalloc > 0xFFFF ? 0xFFFF : minalloc);
    put16(out, 0x0C, u16(&exe[0x0C]));
    put16(out, 0x0E, rss);
    put16(out, 0x10, rsp);
    put16(out, 0x14, rip);
    put16(out, 0x16, rcs);
    put16(out, 0x18, 0x1C);
    for (size_t i = 0; i < rel.size(); ++i) { put16(out, 0x1C + 4 * i, rel[i].second); put16(out, 0x1E + 4 * i, rel[i].first); }
    memcpy(&out[new_hdr], buf.data(), size);
    return true;
}

} // namespace kiln
