// PocketKiln - unpacking UPX-packed 32-bit Windows PE files.
//
// The steps and formats follow UPX's own unpacker (src/pefile.cpp, packer_r.cpp, filter/cto.h in
// https://github.com/upx/upx, GPL-2.0-or-later), written again here for PocketKiln:
//  - the pack header ("UPX!", 32 bytes) sits near the start of the second section's data; the compressed image
//    follows it
//  - the image decompresses (NRV2B/NRV2D/NRV2E, 32-bit little-endian bit buffers) to the sections' contents from the
//    first section's address on; its last 4 bytes give where the original PE header and section table are kept in it,
//    followed by the import and relocation information
//  - a call/jump filter turned E8/E9 targets into absolute big-endian values: undone over the code
//  - imports are rebuilt from UPX's compact list (DLL names are in the packed file's third section, kept uncompressed)
//  - relocations are a delta-encoded list of offsets whose 32-bit values were stored big-endian and relative
//  - the export directory, kept uncompressed in the third section, is copied back to its place
// SPDX-License-Identifier: GPL-2.0-or-later
#include "kiln/upx.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <map>

namespace kiln {

namespace {

uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3]; }
void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
void put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
uint32_t align_up(uint32_t v, uint32_t a) { return a ? (v + a - 1) / a * a : v; }

struct Fail { std::string why; };
[[noreturn]] void fail(const std::string& why) { throw Fail{why}; }

// ---- NRV decompression (32-bit little-endian bit buffers)
struct Bits {
    const uint8_t* src; size_t len, pos = 0;
    uint32_t bb = 0; int bc = 0;
    int bit() {
        if (bc == 0) {
            if (pos + 4 > len) fail("compressed data ends early");
            bb = le32(src + pos); pos += 4; bc = 32;
        }
        return (int)((bb >> --bc) & 1);
    }
    uint8_t byte() { if (pos >= len) fail("compressed data ends early"); return src[pos++]; }
};

void nrv(int method, const uint8_t* src, size_t slen, std::vector<uint8_t>& dst, size_t dlen) {
    dst.assign(dlen, 0);
    Bits b{src, slen};
    size_t olen = 0;
    uint32_t last_off = 1;
    auto copy = [&](uint32_t off, uint32_t n) {
        if (off == 0 || off > olen || olen + n > dlen) fail("compressed data is corrupt");
        for (uint32_t k = 0; k < n; ++k, ++olen) dst[olen] = dst[olen - off];
    };
    for (;;) {
        while (b.bit()) { if (olen >= dlen) fail("compressed data is corrupt"); dst[olen++] = b.byte(); }
        uint32_t off = 1, len = 0;
        if (method == 2) {   // NRV2B
            do { off = off * 2 + b.bit(); } while (!b.bit());
            if (off == 2) off = last_off;
            else {
                off = (off - 3) * 256 + b.byte();
                if (off == 0xffffffffu) break;
                last_off = ++off;
            }
            len = b.bit(); len = len * 2 + b.bit();
            if (len == 0) { len = 1; do { len = len * 2 + b.bit(); } while (!b.bit()); len += 2; }
            len += off > 0xd00;
        } else {             // NRV2D (5), NRV2E (8)
            for (;;) {
                off = off * 2 + b.bit();
                if (b.bit()) break;
                off = (off - 1) * 2 + b.bit();
            }
            if (off == 2) { off = last_off; len = b.bit(); }
            else {
                off = (off - 3) * 256 + b.byte();
                if (off == 0xffffffffu) break;
                len = (off ^ 0xffffffffu) & 1;
                off >>= 1;
                last_off = ++off;
            }
            if (method == 5) {
                len = len * 2 + b.bit();
                if (len == 0) { len = 1; do { len = len * 2 + b.bit(); } while (!b.bit()); len += 2; }
            } else {
                if (len) len = 1 + b.bit();
                else if (b.bit()) len = 3 + b.bit();
                else { len = 1; do { len = len * 2 + b.bit(); } while (!b.bit()); len += 3; }
            }
            len += off > 0x500;
        }
        copy(off, len + 1);
    }
    if (olen != dlen) fail("compressed data is the wrong size");
}

