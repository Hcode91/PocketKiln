// PocketKiln - iPhone (ARMv6 Mach-O) static recompiler.
// SPDX-License-Identifier: MIT
//
// A line-for-line C++ port of PocketPear's native/recomp (macho.py, arm.py, recomp.py). It must write
// byte-for-byte the same C, so a few Python behaviours are reproduced on purpose:
//  - the order functions are discovered in follows Python's set iteration order (PySet below), because
//    it decides, for example, whether a branch to a later-found function is a jump or a tail call;
//  - numbers are formatted like Python's f'{x:#x}' / f'{x:x}' (including negative values);
//  - symbol names are read as Latin-1 and written as UTF-8, as Python does.
#include "kiln/ios_recomp.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kiln::ios {
namespace {

// ------------------------------------------------------------------ Python-compatible helpers

std::string hx(int64_t v) {         // f'{v:#x}'
    char b[32];
    if (v < 0) snprintf(b, sizeof b, "-0x%llx", (unsigned long long)(-v));
    else snprintf(b, sizeof b, "0x%llx", (unsigned long long)v);
    return b;
}
std::string hxn(int64_t v) {        // f'{v:x}'
    char b[32];
    if (v < 0) snprintf(b, sizeof b, "-%llx", (unsigned long long)(-v));
    else snprintf(b, sizeof b, "%llx", (unsigned long long)v);
    return b;
}
std::string dec(int64_t v) { return std::to_string(v); }

// Latin-1 bytes (how Python decoded the names) -> UTF-8 (how Python wrote them)
std::string utf8(const std::string& latin1) {
    std::string o;
    for (unsigned char ch : latin1) {
        if (ch < 0x80) o += (char)ch;
        else { o += (char)(0xC0 | (ch >> 6)); o += (char)(0x80 | (ch & 0x3F)); }
    }
    return o;
}

// str.isalnum() for a Latin-1 character
bool py_isalnum(unsigned char ch) {
    if (ch < 0x80) return isalnum(ch);
    switch (ch) {
    case 0xAA: case 0xB2: case 0xB3: case 0xB5: case 0xB9: case 0xBA: case 0xBC: case 0xBD: case 0xBE: return true;
    default: return ch >= 0xC0 && ch != 0xD7 && ch != 0xF7;
    }
}

std::string cname(const std::string& sym) {
    std::string out;
    for (unsigned char ch : sym) {
        if (py_isalnum(ch)) {
            if (ch < 0x80) out += (char)ch;
            else { out += (char)(0xC0 | (ch >> 6)); out += (char)(0x80 | (ch & 0x3F)); }
        } else {
            out += '_';
        }
    }
    return out;
}

// A set of (int, bool) tuples that iterates in exactly CPython's order (Objects/setobject.c,
// Objects/tupleobject.c; the same from Python 3.8 to 3.13 for sets built only by adding).
class PySet {
    struct Slot { int64_t hash; bool used; uint32_t a; bool b; };
    std::vector<Slot> table = std::vector<Slot>(8);
    size_t mask = 7, fill = 0, used = 0;

