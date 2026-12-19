// PocketKiln - PE32 image loader
// SPDX-License-Identifier: MIT
#include "kiln/pe.h"
#include "kiln/upx.h"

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

bool PeImage::load(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { error_ = "cannot open " + path; return false; }
    std::vector<uint8_t> buf;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); error_ = "empty file"; return false; }
    buf.resize(static_cast<size_t>(sz));
    size_t got = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    if (got != buf.size()) { error_ = "short read"; return false; }
    return load_from_memory(buf.data(), buf.size());
}

bool PeImage::load_from_memory(const uint8_t* d, size_t n) {
    // a UPX-packed file (FMOD Ex's fmodex.dll in many games): its real code is compressed, so it's unpacked first
    if (n > 0x40 && d[0] == 'M' && d[1] == 'Z') {
        std::vector<uint8_t> in(d, d + n);
        if (upx_packed(in)) {
            std::vector<uint8_t> out;
            std::string err;
            if (!upx_unpack(in, out, err)) { error_ = err; return false; }
            return load_from_memory(out.data(), out.size());
        }
    }
    uint16_t mz = 0;
    if (!rd(d, n, 0, mz) || mz != 0x5A4D) { error_ = "not an MZ file"; return false; }
    uint32_t pe_off = 0;
    rd(d, n, 0x3C, pe_off);
    uint32_t sig = 0;
    if (!rd(d, n, pe_off, sig) || sig != 0x4550) { error_ = "no PE signature"; return false; }
    size_t fh = pe_off + 4;
    uint16_t machine = 0, nsec = 0, opt_size = 0;
    rd(d, n, fh + 0, machine);
    rd(d, n, fh + 2, nsec);
    rd(d, n, fh + 4, timestamp_);
    rd(d, n, fh + 16, opt_size);
    rd(d, n, fh + 18, characteristics_);
    if (machine != 0x14C) { error_ = "not an i386 image"; return false; }
    size_t oh = fh + 20;
    uint16_t magic = 0;
    rd(d, n, oh, magic);
    if (magic != 0x10B) { error_ = "not PE32"; return false; }
    rd(d, n, oh + 16, entry_rva_);
    rd(d, n, oh + 28, base_);
    original_base_ = base_;
    rd(d, n, oh + 56, size_of_image_);
    uint32_t size_of_headers = 0, ndirs = 0;
    rd(d, n, oh + 60, size_of_headers);
    rd(d, n, oh + 92, ndirs);
    auto dir = [&](uint32_t i, uint32_t& rva, uint32_t& size) {
        rva = size = 0;
        if (i >= ndirs) return;
        rd(d, n, oh + 96 + i * 8, rva);
        rd(d, n, oh + 96 + i * 8 + 4, size);
    };
    if (size_of_image_ == 0 || size_of_image_ > 0x40000000u) { error_ = "bad SizeOfImage"; return false; }

    image_.assign(size_of_image_, 0);
    std::memcpy(image_.data(), d, std::min<size_t>({size_of_headers, n, image_.size()}));

    size_t sh = oh + opt_size;
    sections_.clear();
    for (uint16_t i = 0; i < nsec; ++i) {
        size_t s = sh + i * 40;
        if (s + 40 > n) { error_ = "truncated section table"; return false; }
        PeSection sec;
        char name[9] = {};
        std::memcpy(name, d + s, 8);
        sec.name = name;
        rd(d, n, s + 8, sec.vsize);
        rd(d, n, s + 12, sec.va);
        rd(d, n, s + 16, sec.raw_size);
        rd(d, n, s + 20, sec.raw_off);
        rd(d, n, s + 36, sec.chars);
        if (sec.va < image_.size()) {
            size_t copy = std::min<size_t>({sec.raw_size, sec.vsize ? sec.vsize : sec.raw_size,
                                            image_.size() - sec.va});
            if (sec.raw_off < n) copy = std::min<size_t>(copy, n - sec.raw_off);
            else copy = 0;
            std::memcpy(image_.data() + sec.va, d + sec.raw_off, copy);
        }
        sections_.push_back(sec);
    }

    uint32_t rel_rva, rel_size;
    dir(5, rel_rva, rel_size);
    has_relocs_ = rel_rva != 0 && rel_size != 0;
    relocs_.clear();
    for (uint32_t blk = rel_rva; has_relocs_ && blk + 8 <= rel_rva + rel_size && blk + 8 <= image_.size();) {
        uint32_t page = 0, bsize = 0;
        rd(image_.data(), image_.size(), blk, page);
        rd(image_.data(), image_.size(), blk + 4, bsize);
        if (bsize < 8) break;
        for (uint32_t e = blk + 8; e + 2 <= blk + bsize && e + 2 <= image_.size(); e += 2) {
            uint16_t ent = 0;
            rd(image_.data(), image_.size(), e, ent);
            if ((ent >> 12) == 3) relocs_.push_back(page + (ent & 0xFFF));   // IMAGE_REL_BASED_HIGHLOW
        }
        blk += bsize;
    }

    // Imports
    imports_.clear();
    uint32_t imp_rva, imp_size;
    dir(1, imp_rva, imp_size);
    auto img_u32 = [&](uint32_t rva, uint32_t& v) { return rd(image_.data(), image_.size(), rva, v); };
    auto img_str = [&](uint32_t rva) {
        std::string s;
        while (rva < image_.size() && image_[rva] && s.size() < 256) s.push_back(static_cast<char>(image_[rva++]));
        return s;
    };
    for (uint32_t desc = imp_rva; imp_rva && desc + 20 <= image_.size(); desc += 20) {
        uint32_t oft, name_rva, ft;
        img_u32(desc + 0, oft);
        img_u32(desc + 12, name_rva);
        img_u32(desc + 16, ft);
        if (!oft && !name_rva && !ft) break;
        std::string dll = img_str(name_rva);
        uint32_t lookup = oft ? oft : ft;
        for (uint32_t k = 0;; ++k) {
            uint32_t ent;
            if (!img_u32(lookup + k * 4, ent) || ent == 0) break;
            PeImport im;
            im.dll = dll;
            im.iat_va = base_ + ft + k * 4;
            if (ent & 0x80000000u) im.ordinal = static_cast<uint16_t>(ent & 0xFFFF);
            else im.name = img_str(ent + 2);
            imports_.push_back(im);
        }
    }
    // Exports
    exports_.clear();
    uint32_t exp_rva, exp_size;
    dir(0, exp_rva, exp_size);
    if (exp_rva && exp_rva + 40 <= image_.size()) {
        uint32_t ord_base = 0, nfuncs = 0, nnames = 0, funcs = 0, names = 0, ords = 0;
        img_u32(exp_rva + 16, ord_base);
        img_u32(exp_rva + 20, nfuncs);
        img_u32(exp_rva + 24, nnames);
        img_u32(exp_rva + 28, funcs);
        img_u32(exp_rva + 32, names);
        img_u32(exp_rva + 36, ords);
        std::vector<std::string> by_index(nfuncs);
        for (uint32_t k = 0; k < nnames && k < 0x100000; ++k) {
            uint32_t nr = 0;
            uint16_t ix = 0;
            img_u32(names + k * 4, nr);
            if (!rd(image_.data(), image_.size(), ords + k * 2, ix)) break;
            if (ix < nfuncs) by_index[ix] = img_str(nr);
        }
        for (uint32_t k = 0; k < nfuncs && k < 0x100000; ++k) {
            uint32_t r = 0;
            if (!img_u32(funcs + k * 4, r) || !r) continue;
            PeExport e;
            e.name = by_index[k];
            e.ordinal = static_cast<uint16_t>(ord_base + k);
            if (r >= exp_rva && r < exp_rva + exp_size) e.forward = img_str(r);
            else e.rva = r;
            exports_.push_back(e);
        }
    }
    return true;
}

