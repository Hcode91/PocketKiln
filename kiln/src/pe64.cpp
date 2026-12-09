// PocketKiln - PE32+ (x86-64 Windows) image loader
// SPDX-License-Identifier: MIT
#include "kiln/pe64.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace kiln {

namespace {
template <typename T> bool rd(const uint8_t* d, size_t n, size_t off, T& v) {
    if (off > n || n - off < sizeof(T)) return false;
    std::memcpy(&v, d + off, sizeof(T));
    return true;
}
} // namespace

bool Pe64Image::load(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { error_ = "cannot open " + path; return false; }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); error_ = "empty file"; return false; }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    size_t got = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    if (got != buf.size()) { error_ = "short read"; return false; }
    return load_from_memory(buf.data(), buf.size());
}

bool Pe64Image::load_from_memory(const uint8_t* d, size_t n) {
    uint16_t mz = 0;
    if (!rd(d, n, 0, mz) || mz != 0x5A4D) { error_ = "not an MZ file"; return false; }
    uint32_t pe_off = 0, sig = 0;
    rd(d, n, 0x3C, pe_off);
    if (!rd(d, n, pe_off, sig) || sig != 0x4550) { error_ = "no PE signature"; return false; }
    size_t fh = pe_off + 4;
    uint16_t machine = 0, nsec = 0, opt_size = 0;
    rd(d, n, fh, machine);
    rd(d, n, fh + 2, nsec);
    rd(d, n, fh + 16, opt_size);
    if (machine != 0x8664) { error_ = "not an x86-64 image"; return false; }
    size_t oh = fh + 20;
    uint16_t magic = 0;
    rd(d, n, oh, magic);
    if (magic != 0x20B) { error_ = "not PE32+"; return false; }
    rd(d, n, oh + 16, entry_rva_);
    rd(d, n, oh + 24, base_);
    rd(d, n, oh + 56, size_of_image_);
    uint32_t size_of_headers = 0, ndirs = 0;
    rd(d, n, oh + 60, size_of_headers);
    rd(d, n, oh + 108, ndirs);
    auto dir = [&](uint32_t i, uint32_t& rva, uint32_t& size) {
        rva = size = 0;
        if (i >= ndirs) return;
        rd(d, n, oh + 112 + i * 8, rva);
        rd(d, n, oh + 112 + i * 8 + 4, size);
    };
    if (size_of_image_ == 0 || size_of_image_ > 0x40000000u) { error_ = "bad SizeOfImage"; return false; }

    image_.assign(size_of_image_, 0);
    std::memcpy(image_.data(), d, std::min<size_t>({size_of_headers, n, image_.size()}));
    size_t sh = oh + opt_size;
    sections_.clear();
    for (uint16_t i = 0; i < nsec; ++i) {
        size_t s = sh + i * 40;
        if (s + 40 > n) { error_ = "truncated section table"; return false; }
        Pe64Section sec;
        char name[9] = {};
        std::memcpy(name, d + s, 8);
        sec.name = name;
        rd(d, n, s + 8, sec.vsize);
        rd(d, n, s + 12, sec.rva);
        rd(d, n, s + 16, sec.raw_size);
        rd(d, n, s + 20, sec.raw_off);
        rd(d, n, s + 36, sec.chars);
        size_t len = std::min<size_t>(sec.raw_size, sec.vsize ? sec.vsize : sec.raw_size);
        if (sec.rva < image_.size() && sec.raw_off < n) {
            len = std::min({len, image_.size() - sec.rva, n - sec.raw_off});
            std::memcpy(image_.data() + sec.rva, d + sec.raw_off, len);
        }
        sections_.push_back(sec);
    }
    const uint8_t* m = image_.data();
    size_t mn = image_.size();

    // imports: 64-bit thunks
    uint32_t irva, isize;
    dir(1, irva, isize);
    imports_.clear();
    for (uint32_t o = irva; irva && o + 20 <= mn; o += 20) {
        uint32_t ilt = 0, name = 0, iat = 0;
        rd(m, mn, o, ilt);
        rd(m, mn, o + 12, name);
        rd(m, mn, o + 16, iat);
        if (!name) break;
        std::string dll(reinterpret_cast<const char*>(m + name));
        for (uint32_t t = ilt ? ilt : iat, k = 0;; t += 8, ++k) {
            uint64_t th = 0;
            if (!rd(m, mn, t, th) || !th) break;
            Pe64Import imp;
            imp.dll = dll;
            imp.iat_va = base_ + iat + k * 8ull;
            if (th >> 63) imp.ordinal = static_cast<uint16_t>(th);
            else if ((th & 0x7fffffff) + 2 < mn) imp.name = reinterpret_cast<const char*>(m + (th & 0x7fffffff) + 2);
            imports_.push_back(imp);
        }
    }

    // exception directory: RUNTIME_FUNCTION {begin, end, unwind}; an unwind info with UNW_FLAG_CHAININFO (4)
    // continues another function, whose RUNTIME_FUNCTION follows its unwind codes
    uint32_t erva, esize;
    dir(3, erva, esize);
    functions_.clear();
    for (uint32_t o = erva; erva && o + 12 <= erva + esize && o + 12 <= mn; o += 12) {
        Pe64Function f;
        rd(m, mn, o, f.begin);
        rd(m, mn, o + 4, f.end);
        rd(m, mn, o + 8, f.unwind);
        uint32_t u = f.unwind & ~1u;
        for (int depth = 0; depth < 32 && u + 4 <= mn; ++depth) {
            uint8_t ver_flags = m[u], ncodes = m[u + 2];
            if (!((ver_flags >> 3) & 4)) break;
            uint32_t chain = u + 4 + ((ncodes + 1) & ~1u) * 2;
            uint32_t pb = 0, pu = 0;
            if (!rd(m, mn, chain, pb) || !rd(m, mn, chain + 8, pu)) break;
            f.parent = pb;
            u = pu & ~1u;
        }
        functions_.push_back(f);
    }
    std::sort(functions_.begin(), functions_.end(), [](const Pe64Function& a, const Pe64Function& b) { return a.begin < b.begin; });

    uint32_t rr;
    dir(5, rr, reloc_size_);
    uint32_t ts;
    dir(9, tls_rva_, ts);
    return true;
}

const Pe64Section* Pe64Image::section_for_rva(uint32_t rva) const {
    for (const auto& s : sections_)
        if (rva >= s.rva && rva < s.rva + std::max(s.vsize, s.raw_size)) return &s;
    return nullptr;
}

bool Pe64Image::is_code_va(uint64_t va) const {
    if (!contains_va(va)) return false;
    const Pe64Section* s = section_for_rva(static_cast<uint32_t>(va - base_));
    return s && s->executable();
}

const Pe64Import* Pe64Image::import_for_iat(uint64_t va) const {
    for (const auto& i : imports_)
        if (i.iat_va == va) return &i;
    return nullptr;
}

} // namespace kiln
