// PocketKiln - 64-bit iPhone games: the Mach-O loader (see macho.h).
// The formats follow Apple's published <mach-o/loader.h> (load commands, dyld info opcodes, export trie).
// SPDX-License-Identifier: MIT
#include "macho.h"

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>

namespace ios64 {

static void default_missing(const char* name) {
    fprintf(stderr, "[ios64] the game called %s, which PocketKiln doesn't have yet\n", name);
    abort();
}
void (*g_missing_called)(const char* name) = default_missing;

// ------------------------------------------------------------------ stubs for imports that aren't there
// Each is: movz x17, #index; movk x17, #index >> 16, lsl 16; ldr x16, handler; br x16; handler: .quad
static std::mutex g_stub_mu;
static std::vector<std::string> g_stub_names;
static uint8_t* g_stub_page = nullptr;
static size_t g_stub_used = 0, g_stub_cap = 0;

extern "C" void ios64_missing_c(uint64_t index) {
    const char* n = "?";
    {
        std::lock_guard<std::mutex> lk(g_stub_mu);
        if (index < g_stub_names.size()) n = g_stub_names[index].c_str();
    }
    g_missing_called(n);
}
#if defined(__aarch64__)
extern "C" void ios64_missing_entry();
__asm__(
    ".text\n.p2align 2\n.globl ios64_missing_entry\nios64_missing_entry:\n"
    "  mov x0, x17\n"
    "  b ios64_missing_c\n");
#else
extern "C" void ios64_missing_entry() {}
#endif

uint64_t Image::stub_for(const Import& im) {
    std::string key = im.lib + "!" + im.name;
    auto it = stubs_.find(key);
    if (it != stubs_.end()) return it->second;
    std::lock_guard<std::mutex> lk(g_stub_mu);
    if (!g_stub_page || g_stub_used + 24 > g_stub_cap) {
        g_stub_cap = 1 << 20;
        g_stub_page = (uint8_t*)mmap(nullptr, g_stub_cap, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (g_stub_page == MAP_FAILED) { g_stub_page = nullptr; return 0; }
        g_stub_used = 0;
    }
    uint32_t idx = (uint32_t)g_stub_names.size();
    g_stub_names.push_back(im.name);
    uint32_t* c = (uint32_t*)(g_stub_page + g_stub_used);
    c[0] = 0xD2800000u | ((idx & 0xFFFF) << 5) | 17;          // movz x17, #lo
    c[1] = 0xF2A00000u | ((idx >> 16) << 5) | 17;              // movk x17, #hi, lsl 16
    c[2] = 0x58000050u;                                        // ldr x16, [pc + 8]
    c[3] = 0xD61F0200u;                                        // br x16
    uint64_t h = (uint64_t)(uintptr_t)&ios64_missing_entry;
    memcpy(c + 4, &h, 8);
    __builtin___clear_cache((char*)c, (char*)(c + 6));
    uint64_t a = (uint64_t)(uintptr_t)c;
    g_stub_used += 24;
    stubs_[key] = a;
    return a;
}

// a data symbol nobody provides: zeroed memory, so reads see 0 and writes don't crash
static uint64_t data_stub() {
    void* p = calloc(1, 256);
    return (uint64_t)(uintptr_t)p;
}
static bool looks_like_data(const std::string& n) {
    static const char* pre[] = {"_OBJC_CLASS_$_", "_OBJC_METACLASS_$_", "_OBJC_EHTYPE_$_", "__ZTV", "__ZTI", "__ZTS", "_k",
                                "___stack_chk_guard", "___stderrp", "___stdoutp", "___stdinp", "__DefaultRuneLocale",
                                "_environ", "_NSConcreteGlobalBlock", "__NSConcreteGlobalBlock", "__NSConcreteStackBlock",
                                "_mach_task_self_", "_vm_page_size", "___CFConstantStringClassReference"};
    for (const char* p : pre) if (n.rfind(p, 0) == 0) return true;
    static const char* suf[] = {"Key", "Notification", "Name", "Mode", "Option", "Identifier"};
    if (n.size() > 2 && (n[1] == 'U' || n[1] == 'N' || n[1] == 'A' || n[1] == 'C' || n[1] == 'M'))
        for (const char* s : suf) { size_t l = strlen(s); if (n.size() > l && n.compare(n.size() - l, l, s) == 0) return true; }
    return false;
}

// ------------------------------------------------------------------ reading
static uint64_t uleb(const uint8_t*& p, const uint8_t* end) {
    uint64_t v = 0;
    int s = 0;
    while (p < end) {
        uint8_t b = *p++;
        if (s < 64) v |= (uint64_t)(b & 0x7F) << s;
        s += 7;
        if (!(b & 0x80)) break;
    }
    return v;
}
static int64_t sleb(const uint8_t*& p, const uint8_t* end) {
    int64_t v = 0;
    int s = 0;
    uint8_t b = 0;
    while (p < end) {
        b = *p++;
        if (s < 64) v |= (int64_t)(b & 0x7F) << s;
        s += 7;
        if (!(b & 0x80)) break;
    }
    if (s < 64 && (b & 0x40)) v |= -((int64_t)1 << s);
    return v;
}
template <class T> static T rd(const std::vector<uint8_t>& d, size_t o) { T v{}; if (o + sizeof(T) <= d.size()) memcpy(&v, &d[o], sizeof(T)); return v; }
static uint32_t be32(const std::vector<uint8_t>& d, size_t o) { return o + 4 <= d.size() ? (uint32_t)d[o] << 24 | d[o + 1] << 16 | d[o + 2] << 8 | d[o + 3] : 0; }

static std::string short_lib(const std::string& path) {
    std::string n = path.substr(path.rfind('/') + 1);
    size_t dot = n.find('.');
    if (dot != std::string::npos) n = n.substr(0, dot);   // libSystem.B.dylib -> libSystem
    return n;
}

bool Image::load(const std::string& path, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "Couldn't open " + path; return false; }
    file_.assign(std::istreambuf_iterator<char>(f), {});
    size_t off = 0;
    if (be32(file_, 0) == 0xCAFEBABEu) {   // fat: the arm64 slice
        uint32_t n = be32(file_, 4);
        bool found = false;
        for (uint32_t i = 0; i < n && i < 16; ++i)
            if (be32(file_, 8 + 20 * i) == 0x0100000Cu) { off = be32(file_, 8 + 20 * i + 8); found = true; break; }
        if (!found) { err = "It has no 64-bit ARM code"; return false; }
        file_.erase(file_.begin(), file_.begin() + (long)off);
    }
    if (rd<uint32_t>(file_, 0) != 0xFEEDFACFu || rd<uint32_t>(file_, 4) != 0x0100000Cu) { err = "It isn't a 64-bit ARM Mach-O file"; return false; }
    uint32_t ncmds = rd<uint32_t>(file_, 16);
    size_t p = 32;
    uint64_t lo = ~0ull, hi = 0;
    for (uint32_t i = 0; i < ncmds; ++i) {
        uint32_t cmd = rd<uint32_t>(file_, p), sz = rd<uint32_t>(file_, p + 4);
        if (sz < 8 || p + sz > file_.size()) { err = "Damaged load commands"; return false; }
        if (cmd == 0x19) {   // LC_SEGMENT_64
            Seg s;
            s.name = std::string((const char*)&file_[p + 8], strnlen((const char*)&file_[p + 8], 16));
            s.vmaddr = rd<uint64_t>(file_, p + 24); s.vmsize = rd<uint64_t>(file_, p + 32);
            s.fileoff = rd<uint64_t>(file_, p + 40); s.filesize = rd<uint64_t>(file_, p + 48);
            s.prot = rd<uint32_t>(file_, p + 60);
            uint32_t ns = rd<uint32_t>(file_, p + 64);
            for (uint32_t k = 0; k < ns; ++k) {
                size_t q = p + 72 + 80 * k;
                Section sc;
                sc.name = std::string((const char*)&file_[q], strnlen((const char*)&file_[q], 16));
                sc.seg = std::string((const char*)&file_[q + 16], strnlen((const char*)&file_[q + 16], 16));
                sc.addr = rd<uint64_t>(file_, q + 32); sc.size = rd<uint64_t>(file_, q + 40);
                sc.flags = rd<uint32_t>(file_, q + 64);
                sects_.push_back(sc);
            }
            if (s.name != "__PAGEZERO" && s.vmsize) { lo = std::min(lo, s.vmaddr); hi = std::max(hi, s.vmaddr + s.vmsize); }
            segs_.push_back(s);
        } else if (cmd == 0x80000022u || cmd == 0x22) {   // LC_DYLD_INFO(_ONLY)
            for (int k = 0; k < 10; ++k) dyld_info_[k] = rd<uint32_t>(file_, p + 8 + 4 * k);
        } else if (cmd == 0x80000034u) {
            err = "This game uses chained fixups (built for iOS 15 or later), which PocketKiln can't load yet";
            return false;
        } else if (cmd == 0xC || cmd == 0x80000018u || cmd == 0x8000001Fu || cmd == 0x80000023u) {
            uint32_t no = rd<uint32_t>(file_, p + 8);
            libs_.push_back(short_lib(std::string((const char*)&file_[p + no], strnlen((const char*)&file_[p + no], sz - no))));
        }
        p += sz;
    }
    if (lo >= hi) { err = "It has nothing to load"; return false; }
    pref_ = lo;
    size_ = (hi - lo + 0xFFFF) & ~0xFFFFull;
    void* m = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) { err = "Not enough memory to load it"; return false; }
    base_ = (uint64_t)(uintptr_t)m;
    slide_ = base_ - pref_;
    for (auto& s : segs_) {
        if (s.name == "__PAGEZERO" || !s.vmsize) continue;
        uint64_t n = std::min(s.filesize, s.vmsize);
        if (s.fileoff + n > file_.size()) { err = "The file is cut short (" + s.name + ")"; return false; }
        memcpy((void*)(uintptr_t)(s.vmaddr + slide_), &file_[s.fileoff], n);
    }
    for (auto& sc : sects_) sc.addr += slide_;
    if (dyld_info_[8] && dyld_info_[8] + dyld_info_[9] <= file_.size()) parse_exports(&file_[dyld_info_[8]], dyld_info_[9]);
    return true;
}

