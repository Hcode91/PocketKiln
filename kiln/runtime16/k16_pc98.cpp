// PocketKiln - the PC-98 for recompiled 16-bit programs: DOS (int 21h), the BIOS (int 18h), the mouse (int 33h),
// and the hardware programs reach through I/O ports: the graphics display controller's status (vsync), the graphics
// charger (GRCG) and palette, two graphics pages, the interrupt controller and timer. The four graphics planes
// (blue A8000, red B0000, green B8000, intensity E0000; 80 bytes x 400 lines) become a 640x400 picture.
// SPDX-License-Identifier: MIT
#include "k16_host.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <set>
#include "k16_sound.h"
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace k16;
extern "C" uint32_t k16_last_int, k16_last_ax;

namespace {

// ---- time
std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
uint32_t ms() { return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); }
double us() { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); }

// ---- the graphics: planes and pages
const uint32_t PLANE[4] = {0xA8000, 0xB0000, 0xB8000, 0xE0000};   // B R G I
uint8_t page_store[2][4][0x8000];   // the page not being accessed is kept here; the accessed one is in memory
int access_page = 0, display_page = 0;
bool graphics_on = true, analog = false;
uint8_t pal_index = 0;
uint8_t pal[16][3];                 // 4-bit G R B... as r, g, b
uint8_t digital_pal[8];             // (8-colour mode: 4 bits per pair, from ports A8-AE)
// GRCG
uint8_t grcg_mode = 0, grcg_tile[4] = {0, 0, 0, 0};
int grcg_next = 0;
// interrupts
uint8_t pic_mask = 0xFF;            // master IMR (port 02)
uint8_t slave_mask = 0xFF;          // slave IMR (port 0A)
bool vsync_armed = false;           // port 64 arms the next vsync interrupt
bool in_irq = false;
double next_vsync_us = 0, next_timer_us = 0;
uint32_t timer_ints = 0;
uint32_t pit_count = 0;             // timer channel 0's count (0 = 65536)
int pit_byte = 0;
const double PIT_HZ = 2457600.0;
const double FRAME_US = 1e6 / 56.42;
std::atomic<bool> ticker_started{false};
// the keyboard and mouse
std::mutex in_lock;
std::deque<uint16_t> keys;          // BIOS keys: scan << 8 | char
int mouse_x = 320, mouse_y = 200, mouse_b = 0, mouse_minx = 0, mouse_maxx = 639, mouse_miny = 0, mouse_maxy = 399;
// the kanji character generator (ports A1/A3/A5/A9)
uint8_t kanji_hi = 0, kanji_lo = 0, kanji_line = 0;
// each program's image just after loading (linear start, bytes): when it ends or stays resident, the bytes it
// changed in itself are written to KILN_SMC ("linear byte" lines), so the recompiler can build its patched code
std::map<uint16_t, std::pair<uint32_t, std::vector<uint8_t>>> images;
void note_changes(uint16_t psp) {
    auto it = images.find(psp);
    const char* out = getenv("KILN_SMC");
    if (it == images.end()) return;
    if (out) {
        FILE* f = fopen(out, "a");
        if (f) {
            uint32_t at = it->second.first, n = 0;
            const auto& b = it->second.second;
            for (uint32_t k = 0; k < b.size(); ++k)
                if (K16MEM[at + k] != b[k]) { fprintf(f, "%05X %02X\n", at + k, K16MEM[at + k]); ++n; }
            fclose(f);
            log("%u bytes of the program at %04X changed since it was loaded (written to %s)", n, psp, out);
        }
    }
    images.erase(it);
}
std::vector<uint8_t> font;          // pc98font.bin
bool text_on = true;                // the text GDC's display (port 62: 0Dh start, 0Ch stop)

// a character's 16 rows: half-width (8 dots, in the high byte) or full-width (16 dots). hi = JIS first byte, lo = second
// (hi 0 = a half-width code in lo). false: no such character
bool glyph(uint8_t hi, uint8_t lo, uint16_t rows[16], bool& wide) {
    for (int r = 0; r < 16; ++r) rows[r] = 0;
    wide = false;
    if (font.size() < 4096 + 94 * 94 * 32) return false;
    if (hi == 0) { for (int r = 0; r < 16; ++r) rows[r] = (uint16_t)(font[lo * 16 + r] << 8); return true; }
    if (hi == 0x29 || hi == 0x2A || hi == 0x2B) {   // NEC's half-width rows (09-0B): ASCII/kana as 8 dots
        uint8_t ank = hi == 0x29 ? lo : hi == 0x2A ? (uint8_t)(lo | 0x80) : lo;
        for (int r = 0; r < 16; ++r) rows[r] = (uint16_t)(font[ank * 16 + r] << 8);
        return true;
    }
    if (hi < 0x21 || hi > 0x7E || lo < 0x21 || lo > 0x7E) return false;
    const uint8_t* g8 = &font[4096 + ((hi - 0x21) * 94 + (lo - 0x21)) * 32];
    for (int r = 0; r < 16; ++r) rows[r] = (uint16_t)(g8[2 * r] << 8 | g8[2 * r + 1]);
    wide = true;
    return true;
}
uint32_t frames = 0;

uint16_t rw16(uint32_t a) { return (uint16_t)(K16MEM[a] | K16MEM[a + 1] << 8); }
void ww16(uint32_t a, uint32_t v) { K16MEM[a] = (uint8_t)v; K16MEM[a + 1] = (uint8_t)(v >> 8); }

void set_access_page(int p) {
    p &= 1;
    if (p == access_page) return;
    for (int k = 0; k < 4; ++k) {
        memcpy(page_store[access_page][k], K16MEM + PLANE[k], 0x8000);
        memcpy(K16MEM + PLANE[k], page_store[p][k], 0x8000);
    }
    access_page = p;
}

