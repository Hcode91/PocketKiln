// PocketKiln - PE32+ (x86-64 Windows) image loader
// SPDX-License-Identifier: MIT
#include "kiln/pe64.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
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
    pdata_rva_ = erva;
    pdata_size_ = esize;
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

    // exports
    exports_.clear();
    uint32_t xrva, xsize;
    dir(0, xrva, xsize);
    if (xrva && xrva + 40 <= mn) {
        uint32_t ord_base = 0, nfuncs = 0, nnames = 0, funcs = 0, names = 0, ords = 0;
        rd(m, mn, xrva + 16, ord_base);
        rd(m, mn, xrva + 20, nfuncs);
        rd(m, mn, xrva + 24, nnames);
        rd(m, mn, xrva + 28, funcs);
        rd(m, mn, xrva + 32, names);
        rd(m, mn, xrva + 36, ords);
        auto str = [&](uint32_t r) { return r < mn ? std::string(reinterpret_cast<const char*>(m + r), strnlen(reinterpret_cast<const char*>(m + r), mn - r)) : std::string(); };
        nfuncs = std::min<uint32_t>(nfuncs, 0x100000);
        std::vector<std::string> by_index(nfuncs);
        for (uint32_t k = 0; k < nnames && k < 0x100000; ++k) {
            uint32_t nr = 0;
            uint16_t ix = 0;
            if (!rd(m, mn, names + k * 4, nr) || !rd(m, mn, ords + k * 2, ix)) break;
            if (ix < nfuncs) by_index[ix] = str(nr);
        }
        for (uint32_t k = 0; k < nfuncs; ++k) {
            uint32_t r = 0;
            if (!rd(m, mn, funcs + k * 4, r) || !r) continue;
            Pe64Export e;
            e.name = by_index[k];
            e.ordinal = static_cast<uint16_t>(ord_base + k);
            if (r >= xrva && r < xrva + xsize) e.forward = str(r);
            else e.rva = r;
            exports_.push_back(e);
        }
    }

    uint32_t rr;
    dir(5, rr, reloc_size_);
    relocs_.clear();
    for (uint32_t o = rr; rr && o + 8 <= rr + reloc_size_ && o + 8 <= mn;) {
        uint32_t page = 0, bsize = 0;
        rd(m, mn, o, page);
        rd(m, mn, o + 4, bsize);
        if (bsize < 8) break;
        for (uint32_t k = 8; k + 2 <= bsize && o + k + 2 <= mn; k += 2) {
            uint16_t e = 0;
            rd(m, mn, o + k, e);
            uint8_t type = e >> 12;
            if (type == 10 || type == 3) relocs_.push_back({page + (e & 0xFFF), type});
        }
        o += bsize;
    }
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

uint64_t Pe64Image::export_va(const std::string& name) const {
    bool ord = !name.empty() && name[0] == '#';
    uint32_t want = ord ? static_cast<uint32_t>(std::strtoul(name.c_str() + 1, nullptr, 10)) : 0;
    for (const auto& e : exports_)
        if (ord ? e.ordinal == want : e.name == name) return e.rva ? base_ + e.rva : 0;
    return 0;
}

bool Pe64Image::rebase(uint64_t new_base) {
    if (new_base == base_) return true;
    if (relocs_.empty()) { error_ = "no relocations: can't move the image"; return false; }
    uint64_t delta = new_base - base_;
    for (auto [r, type] : relocs_) {
        if (type == 10 && r + 8 <= image_.size()) {
            uint64_t v;
            std::memcpy(&v, image_.data() + r, 8);
            v += delta;
            std::memcpy(image_.data() + r, &v, 8);
        } else if (type == 3 && r + 4 <= image_.size()) {
            uint32_t v;
            std::memcpy(&v, image_.data() + r, 4);
            v += (uint32_t)delta;
            std::memcpy(image_.data() + r, &v, 4);
        }
    }
    for (auto& im : imports_) im.iat_va += delta;
    if (ps5_.is_ps5) {     // an ELF: no PE header; its own addresses move with it
        for (uint64_t* v : {&ps5_.tls_va, &ps5_.init_va, &ps5_.fini_va, &ps5_.init_array_va, &ps5_.proc_param_va}) if (*v) *v += delta;
        base_ = new_base;
        return true;
    }
    // the headers' ImageBase too, for code that reads its own
    uint32_t pe_off = 0;
    std::memcpy(&pe_off, image_.data() + 0x3C, 4);
    if (pe_off + 24 + 32 <= image_.size()) std::memcpy(image_.data() + pe_off + 24 + 24, &new_base, 8);
    base_ = new_base;
    return true;
}

const Pe64Import* Pe64Image::import_for_iat(uint64_t va) const {
    for (const auto& i : imports_)
        if (i.iat_va == va) return &i;
    return nullptr;
}

} // namespace kiln