const Section* Image::section(const char* seg, const char* name) const {
    for (auto& s : sects_) if (s.seg == seg && s.name == name) return &s;
    return nullptr;
}

bool Image::parse_exports(const uint8_t* start, size_t n) {
    const uint8_t* end = start + n;
    std::vector<std::pair<std::string, uint64_t>> todo{{"", 0}};
    int guard = 0;
    while (!todo.empty() && ++guard < 4000000) {
        auto [prefix, off] = todo.back();
        todo.pop_back();
        if (off >= n) continue;
        const uint8_t* p = start + off;
        uint64_t term = uleb(p, end);
        const uint8_t* children = p + term;
        if (term) {
            uint64_t flags = uleb(p, end);
            if (flags & 8) { /* re-export: not used by games */ }
            else {
                uint64_t addr = uleb(p, end);
                if ((flags & 3) != 1) exports_[prefix] = addr + base_;   // (not thread-local / absolute handled as regular)
            }
        }
        if (children >= end) continue;
        p = children;
        uint8_t nc = *p++;
        for (int i = 0; i < nc && p < end; ++i) {
            const char* s = (const char*)p;
            size_t l = strnlen(s, end - p);
            p += l + 1;
            uint64_t co = uleb(p, end);
            todo.push_back({prefix + std::string(s, l), co});
        }
    }
    return true;
}