// ---- files (DOS): paths found case-insensitively in the game folder
std::string host_path(const std::string& dos) {
    std::string p = dos;
    for (char& ch : p) if (ch == '\\') ch = '/';
    if (p.size() >= 2 && p[1] == ':') p = p.substr(2);
    std::string rel = (!p.empty() && p[0] == '/') ? p.substr(1) : (g.cwd.empty() ? p : g.cwd + "/" + p);
    std::string cur = g.game_dir;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        std::string part = rel.substr(i, j - i);
        i = j + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") { size_t s = cur.rfind('/'); if (s != std::string::npos && cur.size() > g.game_dir.size()) cur = cur.substr(0, s); continue; }
        std::string found = part;
        if (DIR* d = opendir(cur.c_str())) {
            while (dirent* e = readdir(d)) if (strcasecmp(e->d_name, part.c_str()) == 0) { found = e->d_name; break; }
            closedir(d);
        }
        cur += "/" + found;
    }
    return cur;
}
std::string gstr(uint16_t seg, uint16_t off, size_t max = 256) {
    std::string s;
    for (size_t k = 0; k < max; ++k) { char ch = (char)K16MEM[K16_LIN(seg, off + k)]; if (!ch) break; s += ch; }
    return s;
}
std::map<int, int> handles;   // DOS handle -> host fd
int new_handle(int fd) { int h = 5; while (handles.count(h)) ++h; handles[h] = fd; return h; }

// find first / next
struct Find { std::vector<std::string> names; size_t at = 0; std::string dir; };
Find find_state;
bool wild_match(const std::string& pat, const std::string& name) {
    auto split = [](const std::string& s, std::string& b, std::string& e) { size_t d = s.rfind('.'); b = d == std::string::npos ? s : s.substr(0, d); e = d == std::string::npos ? "" : s.substr(d + 1); };
    auto m = [](const std::string& p, const std::string& n) {
        size_t i = 0;
        for (; i < p.size(); ++i) {
            if (p[i] == '*') return true;
            if (i >= n.size()) return false;
            if (p[i] != '?' && toupper((uint8_t)p[i]) != toupper((uint8_t)n[i])) return false;
        }
        return i == n.size();
    };
    std::string pb, pe, nb, ne;
    split(pat, pb, pe); split(name, nb, ne);
    return m(pb, nb) && m(pe, ne);
}
bool find_next_fill() {
    while (find_state.at < find_state.names.size()) {
        const std::string& n = find_state.names[find_state.at++];
        struct stat st;
        if (::stat((find_state.dir + "/" + n).c_str(), &st)) continue;
        uint32_t dta = K16_LIN(g.dta_seg, g.dta_off);
        memset(K16MEM + dta + 0x15, 0, 0x2B - 0x15);
        K16MEM[dta + 0x15] = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
        ww16(dta + 0x16, 0); ww16(dta + 0x18, 0x2C21);
        K16MEM[dta + 0x1A] = (uint8_t)st.st_size; K16MEM[dta + 0x1B] = (uint8_t)(st.st_size >> 8);
        K16MEM[dta + 0x1C] = (uint8_t)(st.st_size >> 16); K16MEM[dta + 0x1D] = (uint8_t)(st.st_size >> 24);
        std::string up = n;
        for (char& ch : up) ch = (char)toupper((uint8_t)ch);
        memcpy(K16MEM + dta + 0x1E, up.c_str(), std::min<size_t>(up.size(), 12));
        K16MEM[dta + 0x1E + std::min<size_t>(up.size(), 12)] = 0;
        return true;
    }
    return false;
}

// ---- DOS memory: blocks from the first free segment to A000
struct Block { uint16_t seg, paras; bool used; };
std::vector<Block> blocks;
uint16_t mem_alloc(uint16_t paras, uint16_t& largest) {
    largest = 0;
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].used) continue;
        if (blocks[i].paras >= paras) {
            Block b = blocks[i];
            blocks[i] = {b.seg, paras, true};
            if (b.paras > paras) blocks.insert(blocks.begin() + (long)i + 1, {(uint16_t)(b.seg + paras), (uint16_t)(b.paras - paras), false});
            return b.seg;
        }
        largest = std::max(largest, blocks[i].paras);
    }
    return 0;
}
void merge_free() {
    for (size_t i = 0; i + 1 < blocks.size();)
        if (!blocks[i].used && !blocks[i + 1].used && blocks[i].seg + blocks[i].paras == blocks[i + 1].seg) { blocks[i].paras += blocks[i + 1].paras; blocks.erase(blocks.begin() + (long)i + 1); }
        else ++i;
}

void set_cf(K16* c, bool err, uint16_t code = 0) {
    if (err) { c->fl |= K16_CF; c->eax = (c->eax & 0xFFFF0000u) | code; }
    else c->fl &= ~K16_CF;
}
#define AH ((c->eax >> 8) & 0xFF)
#define AL (c->eax & 0xFF)
#define AX (c->eax & 0xFFFF)
#define BX (c->ebx & 0xFFFF)
#define CX (c->ecx & 0xFFFF)
#define DX (c->edx & 0xFFFF)
void set_ax(K16* c, uint32_t v) { c->eax = (c->eax & 0xFFFF0000u) | (v & 0xFFFF); }
void set_bx(K16* c, uint32_t v) { c->ebx = (c->ebx & 0xFFFF0000u) | (v & 0xFFFF); }
void set_cx(K16* c, uint32_t v) { c->ecx = (c->ecx & 0xFFFF0000u) | (v & 0xFFFF); }
void set_dx(K16* c, uint32_t v) { c->edx = (c->edx & 0xFFFF0000u) | (v & 0xFFFF); }
void set_al(K16* c, uint32_t v) { c->eax = (c->eax & 0xFFFFFF00u) | (v & 0xFF); }

