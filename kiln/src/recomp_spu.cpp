// PocketKiln - SPU programs to C. A PS3 game carries its SPU programs inside the EBOOT as SPU ELF files (e_machine 23);
// each executable section of each one becomes C functions (spu_rec.h has the instructions) and an entry in
// spu_table.c, which the runtime uses when that section's bytes are what's in an SPU's local store.
//
// SPURS job binaries are found by their header, and a game's config can name more code (spu_images: what runs from
// where, as the runtime's log reports it).
//
// Every word of a section is translated in order (data words too: they're simply never reached). Branch targets,
// return points, constants that look like code addresses and every place the interpreter hands back to get labels;
// anything else is only entered by falling through. Channels, stop, halts and interrupt changes go back to the
// interpreter for one instruction.
// SPDX-License-Identifier: MIT
#include "kiln/recomp_spu.h"

#include <algorithm>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

namespace kiln {
namespace {

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
int32_t sx(uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }

constexpr uint32_t LS = 0x40000;
constexpr uint32_t CHUNK_MIN = 0x1000, CHUNK_MAX = 0x3000;   // bytes of code per C function (up to 3072 instructions): keeps the phone's compiler quick

struct Section {
    uint32_t lo = 0, hi = 0;
    std::vector<uint8_t> bytes;
    std::vector<uint32_t> roots;   // where its code is entered (from them, what's code is found: the rest is data)
    uint32_t ea = 0;               // where it is in the EBOOT (jobs)
};

// executable sections of the SPU ELF at p (n bytes), adjacent ones joined
std::vector<Section> spu_sections(const uint8_t* p, size_t n) {
    std::vector<Section> out;
    if (n < 52 || memcmp(p, "\x7f" "ELF\x01\x02", 6) || be16(p + 18) != 23) return out;
    uint32_t shoff = be32(p + 32);
    uint16_t shentsize = be16(p + 46), shnum = be16(p + 48);
    std::vector<std::pair<uint32_t, uint32_t>> ranges;   // (addr, file offset) runs
    if (shoff && shnum && shentsize >= 40 && shoff + (size_t)shnum * shentsize <= n) {
        for (int k = 0; k < shnum; ++k) {
            const uint8_t* s = p + shoff + k * shentsize;
            uint32_t type = be32(s + 4), flags = be32(s + 8), addr = be32(s + 12), off = be32(s + 16), size = be32(s + 20);
            if (type != 1 || !(flags & 4) || size <= 16 || off + (size_t)size > n || addr + (uint64_t)size > LS) continue;
            Section sec;
            sec.lo = addr & ~3u;
            sec.hi = (addr + size + 3) & ~3u;
            sec.bytes.assign(p + off - (addr - sec.lo), p + off - (addr - sec.lo) + (sec.hi - sec.lo));
            sec.roots.push_back(sec.lo);
            if (!out.empty() && out.back().hi == sec.lo) {
                out.back().hi = sec.hi;
                out.back().bytes.insert(out.back().bytes.end(), sec.bytes.begin(), sec.bytes.end());
                out.back().roots.push_back(sec.lo);
            } else {
                out.push_back(std::move(sec));
            }
        }
    }
    if (out.empty()) {   // no section headers: the executable segments
        uint32_t phoff = be32(p + 28);
        uint16_t phentsize = be16(p + 42), phnum = be16(p + 44);
        for (int k = 0; k < phnum && phoff + (size_t)(k + 1) * phentsize <= n; ++k) {
            const uint8_t* h = p + phoff + k * phentsize;
            uint32_t type = be32(h), off = be32(h + 4), va = be32(h + 8), fsz = be32(h + 16), fl = be32(h + 24);
            if (type != 1 || !(fl & 1) || !fsz || off + (size_t)fsz > n || va + (uint64_t)fsz > LS || (va & 3)) continue;
            Section sec;
            sec.lo = va;
            sec.hi = va + (fsz & ~3u);
            sec.bytes.assign(p + off, p + off + (sec.hi - sec.lo));
            sec.roots.push_back(sec.lo);
            out.push_back(std::move(sec));
        }
    }
    uint32_t entry = be32(p + 24);
    for (auto& s : out) if (entry >= s.lo && entry < s.hi) s.roots.push_back(entry);
    return out;
}

struct Gen {
    const Section& sec;
    int id;
    RecompSpuStats& st;
    std::set<uint32_t> labels;    // where the C needs one
    std::set<uint32_t> entries;   // those of them code comes to from outside, or through a register
    std::set<uint32_t> seeds;     // where find_code found a function or a case that no branch leads to
    std::vector<uint32_t> cuts;   // where each C function's code begins, and the end

    Gen(const Section& s, int i, RecompSpuStats& stats) : sec(s), id(i), st(stats) {}
    uint32_t word(uint32_t a) const { return be32(&sec.bytes[a - sec.lo]); }
    bool inside(uint32_t a) const { return a >= sec.lo && a < sec.hi; }
    uint32_t chunk_of(uint32_t a) const { return cuts.empty() ? 0 : (uint32_t)(std::upper_bound(cuts.begin(), cuts.end() - 1, a) - cuts.begin()) - 1; }
    // The code cut into C functions where the fewest branches cross (between the program's own functions, as a rule):
    // a loop across a cut would go through memory for every register, every time round.
    void cut() {
        size_t n = (sec.hi - sec.lo) / 4;
        std::vector<int> d(n + 1, 0);
        for (uint32_t a = sec.lo; a < sec.hi; a += 4) {
            if (!code[(a - sec.lo) / 4]) continue;
            uint32_t w = word(a), op9 = w >> 23;
            if (op9 != 0x064 && op9 != 0x042 && op9 != 0x040 && op9 != 0x046 && op9 != 0x044) continue;
            uint32_t t = (a + (sx((w >> 7) & 0xFFFF, 16) << 2)) & (LS - 4);
            if (!inside(t)) continue;
            uint32_t x = std::min(a, t), y = std::max(a, t);
            d[(x - sec.lo) / 4 + 1] += t < a ? 4 : 1;   // (a loop counts for more)
            d[(y - sec.lo) / 4 + 1 > n ? n : (y - sec.lo) / 4 + 1] -= t < a ? 4 : 1;
        }
        std::vector<int> cross(n + 1, 0);   // branches over the place before word i
        for (size_t i = 1; i <= n; ++i) cross[i] = cross[i - 1] + d[i];
        std::vector<uint32_t> c{sec.lo};
        while (sec.hi - c.back() > CHUNK_MAX) {
            uint32_t best = c.back() + CHUNK_MAX;
            int cost = 1 << 30;
            for (uint32_t b = c.back() + CHUNK_MIN; b <= c.back() + CHUNK_MAX && b < sec.hi; b += 4) {
                uint32_t pw = word(b - 4), po = pw >> 21, p9 = pw >> 23;
                bool falls = code[(b - 4 - sec.lo) / 4] && !(po == 0x1A8 || p9 == 0x064 || p9 == 0x060);   // runs on into b
                int k = cross[(b - sec.lo) / 4] * 4 + (falls ? 3 : 0);
                if (k <= cost) { cost = k; best = b; }
            }
            c.push_back(best);
        }
        c.push_back(sec.hi);
        cuts = c;
    }
    std::string fname() const { return fmt("spu_s%d", id); }
    std::string cname(uint32_t k) const { return fmt("spu_s%d_%u", id, k); }

