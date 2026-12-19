// PocketKiln - PS3 executables (see ps3elf.h)
// SPDX-License-Identifier: MIT
#include "kiln/ps3elf.h"
#include "kiln/sha1.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

namespace kiln {

namespace {
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

const char* const kNames[] = {
#include "ps3names.inc"
};
}  // namespace

uint32_t ps3_nid(const std::string& name) {
    static const uint8_t suffix[16] = {0x67, 0x59, 0x65, 0x99, 0x04, 0x25, 0x04, 0x90, 0x56, 0x64, 0x27, 0x49, 0x94, 0x89, 0x74, 0x1A};
    Sha1 s;
    s.update((const uint8_t*)name.data(), name.size());
    s.update(suffix, sizeof suffix);
    uint8_t h[20];
    s.final(h);
    return (uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24;
}

const std::map<uint32_t, std::string>& ps3_known_nids() {
    static const std::map<uint32_t, std::string> m = [] {
        std::map<uint32_t, std::string> r;
        for (const char* n : kNames) r[ps3_nid(n)] = n;
        return r;
    }();
    return m;
}

const uint8_t* Ps3Elf::ptr(uint32_t va, uint32_t len) const {
    for (const auto& s : segs)
        if (va >= s.va && (uint64_t)va + len <= (uint64_t)s.va + s.filesz) return s.data.data() + (va - s.va);
    return nullptr;
}
uint32_t Ps3Elf::u32(uint32_t va) const { const uint8_t* p = ptr(va, 4); return p ? be32(p) : 0; }
uint16_t Ps3Elf::u16(uint32_t va) const { const uint8_t* p = ptr(va, 2); return p ? be16(p) : 0; }
std::string Ps3Elf::cstr(uint32_t va) const {
    std::string s;
    for (const uint8_t* p; (p = ptr(va, 1)) && *p && s.size() < 256; ++va) s += (char)*p;
    return s;
}

bool Ps3Elf::load(const std::string& path, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "can't read " + path; return false; }
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    return load(d, err);
}

bool Ps3Elf::load(const std::vector<uint8_t>& d, std::string& err) {
    if (d.size() < 64 || memcmp(d.data(), "\x7F" "ELF", 4) != 0) {
        if (d.size() >= 4 && memcmp(d.data(), "SCE\0", 4) == 0) err = "this EBOOT is still encrypted (SELF): it needs to be decrypted to an ELF first";
        else err = "not an ELF file";
        return false;
    }
    if (d[4] != 2 || d[5] != 2 || be16(&d[18]) != 21) { err = "not a 64-bit big-endian PowerPC ELF (a PS3 game)"; return false; }
    uint64_t entry = be64(&d[24]), phoff = be64(&d[32]), shoff = be64(&d[40]);
    uint16_t phnum = be16(&d[56]), shnum = be16(&d[60]);
    if (phoff + (uint64_t)phnum * 56 > d.size()) { err = "the program headers are damaged"; return false; }
    uint32_t prx_param = 0, proc_param = 0;
    for (int i = 0; i < phnum; ++i) {
        const uint8_t* p = &d[phoff + (size_t)i * 56];
        uint32_t type = be32(p), flags = be32(p + 4);
        uint64_t off = be64(p + 8), va = be64(p + 16), fs = be64(p + 32), ms = be64(p + 40);
        if (type == 1 && ms) {
            if (off + fs > d.size() || va + ms > 0x100000000ull) { err = "a segment lies outside the file"; return false; }
            Ps3Segment s;
            s.va = (uint32_t)va; s.filesz = (uint32_t)fs; s.memsz = (uint32_t)ms; s.flags = flags & 7;
            s.data.assign(d.begin() + (long)off, d.begin() + (long)(off + fs));
            bss_end = std::max<uint32_t>(bss_end, (uint32_t)(va + ms));
            if ((flags & 1) && !text_end) { text_start = (uint32_t)va; text_end = (uint32_t)(va + fs); }
            segs.push_back(std::move(s));
        } else if (type == 7) { tls_va = (uint32_t)va; tls_filesz = (uint32_t)fs; tls_memsz = (uint32_t)ms; }
        else if (type == 0x60000001) proc_param = (uint32_t)va;
        else if (type == 0x60000002) prx_param = (uint32_t)va;
    }
    if (segs.empty()) { err = "no loadable segments"; return false; }
    entry_opd = (uint32_t)entry;
    entry = u32(entry_opd);
    toc = u32(entry_opd + 4);
    this->entry = (uint32_t)entry;
    if (!is_code(this->entry)) { err = "the entry descriptor doesn't point at code"; return false; }

    if (proc_param) {   // size, magic 0x13bcc5f6, version, sdk version, primary prio, primary stack, malloc page size
        sdk_version = u32(proc_param + 12); primary_prio = u32(proc_param + 16);
        primary_stack = u32(proc_param + 20); malloc_pagesize = u32(proc_param + 24);
    }

    // the descriptor table: the section holding the entry descriptor (section names are usually stripped), or
    // failing that a run of (code address, this TOC) pairs around it
    if (shoff && shnum && shoff + (uint64_t)shnum * 64 <= d.size())
        for (int i = 0; i < shnum; ++i) {
            const uint8_t* s = &d[shoff + (size_t)i * 64];
            uint64_t a = be64(s + 16), sz = be64(s + 32);
            if (a <= entry_opd && entry_opd < a + sz) { opd_start = (uint32_t)a; opd_end = (uint32_t)(a + sz); break; }
        }
    if (!opd_start) {
        opd_start = opd_end = entry_opd;
        while (is_code(u32(opd_start - 8)) && u32(opd_start - 4) == toc) opd_start -= 8;
        while (is_code(u32(opd_end)) && u32(opd_end + 4) == toc) opd_end += 8;
    }
    for (uint32_t a = opd_start; a + 8 <= opd_end; a += 8)
        if (is_code(u32(a))) opds.push_back({u32(a), u32(a + 4)});

    // imports: sys_process_prx_param -> library stub records (0x2C bytes each)
    if (prx_param && u32(prx_param + 4) == 0x1B434CEC) {
        uint32_t s0 = u32(prx_param + 24), s1 = u32(prx_param + 28);
        const auto& known = ps3_known_nids();
        std::map<uint32_t, int> stub_hits;   // section-ish range of the stub code, from where the slots' first values point
        for (uint32_t s = s0; s < s1;) {
            uint8_t size = ptr(s) ? *ptr(s) : 0;
            if (size < 0x2C) break;
            uint16_t nf = u16(s + 6), nv = u16(s + 8);
            std::string mod = cstr(u32(s + 0x10));
            uint32_t fnids = u32(s + 0x14), fslots = u32(s + 0x18), vnids = u32(s + 0x1C), vslots = u32(s + 0x20);
            for (uint32_t k = 0; k < nf; ++k) {
                Ps3Import im;
                im.module = mod; im.nid = u32(fnids + 4 * k); im.slot = fslots + 4 * k;   // (the table's entries are the slots)
                auto it = known.find(im.nid);
                if (it != known.end()) im.name = it->second;
                imports.push_back(im);
            }
            for (uint32_t k = 0; k < nv; ++k) {
                Ps3Import im;
                im.module = mod; im.nid = u32(vnids + 4 * k); im.slot = u32(vslots + 4 * k); im.variable = true;
                auto it = known.find(im.nid);
                if (it != known.end()) im.name = it->second;
                imports.push_back(im);
            }
            s += size;
        }
    }
    // the stubs' code: each stub loads its slot and branches through it; find the code that references the slots
    // (lis r12,hi ; lwz r12,lo(r12)) to bound the stub text
    if (!imports.empty()) {
        std::map<uint32_t, bool> slots;
        for (auto& im : imports) slots[im.slot] = true;
        for (uint32_t a = text_start; a + 8 <= text_end; a += 4) {
            uint32_t w0 = u32(a), w1 = u32(a + 4), w2 = u32(a + 8);
            uint32_t slot = 0;
            if ((w0 & 0xFFFF0000u) == 0x3D800000u && (w1 & 0xFFFF0000u) == 0x818C0000u)        // lis r12,X ; lwz r12,Y(r12)
                slot = (uint32_t)((w0 & 0xFFFF) << 16) + (uint32_t)(int32_t)(int16_t)(w1 & 0xFFFF);
            else if (w0 == 0x39800000u && (w1 & 0xFFFF0000u) == 0x658C0000u && (w2 & 0xFFFF0000u) == 0x818C0000u)   // li r12,0 ; oris ; lwz
                slot = (uint32_t)((w1 & 0xFFFF) << 16) + (uint32_t)(int32_t)(int16_t)(w2 & 0xFFFF);
            if (slot) {
                if (slots.count(slot)) {
                    if (!stub_text_start || a < stub_text_start) stub_text_start = a;
                    stub_text_end = std::max(stub_text_end, a + 32);
                }
            }
        }
    }
    return true;
}

} // namespace kiln