bool dos(K16* c) {
    switch (AH) {
    case 0x01: case 0x07: case 0x08: {   // read a key (waiting)
        while (true) { { std::lock_guard<std::mutex> l(in_lock); if (!keys.empty()) { set_al(c, keys.front() & 0xFF); keys.pop_front(); return true; } } k16_irq_wait(c); }
    }
    case 0x02: std::fputc((int)(DX & 0xFF), stderr); return true;
    case 0x06:
        if ((DX & 0xFF) == 0xFF) {
            std::lock_guard<std::mutex> l(in_lock);
            if (keys.empty()) { c->fl |= K16_ZF; set_al(c, 0); } else { c->fl &= ~K16_ZF; set_al(c, keys.front() & 0xFF); keys.pop_front(); }
        } else std::fputc((int)(DX & 0xFF), stderr);
        return true;
    case 0x09: { std::string s; for (uint16_t o = (uint16_t)DX; K16MEM[K16_LIN(c->sr[K16_DS], o)] != '$' && s.size() < 2000; ++o) s += (char)K16MEM[K16_LIN(c->sr[K16_DS], o)]; log("DOS says: %s", s.c_str()); return true; }
    case 0x0B: { std::lock_guard<std::mutex> l(in_lock); set_al(c, keys.empty() ? 0 : 0xFF); return true; }
    case 0x0C: { std::lock_guard<std::mutex> l(in_lock); keys.clear(); } c->eax = (c->eax & 0xFFFF00FFu) | (AL << 8); return dos(c);
    case 0x0E: set_al(c, 1); return true;
    case 0x19: set_al(c, 0); return true;   // drive A:
    case 0x1A: g.dta_seg = c->sr[K16_DS]; g.dta_off = (uint16_t)DX; return true;
    case 0x25: ww16(AL * 4, DX); ww16(AL * 4 + 2, c->sr[K16_DS]); return true;
    case 0x2A: { time_t t = time(nullptr); tm* m = localtime(&t); set_cx(c, (uint32_t)m->tm_year + 1900); set_dx(c, (uint32_t)((m->tm_mon + 1) << 8 | m->tm_mday)); set_al(c, (uint32_t)m->tm_wday); return true; }
    case 0x2C: { time_t t = time(nullptr); tm* m = localtime(&t); set_cx(c, (uint32_t)(m->tm_hour << 8 | m->tm_min)); set_dx(c, (uint32_t)(m->tm_sec << 8 | (ms() / 10) % 100)); return true; }
    case 0x2F: c->sr[K16_ES] = g.dta_seg; set_bx(c, g.dta_off); return true;
    case 0x30: set_ax(c, 0x0005); set_bx(c, 0); set_cx(c, 0); return true;   // DOS 5.0
    case 0x31: g.exited = true; g.tsr = true; g.exit_code = AL; {
            for (auto& b : blocks) if (b.seg == g.psp) { uint16_t keep = std::max<uint16_t>((uint16_t)DX, 6); if (keep < b.paras) { blocks.insert(blocks.begin() + (&b - &blocks[0]) + 1, {(uint16_t)(b.seg + keep), (uint16_t)(b.paras - keep), false}); } break; }
            for (auto& b : blocks) if (b.seg == g.psp) { b.paras = std::max<uint16_t>((uint16_t)DX, 6); break; }
            merge_free();
        }
        log("program at %04X stays resident (%u paragraphs)", g.psp, DX);
        note_changes(g.psp);
        return true;
    case 0x33: set_dx(c, 0); return true;
    case 0x35: set_bx(c, rw16(AL * 4)); c->sr[K16_ES] = rw16(AL * 4 + 2); return true;
    case 0x3B: { std::string d = gstr(c->sr[K16_DS], (uint16_t)DX); std::string h = host_path(d); struct stat st; if (::stat(h.c_str(), &st) || !S_ISDIR(st.st_mode)) { set_cf(c, true, 3); return true; } g.cwd = h.size() > g.game_dir.size() ? h.substr(g.game_dir.size() + 1) : ""; set_cf(c, false); return true; }
    case 0x3C: case 0x3D: case 0x5B: {
        std::string name = gstr(c->sr[K16_DS], (uint16_t)DX), h = host_path(name);
        int flags = AH == 0x3D ? ((AL & 3) == 0 ? O_RDONLY : (AL & 3) == 1 ? O_WRONLY : O_RDWR) : (O_RDWR | O_CREAT | O_TRUNC);
        int fd = ::open(h.c_str(), flags, 0644);
        if (fd < 0) { log("DOS open %s: not found", name.c_str()); set_cf(c, true, 2); return true; }
        set_ax(c, (uint32_t)new_handle(fd)); set_cf(c, false);
        return true;
    }
    case 0x3E: { auto it = handles.find((int)BX); if (it != handles.end()) { ::close(it->second); handles.erase(it); } set_cf(c, false); return true; }
    case 0x3F: case 0x40: {
        uint32_t a = K16_LIN(c->sr[K16_DS], DX);
        if (AH == 0x40 && (BX == 1 || BX == 2)) { log("DOS prints: %.*s", (int)CX, (const char*)K16MEM + a); set_ax(c, CX); set_cf(c, false); return true; }
        if (AH == 0x3F && BX == 0) { set_ax(c, 0); set_cf(c, false); return true; }
        auto it = handles.find((int)BX);
        if (it == handles.end()) { set_cf(c, true, 6); return true; }
        ssize_t n = AH == 0x3F ? ::read(it->second, K16MEM + a, CX) : ::write(it->second, K16MEM + a, CX);
        if (n < 0) { set_cf(c, true, 5); return true; }
        set_ax(c, (uint32_t)n); set_cf(c, false);
        return true;
    }
    case 0x41: { std::string h = host_path(gstr(c->sr[K16_DS], (uint16_t)DX)); set_cf(c, ::unlink(h.c_str()) != 0, 2); return true; }
    case 0x42: {
        auto it = handles.find((int)BX);
        if (it == handles.end()) { set_cf(c, true, 6); return true; }
        off_t off = (off_t)(int32_t)((CX << 16) | DX);
        off_t r = ::lseek(it->second, off, AL == 0 ? SEEK_SET : AL == 1 ? SEEK_CUR : SEEK_END);
        if (r < 0) { set_cf(c, true, 0x19); return true; }
        set_ax(c, (uint32_t)r); set_dx(c, (uint32_t)(r >> 16)); set_cf(c, false);
        return true;
    }
    case 0x43: { std::string h = host_path(gstr(c->sr[K16_DS], (uint16_t)DX)); struct stat st; if (::stat(h.c_str(), &st)) { set_cf(c, true, 2); return true; } set_cx(c, S_ISDIR(st.st_mode) ? 0x10 : 0x20); set_cf(c, false); return true; }
    case 0x44:
        if (AL == 0) { set_dx(c, BX <= 2 ? 0x80D3 : 0x0002); set_cf(c, false); return true; }
        if (AL == 8) { set_ax(c, 1); set_cf(c, false); return true; }
        set_cf(c, true, 1); return true;
    case 0x47: { std::string d = g.cwd; for (char& ch : d) { if (ch == '/') ch = '\\'; ch = (char)toupper((uint8_t)ch); } memcpy(K16MEM + K16_LIN(c->sr[K16_DS], c->esi), d.c_str(), d.size() + 1); set_cf(c, false); return true; }
    case 0x48: { uint16_t largest; uint16_t s = mem_alloc((uint16_t)BX, largest); if (!s) { set_bx(c, largest); set_cf(c, true, 8); } else { set_ax(c, s); set_cf(c, false); } return true; }
    case 0x49: { for (auto& b : blocks) if (b.seg == c->sr[K16_ES]) b.used = false; merge_free(); set_cf(c, false); return true; }
    case 0x4A: {
        uint16_t s = c->sr[K16_ES], want = (uint16_t)BX;
        for (size_t i = 0; i < blocks.size(); ++i) {
            if (blocks[i].seg != s) continue;
            uint32_t avail = blocks[i].paras + ((i + 1 < blocks.size() && !blocks[i + 1].used && blocks[i + 1].seg == s + blocks[i].paras) ? blocks[i + 1].paras : 0);
            if (want > avail) { set_bx(c, avail); set_cf(c, true, 8); return true; }
            if (i + 1 < blocks.size() && !blocks[i + 1].used && blocks[i + 1].seg == s + blocks[i].paras) { blocks[i].paras = (uint16_t)avail; blocks.erase(blocks.begin() + (long)i + 1); }
            if (want < blocks[i].paras) blocks.insert(blocks.begin() + (long)i + 1, {(uint16_t)(s + want), (uint16_t)(blocks[i].paras - want), false});
            blocks[i].paras = want;
            merge_free();
            set_cf(c, false);
            return true;
        }
        set_cf(c, true, 9);
        return true;
    }
    case 0x4C: g.exited = true; g.exit_code = AL; log("program at %04X ends (%u)", g.psp, AL);
        for (auto& b : blocks) if (b.seg == g.psp) b.used = false;
        merge_free();
        return true;
    case 0x4E: {
        std::string pat = gstr(c->sr[K16_DS], (uint16_t)DX);
        for (char& ch : pat) if (ch == '\\') ch = '/';
        size_t sl = pat.rfind('/');
        std::string dir = sl == std::string::npos ? "" : pat.substr(0, sl), mask = sl == std::string::npos ? pat : pat.substr(sl + 1);
        if (mask.size() >= 2 && mask[1] == ':') mask = mask.substr(2);
        find_state = Find();
        find_state.dir = host_path(dir.empty() ? "." : dir);
        if (DIR* d = opendir(find_state.dir.c_str())) {
            while (dirent* e = readdir(d)) if (e->d_name[0] != '.' && wild_match(mask, e->d_name)) find_state.names.push_back(e->d_name);
            closedir(d);
        }
        std::sort(find_state.names.begin(), find_state.names.end());
        set_cf(c, !find_next_fill(), 18);
        return true;
    }
    case 0x4F: set_cf(c, !find_next_fill(), 18); return true;
    case 0x56: { std::string a = host_path(gstr(c->sr[K16_DS], (uint16_t)DX)), b = host_path(gstr(c->sr[K16_ES], (uint16_t)c->edi)); set_cf(c, ::rename(a.c_str(), b.c_str()) != 0, 5); return true; }
    case 0x57: if (AL == 0) { set_cx(c, 0); set_dx(c, 0x2C21); } set_cf(c, false); return true;
    case 0x62: set_bx(c, g.psp); return true;
    default: return false;
    }
}