    // Which words are code: those reached from the roots by falling through and by direct branches, and from what
    // follows a return and starts as a function does (functions only called through pointers: a SPURS job's, whose
    // entry isn't known here). Only these are checked against local store, and only these are translated: what else
    // is in the section is data, which the program changes as it runs (a policy module keeps its variables among its
    // code), or code this didn't find, which the interpreter runs. (It used to be translated all the same, with only
    // the found lines checked: inFAMOUS loads another job over most of a job image's place, the few found lines
    // happened to hold the same bytes, and the translation of what was no longer there ran.)
    std::vector<uint8_t> code;   // per word
    // from a: instructions this knows, one after the other, as far as a return or a jump (data seldom reads that way)
    bool runs_as_code(uint32_t a) {
        for (uint32_t n = 0; n < 8192; ++n, a += 4) {
            if (!inside(a)) return false;
            uint32_t w = word(a), op9 = w >> 23, op11 = w >> 21;
            if (w == 0) return false;
            bool known = insn(a, w, chunk_of(a)) != back(a);
            // (what the interpreter does for the translated code: channels, stops, special registers)
            if (!known) known = op11 == 0x00D || op11 == 0x00F || op11 == 0x10D || op11 == 0x00C || op11 == 0x10C || op11 == 0x140 || op11 == 0x1AA ||
                                op11 == 0x002 || op11 == 0x003 || op11 == 0x001 || op11 == 0x201;
            if (!known) return false;
            if (op11 == 0x1A8 || op11 == 0x1AA || op9 == 0x064 || op9 == 0x060) {
                // (a return or a jump alone is code too, when it is one for certain)
                uint32_t t = (a + (uint32_t)(sx((w >> 7) & 0xFFFF, 16) << 2)) & (LS - 4);
                return n >= 1 || w == 0x35000000u || (op9 == 0x064 && inside(t) && code[(t - sec.lo) / 4]);
            }
        }
        return false;
    }
    void find_code() {
        code.assign((sec.hi - sec.lo) / 4, 0);
        std::vector<uint32_t> work(sec.roots.begin(), sec.roots.end());
        walk(work);
        for (bool more = true; more;) {
            more = false;
            for (uint32_t a = sec.lo; a < sec.hi; a += 4) {
                if (!code[(a - sec.lo) / 4]) continue;
                uint32_t w = word(a), op9 = w >> 23, op11 = w >> 21;
                // what follows a return or a jump (after any padding)
                if (op11 == 0x1A8 || op9 == 0x064 || op9 == 0x060) {
                    uint32_t b = a + 4;
                    for (int pad = 0; pad < 64 && inside(b) && (word(b) == 0x00200000u || word(b) == 0x40200000u || word(b) == 0); ++pad) b += 4;   // lnop, nop, zeros
                    if (inside(b) && !code[(b - sec.lo) / 4] && runs_as_code(b)) { seeds.insert(b); work.push_back(b); walk(work); more = true; }
                    // or a switch's table after its jump: offsets from the table to the cases that follow it
                    else if (inside(b) && !code[(b - sec.lo) / 4]) {
                        uint32_t end = sec.hi;
                        for (uint32_t t = b; t < end && t < b + 0x1000; t += 4) {
                            uint32_t off = word(t), to = b + off;
                            if (off == 0 || (off & 3) || off >= 0x10000 || !inside(to) || to <= t) break;
                            end = std::min(end, to);
                            if (!code[(to - sec.lo) / 4] && runs_as_code(to)) { seeds.insert(to); work.push_back(to); walk(work); more = true; }
                        }
                    }
                }
                // an address of the section's the code loads (a function called through a pointer)
                if ((w >> 25) == 0x21 || op9 == 0x081) {   // ila, il
                    uint32_t v = (w >> 25) == 0x21 ? (w >> 7) & 0x3FFFF : (w >> 7) & 0xFFFF;
                    if (inside(v) && !(v & 3) && !code[(v - sec.lo) / 4] && runs_as_code(v)) { seeds.insert(v); work.push_back(v); walk(work); more = true; }
                }
            }
            // a table of functions in the data: a word that is the address of something in the section that starts where
            // a function could (after a return, a jump, padding or data) and reads as code
            for (uint32_t a = sec.lo; a < sec.hi; a += 4) {
                if (code[(a - sec.lo) / 4]) continue;
                uint32_t v = word(a);
                if (!inside(v) || (v & 3) || v == sec.lo || code[(v - sec.lo) / 4]) continue;
                uint32_t pw = word(v - 4), pop9 = pw >> 23, pop11 = pw >> 21;
                bool start = !code[(v - 4 - sec.lo) / 4] || pop11 == 0x1A8 || pop9 == 0x064 || pop9 == 0x060 || pw == 0x00200000u || pw == 0x40200000u || pw == 0;
                if (start && runs_as_code(v)) { seeds.insert(v); work.push_back(v); walk(work); more = true; }
            }
            // what lies between two pieces of code and reads as code all the way: the cases of a switch, reached through
            // a table of offsets
            for (uint32_t a = sec.lo + 4; a < sec.hi; a += 4) {
                if (code[(a - sec.lo) / 4] || !code[(a - 4 - sec.lo) / 4]) continue;
                uint32_t e = a;
                bool all = true;
                for (; e < sec.hi && !code[(e - sec.lo) / 4]; e += 4) {
                    uint32_t w = word(e), op11 = w >> 21;
                    bool known = w != 0 && (insn(e, w, chunk_of(e)) != back(e) || op11 == 0x00D || op11 == 0x00F || op11 == 0x10D || op11 == 0x001 || op11 == 0x201);
                    if (!known) { all = false; break; }
                }
                if (all && e < sec.hi) {
                    for (uint32_t t = a; t < e; t += 4) if (!code[(t - sec.lo) / 4]) { seeds.insert(t); work.push_back(t); walk(work); }
                    more = true;
                }
            }
        }
    }
    void walk(std::vector<uint32_t>& work) {
        while (!work.empty()) {
            uint32_t a = work.back();
            work.pop_back();
            while (inside(a) && !(a & 3) && !code[(a - sec.lo) / 4]) {
                code[(a - sec.lo) / 4] = 1;
                uint32_t w = word(a), next = a + 4;
                uint32_t op9 = w >> 23, op11 = w >> 21;
                int32_t rel = sx((w >> 7) & 0xFFFF, 16) << 2;
                bool cont = true;
                switch (op9) {
                case 0x064: work.push_back((a + rel) & (LS - 4)); cont = false; break;   // br
                case 0x060: work.push_back(rel & (LS - 4)); cont = false; break;         // bra
                case 0x042: case 0x040: case 0x046: case 0x044: case 0x066: work.push_back((a + rel) & (LS - 4)); break;
                case 0x062: work.push_back(rel & (LS - 4)); break;
                }
                if (op11 == 0x1A8) cont = false;   // bi: a return or a computed jump (where to isn't known here)
                if (op11 == 0x1AA) cont = false;   // iret
                if (!cont) break;
                a = next;
            }
        }
    }
    // the code's 16-byte lines (from lo rounded down), a bit each
    std::vector<uint8_t> line_map() const {
        uint32_t base = sec.lo & ~15u;
        std::vector<uint8_t> m((sec.hi - base + 127) / 128, 0);
        for (size_t i = 0; i < code.size(); ++i)
            if (code[i]) { uint32_t l = (sec.lo + 4 * (uint32_t)i - base) >> 4; m[l >> 3] |= (uint8_t)(1 << (l & 7)); }
        return m;
    }