bool PeImage::rebase(uint32_t new_base) {
    if (new_base == base_) return true;
    if (!has_relocs_) { error_ = "no relocations: can't move the image"; return false; }
    uint32_t delta = new_base - base_;
    for (uint32_t r : relocs_) {
        uint32_t v = 0;
        if (!rd(image_.data(), image_.size(), r, v)) continue;
        v += delta;
        std::memcpy(image_.data() + r, &v, 4);
    }
    for (auto& im : imports_) im.iat_va += delta;
    base_ = new_base;
    return true;
}

uint32_t PeImage::export_va(const std::string& name) const {
    bool ord = !name.empty() && name[0] == '#';
    uint32_t want = ord ? static_cast<uint32_t>(std::strtoul(name.c_str() + 1, nullptr, 10)) : 0;
    for (const auto& e : exports_)
        if (ord ? e.ordinal == want : e.name == name) return e.rva ? base_ + e.rva : 0;
    return 0;
}

bool PeImage::read_u32(uint32_t va, uint32_t& out) const {
    if (!contains_va(va) || va - base_ + 4 > image_.size()) return false;
    std::memcpy(&out, image_.data() + (va - base_), 4);
    return true;
}

const PeSection* PeImage::section_for_va(uint32_t va) const {
    if (va < base_) return nullptr;
    uint32_t rva = va - base_;
    for (const auto& s : sections_) {
        uint32_t len = std::max(s.vsize, s.raw_size);
        if (rva >= s.va && rva - s.va < len) return &s;
    }
    return nullptr;
}

bool PeImage::is_code_va(uint32_t va) const {
    const PeSection* s = section_for_va(va);
    return s && s->executable();
}

const PeImport* PeImage::import_for_iat(uint32_t va) const {
    for (const auto& im : imports_)
        if (im.iat_va == va) return &im;
    return nullptr;
}

} // namespace kiln