uint64_t Image::exported(const std::string& name) const {
    auto it = exports_.find(name);
    return it == exports_.end() ? 0 : it->second;
}

uint64_t Image::seg_addr(int seg, uint64_t off, bool& ok) const {
    ok = seg >= 0 && seg < (int)segs_.size() && off < segs_[seg].vmsize + 8;
    return ok ? segs_[seg].vmaddr + slide_ + off : 0;
}

// ------------------------------------------------------------------ fixups
bool Image::run_rebase(const uint8_t* p, size_t n, std::string& err) {
    const uint8_t* end = p + n;
    int seg = 0;
    uint64_t off = 0;
    bool ok = true;
    auto rebase = [&] {
        uint64_t a = seg_addr(seg, off, ok);
        if (!ok) return false;
        *(uint64_t*)(uintptr_t)a += slide_;
        off += 8;
        return true;
    };
    while (p < end) {
        uint8_t b = *p++, op = b & 0xF0, imm = b & 0x0F;
        switch (op) {
        case 0x00: return true;
        case 0x10: break;   // type: pointer
        case 0x20: seg = imm; off = uleb(p, end); break;
        case 0x30: off += uleb(p, end); break;
        case 0x40: off += imm * 8ull; break;
        case 0x50: for (int i = 0; i < imm; ++i) if (!rebase()) goto bad; break;
        case 0x60: { uint64_t c = uleb(p, end); for (uint64_t i = 0; i < c; ++i) if (!rebase()) goto bad; break; }
        case 0x70: if (!rebase()) goto bad; off += uleb(p, end); break;
        case 0x80: { uint64_t c = uleb(p, end), skip = uleb(p, end); for (uint64_t i = 0; i < c; ++i) { if (!rebase()) goto bad; off += skip; } break; }
        default: err = "Unknown rebase opcode"; return false;
        }
    }
    return true;
bad:
    err = "A rebase is outside the image";
    return false;
}