    // Where code is come to other than by falling into it or by a branch this can follow. What's in a register then has
    // to be in memory, so the fewer of these, the better the C compiler does: a loop with none inside it keeps its
    // values in the host's registers. A jump through a register to somewhere that isn't one of these is run by the
    // interpreter as far as the next that is.
    void find_labels() {
        cut();
        for (uint32_t a : cuts) if (a < sec.hi) enter(a);
        for (uint32_t a : sec.roots) enter(a);
        for (uint32_t a : seeds) enter(a);
        // addresses in the section's data (tables of cases, and of loops' heads)
        for (uint32_t a = (sec.lo + 3) & ~3u; a + 4 <= sec.hi; a += 4) if (!code[(a - sec.lo) / 4] && word(a) > 0x400) enter(word(a));
        uint32_t last_ilhu_rt = 999, last_ilhu = 0;
        // Code that can go anywhere works its addresses out from where it is (a call to the next instruction, and adding to
        // what that gives): the values registers have, as far as reading straight through tells, to see what comes out.
        struct Known { bool is = false, addr = false; uint32_t v = 0; } known[128];
        for (uint32_t a = sec.lo; a < sec.hi; a += 4) {
            if (!code[(a - sec.lo) / 4]) continue;
            uint32_t w = word(a), next = a + 4;
            {
                int t = w & 0x7F, x = (w >> 7) & 0x7F, y = (w >> 14) & 0x7F;
                uint32_t o9 = w >> 23, o8 = w >> 24, o11 = w >> 21;
                Known n;
                if ((w >> 28) >= 8) t = (w >> 21) & 0x7F;
                else if ((w >> 25) == 0x21) n = {true, true, (w >> 7) & 0x3FFFF};
                else if (o9 == 0x081) n = {true, false, (uint32_t)sx((w >> 7) & 0xFFFF, 16)};
                else if (o9 == 0x066 || o9 == 0x062) n = {true, true, next};
                else if (o8 == 0x1C && known[x].is) n = {true, known[x].addr, known[x].v + (uint32_t)sx((w >> 14) & 0x3FF, 10)};
                else if (o8 == 0x04 && known[x].is) n = {true, known[x].addr, known[x].v | (uint32_t)sx((w >> 14) & 0x3FF, 10)};
                else if (o11 == 0x0C0 && known[x].is && known[y].is) n = {true, known[x].addr || known[y].addr, known[x].v + known[y].v};
                else if (o11 == 0x040 && known[x].is && known[y].is) n = {true, known[x].addr || known[y].addr, known[y].v - known[x].v};
                bool writes = !(o8 == 0x24 || o9 == 0x041 || o9 == 0x047 || o11 == 0x144 || o11 == 0x10D || (w >> 25) == 0x08 || (w >> 25) == 0x09 || o9 == 0x064 ||
                                o9 == 0x060 || o9 == 0x042 || o9 == 0x040 || o9 == 0x046 || o9 == 0x044 || o11 == 0x1A8 || (o11 >= 0x128 && o11 <= 0x12B) || o11 == 0x001 || o11 == 0x201);
                if (writes) { known[t] = n; if (n.is && n.addr) enter(n.v); }
            }
            uint32_t op9 = w >> 23, op7 = w >> 25, op8 = w >> 24, op11 = w >> 21;
            uint32_t rel = (uint32_t)(sx((w >> 7) & 0xFFFF, 16) << 2);
            int rt = w & 0x7F;
            uint32_t t = (a + rel) & (LS - 4);
            switch (op9) {
            case 0x064: case 0x042: case 0x040: case 0x046: case 0x044:
                labels.insert(t);
                if (t <= a || (inside(t) && chunk_of(t) != chunk_of(a))) enter(t);   // a loop's head (where a long run is broken off), or another function's
                break;
            case 0x066: enter(t); enter(next); break;
            case 0x060: enter(rel & (LS - 4)); break;
            case 0x062: enter(rel & (LS - 4)); enter(next); break;
            case 0x081: enter((uint32_t)sx((w >> 7) & 0xFFFF, 16)); break;   // il
            case 0x082: last_ilhu_rt = (uint32_t)rt; last_ilhu = ((w >> 7) & 0xFFFF) << 16; break;
            case 0x0C1: if ((uint32_t)rt == last_ilhu_rt) enter(last_ilhu | ((w >> 7) & 0xFFFF)); break;
            }
            if (op7 == 0x21) enter((w >> 7) & 0x3FFFF);   // ila
            // a computed jump into the run of code just after it (Duff's device: a loop laid out flat, entered part of the way in)
            if (op11 == 0x1A8 && ((w >> 7) & 0x7F) != 0)
                for (uint32_t b = next, n = 0; n < 64 && inside(b) && code[(b - sec.lo) / 4]; b += 4, ++n) {
                    uint32_t x = word(b), x9 = x >> 23, x11 = x >> 21;
                    if (x9 == 0x064 || x9 == 0x060 || x9 == 0x066 || x9 == 0x062 || x11 == 0x1A8 || x11 == 0x1A9 || x11 == 0x1AB || x9 == 0x042 || x9 == 0x040 || x9 == 0x046 || x9 == 0x044) break;
                    enter(b);
                }
            // what comes after code that doesn't run on: a function of its own, which another section may call (a job
            // manager's services, reached through a table it makes)
            if (op11 == 0x1A8 || op9 == 0x064 || op9 == 0x060 || op11 == 0x000 || op11 == 0x140) {
                uint32_t b = next;
                while (inside(b) && (word(b) == 0x00200000u || word(b) == 0x40200000u || word(b) == 0x4020007Fu)) b += 4;
                enter(next); enter(b);
            }
            // hints: the target of a branch that comes, given ahead of it (what a loop closed through a register goes back to)
            if (op7 == 0x08) enter(rel & (LS - 4));
            if (op7 == 0x09) enter(t);
            // the return points of calls through registers; and after what the interpreter does (or a channel that waits)
            if (op11 == 0x1A9 || op11 == 0x1AB || op11 == 0x140 || op11 == 0x00D || op11 == 0x00F || op11 == 0x10D || op11 == 0x00C ||
                op11 == 0x000)
                enter(next);
        }
    }
    void enter(uint32_t a) { if (inside(a) && !(a & 3) && code[(a - sec.lo) / 4]) { labels.insert(a); entries.insert(a); } }

