// PocketKiln - PE32 image loader
// SPDX-License-Identifier: MIT
#include "kiln/pe.h"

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
    if (machine != 0x14C) { error_ = "not an i386 image"; return false; }
    size_t oh = fh + 20;
    uint16_t magic = 0;
    rd(d, n, oh, magic);
    if (magic != 0x10B) { error_ = "not PE32"; return false; }
    rd(d, n, oh + 16, entry_rva_);
    rd(d, n, oh + 28, base_);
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
    return true;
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
