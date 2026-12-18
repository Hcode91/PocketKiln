// PocketKiln - PS5 modules (eboot.bin, .prx, .sprx) as a Pe64Image, so the x86-64 recompiler and runtime take them
// SPDX-License-Identifier: MIT
//
// A PS5 module is an x86-64 ELF, usually wrapped in a SELF container. The dumps people make from their own consoles
// hold "fake-signed" SELFs, whose segments are plain: this reads those (and plain ELFs) and refuses encrypted ones.
//
// The ELF is laid out at a chosen base the way the PE loader lays out an image (index = address - base):
//  - functions come from .eh_frame (through .eh_frame_hdr's table), as a PE's come from .pdata;
//  - R_X86_64_RELATIVE and relocations to the module's own symbols are applied, and kept as 64-bit base
//    relocations so the image can move;
//  - relocations to other modules' symbols become imports, one per slot: dll = the library (libkernel), name = the
//    symbol's NID. Sony names symbols "<NID>#<library>#<module>", the library an index into the module's
//    DT_SCE_IMPORT_LIB table;
//  - the module's own symbols become exports named "<library>:<NID>";
//  - thread-local relocations are kept for the runtime, which lays out TLS.
#include "kiln/pe64.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>

namespace kiln {
namespace {

template <typename T> bool rdv(const std::vector<uint8_t>& b, uint64_t o, T& v) {
    if (o > b.size() || b.size() - o < sizeof(T)) return false;
    std::memcpy(&v, b.data() + o, sizeof(T));
    return true;
}

// a fake-signed SELF to its ELF (segments placed at their file offsets); a plain ELF as it is
bool unwrap_self(std::vector<uint8_t>& b, std::string& err) {
    if (b.size() >= 4 && std::memcmp(b.data(), "\x7f" "ELF", 4) == 0) return true;
    if (b.size() < 0x20 || std::memcmp(b.data(), "\x4f\x15\x3d\x1d", 4) != 0) { err = "not a PS5 module (no ELF or SELF header)"; return false; }
    uint16_t nseg = 0;
    rdv(b, 0x18, nseg);
    uint64_t eo = 0x20 + (uint64_t)nseg * 32;
    if (eo + 64 > b.size() || std::memcmp(b.data() + eo, "\x7f" "ELF", 4) != 0) { err = "SELF without an ELF header"; return false; }
    uint64_t phoff = 0;
    uint16_t phnum = 0;
    rdv(b, eo + 32, phoff);
    rdv(b, eo + 56, phnum);
    uint64_t hdr = phoff + (uint64_t)phnum * 56, size = hdr;
    for (int i = 0; i < phnum; ++i) {
        uint64_t off = 0, filesz = 0;
        rdv(b, eo + phoff + i * 56 + 8, off);
        rdv(b, eo + phoff + i * 56 + 32, filesz);
        size = std::max(size, off + filesz);
    }
    if (size > (4ull << 30)) { err = "SELF segments out of range"; return false; }
    std::vector<uint8_t> out(size);
    std::memcpy(out.data(), b.data() + eo, std::min<uint64_t>(hdr, b.size() - eo));
    for (int k = 0; k < nseg; ++k) {
        uint64_t flags = 0, off = 0, csz = 0;
        rdv(b, 0x20 + k * 32, flags);
        rdv(b, 0x20 + k * 32 + 8, off);
        rdv(b, 0x20 + k * 32 + 16, csz);
        if (flags & 2) { err = "the module is encrypted: it needs a decrypted dump"; return false; }
        if (!(flags & 0x800)) continue;   // not a segment's data (hashes, signatures)
        if (flags & 8) { err = "compressed SELF segments aren't supported yet"; return false; }
        uint32_t ph = (uint32_t)((flags >> 20) & 0xFFF);
        if (ph >= phnum) continue;
        uint64_t poff = 0;
        rdv(out, phoff + ph * 56 + 8, poff);
        if (off + csz > b.size() || poff + csz > out.size()) { err = "SELF segment out of range"; return false; }
        std::memcpy(out.data() + poff, b.data() + off, csz);
    }
    b.swap(out);
    return true;
}

uint64_t uleb(const std::vector<uint8_t>& b, uint64_t& o) {
    uint64_t v = 0;
    for (int s = 0; o < b.size() && s < 64; s += 7) {
        uint8_t c = b[o++];
        v |= (uint64_t)(c & 0x7F) << s;
        if (!(c & 0x80)) break;
    }
    return v;
}
int64_t sleb(const std::vector<uint8_t>& b, uint64_t& o) {
    int64_t v = 0;
    int s = 0;
    uint8_t c = 0;
    do {
        if (o >= b.size()) break;
        c = b[o++];
        v |= (int64_t)(c & 0x7F) << s;
        s += 7;
    } while ((c & 0x80) && s < 64);
    if (s < 64 && (c & 0x40)) v |= -((int64_t)1 << s);
    return v;
}
// a DW_EH_PE-encoded value at image address o (pcrel against o, datarel against [datarel])
bool eh_value(const std::vector<uint8_t>& b, uint64_t& o, uint8_t enc, uint64_t datarel, uint64_t& out) {
    if (enc == 0xFF) return false;
    uint64_t at = o, v = 0;
    switch (enc & 0x0F) {
    case 0x00: case 0x04: case 0x0C: { uint64_t x; if (!rdv(b, o, x)) return false; v = x; o += 8; break; }
    case 0x01: v = uleb(b, o); break;
    case 0x02: { uint16_t x; if (!rdv(b, o, x)) return false; v = x; o += 2; break; }
    case 0x03: { uint32_t x; if (!rdv(b, o, x)) return false; v = x; o += 4; break; }
    case 0x09: v = (uint64_t)sleb(b, o); break;
    case 0x0A: { int16_t x; if (!rdv(b, o, x)) return false; v = (uint64_t)(int64_t)x; o += 2; break; }
    case 0x0B: { int32_t x; if (!rdv(b, o, x)) return false; v = (uint64_t)(int64_t)x; o += 4; break; }
    default: return false;
    }
    switch (enc & 0x70) {
    case 0x00: break;
    case 0x10: v += at; break;
    case 0x30: v += datarel; break;
    default: return false;
    }
    out = v;
    return true;
}

}  // namespace

bool Pe64Image::load_ps5(const std::string& path, uint64_t base) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { error_ = "can't open " + path; return false; }
    std::vector<uint8_t> e((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (!unwrap_self(e, error_)) return false;
    uint16_t machine = 0, phnum = 0;
    uint64_t entry = 0, phoff = 0;
    rdv(e, 18, machine);
    rdv(e, 24, entry);
    rdv(e, 32, phoff);
    rdv(e, 56, phnum);
    if (e[4] != 2 || machine != 62) { error_ = "not an x86-64 ELF"; return false; }

    struct Ph { uint32_t type, flags; uint64_t off, va, filesz, memsz, align; };
    std::vector<Ph> ph;
    uint64_t top = 0;
    for (int i = 0; i < phnum; ++i) {
        Ph p{};
        uint64_t o = phoff + (uint64_t)i * 56, pa;
        rdv(e, o, p.type); rdv(e, o + 4, p.flags); rdv(e, o + 8, p.off); rdv(e, o + 16, p.va);
        rdv(e, o + 24, pa); rdv(e, o + 32, p.filesz); rdv(e, o + 40, p.memsz); rdv(e, o + 48, p.align);
        ph.push_back(p);
        if (p.type == 1) top = std::max(top, p.va + p.memsz);
    }
    if (!top || top > (4ull << 30)) { error_ = "no loadable segments"; return false; }

    *this = Pe64Image();
    ps5_.is_ps5 = true;
    base_ = base;
    entry_rva_ = (uint32_t)entry;
    size_of_image_ = (uint32_t)((top + 0x3FFF) & ~0x3FFFull);
    image_.assign(size_of_image_, 0);
    int n = 0;
    for (const auto& p : ph) {
        if (p.type == 1) {
            if (p.off + p.filesz > e.size()) { error_ = "segment out of range"; return false; }
            std::memcpy(image_.data() + p.va, e.data() + p.off, p.filesz);
            Pe64Section s;
            s.name = (p.flags & 1) ? ".text" : (p.flags & 2) ? ".data" : (p.flags & 4) ? ".rodata" : ".dynlib";
            s.name += std::to_string(n++);
            s.rva = (uint32_t)p.va;
            s.vsize = (uint32_t)p.memsz;
            s.raw_size = (uint32_t)p.filesz;
            s.chars = ((p.flags & 1) ? 0x20000000u : 0) | ((p.flags & 4) ? 0x40000000u : 0) | ((p.flags & 2) ? 0x80000000u : 0);
            sections_.push_back(s);
        } else if (p.type == 7) {
            ps5_.tls_va = base + p.va;
            ps5_.tls_filesz = p.filesz;
            ps5_.tls_memsz = p.memsz;
            ps5_.tls_align = p.align ? p.align : 1;
        } else if (p.type == 0x61000001) {
            ps5_.proc_param_va = base + p.va;
        }
    }
    const std::vector<uint8_t>& m = image_;   // by address from here on

    // dynamic section
    const Ph* dyn = nullptr;
    for (const auto& p : ph) if (p.type == 2) dyn = &p;
    if (!dyn) { error_ = "no dynamic section"; return false; }
    std::multimap<uint64_t, uint64_t> tags;
    for (uint64_t o = dyn->va; o + 16 <= dyn->va + dyn->filesz; o += 16) {
        uint64_t t = 0, v = 0;
        rdv(m, o, t);
        rdv(m, o + 8, v);
        if (!t) break;
        tags.insert({t, v});
    }
    auto tag = [&](uint64_t t) -> uint64_t { auto it = tags.find(t); return it == tags.end() ? 0 : it->second; };
    uint64_t strtab = tag(5), symtab = tag(6), hash = tag(4);
    if (!strtab || !symtab || !hash) { error_ = "no symbol table"; return false; }
    auto str = [&](uint64_t o) {
        uint64_t a = strtab + o;
        if (a >= m.size()) return std::string();
        return std::string(reinterpret_cast<const char*>(m.data() + a), strnlen(reinterpret_cast<const char*>(m.data() + a), m.size() - a));
    };
    std::map<uint64_t, std::string> import_libs, export_libs, modules;
    for (auto [t, v] : tags) {
        if (t == 0x61000049) import_libs[v >> 48] = str(v & 0xFFFFFFFF);
        else if (t == 0x61000047) export_libs[v >> 48] = str(v & 0xFFFFFFFF);
        else if (t == 0x61000045) { modules[v >> 48] = str(v & 0xFFFFFFFF); ps5_.needed.push_back(str(v & 0xFFFFFFFF)); }
        else if (t == 0x61000043) ps5_.module = str(v & 0xFFFFFFFF);
    }
    if (uint64_t v = tag(12)) ps5_.init_va = base + v;
    if (uint64_t v = tag(13)) ps5_.fini_va = base + v;
    // the runtime calls these: listed as exports so the recompiler makes functions of them (they aren't in .eh_frame)
    for (auto [nm, v] : {std::pair<const char*, uint64_t>{"<init>", tag(12)}, {"<fini>", tag(13)}, {"<entry>", entry}})
        if (v && v < size_of_image_) {
            Pe64Export x;
            x.name = nm;
            x.rva = (uint32_t)v;
            exports_.push_back(x);
        }
    if (uint64_t v = tag(25)) { ps5_.init_array_va = base + v; ps5_.init_array_n = tag(27) / 8; }

    // symbols: "<NID>#<lib>#<module>"
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    auto b64n = [](const std::string& s) {
        uint64_t v = 0;
        for (char c : s) { const char* p = std::strchr(kB64, c); v = v * 64 + (p && c ? (uint64_t)(p - kB64) : 0); }
        return v;
    };
    struct Sym { std::string nid, lib; bool defined = false, data = false, tls = false; uint64_t value = 0; };
    uint32_t nsym = 0;
    rdv(m, hash + 4, nsym);
    std::vector<Sym> syms(nsym);
    for (uint32_t k = 0; k < nsym; ++k) {
        uint32_t name = 0;
        uint8_t info = 0;
        uint16_t shndx = 0;
        uint64_t value = 0;
        uint64_t o = symtab + (uint64_t)k * 24;
        if (!rdv(m, o, name) || !rdv(m, o + 4, info) || !rdv(m, o + 6, shndx) || !rdv(m, o + 8, value)) break;
        Sym& s = syms[k];
        std::string nm = str(name);
        size_t h1 = nm.find('#');
        s.nid = nm.substr(0, h1);
        s.defined = shndx != 0;
        s.data = (info & 15) == 1;
        s.tls = (info & 15) == 6;
        s.value = value;
        if (h1 != std::string::npos) {
            size_t h2 = nm.find('#', h1 + 1);
            uint64_t li = b64n(nm.substr(h1 + 1, h2 == std::string::npos ? std::string::npos : h2 - h1 - 1));
            auto& libs = s.defined ? export_libs : import_libs;
            auto it = libs.find(li);
            s.lib = it != libs.end() ? it->second : "lib#" + std::to_string(li);
        }
        if (s.defined && h1 != std::string::npos && !s.tls && value) {
            Pe64Export x;
            x.name = s.lib + ":" + s.nid;
            x.rva = (uint32_t)value;
            exports_.push_back(x);
        }
    }

    // relocations
    auto relocs = [&](uint64_t at, uint64_t size) {
        for (uint64_t o = at; o + 24 <= at + size; o += 24) {
            uint64_t off = 0, info = 0;
            int64_t addend = 0;
            rdv(m, o, off); rdv(m, o + 8, info); rdv(m, o + 16, addend);
            uint32_t type = (uint32_t)info, si = (uint32_t)(info >> 32);
            if (off + 8 > image_.size()) continue;
            const Sym* s = si < syms.size() ? &syms[si] : nullptr;
            auto put = [&](uint64_t v) { std::memcpy(image_.data() + off, &v, 8); };
            switch (type) {
            case 0: break;
            case 8:   // RELATIVE
                put(base + (uint64_t)addend);
                relocs_.push_back({(uint32_t)off, 10});
                break;
            case 1: case 6: case 7:   // 64, GLOB_DAT, JUMP_SLOT
                if (!s) break;
                if (s->defined) { put(base + s->value + (uint64_t)addend); relocs_.push_back({(uint32_t)off, 10}); }
                else {
                    Pe64Import im;
                    im.dll = s->lib;
                    im.name = s->nid;
                    im.iat_va = base + off;
                    im.addend = addend;
                    im.data = s->data;
                    imports_.push_back(im);
                    put(0);
                }
                break;
            case 16: case 17: case 18: {   // DTPMOD64, DTPOFF64, TPOFF64
                Ps5TlsReloc t;
                t.rva = (uint32_t)off;
                t.type = type;
                if (s && !s->defined && !s->nid.empty()) { t.lib = s->lib; t.nid = s->nid; t.value = (uint64_t)addend; }
                else t.value = (s ? s->value : 0) + (uint64_t)addend;
                ps5_.tls_relocs.push_back(t);
                break;
            }
            default: ps5_.other_relocs++; break;
            }
        }
    };
    if (tag(7)) relocs(tag(7), tag(8));
    if (tag(23)) relocs(tag(23), tag(2));

    // functions: .eh_frame_hdr's sorted table, and each FDE's length
    for (const auto& p : ph) {
        if (p.type != 0x6474E550) continue;
        uint64_t h = p.va, o = h + 4, eh = 0, count = 0;
        if (h + 4 > m.size() || m[h] != 1) break;
        uint8_t ptr_enc = m[h + 1], cnt_enc = m[h + 2], tab_enc = m[h + 3];
        if (!eh_value(m, o, ptr_enc, h, eh) || !eh_value(m, o, cnt_enc, h, count)) break;
        std::map<uint64_t, uint8_t> cie_enc;   // CIE -> its FDE pointer encoding
        for (uint64_t k = 0; k < count && k < 4000000; ++k) {
            uint64_t start = 0, fde = 0;
            if (!eh_value(m, o, tab_enc, h, start) || !eh_value(m, o, tab_enc, h, fde)) break;
            uint32_t len = 0, cid = 0;
            if (!rdv(m, fde, len) || !rdv(m, fde + 4, cid) || !len || len == 0xFFFFFFFF) continue;
            uint64_t cie = fde + 4 - cid;
            auto ci = cie_enc.find(cie);
            if (ci == cie_enc.end()) {
                uint8_t enc = 0;   // absptr unless the CIE says
                uint64_t q = cie + 8;
                if (q < m.size()) {
                    uint8_t ver = m[q++];
                    std::string aug;
                    while (q < m.size() && m[q]) aug += (char)m[q++];
                    ++q;
                    uleb(m, q); sleb(m, q);
                    if (ver == 1) ++q; else uleb(m, q);
                    if (!aug.empty() && aug[0] == 'z') {
                        uleb(m, q);
                        for (size_t a = 1; a < aug.size(); ++a) {
                            if (aug[a] == 'R') { enc = m[q++]; }
                            else if (aug[a] == 'L') q++;
                            else if (aug[a] == 'P') { uint8_t pe = m[q++]; uint64_t dummy; eh_value(m, q, pe, h, dummy); }
                            else break;
                        }
                    }
                }
                ci = cie_enc.emplace(cie, enc).first;
            }
            uint64_t q = fde + 8, begin = 0, range = 0;
            if (!eh_value(m, q, ci->second, h, begin) || !eh_value(m, q, ci->second & 0x0F, h, range)) continue;
            if (!begin || begin + range > m.size()) continue;
            Pe64Function fn;
            fn.begin = (uint32_t)begin;
            fn.end = (uint32_t)(begin + range);
            functions_.push_back(fn);
        }
        (void)eh;
        break;
    }
    std::sort(functions_.begin(), functions_.end(), [](const Pe64Function& a, const Pe64Function& b) { return a.begin < b.begin; });
    return true;
}

}  // namespace kiln