bool Image::run_bind(const uint8_t* p, size_t n, bool lazy, bool weak, const Resolver& resolve, std::string& err) {
    const uint8_t* end = p + n;
    int seg = 0;
    uint64_t off = 0;
    int64_t ordinal = 0, addend = 0;
    std::string sym;
    uint8_t symflags = 0;
    bool ok = true;
    auto bind = [&] {
        uint64_t a = seg_addr(seg, off, ok);
        if (!ok) return false;
        off += 8;
        if (weak && (symflags & 8)) return true;   // a strong definition of a weak symbol: nothing to do
        Import im;
        im.name = sym;
        im.weak = (symflags & 1) != 0;
        if (weak) im.lib = "weak";
        else if (ordinal > 0 && ordinal <= (int64_t)libs_.size()) im.lib = libs_[ordinal - 1];
        else im.lib = "self";
        uint64_t v = 0;
        if (im.lib == "self") v = exported(sym);
        if (!v) v = resolve(im);
        if (!v && weak) return true;   // the image's own definition stays
        if (!v && im.lib == "self") v = exported(sym);
        if (!v) {
            ++missing_[im.lib + " " + sym];
            v = looks_like_data(sym) ? data_stub() : stub_for(im);
        }
        *(uint64_t*)(uintptr_t)a = v + addend;
        return true;
    };
    while (p < end) {
        uint8_t b = *p++, op = b & 0xF0, imm = b & 0x0F;
        switch (op) {
        case 0x00: if (lazy) break; return true;
        case 0x10: ordinal = imm; break;
        case 0x20: ordinal = (int64_t)uleb(p, end); break;
        case 0x30: ordinal = imm ? (int64_t)(int8_t)(0xF0 | imm) : 0; break;
        case 0x40: {
            symflags = imm;
            const char* s = (const char*)p;
            size_t l = strnlen(s, end - p);
            sym.assign(s, l);
            p += l + 1;
            break;
        }
        case 0x50: break;
        case 0x60: addend = sleb(p, end); break;
        case 0x70: seg = imm; off = uleb(p, end); break;
        case 0x80: off += uleb(p, end); break;
        case 0x90: if (!bind()) goto bad; break;
        case 0xA0: if (!bind()) goto bad; off += uleb(p, end); break;
        case 0xB0: if (!bind()) goto bad; off += imm * 8ull; break;
        case 0xC0: { uint64_t c = uleb(p, end), skip = uleb(p, end); for (uint64_t i = 0; i < c; ++i) { if (!bind()) goto bad; off += skip; } break; }
        default: err = "Unknown bind opcode"; return false;
        }
    }
    return true;
bad:
    err = "A bind is outside the image";
    return false;
}