// ---- the call/jump filters (cto32 e8/e9, big-endian targets): undone
void unfilter(int id, int cto, uint8_t* b, uint32_t size, uint32_t addvalue) {
    auto cond = [&](uint32_t x) {
        if (id == 0x24) return b[x] == 0xe8;
        if (id == 0x25) return b[x] == 0xe9;
        return b[x] == 0xe8 || b[x] == 0xe9;
    };
    const uint32_t ctov = (uint32_t)cto << 24;
    if (size < 5) return;
    for (uint32_t ic = 0; ic < size - 5; ic++)
        if (cond(ic) && b[ic + 1] == (uint8_t)cto) {
            uint32_t jc = be32(b + ic + 1);
            put32(b + ic + 1, jc - ic - 1 - addvalue - ctov);
            ic += 4;
        }
}

// PE32 header offsets (from "PE\0\0")
constexpr uint32_t H_OBJECTS = 6, H_FLAGS = 22, H_CODESIZE = 28, H_CODEBASE = 44, H_IMAGEBASE = 52, H_FILEALIGN = 60,
                   H_HEADERSIZE = 84, H_CHKSUM = 88, H_DDIR = 120, SIZEOF_OH = 248;
constexpr int DIR_EXPORT = 0, DIR_IMPORT = 1, DIR_BASERELOC = 5, DIR_BOUNDIMPORT = 11, DIR_IAT = 12;

}  // namespace

bool upx_packed(const std::vector<uint8_t>& f) {
    if (f.size() < 0x40 || f[0] != 'M' || f[1] != 'Z') return false;
    uint32_t pe = le32(&f[0x3c]);
    if ((uint64_t)pe + SIZEOF_OH + 40 > f.size() || memcmp(&f[pe], "PE\0\0", 4) != 0) return false;
    uint32_t sec = pe + 24 + le16(&f[pe + 20]);
    return sec + 8 <= f.size() && memcmp(&f[sec], "UPX", 3) == 0;
}