// the PC-98 BIOS (int 18h): the keyboard and the screen
bool bios18(K16* c) {
    switch (AH) {
    case 0x00:   // read a key, waiting
        while (true) { { std::lock_guard<std::mutex> l(in_lock); if (!keys.empty()) { set_ax(c, keys.front()); keys.pop_front(); return true; } } k16_irq_wait(c); }
    case 0x01: { std::lock_guard<std::mutex> l(in_lock); if (keys.empty()) c->ebx &= 0xFFFF00FFu; else { c->ebx = (c->ebx & 0xFFFF00FFu) | 0x100u; set_ax(c, keys.front()); } return true; }
    case 0x02: set_al(c, 0); return true;   // shift keys
    case 0x04: set_ax(c, AX & 0xFF00); return true;
    case 0x0C: text_on = true; return true;
    case 0x0D: text_on = false; return true;
    case 0x14: {   // a character's pattern into BX:CX: DX = JIS code (DH 0: half-width DL)
        uint16_t rows[16];
        bool wide;
        uint8_t hi = (uint8_t)(DX >> 8), lo = (uint8_t)DX;
        glyph(hi >= 0x80 ? 0 : hi, lo, rows, wide);
        uint32_t a = K16_LIN(BX, CX);
        bool full = hi != 0;
        K16MEM[a] = full ? 2 : 1; K16MEM[a + 1] = 2;   // size: bytes across, 8-line units
        for (int r = 0; r < 16; ++r) {
            if (full) { K16MEM[a + 2 + 2 * r] = (uint8_t)(rows[r] >> 8); K16MEM[a + 3 + 2 * r] = (uint8_t)rows[r]; }
            else K16MEM[a + 2 + r] = (uint8_t)(rows[r] >> 8);
        }
        return true;
    }
    case 0x0A: case 0x0B: case 0x0E: case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13: case 0x16:
        if (AH == 0x0B) set_al(c, 0);
        return true;   // the text screen: modes, cursor
    case 0x40: graphics_on = true; return true;
    case 0x41: graphics_on = false; return true;
    case 0x42: return true;   // graphics mode (640x400 colour expected)
    case 0x43: return true;   // 8-colour palette
    default: return false;
    }
}