    // An address of the section as C: where it is now. D (each function's first line) is how far the section is from
    // where it was built for: 0, or (a SPURS job, position-independent, put wherever there was room) some multiple
    // of 16. Everything relative to pc moves with it: branch targets, return addresses, lqr / stqr. Absolute
    // addresses (bra, lqa, ila) don't, which is what the SPU does too.
    static std::string P(uint32_t a) { return fmt("((0x%05Xu+D)&0x3FFFCu)", a); }
    // a direct branch from a to t, inside chunk k; rel: relative to pc (it moves with the section). Only going back is
    // counted: going forward comes to an end by itself.
    std::string branch(uint32_t a, uint32_t t, uint32_t k, bool rel = true) const {
        if (!rel) return fmt("{s->pc=0x%05Xu;return;}", t);   // (an absolute target: wherever that is; the runtime finds it)
        bool back = t <= a;
        if (inside(t) && chunk_of(t) == k && labels.count(t)) return back ? fmt("{if(--s->budget<0){s->pc=%s;return;}goto L_%05X;}", P(t).c_str(), t) : fmt("goto L_%05X;", t);
        if (inside(t) && entries.count(t)) return back ? fmt("{s->pc=%s;if(--s->budget<0)return;SPU_TAIL(%s);}", P(t).c_str(), cname(chunk_of(t)).c_str())
                                                      : fmt("{s->pc=%s;SPU_TAIL(%s);}", P(t).c_str(), cname(chunk_of(t)).c_str());
        return fmt("{s->pc=%s;return;}", P(t).c_str());
    }
    std::string indirect(const char* target) const {
        return fmt("{j=(%s)&0x3FFFCu;if(--s->budget<0){s->pc=j;return;}goto J;}", target);
    }
    static std::string back(uint32_t a) { return fmt("{s->pc=%s;return;}", P(a).c_str()); }