bool Image::fix(const Resolver& resolve, std::string& err) {
    auto blob = [&](int i, const uint8_t*& p, size_t& n) {
        uint32_t o = dyld_info_[2 * i], s = dyld_info_[2 * i + 1];
        if (!s || o + (uint64_t)s > file_.size()) { p = nullptr; n = 0; return false; }
        p = &file_[o]; n = s;
        return true;
    };
    const uint8_t* p;
    size_t n;
    if (slide_ && blob(0, p, n) && !run_rebase(p, n, err)) return false;
    if (blob(1, p, n) && !run_bind(p, n, false, false, resolve, err)) return false;
    if (blob(2, p, n) && !run_bind(p, n, false, true, resolve, err)) return false;
    if (blob(3, p, n) && !run_bind(p, n, true, false, resolve, err)) return false;
    // code: read and run (__TEXT); the rest stays writable (dyld leaves __DATA_CONST writable until it's done too)
    for (auto& s : segs_)
        if (s.name == "__TEXT")
            mprotect((void*)(uintptr_t)(s.vmaddr + slide_), (s.vmsize + 0xFFF) & ~0xFFFull, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char*)(uintptr_t)base_, (char*)(uintptr_t)(base_ + size_));
    return true;
}

// ------------------------------------------------------------------ thread-local variables
// __thread_vars entries are { thunk, key, offset }: code calls thunk(&entry) for the variable's address. The thunk
// keeps every register but x0 (Apple's tlv_get_addr), so it's a small assembly wrapper around tlv_addr.
struct TlvTemplate { uint64_t start, init_size, total; };
static std::mutex g_tlv_mu;
static std::map<uint64_t, TlvTemplate> g_tlv;   // pthread key -> template