// the mouse (int 33h)
uint16_t mouse_handler_seg = 0, mouse_handler_off = 0, mouse_handler_mask = 0;
bool mouse33(K16* c) {
    std::lock_guard<std::mutex> l(in_lock);
    switch (AX) {
    case 0x00: set_ax(c, 0xFFFF); set_bx(c, 2); return true;
    case 0x01: case 0x02: return true;   // show / hide the pointer (PocketKiln draws none: touch)
    case 0x03: set_bx(c, (uint32_t)mouse_b); set_cx(c, (uint32_t)mouse_x); set_dx(c, (uint32_t)mouse_y); return true;
    case 0x04: mouse_x = std::clamp((int)(int16_t)CX, mouse_minx, mouse_maxx); mouse_y = std::clamp((int)(int16_t)DX, mouse_miny, mouse_maxy); return true;
    case 0x05: case 0x06: set_ax(c, (uint32_t)mouse_b); set_bx(c, 0); set_cx(c, (uint32_t)mouse_x); set_dx(c, (uint32_t)mouse_y); return true;
    case 0x07: mouse_minx = (int16_t)CX; mouse_maxx = (int16_t)DX; return true;
    case 0x08: mouse_miny = (int16_t)CX; mouse_maxy = (int16_t)DX; return true;
    case 0x0B: set_cx(c, 0); set_dx(c, 0); return true;
    case 0x0C: mouse_handler_mask = (uint16_t)CX; mouse_handler_seg = c->sr[K16_ES]; mouse_handler_off = (uint16_t)DX; return true;
    case 0x0F: case 0x10: case 0x13: case 0x1A: case 0x1D: return true;
    case 0x15: set_bx(c, 64); return true;
    case 0x16: case 0x17: return true;
    case 0x21: set_ax(c, 0xFFFF); set_bx(c, 2); return true;
    default: return false;
    }
}

}  // namespace

