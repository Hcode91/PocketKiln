// PocketKiln - LZH (LHA) archives, as PC-98 games' installers ship their files: header levels 0, 1 and 2, the
// methods -lh0- (stored), -lh5-, -lh6- and -lh7- (LZSS with static Huffman blocks), CRC-16 checked.
// Written from the format's description (LHA's own documentation and Haruhiko Okumura's ar002 notes).
// SPDX-License-Identifier: MIT
#include "kiln/lzh.h"

#include <cstring>

namespace kiln {

namespace {

uint16_t crc16(const uint8_t* p, size_t n, uint16_t crc = 0) {
    static uint16_t table[256];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < 256; ++i) {
            uint16_t r = (uint16_t)i;
            for (int k = 0; k < 8; ++k) r = (r & 1) ? (uint16_t)((r >> 1) ^ 0xA001) : (uint16_t)(r >> 1);
            table[i] = r;
        }
        init = true;
    }
    for (size_t i = 0; i < n; ++i) crc = (uint16_t)(table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8));
    return crc;
}

struct Bits {
    const uint8_t* p; size_t n, pos = 0;   // pos in bits
    uint32_t peek(int k) const {
        uint32_t v = 0;
        for (int i = 0; i < k; ++i) {
            size_t b = pos + i;
            v = (v << 1) | ((b / 8 < n) ? ((p[b / 8] >> (7 - b % 8)) & 1) : 0);
        }
        return v;
    }
    uint32_t get(int k) { uint32_t v = peek(k); pos += k; return v; }
};

// A canonical Huffman code from code lengths (up to 16 bits); a code with one symbol and no bits is "only"
struct Huff {
    int only = -1;
    int first[18] = {}, count[18] = {}, base[18] = {};
    std::vector<int> sorted;
    bool build(const std::vector<uint8_t>& len) {
        only = -1;
        memset(count, 0, sizeof count);
        sorted.clear();
        for (uint8_t l : len) { if (l > 16) return false; ++count[l]; }
        count[0] = 0;
        int code = 0, idx = 0;
        for (int l = 1; l <= 16; ++l) {
            first[l] = code; base[l] = idx;
            for (size_t s = 0; s < len.size(); ++s) if (len[s] == l) sorted.push_back((int)s);
            idx += count[l];
            code = (code + count[l]) << 1;
        }
        return true;
    }
    int decode(Bits& b) const {
        if (only >= 0) return only;
        int code = 0;
        for (int l = 1; l <= 16; ++l) {
            code = (code << 1) | (int)b.get(1);
            if (code - first[l] < count[l]) return sorted[base[l] + code - first[l]];
        }
        return -1;
    }
};

bool read_pt_len(Bits& b, int nn, int nbit, int special, Huff& h) {
    int n = (int)b.get(nbit);
    if (n == 0) { h.only = (int)b.get(nbit); return true; }
    if (n > nn) return false;
    std::vector<uint8_t> len(nn, 0);
    int i = 0;
    while (i < n) {
        int c = (int)b.get(3);
        if (c == 7) while (b.get(1)) { ++c; if (c > 16) return false; }
        len[i++] = (uint8_t)c;
        if (i == special) {
            int z = (int)b.get(2);
            while (z-- > 0 && i < nn) len[i++] = 0;
        }
    }
    return h.build(len);
}

bool read_c_len(Bits& b, const Huff& pt, Huff& c_h) {
    const int NC = 510;
    int n = (int)b.get(9);
    if (n == 0) { c_h.only = (int)b.get(9); return true; }
    if (n > NC) return false;
    std::vector<uint8_t> len(NC, 0);
    int i = 0;
    while (i < n) {
        int c = pt.decode(b);
        if (c < 0) return false;
        if (c <= 2) {
            int z = c == 0 ? 1 : c == 1 ? (int)b.get(4) + 3 : (int)b.get(9) + 20;
            while (z-- > 0 && i < NC) len[i++] = 0;
        } else len[i++] = (uint8_t)(c - 2);
    }
    return c_h.build(len);
}

bool lh_decode(const uint8_t* src, size_t slen, std::vector<uint8_t>& out, size_t olen, int dicbit, std::string& err) {
    const int np = dicbit + 1, pbit = dicbit >= 15 ? 5 : 4;
    Bits b{src, slen};
    out.clear();
    out.reserve(olen);
    Huff c_h, p_h, pt;
    int block = 0;
    while (out.size() < olen) {
        if (block == 0) {
            if (b.pos / 8 >= slen) { err = "the data ends early"; return false; }
            block = (int)b.get(16);
            if (!read_pt_len(b, 19, 5, 3, pt) || !read_c_len(b, pt, c_h) || !read_pt_len(b, np, pbit, -1, p_h)) {
                err = "a damaged block";
                return false;
            }
            if (block == 0) block = 0x10000;
        }
        --block;
        int c = c_h.decode(b);
        if (c < 0) { err = "a damaged code"; return false; }
        if (c < 256) { out.push_back((uint8_t)c); continue; }
        size_t n = (size_t)(c - 256 + 3);
        int p = p_h.decode(b);
        if (p < 0) { err = "a damaged distance"; return false; }
        uint32_t dist = p > 1 ? (1u << (p - 1)) + b.get(p - 1) : (uint32_t)p;
        if (dist + 1 > out.size()) { err = "a distance before the start"; return false; }
        size_t from = out.size() - dist - 1;
        for (size_t k = 0; k < n && out.size() < olen; ++k) out.push_back(out[from + k]);
    }
    return true;
}

uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

}  // namespace

bool lzh_read(const std::vector<uint8_t>& a, std::vector<LzhEntry>& entries, std::string& err) {
    size_t pos = 0;
    while (pos + 22 <= a.size() && a[pos] != 0) {
        const uint8_t* h = &a[pos];
        int level = h[20];
        LzhEntry e;
        e.method.assign((const char*)h + 2, 5);
        uint32_t packed = u32(h + 7);
        e.size = u32(h + 11);
        size_t data;
        bool have_crc = false;
        auto ext = [&](size_t at, uint16_t next, size_t limit) -> bool {   // extended headers: name, folder
            while (next) {
                if (at + next > limit || next < 3) { err = "a damaged extended header"; return false; }
                uint8_t type = a[at];
                const char* d = (const char*)&a[at + 1];
                size_t dn = next - 3;
                if (type == 0x01) e.name.assign(d, dn);
                else if (type == 0x02) { e.dir.assign(d, dn); for (char& ch : e.dir) if ((uint8_t)ch == 0xFF) ch = '/'; }
                else if (type == 0x00 && dn >= 2) { e.crc = u16((const uint8_t*)d); have_crc = true; }
                at += next - 2;
                next = u16(&a[at]);
                at += 2;
            }
            return true;
        };
        if (level == 0 || level == 1) {
            size_t hsize = (size_t)h[0] + 2;
            int nl = h[21];
            if (pos + 22 + nl + 2 > a.size()) { err = "a damaged header"; return false; }
            e.name.assign((const char*)h + 22, nl);
            e.crc = u16(h + 22 + nl);
            have_crc = true;
            data = pos + hsize;
            if (level == 1) {
                uint16_t next = u16(h + hsize - 2);
                size_t at = data;
                size_t ext_bytes = 0;
                while (next) {
                    if (at + next > a.size() || next < 3) { err = "a damaged extended header"; return false; }
                    ext_bytes += next;
                    size_t here = at;
                    at += next;
                    uint16_t n2 = u16(&a[at - 2]);
                    if (!ext(here, next, a.size())) return false;
                    next = n2;
                }
                data = at;
                packed -= (uint32_t)ext_bytes;
            }
        } else if (level == 2) {
            size_t hsize = u16(h);
            e.crc = u16(h + 21);
            have_crc = true;
            if (!ext(pos + 26, u16(h + 24), pos + hsize)) return false;
            data = pos + hsize;
        } else {
            err = "an LZH header of level " + std::to_string(level);
            return false;
        }
        for (char& ch : e.name) if (ch == '\\' || (uint8_t)ch == 0xFF) ch = '/';
        if (!e.dir.empty() && e.dir.back() != '/') e.dir += '/';
        e.name = e.dir + e.name;
        if (data + packed > a.size()) { err = e.name + ": the archive is cut short"; return false; }
        e.offset = data;
        e.packed = packed;
        e.check_crc = have_crc;
        entries.push_back(e);
        pos = data + packed;
    }
    return true;
}

bool lzh_extract(const std::vector<uint8_t>& a, const LzhEntry& e, std::vector<uint8_t>& out, std::string& err) {
    const uint8_t* src = &a[e.offset];
    if (e.method == "-lh0-" || e.method == "-lz4-") out.assign(src, src + e.packed);
    else if (e.method == "-lh5-" || e.method == "-lh6-" || e.method == "-lh7-") {
        int dicbit = e.method[3] == '5' ? 13 : e.method[3] == '6' ? 15 : 16;
        if (!lh_decode(src, e.packed, out, e.size, dicbit, err)) { err = e.name + ": " + err; return false; }
    } else if (e.method == "-lhd-") { out.clear(); return true; }   // a folder
    else { err = e.name + ": the method " + e.method + " isn't supported"; return false; }
    if (out.size() != e.size) { err = e.name + ": the wrong size"; return false; }
    if (e.check_crc && crc16(out.data(), out.size()) != e.crc) { err = e.name + ": the CRC doesn't match"; return false; }
    return true;
}

} // namespace kiln