extern "C" void* ios64_tlv_addr(uint64_t* desc) {
    pthread_key_t key = (pthread_key_t)desc[1];
    void* blk = pthread_getspecific(key);
    if (!blk) {
        TlvTemplate t;
        {
            std::lock_guard<std::mutex> lk(g_tlv_mu);
            t = g_tlv[desc[1]];
        }
        blk = calloc(1, t.total ? t.total : 16);
        if (t.init_size) memcpy(blk, (void*)(uintptr_t)t.start, t.init_size);
        pthread_setspecific(key, blk);
    }
    return (uint8_t*)blk + desc[2];
}
#if defined(__aarch64__)
extern "C" void ios64_tlv_get_addr();
__asm__(
    ".text\n.p2align 2\n.globl ios64_tlv_get_addr\nios64_tlv_get_addr:\n"
    "  stp x29, x30, [sp, #-16]!\n  mov x29, sp\n"
    "  sub sp, sp, #(18*8 + 32*16)\n"
    "  stp x1, x2, [sp, #0]\n  stp x3, x4, [sp, #16]\n  stp x5, x6, [sp, #32]\n  stp x7, x8, [sp, #48]\n"
    "  stp x9, x10, [sp, #64]\n  stp x11, x12, [sp, #80]\n  stp x13, x14, [sp, #96]\n  stp x15, x16, [sp, #112]\n"
    "  stp x17, x18, [sp, #128]\n"
    "  stp q0, q1, [sp, #144]\n  stp q2, q3, [sp, #176]\n  stp q4, q5, [sp, #208]\n  stp q6, q7, [sp, #240]\n"
    "  stp q8, q9, [sp, #272]\n  stp q10, q11, [sp, #304]\n  stp q12, q13, [sp, #336]\n  stp q14, q15, [sp, #368]\n"
    "  stp q16, q17, [sp, #400]\n  stp q18, q19, [sp, #432]\n  stp q20, q21, [sp, #464]\n  stp q22, q23, [sp, #496]\n"
    "  stp q24, q25, [sp, #528]\n  stp q26, q27, [sp, #560]\n  stp q28, q29, [sp, #592]\n  stp q30, q31, [sp, #624]\n"
    "  bl ios64_tlv_addr\n"
    "  ldp x1, x2, [sp, #0]\n  ldp x3, x4, [sp, #16]\n  ldp x5, x6, [sp, #32]\n  ldp x7, x8, [sp, #48]\n"
    "  ldp x9, x10, [sp, #64]\n  ldp x11, x12, [sp, #80]\n  ldp x13, x14, [sp, #96]\n  ldp x15, x16, [sp, #112]\n"
    "  ldp x17, x18, [sp, #128]\n"
    "  ldp q0, q1, [sp, #144]\n  ldp q2, q3, [sp, #176]\n  ldp q4, q5, [sp, #208]\n  ldp q6, q7, [sp, #240]\n"
    "  ldp q8, q9, [sp, #272]\n  ldp q10, q11, [sp, #304]\n  ldp q12, q13, [sp, #336]\n  ldp q14, q15, [sp, #368]\n"
    "  ldp q16, q17, [sp, #400]\n  ldp q18, q19, [sp, #432]\n  ldp q20, q21, [sp, #464]\n  ldp q22, q23, [sp, #496]\n"
    "  ldp q24, q25, [sp, #528]\n  ldp q26, q27, [sp, #560]\n  ldp q28, q29, [sp, #592]\n  ldp q30, q31, [sp, #624]\n"
    "  add sp, sp, #(18*8 + 32*16)\n"
    "  ldp x29, x30, [sp], #16\n  ret\n");
#else
extern "C" void ios64_tlv_get_addr() {}
#endif

void Image::init(int argc, const char** argv, const char** envp) {
    // thread-local variables: one key for the image, its template from the thread-local sections
    uint64_t tstart = 0, tinit = 0, ttotal = 0;
    for (auto& s : sects_) {
        uint32_t type = s.flags & 0xFF;
        if (type != 0x11 && type != 0x12) continue;   // S_THREAD_LOCAL_REGULAR / _ZEROFILL
        if (!tstart) tstart = s.addr;
        ttotal = s.addr + s.size - tstart;
        if (type == 0x11) tinit = ttotal;
    }
    for (auto& s : sects_) {
        if ((s.flags & 0xFF) != 0x13) continue;   // S_THREAD_LOCAL_VARIABLES
        pthread_key_t key;
        pthread_key_create(&key, free);
        {
            std::lock_guard<std::mutex> lk(g_tlv_mu);
            g_tlv[(uint64_t)key] = {tstart, tinit, ttotal};
        }
        for (uint64_t a = s.addr; a + 24 <= s.addr + s.size; a += 24) {
            uint64_t* d = (uint64_t*)(uintptr_t)a;
            d[0] = (uint64_t)(uintptr_t)&ios64_tlv_get_addr;
            d[1] = (uint64_t)key;
        }
    }
    // initialisers: fn(argc, argv, envp, apple, program vars)
    static const char* apple[] = {"executable_path=/var/containers/Bundle/Application/game", nullptr};
    for (auto& s : sects_) {
        if ((s.flags & 0xFF) != 0x09) continue;   // S_MOD_INIT_FUNC_POINTERS
        for (uint64_t a = s.addr; a + 8 <= s.addr + s.size; a += 8) {
            auto fn = (void (*)(int, const char**, const char**, const char**, void*))(uintptr_t)(*(uint64_t*)(uintptr_t)a);
            fn(argc, argv, envp, apple, nullptr);
        }
    }
}

} // namespace ios64