    std::string insn(uint32_t a, uint32_t w, uint32_t k) {
        uint32_t next = (a + 4) & (LS - 4);
        int rt = w & 0x7F, ra = (w >> 7) & 0x7F, rb = (w >> 14) & 0x7F;
        uint32_t op4 = w >> 28, op7 = w >> 25, op8 = w >> 24, op9 = w >> 23, op10 = w >> 22, op11 = w >> 21;
        if (op4 >= 8) {
            static const char* rrr[16] = {0, 0, 0, 0, 0, 0, 0, 0, "selb", 0, 0, "shufb", "mpya", "fnms", "fma", "fms"};
            if (!rrr[op4]) return back(a);
            return fmt("spu_%s(s,%d,%d,%d,%d);", rrr[op4], (w >> 21) & 0x7F, ra, rb, w & 0x7F);
        }
        if (op7 == 0x21) return fmt("spu_ila(s,%d,0x%Xu);", rt, (w >> 7) & 0x3FFFF);
        if (op7 == 0x08 || op7 == 0x09) return "";
        {
            int32_t i10 = sx((w >> 14) & 0x3FF, 10);
            static const std::map<uint32_t, const char*> ri10 = {
                {0x1C, "ai"}, {0x1D, "ahi"}, {0x0C, "sfi"}, {0x0D, "sfhi"}, {0x14, "andi"}, {0x15, "andhi"}, {0x16, "andbi"},
                {0x04, "ori"}, {0x05, "orhi"}, {0x06, "orbi"}, {0x44, "xori"}, {0x45, "xorhi"}, {0x46, "xorbi"}, {0x74, "mpyi"},
                {0x75, "mpyui"}, {0x7C, "ceqi"}, {0x7D, "ceqhi"}, {0x7E, "ceqbi"}, {0x4C, "cgti"}, {0x4D, "cgthi"}, {0x4E, "cgtbi"},
                {0x5C, "clgti"}, {0x5D, "clgthi"}, {0x5E, "clgtbi"}};
            if (op8 == 0x34) return fmt("spu_ldq(s,VW(R(%d),0)+0x%Xu,%d);", ra, (uint32_t)i10 * 16u, rt);
            if (op8 == 0x24) return fmt("if(ST(VW(R(%d),0)+0x%Xu,%d))%s", ra, (uint32_t)i10 * 16u, rt, back(next).c_str());
            // halt if equal / greater: the interpreter reports it
            if (op8 == 0x7F) return fmt("if(VW(R(%d),0)==0x%Xu)%s", ra, (uint32_t)i10, back(a).c_str());
            if (op8 == 0x4F) return fmt("if((int32_t)VW(R(%d),0)>%d)%s", ra, i10, back(a).c_str());
            if (op8 == 0x5F) return fmt("if(VW(R(%d),0)>0x%Xu)%s", ra, (uint32_t)i10, back(a).c_str());
            auto it = ri10.find(op8);
            if (it != ri10.end()) return fmt("spu_%s(s,%d,%d,%d);", it->second, rt, ra, i10);
        }
        {
            uint32_t i16 = (w >> 7) & 0xFFFF;
            int32_t rel = sx(i16, 16) << 2;
            uint32_t pcrel = (a + rel) & (LS - 4), abs = rel & (LS - 4);
            switch (op9) {
            case 0x064: return branch(a, pcrel, k);
            case 0x060: return branch(a, abs, k, false);
            case 0x066: return fmt("spu_link(s,%d,%s);", rt, P(next).c_str()) + branch(a, pcrel, k);
            case 0x062: return fmt("spu_link(s,%d,%s);", rt, P(next).c_str()) + branch(a, abs, k, false);
            case 0x042: return fmt("if(VW(R(%d),0)!=0)", rt) + branch(a, pcrel, k);
            case 0x040: return fmt("if(VW(R(%d),0)==0)", rt) + branch(a, pcrel, k);
            case 0x046: return fmt("if(VH(R(%d),1)!=0)", rt) + branch(a, pcrel, k);
            case 0x044: return fmt("if(VH(R(%d),1)==0)", rt) + branch(a, pcrel, k);
            case 0x081: return fmt("spu_il(s,%d,%d);", rt, sx(i16, 16));
            case 0x083: return fmt("spu_ilh(s,%d,0x%Xu);", rt, i16);
            case 0x082: return fmt("spu_ilhu(s,%d,0x%Xu);", rt, i16);
            case 0x0C1: return fmt("spu_iohl(s,%d,0x%Xu);", rt, i16);
            case 0x065: return fmt("spu_fsmbi(s,%d,0x%Xu);", rt, i16);
            case 0x061: return fmt("spu_ldq(s,0x%05Xu,%d);", rel & (LS - 16), rt);
            case 0x067: return fmt("spu_ldq(s,0x%05Xu+D,%d);", (a + rel) & (LS - 16), rt);
            case 0x041: return fmt("if(ST(0x%05Xu,%d))%s", rel & (LS - 16), rt, back(next).c_str());
            case 0x047: return fmt("if(ST(0x%05Xu+D,%d))%s", (a + rel) & (LS - 16), rt, back(next).c_str());
            }
        }
        {
            uint32_t i8 = (w >> 14) & 0xFF;
            static const char* ri8[4] = {"cflts", "cfltu", "csflt", "cuflt"};
            if (op10 >= 0x1D8 && op10 <= 0x1DB) return fmt("spu_%s(s,%d,%d,%u);", ri8[op10 - 0x1D8], rt, ra, i8);
        }
        int32_t i7 = sx((w >> 14) & 0x7F, 7);
        static const std::map<uint32_t, const char*> rr = {
            {0x0C0, "a"}, {0x0C8, "ah"}, {0x040, "sf"}, {0x048, "sfh"}, {0x0C2, "cg"}, {0x042, "bg"}, {0x340, "addx"}, {0x341, "sfx"},
            {0x342, "cgx"}, {0x343, "bgx"}, {0x3C4, "mpy"}, {0x3CC, "mpyu"}, {0x3C5, "mpyh"}, {0x3C6, "mpyhh"}, {0x3CE, "mpyhhu"},
            {0x3C7, "mpys"}, {0x346, "mpyhha"}, {0x34E, "mpyhhau"}, {0x0C1, "and_"}, {0x2C1, "andc"}, {0x041, "or_"}, {0x2C9, "orc"},
            {0x241, "xor_"}, {0x0C9, "nand"}, {0x049, "nor"}, {0x249, "eqv"}, {0x0D3, "avgb"}, {0x053, "absdb"}, {0x253, "sumb"},
            {0x3C0, "ceq"}, {0x3C8, "ceqh"}, {0x3D0, "ceqb"}, {0x240, "cgt"}, {0x248, "cgth"}, {0x250, "cgtb"}, {0x2C0, "clgt"},
            {0x2C8, "clgth"}, {0x2D0, "clgtb"}, {0x05B, "shl"}, {0x05F, "shlh"}, {0x058, "rot"}, {0x05C, "roth"}, {0x059, "rotm"},
            {0x05D, "rothm"}, {0x05A, "rotma"}, {0x05E, "rotmah"}, {0x2C4, "fa"}, {0x2C5, "fs"}, {0x2C6, "fm"}, {0x3C2, "fceq"},
            {0x2C2, "fcgt"}, {0x3CA, "fcmeq"}, {0x2CA, "fcmgt"}, {0x3D4, "fi"}, {0x2CC, "dfa"}, {0x2CD, "dfs"}, {0x2CE, "dfm"},
            {0x35C, "dfma"}, {0x35D, "dfms"}, {0x35E, "dfnms"}, {0x35F, "dfnma"}};
        static const std::map<uint32_t, const char*> r1 = {
            {0x1F0, "orx"}, {0x2A5, "clz_"}, {0x2B4, "cntb"}, {0x2B6, "xsbh"}, {0x2AE, "xshw"}, {0x2A6, "xswd"}, {0x1B0, "gb"},
            {0x1B1, "gbh"}, {0x1B2, "gbb"}, {0x1B4, "fsm"}, {0x1B5, "fsmh"}, {0x1B6, "fsmb"}, {0x1B8, "frest"}, {0x1B9, "frsqest"},
            {0x3B8, "fesd"}, {0x3B9, "frds"}};
        static const std::map<uint32_t, const char*> ri7 = {
            {0x07B, "shli"}, {0x07F, "shlhi"}, {0x078, "roti"}, {0x07C, "rothi"}, {0x079, "rotmi"}, {0x07D, "rothmi"},
            {0x07A, "rotmai"}, {0x07E, "rotmahi"}};
        if (auto it = rr.find(op11); it != rr.end()) return fmt("spu_%s(s,%d,%d,%d);", it->second, rt, ra, rb);
        if (auto it = r1.find(op11); it != r1.end()) return fmt("spu_%s(s,%d,%d);", it->second, rt, ra);
        if (auto it = ri7.find(op11); it != ri7.end()) return fmt("spu_%s(s,%d,%d,%d);", it->second, rt, ra, i7);
        std::string vb = fmt("VW(R(%d),0)", rb);
        uint32_t ui7 = (uint32_t)i7;
        // interrupt enable / disable on an indirect branch (taken or not, as the interpreter does)
        std::string fl = (w & 0xC0000) ? fmt("spu_ints(s,0x%Xu);", w & 0xC0000) : "";
        switch (op11) {
        case 0x001: case 0x201: case 0x002: case 0x003: case 0x1AC: case 0x10C: case 0x3BA: return "";
        // channels: the SPU's own (the MFC, events) here, the host's (mailboxes, signals) and waits by the interpreter
        case 0x00D: return fmt("{uint32_t v_;if(!s->rdch(s,%d,&v_)){s->pc=%s;return;}spu_w0(s,%d,v_);}", ra, P(a).c_str(), rt);
        case 0x00F: return fmt("{uint32_t v_;if(!s->rchcnt(s,%d,&v_)){s->pc=%s;return;}spu_w0(s,%d,v_);}", ra, P(a).c_str(), rt);
        case 0x10D: return fmt("{int r_=s->wrch(s,L,%d,VW(R(%d),0));if(r_!=1){s->pc=r_?%s:%s;return;}}", ra, rt, P(next).c_str(), P(a).c_str());
        case 0x398: return fmt("spu_w0(s,%d,0);", rt);
        case 0x3D8: return fmt("if(VW(R(%d),0)==VW(R(%d),0))%s", ra, rb, back(a).c_str());
        case 0x258: return fmt("if((int32_t)VW(R(%d),0)>(int32_t)VW(R(%d),0))%s", ra, rb, back(a).c_str());
        case 0x2D8: return fmt("if(VW(R(%d),0)>VW(R(%d),0))%s", ra, rb, back(a).c_str());
        case 0x1A8: return fl + indirect(fmt("VW(R(%d),0)", ra).c_str());
        case 0x1A9: case 0x1AB:
            return fmt("{uint32_t t_=VW(R(%d),0);spu_link(s,%d,%s);", ra, rt, P(next).c_str()) + fl + indirect("t_") + "}";
        case 0x128: return fl + fmt("if(VW(R(%d),0)==0){", rt) + indirect(fmt("VW(R(%d),0)", ra).c_str()) + "}";
        case 0x129: return fl + fmt("if(VW(R(%d),0)!=0){", rt) + indirect(fmt("VW(R(%d),0)", ra).c_str()) + "}";
        case 0x12A: return fl + fmt("if(VH(R(%d),1)==0){", rt) + indirect(fmt("VW(R(%d),0)", ra).c_str()) + "}";
        case 0x12B: return fl + fmt("if(VH(R(%d),1)!=0){", rt) + indirect(fmt("VW(R(%d),0)", ra).c_str()) + "}";
        case 0x1C4: return fmt("spu_ldq(s,VW(R(%d),0)+VW(R(%d),0),%d);", ra, rb, rt);
        case 0x144: return fmt("if(ST(VW(R(%d),0)+VW(R(%d),0),%d))%s", ra, rb, rt, back(next).c_str());
        case 0x1F4: case 0x1F5: case 0x1F6: case 0x1F7: return fmt("spu_ctrl(s,%d,VW(R(%d),0)+0x%Xu,%d);", rt, ra, ui7, 1 << (op11 - 0x1F4));
        case 0x1D4: case 0x1D5: case 0x1D6: case 0x1D7: return fmt("spu_ctrl(s,%d,VW(R(%d),0)+VW(R(%d),0),%d);", rt, ra, rb, 1 << (op11 - 0x1D4));
        case 0x1DB: return fmt("spu_qshl_bits(s,%d,%d,%s);", rt, ra, vb.c_str());
        case 0x1FB: return fmt("spu_qshl_bits(s,%d,%d,0x%Xu);", rt, ra, ui7);
        case 0x1DF: return fmt("spu_qshl_bytes(s,%d,%d,%s);", rt, ra, vb.c_str());
        case 0x1FF: return fmt("spu_qshl_bytes(s,%d,%d,0x%Xu);", rt, ra, ui7);
        case 0x1CF: return fmt("spu_qshl_bytes(s,%d,%d,%s>>3);", rt, ra, vb.c_str());
        case 0x1D8: return fmt("spu_qrot_bits(s,%d,%d,%s);", rt, ra, vb.c_str());
        case 0x1F8: return fmt("spu_qrot_bits(s,%d,%d,0x%Xu);", rt, ra, ui7);
        case 0x1DC: return fmt("spu_qrot_bytes(s,%d,%d,%s);", rt, ra, vb.c_str());
        case 0x1FC: return fmt("spu_qrot_bytes(s,%d,%d,0x%Xu);", rt, ra, ui7);
        case 0x1CC: return fmt("spu_qrot_bytes(s,%d,%d,%s>>3);", rt, ra, vb.c_str());
        case 0x1D9: return fmt("spu_qshr_bits(s,%d,%d,0u-%s);", rt, ra, vb.c_str());
        case 0x1F9: return fmt("spu_qshr_bits(s,%d,%d,0x%Xu);", rt, ra, 0u - ui7);
        case 0x1DD: return fmt("spu_qshr_bytes(s,%d,%d,0u-%s);", rt, ra, vb.c_str());
        case 0x1FD: return fmt("spu_qshr_bytes(s,%d,%d,0x%Xu);", rt, ra, 0u - ui7);
        case 0x1CD: return fmt("spu_qshr_bytes(s,%d,%d,0u-(%s>>3));", rt, ra, vb.c_str());
        }
        // stop, channels, mfspr, iret, halts, anything unknown: the interpreter
        return back(a);
    }