extern "C" {

int k16_bios_int(K16* c, uint32_t n) {
    switch (n) {
    case 0x20: g.exited = true; for (auto& b : blocks) if (b.seg == g.psp) b.used = false; merge_free(); return 1;
    case 0x21: return dos(c);
    case 0x18: return bios18(c);
    case 0x33: return mouse33(c);
    case 0x1C: return 1;   // (calendar / timer BIOS)
    default: return 0;
    }
}

// ---- I/O ports
uint32_t k16_in(K16* c, uint32_t port, int bytes) {
    (void)c; (void)bytes;
    switch (port & 0xFFFF) {
    case 0x60: case 0xA0: {   // GDC status: bit 5 = in the vertical retrace (about the first 1.3 ms of each frame)
        double t = us();
        double phase = t - FRAME_US * (double)(uint64_t)(t / FRAME_US);
        uint32_t s = 0x04 | (phase < 1300 ? 0x20 : 0);   // (FIFO empty)
        if (k16_irq) k16_irq_service(c);
        return s;
    }
    case 0x02: return pic_mask;
    case 0x0A: return slave_mask;   // slave IMR
    case 0xA9: {   // kanji character generator: a row of the pattern (A1 second byte, A3 first byte - 20h, A5 row + bit 5 right half)
        uint16_t rows[16];
        bool wide;
        if (!glyph(kanji_hi ? (uint8_t)(kanji_hi + 0x20) : 0, kanji_lo, rows, wide)) return 0;
        uint16_t v = rows[kanji_line & 15];
        return (kanji_line & 0x20) ? (uint8_t)(v >> 8) : (uint8_t)v;   // bit 5 clear: the right half
    }
    case 0x31: return 0x00;
    case 0x33: return 0x00;
    case 0x35: return 0x00;
    case 0x41: return 0x00;   // keyboard data
    case 0x43: return 0x00;
    case 0x7FD9: case 0x7FDB: case 0x7FDD: return 0;   // the bus mouse
    default: {
        uint32_t sv;
        if (k16snd::io_in(port & 0xFFFF, us(), sv)) return sv;   // the 86 sound board
    }
        if (getenv("KILN_TRACE_PORTS")) {
            static std::set<uint32_t> seen;
            if (seen.insert(port & 0xFFFF).second) log("in from port %04X (not done) at %04X", port & 0xFFFF, c->sr[K16_CS]);
        }
        return 0xFF;
    }
}

void k16_out(K16* c, uint32_t port, uint32_t v, int bytes) {
    (void)c; (void)bytes;
    switch (port & 0xFFFF) {
    case 0x00: return;   // PIC EOI
    case 0x02: if (getenv("KILN_TRACE_SND")) log("PIC mask %02X -> %02X from %04X", pic_mask, v & 0xFF, c ? c->sr[K16_CS] : 0); pic_mask = (uint8_t)v; return;
    case 0x08: return;
    case 0x0A: slave_mask = (uint8_t)v; return;
    case 0x5F: return;   // the wait port
    case 0x64: vsync_armed = true; return;
    case 0x68: return;   // mode flip-flop 1
    case 0x6A:            // mode flip-flop 2: 0 digital 8 colours, 1 analog 16
        if ((v & 0xFE) == 0) analog = v & 1;
        return;
    case 0x7C: grcg_mode = (uint8_t)v; grcg_next = 0; k16_vram_hook = (grcg_mode & 0x80) ? 1 : 0; return;
    case 0x7E: grcg_tile[grcg_next] = (uint8_t)v; grcg_next = (grcg_next + 1) & 3; return;
    case 0x62:            // the text GDC's commands: start / stop the display
        if (v == 0x0D) text_on = true; else if (v == 0x0C) text_on = false;
        return;
    case 0xA2: return;   // GDC commands (graphics on/off, scrolling: not done)
    case 0xA4: display_page = v & 1; return;
    case 0xA6: set_access_page((int)(v & 1)); return;
    case 0xA8: if (analog) pal_index = v & 15; else digital_pal[3] = (uint8_t)v; return;
    case 0xAA: if (analog) pal[pal_index][1] = (uint8_t)(v & 15); else digital_pal[1] = (uint8_t)v; return;
    case 0xAC: if (analog) pal[pal_index][0] = (uint8_t)(v & 15); else digital_pal[2] = (uint8_t)v; return;
    case 0xAE: if (analog) pal[pal_index][2] = (uint8_t)(v & 15); else digital_pal[0] = (uint8_t)v; return;
    case 0xA1: kanji_lo = (uint8_t)v; return;
    case 0xA3: kanji_hi = (uint8_t)v; return;
    case 0xA5: kanji_line = (uint8_t)v; return;
    case 0x71: {   // timer channel 0's count, low then high
        if (pit_byte == 0) pit_count = (pit_count & 0xFF00) | (v & 0xFF); else pit_count = (pit_count & 0xFF) | ((v & 0xFF) << 8);
        pit_byte ^= 1;
        next_timer_us = us();
        return;
    }
    case 0x77: pit_byte = 0; return;
    default:
        if (k16snd::io_out(port & 0xFFFF, v, us())) return;   // the 86 sound board
        if (getenv("KILN_TRACE_PORTS")) {
            static std::set<uint32_t> seen;
            if (seen.insert(port & 0xFFFF).second) log("out %02X to port %04X (not done)", v & 0xFF, port & 0xFFFF);
        }
        return;
    }
}

// ---- video memory through the graphics charger
void k16_vram_wr(uint32_t a, uint32_t v, int bytes) {
    for (int b = 0; b < bytes; ++b, ++a, v >>= 8) {
        uint32_t off = a >= 0xE0000 ? a - 0xE0000 : (a - 0xA8000) & 0x7FFF;
        if (!(grcg_mode & 0x80)) { K16MEM[a] = (uint8_t)v; continue; }
        uint8_t d = (uint8_t)v;
        for (int k = 0; k < 4; ++k) {
            if (grcg_mode & (1 << k)) continue;   // that plane is left alone
            uint8_t& p = K16MEM[PLANE[k] + off];
            if (grcg_mode & 0x40) p = (uint8_t)((p & ~d) | (grcg_tile[k] & d));   // read-modify-write
            else p = grcg_tile[k];                                              // tile write
        }
    }
}
uint32_t k16_vram_rd(uint32_t a, int bytes) {
    uint32_t r = 0;
    for (int b = 0; b < bytes; ++b, ++a) {
        uint32_t off = a >= 0xE0000 ? a - 0xE0000 : (a - 0xA8000) & 0x7FFF;
        uint8_t v;
        if ((grcg_mode & 0xC0) == 0x80) {   // tile compare: pixels matching the tile colour in every enabled plane
            v = 0xFF;
            for (int k = 0; k < 4; ++k) if (!(grcg_mode & (1 << k))) v &= (uint8_t)~(K16MEM[PLANE[k] + off] ^ grcg_tile[k]);
        } else v = K16MEM[a];
        r |= (uint32_t)v << (8 * b);
    }
    return r;
}

// ---- hardware interrupts: the vsync (INT 0Ah, IRQ 2) and the timer (INT 08h, IRQ 0)
// debugging: KILN_WATCH="start-end" (linear): the first change in that memory is logged, with where it was noticed
extern "C" void k16_watch_check(K16* c, const char* where) {
    static const char* w = getenv("KILN_WATCH");
    if (!w) return;
    static uint32_t a0 = 0, a1 = 0; static std::vector<uint8_t> was; static bool done = false;
    if (!a0) { sscanf(w, "%x-%x", &a0, &a1); was.assign(K16MEM + a0, K16MEM + a1); }
    if (done || !memcmp(was.data(), K16MEM + a0, a1 - a0)) return;
    done = true;
    uint32_t k = 0; while (was[k] == K16MEM[a0 + k]) ++k;
    log("watch: %05X changed (%02X -> %02X), noticed at %s: cs %04X ds %04X es %04X si %04X di %04X cx %04X, last int %02X ax %04X", a0 + k, was[k],
        K16MEM[a0 + k], where, c->sr[K16_CS], c->sr[K16_DS], c->sr[K16_ES], (unsigned)(c->esi & 0xFFFF), (unsigned)(c->edi & 0xFFFF),
        (unsigned)(c->ecx & 0xFFFF), k16_last_int, k16_last_ax);
}

static void hw_int(K16* c, uint32_t vec) {
    uint16_t off = rw16(vec * 4), seg = rw16(vec * 4 + 2);
    if (seg == K16_STUB_SEG || (!seg && !off)) return;
    in_irq = true;
    // (the interrupted code's place: a return address the handler's iret pops; recompiled code resumes after)
    k16_push16(c, c->fl);
    k16_push16(c, c->sr[K16_CS]);
    k16_push16(c, 0);
    uint32_t keep_fl = c->fl;
    c->fl &= ~K16_IF;
    k16::run(c, seg, off);
    c->fl = (c->fl & ~K16_IF) | (keep_fl & K16_IF);
    in_irq = false;
}
void k16_irq_service(K16* c) {
    k16_irq = 0;
    k16_watch_check(c, "irq service");
    if (in_irq || !(c->fl & K16_IF)) return;
    uint16_t cs = c->sr[K16_CS];
    double t = us();
    if (t >= next_vsync_us) {
        next_vsync_us = t + FRAME_US - std::fmod(t, FRAME_US) ;
        ++frames;
        pc98::frame();
        if (vsync_armed && !(pic_mask & 0x04)) { vsync_armed = false; hw_int(c, 0x0A); }
    }
    if (pit_count && !(pic_mask & 0x01) && t >= next_timer_us) {
        double period = (pit_count ? pit_count : 65536) * 1e6 / PIT_HZ;
        next_timer_us = std::max(next_timer_us + period, t - 4 * period);
        hw_int(c, 0x08);
        ++timer_ints;
    }
    // the sound board (INT 0: IRQ 3, vector 0Bh): FM timers, the PCM FIFO's level
    if (k16snd::update(t)) {
        if (getenv("KILN_TRACE_SND")) {
            static double next = 0;
            if (t >= next) {
                next = t + 1e6;
                std::string v;
                for (int k = 0x08; k <= 0x15; ++k) { char b8[24]; snprintf(b8, sizeof b8, " %02X=%04X:%04X", k, rw16(k * 4 + 2), rw16(k * 4)); v += b8; }
                log("sound irq: master mask %02X, slave mask %02X, pit count %u, timer ints %u;%s", pic_mask, slave_mask, pit_count, timer_ints, v.c_str());
                timer_ints = 0;
            }
        }
        if (!(pic_mask & 0x08)) hw_int(c, 0x0B);
    }
    c->sr[K16_CS] = cs;
}
void k16_irq_wait(K16* c) {
    usleep(500);
    k16_irq = 1;
    k16_irq_service(c);
}

} // extern "C"