bool upx_unpack(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string& err) {
    try {
        if (!upx_packed(in)) fail("not a UPX-packed PE file");
        const uint32_t pe = le32(&in[0x3c]);
        if (le16(&in[pe + 24]) != 0x10b) fail("only 32-bit PE files are unpacked");
        const uint8_t* ih = &in[pe];
        const uint32_t iobjs = le16(ih + H_OBJECTS);
        const uint32_t isec_at = pe + 24 + le16(ih + 20);
        if (iobjs < 3 || isec_at + 40 * iobjs > in.size()) fail("unexpected sections");
        auto isec = [&](int k, int field) { return le32(&in[isec_at + 40 * k + field]); };   // 8 vsize, 12 vaddr, 16 size, 20 raw
        auto idir = [&](int d, int w) { return le32(ih + H_DDIR + 8 * d + 4 * w); };

        // the pack header
        uint32_t look = isec(1, 20) >= 64 ? isec(1, 20) - 64 : 0;
        uint32_t hdr = 0;
        bool found = false;
        for (uint32_t p = look; p + 32 <= in.size() && p < look + 1024; ++p)
            if (memcmp(&in[p], "UPX!", 4) == 0) { hdr = p; found = true; break; }
        if (!found) fail("no UPX pack header");
        const uint8_t* ph = &in[hdr];
        const int version = ph[4], format = ph[5], method = ph[6];
        if (version < 10) fail("UPX format " + std::to_string(version) + " is too old");
        if (format != 9) fail("not a win32/pe UPX file (format " + std::to_string(format) + ")");
        if (method != 2 && method != 5 && method != 8) fail("UPX compression method " + std::to_string(method) + " isn't supported");
        const uint32_t u_len = le32(ph + 16), c_len = le32(ph + 20);
        const int filter = ph[28], cto = ph[29];
        if ((uint64_t)hdr + 32 + c_len > in.size() || u_len < 8 || u_len > (256u << 20)) fail("bad UPX pack header");

        std::vector<uint8_t> obuf;
        nrv(method, &in[hdr + 32], c_len, obuf, u_len);

        // the original header and section table, kept in the image
        uint32_t skip = le32(&obuf[u_len - 4]);
        if ((uint64_t)skip + SIZEOF_OH > u_len) fail("bad header offset");
        std::vector<uint8_t> oh(obuf.begin() + skip, obuf.begin() + skip + SIZEOF_OH);
        skip += SIZEOF_OH;
        const uint32_t objs = le16(&oh[H_OBJECTS]);
        if (objs == 0 || (uint64_t)skip + 40 * objs > u_len) fail("bad section table");
        std::vector<uint8_t> osec(obuf.begin() + skip, obuf.begin() + skip + 40 * objs);
        skip += 40 * objs;
        auto os = [&](int k, int field) { return le32(&osec[40 * k + field]); };
        const uint32_t rvamin = os(0, 12);
        auto odir = [&](int d, int w) { return le32(&oh[H_DDIR + 8 * d + 4 * w]); };
        auto set_odir = [&](int d, int w, uint32_t v) { put32(&oh[H_DDIR + 8 * d + 4 * w], v); };
        // obuf bytes by RVA, checked
        auto at = [&](uint32_t rva, uint32_t n) -> uint8_t* {
            if (rva < rvamin || (uint64_t)(rva - rvamin) + n > obuf.size()) fail("an address outside the image");
            return &obuf[rva - rvamin];
        };
        // the third section, uncompressed: DLL names, the export directory, resources
        const uint32_t s2va = isec(2, 12), s2raw = isec(2, 20), s2size = isec(2, 16);
        if ((uint64_t)s2raw + s2size > in.size()) fail("the third section is cut short");
        auto in2 = [&](uint32_t rva, uint32_t n) -> const uint8_t* {
            if (rva < s2va || (uint64_t)(rva - s2va) + n > s2size) fail("an address outside the third section");
            return &in[s2raw + (rva - s2va)];
        };

        // the filter
        if (filter) {
            if (filter != 0x24 && filter != 0x25 && filter != 0x26) fail("UPX filter " + std::to_string(filter) + " isn't supported");
            const uint32_t codebase = le32(&oh[H_CODEBASE]), codesize = le32(&oh[H_CODESIZE]);
            unfilter(filter, cto, at(codebase, codesize), codesize, codebase - rvamin);
        }
        if (le16(ih + H_FLAGS) & 1) {   // relocations stripped
            put16(&oh[H_FLAGS], le16(&oh[H_FLAGS]) | 1);
            set_odir(DIR_BASERELOC, 0, 0); set_odir(DIR_BASERELOC, 1, 0);
        }
        uint32_t ei = skip;   // the extra information, in obuf
        auto ei32 = [&](uint32_t o) { if ((uint64_t)o + 4 > u_len) fail("extra information cut short"); return le32(&obuf[o]); };

        // imports
        if (odir(DIR_IMPORT, 0) != 0 && odir(DIR_IMPORT, 1) > 20) {
            const uint32_t imdata = ei32(ei), inamespos = ei32(ei + 4);
            ei += 8;
            const uint32_t my_import = idir(DIR_IMPORT, 0);   // the packed file's import data (third section)
            auto mi = [&](uint32_t off, uint32_t n) { return in2(my_import + off, n); };
            auto cstr_len = [&](const uint8_t* p, size_t max) { size_t n = 0; while (n < max && p[n]) ++n; if (n == max) fail("a name runs off"); return n; };
            // the DLL names' total size (they're laid out first, then the function names)
            uint32_t sdllnames = 0;
            uint32_t p = imdata;
            auto ob = [&](uint32_t o) -> uint8_t { if (o >= u_len) fail("import list cut short"); return obuf[o]; };
            for (; ei32(p) != 0;) {
                const uint8_t* dname = mi(ei32(p), 1);
                sdllnames += (uint32_t)cstr_len(dname, 256) + 1;
                for (p += 8; ob(p);) {
                    if (ob(p) == 1) p += 1 + (uint32_t)cstr_len(&obuf[p + 1], u_len - p - 1) + 1;
                    else if (ob(p) == 0xff) p += 3;
                    else p += 5;
                }
                ++p;
            }
            sdllnames = align_up(sdllnames, 2);
            uint32_t im = odir(DIR_IMPORT, 0);   // the import descriptors, by RVA
            uint32_t dllnames = inamespos, importednames = inamespos + sdllnames;
            const uint32_t importednames_start = importednames;
            for (p = imdata; ei32(p) != 0;) {
                const uint8_t* dname = mi(ei32(p), 1);
                const uint32_t dlen = (uint32_t)cstr_len(dname, 256);
                const uint32_t iat = ei32(p + 4) + rvamin;
                if (inamespos) {
                    memcpy(at(dllnames, dlen + 1), dname, dlen + 1);
                    put32(at(im + 12, 4), dllnames);
                    dllnames += dlen + 1;
                } else {
                    memcpy(at(le32(at(im + 12, 4)), dlen + 1), dname, dlen + 1);
                }
                put32(at(im + 16, 4), iat);
                uint32_t slot = iat;
                for (p += 8; ob(p); slot += 4) {
                    if (ob(p) == 1) {
                        ++p;
                        const uint32_t ilen = (uint32_t)cstr_len(&obuf[p], u_len - p) + 1;
                        if (inamespos) {
                            if ((importednames - importednames_start) & 1) importednames -= 1;
                            memcpy(at(importednames + 2, ilen), &obuf[p], ilen);
                            put32(at(slot, 4), importednames);
                            importednames += 2 + ilen;
                        } else {
                            memmove(at(le32(at(slot, 4)) + 2, ilen), &obuf[p], ilen);
                        }
                        p += ilen;
                    } else if (ob(p) == 0xff) {
                        put32(at(slot, 4), le16(&obuf[p + 1]) | 0x80000000u);
                        p += 3;
                    } else {
                        put32(at(slot, 4), le32(mi(ei32(p + 1), 4)));
                        p += 5;
                    }
                }
                put32(at(slot, 4), 0);
                ++p;
                im += 20;
            }
        }

        // relocations
        if (odir(DIR_BASERELOC, 0) && odir(DIR_BASERELOC, 1) && !(le16(&oh[H_FLAGS]) & 1)) {
            if (odir(DIR_BASERELOC, 1) == 8) {
                memcpy(at(odir(DIR_BASERELOC, 0), 8), "\0\0\0\0\x8\0\0\0", 8);
            } else {
                const uint32_t orig = ei32(ei);
                const uint8_t big = (ei + 4 < u_len) ? obuf[ei + 4] : 0;
                ei += 5;
                const uint32_t imagebase = le32(&oh[H_IMAGEBASE]);
                std::map<uint32_t, int> rel;   // RVA -> type
                uint32_t q = orig, pc = (uint32_t)-4;
                auto oq = [&](uint32_t o) -> uint8_t { if (o >= u_len) fail("relocations cut short"); return obuf[o]; };
                while (oq(q)) {
                    uint32_t delta;
                    if (oq(q) < 0xf0) delta = oq(q++);
                    else {
                        delta = (oq(q) & 0x0f) * 0x10000u + le16(&obuf[q + 1]);
                        q += 3;
                        if (delta == 0) { delta = ei32(q); q += 4; }
                    }
                    if ((int)delta < 4) fail("overlapping relocations");
                    pc += delta;
                    uint8_t* v = at(rvamin + pc, 4);
                    put32(v, be32(v) + imagebase + rvamin);
                    rel[rvamin + pc] = 3;   // HIGHLOW
                }
                ++q;
                if (big & 6) {   // 16-bit relocations: a zero-ended list (two lists when both kinds)
                    uint32_t r = q;
                    while (ei32(r)) { rel[ei32(r) + rvamin] = (big & 4) ? 2 : 1; r += 4; }
                    if ((big & 6) == 6) { r += 4; while (ei32(r)) { rel[ei32(r) + rvamin] = 1; r += 4; } }
                }
                // the standard table: a block per 4 KB page, entries (type << 12 | offset), padded to 4 bytes
                std::vector<uint8_t> t;
                for (auto it = rel.begin(); it != rel.end();) {
                    const uint32_t page = it->first & ~0xfffu;
                    std::vector<uint16_t> e;
                    for (; it != rel.end() && (it->first & ~0xfffu) == page; ++it) e.push_back((uint16_t)(it->second << 12 | (it->first & 0xfff)));
                    if (e.size() & 1) e.push_back(0);
                    size_t b = t.size();
                    t.resize(b + 8 + 2 * e.size());
                    put32(&t[b], page);
                    put32(&t[b + 4], (uint32_t)(8 + 2 * e.size()));
                    for (size_t k = 0; k < e.size(); ++k) put16(&t[b + 8 + 2 * k], e[k]);
                }
                memcpy(at(odir(DIR_BASERELOC, 0), (uint32_t)t.size()), t.data(), t.size());
                set_odir(DIR_BASERELOC, 1, (uint32_t)t.size());
            }
        }

        // exports: the directory in the third section, copied back to where it was (its own addresses moved with it)
        if (odir(DIR_EXPORT, 1) && odir(DIR_EXPORT, 0) != idir(DIR_EXPORT, 0)) {
            const uint32_t from = idir(DIR_EXPORT, 0), size = idir(DIR_EXPORT, 1), to = odir(DIR_EXPORT, 0);
            const uint8_t* src = in2(from, size);
            uint8_t* dst = at(to, size);
            memcpy(dst, src, size);
            const int32_t delta = (int32_t)(to - from);
            auto inside = [&](uint32_t rva) { return rva >= from && rva < from + size; };
            auto fix = [&](uint8_t* p) { uint32_t v = le32(p); if (inside(v)) put32(p, v + delta); };
            fix(dst + 12);   // the module's name
            const uint32_t nfun = le32(dst + 20), nnames = le32(dst + 24);
            fix(dst + 28); fix(dst + 32); fix(dst + 36);   // the tables
            auto table = [&](uint32_t rva, uint32_t n, uint32_t w) -> uint8_t* { return inside(rva) ? dst + (rva + delta - to) : (n ? at(rva, n * w) : nullptr); };
            if (uint8_t* f = table(le32(dst + 28), nfun, 4)) for (uint32_t k = 0; k < nfun; ++k) fix(f + 4 * k);   // forwarders
            if (uint8_t* n = table(le32(dst + 32), nnames, 4)) for (uint32_t k = 0; k < nnames; ++k) fix(n + 4 * k);
        }

        // resources: the tree is kept in the third section; data UPX moved there has its original address in the 4
        // bytes before it. The data goes back to its place, the tree back over the original, with those addresses.
        if (odir(2, 1) && idir(2, 1)) {
            const uint32_t rva = idir(2, 0);
            const uint8_t* root = in2(rva, 16);
            const uint32_t rsize = s2va + s2size - rva;
            std::vector<uint8_t> tree(root, root + rsize);
            std::vector<uint32_t> leaves, names;
            std::function<void(uint32_t, int)> walk = [&](uint32_t dir, int depth) {
                if (depth > 3 || (uint64_t)dir + 16 > rsize) fail("bad resource tree");
                const uint32_t n = le16(&tree[dir + 12]) + (uint32_t)le16(&tree[dir + 14]);
                for (uint32_t k = 0; k < n; ++k) {
                    const uint32_t e = dir + 16 + 8 * k;
                    if ((uint64_t)e + 8 > rsize) fail("bad resource tree");
                    if (le32(&tree[e]) & 0x80000000u) names.push_back(le32(&tree[e]) & 0x7fffffffu);
                    const uint32_t o = le32(&tree[e + 4]);
                    if (o & 0x80000000u) walk(o & 0x7fffffffu, depth + 1);
                    else leaves.push_back(o);
                }
            };
            walk(0, 0);
            uint32_t end = 0;
            for (uint32_t l : leaves) { if ((uint64_t)l + 16 > rsize) fail("bad resource entry"); end = std::max(end, l + 16); }
            std::vector<std::pair<uint32_t, uint32_t>> moved;   // (packed address, entry)
            for (uint32_t l : leaves) {
                const uint32_t offs = le32(&tree[l]);
                if (offs > rva) { moved.push_back({offs, l}); put32(&tree[l], le32(in2(offs - 4, 4))); }
            }
            // the tree first: directories and entries, then each name; the data over it after
            uint8_t* dst = at(odir(2, 0), 16);
            if (le32(dst + 12) == 0) {
                memcpy(at(odir(2, 0), end), tree.data(), end);
                for (uint32_t nm : names) {
                    if ((uint64_t)nm + 2 > rsize) fail("bad resource name");
                    const uint32_t len = 2 + 2u * le16(&tree[nm]);
                    if ((uint64_t)nm + len > rsize) fail("bad resource name");
                    memcpy(at(odir(2, 0) + nm, len), &tree[nm], len);
                }
            }
            for (auto& m : moved) {
                const uint32_t size = le32(&tree[m.second + 4]);
                memcpy(at(le32(&tree[m.second]), size), in2(m.first, size), size);
            }
        }

        // the data directories UPX drops, the header's size and checksum
        set_odir(DIR_IAT, 0, 0); set_odir(DIR_IAT, 1, 0);
        set_odir(DIR_BOUNDIMPORT, 0, 0); set_odir(DIR_BOUNDIMPORT, 1, 0);
        set_odir(6, 0, 0); set_odir(6, 1, 0);   // the debug information, stripped when packing
        const uint32_t filealign = le32(&oh[H_FILEALIGN]);
        put32(&oh[H_HEADERSIZE], align_up(pe + SIZEOF_OH + 40 * objs, filealign));
        put32(&oh[H_CHKSUM], 0);

        // the file: the DOS stub, the header and section table, then each section's data
        out.assign(in.begin(), in.begin() + pe);
        out.insert(out.end(), oh.begin(), oh.end());
        out.insert(out.end(), osec.begin(), osec.end());
        for (uint32_t k = 0; k < objs; ++k) {
            const uint32_t raw = os(k, 20);
            if (!raw) continue;
            if (out.size() < raw) out.resize(raw, 0);
            const uint32_t len = align_up(os(k, 16), filealign), va = os(k, 12);
            const size_t b = out.size();
            out.resize(b + len, 0);
            if (va >= rvamin && va - rvamin < obuf.size()) {
                const size_t n = std::min<size_t>(len, obuf.size() - (va - rvamin));
                memcpy(&out[b], &obuf[va - rvamin], n);
            }
        }
        // the overlay (data after the last section, e.g. a signature), as it was
        const uint32_t ifilealign = le32(ih + H_FILEALIGN);
        const uint64_t iend = align_up(isec(iobjs - 1, 20) + isec(iobjs - 1, 16), ifilealign);
        if (iend < in.size()) out.insert(out.end(), in.begin() + (long)iend, in.end());
        return true;
    } catch (const Fail& f) {
        err = "UPX: " + f.why;
        return false;
    }
}

} // namespace kiln