    void emit(std::string& out) {
        uint32_t nchunks = (uint32_t)cuts.size() - 1;
        // which lines are code (stores into them send the code back to the runtime to look again)
        std::vector<uint8_t> lm = line_map();
        out += fmt("const uint8_t spu_l%d[] = {", id);
        for (size_t k = 0; k < lm.size(); ++k) out += fmt("%s%u,", k % 32 ? "" : "\n", lm[k]);
        out += "};\n";
        out += fmt("#define ST(a, t) spu_stq_c(s, L, (a), (t), 0x%05Xu + D, 0x%05Xu + D, spu_l%d)\n", sec.lo, sec.hi, id);
        for (uint32_t k = 0; k < nchunks; ++k) out += "static void " + cname(k) + "(SPU_FN);\n";
        out += "static void " + fname() + "x(SPU_FN);\n";
        out += "static void " + fname() + "x(SPU_FN) {\n    uint32_t a = s->pc - s->delta;\n" + fmt("    if (a < 0x%05Xu || a >= 0x%05Xu) return;\n", sec.lo, sec.hi);
        for (uint32_t k = 0; k < nchunks; ++k) out += fmt("    if (a < 0x%05Xu) SPU_TAIL(%s);\n", cuts[k + 1], cname(k).c_str());
        out += "}\nvoid " + fname() + "(SpuState* s) { " + fname() + "x(s, s->ls); }\n";
        for (uint32_t k = 0; k < nchunks; ++k) {
            uint32_t c0 = cuts[k], c1 = cuts[k + 1];
            // J: to j (an address as it is now), here or in another of the section's functions; else the runtime finds it
            out += "static void " + cname(k) + "(SPU_FN) {\n    const uint32_t D = s->delta;\n    uint32_t j = s->pc;\nJ: switch ((j - D" + fmt(" - 0x%05Xu", c0) + ") >> 2) {\n";
            for (auto it = entries.lower_bound(c0); it != entries.end() && *it < c1; ++it) out += fmt("    case %u: goto L_%05X;\n", (*it - c0) >> 2, *it);
            out += "    }\n    s->pc = j;\n" + fmt("    if (j - D - 0x%05Xu < 0x%Xu) return;\n", c0, c1 - c0) + "    SPU_TAIL(" + fname() + "x);\n";
            for (uint32_t a = c0; a < c1; a += 4) {
                if (labels.count(a)) out += fmt("L_%05X:", a);
                if (code[(a - sec.lo) / 4]) { out += insn(a, word(a), k); st.instructions++; }
                else if (a == c0 || code[(a - 4 - sec.lo) / 4]) out += back(a);   // not known to be code: the interpreter's
                else continue;
                out += "\n";
            }
            if (c1 < sec.hi && entries.count(c1)) out += fmt("s->pc=%s;SPU_TAIL(%s);\n", P(c1).c_str(), cname(k + 1).c_str());
            else out += fmt("s->pc=%s;return;\n", P(c1 & (LS - 4)).c_str());
            out += "}\n";
        }
    }
};

bool write_if_changed(const std::string& path, const std::string& all) {
    std::ifstream old(path, std::ios::binary);
    std::string prev((std::istreambuf_iterator<char>(old)), {});
    if (prev == all) return true;
    std::ofstream o(path, std::ios::binary);
    if (!o) return false;
    o << all;
    return (bool)o;
}

}  // namespace

std::vector<SpuImageRange> find_spu_programs(const Ps3Elf& e) {
    std::vector<SpuImageRange> out;
    for (auto& sg : e.segs) {
        const auto& d = sg.data;
        for (size_t i = 0; i + 52 <= d.size(); i += 4) {
            if (d[i] != 0x7F || memcmp(&d[i], "\x7f" "ELF\x01\x02\x01", 7) || be16(&d[i + 18]) != 23) continue;
            out.push_back({sg.va + (uint32_t)i, (uint32_t)(d.size() - i)});
        }
    }
    return out;
}

std::string recomp_spu_section(uint32_t lo, const std::vector<uint8_t>& code, int id) {
    Section s;
    s.lo = lo;
    s.hi = lo + (uint32_t)(code.size() & ~3u);
    s.bytes = code;
    RecompSpuStats st;
    if (s.roots.empty()) s.roots.push_back(lo);
    Gen g(s, id, st);
    g.find_code();
    g.find_labels();
    std::string out = "#include \"spu_rec.h\"\n";
    g.emit(out);
    return out;
}

std::vector<SpuImage> parse_spu_images(const std::string& s) {
    std::vector<SpuImage> out;
    size_t at = 0;
    while (at < s.size()) {
        size_t end = s.find(',', at);
        if (end == std::string::npos) end = s.size();
        std::string item = s.substr(at, end - at);
        SpuImage im;
        char* q = nullptr;
        im.ea = (uint32_t)strtoul(item.c_str(), &q, 16);
        if (q && *q == ':') im.size = (uint32_t)strtoul(q + 1, &q, 16);
        if (q && *q == ':') im.ls = (uint32_t)strtoul(q + 1, &q, 16);
        if (im.ea && im.size && im.ls + (uint64_t)im.size <= LS && !(im.ls & 3)) out.push_back(im);
        at = end + 1;
    }
    return out;
}

namespace {
// SPURS job binaries in the EBOOT: a header inside the first instructions, with 0xC0DEC0DE at +0x20, the binary's size
// at +0x14 (code and data: the code map sorts them out) and the local store address the job is loaded at, at +0x28
std::vector<Section> spu_jobs(const Ps3Elf& e) {
    std::vector<Section> out;
    for (auto& sg : e.segs) {
        const auto& d = sg.data;
        for (size_t i = 0x20; i + 16 <= d.size(); i += 16) {
            if (be32(&d[i]) != 0xC0DEC0DEu) continue;
            size_t at = i - 0x20;
            uint32_t text = be32(&d[at + 0x10]), total = be32(&d[at + 0x14]), base = be32(&d[at + 0x28]);
            if (text < 0x40 || text > total || (base & 15) || base + (uint64_t)total > LS || at + total > d.size()) continue;
            Section s;
            s.lo = base;
            s.hi = base + (total & ~3u);
            s.bytes.assign(d.begin() + at, d.begin() + at + (s.hi - s.lo));
            s.roots.push_back(base + 0x30);   // the code after the header
            s.ea = sg.va + (uint32_t)at;
            out.push_back(std::move(s));
        }
    }
    return out;
}
}  // namespace

bool recomp_spu(const Ps3Elf& e, const std::string& out_dir, RecompSpuStats& st, std::string& err, const std::vector<SpuImage>& extra) {
    std::vector<Section> secs;
    auto add = [&](Section&& s) {
        for (auto& o : secs) if (o.lo == s.lo && o.bytes == s.bytes) return false;
        secs.push_back(std::move(s));
        return true;
    };
    // the ELF programs' extents (from their headers to the end of their segments and section table): a job header found
    // inside one is that program's, and the program is done whole below
    std::vector<std::pair<uint32_t, uint32_t>> elfs;
    for (auto& img : find_spu_programs(e)) {
        const uint8_t* p = e.ptr(img.va, 52);
        if (!p) continue;
        uint32_t end = be32(p + 32) + (uint32_t)be16(p + 46) * be16(p + 48);
        uint32_t phoff = be32(p + 28);
        for (int k = 0; k < be16(p + 44); ++k) {
            const uint8_t* h = e.ptr(img.va + phoff + k * be16(p + 42), 32);
            if (h) end = std::max(end, be32(h + 4) + be32(h + 16));
        }
        elfs.push_back({img.va, img.va + std::min(end, img.size)});
    }
    for (auto& j : spu_jobs(e)) {
        bool in_elf = false;
        for (auto& r : elfs) in_elf |= j.ea >= r.first && j.ea < r.second;
        if (!in_elf) st.jobs += add(std::move(j));
    }
    for (auto& im : extra) {
        const uint8_t* p = e.ptr(im.ea, im.size);
        if (!p) continue;
        Section s;
        s.lo = im.ls;
        s.hi = im.ls + (im.size & ~3u);
        s.bytes.assign(p, p + (s.hi - s.lo));
        s.roots.push_back(s.lo);   // (entered at its start)
        s.ea = im.ea;
        st.extra += add(std::move(s));
    }
    for (auto& img : find_spu_programs(e)) {
        const uint8_t* p = e.ptr(img.va, 52);
        if (!p) continue;
        auto ss = spu_sections(p, img.size);
        if (!ss.empty()) st.programs++;
        for (auto& s : ss) add(std::move(s));
    }
    std::string table = "#include \"spu_rec.h\"\n";
    std::string entries;
    for (size_t i = 0; i < secs.size(); ++i) {
        Gen g(secs[i], (int)i, st);
        g.find_code();
        g.find_labels();
        std::string out = "#include \"spu_rec.h\"\n";
        g.emit(out);
        std::string path = fmt("%s/spu_s%03zu.c", out_dir.c_str(), i);
        if (!write_if_changed(path, out)) { err = "can't write " + path; return false; }
        // the section's bytes (to recognise it in local store) as little-endian words
        table += fmt("void spu_s%zu(SpuState*);\nextern const uint8_t spu_l%zu[];\nstatic const uint32_t spu_b%zu[] = {", i, i, i);
        const auto& b = secs[i].bytes;
        for (size_t k = 0; k + 4 <= b.size(); k += 4) {
            if (k % 64 == 0) table += "\n";
            table += fmt("0x%Xu,", (uint32_t)b[k] | b[k + 1] << 8 | b[k + 2] << 16 | (uint32_t)b[k + 3] << 24);
        }
        table += "};\n";
        entries += fmt("{0x%05Xu,0x%05Xu,(const uint8_t*)spu_b%zu,spu_s%zu,spu_l%zu,0x%08Xu},\n", secs[i].lo, secs[i].hi, i, i, i, secs[i].ea);
        st.sections++;
    }
    table += "const SpuSection spu_sections[] = {\n" + entries + (secs.empty() ? "{0,0,0,0,0,0}\n" : "") + "};\n";
    table += fmt("const unsigned spu_sections_n = %zu;\n", secs.size());
    if (!write_if_changed(out_dir + "/spu_table.c", table)) { err = "can't write spu_table.c"; return false; }
    return true;
}

}  // namespace kiln