namespace pc98 {

uint32_t now_ms() { return ms(); }

void reset() {
    k16snd::reset();
    memset(page_store, 0, sizeof page_store);
    // the BIOS's data: 16-colour graphics (0x54D bit 6), a 10 MHz-line machine (0x501), 640 KB
    K16MEM[0x501] = 0x00;
    K16MEM[0x54C] = 0x00;
    K16MEM[0x54D] = 0x40;
    K16MEM[0x45C] = 0x00;
    // every vector points at the runtime's stub segment
    for (int i = 0; i < 256; ++i) { ww16(i * 4, (uint32_t)i); ww16(i * 4 + 2, K16_STUB_SEG); }
    // DOS memory: from 0x0400 (after DOS's own) to the end of 640 KB
    blocks = {{0x0060, 0x03A0, true}, {0x0400, (uint16_t)(0xA000 - 0x0400), false}};
    for (int i = 0; i < 16; ++i) { pal[i][0] = (i & 2) ? 15 : 0; pal[i][1] = (i & 4) ? 15 : 0; pal[i][2] = (i & 1) ? 15 : 0; }
    if (!ticker_started.exchange(true))
        std::thread([] { while (true) { usleep(1000); k16_irq = 1; } }).detach();
}

// a program's memory: from psp, as DOS would give it (k16_dosload says how much)
bool claim(uint16_t psp, uint32_t paras) {
    for (size_t i = 0; i < blocks.size(); ++i) {
        Block b = blocks[i];
        if (b.used || psp < b.seg || psp >= b.seg + b.paras) continue;
        uint32_t end = (uint32_t)b.seg + b.paras;
        uint32_t take = std::min<uint32_t>(std::max<uint32_t>(paras, 0x10), end - psp);
        std::vector<Block> nb;
        if (psp > b.seg) nb.push_back({b.seg, (uint16_t)(psp - b.seg), false});
        nb.push_back({psp, (uint16_t)take, true});
        if (psp + take < end) nb.push_back({(uint16_t)(psp + take), (uint16_t)(end - psp - take), false});
        blocks.erase(blocks.begin() + (long)i);
        blocks.insert(blocks.begin() + (long)i, nb.begin(), nb.end());
        return true;
    }
    return false;
}

void frame() { if (g.frame_hook) g.frame_hook(); }

void render(uint32_t* rgba) {
    const uint8_t* pl[4];
    for (int k = 0; k < 4; ++k) pl[k] = display_page == access_page ? K16MEM + PLANE[k] : page_store[display_page][k];
    uint32_t lut[16];
    for (int i = 0; i < 16; ++i) {
        uint32_t r, gg, b;
        if (analog) { r = pal[i][0] * 17u; gg = pal[i][1] * 17u; b = pal[i][2] * 17u; }
        else { r = (i & 2) ? 255 : 0; gg = (i & 4) ? 255 : 0; b = (i & 1) ? 255 : 0; }
        lut[i] = 0xFF000000u | b << 16 | gg << 8 | r;
    }
    for (int y = 0; y < 400; ++y)
        for (int xb = 0; xb < 80; ++xb) {
            uint32_t o = (uint32_t)y * 80 + (uint32_t)xb;
            uint8_t B = pl[0][o], R = pl[1][o], G = pl[2][o], I = pl[3][o];
            for (int bit = 0; bit < 8; ++bit) {
                int s = 7 - bit;
                int ci = ((B >> s) & 1) | ((R >> s) & 1) << 1 | ((G >> s) & 1) << 2 | ((I >> s) & 1) << 3;
                rgba[y * 640 + xb * 8 + bit] = graphics_on ? lut[ci] : 0xFF000000u;
            }
        }
    // the text screen over it: 80x25 cells at A000 (codes) and A200 (attributes: bit 0 shown, 2 reverse, 3 underline,
    // 5-7 colour B R G). A full-width character is a code in each of its two cells; the first one draws both
    if (!text_on || font.empty()) return;
    for (int row = 0; row < 25; ++row)
        for (int col = 0; col < 80; ++col) {
            uint32_t o = (uint32_t)(row * 80 + col) * 2;
            uint16_t code = rw16(0xA0000 + o);
            uint8_t attr = K16MEM[0xA2000 + o];
            if (!(attr & 1)) continue;
            uint8_t lo = (uint8_t)code, hi = (uint8_t)(code >> 8);
            uint16_t rows[16];
            bool wide = false;
            if (lo >= 0x01 && lo <= 0x5D && hi >= 0x21) {           // a full-width character: first byte - 20h, second
                if (hi & 0x80) continue;                                  // its right half (second byte | 80h)
                glyph((uint8_t)(lo + 0x20), hi, rows, wide);
            } else glyph(0, lo, rows, wide);
            bool rev = attr & 4, ul = attr & 8;
            if (!rev && !ul && code == 0x20) continue;
            int b = (attr >> 5) & 1, r = (attr >> 6) & 1, gr = (attr >> 7) & 1;
            uint32_t colr = 0xFF000000u | (b ? 0xFF0000u : 0) | (gr ? 0xFF00u : 0) | (r ? 0xFFu : 0);
            int w = wide ? 16 : 8;
            for (int y = 0; y < 16; ++y) {
                uint16_t bits = rows[y];
                if (ul && y == 15) bits = 0xFFFF;
                if (rev) bits = (uint16_t)~bits;
                for (int x = 0; x < w && col * 8 + x < 640; ++x)
                    if (bits & (0x8000 >> x)) rgba[(row * 16 + y) * 640 + col * 8 + x] = colr;
            }
        }
}

// a program's environment (at segment 0300, in DOS's own memory) and command line (its PSP at 80h)
// a BDF font's glyphs into the table: 16 rows, ascent 14 (Shinonome's), a byte (8 wide) or two (16 wide) per row
static bool read_bdf(const std::string& path, std::vector<uint8_t>& d, bool kanji) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char line[256];
    int enc = -1, bw = 0, bh = 0, bx = 0, by = 0, row = -1;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "ENCODING ", 9)) enc = atoi(line + 9);
        else if (!strncmp(line, "BBX ", 4)) sscanf(line + 4, "%d %d %d %d", &bw, &bh, &bx, &by);
        else if (!strncmp(line, "BITMAP", 6)) row = 0;
        else if (!strncmp(line, "ENDCHAR", 7)) { row = -1; enc = -1; }
        else if (row >= 0 && enc >= 0) {
            unsigned v = (unsigned)strtoul(line, nullptr, 16);
            int rr = 16 - 2 - (by + bh) + row++;
            if (rr < 0 || rr >= 16) continue;
            if (!kanji) { if (enc < 256) d[enc * 16 + rr] = (uint8_t)v; }
            else {
                int hi = enc >> 8, lo = enc & 0xFF;
                if (hi < 0x21 || hi > 0x7E || lo < 0x21 || lo > 0x7E) continue;
                size_t o = 4096 + (size_t)((hi - 0x21) * 94 + (lo - 0x21)) * 32 + (size_t)rr * 2;
                d[o] = (uint8_t)(v >> 8); d[o + 1] = (uint8_t)v;
            }
        }
    }
    fclose(f);
    return true;
}