    static int64_t tuple_hash(uint32_t a, bool b) {
        const uint64_t P1 = 11400714785074694791ULL, P2 = 14029467366897019727ULL, P5 = 2870177450012600261ULL;
        auto rot = [](uint64_t x) { return (x << 31) | (x >> 33); };
        uint64_t acc = P5;
        for (uint64_t lane : {(uint64_t)a, (uint64_t)(b ? 1 : 0)}) {
            acc += lane * P2;
            acc = rot(acc);
            acc *= P1;
        }
        acc += 2 ^ (P5 ^ 3527539ULL);
        if (acc == (uint64_t)-1) return 1546275796;
        return (int64_t)acc;
    }
    void insert_clean(const Slot& s) {
        size_t perturb = (size_t)s.hash, i = (size_t)s.hash & mask;
        while (true) {
            size_t probes = (i + 9 <= mask) ? 9 : 0;
            size_t j = i;
            for (size_t k = 0; k <= probes; ++k, ++j)
                if (!table[j].used) { table[j] = s; return; }
            perturb >>= 5;
            i = (i * 5 + 1 + perturb) & mask;
        }
    }
    void resize(size_t minused) {
        size_t n = 8;
        while (n <= minused) n <<= 1;
        std::vector<Slot> old;
        old.swap(table);
        table.assign(n, Slot{0, false, 0, false});
        mask = n - 1;
        fill = used;
        for (auto& s : old) if (s.used) insert_clean(s);
    }

public:
    void add(uint32_t a, bool b) {
        int64_t h = tuple_hash(a, b);
        size_t perturb = (size_t)h, i = (size_t)h & mask;
        while (true) {
            size_t probes = (i + 9 <= mask) ? 9 : 0;
            size_t j = i;
            for (size_t k = 0; k <= probes; ++k, ++j) {
                Slot& s = table[j];
                if (!s.used) {
                    s = Slot{h, true, a, b};
                    fill++; used++;
                    if (fill * 5 >= mask * 3) resize(used > 50000 ? used * 2 : used * 4);
                    return;
                }
                if (s.hash == h && s.a == a && s.b == b) return;
            }
            perturb >>= 5;
            i = (i * 5 + 1 + perturb) & mask;
        }
    }
    std::vector<std::pair<uint32_t, bool>> items() const {
        std::vector<std::pair<uint32_t, bool>> v;
        for (auto& s : table) if (s.used) v.push_back({s.a, s.b});
        return v;
    }
};

// ------------------------------------------------------------------ macho.py

uint32_t rd32(const std::string& d, size_t o) { uint32_t v; memcpy(&v, d.data() + o, 4); return v; }
uint32_t rd32be(const std::string& d, size_t o) {
    const auto* p = (const unsigned char*)d.data() + o;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

struct Section {
    std::string seg, name;
    uint32_t addr, size, offset, flags, reserved1, reserved2;
    uint32_t type() const { return flags & 0xff; }
};
struct Segment { std::string name; uint32_t va, vs, fo, fs; };
struct Symbol { std::string name; uint32_t val; uint8_t typ, sect; uint16_t desc; };
struct ImportInfo { bool stub; std::string name; };
struct VitaTag {};
struct VitaExport { uint32_t nid, value; bool func; };
struct VitaVar { std::string name; uint32_t addr; };

struct MachO {
    std::string data;
    std::vector<Segment> segments;
    std::vector<std::string> section_order;              // Python dict insertion order
    std::map<std::string, Section> sections;
    std::vector<Section> all_sections;
    bool has_symtab = false, has_dysymtab = false, has_dyld_info = false;
    uint32_t symtab[4]{}, dysymtab[18]{}, dyld_info[10]{};
    std::vector<std::tuple<uint32_t, std::string, int64_t>> bind_addends;
    std::vector<Symbol> symbols;
    uint32_t cpusubtype = 0;
    std::vector<uint32_t> function_starts;   // LC_FUNCTION_STARTS (stripped iOS 4+ games): every function
    std::optional<uint32_t> lc_main;         // LC_MAIN (iOS 6+): the entry point, as an address
    std::optional<uint32_t> unixthread_pc;   // LC_UNIXTHREAD (older games): crt1's start
    // a PS Vita executable (vita_elf.inc)
    bool vita = false;
    std::map<uint32_t, ImportInfo> vita_imports;
    std::vector<VitaVar> vita_vars;
    std::vector<VitaExport> vita_exports;
    std::set<uint32_t> vita_pointer_starts;
    std::string vita_module_name;
    std::array<uint32_t, 3> vita_tls{};       // start, file size, memory size
    uint64_t vita_var_refs = 0;
    MachO(VitaTag, std::string elf);
    template <class Need> void patch_var_refs(uint32_t refs, uint32_t addr, uint32_t base, Need& need);
    bool looks_thumb(uint32_t a) const;

    explicit MachO(std::string d) {
        if (rd32(d, 0) == 0xbebafecau) {                 // fat: take the last 32-bit ARM slice (not ARM64)
            uint32_t n = rd32be(d, 4);
            size_t e = 8 + 20 * (size_t)(n - 1);
            for (uint32_t k = 0; k < n; ++k)
                if (rd32be(d, 8 + 20 * (size_t)k) == 12) e = 8 + 20 * (size_t)k;
            uint32_t off = rd32be(d, e + 8), size = rd32be(d, e + 12);
            d = d.substr(off, size);
        }
        data = std::move(d);
        if (data.size() < 28 || rd32(data, 0) != 0xfeedfaceu) throw std::runtime_error("not a 32-bit Mach-O");
        size_t o = 28;
        cpusubtype = rd32(data, 8);
        uint32_t ncmds = rd32(data, 16);
        uint32_t fs_off = 0, fs_size = 0;
        std::optional<uint64_t> main_off;
        for (uint32_t c = 0; c < ncmds; ++c) {
            uint32_t cmd = rd32(data, o), size = rd32(data, o + 4);
            if (cmd == 1) {
                std::string name = cstr16(o + 8);
                Segment s{name, rd32(data, o + 24), rd32(data, o + 28), rd32(data, o + 32), rd32(data, o + 36)};
                segments.push_back(s);
                uint32_t nsects = rd32(data, o + 48);
                for (uint32_t j = 0; j < nsects; ++j) {
                    size_t so = o + 56 + 68 * (size_t)j;
                    Section sec{name, cstr16(so), rd32(data, so + 32), rd32(data, so + 36), rd32(data, so + 40),
                                rd32(data, so + 56), rd32(data, so + 60), rd32(data, so + 64)};
                    all_sections.push_back(sec);
                    bool have = sections.count(sec.name) != 0;
                    if (name == "__TEXT") {
                        if (!have) { sections[sec.name] = sec; section_order.push_back(sec.name); }
                    } else {
                        if (!have) section_order.push_back(sec.name);
                        sections[sec.name] = sec;
                    }
                }
            } else if (cmd == 2) {
                has_symtab = true;
                for (int k = 0; k < 4; ++k) symtab[k] = rd32(data, o + 8 + 4 * k);
            } else if (cmd == 0xb) {
                has_dysymtab = true;
                for (int k = 0; k < 18; ++k) dysymtab[k] = rd32(data, o + 8 + 4 * k);
            } else if (cmd == 0x22 || cmd == 0x80000022u) {
                has_dyld_info = true;
                for (int k = 0; k < 10; ++k) dyld_info[k] = rd32(data, o + 8 + 4 * k);
            } else if (cmd == 0x26) {
                fs_off = rd32(data, o + 8); fs_size = rd32(data, o + 12);
            } else if (cmd == 0x80000028u) {
                uint64_t v;
                memcpy(&v, data.data() + o + 8, 8);
                main_off = v;
            } else if (cmd == 5 && size >= 16 + 17 * 4 && rd32(data, o + 8) == 1) {   // LC_UNIXTHREAD, ARM state
                unixthread_pc = rd32(data, o + 16 + 15 * 4);
            }
            o += size;
        }
        uint32_t text_va = 0;
        for (auto& s : segments) if (s.name == "__TEXT") text_va = s.va - s.fo;
        if (fs_size) {
            uint64_t at = text_va;
            size_t p = fs_off, end = (size_t)fs_off + fs_size;
            while (p < end) {
                uint64_t v = 0; int sh = 0; uint8_t b;
                do { b = (uint8_t)data.at(p++); v |= (uint64_t)(b & 0x7f) << sh; sh += 7; } while (b & 0x80);
                if (!v) break;
                at += v;
                function_starts.push_back((uint32_t)at);
            }
        }
        if (main_off) lc_main = (uint32_t)(text_va + *main_off);
        // older games (iOS 5 and before) start at crt1's "start" (LC_UNIXTHREAD), which sets up argc/argv
        // and calls main with the first bl: that bl's target is main
        if (!lc_main && unixthread_pc && !(*unixthread_pc & 1)) {
            auto word = [&](uint32_t a, uint32_t* w) {
                for (auto& sg : segments)
                    if (sg.va <= a && a + 4 <= sg.va + sg.fs) { *w = rd32(data, sg.fo + (a - sg.va)); return true; }
                return false;
            };
            // some crt1s (iOS 3) call main through a pointer: ldr ip, =off; add ip, pc, ip; ldr ip, [ip]; blx ip
            uint32_t ip = 0;
            bool ip_known = false;
            for (uint32_t k = 0; k < 24; ++k) {
                uint32_t a = *unixthread_pc + 4 * k, w = 0;
                if (!word(a, &w)) break;
                int32_t off = (int32_t)(w << 8) >> 6;
                if ((w & 0xff000000u) == 0xeb000000u) { lc_main = a + 8 + off; break; }                      // bl
                if ((w & 0xfe000000u) == 0xfa000000u) { lc_main = (a + 8 + off + ((w >> 23) & 2)) | 1; break; }   // blx
                if ((w & 0xfffff000u) == 0xe59fc000u) ip_known = word(a + 8 + (w & 0xfff), &ip);   // ldr ip, [pc, #imm]
                else if (w == 0xe08fc00cu && ip_known) ip += a + 8;                              // add ip, pc, ip
                else if (w == 0xe59cc000u && ip_known) ip_known = word(ip, &ip);                  // ldr ip, [ip]
                else if (w == 0xe12fff3cu && ip_known && ip) { lc_main = ip; break; }             // blx ip
            }
        }        read_symbols();
    }

    std::string cstr16(size_t o) const {
        std::string s = data.substr(o, 16);
        size_t z = s.find('\0');
        return z == std::string::npos ? s : s.substr(0, z);
    }

    void read_symbols() {
        if (!has_symtab) throw std::runtime_error("no symbol table");
        uint32_t symoff = symtab[0], nsyms = symtab[1], stroff = symtab[2];
        symbols.reserve(nsyms);
        for (uint32_t k = 0; k < nsyms; ++k) {
            size_t e = symoff + 12 * (size_t)k;
            uint32_t sx = rd32(data, e);
            uint8_t typ = (uint8_t)data[e + 4], sect = (uint8_t)data[e + 5];
            uint16_t desc;
            memcpy(&desc, data.data() + e + 6, 2);
            uint32_t val = rd32(data, e + 8);
            size_t start = (size_t)stroff + sx;
            size_t end = data.find('\0', start);
            symbols.push_back({data.substr(start, end - start), val, typ, sect, desc});
        }
    }

    std::optional<size_t> file_offset(int64_t addr) const {
        for (auto& s : segments)
            if (s.va <= addr && addr < (int64_t)s.va + s.fs) return (size_t)(s.fo + addr - s.va);
        return std::nullopt;
    }
    std::optional<uint32_t> u32(int64_t addr) const {
        auto off = file_offset(addr);
        if (!off) return std::nullopt;
        if (*off + 4 > data.size()) throw std::runtime_error("read past the end of the file");
        return rd32(data, *off);
    }
    std::optional<uint16_t> u16(int64_t addr) const {
        auto off = file_offset(addr);
        if (!off || *off + 2 > data.size()) return std::nullopt;
        uint16_t v;
        memcpy(&v, data.data() + *off, 2);
        return v;
    }

    std::unordered_map<std::string, uint32_t> own_definitions() const {
        std::unordered_map<std::string, uint32_t> out;
        for (auto& s : symbols)
            if (!(s.typ & 0xe0) && (s.typ & 0xe) == 0xe && (s.typ & 1))
                out.emplace(s.name, s.val | ((s.desc & 8) ? 1u : 0u));
        return out;
    }

    std::set<uint32_t> thumb_functions() const {
        const Section& text = sections.at("__text");
        std::set<uint32_t> out;
        for (auto& s : symbols)
            if (!(s.typ & 0xe0) && (s.typ & 0xe) == 0xe && (s.desc & 8) && text.addr <= s.val && s.val < (uint64_t)text.addr + text.size)
                out.insert(s.val & ~1u);
        return out;
    }

    std::map<uint32_t, ImportInfo> imports() {
        if (vita) return vita_imports;
        std::map<uint32_t, ImportInfo> out;
        uint32_t indoff = dysymtab[12];
        for (auto& sn : section_order) {
            const Section& s = sections.at(sn);
            bool stub;
            uint32_t step;
            if (s.type() == 0x8 && s.reserved2) { stub = true; step = s.reserved2; }
            else if (s.type() == 0x6 || s.type() == 0x7) { stub = false; step = 4; }
            else continue;
            for (uint32_t k = 0; k < s.size / step; ++k) {
                uint32_t idx = rd32(data, indoff + 4 * (size_t)(s.reserved1 + k));
                if (idx & (0x80000000u | 0x40000000u)) continue;
                out[s.addr + k * step] = {stub, symbols.at(idx).name};
            }
        }
        if (has_dyld_info)
            for (auto& [name, addr, addend] : binds(dyld_info[2], dyld_info[3])) {
                if (!out.count(addr) && addend == 0) out[addr] = {false, name};
                else if (addend) bind_addends.push_back({addr, name, addend});
            }
        return out;
    }

    std::vector<std::tuple<std::string, uint32_t, int64_t>> binds(uint32_t start, uint32_t size) const {
        const std::string& d = data;
        size_t p = start, end = (size_t)start + size;
        auto uleb = [&](size_t& q) {
            uint64_t v = 0; int s = 0;
            while (true) { uint8_t b = (uint8_t)d.at(q++); v |= (uint64_t)(b & 0x7f) << s; s += 7; if (!(b & 0x80)) return v; }
        };
        auto sleb = [&](size_t& q) {
            int64_t v = 0; int s = 0;
            while (true) {
                uint8_t b = (uint8_t)d.at(q++);
                v |= (int64_t)(b & 0x7f) << s; s += 7;
                if (!(b & 0x80)) return (b & 0x40) ? v - ((int64_t)1 << s) : v;
            }
        };
        std::vector<uint32_t> bases;
        for (auto& s : segments) bases.push_back(s.va);
        std::vector<std::tuple<std::string, std::optional<uint32_t>, int64_t>> out;
        std::string sym;
        bool have_sym = false;
        uint32_t seg = 0;
        uint64_t off = 0;
        int64_t addend = 0;
        auto at = [&]() -> std::optional<uint32_t> {
            if (seg < bases.size()) return (uint32_t)((bases[seg] + off) & 0xffffffffu);
            return std::nullopt;
        };
        while (p < end) {
            uint8_t b = (uint8_t)d.at(p++);
            uint8_t op = b & 0xf0, imm = b & 0x0f;
            if (op == 0x00) break;
            else if (op == 0x10 || op == 0x30 || op == 0x50) {}
            else if (op == 0x20) uleb(p);
            else if (op == 0x40) { size_t e = d.find('\0', p); sym = d.substr(p, e - p); have_sym = true; p = e + 1; }
            else if (op == 0x60) addend = sleb(p);
            else if (op == 0x70) { seg = imm; off = uleb(p); }
            else if (op == 0x80) { uint64_t v = uleb(p); off = (off + v) & 0xffffffffu; }
            else if (op == 0x90) { out.push_back({sym, at(), addend}); off += 4; }
            else if (op == 0xa0) { out.push_back({sym, at(), addend}); uint64_t v = uleb(p); off = (off + 4 + v) & 0xffffffffu; }
            else if (op == 0xb0) { out.push_back({sym, at(), addend}); off += 4 + (uint64_t)imm * 4; }
            else if (op == 0xc0) {
                uint64_t n = uleb(p), skip = uleb(p);
                for (uint64_t k = 0; k < n; ++k) { out.push_back({sym, at(), addend}); off += 4 + skip; }
            } else {
                char m[48];
                snprintf(m, sizeof m, "bind opcode %#x", b);
                throw std::runtime_error(m);
            }
        }
        (void)have_sym;
        std::vector<std::tuple<std::string, uint32_t, int64_t>> r;
        for (auto& [s, a, ad] : out) if (a) r.push_back({s, *a, ad});
        return r;
    }

    std::map<uint32_t, std::string> functions() const {
        const Section& text = sections.at("__text");
        std::map<uint32_t, std::string> out;
        for (auto& s : symbols) {
            if (s.typ & 0xe0) continue;
            if ((s.typ & 0xe) == 0xe && text.addr <= s.val && s.val < (uint64_t)text.addr + text.size) out.emplace(s.val, s.name);
        }
        return out;
    }
};

#include "vita_elf.inc"

// ------------------------------------------------------------------ arm.py

enum Kind {
    K_UNDEF, K_NOP, K_BLX_IMM, K_MUL, K_MULL, K_SWP, K_LDREX, K_STREX, K_LDRH, K_LDRSB, K_LDRSH, K_STRH, K_LDRD, K_STRD,
    K_BX, K_BLX_REG, K_CLZ, K_MRS, K_MSR, K_SMULXY, K_QADD, K_DP, K_LDR, K_STR, K_EXT, K_REV, K_REV16, K_REVSH, K_SAT,
    K_LDM, K_STM, K_BL, K_B, K_VMOV2, K_VLDR, K_VSTR, K_VLDM, K_VSTM, K_SVC, K_VMOV_S, K_VMOV_D32, K_VMRS, K_VMSR,
    K_VFP3, K_VFP2,
    K_T2,  // ARMv7 Thumb-2 operations with no ARMv6 equivalent here (vop names it)
    K_NEON // Advanced SIMD: word is the ARM encoding, run by the runtime's neon()
};
const char* const KIND_NAMES[] = {
    "undef", "nop", "blx_imm", "mul", "mull", "swp", "ldrex", "strex", "ldrh", "ldrsb", "ldrsh", "strh", "ldrd", "strd",
    "bx", "blx_reg", "clz", "mrs", "msr", "smulxy", "qadd", "dp", "ldr", "str", "ext", "rev", "rev16", "revsh", "sat",
    "ldm", "stm", "bl", "b", "vmov2", "vldr", "vstr", "vldm", "vstm", "svc", "vmov_s", "vmov_d32", "vmrs", "vmsr",
    "vfp3", "vfp2", "t2", "neon"};
const char* const DP_OPS[] = {"and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "tst", "teq", "cmp", "cmn", "orr", "mov", "bic", "mvn"};
enum Op { OP_AND, OP_EOR, OP_SUB, OP_RSB, OP_ADD, OP_ADC, OP_SBC, OP_RSC, OP_TST, OP_TEQ, OP_CMP, OP_CMN, OP_ORR, OP_MOV, OP_BIC, OP_MVN };

// An Insn's fields; has_* says whether the Python dict had the key (the emitter tests for that).
struct Insn {
    uint32_t addr = 0, word = 0;
    Kind kind = K_UNDEF;
    int cond = 14;
    int ilen = 4;
    bool thumb = false;
    // generic fields
    int op = 0;            // dp op index, or op for smulxy/qadd, or vfp op (string below)
    std::string vop;       // vfp3/vfp2 op name
    int s = 0, rn = 0, rd = 0, rm = 0, rs = 0, stype = 0, sh = 0, imm_rot = 0;
    int64_t imm = 0;
    bool has_rd = false, has_rm = false, has_rs = false, has_sh = false, has_stype = false, has_imm = false, imm_none = false;
    int p = 0, u = 0, wb = 0, byte = 0, l = 0, acc = 0, sign_ = 0, user = 0, regs = 0, x = 0, y = 0;
    int rdhi = 0, rdlo = 0, signed_ = 0, spsr = 0, mask = 0, rot = 0, unsigned_ = 0, sat = 0, asr = 0;
    std::string size;      // ext: "b", "h", "b16"
    int64_t target = 0;
    // vfp
    bool dbl = false;
    int vd = 0, count = 0, words = 0, to_core = 0, rt = 0, rt2 = 0, vm = 0, sn = 0, dn = 0, half = 0, reg = 0;
    int d = 0, n = 0, m = 0;
};

inline uint32_t bits(uint32_t w, int hi, int lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); }
inline uint32_t ror(uint32_t v, int n) { n &= 31; return n ? ((v >> n) | (v << (32 - n))) : v; }

void shifter(uint32_t w, Insn& i) {
    if (w & (1u << 25)) {
        int rot = bits(w, 11, 8) * 2;
        i.imm = ror(bits(w, 7, 0), rot); i.has_imm = true; i.imm_rot = rot;
        return;
    }
    i.rm = bits(w, 3, 0); i.has_rm = true;
    i.stype = bits(w, 6, 5); i.has_stype = true;
    if (w & (1u << 4)) { i.rs = bits(w, 11, 8); i.has_rs = true; }
    else { i.sh = bits(w, 11, 7); i.has_sh = true; }
}

Insn mk(uint32_t a, uint32_t w, Kind k, int cond) { Insn i; i.addr = a; i.word = w; i.kind = k; i.cond = cond; return i; }

void imm_op(Insn& i, int64_t imm);
void reg_op(Insn& i, int rm, int stype, int sh);
// an ARMv7 ARM-mode instruction that's emitted like its Thumb-2 twin (K_T2 with the same vop)
Insn armop(uint32_t a, uint32_t w, const char* vop, int cond) { Insn i = mk(a, w, K_T2, cond); i.vop = vop; return i; }

Insn decode(uint32_t w, uint32_t a) {
    int cond = w >> 28;
    uint32_t op = bits(w, 27, 25);
    if (cond == 0xf) {
        if (op == 0b101) {
            int64_t off = bits(w, 23, 0);
            off = ((off & (1 << 23)) ? off - (1 << 24) : off) * 4 + (bits(w, 24, 24) << 1);
            Insn i = mk(a, w, K_BLX_IMM, 14); i.target = (a + 8 + off) & 0xffffffff; return i;
        }
        if ((w & 0x0d70f000) == 0x0550f000) return mk(a, w, K_NOP, 14);
        if ((w & 0xffffffe0u) == 0xf57ff040u || (w & 0xfffffff0u) == 0xf57ff060u || w == 0xf57ff01fu)   // dsb / dmb / isb / clrex
            return mk(a, w, K_NOP, 14);
        if ((w & 0xfe000000u) == 0xf2000000u || (w & 0xff100000u) == 0xf4000000u) return mk(a, w, K_NEON, 14);   // Advanced SIMD
        return mk(a, w, K_UNDEF, cond);
    }
    if (op == 0b000 || op == 0b001) {
        if (op == 0b000 && (w & 0x90) == 0x90) {
            if ((w & 0x0ff000f0) == 0x00600090) {   // mls (ARMv7): rd = ra - rn * rm
                Insn i = armop(a, w, "mls", cond); i.rd = bits(w, 19, 16); i.has_rd = true; i.rt = bits(w, 15, 12);
                i.rn = bits(w, 3, 0); i.rm = bits(w, 11, 8); i.has_rm = true; return i;
            }
            if (bits(w, 6, 5) == 0) {
                if (bits(w, 27, 22) == 0) {
                    Insn i = mk(a, w, K_MUL, cond);
                    i.acc = bits(w, 21, 21); i.s = bits(w, 20, 20); i.rd = bits(w, 19, 16); i.has_rd = true;
                    i.rn = bits(w, 15, 12); i.rs = bits(w, 11, 8); i.has_rs = true; i.rm = bits(w, 3, 0); i.has_rm = true;
                    return i;
                }
                if (bits(w, 27, 23) == 0b00001) {
                    Insn i = mk(a, w, K_MULL, cond);
                    i.signed_ = bits(w, 22, 22); i.acc = bits(w, 21, 21); i.s = bits(w, 20, 20);
                    i.rdhi = bits(w, 19, 16); i.rdlo = bits(w, 15, 12); i.rs = bits(w, 11, 8); i.has_rs = true;
                    i.rm = bits(w, 3, 0); i.has_rm = true;
                    return i;
                }
                if (bits(w, 27, 23) == 0b00010 && bits(w, 21, 20) == 0) {
                    Insn i = mk(a, w, K_SWP, cond);
                    i.byte = bits(w, 22, 22); i.rn = bits(w, 19, 16); i.rd = bits(w, 15, 12); i.has_rd = true;
                    i.rm = bits(w, 3, 0); i.has_rm = true;
                    return i;
                }
                if (bits(w, 27, 23) == 0b00011) {
                    Insn i = mk(a, w, bits(w, 20, 20) ? K_LDREX : K_STREX, cond);
                    i.rn = bits(w, 19, 16); i.rd = bits(w, 15, 12); i.has_rd = true; i.rm = bits(w, 3, 0); i.has_rm = true;
                    return i;
                }
                return mk(a, w, K_UNDEF, cond);
            }
            int p = bits(w, 24, 24), u = bits(w, 23, 23), im = bits(w, 22, 22), wb = bits(w, 21, 21), l = bits(w, 20, 20);
            int sh = bits(w, 6, 5);
            Kind kind = l ? (sh == 1 ? K_LDRH : sh == 2 ? K_LDRSB : K_LDRSH) : (sh == 1 ? K_STRH : sh == 2 ? K_LDRD : K_STRD);
            Insn i = mk(a, w, kind, cond);
            i.p = p; i.u = u; i.wb = wb; i.rn = bits(w, 19, 16); i.rd = bits(w, 15, 12); i.has_rd = true;
            if (im) { i.imm = (bits(w, 11, 8) << 4) | bits(w, 3, 0); i.has_imm = true; }
            else { i.rm = bits(w, 3, 0); i.has_rm = true; }
            return i;
        }
        if ((w & 0x0ff00000) == 0x03000000 || (w & 0x0ff00000) == 0x03400000) {   // movw / movt (ARMv7)
            uint32_t imm16 = (bits(w, 19, 16) << 12) | bits(w, 11, 0);
            if (!(w & 0x00400000)) { Insn i = mk(a, w, K_DP, cond); i.op = OP_MOV; i.s = 0; i.rd = bits(w, 15, 12); i.has_rd = true; i.rn = 0; imm_op(i, imm16); return i; }
            Insn i = armop(a, w, "movt", cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.imm = imm16; i.has_imm = true; return i;
        }
        uint32_t opc = bits(w, 24, 21);
        int s = bits(w, 20, 20);
        if ((opc >> 2) == 0b10 && !s) {
            if ((w & 0x0ffffff0) == 0x012fff10) { Insn i = mk(a, w, K_BX, cond); i.rm = bits(w, 3, 0); i.has_rm = true; return i; }
            if ((w & 0x0ffffff0) == 0x012fff30) { Insn i = mk(a, w, K_BLX_REG, cond); i.rm = bits(w, 3, 0); i.has_rm = true; return i; }
            if ((w & 0x0fff0ff0) == 0x016f0f10) {
                Insn i = mk(a, w, K_CLZ, cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.rm = bits(w, 3, 0); i.has_rm = true; return i;
            }
            if ((w & 0x0fbf0fff) == 0x010f0000) { Insn i = mk(a, w, K_MRS, cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.spsr = bits(w, 22, 22); return i; }
            if ((w & 0x0fb0fff0) == 0x0120f000 || (w & 0x0fb0f000) == 0x0320f000) {
                if ((w & 0x0ffffff0) == 0x0320f000) return mk(a, w, K_NOP, cond);
                Insn i = mk(a, w, K_MSR, cond);
                i.mask = bits(w, 19, 16); i.rm = bits(w, 3, 0); i.has_rm = true; i.has_imm = true;
                if (!((w >> 25) & 1)) i.imm_none = true;
                else i.imm = ror(bits(w, 7, 0), bits(w, 11, 8) * 2);
                return i;
            }
            if (bits(w, 27, 23) == 0b00010 && bits(w, 20, 20) == 0 && bits(w, 7, 7) == 1 && bits(w, 4, 4) == 0) {
                Insn i = mk(a, w, K_SMULXY, cond);
                i.op = bits(w, 22, 21); i.x = bits(w, 5, 5); i.y = bits(w, 6, 6);
                i.rd = bits(w, 19, 16); i.has_rd = true; i.rn = bits(w, 15, 12); i.rs = bits(w, 11, 8); i.has_rs = true;
                i.rm = bits(w, 3, 0); i.has_rm = true;
                return i;
            }
            if (bits(w, 27, 23) == 0b00010 && bits(w, 7, 4) == 0b0101) {
                Insn i = mk(a, w, K_QADD, cond);
                i.op = bits(w, 22, 21); i.rd = bits(w, 15, 12); i.has_rd = true; i.rn = bits(w, 19, 16); i.rm = bits(w, 3, 0); i.has_rm = true;
                return i;
            }
            return mk(a, w, K_UNDEF, cond);
        }
        Insn i = mk(a, w, K_DP, cond);
        i.op = opc; i.s = s; i.rn = bits(w, 19, 16); i.rd = bits(w, 15, 12); i.has_rd = true;
        shifter(w, i);
        // add/sub pc, pc, #n: a jump to a fixed place (the setjmp-style exception setup of SJLJ code uses
        // "add pc, pc, #0" to step over its landing pad)
        if (i.rd == 15 && i.rn == 15 && !i.s && i.has_imm && !i.has_rm && (opc == OP_ADD || opc == OP_SUB)) {
            Insn b = mk(a, w, K_B, cond);
            b.target = (a + 8 + (opc == OP_ADD ? (int64_t)i.imm : -(int64_t)i.imm)) & 0xffffffff;
            return b;
        }
        return i;
    }
    if (op == 0b010 || (op == 0b011 && !(w & 0x10))) {
        Insn i = mk(a, w, bits(w, 20, 20) ? K_LDR : K_STR, cond);
        i.p = bits(w, 24, 24); i.u = bits(w, 23, 23); i.byte = bits(w, 22, 22); i.wb = bits(w, 21, 21);
        i.rn = bits(w, 19, 16); i.rd = bits(w, 15, 12); i.has_rd = true;
        if (op == 0b010) { i.imm = bits(w, 11, 0); i.has_imm = true; }
        else { i.rm = bits(w, 3, 0); i.has_rm = true; i.stype = bits(w, 6, 5); i.has_stype = true; i.sh = bits(w, 11, 7); i.has_sh = true; }
        return i;
    }
    if (op == 0b011) {
        if ((w & 0x0f8000f0) == 0x06800070 || (w & 0x0f8000f0) == 0x06a00070 || (w & 0x0f8000f0) == 0x06e00070 ||
            (w & 0x0fb000f0) == 0x06b00070 || (w & 0x0ff000f0) == 0x06f00070) {
            bool sign = !bits(w, 22, 22);
            uint32_t sz = bits(w, 21, 20);
            if (sz == 1) return mk(a, w, K_UNDEF, cond);
            Insn i = mk(a, w, K_EXT, cond);
            i.sign_ = sign; i.size = sz == 0 ? "b16" : sz == 2 ? "b" : "h";
            i.rn = bits(w, 19, 16); i.rd = bits(w, 15, 12); i.has_rd = true; i.rot = bits(w, 11, 10) * 8; i.rm = bits(w, 3, 0); i.has_rm = true;
            return i;
        }
        if ((w & 0x0fa00070) == 0x07a00050) {   // sbfx / ubfx (ARMv7)
            Insn i = armop(a, w, bits(w, 22, 22) ? "ubfx" : "sbfx", cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.rn = bits(w, 3, 0);
            i.sh = bits(w, 11, 7); i.sat = bits(w, 20, 16) + 1; return i;
        }
        if ((w & 0x0fe00070) == 0x07c00010) {   // bfi / bfc (ARMv7)
            Insn i = armop(a, w, bits(w, 3, 0) == 15 ? "bfc" : "bfi", cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.rn = bits(w, 3, 0);
            i.sh = bits(w, 11, 7); i.sat = bits(w, 20, 16); return i;
        }
        if ((w & 0x0ff00030) == 0x06800010) {   // pkhbt / pkhtb (ARMv6)
            Insn i = armop(a, w, bits(w, 6, 6) ? "pkhtb" : "pkhbt", cond);
            i.rn = bits(w, 19, 16); i.rd = bits(w, 15, 12); i.has_rd = true;
            reg_op(i, bits(w, 3, 0), bits(w, 6, 6) ? 2 : 0, bits(w, 11, 7));
            return i;
        }
        if ((w & 0x0ff000d0) == 0x075000d0) {   // smmls (ARMv6)
            Insn i = armop(a, w, "smmls", cond); i.rd = bits(w, 19, 16); i.has_rd = true;
            i.rn = bits(w, 3, 0); i.rm = bits(w, 11, 8); i.has_rm = true; i.rt = bits(w, 15, 12); i.x = bits(w, 5, 5); return i;
        }
        if ((w & 0x0ff000d0) == 0x07500010) {   // smmul / smmla (ARMv6): rd = bits 19-16, ra = 15-12, rm = 11-8, rn = 3-0
            uint32_t ra = bits(w, 15, 12);
            Insn i = armop(a, w, ra == 15 ? "smmul" : "smmla", cond); i.rd = bits(w, 19, 16); i.has_rd = true;
            i.rn = bits(w, 3, 0); i.rm = bits(w, 11, 8); i.has_rm = true; i.rt = ra; i.x = bits(w, 5, 5); return i;
        }
        if ((w & 0x0fff0ff0) == 0x06ff0f30) { Insn i = armop(a, w, "rbit", cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.rm = bits(w, 3, 0); i.has_rm = true; return i; }
        if ((w & 0x0fff0ff0) == 0x06bf0f30) { Insn i = mk(a, w, K_REV, cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.rm = bits(w, 3, 0); i.has_rm = true; return i; }
        if ((w & 0x0fff0ff0) == 0x06bf0fb0) { Insn i = mk(a, w, K_REV16, cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.rm = bits(w, 3, 0); i.has_rm = true; return i; }
        if ((w & 0x0fff0ff0) == 0x06ff0fb0) { Insn i = mk(a, w, K_REVSH, cond); i.rd = bits(w, 15, 12); i.has_rd = true; i.rm = bits(w, 3, 0); i.has_rm = true; return i; }
        if ((w & 0x0fe00030) == 0x06a00010 || (w & 0x0fe00030) == 0x06e00010) {
            Insn i = mk(a, w, K_SAT, cond);
            i.unsigned_ = bits(w, 22, 22); i.sat = bits(w, 20, 16); i.rd = bits(w, 15, 12); i.has_rd = true;
            i.sh = bits(w, 11, 7); i.has_sh = true; i.asr = bits(w, 6, 6); i.rn = bits(w, 3, 0);
            return i;
        }
        return mk(a, w, K_UNDEF, cond);
    }
    if (op == 0b100) {
        Insn i = mk(a, w, bits(w, 20, 20) ? K_LDM : K_STM, cond);
        i.p = bits(w, 24, 24); i.u = bits(w, 23, 23); i.user = bits(w, 22, 22); i.wb = bits(w, 21, 21);
        i.rn = bits(w, 19, 16); i.regs = bits(w, 15, 0);
        return i;
    }
    if (op == 0b101) {
        int64_t off = bits(w, 23, 0);
        off = ((off & (1 << 23)) ? off - (1 << 24) : off) * 4;
        Insn i = mk(a, w, (w & (1u << 24)) ? K_BL : K_B, cond);
        i.target = (a + 8 + off) & 0xffffffff;
        return i;
    }
    uint32_t cp = bits(w, 11, 8);
    if (op == 0b110) {
        if (cp != 10 && cp != 11) return mk(a, w, K_UNDEF, cond);
        if (bits(w, 24, 21) == 0b0010) {
            int vm = bits(w, 3, 0), mbit = bits(w, 5, 5);
            Insn i = mk(a, w, K_VMOV2, cond);
            i.to_core = bits(w, 20, 20); i.dbl = cp == 11; i.rt = bits(w, 15, 12); i.rt2 = bits(w, 19, 16);
            i.vm = cp == 11 ? vm : (vm << 1) | mbit;
            return i;
        }
        int p = bits(w, 24, 24), u = bits(w, 23, 23), dd = bits(w, 22, 22), wb = bits(w, 21, 21), l = bits(w, 20, 20);
        int rn = bits(w, 19, 16), vd = bits(w, 15, 12), imm8 = bits(w, 7, 0);
        bool dbl = cp == 11;
        int reg = dbl ? vd : (vd << 1) | dd;
        if (p && !wb) {
            Insn i = mk(a, w, l ? K_VLDR : K_VSTR, cond);
            i.dbl = dbl; i.vd = reg; i.rn = rn; i.u = u; i.imm = imm8 * 4; i.has_imm = true;
            return i;
        }
        Insn i = mk(a, w, l ? K_VLDM : K_VSTM, cond);
        i.dbl = dbl; i.vd = reg; i.rn = rn; i.p = p; i.u = u; i.wb = wb; i.count = dbl ? imm8 / 2 : imm8; i.words = imm8;
        return i;
    }
    if (w & (1u << 24)) { Insn i = mk(a, w, K_SVC, cond); i.imm = bits(w, 23, 0); i.has_imm = true; return i; }
    if (cp != 10 && cp != 11) return mk(a, w, K_UNDEF, cond);
    bool dbl = cp == 11;
    if (w & 0x10) {
        int opc1 = bits(w, 23, 21), l = bits(w, 20, 20);
        int vn = bits(w, 19, 16), rt = bits(w, 15, 12), nbit = bits(w, 7, 7);
        if (opc1 == 0 && !dbl) { Insn i = mk(a, w, K_VMOV_S, cond); i.to_core = l; i.sn = (vn << 1) | nbit; i.rt = rt; return i; }
        if ((opc1 == 0 || opc1 == 1) && dbl && bits(w, 6, 5) == 0) { Insn i = mk(a, w, K_VMOV_D32, cond); i.to_core = l; i.dn = vn; i.half = opc1; i.rt = rt; return i; }
        if (opc1 == 7) { Insn i = mk(a, w, l ? K_VMRS : K_VMSR, cond); i.reg = vn; i.rt = rt; return i; }
        if (dbl) return mk(a, w, K_NEON, cond);   // vdup from a core register, vmov to / from 8- and 16-bit lanes
        return mk(a, w, K_UNDEF, cond);
    }
    int p = bits(w, 23, 23), dbit = bits(w, 22, 22), q = bits(w, 21, 21), r = bits(w, 20, 20), s = bits(w, 6, 6);
    int vn = bits(w, 19, 16), vd = bits(w, 15, 12), nbit = bits(w, 7, 7), mbit = bits(w, 5, 5), vm = bits(w, 3, 0);
    auto sreg = [](int v, int b) { return (v << 1) | b; };
    int rd = dbl ? vd : sreg(vd, dbit), rn = dbl ? vn : sreg(vn, nbit), rm = dbl ? vm : sreg(vm, mbit);
    int pqrs = (p << 3) | (q << 2) | (r << 1) | s;
    static const char* const ops[] = {"vmla", "vmls", "vnmls", "vnmla", "vmul", "vnmul", "vadd", "vsub", "vdiv"};
    if (pqrs <= 8) {
        Insn i = mk(a, w, K_VFP3, cond);
        i.vop = ops[pqrs]; i.dbl = dbl; i.d = rd; i.n = rn; i.m = rm;
        return i;
    }
    if (pqrs == 14 && bits(w, 7, 4) == 0) {   // vmov #imm (VFPv3): the constant's bits in imm
        uint32_t imm8 = (vn << 4) | vm;
        Insn i = mk(a, w, K_VFP2, cond);
        i.vop = "vmovi"; i.dbl = dbl; i.d = rd; i.m = 0;
        uint64_t b6 = (imm8 >> 6) & 1;
        if (dbl) i.imm = (int64_t)(((uint64_t)(imm8 >> 7) << 63) | ((b6 ^ 1) << 62) | ((b6 ? 0xffull : 0) << 54) | ((uint64_t)(imm8 & 0x3f) << 48));
        else i.imm = (int64_t)(((uint64_t)(imm8 >> 7) << 31) | ((b6 ^ 1) << 30) | ((b6 ? 0x1full : 0) << 25) | ((uint64_t)(imm8 & 0x3f) << 19));
        return i;
    }
    if (pqrs != 15) return mk(a, w, K_UNDEF, cond);
    int ext = (vn << 1) | nbit;
    const char* name = nullptr;
    switch (ext) {
    case 0: name = "vmov"; break; case 1: name = "vabs"; break; case 2: name = "vneg"; break; case 3: name = "vsqrt"; break;
    // half precision (VFPv3-FP16, which the PS Vita's Cortex-A9 has): vcvtb/vcvtt between F16 and F32
    case 4: case 5: case 6: case 7:
        if (dbl) return mk(a, w, K_UNDEF, cond);
        { Insn i = mk(a, w, K_VFP2, cond);
          static const char* const h[] = {"vcvtb_f32_f16", "vcvtt_f32_f16", "vcvtb_f16_f32", "vcvtt_f16_f32"};
          i.vop = h[ext - 4]; i.dbl = false; i.d = sreg(vd, dbit); i.m = sreg(vm, mbit); return i; }
    case 8: name = "vcmp"; break; case 9: name = "vcmpe"; break; case 10: name = "vcmpz"; break; case 11: name = "vcmpez"; break;
    case 15: name = "vcvt_prec"; break; case 16: name = "vcvt_from_u"; break; case 17: name = "vcvt_from_s"; break;
    case 24: name = "vcvt_to_u"; break; case 25: name = "vcvt_to_uz"; break; case 26: name = "vcvt_to_s"; break; case 27: name = "vcvt_to_sz"; break;
    default: return mk(a, w, K_UNDEF, cond);
    }
    std::string nm = name;
    Insn i = mk(a, w, K_VFP2, cond);
    i.vop = nm;
    if (nm == "vcvt_prec") {
        if (dbl) { i.dbl = true; i.d = sreg(vd, dbit); i.m = vm; }
        else { i.dbl = false; i.d = vd; i.m = sreg(vm, mbit); }
        return i;
    }
    if (nm == "vcvt_from_u" || nm == "vcvt_from_s") { i.dbl = dbl; i.d = rd; i.m = sreg(vm, mbit); return i; }
    if (nm.rfind("vcvt_to", 0) == 0) { i.dbl = dbl; i.d = sreg(vd, dbit); i.m = rm; return i; }
    i.dbl = dbl; i.d = rd; i.m = rm;
    return i;
}


Insn tI(uint32_t a, uint32_t h, Kind k, int cond = 14) { Insn i = mk(a, h, k, cond); i.ilen = 2; i.thumb = true; return i; }
Insn tdp(uint32_t a, uint32_t h, int op, int rd, int rn, int s) {
    Insn i = tI(a, h, K_DP); i.op = op; i.rd = rd; i.has_rd = true; i.rn = rn; i.s = s; return i;
}
void reg_op(Insn& i, int rm, int stype, int sh) { i.rm = rm; i.has_rm = true; i.stype = stype; i.has_stype = true; i.sh = sh; i.has_sh = true; }
void imm_op(Insn& i, int64_t imm) { i.imm = imm; i.has_imm = true; i.imm_rot = 0; }

// ------------------------------------------------------------------ ARMv7 Thumb-2 (32-bit encodings)
// Everything here used to decode as undef (ARMv6 games have none of it), so the older games' code is unchanged.
// Operations ARMv6 also has use the same Insn kinds; the rest are K_T2 with vop naming them.

uint32_t thumb_expand_imm(uint32_t imm12, bool& rotated) {
    uint32_t v = imm12 & 0xff;
    rotated = false;
    if ((imm12 >> 10) == 0) {
        switch ((imm12 >> 8) & 3) {
        case 0: return v;
        case 1: return v | (v << 16);
        case 2: return (v << 8) | (v << 24);
        default: return v | (v << 8) | (v << 16) | (v << 24);
        }
    }
    rotated = true;
    return ror(0x80 | (imm12 & 0x7f), imm12 >> 7);
}

Insn t2(uint32_t a, uint32_t h, uint32_t h2, Kind k, int cond = 14) {
    Insn i = mk(a, (h << 16) | h2, k, cond); i.ilen = 4; i.thumb = true; return i;
}
Insn t2op(uint32_t a, uint32_t h, uint32_t h2, const char* vop) { Insn i = t2(a, h, h2, K_T2); i.vop = vop; return i; }

// data processing with an operand already set up: the thumb op numbers (shifted register and modified immediate
// share them); ORN / MVN-as-ORN become K_T2 "orn"
bool t2_dp(Insn& i, int opc, int s, int rn, int rd) {
    static const int map[16] = {OP_AND, OP_BIC, OP_ORR, -2, OP_EOR, -1, -1, -1, OP_ADD, -1, OP_ADC, OP_SBC, -1, OP_SUB, OP_RSB, -1};
    int op = map[opc];
    if (op == -1) return false;
    i.s = s; i.rn = rn; i.rd = rd; i.has_rd = true;
    if (op == -2) {   // orn (rn 15: mvn)
        if (rn == 15) { i.kind = K_DP; i.op = OP_MVN; return true; }
        i.kind = K_T2; i.vop = "orn"; return true;
    }
    i.kind = K_DP;
    i.op = op;
    if (rd == 15 && s) {
        if (op == OP_AND) i.op = OP_TST;
        else if (op == OP_EOR) i.op = OP_TEQ;
        else if (op == OP_ADD) i.op = OP_CMN;
        else if (op == OP_SUB) i.op = OP_CMP;
        else return false;
    }
    if (op == OP_ORR && rn == 15) i.op = OP_MOV;
    return true;
}

// loads and stores of one register: word and unsigned byte as LDR/STR, halfword and signed as K_T2 "mem"
Insn t2_ldst(uint32_t a, uint32_t h, uint32_t h2, bool load, int size, bool sign) {
    int rn = bits(h, 3, 0), rt = bits(h2, 15, 12);
    if (load && rn == 15) {   // literal
        int64_t imm = bits(h2, 11, 0);
        int64_t addr = (((int64_t)a + 4) & ~3LL) + (bits(h, 7, 7) ? imm : -imm);
        if (size == 2 && !sign) {
            Insn i = t2(a, h, h2, K_LDR); i.p = 1; i.u = bits(h, 7, 7); i.byte = 0; i.wb = 0; i.rn = 15; i.rd = rt; i.has_rd = true;
            i.imm = imm; i.has_imm = true; return i;
        }
        if (rt == 15) return t2(a, h, h2, K_NOP);   // pli
        Insn i = t2op(a, h, h2, "ldlit"); i.rd = rt; i.has_rd = true; i.target = addr & 0xffffffff; i.half = size; i.sign_ = sign; return i;
    }
    Insn i = t2(a, h, h2, K_UNDEF);
    i.rn = rn; i.rd = rt; i.has_rd = true;
    if (bits(h, 7, 7)) { i.p = 1; i.u = 1; i.wb = 0; i.imm = bits(h2, 11, 0); i.has_imm = true; }
    else if (bits(h2, 11, 11)) { i.p = bits(h2, 10, 10); i.u = bits(h2, 9, 9); i.wb = bits(h2, 8, 8); i.imm = bits(h2, 7, 0); i.has_imm = true; }
    else if (bits(h2, 11, 6) == 0) { i.p = 1; i.u = 1; i.wb = 0; reg_op(i, bits(h2, 3, 0), 0, bits(h2, 5, 4)); }
    else return t2(a, h, h2, K_UNDEF);
    if (load && rt == 15 && size < 2) return t2(a, h, h2, K_NOP);   // pld / pli
    if (size == 2 || (size == 0 && !sign)) { i.kind = load ? K_LDR : K_STR; i.byte = size == 0; return i; }
    i.kind = K_T2; i.vop = "mem"; i.l = load; i.half = size; i.sign_ = sign;
    return i;
}

// VFP / Advanced SIMD registers numbered with their top bit (D:Vd etc.), which ARMv6's 16 doubles didn't need
void t2_vfp_regs(Insn& i, uint32_t w) {
    int D = bits(w, 22, 22), N = bits(w, 7, 7), M = bits(w, 5, 5);
    switch (i.kind) {
    case K_VLDR: case K_VSTR: case K_VLDM: case K_VSTM: if (i.dbl) i.vd |= D << 4; break;
    case K_VMOV2: if (i.dbl) i.vm |= M << 4; break;
    case K_VMOV_D32: i.dn |= N << 4; break;
    case K_VFP3: if (i.dbl) { i.d |= D << 4; i.n |= N << 4; i.m |= M << 4; } break;
    case K_VFP2:
        if (i.vop == "vcvt_prec") { if (i.dbl) i.m |= M << 4; else i.d |= D << 4; }
        else if (i.vop == "vcvt_from_u" || i.vop == "vcvt_from_s") { if (i.dbl) i.d |= D << 4; }
        else if (i.vop.rfind("vcvt_to", 0) == 0) { if (i.dbl) i.m |= M << 4; }
        else if (i.dbl) { i.d |= D << 4; i.m |= M << 4; }
        break;
    default: break;
    }
}

Insn decode_thumb2_impl(uint32_t h, uint32_t h2, uint32_t a) {
    uint32_t op1 = bits(h, 12, 11), op2 = bits(h, 10, 4);
    if (op1 == 1) {
        if ((op2 & 0x64) == 0x00) {   // load / store multiple
            int opm = bits(h, 8, 7);
            if (opm != 1 && opm != 2) return t2(a, h, h2, K_UNDEF);
            Insn i = t2(a, h, h2, bits(h, 4, 4) ? K_LDM : K_STM);
            i.p = opm == 2; i.u = opm == 1; i.user = 0; i.wb = bits(h, 5, 5); i.rn = bits(h, 3, 0); i.regs = h2;
            return i;
        }
        if ((op2 & 0x64) == 0x04) {   // load / store dual or exclusive, table branch
            int o1 = bits(h, 8, 7), o2 = bits(h, 5, 4), rn = bits(h, 3, 0), rt = bits(h2, 15, 12), r2 = bits(h2, 11, 8);
            if (o1 == 0 && o2 <= 1) {
                Insn i = t2op(a, h, h2, o2 ? "ldrex" : "strex");
                i.rn = rn; i.rt = rt; i.rd = r2; i.has_rd = true; i.imm = bits(h2, 7, 0) * 4; i.half = 2; return i;
            }
            if ((o1 & 2) || (o2 & 2)) {
                Insn i = t2op(a, h, h2, bits(h, 4, 4) ? "ldrd" : "strd");
                i.p = bits(h, 8, 8); i.u = bits(h, 7, 7); i.wb = bits(h, 5, 5); i.rn = rn; i.rt = rt; i.rt2 = r2;
                i.imm = bits(h2, 7, 0) * 4; i.has_imm = true;
                return i;
            }
            int op3 = bits(h2, 7, 4);
            if (o1 == 1 && o2 == 1) {
                if (op3 <= 1) { Insn i = t2op(a, h, h2, op3 ? "tbh" : "tbb"); i.rn = rn; i.rm = bits(h2, 3, 0); i.has_rm = true; return i; }
                if (op3 == 4 || op3 == 5 || op3 == 7) {
                    Insn i = t2op(a, h, h2, "ldrex"); i.rn = rn; i.rt = rt; i.rt2 = r2; i.imm = 0; i.half = op3 == 4 ? 0 : op3 == 5 ? 1 : 3; return i;
                }
            }
            if (o1 == 1 && o2 == 0 && (op3 == 4 || op3 == 5 || op3 == 7)) {
                Insn i = t2op(a, h, h2, "strex"); i.rn = rn; i.rt = rt; i.rt2 = r2; i.rd = bits(h2, 3, 0); i.has_rd = true; i.imm = 0;
                i.half = op3 == 4 ? 0 : op3 == 5 ? 1 : 3; return i;
            }
            return t2(a, h, h2, K_UNDEF);
        }
        if ((op2 & 0x60) == 0x20) {   // data processing, shifted register
            int opc = bits(h, 8, 5);
            Insn i = t2(a, h, h2, K_UNDEF);
            reg_op(i, bits(h2, 3, 0), bits(h2, 5, 4), (bits(h2, 14, 12) << 2) | bits(h2, 7, 6));
            if (opc == 6) {   // pkhbt / pkhtb
                i.kind = K_T2; i.vop = bits(h2, 5, 5) ? "pkhtb" : "pkhbt"; i.rn = bits(h, 3, 0); i.rd = bits(h2, 11, 8); i.has_rd = true; return i;
            }
            if (!t2_dp(i, opc, bits(h, 4, 4), bits(h, 3, 0), bits(h2, 11, 8))) return t2(a, h, h2, K_UNDEF);
            return i;
        }
        // coprocessor: VFP is the ARM encoding with an AL condition; Advanced SIMD (0xEF..) isn't translated yet
        if ((h & 0xff00) == 0xef00) { Insn i = t2(a, h, h2, K_NEON); i.word = 0xf2000000u | (((h << 16) | h2) & 0x00ffffffu); return i; }
        uint32_t w = (h << 16) | h2;
        Insn i = decode(w, a);
        i.ilen = 4; i.thumb = true;
        t2_vfp_regs(i, w);
        return i;
    }
    if (op1 == 2 && !(h2 & 0x8000)) {
        int rn = bits(h, 3, 0), rd = bits(h2, 11, 8);
        uint32_t imm12 = (bits(h, 10, 10) << 11) | (bits(h2, 14, 12) << 8) | bits(h2, 7, 0);
        if (!bits(h, 9, 9)) {   // modified immediate
            bool rotated;
            uint32_t v = thumb_expand_imm(imm12, rotated);
            Insn i = t2(a, h, h2, K_UNDEF);
            imm_op(i, v);
            i.imm_rot = rotated ? 1 : 0;
            if (!t2_dp(i, bits(h, 8, 5), bits(h, 4, 4), rn, rd)) return t2(a, h, h2, K_UNDEF);
            return i;
        }
        int opc = bits(h, 8, 4);
        int lsb = (bits(h2, 14, 12) << 2) | bits(h2, 7, 6);
        switch (opc) {
        case 0: case 10: {   // addw / subw (and adr)
            Insn i = t2(a, h, h2, K_DP);
            i.s = 0; i.rd = rd; i.has_rd = true;
            if (rn == 15) {
                int64_t base = ((int64_t)a + 4) & ~3LL;
                i.op = OP_MOV; i.rn = 0; imm_op(i, (opc ? base - imm12 : base + imm12) & 0xffffffff);
            } else { i.op = opc ? OP_SUB : OP_ADD; i.rn = rn; imm_op(i, imm12); }
            return i;
        }
        case 4: case 12: {   // movw / movt
            uint32_t imm16 = (rn << 12) | imm12;
            if (opc == 4) { Insn i = t2(a, h, h2, K_DP); i.op = OP_MOV; i.s = 0; i.rd = rd; i.has_rd = true; i.rn = 0; imm_op(i, imm16); return i; }
            Insn i = t2op(a, h, h2, "movt"); i.rd = rd; i.has_rd = true; i.imm = imm16; i.has_imm = true; return i;
        }
        case 16: case 18: case 24: case 26: {   // ssat / usat
            if ((opc == 18 || opc == 26) && lsb == 0) return t2(a, h, h2, K_UNDEF);   // ssat16 / usat16
            Insn i = t2(a, h, h2, K_SAT);
            i.unsigned_ = opc >= 24; i.sat = bits(h2, 4, 0); i.rd = rd; i.has_rd = true; i.sh = lsb; i.has_sh = true;
            i.asr = bits(h, 5, 5); i.rn = rn;
            return i;
        }
        case 20: case 28: {   // sbfx / ubfx
            Insn i = t2op(a, h, h2, opc == 20 ? "sbfx" : "ubfx"); i.rd = rd; i.has_rd = true; i.rn = rn; i.sh = lsb; i.sat = bits(h2, 4, 0) + 1; return i;
        }
        case 22: {   // bfi / bfc
            Insn i = t2op(a, h, h2, rn == 15 ? "bfc" : "bfi"); i.rd = rd; i.has_rd = true; i.rn = rn; i.sh = lsb; i.sat = bits(h2, 4, 0); return i;
        }
        default: return t2(a, h, h2, K_UNDEF);
        }
    }
    if (op1 == 2) {   // branches and miscellaneous control
        uint32_t o = bits(h2, 14, 12);
        int S = bits(h, 10, 10), J1 = bits(h2, 13, 13), J2 = bits(h2, 11, 11);
        if ((o & 5) == 0) {
            if ((op2 & 0x38) != 0x38) {   // b<cond>.w
                int64_t imm = ((int64_t)S << 20) | ((int64_t)J2 << 19) | ((int64_t)J1 << 18) | ((int64_t)bits(h, 5, 0) << 12) | (bits(h2, 10, 0) << 1);
                if (S) imm -= 1LL << 21;
                Insn i = t2(a, h, h2, K_B, bits(h, 9, 6)); i.target = (a + 4 + imm) & 0xffffffff; return i;
            }
            if (op2 == 0x38 || op2 == 0x39) {   // msr
                Insn i = t2(a, h, h2, K_MSR); i.mask = bits(h2, 11, 11) ? 8 : 0; i.rm = bits(h, 3, 0); i.has_rm = true; i.has_imm = true; i.imm_none = true; return i;
            }
            if (op2 == 0x3a || op2 == 0x3b) return t2(a, h, h2, K_NOP);   // hints, barriers, clrex
            if (op2 == 0x3e || op2 == 0x3f) { Insn i = t2(a, h, h2, K_MRS); i.rd = bits(h2, 11, 8); i.has_rd = true; i.spsr = 0; return i; }
            return t2(a, h, h2, K_UNDEF);
        }
        int I1 = !(J1 ^ S), I2 = !(J2 ^ S);
        int64_t imm = ((int64_t)S << 24) | ((int64_t)I1 << 23) | ((int64_t)I2 << 22) | ((int64_t)bits(h, 9, 0) << 12) | (bits(h2, 10, 0) << 1);
        if (S) imm -= 1LL << 25;
        if ((o & 5) == 1) { Insn i = t2(a, h, h2, K_B); i.target = (a + 4 + imm) & 0xffffffff; return i; }
        if (o & 1) { Insn i = t2(a, h, h2, K_BL); i.target = (a + 4 + imm) & 0xffffffff; return i; }
        Insn i = t2(a, h, h2, K_BLX_IMM); i.target = ((((int64_t)a + 4) & ~3LL) + imm) & 0xfffffffc; return i;
    }
    // op1 == 3
    if ((op2 & 0x71) == 0x00) return t2_ldst(a, h, h2, false, bits(h, 6, 5), false);   // store single
    if ((op2 & 0x67) == 0x01) return t2_ldst(a, h, h2, true, 0, bits(h, 8, 8));          // load byte
    if ((op2 & 0x67) == 0x03) return t2_ldst(a, h, h2, true, 1, bits(h, 8, 8));          // load halfword
    if ((op2 & 0x67) == 0x05 && !bits(h, 8, 8)) return t2_ldst(a, h, h2, true, 2, false);  // load word
    if ((op2 & 0x71) == 0x10) { Insn i = t2(a, h, h2, K_NEON); i.word = 0xf4000000u | (((h << 16) | h2) & 0x00ffffffu); return i; }   // Advanced SIMD loads / stores
    int rn = bits(h, 3, 0), rd = bits(h2, 11, 8), rm = bits(h2, 3, 0);
    if ((op2 & 0x70) == 0x20) {   // data processing, register
        uint32_t a1 = bits(h, 7, 4), b1 = bits(h2, 7, 4);
        if (!(a1 & 8) && b1 == 0) {   // shifts by a register
            Insn i = t2(a, h, h2, K_DP); i.op = OP_MOV; i.s = bits(h, 4, 4); i.rd = rd; i.has_rd = true; i.rn = 0;
            i.rm = rn; i.has_rm = true; i.stype = bits(h, 6, 5); i.has_stype = true; i.rs = rm; i.has_rs = true;
            return i;
        }
        if ((b1 & 8) && a1 <= 5) {   // extends, with an optional add
            Insn i = t2(a, h, h2, K_EXT);
            i.sign_ = !(a1 & 1); i.size = a1 <= 1 ? "h" : a1 <= 3 ? "b16" : "b";
            i.rn = rn; i.rd = rd; i.has_rd = true; i.rot = bits(h2, 5, 4) * 8; i.rm = rm; i.has_rm = true;
            return i;
        }
        if ((a1 & 0xc) == 0x8 && (b1 & 0xc) == 0x8) {
            uint32_t o = bits(h, 5, 4), q = bits(h2, 5, 4);
            if (o == 1) {
                if (q == 2) { Insn i = t2op(a, h, h2, "rbit"); i.rd = rd; i.has_rd = true; i.rm = rm; i.has_rm = true; return i; }
                Insn i = t2(a, h, h2, q == 0 ? K_REV : q == 1 ? K_REV16 : K_REVSH); i.rd = rd; i.has_rd = true; i.rm = rm; i.has_rm = true; return i;
            }
            if (o == 3 && q == 0) { Insn i = t2(a, h, h2, K_CLZ); i.rd = rd; i.has_rd = true; i.rm = rm; i.has_rm = true; return i; }
            if (o == 0) { Insn i = t2(a, h, h2, K_QADD); i.op = q; i.rd = rd; i.has_rd = true; i.rn = rn; i.rm = rm; i.has_rm = true; return i; }
        }
        return t2(a, h, h2, K_UNDEF);
    }
    if ((op2 & 0x78) == 0x30) {   // multiply, multiply-accumulate
        uint32_t o = bits(h, 6, 4), q = bits(h2, 5, 4);
        int ra = bits(h2, 15, 12);
        if (o == 0 && q == 0) {
            Insn i = t2(a, h, h2, K_MUL); i.acc = ra != 15; i.s = 0; i.rd = rd; i.has_rd = true; i.rn = ra; i.rs = rm; i.has_rs = true; i.rm = rn; i.has_rm = true;
            return i;
        }
        if (o == 0 && q == 1) { Insn i = t2op(a, h, h2, "mls"); i.rd = rd; i.has_rd = true; i.rn = rn; i.rm = rm; i.has_rm = true; i.rt = ra; return i; }
        if (o == 1) {
            Insn i = t2(a, h, h2, K_SMULXY); i.op = ra == 15 ? 3 : 0; i.x = bits(h2, 5, 5); i.y = bits(h2, 4, 4);
            i.rd = rd; i.has_rd = true; i.rn = ra; i.rm = rn; i.has_rm = true; i.rs = rm; i.has_rs = true;
            return i;
        }
        if (o == 5 && q <= 1) {
            Insn i = t2op(a, h, h2, ra == 15 ? "smmul" : "smmla"); i.rd = rd; i.has_rd = true; i.rn = rn; i.rm = rm; i.has_rm = true; i.rt = ra; i.x = q; return i;
        }
        if (o == 6 && q <= 1) {   // smmls
            Insn i = t2op(a, h, h2, "smmls"); i.rd = rd; i.has_rd = true; i.rn = rn; i.rm = rm; i.has_rm = true; i.rt = ra; i.x = q; return i;
        }
        return t2(a, h, h2, K_UNDEF);
    }
    if ((op2 & 0x78) == 0x38) {   // long multiply, divide
        uint32_t o = bits(h, 6, 4), q = bits(h2, 7, 4);
        if (q == 0 && (o == 0 || o == 2 || o == 4 || o == 6)) {
            Insn i = t2(a, h, h2, K_MULL); i.signed_ = o == 0 || o == 4; i.acc = o >= 4; i.s = 0;
            i.rdlo = bits(h2, 15, 12); i.rdhi = rd; i.rm = rn; i.has_rm = true; i.rs = rm; i.has_rs = true;
            return i;
        }
        if (q == 15 && (o == 1 || o == 3)) { Insn i = t2op(a, h, h2, o == 1 ? "sdiv" : "udiv"); i.rd = rd; i.has_rd = true; i.rn = rn; i.rm = rm; i.has_rm = true; return i; }
        if (o == 6 && q == 6) { Insn i = t2op(a, h, h2, "umaal"); i.rdlo = bits(h2, 15, 12); i.rdhi = rd; i.rn = rn; i.rm = rm; i.has_rm = true; return i; }
        return t2(a, h, h2, K_UNDEF);
    }
    if (op2 & 0x40) {
        if ((h & 0xff00) == 0xff00) { Insn i = t2(a, h, h2, K_NEON); i.word = 0xf3000000u | (((h << 16) | h2) & 0x00ffffffu); return i; }   // Advanced SIMD data processing (U = 1)
        return t2(a, h, h2, K_UNDEF);
    }
    return t2(a, h, h2, K_UNDEF);
}


Insn decode_thumb(uint32_t h, std::optional<uint16_t> h2, uint32_t a) {
    uint32_t top = h >> 11;
    if (top <= 2) { Insn i = tdp(a, h, OP_MOV, bits(h, 2, 0), 0, 1); reg_op(i, bits(h, 5, 3), top, bits(h, 10, 6)); return i; }
    if (top == 3) {
        int op = (h & 0x200) ? OP_SUB : OP_ADD;
        Insn i = tdp(a, h, op, bits(h, 2, 0), bits(h, 5, 3), 1);
        if (h & 0x400) imm_op(i, bits(h, 8, 6)); else reg_op(i, bits(h, 8, 6), 0, 0);
        return i;
    }
    if (top <= 7) {
        static const int ops[] = {OP_MOV, OP_CMP, OP_ADD, OP_SUB};
        int rd = bits(h, 10, 8);
        Insn i = tdp(a, h, ops[top - 4], rd, rd, 1); imm_op(i, bits(h, 7, 0)); return i;
    }
    if ((h >> 10) == 0b010000) {
        static const char* const alu[] = {"and", "eor", "lsl", "lsr", "asr", "adc", "sbc", "ror", "tst", "neg", "cmp", "cmn", "orr", "mul", "bic", "mvn"};
        std::string op = alu[bits(h, 9, 6)];
        int rd = bits(h, 2, 0), rm = bits(h, 5, 3);
        if (op == "lsl" || op == "lsr" || op == "asr" || op == "ror") {
            int st = op == "lsl" ? 0 : op == "lsr" ? 1 : op == "asr" ? 2 : 3;
            Insn i = tdp(a, h, OP_MOV, rd, 0, 1);
            i.rm = rd; i.has_rm = true; i.stype = st; i.has_stype = true; i.rs = rm; i.has_rs = true;
            return i;
        }
        if (op == "neg") { Insn i = tdp(a, h, OP_RSB, rd, rm, 1); imm_op(i, 0); return i; }
        if (op == "mul") {
            Insn i = tI(a, h, K_MUL); i.acc = 0; i.s = 1; i.rd = rd; i.has_rd = true; i.rn = 0; i.rs = rd; i.has_rs = true; i.rm = rm; i.has_rm = true;
            return i;
        }
        int opi = 0;
        for (int k = 0; k < 16; ++k) if (op == DP_OPS[k]) opi = k;
        Insn i = tdp(a, h, opi, rd, rd, 1); reg_op(i, rm, 0, 0); return i;
    }
    if ((h >> 10) == 0b010001) {
        int op = bits(h, 9, 8);
        int rd = (bits(h, 7, 7) << 3) | bits(h, 2, 0);
        int rm = bits(h, 6, 3);
        if (op == 3) { Insn i = tI(a, h, (h & 0x80) ? K_BLX_REG : K_BX); i.rm = rm; i.has_rm = true; return i; }
        static const int names[] = {OP_ADD, OP_CMP, OP_MOV};
        Insn i = tdp(a, h, names[op], rd, rd, op == 1 ? 1 : 0); reg_op(i, rm, 0, 0); return i;
    }
    if (top == 9) {
        Insn i = tI(a, h, K_LDR); i.p = 1; i.u = 1; i.byte = 0; i.wb = 0; i.rn = 15; i.rd = bits(h, 10, 8); i.has_rd = true;
        i.imm = bits(h, 7, 0) * 4; i.has_imm = true;
        return i;
    }
    if ((h >> 12) == 0b0101) {
        int o = bits(h, 11, 9);
        Kind k;
        bool simple = o == 0 || o == 2 || o == 4 || o == 6;
        if (simple) k = o < 4 ? K_STR : K_LDR;
        else k = o == 1 ? K_STRH : o == 3 ? K_LDRSB : o == 5 ? K_LDRH : K_LDRSH;
        Insn i = tI(a, h, k);
        i.p = 1; i.u = 1; i.wb = 0; i.rn = bits(h, 5, 3); i.rd = bits(h, 2, 0); i.has_rd = true; i.rm = bits(h, 8, 6); i.has_rm = true;
        if (simple) { i.byte = (o == 2 || o == 6) ? 1 : 0; i.stype = 0; i.has_stype = true; i.sh = 0; i.has_sh = true; }
        return i;
    }
    if ((h >> 13) == 0b011) {
        int byte = bits(h, 12, 12);
        Insn i = tI(a, h, (h & 0x800) ? K_LDR : K_STR);
        i.p = 1; i.u = 1; i.byte = byte; i.wb = 0; i.rn = bits(h, 5, 3); i.rd = bits(h, 2, 0); i.has_rd = true;
        i.imm = bits(h, 10, 6) * (byte ? 1 : 4); i.has_imm = true;
        return i;
    }
    if ((h >> 12) == 0b1000) {
        Insn i = tI(a, h, (h & 0x800) ? K_LDRH : K_STRH);
        i.p = 1; i.u = 1; i.wb = 0; i.rn = bits(h, 5, 3); i.rd = bits(h, 2, 0); i.has_rd = true; i.imm = bits(h, 10, 6) * 2; i.has_imm = true;
        return i;
    }
    if ((h >> 12) == 0b1001) {
        Insn i = tI(a, h, (h & 0x800) ? K_LDR : K_STR);
        i.p = 1; i.u = 1; i.byte = 0; i.wb = 0; i.rn = 13; i.rd = bits(h, 10, 8); i.has_rd = true; i.imm = bits(h, 7, 0) * 4; i.has_imm = true;
        return i;
    }
    if ((h >> 12) == 0b1010) {
        int rd = bits(h, 10, 8), imm = bits(h, 7, 0) * 4;
        if (h & 0x800) { Insn i = tdp(a, h, OP_ADD, rd, 13, 0); imm_op(i, imm); return i; }
        Insn i = tdp(a, h, OP_MOV, rd, 0, 0); imm_op(i, (int64_t)((a + 4) & ~3u) + imm); return i;
    }
    if ((h >> 12) == 0b1011) {
        if ((h >> 8) == 0b10110000) { Insn i = tdp(a, h, (h & 0x80) ? OP_SUB : OP_ADD, 13, 13, 0); imm_op(i, bits(h, 6, 0) * 4); return i; }
        if (bits(h, 10, 9) == 0b10) {
            int regs = bits(h, 7, 0);
            if (h & 0x800) {
                Insn i = tI(a, h, K_LDM); i.p = 0; i.u = 1; i.user = 0; i.wb = 1; i.rn = 13; i.regs = regs | (bits(h, 8, 8) << 15); return i;
            }
            Insn i = tI(a, h, K_STM); i.p = 1; i.u = 0; i.user = 0; i.wb = 1; i.rn = 13; i.regs = regs | (bits(h, 8, 8) << 14); return i;
        }
        if ((h >> 8) == 0b10110010) {
            int o = bits(h, 7, 6);
            Insn i = tI(a, h, K_EXT); i.sign_ = o < 2; i.size = (o == 0 || o == 2) ? "h" : "b"; i.rn = 15; i.rd = bits(h, 2, 0); i.has_rd = true;
            i.rot = 0; i.rm = bits(h, 5, 3); i.has_rm = true;
            return i;
        }
        if ((h >> 8) == 0b10111010) {
            int o = bits(h, 7, 6);
            if (o == 0 || o == 1 || o == 3) {
                Insn i = tI(a, h, o == 0 ? K_REV : o == 1 ? K_REV16 : K_REVSH); i.rd = bits(h, 2, 0); i.has_rd = true; i.rm = bits(h, 5, 3); i.has_rm = true;
                return i;
            }
        }
        if ((h >> 5) == 0b10110110011 || (h & 0xfff7) == 0xb650) return tI(a, h, K_NOP);
        if (h == 0xbf00) return tI(a, h, K_NOP);
        // ARMv7 (Thumb-2) 16-bit forms
        if ((h & 0xf500) == 0xb100) {   // cbz / cbnz
            Insn i = tI(a, h, K_T2); i.vop = (h & 0x800) ? "cbnz" : "cbz"; i.rn = bits(h, 2, 0);
            i.target = (a + 4 + ((bits(h, 9, 9) << 6) | (bits(h, 7, 3) << 1))) & 0xffffffff;
            return i;
        }
        if ((h & 0xff00) == 0xbf00) {
            if (h & 0xf) { Insn i = tI(a, h, K_T2); i.vop = "it"; i.x = bits(h, 7, 4); i.y = bits(h, 3, 0); return i; }
            return tI(a, h, K_NOP);   // yield, wfe, wfi, sev
        }
        return tI(a, h, K_UNDEF);
    }
    if ((h >> 12) == 0b1100) {
        int rn = bits(h, 10, 8), regs = bits(h, 7, 0);
        if (h & 0x800) { Insn i = tI(a, h, K_LDM); i.p = 0; i.u = 1; i.user = 0; i.wb = ((regs >> rn) & 1) ? 0 : 1; i.rn = rn; i.regs = regs; return i; }
        Insn i = tI(a, h, K_STM); i.p = 0; i.u = 1; i.user = 0; i.wb = 1; i.rn = rn; i.regs = regs; return i;
    }
    if ((h >> 12) == 0b1101) {
        int cond = bits(h, 11, 8);
        if (cond == 15) { Insn i = tI(a, h, K_SVC); i.imm = bits(h, 7, 0); i.has_imm = true; return i; }
        if (cond == 14) return tI(a, h, K_UNDEF);
        int64_t off = bits(h, 7, 0);
        off = ((off & 0x80) ? off - 256 : off) * 2;
        Insn i = tI(a, h, K_B, cond); i.target = (a + 4 + off) & 0xffffffff; return i;
    }
    if (top == 0b11100) {
        int64_t off = bits(h, 10, 0);
        off = ((off & 0x400) ? off - 2048 : off) * 2;
        Insn i = tI(a, h, K_B); i.target = (a + 4 + off) & 0xffffffff; return i;
    }
    if (top == 0b11110 && h2 && ((*h2 >> 11) == 0b11111 || (*h2 >> 11) == 0b11101)) {
        int64_t hi = bits(h, 10, 0);
        hi = (hi & 0x400) ? hi - 2048 : hi;
        int64_t t = ((int64_t)a + 4 + hi * 4096 + bits(*h2, 10, 0) * 2) & 0xffffffff;
        Insn i = tI(a, h, (*h2 >> 11) == 0b11101 ? K_BLX_IMM : K_BL);
        i.ilen = 4;
        i.target = i.kind == K_BLX_IMM ? (t & ~3LL) : t;
        return i;
    }
    if (top >= 0b11101 && h2) return decode_thumb2_impl(h, *h2, a);
    return tI(a, h, K_UNDEF);
}

// ------------------------------------------------------------------ recomp.py

const char* const COND_C[] = {"c->z", "!c->z", "c->cf", "!c->cf", "c->n", "!c->n", "c->v", "!c->v",
                              "(c->cf && !c->z)", "(!c->cf || c->z)", "(c->n == c->v)", "(c->n != c->v)",
                              "(!c->z && c->n == c->v)", "(c->z || c->n != c->v)", "1", "0"};
const int FUNCS_PER_FILE = 250;
bool logical(int op) { return op == OP_AND || op == OP_EOR || op == OP_TST || op == OP_TEQ || op == OP_ORR || op == OP_MOV || op == OP_BIC || op == OP_MVN; }

struct Function {
    uint32_t entry;
    std::string name;
    bool thumb;
    std::map<uint32_t, Insn> insns;
    std::vector<uint32_t> addrs;
    bool has_addrs = false;
    std::unordered_set<int64_t> labels;
    std::unordered_map<uint32_t, std::vector<int64_t>> tables, switches;
    std::unordered_set<uint32_t> far_jumps;
};

using Lines = std::vector<std::string>;

class Recompiler {
public:
    MachO m;
    uint32_t text_lo, text_hi;
    // other code sections in __TEXT, as some games have (Sonic Spinball's hand-written CPU cores in
    // __M68kText, __Z80Text, ...): their routines are reached through tables in data
    std::vector<std::pair<uint32_t, uint32_t>> extra_code;
    bool in_code(int64_t a) const {
        if (text_lo <= a && a < text_hi) return true;
        for (auto& [lo, hi] : extra_code) if (lo <= a && a < hi) return true;
        return false;
    }
    std::map<uint32_t, ImportInfo> imports;
    std::unordered_map<uint32_t, std::string> stubs;
    mutable std::set<uint32_t> value_tables;  // ARM ldr pc, [ra, rb] tables: switched on the address loaded
    mutable std::set<uint32_t> addr_tables;   // jump tables switched on the target address (Thumb rows of branches)
    std::unordered_map<std::string, uint32_t> own;
    std::map<uint32_t, std::string> funcs;
    std::vector<uint32_t> symbol_starts;
    std::unordered_set<uint32_t> symbol_set;
    std::unordered_set<uint32_t> thumb;
    int pc_off = 8;
    std::unordered_map<uint32_t, std::string> switch_helpers;
    std::map<std::string, uint64_t> problems;
    std::map<uint32_t, Function> functions;
    std::unordered_set<uint32_t> funcs_seen_arm;
    std::map<std::string, size_t> imp_index;

    explicit Recompiler(std::string data) : Recompiler(MachO(std::move(data))) {}
    explicit Recompiler(MachO&& mo) : m(std::move(mo)) {
        const Section& text = m.sections.at("__text");
        text_lo = text.addr; text_hi = text.addr + text.size;
        for (auto& sec : m.all_sections)
            if (sec.seg == "__TEXT" && sec.name != "__text" && sec.size &&
                (sec.name.find("Text") != std::string::npos || sec.name == "__StaticInit"))   // C++ static constructors
                extra_code.emplace_back(sec.addr, sec.addr + sec.size);                         // (Asphalt 4's)
        imports = m.imports();
        for (auto& [a, ii] : imports) if (ii.stub) stubs[a] = ii.name;
        own = m.own_definitions();
        funcs = m.functions();
        for (auto& [a, n] : funcs) symbol_starts.push_back(a);
        symbol_set.insert(symbol_starts.begin(), symbol_starts.end());
        for (uint32_t t : m.thumb_functions()) thumb.insert(t);
        // a stripped ARMv7 game: every function from LC_FUNCTION_STARTS, and the entry point from LC_MAIN
        if (!m.function_starts.empty() && m.cpusubtype >= 9) {
            bool added = false;
            for (uint32_t s : m.function_starts) {   // the low bit marks a Thumb function
                uint32_t a = s & ~1u;
                if (!(text_lo <= a && a < text_hi)) continue;
                if (s & 1) thumb.insert(a);   // (the few symbols a stripped game keeps don't say Thumb)
                if (funcs.count(a)) continue;
                funcs.emplace(a, "sub_" + hxn(a));
                added = true;
            }
            if (m.lc_main) {
                uint32_t e = *m.lc_main & ~1u;
                if (funcs.count(e)) funcs[e] = "_main";
                else funcs.emplace(e, "_main");
                if (*m.lc_main & 1) thumb.insert(e);
            }
            if (added) {
                symbol_starts.clear();
                for (auto& [a, n] : funcs) symbol_starts.push_back(a);
                symbol_set.insert(symbol_starts.begin(), symbol_starts.end());
            }
        }
        // A stripped game from before LC_FUNCTION_STARTS (iOS 3, ARMv6): its symbols name only what it exports, and
        // the rest is reached through Objective-C methods, C++ vtables and callback tables. So: the entry point, and
        // every word in its data that points into __text (odd: a Thumb function)
        if (m.function_starts.empty() && !m.vita && m.lc_main && m.has_dysymtab && m.dysymtab[1] <= 1) {
            auto add = [&](uint32_t v, bool ctor = false) {
                uint32_t a = v & ~1u;
                bool ok = ctor ? in_code(a) : (text_lo <= a && a < text_hi);   // constructors may be in __StaticInit
                if (!ok || (!(v & 1) && (a & 3))) return false;
                if (funcs.count(a)) return false;
                // an odd word that lands in ARM code is a number, not a Thumb routine (ARM instructions here start
                // with the "always" condition; Thumb code rarely has a branch there)
                if (v & 1) { auto w = m.u32(a & ~3u); if (w && (*w >> 28) == 0xe) return false; }
                funcs.emplace(a, "sub_" + hxn(a));
                if (v & 1) thumb.insert(a);
                return true;
            };
            uint32_t e = *m.lc_main & ~1u;
            if (!funcs.count(e)) funcs.emplace(e, "_main");
            if (*m.lc_main & 1) thumb.insert(e);
            size_t before = funcs.size();
            for (auto& sec : m.all_sections)                                       // the constructors first: certain
                if (sec.name == "__mod_init_func")
                    for (uint32_t off = 0; off + 4 <= sec.size; off += 4)
                        if (auto v = m.u32((int64_t)sec.addr + off)) add(*v, true);
            for (auto& sec : m.all_sections) {
                if (sec.type() == 1 || sec.type() == 0xc) continue;                 // zero-fill: nothing stored
                if (sec.seg == "__TEXT" && sec.name != "__const") continue;         // code, strings, unwind tables
                if (sec.seg == "__PAGEZERO" || sec.seg == "__LINKEDIT") continue;
                for (uint32_t off = 0; off + 4 <= sec.size; off += 4)
                    if (auto v = m.u32((int64_t)sec.addr + off)) add(*v);
            }
            // literal-pool words that ARM code loads (ldr rd,[pc,#]): unlike jump tables, a code address there is a routine
            std::unordered_set<uint32_t> loaded_literals;
            for (uint32_t a = text_lo; a + 4 <= text_hi; a += 4) {
                auto w = m.u32(a);
                if (!w || (*w & 0x0f7f0000u) != 0x051f0000u || (*w >> 28) == 0xf) continue;   // ldr rd, [pc, #+-imm]
                loaded_literals.insert(a + 8 + ((*w & (1u << 23)) ? (*w & 0xfff) : -(*w & 0xfff)));
            }
            auto prologue = [&](uint32_t v, bool leaf_ok = false) {
                uint32_t t = v & ~1u;
                if (!(text_lo <= t && t < text_hi) || funcs.count(t)) return false;
                auto w = m.u32(t & ~3u);
                if (!w) return false;
                if (v & 1) return (((t & 2) ? (*w >> 16) : (*w & 0xffff)) & 0xff00) == 0xb500;
                if (t & 3) return false;
                if ((*w & 0xffffc000u) == 0xe92d4000u) return true;
                // a leaf routine (an ARM instruction, no push) right after the end of another: a return, a pop of pc,
                // or a literal-pool word
                auto pw = m.u32(t - 4);
                if (!leaf_ok || !pw || (*w >> 28) != 0xe) return false;
                return *pw == 0xe12fff1eu || (*pw & 0xffff8000u) == 0xe8bd8000u || loaded_literals.count(t - 4);
            };
            // routines whose address is only loaded from a literal pool in the code (thread entries, callbacks):
            // a word in __text pointing at a routine's opening push of lr (ARM stmfd sp!,{..,lr}; Thumb push {..,lr}).
            // (instructions themselves never look like such an address: ARM ones start with a condition nibble)
            for (uint32_t a = text_lo; a + 4 <= text_hi; a += 4) {
                auto v = m.u32(a);
                if (!v) continue;
                if (prologue(*v, loaded_literals.count(a) != 0)) add(*v);
            }
            // and position-independent ones: an offset from a literal pool added to pc (Thumb ldr rd,[pc,#]; add rd,pc
            // / ARM ldr rd,[pc,#]; add rd,pc,rd), again only where it lands on an opening push of lr

            auto half = [&](uint32_t a) -> std::optional<uint32_t> {
                auto w = m.u32(a & ~3u);
                if (!w) return std::nullopt;
                return (a & 2) ? (*w >> 16) : (*w & 0xffff);
            };
            for (uint32_t a = text_lo; a + 2 <= text_hi; a += 2) {
                auto h = half(a);
                if (!h || (*h & 0xf800) != 0x4800) continue;                                    // ldr rd, [pc, #imm]
                uint32_t rd = (*h >> 8) & 7, lit = ((a + 4) & ~3u) + (*h & 0xff) * 4;
                auto off = m.u32(lit);
                if (!off) continue;
                for (uint32_t b = a + 2; b < a + 12 && b + 2 <= text_hi; b += 2) {
                    auto g = half(b);
                    if (!g) break;
                    if (*g == (0x4478u | rd)) {                                               // add rd, pc
                        uint32_t v = *off + b + 4;
                        if (prologue(v)) add(v);
                        break;
                    }
                    if ((*g & 7) == rd && (*g & 0xfc00) != 0x4400) break;                     // rd changed
                }
            }
            for (uint32_t a = text_lo; a + 4 <= text_hi; a += 4) {
                auto w = m.u32(a);
                if (!w || (*w & 0xffff0000u) != 0xe59f0000u) continue;                          // ldr rd, [pc, #imm]
                uint32_t rd = (*w >> 12) & 15, lit = a + 8 + (*w & 0xfff);
                auto off = m.u32(lit);
                if (!off) continue;
                for (uint32_t b = a + 4; b < a + 16 && b + 4 <= text_hi; b += 4) {
                    auto g = m.u32(b);
                    if (!g) break;
                    if (*g == (0xe08f0000u | (rd << 12) | rd)) {                               // add rd, pc, rd
                        uint32_t v = *off + b + 8;
                        if (prologue(v)) add(v);
                        break;
                    }
                }
            }
            if (funcs.size() != before) {
                symbol_starts.clear();
                for (auto& [a, n] : funcs) symbol_starts.push_back(a);
                symbol_set.insert(symbol_starts.begin(), symbol_starts.end());
            }
        }
        // routines in the other code sections are reached through address tables: every word in the image
        // that points (4-aligned, ARM) into one of them is taken as a routine
        if (!extra_code.empty()) {
            bool added = false;
            for (auto& sg : m.segments) {
                if (sg.name == "__PAGEZERO" || sg.name == "__LINKEDIT") continue;
                for (uint32_t off = 0; off + 4 <= sg.fs; off += 4) {
                    auto v = m.u32((int64_t)sg.va + off);
                    if (!v || (*v & 3)) continue;
                    // (in such a game the address tables also hold places in __text: a memory map of handlers,
                    // copied from tables in the code)
                    if (!in_code(*v) || funcs.count(*v)) continue;
                    funcs.emplace(*v, "sub_" + hxn(*v));
                    added = true;
                }
            }
            if (added) {
                symbol_starts.clear();
                for (auto& [a, n] : funcs) symbol_starts.push_back(a);
                symbol_set.insert(symbol_starts.begin(), symbol_starts.end());
            }
        }
        for (auto& [a, n] : funcs) {
            std::string k = n;
            size_t isl = k.find(".island");
            if (isl != std::string::npos) k.erase(isl, 7);
            if (k == "___switch8" || k == "___switchu8" || k == "___switch16" || k == "___switch32") switch_helpers[a] = k.substr(9);
        }
        // a stripped game: the helpers known by their code (ARM; the table's size read from just before lr)
        if (m.function_starts.empty() && !m.vita && switch_helpers.empty())
            for (uint32_t a = text_lo; a + 12 <= text_hi; a += 4) {
                auto w0 = m.u32(a), w1 = m.u32(a + 4), w2 = m.u32(a + 8);
                if (!w0 || !w1 || !w2 || *w1 != 0xe150000cu) continue;                  // cmp r0, ip
                const char* kind = nullptr;
                if (*w0 == 0xe55ec001u && *w2 == 0x319e00d0u) kind = "8";               // ldrb ip,[lr,#-1]; ldrsbcc r0,[lr,r0]
                else if (*w0 == 0xe55ec001u && *w2 == 0x37de0000u) kind = "u8";         // ldrbcc r0,[lr,r0]
                else if (*w0 == 0xe15ec0b1u) kind = "16";                               // ldrh ip,[lr,#-1]
                if (!kind) continue;
                switch_helpers[a] = kind;
                if (!funcs.count(a)) {
                    funcs.emplace(a, "sub_" + hxn(a));
                    symbol_starts.clear();
                    for (auto& [f, n] : funcs) symbol_starts.push_back(f);
                    symbol_set.insert(a);
                }
            }
        if (!m.bind_addends.empty()) problems["bound pointer with an addend (left unbound)"] += m.bind_addends.size();
    }

    std::optional<uint32_t> word(int64_t a) const { return m.u32(a); }

    // Thumb-2 IT blocks: the condition each following instruction takes (set when the IT is decoded)
    mutable std::unordered_map<uint32_t, int> it_cond;

    std::optional<Insn> insn(int64_t a, bool th = false) const {
        if (th) {
            auto h = m.u16(a);
            if (!h) return std::nullopt;
            Insn i = decode_thumb(*h, m.u16(a + 2), (uint32_t)a);
            if (i.kind == K_T2 && i.vop == "it") {
                int first = i.x, mask = i.y, count = 4 - __builtin_ctz(mask);
                int64_t p = a + 2;
                for (int k = 0; k < count; ++k) {
                    it_cond[(uint32_t)p] = k == 0 ? first : ((first & 0xe) | ((mask >> (4 - k)) & 1));
                    auto hh = m.u16(p);
                    if (!hh) break;
                    p += decode_thumb(*hh, m.u16(p + 2), (uint32_t)p).ilen;
                }
            }
            auto c = it_cond.find((uint32_t)a);
            if (c != it_cond.end() && i.kind != K_UNDEF) {
                i.cond = c->second;
                // 16-bit data processing doesn't set the flags inside an IT block
                if (i.ilen == 2 && ((i.kind == K_DP && i.op != OP_CMP && i.op != OP_CMN && i.op != OP_TST) || i.kind == K_MUL)) i.s = 0;
            }
            return i;
        }
        auto w = word(a);
        if (!w) return std::nullopt;
        Insn i = decode(*w, (uint32_t)a);
        if (m.cpusubtype >= 9) t2_vfp_regs(i, *w);   // ARMv7: D16-D31 (the D/N/M bits ARMv6 left zero)
        return i;
    }

    // ---- discovery
    void discover(const std::function<void(const char*, uint64_t, uint64_t)>& progress) {
        std::vector<uint32_t> todo;
        for (auto& [a, n] : funcs) todo.push_back(a);
        std::unordered_set<uint32_t> seen;
        uint64_t n = 0;
        while (!todo.empty()) {
            uint32_t e = todo.back();
            todo.pop_back();
            if (seen.count(e) || !in_code(e)) continue;
            seen.insert(e);
            auto fn = funcs.find(e);
            Function f{e, fn != funcs.end() ? fn->second : "sub_" + hxn(e), thumb.count(e) != 0, {}, {}, false, {e}, {}, {}, {}};
            auto [it, _] = functions.emplace(e, std::move(f));
            Function& fr = it->second;
            for (auto [t, th] : walk(fr).items()) {
                if (!seen.count(t) && in_code(t)) {
                    funcs.emplace(t, "sub_" + hxn(t));
                    if (th && !funcs_seen_arm.count(t)) thumb.insert(t);
                    else if (!th && !thumb.count(t)) funcs_seen_arm.insert(t);
                    todo.push_back(t);
                }
            }
            for (auto& [a, i] : fr.insns) fr.addrs.push_back(a);
            fr.has_addrs = true;
            fr.insns.clear();
            if (progress && ++n % 2000 == 0) progress("discovering", n, 0);
        }
    }

    std::map<uint32_t, Insn>& load(Function& f) {
        if (f.insns.empty() && f.has_addrs)
            for (uint32_t a : f.addrs) f.insns.emplace(a, *insn(a, f.thumb));
        return f.insns;
    }

    PySet walk(Function& f) {
        PySet calls;
        bool th = f.thumb;
        std::vector<int64_t> work{f.entry};
        while (!work.empty()) {
            int64_t a = work.back();
            work.pop_back();
            while (!f.insns.count((uint32_t)a) && in_code(a)) {
                auto oi = insn(a, th);
                if (!oi) break;
                Insn& i = f.insns.emplace((uint32_t)a, *oi).first->second;
                int64_t nxt = a + i.ilen;
                bool end = false;
                Kind k = i.kind;
                if (k == K_B || k == K_BL || k == K_BLX_IMM) {
                    int64_t t = i.target;
                    if (k == K_B) {
                        if ((funcs.count((uint32_t)t) && t != f.entry) || !in_code(t)) calls.add((uint32_t)t, th);
                        else { f.labels.insert(t); work.push_back(t); }
                        end = i.cond == 14;
                    } else if (k == K_BL && th && inside(f.entry, t)) {
                        f.far_jumps.insert((uint32_t)a);
                        f.labels.insert(t);
                        work.push_back(t);
                        break;
                    } else if (switch_helpers.count((uint32_t)t) && th) {
                        auto targets = switch_table(nxt, switch_helpers[(uint32_t)t]);
                        if (!targets) { problems["Thumb switch table not read"]++; break; }
                        f.switches[(uint32_t)a] = *targets;
                        for (int64_t x : *targets) { f.labels.insert(x); work.push_back(x); }
                        break;
                    } else {
                        calls.add((uint32_t)t, th != (k == K_BLX_IMM));
                        f.labels.insert(nxt);
                    }
                } else if (writes_pc(i)) {
                    auto table = jump_table(f, i);
                    if (table) {
                        f.tables[(uint32_t)a] = *table;
                        for (int64_t t : *table) { f.labels.insert(t); work.push_back(t); }
                    } else if (prev_is_mov_lr_pc(f, a)) {
                        f.labels.insert(nxt);
                        work.push_back(nxt);
                    }
                    end = i.cond == 14;
                } else if (k == K_T2 && (i.vop == "cbz" || i.vop == "cbnz")) {
                    f.labels.insert(i.target);
                    work.push_back(i.target);
                } else if (k == K_BLX_REG) {
                    f.labels.insert(nxt);
                } else if (k == K_UNDEF || k == K_SVC) {
                    end = i.cond == 14;
                }
                if (end) break;
                a = nxt;
            }
        }
        return calls;
    }

    bool prev_is_mov_lr_pc(const Function& f, int64_t a) const {
        if (f.thumb) return false;
        std::optional<Insn> p, i;
        auto pi = f.insns.find((uint32_t)(a - 4));
        p = pi != f.insns.end() ? std::optional<Insn>(pi->second) : insn(a - 4);
        auto ii = f.insns.find((uint32_t)a);
        i = ii != f.insns.end() ? std::optional<Insn>(ii->second) : insn(a);
        return p && p->kind == K_DP && p->op == OP_MOV && p->rd == 14 && p->has_rm && p->rm == 15 &&
               (!p->has_sh || p->sh == 0) && (!p->has_stype || p->stype == 0) && !p->has_rs && !p->s &&
               (p->cond == 14 || p->cond == i->cond);
    }

    static bool writes_pc(const Insn& i) {
        switch (i.kind) {
        case K_DP: return i.rd == 15 && i.op != OP_TST && i.op != OP_TEQ && i.op != OP_CMP && i.op != OP_CMN;
        case K_LDR: return i.rd == 15;
        case K_LDM: return (i.regs & 0x8000) != 0;
        case K_BX: return true;
        case K_T2: return i.vop == "tbb" || i.vop == "tbh";
        default: return false;
        }
    }

    // ARM: lsl rk, rx, #2; add rb, pc, #n; ... ldr pc, [rk, rb] (or [rb, rk]) -- a table of addresses at rb,
    // with the bound from cmp rx, #m before it
    std::optional<std::vector<int64_t>> arm_register_table(const Insn& i) {
        if (!(i.kind == K_LDR && i.rd == 15 && i.rn != 15 && i.has_rm && i.rm != 15 && i.p && i.u && !i.wb && !i.byte &&
              (!i.has_sh || i.sh == 0) && (!i.has_stype || i.stype == 0))) return std::nullopt;
        std::optional<int64_t> base; int idx = -1; std::optional<int64_t> n;
        int ra = i.rn, rb = i.rm;
        for (int back = 1; back < 10 && (!base || idx < 0 || !n); ++back) {
            auto p = insn((int64_t)i.addr - 4 * back);
            if (!p) break;
            if (p->kind == K_B && p->cond != 14) continue;   // the bound check's branch
            if (p->cond != 14 || p->kind == K_B || p->kind == K_BL || writes_pc(*p)) break;
            if (p->kind == K_DP && p->op == OP_ADD && p->rn == 15 && p->has_imm && !p->has_rm && (p->rd == ra || p->rd == rb) && !base) {
                base = (int64_t)p->addr + 8 + p->imm;
                if (p->rd == ra) ra = -1; else rb = -1;
                continue;
            }
            if (p->kind == K_DP && p->op == OP_MOV && p->has_rm && p->has_stype && p->stype == 0 && p->has_sh && p->sh == 2 && !p->has_rs &&
                (p->rd == ra || p->rd == rb) && idx < 0) {
                idx = p->rm;
                if (p->rd == ra) ra = -1; else rb = -1;
                continue;
            }
            if (idx >= 0 && p->kind == K_DP && p->op == OP_CMP && p->rn == idx && p->has_imm && !n) { n = p->imm + 1; continue; }
            if (p->has_rd && p->kind != K_STR && p->kind != K_STRH && p->kind != K_STRD &&
                (p->rd == ra || p->rd == rb || (idx >= 0 && p->rd == idx))) break;
        }
        if (!base || idx < 0 || !n || *n > 4096) return std::nullopt;
        std::vector<int64_t> out;
        for (int64_t k = 0; k < *n; ++k) {
            auto w = word(*base + 4 * k);
            if (!w) return std::nullopt;
            out.push_back(*w);
        }
        value_tables.insert(i.addr);
        return out;
    }

    std::optional<std::vector<int64_t>> jump_table(const Function& f, const Insn& i) {
        if (i.kind == K_T2) return table_branch(f, i);
        if (f.thumb) {
            if (auto t = thumb_jump_table(f, i)) return t;
            if (i.kind != K_BX && !(i.kind == K_LDM && i.rn == 13)) problems["Thumb computed jump"]++;
            return std::nullopt;
        }
        if (auto t = arm_register_table(i)) return t;
        bool is_ldr;
        if (i.kind == K_LDR && i.rn == 15 && i.has_rm && i.stype == 0 && i.sh == 2 && i.p && i.u) is_ldr = true;
        else if (i.kind == K_DP && i.op == OP_ADD && i.rn == 15 && i.has_rm && i.has_stype && i.stype == 0 && i.has_sh && i.sh == 2 && !i.has_rs) is_ldr = false;
        else return std::nullopt;
        int rx = i.rm;
        std::optional<int64_t> n;
        for (int back = 1; back < 8; ++back) {
            auto p = insn((int64_t)i.addr - 4 * back);
            if (!p) break;
            if (p->kind == K_DP && p->op == OP_CMP && p->rn == rx && p->has_imm) { n = p->imm + 1; break; }
            // a bound too big for an immediate: cmp rx, ry with ry loaded from the literal pool just before
            if (p->kind == K_DP && p->op == OP_CMP && p->rn == rx && p->has_rm && !p->has_rs && (!p->has_sh || p->sh == 0)) {
                for (int b2 = back + 1; b2 < back + 8; ++b2) {
                    auto q = insn((int64_t)i.addr - 4 * b2);
                    if (!q) break;
                    if (q->kind == K_LDR && q->rn == 15 && q->rd == p->rm && q->has_imm && !q->has_rm) {
                        if (auto v = word((int64_t)q->addr + 8 + (q->u ? (int64_t)q->imm : -(int64_t)q->imm))) n = (int64_t)*v + 1;
                        break;
                    }
                    if (q->has_rd && q->rd == p->rm && q->kind != K_STR) break;
                }
                break;
            }
        }
        if (!n || *n > 4096) { problems["jump table without a bound"]++; return std::nullopt; }
        int64_t base = (int64_t)i.addr + 8;
        std::vector<int64_t> out;
        for (int64_t k = 0; k < *n; ++k) {
            if (is_ldr) {
                auto w = word(base + 4 * k);
                if (!w) throw std::runtime_error("jump table entry outside the image");
                out.push_back(*w);
            } else {
                out.push_back(base + 4 * k);
            }
        }
        return out;
    }

    // Thumb: adr rb, table; add rd, rb, rx, lsl #1/2; mov pc, rd -- a row of branches. The targets are the
    // row's entries; the switch is on the address jumped to (addr_tables).
    std::optional<std::vector<int64_t>> thumb_jump_table(const Function& f, const Insn& i) {
        if (!(i.kind == K_DP && i.op == OP_MOV && i.rd == 15 && i.has_rm && !i.has_rs && (!i.has_sh || i.sh == 0))) return std::nullopt;
        int rd = i.rm;
        auto prev = [&](int64_t from) -> const Insn* {
            auto it = f.insns.find((uint32_t)from);
            if (it == f.insns.begin() || it == f.insns.end()) return nullptr;
            --it; return &it->second;
        };
        // the add can have a few unrelated instructions between it and the mov pc
        const Insn* add = prev(i.addr);
        for (int k = 0; k < 3 && add && !(add->kind == K_DP && add->op == OP_ADD && add->rd == rd); ++k) {
            if (add->has_rd && add->rd == rd) return std::nullopt;
            if (add->kind == K_B || add->kind == K_BL || writes_pc(*add)) return std::nullopt;
            add = prev(add->addr);
        }
        if (!add ||!(add->kind == K_DP && add->op == OP_ADD && add->rd == rd && add->has_rm && add->has_stype && add->stype == 0 &&
                      add->has_sh && (add->sh == 1 || add->sh == 2) && !add->has_rs)) return std::nullopt;
        int rb = add->rn, rx = add->rm, sh = add->sh;
        std::optional<int64_t> base, n;
        int64_t p = add->addr, block = add->addr;   // block: the first instruction of the straight run before the add
        bool rx_written = false;
        for (int back = 0; back < 12 && (!base || !n); ++back) {
            const Insn* q = prev(p);
            if (!q) break;
            if (q->kind == K_B && q->cond == 14) break;   // falls through from nowhere: the run starts at 'block'
            if (!base && q->kind == K_DP && q->op == OP_MOV && q->rd == rb && q->has_imm && q->cond == 14) base = q->imm;
            else if (!n && q->kind == K_DP && q->op == OP_CMP && q->rn == rx && q->has_imm) n = q->imm + 1;
            else if (q->has_rd && (q->rd == rb || q->rd == rx) && q->kind != K_STR && q->kind != K_STRH && q->kind != K_STRD && q->kind != K_B) {
                if (q->rd == rx) rx_written = true;
                break;
            }
            p = q->addr; block = q->addr;
        }
        // the bound can sit before a branch into the run instead (cmp rx, #n; bls run): look there
        if (base && !n && !rx_written) {
            for (const auto& [a, q] : f.insns) {
                if (q.kind != K_B || q.cond == 14 || q.target < block || q.target > add->addr) continue;
                if (q.cond != 9 && q.cond != 3) continue;   // ls / cc: unsigned "at most" / "below"
                const Insn* c = prev(a);
                for (int back = 0; c && back < 4; ++back, c = prev(c->addr)) {
                    if (c->kind == K_DP && c->op == OP_CMP && c->rn == rx && c->has_imm) {
                        int64_t m = q.cond == 9 ? c->imm + 1 : c->imm;
                        if (!n || m > *n) n = m;
                        break;
                    }
                    if (c->has_rd && c->rd == rx && c->kind != K_STR && c->kind != K_STRH && c->kind != K_STRD) break;
                }
            }
        }
        if (!base || !n || *n > 4096) { problems["Thumb jump table without a base or bound"]++; return std::nullopt; }
        std::vector<int64_t> out;
        for (int64_t k = 0; k < *n; ++k) out.push_back(*base + (k << sh));
        addr_tables.insert(i.addr);
        return out;
    }

    // When the cmp isn't on rm itself: follows rm back through copies (mov, add #0) and add / sub #k to the register
    // that was compared, and takes the bound from its unsigned range check (cmp rX, #n followed, maybe after a few
    // instructions that don't set the flags, by bhi / bhs out of the table). PS Vita compilers write these.
    std::optional<int64_t> tracked_bound(const Function& f, const Insn& i) const {
        int track = i.rm;
        int64_t off = 0;   // rm = track - off
        bool moved = false;
        auto it = f.insns.find(i.addr);
        for (int back = 0; back < 16 && it != f.insns.begin(); ++back) {
            --it;
            const Insn& q = it->second;
            std::optional<int64_t> cmp_imm;
            if (q.kind == K_DP && q.op == OP_CMP && q.rn == track && moved) {
                if (q.has_imm) cmp_imm = q.imm;
                else if (q.has_rm && (!q.has_sh || q.sh == 0)) {   // cmp rX, rY with rY a constant (movw)
                    auto jt = it;
                    for (int k = 0; k < 4 && jt != f.insns.begin(); ++k) {
                        --jt;
                        const Insn& w = jt->second;
                        if (w.has_rd && w.rd == q.rm) { if (w.kind == K_DP && w.op == OP_MOV && w.has_imm && w.cond == 14) cmp_imm = w.imm; break; }
                    }
                }
            }
            if (cmp_imm) {
                auto nx = std::next(it);
                for (int fwd = 0; fwd < 4 && nx != f.insns.end(); ++fwd, ++nx) {
                    const Insn& b = nx->second;
                    if (b.kind == K_B && b.cond != 14) {
                        // bhi / bgt out of the table (bgt: a signed range, its lower end checked separately)
                        if (b.cond == 8 || b.cond == 12) { int64_t n = *cmp_imm + 1 - off; return n > 0 ? std::optional<int64_t>(n) : std::nullopt; }
                        if (b.cond == 2 || b.cond == 10) { int64_t n = *cmp_imm - off; return n > 0 ? std::optional<int64_t>(n) : std::nullopt; }
                        break;
                    }
                    if (b.s || b.kind == K_B || (b.kind == K_DP && (b.op == OP_CMP || b.op == OP_CMN || b.op == OP_TST || b.op == OP_TEQ))) break;
                }
                continue;   // an equality test (cmp rX, #0; beq ...): keep looking
            }
            if (!(q.has_rd && q.rd == track) || q.kind == K_B || q.kind == K_STR || q.kind == K_STRH || q.kind == K_STRD) continue;
            if (q.cond != 14) return std::nullopt;
            if (q.kind == K_DP && q.op == OP_MOV && q.has_rm && !q.has_imm && (!q.has_sh || q.sh == 0) && (!q.has_stype || q.stype == 0)) { track = q.rm; moved = true; continue; }
            if (q.kind == K_DP && q.op == OP_ADD && q.has_imm && q.rn != track) { track = q.rn; off -= q.imm; moved = true; continue; }
            if (q.kind == K_DP && q.op == OP_SUB && q.has_imm && q.rn != track) { track = q.rn; off += q.imm; moved = true; continue; }
            if (q.kind == K_DP && q.op == OP_SUB && q.has_imm && q.rn == track) { off += q.imm; moved = true; continue; }
            if (q.kind == K_DP && q.op == OP_ADD && q.has_imm && q.rn == track) { off -= q.imm; moved = true; continue; }
            return std::nullopt;
        }
        return std::nullopt;
    }

    // tbb / tbh [pc, rm]: the bound from the cmp rm, #n before it
    std::optional<std::vector<int64_t>> table_branch(const Function& f, const Insn& i) {
        // the constant a register was last set to (mov / movw / adr) in the few instructions before 'from'
        auto constant = [&](int r, int64_t from) -> std::optional<int64_t> {
            int64_t p = from;
            for (int back = 0; back < 16; ++back) {
                auto it = f.insns.find((uint32_t)p);
                if (it == f.insns.begin() || it == f.insns.end()) break;
                --it;
                const Insn& q = it->second;
                bool writes = q.has_rd && q.rd == r && q.kind != K_STR && q.kind != K_STRH && q.kind != K_STRD && q.kind != K_B;
                if (writes) {
                    if (q.kind == K_DP && q.op == OP_MOV && q.has_imm && q.cond == 14) return q.imm;
                    return std::nullopt;
                }
                p = it->first;
            }
            return std::nullopt;
        };
        int64_t base = (int64_t)i.addr + 4;
        if (i.rn != 15) {   // tbh [rX, rm]: rX set by adr
            auto b = constant(i.rn, i.addr);
            if (!b) { problems["table branch not on pc"]++; return std::nullopt; }
            base = *b;
        }
        std::optional<int64_t> n;
        int64_t p = i.addr, block = i.addr;   // block: the first instruction of the straight run before the tbb
        bool rm_written = false, run_start = false;
        for (int back = 0; back < 12 && !n; ++back) {
            auto it = f.insns.find((uint32_t)p);
            if (it == f.insns.begin() || it == f.insns.end()) break;
            --it;
            const Insn& q = it->second;
            if (q.kind == K_B && q.cond == 14) run_start = true;   // (the scan carries on, as it always has)
            if (q.kind == K_DP && q.op == OP_CMP && q.rn == i.rm) {
                if (q.has_imm) n = q.imm + 1;
                else if (q.has_rm && q.has_sh && q.sh == 0 && q.stype == 0) { auto v = constant(q.rm, it->first); if (v) n = *v + 1; }
                if (!n) break;
            } else if (q.has_rd && q.rd == i.rm && q.kind != K_B && q.kind != K_STR && q.kind != K_STRH && q.kind != K_STRD) { if (!run_start) rm_written = true; break; }
            p = it->first;
            if (!run_start) block = it->first;
        }
        // the run is only reached by branches (cmp rm, #n; bls run): the bound is before those
        // (a cmp found past an unconditional branch belongs to other code: the branches' bound wins)
        if (run_start && !rm_written) {
            std::optional<int64_t> from_branches;
            for (const auto& [a, q] : f.insns) {
                if (q.kind != K_B || q.cond == 14 || q.target < block || q.target > (int64_t)i.addr) continue;
                if (q.cond != 9 && q.cond != 3) continue;   // ls / cc
                auto it = f.insns.find(a);
                for (int back = 0; back < 4 && it != f.insns.begin(); ++back) {
                    --it;
                    const Insn& c2 = it->second;
                    if (c2.kind == K_DP && c2.op == OP_CMP && c2.rn == i.rm && c2.has_imm) {
                        int64_t m = q.cond == 9 ? c2.imm + 1 : c2.imm;
                        if (!from_branches || m > *from_branches) from_branches = m;
                        break;
                    }
                    if (c2.has_rd && c2.rd == i.rm && c2.kind != K_STR && c2.kind != K_STRH && c2.kind != K_STRD) break;
                }
            }
            if (from_branches) n = from_branches;
        }
        if (!n) n = tracked_bound(f, i);
        // Vita: a table whose bound comes from constants the tracker can't follow (movt/mvn arithmetic), or that
        // a nearer compare cut short (cmp r, #11; bgt; cmp r, #0; bge table). The compiler puts the cases right
        // after the table, so the table ends where its nearest target begins: never use fewer entries than that.
        if (m.vita) {
            const bool h = i.vop == "tbh";
            int64_t nearest = INT64_MAX, k = 0;
            for (; k < 1024; ++k) {
                int64_t at = base + (h ? 2 : 1) * k;
                if (at >= nearest) break;
                auto w = word(at & ~3LL);
                if (!w) break;
                uint32_t v = h ? (*w >> (8 * (at & 2))) & 0xffff : (*w >> (8 * (at & 3))) & 0xff;
                int64_t target = (int64_t)i.addr + 4 + 2 * (int64_t)v;
                if (target <= (int64_t)i.addr) break;   // not a forward case: past the table
                nearest = std::min(nearest, target);
            }
            if (k > 0 && k < 1024 && (!n || *n < k)) { n = k; problems["table branch bounded by its targets"]++; }
        }
        if (!n || *n > 4096) { problems["table branch without a bound"]++; return std::nullopt; }
        bool half = i.vop == "tbh";
        std::vector<int64_t> out;
        for (int64_t k = 0; k < *n; ++k) {
            auto w = word((base + (half ? 2 : 1) * k) & ~3LL);
            if (!w) return std::nullopt;
            int64_t at = base + (half ? 2 : 1) * k;
            uint32_t v = half ? (*w >> (8 * (at & 2))) & 0xffff : (*w >> (8 * (at & 3))) & 0xff;
            out.push_back((int64_t)i.addr + 4 + 2 * (int64_t)v);   // targets are from the pc, wherever the table is
        }
        return out;
    }

    // ---- C
    std::string reg(int r, int64_t a) const { return r == 15 ? hx((a + pc_off) & 0xffffffff) + "u" : "c->r[" + dec(r) + "]"; }

    std::pair<std::string, std::string> op2(const Insn& i, bool need_carry) const {
        int64_t a = i.addr;
        if (i.has_imm) return {hx(i.imm) + "u", i.imm_rot ? dec(i.imm >> 31) : "c->cf"};
        std::string rm = reg(i.rm, a);
        if (i.has_rs) {
            static const char* const fn[] = {"lsl", "lsr", "asr", "ror"};
            return {std::string("sh_") + fn[i.stype] + "(c, " + rm + ", (c->r[" + dec(i.rs) + "] & 0xff), " + dec(need_carry ? 1 : 0) + ")", "c->sc"};
        }
        int sh = i.sh, st = i.stype;
        if (st == 0) {
            if (sh == 0) return {rm, "c->cf"};
            return {"(" + rm + " << " + dec(sh) + ")", "((" + rm + " >> " + dec(32 - sh) + ") & 1)"};
        }
        if (st == 1) {
            if (sh == 0) return {"0u", "(" + rm + " >> 31)"};
            return {"(" + rm + " >> " + dec(sh) + ")", "((" + rm + " >> " + dec(sh - 1) + ") & 1)"};
        }
        if (st == 2) {
            if (sh == 0) return {"(uint32_t)((int32_t)" + rm + " >> 31)", "(" + rm + " >> 31)"};
            return {"(uint32_t)((int32_t)" + rm + " >> " + dec(sh) + ")", "((" + rm + " >> " + dec(sh - 1) + ") & 1)"};
        }
        if (sh == 0) return {"((c->cf << 31) | (" + rm + " >> 1))", "(" + rm + " & 1)"};
        return {"ROR(" + rm + ", " + dec(sh) + ")", "((" + rm + " >> " + dec(sh - 1) + ") & 1)"};
    }

    std::string target_call(int64_t t) const {
        auto st = stubs.find((uint32_t)t);
        if (t >= 0 && t <= 0xffffffffLL && st != stubs.end()) {
            auto o = own.find(st->second);
            if (o == own.end()) return "IMP_" + cname(st->second) + "(c);";
            t = o->second & ~1u;
        }
        if (t >= 0 && t <= 0xffffffffLL && functions.count((uint32_t)t)) return "F_" + hxn(t) + "(c);";
        return "dispatch(c, " + hx(t) + "u);";
    }

    void emit_function(Function& f, Lines& out) {
        out.push_back("void F_" + hxn(f.entry) + "(CPU *c) {  /* " + utf8(f.name) + " */");
        out.push_back("  TRACE_ENTER(c, " + hx(f.entry) + "u);");
        pc_off = f.thumb ? 4 : 8;
        // code below the entry (a block this function jumps back to) comes first in the listing: start at the entry
        bool below = !f.insns.empty() && f.insns.begin()->first != f.entry;
        if (below) out.push_back("  goto L_" + hxn(f.entry) + ";");
        for (auto& [a, i] : f.insns) {
            if (f.labels.count(a) || (below && a == f.entry)) out.push_back("L_" + hxn(a) + ":;");
            Lines body = emit(f, i);
            if (i.cond == 14 || i.kind == K_NOP) {
                for (auto& s : body) out.push_back("  " + s);
            } else {
                out.push_back(std::string("  if (") + COND_C[i.cond] + ") {");
                for (auto& s : body) out.push_back("    " + s);
                out.push_back("  }");
            }
            int64_t nxt = (int64_t)a + i.ilen;
            if (!f.insns.count((uint32_t)nxt) && !ends_flow(i) && !f.switches.count(a) && !f.far_jumps.count(a))
                out.push_back("  " + target_call(nxt) + " return;");
        }
        out.push_back("}");
        out.push_back("");
    }

    bool inside(uint32_t entry, int64_t t) const {
        if (t <= entry || (funcs.count((uint32_t)t) && symbol_set.count((uint32_t)t))) return false;
        auto k = std::upper_bound(symbol_starts.begin(), symbol_starts.end(), entry);
        int64_t end = k != symbol_starts.end() ? *k : text_hi;
        if (t >= end) return false;
        auto first = insn(t, true);
        return !(first && first->kind == K_STM && first->rn == 13 && ((first->regs >> 14) & 1));
    }

    std::optional<std::vector<int64_t>> switch_table(int64_t ret, const std::string& kind) const {
        auto byte = [&](int64_t x) -> std::optional<int64_t> {
            auto w = word(x & ~3LL);
            if (!w) return std::nullopt;
            return (*w >> (8 * (x & 3))) & 0xff;
        };
        auto half = [&](int64_t x) -> std::optional<int64_t> {
            auto lo = byte(x), hi = byte(x + 1);
            if (!lo || !hi) return std::nullopt;
            return *lo | (*hi << 8);
        };
        auto sx = [](int64_t v, int b) { return (v & (1LL << (b - 1))) ? v - (1LL << b) : v; };
        std::vector<int64_t> out;
        if (kind == "8" || kind == "u8") {
            auto n = byte(ret);
            if (!n) return std::nullopt;
            for (int64_t k = 0; k <= *n; ++k) {
                auto o = byte(ret + 1 + k);
                if (!o) return std::nullopt;
                out.push_back(ret + 2 * (kind == "8" ? sx(*o, 8) : *o));
            }
            return out;
        }
        if (kind == "16") {
            auto n = half(ret);
            if (!n || *n > 4096) return std::nullopt;
            for (int64_t k = 0; k <= *n; ++k) {
                auto o = half(ret + 2 + 2 * k);
                if (!o) return std::nullopt;
                out.push_back(ret + 2 * sx(*o, 16));
            }
            return out;
        }
        if (kind == "32") {
            std::optional<uint32_t> n;
            if (ret % 4 == 0) n = word(ret);
            if (!n || *n > 4096) return std::nullopt;
            for (int64_t k = 0; k <= *n; ++k) {
                auto o = word(ret + 4 + 4 * k);
                if (!o) return std::nullopt;
                out.push_back((ret + 1 + sx(*o, 32)) & ~1LL & 0xffffffffLL);
            }
            return out;
        }
        return std::nullopt;
    }

    bool ends_flow(const Insn& i) const {
        if (i.cond != 14) return false;
        return i.kind == K_B || i.kind == K_UNDEF || i.kind == K_SVC || writes_pc(i);
    }

    Lines goto_or_call(const Function& f, int64_t t) const {
        bool in = t >= 0 && t <= 0xffffffffLL && f.insns.count((uint32_t)t);
        bool is_fn = t >= 0 && t <= 0xffffffffLL && functions.count((uint32_t)t);
        if ((in && (!is_fn || t == f.entry)) || (f.labels.count(t) && in)) return {"goto L_" + hxn(t) + ";"};
        return {target_call(t), "return;"};
    }

    Lines pc_write(const Function& f, const Insn& i, const std::string& value) const {
        int64_t a = i.addr;
        bool prev = prev_is_mov_lr_pc(f, a);
        if (value == "c->r[14]" && !prev) return {"return;"};
        if (prev) return {"{ SP_SAVE(c); dispatch(c, " + value + "); SP_CHECK(c, " + hx(a) + "u); }", "goto L_" + hxn(a + 4) + ";"};
        return {"dispatch(c, " + value + ");", "return;"};
    }

    static int64_t return_address(const Function& f, const Insn& i) { return (int64_t)i.addr + i.ilen + (f.thumb ? 1 : 0); }

    Lines emit(Function& f, const Insn& i) {
        Kind k = i.kind;
        int64_t a = i.addr;
        auto R = [&](int r) { return "c->r[" + dec(r) + "]"; };
        if (f.far_jumps.count((uint32_t)a)) return {"c->r[14] = " + hx(a + 5) + "u;", "goto L_" + hxn(i.target) + ";"};
        auto sw = f.switches.find((uint32_t)a);
        if (sw != f.switches.end()) {
            auto& t = sw->second;
            std::string last = dec((int64_t)t.size() - 1);
            Lines out{"switch (c->r[0] < " + last + "u ? c->r[0] : " + last + "u) {"};
            for (size_t n = 0; n < t.size(); ++n) out.push_back("  case " + dec(n) + ": goto L_" + hxn(t[n]) + ";");
            out.push_back("}");
            return out;
        }
        switch (k) {
        case K_NOP: return {};
        case K_DP: return emit_dp(f, i);
        case K_B: return goto_or_call(f, i.target);
        case K_BL: case K_BLX_IMM:
            return {"c->r[14] = " + hx(return_address(f, i)) + "u;", "{ SP_SAVE(c); " + target_call(i.target) + " SP_CHECK(c, " + hx(a) + "u); }"};
        case K_BX: {
            if (i.rm == 14) return {"return;"};
            if (f.thumb) {
                for (int back = 2; back < 10; back += 2) {
                    auto pi = f.insns.find((uint32_t)(a - back));
                    if (pi == f.insns.end()) break;
                    const Insn& p = pi->second;
                    if (p.kind == K_LDM && p.rn == 13 && p.wb && ((p.regs >> i.rm) & 1)) return {"return;"};
                    if ((p.has_rd && p.rd == i.rm) || f.labels.count(a - back)) break;
                }
            }
            return pc_write(f, i, R(i.rm));
        }
        case K_BLX_REG:
            return {"{ uint32_t t = c->r[" + dec(i.rm) + "]; c->r[14] = " + hx(return_address(f, i)) + "u; SP_SAVE(c); dispatch(c, t); SP_CHECK(c, " + hx(a) + "u); }"};
        case K_LDR: case K_STR: return emit_ldst(f, i);
        case K_LDRH: case K_STRH: case K_LDRSB: case K_LDRSH: case K_LDRD: case K_STRD: return emit_ldst_extra(f, i);
        case K_LDM: case K_STM: return emit_ldm(f, i);
        case K_MUL: {
            std::string s = "c->r[" + dec(i.rd) + "] = c->r[" + dec(i.rm) + "] * c->r[" + dec(i.rs) + "]" + (i.acc ? " + c->r[" + dec(i.rn) + "];" : ";");
            Lines out{s};
            if (i.s) out.push_back("NZ(c, c->r[" + dec(i.rd) + "]);");
            return out;
        }
        case K_MULL: {
            std::string t = i.signed_ ? "int64_t" : "uint64_t", st = i.signed_ ? "int32_t" : "uint32_t";
            Lines out{"{ uint64_t p = (uint64_t)((" + t + ")(" + st + ")c->r[" + dec(i.rm) + "] * (" + t + ")(" + st + ")c->r[" + dec(i.rs) + "]);"};
            if (i.acc) out.push_back("  p += ((uint64_t)c->r[" + dec(i.rdhi) + "] << 32) | c->r[" + dec(i.rdlo) + "];");
            out.push_back("  c->r[" + dec(i.rdlo) + "] = (uint32_t)p; c->r[" + dec(i.rdhi) + "] = (uint32_t)(p >> 32);");
            if (i.s) out.push_back("  c->n = p >> 63; c->z = p == 0;");
            out.push_back("}");
            return out;
        }
        case K_SMULXY: {
            std::string x = "(int32_t)(int16_t)(c->r[" + dec(i.rm) + "] >> " + (i.x ? "16" : "0") + ")";
            std::string y = "(int32_t)(int16_t)(c->r[" + dec(i.rs) + "] >> " + (i.y ? "16" : "0") + ")";
            if (i.op == 3) return {"c->r[" + dec(i.rd) + "] = (uint32_t)(" + x + " * " + y + ");"};
            if (i.op == 0) return {"c->r[" + dec(i.rd) + "] = (uint32_t)(" + x + " * " + y + " + (int32_t)c->r[" + dec(i.rn) + "]);"};
            problems["smulw/smlal xy"]++;
            return {"trap(c, " + hx(a) + "u);"};
        }
        case K_SWP:
            // an atomic exchange: old games' locks are SWP, and their threads run at the same time
            if (i.byte) return {"c->r[" + dec(i.rd) + "] = __atomic_exchange_n(M + c->r[" + dec(i.rn) + "], (uint8_t)c->r[" + dec(i.rm) + "], __ATOMIC_SEQ_CST);"};
            return {"c->r[" + dec(i.rd) + "] = __atomic_exchange_n((uint32_t *)(M + c->r[" + dec(i.rn) + "]), c->r[" + dec(i.rm) + "], __ATOMIC_SEQ_CST);"};
        case K_LDREX:   // a real exclusive pair: the game's threads run at the same time (cpu.h)
            return {"c->r[" + dec(i.rd) + "] = LDREX32(c, c->r[" + dec(i.rn) + "]);"};
        case K_STREX:
            return {"c->r[" + dec(i.rd) + "] = STREX32(c, c->r[" + dec(i.rn) + "], c->r[" + dec(i.rm) + "]);"};
        case K_CLZ: return {"c->r[" + dec(i.rd) + "] = c->r[" + dec(i.rm) + "] ? __builtin_clz(c->r[" + dec(i.rm) + "]) : 32;"};
        case K_EXT: {
            std::string v = i.rot ? "ROR(c->r[" + dec(i.rm) + "], " + dec(i.rot) + ")" : "c->r[" + dec(i.rm) + "]";
            std::string e;
            if (i.size == "b") e = i.sign_ ? "(uint32_t)(int32_t)(int8_t)" + v : "(" + v + " & 0xff)";
            else if (i.size == "h") e = i.sign_ ? "(uint32_t)(int32_t)(int16_t)" + v : "(" + v + " & 0xffff)";
            else {
                std::string lo = i.sign_ ? "(uint16_t)(int16_t)(int8_t)(v & 0xff)" : "(v & 0xff)";
                std::string hi = i.sign_ ? "(uint16_t)(int16_t)(int8_t)((v >> 16) & 0xff)" : "((v >> 16) & 0xff)";
                if (i.rn != 15)
                    return {"{ uint32_t v = " + v + ", n = c->r[" + dec(i.rn) + "]; c->r[" + dec(i.rd) + "] = ((uint32_t)(uint16_t)(n + " + lo + ")) | ((uint32_t)(uint16_t)((n >> 16) + " + hi + ") << 16); }"};
                return {"{ uint32_t v = " + v + "; c->r[" + dec(i.rd) + "] = (uint32_t)" + lo + " | ((uint32_t)" + hi + " << 16); }"};
            }
            if (i.rn != 15) e = "c->r[" + dec(i.rn) + "] + " + e;
            return {"c->r[" + dec(i.rd) + "] = " + e + ";"};
        }
        case K_REV: return {"c->r[" + dec(i.rd) + "] = __builtin_bswap32(c->r[" + dec(i.rm) + "]);"};
        case K_REV16: return {"{ uint32_t v = c->r[" + dec(i.rm) + "]; c->r[" + dec(i.rd) + "] = ((v & 0xff00ff00u) >> 8) | ((v & 0x00ff00ffu) << 8); }"};
        case K_REVSH: return {"c->r[" + dec(i.rd) + "] = (uint32_t)(int32_t)(int16_t)__builtin_bswap16((uint16_t)c->r[" + dec(i.rm) + "]);"};
        case K_SAT: {
            std::string v = "c->r[" + dec(i.rn) + "]";
            if (i.sh) v = i.asr ? "(uint32_t)((int32_t)" + v + " >> " + dec(i.sh) + ")" : "(" + v + " << " + dec(i.sh) + ")";
            if (i.unsigned_) return {"c->r[" + dec(i.rd) + "] = usat(c, (int32_t)" + v + ", " + dec(i.sat) + ");"};
            return {"c->r[" + dec(i.rd) + "] = ssat(c, (int32_t)" + v + ", " + dec(i.sat + 1) + ");"};
        }
        case K_QADD: {
            static const char* const fn[] = {"qadd", "qsub", "qdadd", "qdsub"};
            return {"c->r[" + dec(i.rd) + "] = " + fn[i.op] + "(c, c->r[" + dec(i.rm) + "], c->r[" + dec(i.rn) + "]);"};
        }
        case K_MRS: return {"c->r[" + dec(i.rd) + "] = GET_CPSR(c);"};
        case K_MSR:
            if (i.mask & 8) return {"SET_FLAGS(c, " + (i.imm_none ? "c->r[" + dec(i.rm) + "]" : hx(i.imm) + "u") + ");"};
            return {};
        case K_VLDR: case K_VSTR: case K_VLDM: case K_VSTM: return emit_vldst(i);
        case K_VFP3: return emit_vfp3(i);
        case K_VFP2: return emit_vfp2(i);
        case K_VMOV_S:
            if (i.to_core) return {"c->r[" + dec(i.rt) + "] = c->f.sw[" + dec(i.sn) + "];"};
            return {"c->f.sw[" + dec(i.sn) + "] = c->r[" + dec(i.rt) + "];"};
        case K_VMOV_D32: {
            int idx = i.dn * 2 + i.half;
            if (i.to_core) return {"c->r[" + dec(i.rt) + "] = c->f.sw[" + dec(idx) + "];"};
            return {"c->f.sw[" + dec(idx) + "] = c->r[" + dec(i.rt) + "];"};
        }
        case K_VMOV2: {
            int lo = i.dbl ? i.vm * 2 : i.vm;
            if (i.to_core) return {"c->r[" + dec(i.rt) + "] = c->f.sw[" + dec(lo) + "]; c->r[" + dec(i.rt2) + "] = c->f.sw[" + dec(lo + 1) + "];"};
            return {"c->f.sw[" + dec(lo) + "] = c->r[" + dec(i.rt) + "]; c->f.sw[" + dec(lo + 1) + "] = c->r[" + dec(i.rt2) + "];"};
        }
        case K_VMRS:
            if (i.rt == 15) return {"SET_FLAGS(c, c->fpscr);"};
            if (i.reg == 1) return {"c->r[" + dec(i.rt) + "] = c->fpscr;"};
            return {"c->r[" + dec(i.rt) + "] = 0;"};
        case K_VMSR:
            if (i.reg == 1) return {"c->fpscr = c->r[" + dec(i.rt) + "];"};
            return {};
        case K_T2: return emit_t2(f, i);
        case K_NEON: {
            std::string fast = neon_fast(i.word);
            if (!fast.empty()) return {fast};
            return {"neon(c, " + hx(i.word) + "u);"};
        }
        default:
            problems[std::string(KIND_NAMES[k]) + " reached"]++;
            return {"trap(c, " + hx(a) + "u);"};
        }
    }

    // The most common NEON instructions as calls with their registers as constants (cpu.h: NF_*), the rest through
    // neon(), which decodes the instruction each time it runs. Exactly the cases neon.c handles the same way.
    static std::string neon_fast(uint32_t w) {
        auto bf = [&](int hi, int lo) { return (int)((w >> lo) & ((1u << (hi - lo + 1)) - 1)); };
        auto D = [](int v) { return std::to_string(v); };
        if ((w & 0xfe000000u) == 0xf2000000u && !bf(23, 23)) {   // three registers of the same length
            int U = bf(24, 24), op = bf(11, 8), B = bf(4, 4), sz = bf(21, 20), Q = bf(6, 6);
            int d = (bf(22, 22) << 4) | bf(15, 12), n = (bf(7, 7) << 4) | bf(19, 16), m = (bf(5, 5) << 4) | bf(3, 0);
            if (Q && ((d | n | m) & 1)) return "";
            std::string regs = D(Q ? 16 : 8) + ", " + D(d) + ", " + D(n) + ", " + D(m) + ");";
            int es = 1 << sz;
            if (op == 1 && B) return "NF_BIT(c, " + D((U << 2) | sz) + ", " + regs;
            if (op == 8 && !B && es <= 4) return "NF_INT(c, " + D(U ? 1 : 0) + ", " + D(es) + ", " + regs;
            if (op == 4 && !B && es <= 4) return "NF_SHLR(c, " + D(U) + ", " + D(es) + ", " + regs;
            if (op == 9 && B && !U && es <= 4) return "NF_INT(c, 2, " + D(es) + ", " + regs;
            if (op == 9 && !B && es <= 4) return "NF_INT(c, " + D(U ? 4 : 3) + ", " + D(es) + ", " + regs;
            if (op == 0xd && !(sz & 1)) {
                int hi = sz >> 1;
                if (!B && !U) return "NF_FLT(c, " + D(hi ? 1 : 0) + ", " + regs;
                if (B && U && !hi) return "NF_FLT(c, 2, " + regs;
                if (B && !U) return "NF_FLT(c, " + D(hi ? 4 : 3) + ", " + regs;
            }
            return "";
        }
        if ((w & 0xfe000000u) == 0xf2000000u && bf(23, 23) && bf(4, 4) && !bf(7, 7) && bf(21, 16) >= 8) {   // shift by an immediate
            int U = bf(24, 24), op = bf(11, 8), Q = bf(6, 6), imm6 = bf(21, 16);
            int d = (bf(22, 22) << 4) | bf(15, 12), m = (bf(5, 5) << 4) | bf(3, 0);
            if (Q && ((d | m) & 1)) return "";
            int es = (imm6 & 0x20) ? 4 : (imm6 & 0x10) ? 2 : 1, bits = es * 8;
            std::string tail = D(es) + ", " + D(Q ? 16 : 8) + ", " + D(d) + ", " + D(m) + ", ";
            if (op == 5 && !U) return "NF_SHIFT(c, 1, 0, 0, " + tail + D(imm6 - bits) + ");";
            if (op == 0 || op == 1) return "NF_SHIFT(c, 0, " + D(U) + ", " + D(op) + ", " + tail + D(2 * bits - imm6) + ");";
            return "";
        }
        if ((w & 0xff100000u) == 0xf4000000u && !bf(23, 23)) {   // VLD1 / VST1 of whole registers
            int regs;
            switch (bf(11, 8)) {
            case 7: regs = 1; break;
            case 10: regs = 2; break;
            case 6: regs = 3; break;
            case 2: regs = 4; break;
            default: return "";
            }
            int d = (bf(22, 22) << 4) | bf(15, 12);
            if (d + regs > 32) return "";
            return std::string(bf(21, 21) ? "NF_LD1(c, " : "NF_ST1(c, ") + D(d) + ", " + D(regs * 8) + ", " + D(bf(19, 16)) + ", " +
                   D(bf(3, 0)) + ");";
        }
        if ((w & 0x0f000f10u) == 0x0e000b10u && (w >> 28) == 0xe && bf(23, 23) && !bf(20, 20)) {   // VDUP from a core register
            int be = (bf(22, 22) << 1) | bf(5, 5);
            return "NF_DUP(c, " + D((bf(7, 7) << 4) | bf(19, 16)) + ", " + D(bf(21, 21)) + ", " + D(be) + ", " + D(bf(15, 12)) + ");";
        }
        return "";
    }

    // ARMv7 Thumb-2 operations
    Lines emit_t2(Function& f, const Insn& i) {
        int64_t a = i.addr;
        auto R = [&](int r) { return "c->r[" + dec(r) + "]"; };
        const std::string& v = i.vop;
        if (v == "it") return {};
        if (v == "cbz" || v == "cbnz") {
            Lines g = goto_or_call(f, i.target);
            Lines out{"if (" + R(i.rn) + (v == "cbz" ? " == 0" : " != 0") + ") {"};
            for (auto& x : g) out.push_back("  " + x);
            out.push_back("}");
            return out;
        }
        if (v == "tbb" || v == "tbh") {
            if (f.tables.count((uint32_t)a)) return emit_switch(f, i);
            problems["table branch not resolved"]++;
            return {"trap(c, " + hx(a) + "u);", "return;"};
        }
        if (v == "movt") return {R(i.rd) + " = (" + R(i.rd) + " & 0xffffu) | " + hx((int64_t)i.imm << 16) + "u;"};
        if (v == "orn") {
            auto [x, carry] = op2(i, i.s != 0);
            std::string e = reg(i.rn, a) + " | ~(" + x + ")";
            if (i.s) return {"{ uint32_t res = " + e + "; uint32_t cy = " + carry + "; " + R(i.rd) + " = res; NZ(c, res); c->cf = cy; }"};
            return {R(i.rd) + " = " + e + ";"};
        }
        if (v == "ubfx" || v == "sbfx") {
            int lsb = i.sh, w = i.sat;
            if (lsb + w > 32) { problems["bad bitfield"]++; return {"trap(c, " + hx(a) + "u);"}; }
            if (v == "ubfx") return {R(i.rd) + " = (" + R(i.rn) + " >> " + dec(lsb) + ") & " + hx(w == 32 ? 0xffffffffLL : ((1LL << w) - 1)) + "u;"};
            return {R(i.rd) + " = (uint32_t)((int32_t)(" + R(i.rn) + " << " + dec(32 - lsb - w) + ") >> " + dec(32 - w) + ");"};
        }
        if (v == "bfi" || v == "bfc") {
            int lsb = i.sh, msb = i.sat;
            if (msb < lsb) { problems["bad bitfield"]++; return {"trap(c, " + hx(a) + "u);"}; }
            uint32_t mask = (uint32_t)((((uint64_t)1 << (msb - lsb + 1)) - 1) << lsb);
            if (v == "bfc") return {R(i.rd) + " &= " + hx(~mask & 0xffffffffu) + "u;"};
            return {R(i.rd) + " = (" + R(i.rd) + " & " + hx(~mask & 0xffffffffu) + "u) | ((" + R(i.rn) + " << " + dec(lsb) + ") & " + hx(mask) + "u);"};
        }
        if (v == "mls") return {R(i.rd) + " = " + R(i.rt) + " - " + R(i.rn) + " * " + R(i.rm) + ";"};
        if (v == "sdiv") return {"{ int32_t n = (int32_t)" + R(i.rn) + ", m = (int32_t)" + R(i.rm) + "; " + R(i.rd) +
                                 " = m == 0 ? 0 : (n == INT32_MIN && m == -1) ? (uint32_t)n : (uint32_t)(n / m); }"};
        if (v == "udiv") return {"{ uint32_t m = " + R(i.rm) + "; " + R(i.rd) + " = m ? " + R(i.rn) + " / m : 0; }"};
        if (v == "rbit") return {"{ uint32_t x = " + R(i.rm) + "; x = ((x >> 1) & 0x55555555u) | ((x & 0x55555555u) << 1); "
                                 "x = ((x >> 2) & 0x33333333u) | ((x & 0x33333333u) << 2); x = ((x >> 4) & 0x0f0f0f0fu) | ((x & 0x0f0f0f0fu) << 4); " +
                                 R(i.rd) + " = __builtin_bswap32(x); }"};
        if (v == "smmls") {
            std::string prod = "((((int64_t)" + R(i.rt) + " << 32) - (int64_t)(int32_t)" + R(i.rn) + " * (int32_t)" + R(i.rm) + ")";
            if (i.x) prod += " + 0x80000000LL";
            prod += ")";
            return {R(i.rd) + " = (uint32_t)((uint64_t)" + prod + " >> 32);"};
        }
        if (v == "smmul" || v == "smmla") {
            std::string prod = "(int64_t)(int32_t)" + R(i.rn) + " * (int32_t)" + R(i.rm);
            if (v == "smmla") prod = "(((int64_t)" + R(i.rt) + " << 32) + " + prod + ")";
            if (i.x) prod = "(" + prod + " + 0x80000000LL)";
            return {R(i.rd) + " = (uint32_t)((uint64_t)(" + prod + ") >> 32);"};
        }
        if (v == "umaal") return {"{ uint64_t p = (uint64_t)" + R(i.rn) + " * " + R(i.rm) + " + " + R(i.rdlo) + " + " + R(i.rdhi) + "; " +
                                  R(i.rdlo) + " = (uint32_t)p; " + R(i.rdhi) + " = (uint32_t)(p >> 32); }"};
        if (v == "pkhbt" || v == "pkhtb") {
            auto [x, carry] = op2(i, false);
            if (v == "pkhbt") return {R(i.rd) + " = (" + R(i.rn) + " & 0xffffu) | ((" + x + ") & 0xffff0000u);"};
            return {R(i.rd) + " = (" + R(i.rn) + " & 0xffff0000u) | ((" + x + ") & 0xffffu);"};
        }
        if (v == "ldrex" || v == "strex") {
            // the game's threads run at the same time: a real exclusive pair (ios/runtime/cpu.h, vita/runtime/cpu.h)
            std::string ea = "(" + R(i.rn) + " + " + hx(i.imm) + "u)";
            {
                static const char* const W[] = {"8", "16", "", "64"};
                std::string w = i.half == 2 ? "32" : W[i.half];
                if (v == "ldrex") {
                    if (i.half == 3) return {"{ uint64_t v = LDREX64(c, " + ea + "); " + R(i.rt) + " = (uint32_t)v; " + R(i.rt2) + " = (uint32_t)(v >> 32); }"};
                    return {R(i.rt) + " = LDREX" + w + "(c, " + ea + ");"};
                }
                if (i.half == 3) return {R(i.rd) + " = STREX64(c, " + ea + ", " + R(i.rt) + " | (uint64_t)" + R(i.rt2) + " << 32);"};
                return {R(i.rd) + " = STREX" + w + "(c, " + ea + ", " + R(i.rt) + ");"};
            }
        }
        if (v == "ldrd" || v == "strd") {
            std::string base = i.rn == 15 ? hx(((a + 4) & ~3LL)) + "u" : R(i.rn), sign = i.u ? "+" : "-";
            std::string ea = i.p ? "(" + base + " " + sign + " " + hx(i.imm) + "u)" : base;
            Lines out{"{ uint32_t ea = " + ea + ";"};
            if (v == "ldrd") out.push_back("  uint32_t v = LD32(ea), v2 = LD32(ea + 4);");
            else out.push_back("  ST32(ea, " + R(i.rt) + "); ST32(ea + 4, " + R(i.rt2) + ");");
            if (i.wb || !i.p) out.push_back("  " + R(i.rn) + " = " + base + " " + sign + " " + hx(i.imm) + "u;");
            if (v == "ldrd") out.push_back("  " + R(i.rt) + " = v; " + R(i.rt2) + " = v2;");
            out.push_back("}");
            return out;
        }
        if (v == "ldlit") {
            std::string ld = i.half == 0 ? (i.sign_ ? "(uint32_t)(int32_t)(int8_t)LD8(" : "LD8(") : (i.sign_ ? "(uint32_t)(int32_t)(int16_t)LD16(" : "LD16(");
            return {R(i.rd) + " = " + ld + hx(i.target) + "u);"};
        }
        if (v == "mem") {
            std::optional<int64_t> imm;
            if (i.has_imm) imm = i.imm;
            Ea e = addr_expr(i, imm);
            Lines out{"{ uint32_t ea = " + e.ea + ";"};
            if (i.l) {
                std::string ld = i.half == 0 ? "(uint32_t)(int32_t)(int8_t)LD8(ea)" : i.sign_ ? "(uint32_t)(int32_t)(int16_t)LD16(ea)" : "LD16(ea)";
                out.push_back("  uint32_t v = " + ld + ";");
            } else out.push_back(std::string("  ") + (i.half == 0 ? "ST8" : "ST16") + "(ea, " + R(i.rd) + ");");
            if (!e.wb.empty()) out.push_back("  " + e.wb);
            if (i.l) out.push_back("  " + R(i.rd) + " = v;");
            out.push_back("}");
            return out;
        }
        problems["thumb-2 " + v + " reached"]++;
        return {"trap(c, " + hx(a) + "u);"};
    }

    Lines emit_dp(Function& f, const Insn& i) {
        int op = i.op;
        int64_t a = i.addr;
        bool lg = logical(op);
        auto [v, carry] = op2(i, i.s && lg);
        std::string rn = reg(i.rn, a);
        Lines out;
        if (lg) {
            std::string expr;
            switch (op) {
            case OP_AND: case OP_TST: expr = rn + " & " + v; break;
            case OP_EOR: case OP_TEQ: expr = rn + " ^ " + v; break;
            case OP_ORR: expr = rn + " | " + v; break;
            case OP_MOV: expr = v; break;
            case OP_BIC: expr = rn + " & ~(" + v + ")"; break;
            default: expr = "~(" + v + ")"; break;
            }
            if (op == OP_TST || op == OP_TEQ) { out.push_back("{ uint32_t res = " + expr + "; NZ(c, res); c->cf = " + carry + "; }"); return out; }
            if (i.s) out.push_back("{ uint32_t res = " + expr + "; uint32_t cy = " + carry + "; c->r[" + dec(i.rd) + "] = res; NZ(c, res); c->cf = cy; }");
            else out.push_back("c->r[" + dec(i.rd) + "] = " + expr + ";");
        } else {
            std::string fn;
            switch (op) {
            case OP_SUB: case OP_CMP: fn = "SUBS"; break;
            case OP_RSB: fn = "RSBS"; break;
            case OP_ADD: case OP_CMN: fn = "ADDS"; break;
            case OP_ADC: fn = "ADCS"; break;
            case OP_SBC: fn = "SBCS"; break;
            default: fn = "RSCS"; break;
            }
            if (op == OP_CMP || op == OP_CMN) { out.push_back(fn + "(c, " + rn + ", " + v + ");"); return out; }
            if (i.s) out.push_back("c->r[" + dec(i.rd) + "] = " + fn + "(c, " + rn + ", " + v + ");");
            else {
                std::string expr;
                switch (op) {
                case OP_SUB: expr = rn + " - " + v; break;
                case OP_RSB: expr = v + " - " + rn; break;
                case OP_ADD: expr = rn + " + " + v; break;
                case OP_ADC: expr = rn + " + " + v + " + c->cf"; break;
                case OP_SBC: expr = rn + " - " + v + " - !c->cf"; break;
                default: expr = v + " - " + rn + " - !c->cf"; break;
                }
                out.push_back("c->r[" + dec(i.rd) + "] = " + expr + ";");
            }
        }
        if (i.rd == 15) {
            if (f.tables.count((uint32_t)a)) {
                out.pop_back();
                Lines s = emit_switch(f, i);
                out.insert(out.end(), s.begin(), s.end());
                return out;
            }
            if (op == OP_MOV && i.has_rm && i.rm == 14 && (!i.has_sh || i.sh == 0) && !i.has_rs && !i.has_imm) return {"return;"};
            Lines s = pc_write(f, i, "c->r[15]");
            out.insert(out.end(), s.begin(), s.end());
            return out;
        }
        return out;
    }

    Lines emit_switch(const Function& f, const Insn& i) const {
        auto& table = f.tables.at(i.addr);
        if (value_tables.count(i.addr)) {   // keyed by the address loaded (ldr pc, [ra, rb])
            std::string v = "LD32(c->r[" + dec(i.rn) + "] + c->r[" + dec(i.rm) + "])";
            Lines out{"{ uint32_t t = " + v + "; switch (t & ~1u) {"};
            std::set<int64_t> seen;
            for (size_t n = 0; n < table.size(); ++n)
                if (seen.insert(table[n] & ~1LL).second) out.push_back("  case " + hx(table[n] & ~1LL) + "u: goto L_" + hxn(table[n] & ~1LL) + ";");
            out.push_back("  default: dispatch(c, t); return;");
            out.push_back("} }");
            return out;
        }
        if (addr_tables.count(i.addr)) {   // keyed by the address jumped to
            Lines out{"switch (c->r[" + dec(i.rm) + "] & ~1u) {"};
            for (size_t n = 0; n < table.size(); ++n) out.push_back("  case " + hx(table[n]) + "u: goto L_" + hxn(table[n]) + ";");
            out.push_back("  default: dispatch(c, c->r[" + dec(i.rm) + "]); return;");
            out.push_back("}");
            return out;
        }
        Lines out{"switch (c->r[" + dec(i.rm) + "]) {"};
        for (size_t n = 0; n < table.size(); ++n) out.push_back("  case " + dec(n) + ": goto L_" + hxn(table[n]) + ";");
        out.push_back("  default: trap(c, " + hx(i.addr) + "u); return;");
        out.push_back("}");
        return out;
    }

    // (address expression, writeback, and for the literal-pool case the numeric address)
    struct Ea { std::string ea, wb; bool constant = false; int64_t value = 0; };
    Ea addr_expr(const Insn& i, std::optional<int64_t> imm_off) const {
        int64_t a = i.addr;
        std::string base;
        int64_t base_v = 0;
        if (i.rn == 15) { base_v = (a + pc_off) & ~3LL; base = hx(base_v) + "u"; }
        else base = "c->r[" + dec(i.rn) + "]";
        std::string off;
        if (imm_off) off = hx(*imm_off) + "u";
        else off = op2(i, false).first;
        std::string sign = i.u ? "+" : "-";
        Ea r;
        if (i.p) {
            r.ea = "(" + base + " " + sign + " " + off + ")";
            r.wb = i.wb ? "c->r[" + dec(i.rn) + "] = ea;" : "";
            if (i.rn == 15 && imm_off) { r.constant = true; r.value = i.u ? base_v + *imm_off : base_v - *imm_off; }
            return r;
        }
        r.ea = base;
        r.wb = "c->r[" + dec(i.rn) + "] = " + base + " " + sign + " " + off + ";";
        return r;
    }

    Lines emit_ldst(const Function& f, const Insn& i) {
        std::optional<int64_t> imm;
        if (i.has_imm) imm = i.imm;
        Ea e = addr_expr(i, imm);
        int64_t a = i.addr;
        if (i.kind == K_LDR) {
            if (i.rn == 15 && i.p && imm && !i.wb && i.rd != 15) {
                std::optional<uint32_t> val;
                if (!i.byte) val = word(e.value);
                if (val) return {"c->r[" + dec(i.rd) + "] = " + hx(*val) + "u;"};
            }
            std::string load = i.byte ? "LD8(ea)" : "LD32(ea)";
            Lines out{"{ uint32_t ea = " + e.ea + "; uint32_t v = " + load + ";"};
            if (!e.wb.empty()) out.push_back("  " + e.wb);
            if (i.rd == 15) {
                if (f.tables.count((uint32_t)a)) {
                    out.push_back("}");
                    return emit_switch(f, i);
                }
                out.push_back("  c->r[15] = v; }");
                bool pop = i.rn == 13 && !i.p && i.u && imm && *imm == 4;
                if (pop && !prev_is_mov_lr_pc(f, a)) { out.push_back("return;"); return out; }
                Lines s = pc_write(f, i, "c->r[15]");
                out.insert(out.end(), s.begin(), s.end());
                return out;
            }
            out.push_back("  c->r[" + dec(i.rd) + "] = v; }");
            return out;
        }
        std::string val = i.rd != 15 ? reg(i.rd, a) : hx(a + 12) + "u";
        std::string store = i.byte ? "ST8" : "ST32";
        Lines out{"{ uint32_t ea = " + e.ea + "; " + store + "(ea, " + val + ");"};
        if (!e.wb.empty()) out.push_back("  " + e.wb);
        out.push_back("}");
        return out;
    }

    Lines emit_ldst_extra(const Function& f, const Insn& i) const {
        (void)f;
        int64_t a = i.addr;
        std::string base = i.rn == 15 ? hx(a + pc_off) + "u" : "c->r[" + dec(i.rn) + "]";
        std::string off = i.has_imm ? hx(i.imm) + "u" : "c->r[" + dec(i.rm) + "]";
        std::string sign = i.u ? "+" : "-";
        std::string ea, wb;
        if (i.p) { ea = "(" + base + " " + sign + " " + off + ")"; wb = i.wb ? "c->r[" + dec(i.rn) + "] = ea;" : ""; }
        else { ea = base; wb = "c->r[" + dec(i.rn) + "] = " + base + " " + sign + " " + off + ";"; }
        Kind k = i.kind;
        Lines out{"{ uint32_t ea = " + ea + ";"};
        if (k == K_LDRH) out.push_back("  uint32_t v = LD16(ea);");
        else if (k == K_LDRSB) out.push_back("  uint32_t v = (uint32_t)(int32_t)(int8_t)LD8(ea);");
        else if (k == K_LDRSH) out.push_back("  uint32_t v = (uint32_t)(int32_t)(int16_t)LD16(ea);");
        else if (k == K_LDRD) out.push_back("  uint32_t v = LD32(ea), v2 = LD32(ea + 4);");
        else if (k == K_STRH) out.push_back("  ST16(ea, " + reg(i.rd, a) + ");");
        else if (k == K_STRD) out.push_back("  ST32(ea, c->r[" + dec(i.rd) + "]); ST32(ea + 4, c->r[" + dec(i.rd + 1) + "]);");
        if (!wb.empty()) out.push_back("  " + wb);
        if (k == K_LDRH || k == K_LDRSB || k == K_LDRSH) out.push_back("  c->r[" + dec(i.rd) + "] = v;");
        else if (k == K_LDRD) out.push_back("  c->r[" + dec(i.rd) + "] = v; c->r[" + dec(i.rd + 1) + "] = v2;");
        out.push_back("}");
        return out;
    }

    Lines emit_ldm(const Function& f, const Insn& i) const {
        std::vector<int> regs;
        for (int r = 0; r < 16; ++r) if ((i.regs >> r) & 1) regs.push_back(r);
        int n = (int)regs.size();
        int64_t a = i.addr;
        int rn = i.rn;
        std::string start, nw;
        if (i.u) { start = "base + " + dec(i.p ? 4 : 0) + "u"; nw = "base + " + dec(4 * n) + "u"; }
        else { start = "base - " + dec(4 * n - (i.p ? 0 : 4)) + "u"; nw = "base - " + dec(4 * n) + "u"; }
        Lines out{"{ uint32_t base = c->r[" + dec(rn) + "]; uint32_t p = " + start + ";"};
        if (i.kind == K_STM) {
            for (int r : regs) {
                std::string v = r == 15 ? hx(a + 12) + "u" : "c->r[" + dec(r) + "]";
                out.push_back("  ST32(p, " + v + "); p += 4;");
            }
            if (i.wb) out.push_back("  c->r[" + dec(rn) + "] = " + nw + ";");
            out.push_back("}");
            return out;
        }
        bool rn_loaded = false, has_pc = false;
        for (int r : regs) { if (r != 15 && r == rn) rn_loaded = true; if (r == 15) has_pc = true; }
        for (int r : regs) {
            if (r == rn && i.wb) out.push_back("  (void)LD32(p); p += 4;");
            else if (r == 15) out.push_back("  uint32_t pc = LD32(p); p += 4;");
            else out.push_back("  c->r[" + dec(r) + "] = LD32(p); p += 4;");
        }
        if (i.wb && !rn_loaded) out.push_back("  c->r[" + dec(rn) + "] = " + nw + ";");
        if (has_pc) {
            out.push_back("  c->r[15] = pc; }");
            if (rn == 13 && i.wb && i.u && !i.p && !prev_is_mov_lr_pc(f, a)) { out.push_back("return;"); return out; }
            Lines s = pc_write(f, i, "c->r[15]");
            out.insert(out.end(), s.begin(), s.end());
            return out;
        }
        out.push_back("}");
        return out;
    }

    Lines emit_vldst(const Insn& i) const {
        int64_t a = i.addr;
        Kind k = i.kind;
        if (k == K_VLDR || k == K_VSTR) {
            std::string base = i.rn == 15 ? hx((a + pc_off) & ~3LL) + "u" : "c->r[" + dec(i.rn) + "]";
            std::string ea = "(" + base + " " + (i.u ? "+" : "-") + " " + hx(i.imm) + "u)";
            if (i.dbl) {
                if (k == K_VLDR) return {"{ uint32_t ea = " + ea + "; c->f.sw[" + dec(2 * i.vd) + "] = LD32(ea); c->f.sw[" + dec(2 * i.vd + 1) + "] = LD32(ea + 4); }"};
                return {"{ uint32_t ea = " + ea + "; ST32(ea, c->f.sw[" + dec(2 * i.vd) + "]); ST32(ea + 4, c->f.sw[" + dec(2 * i.vd + 1) + "]); }"};
            }
            if (k == K_VLDR) return {"c->f.sw[" + dec(i.vd) + "] = LD32(" + ea + ");"};
            return {"ST32(" + ea + ", c->f.sw[" + dec(i.vd) + "]);"};
        }
        int words = i.words;
        int first = i.dbl ? i.vd * 2 : i.vd;
        int nwords = i.dbl ? i.count * 2 : i.count;
        Lines out{"{ uint32_t base = c->r[" + dec(i.rn) + "];"};
        std::string nw;
        if (i.u) { out.push_back("  uint32_t p = base;"); nw = "base + " + dec(4 * words) + "u"; }
        else { out.push_back("  uint32_t p = base - " + dec(4 * words) + "u;"); nw = "base - " + dec(4 * words) + "u"; }
        for (int w = 0; w < nwords; ++w) {
            if (k == K_VLDM) out.push_back("  c->f.sw[" + dec(first + w) + "] = LD32(p); p += 4;");
            else out.push_back("  ST32(p, c->f.sw[" + dec(first + w) + "]); p += 4;");
        }
        if (i.wb) out.push_back("  c->r[" + dec(i.rn) + "] = " + nw + ";");
        out.push_back("}");
        return out;
    }

    Lines emit_vfp3(const Insn& i) const {
        std::string t = i.dbl ? "d" : "s";
        std::string D = "c->f." + t + "[" + dec(i.d) + "]", N = "c->f." + t + "[" + dec(i.n) + "]", Mm = "c->f." + t + "[" + dec(i.m) + "]";
        const std::string& op = i.vop;
        std::string e;
        if (op == "vmla") e = D + " + " + N + " * " + Mm;
        else if (op == "vmls") e = D + " - " + N + " * " + Mm;
        else if (op == "vnmls") e = "-" + D + " + " + N + " * " + Mm;
        else if (op == "vnmla") e = "-" + D + " - " + N + " * " + Mm;
        else if (op == "vmul") e = N + " * " + Mm;
        else if (op == "vnmul") e = "-(" + N + " * " + Mm + ")";
        else if (op == "vadd") e = N + " + " + Mm;
        else if (op == "vsub") e = N + " - " + Mm;
        else e = N + " / " + Mm;
        return {D + " = " + e + ";"};
    }

    Lines emit_vfp2(const Insn& i) {
        const std::string& op = i.vop;
        std::string t = i.dbl ? "d" : "s";
        if (op == "vmovi") {
            char v[40];
            if (i.dbl) snprintf(v, sizeof v, "0x%llxull", (unsigned long long)i.imm);
            else snprintf(v, sizeof v, "0x%xu", (unsigned)(uint32_t)i.imm);
            return {std::string("c->f.") + (i.dbl ? "dw[" : "sw[") + dec(i.d) + "] = " + v + ";"};
        }
        if (op == "vcvt_prec") {
            if (i.dbl) return {"c->f.s[" + dec(i.d) + "] = (float)c->f.d[" + dec(i.m) + "];"};
            return {"c->f.d[" + dec(i.d) + "] = (double)c->f.s[" + dec(i.m) + "];"};
        }
        if (op == "vcvtb_f32_f16") return {"c->f.s[" + dec(i.d) + "] = h2f(c->f.sw[" + dec(i.m) + "] & 0xffffu);"};
        if (op == "vcvtt_f32_f16") return {"c->f.s[" + dec(i.d) + "] = h2f(c->f.sw[" + dec(i.m) + "] >> 16);"};
        if (op == "vcvtb_f16_f32") return {"c->f.sw[" + dec(i.d) + "] = (c->f.sw[" + dec(i.d) + "] & 0xffff0000u) | f2h(c->f.s[" + dec(i.m) + "]);"};
        if (op == "vcvtt_f16_f32") return {"c->f.sw[" + dec(i.d) + "] = (c->f.sw[" + dec(i.d) + "] & 0xffffu) | (f2h(c->f.s[" + dec(i.m) + "]) << 16);"};
        if (op == "vcvt_from_u") return {"c->f." + t + "[" + dec(i.d) + "] = c->f.sw[" + dec(i.m) + "];"};
        if (op == "vcvt_from_s") return {"c->f." + t + "[" + dec(i.d) + "] = (int32_t)c->f.sw[" + dec(i.m) + "];"};
        if (op.rfind("vcvt_to", 0) == 0) {
            std::string src = "c->f." + t + "[" + dec(i.m) + "]";
            std::string fn = op == "vcvt_to_u" ? "f2u_round" : op == "vcvt_to_uz" ? "f2u_trunc" : op == "vcvt_to_s" ? "f2s_round" : "f2s_trunc";
            return {"c->f.sw[" + dec(i.d) + "] = " + fn + "((double)" + src + ");"};
        }
        std::string D = "c->f." + t + "[" + dec(i.d) + "]", Mm = "c->f." + t + "[" + dec(i.m) + "]";
        if (op == "vmov") return {i.dbl ? "c->f.dw[" + dec(i.d) + "] = c->f.dw[" + dec(i.m) + "];" : D + " = " + Mm + ";"};
        if (op == "vabs") return {D + " = " + (i.dbl ? "fabs" : "fabsf") + "(" + Mm + ");"};
        if (op == "vneg") return {D + " = -" + Mm + ";"};
        if (op == "vsqrt") return {D + " = " + (i.dbl ? "sqrt" : "sqrtf") + "(" + Mm + ");"};
        if (op == "vcmp" || op == "vcmpe") return {"FCMP(c, (double)" + D + ", (double)" + Mm + ");"};
        if (op == "vcmpz" || op == "vcmpez") return {"FCMP(c, (double)" + D + ", 0.0);"};
        problems[op]++;
        return {"trap(c, " + hx(i.addr) + "u);"};
    }

    // ---- output
    std::vector<std::pair<uint32_t, std::string>> extrels() const {
        std::vector<std::pair<uint32_t, std::string>> out;
        const uint32_t* d = m.dysymtab;
        if (!m.has_dysymtab) return out;
        for (uint32_t k = 0; k < d[15]; ++k) {
            uint32_t a = rd32(m.data, d[14] + 8 * (size_t)k), info = rd32(m.data, d[14] + 8 * (size_t)k + 4);
            out.push_back({a, m.symbols.at(info & 0xffffff).name});
        }
        return out;
    }

    std::vector<std::string> import_names() const {
        std::set<std::string> s;
        for (auto& [a, n] : stubs) s.insert(n);
        for (auto& [a, ii] : imports) s.insert(ii.name);
        for (auto& [a, n] : extrels()) s.insert(n);
        std::vector<std::string> out;
        for (auto& n : s) if (!own.count(n)) out.push_back(n);
        // Python sorts str (code points); for Latin-1 names that's byte order, which std::set already has
        return out;
    }

    static void write_file(const std::string& path, const std::string& text) {
        std::ofstream o(path, std::ios::binary);
        if (!o) throw std::runtime_error("can't write " + path);
        o << text;
        if (!o) throw std::runtime_error("can't write " + path);
    }

    uint64_t write(const std::string& outdir, const std::function<void(const char*, uint64_t, uint64_t)>& progress) {
        mkdir(outdir.c_str(), 0755);
        std::vector<Function*> fs;
        for (auto& [e, f] : functions) fs.push_back(&f);
        auto names = import_names();
        for (size_t k = 0; k < names.size(); ++k) imp_index[names[k]] = k;
        {
            std::string h = "#pragma once\n#include \"cpu.h\"\nextern GuestFn ppn_imp[];\n";
            for (size_t k = 0; k < names.size(); ++k) h += "#define IMP_" + cname(names[k]) + " (ppn_imp[" + dec(k) + "])\n";
            for (auto* f : fs) h += "void F_" + hxn(f->entry) + "(CPU *c);\n";
            write_file(outdir + "/game.h", h);
        }
        uint64_t files = 0;
        for (size_t k = 0; k < fs.size(); k += FUNCS_PER_FILE) {
            Lines out{"#include \"game.h\"", ""};
            for (size_t j = k; j < std::min(fs.size(), k + FUNCS_PER_FILE); ++j) {
                load(*fs[j]);
                emit_function(*fs[j], out);
                fs[j]->insns.clear();
            }
            std::string text;
            for (size_t j = 0; j < out.size(); ++j) { if (j) text += '\n'; text += out[j]; }
            char name[32];
            snprintf(name, sizeof name, "/game_%03llu.c", (unsigned long long)files);
            write_file(outdir + name, text);
            files++;
            if (progress) progress("writing", std::min(fs.size(), k + FUNCS_PER_FILE), fs.size());
        }
        std::string t = "#include \"game.h\"\nvoid missing_import(CPU *c, const char *name);\n\n";
        // the function table, plus aliases for stubs of symbols the game defines itself (weak definitions
        // bound back to the image): a jump or function pointer to such a stub goes to the game's own code
        std::vector<std::tuple<uint32_t, uint32_t, std::string>> table;   // address, function, name
        for (auto* f : fs) table.emplace_back(f->entry, f->entry, f->name);
        for (auto& [addr, ii] : imports) {
            if (!ii.stub) continue;
            auto o = own.find(ii.name);
            if (o == own.end()) continue;
            auto fn = functions.find(o->second & ~1u);
            if (fn == functions.end() || functions.count(addr)) continue;
            table.emplace_back(addr, fn->first, ii.name);
        }
        std::sort(table.begin(), table.end(), [](const auto& a, const auto& b) { return std::get<0>(a) < std::get<0>(b); });
        t += "static const FuncEntry functions[] = {\n";
        for (auto& [a, fn, nm] : table) t += "  {" + hx(a) + "u, F_" + hxn(fn) + "},\n";
        t += "};\nstatic const char *const function_names[] = {\n";
        for (auto& [a, fn, nm] : table) t += "  \"" + utf8(nm) + "\",\n";
        t += "};\nstatic const char *const imp_names[] = {\n";
        for (auto& n : names) t += "  \"" + utf8(n) + "\",\n";
        t += "};\n";
        for (size_t k = 0; k < names.size(); ++k) t += "static void miss_" + dec(k) + "(CPU *c) { missing_import(c, \"" + utf8(names[k]) + "\"); }\n";
        t += "GuestFn ppn_imp[] = {";
        for (size_t k = 0; k < names.size(); ++k) { if (k) t += ", "; t += "miss_" + dec(k); }
        t += "};\n";
        t += "static const ImportSlot imports[] = {\n";
        for (auto& [addr, ii] : imports) {
            if (own.count(ii.name)) continue;
            t += "  {" + hx(addr) + "u, " + dec(ii.stub ? 1 : 0) + ", \"" + utf8(ii.name) + "\"},\n";
        }
        t += "};\n";
        write_image(t);
        const Symbol* main_sym = nullptr;
        for (auto& s : m.symbols) if (s.name == "_main") { main_sym = &s; break; }
        Symbol lc_main_sym{"_main", m.lc_main ? *m.lc_main & ~1u : 0, 0, 0, 0};
        if (!main_sym && m.lc_main) main_sym = &lc_main_sym;
        if (!main_sym) throw std::runtime_error("the game has no _main");
        t += "\nconst GameTables ppn_game = {\n  PPN_ABI,\n  functions, sizeof functions / sizeof *functions, function_names,\n"
             "  imports, sizeof imports / sizeof *imports,\n  segments, sizeof segments / sizeof *segments,\n"
             "  extrels, sizeof extrels / sizeof *extrels,\n  sections, sizeof sections / sizeof *sections,\n  " +
             hx(main_sym->val) + "u,\n  ppn_imp, imp_names, sizeof imp_names / sizeof *imp_names,\n  own, sizeof own / sizeof *own - 1,\n};\n";
        write_file(outdir + "/tables.c", t);
        return files;
    }

    void write_image(std::string& t) const {
        t += "static const ImageSegment segments[] = {\n";
        for (auto& s : m.segments) {
            if (s.name == "__PAGEZERO" || s.name == "__LINKEDIT") continue;
            t += "  {\"" + s.name + "\", " + hx(s.va) + "u, " + hx(s.vs) + "u, " + hx(s.fo) + "u, " + hx(s.fs) + "u},\n";
        }
        t += "};\n";
        t += "static const ImportRef extrels[] = {\n";
        auto ex = extrels();
        for (auto& [a, name] : ex) if (!own.count(name)) t += "  {" + hx(a) + "u, \"" + utf8(name) + "\"},\n";
        t += "};\nstatic const OwnBinding own[] = {\n";
        for (auto& [addr, ii] : imports)
            if (!ii.stub && own.count(ii.name)) t += "  {" + hx(addr) + "u, " + hx(own.at(ii.name)) + "u, 0},\n";
        for (auto& [a, name] : ex)
            if (own.count(name)) t += "  {" + hx(a) + "u, " + hx(own.at(name)) + "u, 1},\n";
        t += "  {0, 0, 0}\n};\nstatic const ImageSection sections[] = {\n";
        for (auto& sec : m.all_sections) t += "  {\"" + sec.seg + "\", \"" + sec.name + "\", " + hx(sec.addr) + "u, " + hx(sec.size) + "u},\n";
        t += "};\n";
    }
};

// ---- PS Vita: what the runtime needs beyond the iPhone tables (vita/runtime/vita_abi.h)
void write_vita_tables(const MachO& m, const std::string& outdir) {
    std::string t = "#include \"vita_abi.h\"\n\nstatic const VitaVarSlot vars[] = {\n";
    for (auto& v : m.vita_vars) t += "  {\"" + v.name + "\", " + hx(v.addr) + "u},\n";
    t += "  {0, 0}\n};\nstatic const VitaExportSlot exports[] = {\n";
    for (auto& e : m.vita_exports) t += "  {" + hx(e.nid) + "u, " + hx(e.value) + "u, " + dec(e.func ? 1 : 0) + "},\n";
    t += "  {0, 0, 0}\n};\nconst VitaModule vita_module = {\n  VITA_ABI, \"" + m.vita_module_name + "\",\n  vars, " +
         dec(m.vita_vars.size()) + ", exports, " + dec(m.vita_exports.size()) + ",\n  " + hx(m.vita_tls[0]) + "u, " +
         hx(m.vita_tls[1]) + "u, " + hx(m.vita_tls[2]) + "u,\n};\n";
    std::ofstream o(outdir + "/vita.c", std::ios::binary);
    o << t;
    if (!o) throw std::runtime_error("can't write " + outdir + "/vita.c");
}

} // namespace

bool recompile(const std::string& exe, const std::string& out_dir, RecompResult& res, std::string& err,
               const std::function<void(const char*, uint64_t, uint64_t)>& progress) {
    try {
        std::ifstream in(exe, std::ios::binary);
        if (!in) { err = "can't open " + exe; return false; }
        std::stringstream ss;
        ss << in.rdbuf();
        Recompiler r(ss.str());
        r.discover(progress);
        res.files = r.write(out_dir, progress);
        res.functions = r.functions.size();
        res.instructions = 0;
        for (auto& [e, f] : r.functions) res.instructions += f.addrs.size();
        res.problems = r.problems;
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

bool recompile_vita(const std::string& elf, const std::string& out_dir, RecompResult& res, std::string& err,
                    const std::function<void(const char*, uint64_t, uint64_t)>& progress) {
    try {
        std::ifstream in(elf, std::ios::binary);
        if (!in) { err = "can't open " + elf; return false; }
        std::stringstream ss;
        ss << in.rdbuf();
        Recompiler r(MachO(VitaTag{}, ss.str()));
        r.discover(progress);
        res.files = r.write(out_dir, progress);
        write_vita_tables(r.m, out_dir);
        res.functions = r.functions.size();
        res.instructions = 0;
        for (auto& [e, f] : r.functions) res.instructions += f.addrs.size();
        res.problems = r.problems;
        res.vita_var_refs = r.m.vita_var_refs;
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

} // namespace kiln::ios