bool load_font(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {   // a folder with the Shinonome BDF files
        std::vector<uint8_t> d(4096 + 94 * 94 * 32, 0);
        if (!read_bdf(path + "/shnm8x16r.bdf", d, false) || !read_bdf(path + "/shnmk16.bdf", d, true)) return false;
        font.swap(d);
        return true;
    }
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> d(4096 + 94 * 94 * 32);
    size_t n = fread(d.data(), 1, d.size(), f);
    fclose(f);
    if (n != d.size()) return false;
    font.swap(d);
    return true;
}

void note_image(uint16_t psp, uint32_t bytes) {
    uint32_t at = (uint32_t)psp * 16 + 0x100;
    images[psp] = {at, std::vector<uint8_t>(K16MEM + at, K16MEM + at + bytes)};
}

void set_program(uint16_t psp, const std::string& name, const std::string& args) {
    const uint32_t env = 0x0300 * 16;
    std::string e = std::string("PATH=A:\\") + '\0' + "COMSPEC=A:\\COMMAND.COM" + '\0' + '\0' + '\1' + '\0' + "A:\\" + name + '\0';
    memset(K16MEM + env, 0, 0x200);
    memcpy(K16MEM + env, e.data(), e.size());
    ww16((uint32_t)psp * 16 + 0x2C, 0x0300);
    std::string t = args.empty() ? "" : " " + args;
    if (t.size() > 126) t.resize(126);
    K16MEM[(uint32_t)psp * 16 + 0x80] = (uint8_t)t.size();
    memcpy(K16MEM + (uint32_t)psp * 16 + 0x81, t.data(), t.size());
    K16MEM[(uint32_t)psp * 16 + 0x81 + t.size()] = 0x0D;
}

void mouse_set(int x, int y, int buttons) { std::lock_guard<std::mutex> l(in_lock); mouse_x = std::clamp(x, mouse_minx, mouse_maxx); mouse_y = std::clamp(y, mouse_miny, mouse_maxy); mouse_b = buttons; }
void key_press(int code, bool down) { if (!down) return; std::lock_guard<std::mutex> l(in_lock); keys.push_back((uint16_t)code); }

} // namespace pc98
