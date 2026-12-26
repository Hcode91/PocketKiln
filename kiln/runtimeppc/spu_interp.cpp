// PocketKiln PS3 runtime - SPU interpreter and MFC. Instruction semantics follow the Cell BE SPU ISA 1.2;
// registers are kept host-order (see VB/VW in ppu_rt.h: element 0 is the big-endian first one, the preferred slot).
// DMA completes immediately, so tag status always reads "done".
// SPDX-License-Identifier: MIT
#include <chrono>
#include "spu_core.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include "ppu_host.h"

#include <cmath>
#include <mutex>
#include <set>
#include <thread>

namespace ps3 {

typedef unsigned __int128 u128;
static inline u128 q(const PV& v) { return ((u128)v.u64[1] << 64) | v.u64[0]; }
static inline void setq(PV& v, u128 x) { v.u64[0] = (uint64_t)x; v.u64[1] = (uint64_t)(x >> 64); }
static inline float f32(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t u32f(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
// denormals flush to zero; a NaN comes out as one fixed NaN (which one the host makes depends on how its compiler
// ordered the operands, and recompiled code must give the same)

uint64_t gcm_flip_count();
void gcm_waits(uint64_t& commands_us, uint64_t& show_us);
static std::atomic<uint64_t> g_rec_branches{0};
// SPU speed, every 10 s in the log: instructions run (all SPUs) and frames shown
static std::atomic<uint64_t> g_spu_total{0};
static void spu_stats(uint64_t add) {
    g_spu_total += add;
    static std::atomic<int64_t> last_us{0};
    static uint64_t last_insns = 0, last_flips = 0;
    int64_t now = (int64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t l = last_us.load();
    if (l == 0) { last_us.compare_exchange_strong(l, now); return; }
    if (now - l < 10000000 || !last_us.compare_exchange_strong(l, now)) return;
    uint64_t t = g_spu_total.load(), f = gcm_flip_count();
    double secs = (now - l) / 1e6;
    static uint64_t last_br = 0;
    uint64_t br = g_rec_branches.load();
    log("SPU: %.1f million interpreted instructions and %.1f million recompiled branches a second (all SPUs), %.1f frames a second",
        (t - last_insns) / secs / 1e6, (br - last_br) / secs / 1e6, (f - last_flips) / secs);
    static uint64_t last_wait = 0, last_show = 0;
    uint64_t wait = 0, show = 0;
    gcm_waits(wait, show);
    if (f > last_flips) log("speed: the rsx thread, ms of each frame: waiting for the game's commands %.1f, showing the picture %.1f",
                            (wait - last_wait) / 1e3 / (double)(f - last_flips), (show - last_show) / 1e3 / (double)(f - last_flips));
    last_wait = wait; last_show = show;
    if (f > last_flips) {
        std::string cpu = ps3::cpu_report(f - last_flips);
        if (!cpu.empty()) log("speed: processor time of each frame, ms: %s", cpu.c_str());
    } else ps3::cpu_report(0);
    static int told = 0;
    static const bool always = getenv("KILN_PS3_THREADS") != nullptr;   // (desktop: the report with every speed line)
    if (always || (f == last_flips && f > 0 && told < 3)) { ++told; ps3::stuck_report(); }
    last_insns = t; last_flips = f; last_br = br;
}
// desktop: KILN_SPU_PROF logs where interpreted SPU time goes (4 KB pages of local store; recompiled code isn't counted)
static std::atomic<uint64_t> g_prof[2][64];
static void spu_prof(uint32_t pc, bool group) {
    g_prof[group][pc >> 12]++;
    static std::atomic<uint64_t> n{0};
    if ((++n % 200000000) == 0) for (int k = 0; k < 2; ++k) { std::string o; for (int i = 0; i < 64; ++i) if (g_prof[k][i] > n / 200) o += " " + std::to_string(i) + ":" + std::to_string(g_prof[k][i] * 100 / n) + "%"; log("SPU prof %s (4K pages):%s", k ? "thread groups" : "SPURS", o.c_str()); }
}
std::atomic_flag g_line_locks[1024];   // see LineLock (ppu_host.h)

static int rec_rdch(SpuState* s, uint32_t ch, uint32_t* v);
static int rec_rchcnt(SpuState* s, uint32_t ch, uint32_t* v);
static int rec_wrch(SpuState* s, uint8_t*, uint32_t ch, uint32_t v);
const SpuSection* g_spu_sections = nullptr;
unsigned g_spu_sections_n = 0;

SpuCore::SpuCore() {
    memset(r, 0, sizeof r);
    memset(ls, 0, sizeof ls);
    pc = 0; budget = 0; code_written = 0; ints = 0;
    rdch = rec_rdch; wrch = rec_wrch; rchcnt = rec_rchcnt;
    static const bool off = getenv("KILN_SPU_INTERP") != nullptr;   // desktop: compare against the interpreter alone
    rec_on = g_spu_sections_n && !off;
}

// the sections by where their bytes are in the game's memory (those that say)
static const std::vector<std::array<uint32_t, 3>>& sections_by_ea() {   // {from, to, section}
    static std::vector<std::array<uint32_t, 3>> v;
    static std::once_flag once;
    std::call_once(once, [] {
        for (unsigned i = 0; i < g_spu_sections_n; ++i) {
            const SpuSection& s = g_spu_sections[i];
            if (s.ea) v.push_back({s.ea, s.ea + (s.hi - s.lo), i});
        }
        std::sort(v.begin(), v.end());
    });
    return v;
}

// whether [a, a+n) (less the place's delta: in the section's own addresses) touches a line of s that holds code
static bool touches_code(const SpuSection& s, uint32_t a, uint32_t n) {
    uint32_t base = s.lo & ~15u;
    if (a >= s.hi || a + n <= base) return false;
    uint32_t l0 = (std::max(a, base) - base) >> 4, l1 = (std::min(a + n, s.hi) - 1 - base) >> 4;
    for (uint32_t l = l0; l <= l1; ++l)
        if ((s.lines[l >> 3] >> (l & 7)) & 1) return true;
    return false;
}

// whether local store holds the section's code delta bytes on from where it was built for (its code lines; the data
// between them may be anything)
bool SpuCore::code_matches(const SpuSection& s, uint32_t delta) const {
    uint32_t base = s.lo & ~15u, nl = (s.hi - base + 15) >> 4;
    for (uint32_t l = 0; l < nl;) {
        if (!((s.lines[l >> 3] >> (l & 7)) & 1)) { ++l; continue; }
        uint32_t e = l;
        while (e < nl && ((s.lines[e >> 3] >> (e & 7)) & 1)) ++e;   // a run of code lines
        uint32_t a = std::max(base + 16 * l, s.lo), b = std::min(base + 16 * e, s.hi);
        if (memcmp(ls + a + delta, s.code + (a - s.lo), b - a)) return false;
        l = e;
    }
    return true;
}

int SpuCore::add_place(int sec, uint32_t delta, int8_t state) {
    const SpuSection& s = g_spu_sections[sec];
    for (size_t i = 0; i < places.size(); ++i)
        if (places[i].sec == sec && places[i].delta == delta) { places.erase(places.begin() + (long)i); break; }
    if (places.size() >= 24) places.pop_back();
    Place p;
    p.sec = sec; p.delta = delta; p.lo = s.lo + delta; p.hi = s.hi + delta; p.state = state;
    places.insert(places.begin(), p);
    rec_cur = -1;
    pl_lo = LS_SIZE; pl_hi = 0;
    for (const Place& q : places) { pl_lo = std::min(pl_lo, q.lo & ~15u); pl_hi = std::max(pl_hi, q.hi); }
    return 0;
}

void SpuCore::note_load(uint32_t lsa, uint32_t ea, uint32_t size) {
    ++load_epoch;
    if (!rec_on || size < 16) return;
    const auto& v = sections_by_ea();
    // the sections whose bytes [ea, ea + size) takes from
    auto it = std::upper_bound(v.begin(), v.end(), std::array<uint32_t, 3>{ea, 0xFFFFFFFFu, 0xFFFFFFFFu});
    if (it != v.begin()) --it;
    for (; it != v.end() && (*it)[0] < ea + size; ++it) {
        if ((*it)[1] <= ea) continue;
        const SpuSection& s = g_spu_sections[(*it)[2]];
        // the section's first byte lands at lsa - (ea - s.ea)
        int64_t first = (int64_t)lsa + ((int64_t)s.ea - (int64_t)ea);
        if (first < 0 || first + (int64_t)(s.hi - s.lo) > (int64_t)LS_SIZE) continue;
        uint32_t delta = (uint32_t)first - s.lo;
        if (delta & 15) continue;
        add_place((int)(*it)[2], delta, -1);
    }
}

void SpuCore::ls_written_slow(uint32_t a, uint32_t n) {
    for (size_t i = 0; i < places.size(); ++i) {
        Place& p = places[i];
        if (p.state == -1 || a >= p.hi || a + n <= (p.lo & ~15u)) continue;
        if (touches_code(g_spu_sections[p.sec], a - p.delta, n)) {
            p.state = -1;
            if (rec_cur == (int)i) rec_cur = -1;
        }
    }
}

// the place pc is in whose section's bytes are in local store now, or -1
int SpuCore::rec_find(uint32_t at) {
    for (size_t i = 0; i < places.size(); ++i) {
        Place& p = places[i];
        if (at < p.lo || at >= p.hi) continue;
        if (p.state < 0) p.state = code_matches(g_spu_sections[p.sec], p.delta);
        if (p.state) return (int)i;
    }
    // none placed there: a section built for there that came in a way not seen (looked for once per transfer)
    uint32_t page = (at & (LS_SIZE - 1)) >> 8;
    if (miss_epoch[page] == load_epoch) return -1;
    for (unsigned i = 0; i < g_spu_sections_n; ++i) {
        const SpuSection& s = g_spu_sections[i];
        if (at < s.lo || at >= s.hi) continue;
        bool placed = false;
        for (const Place& p : places) placed |= p.sec == (int)i && p.delta == 0;
        if (placed || !code_matches(s, 0)) continue;
        return add_place((int)i, 0, 1);
    }
    miss_epoch[page] = load_epoch;
    return -1;
}

// ---- channels the SPU itself answers (the MFC, events, the decrementer): for the interpreter and recompiled code
void SpuCore::ch_count(uint32_t ch, uint32_t& v) {
    switch (ch) {
    case 24: case 27: case 21: case 16: case 17: case 18: case 19: case 20: case 22: case 23: v = 1; return;
    case 25: v = list_stall ? 1 : 0; return;
    case 0: v = (pending_events() & event_mask) ? 1 : 0; if (v) return; [[fallthrough]];
    default: v = on_rchcnt ? on_rchcnt(*this, ch) : 0;
    }
}
// false: the host's channel (mailboxes, signals), or (with !may_wait) a read that would wait
bool SpuCore::ch_read(uint32_t ch, uint32_t& v, bool may_wait) {
    switch (ch) {
    case 24: v = tag_mask; return true;            // MFC_RdTagStat: everything done
    case 25: v = list_stall; list_stall = 0; return true;
    case 27: v = atomic_stat; return true;
    case 11: v = event_mask; return true;
    case 13: v = 0; return true;
    case 15: v = srr0; return true;
    case 8: v = dec - (uint32_t)((now_us() - dec_start_us) * 80); return true;
    case 0:   // SPU_RdEventStat: waits for an enabled event (a lost reservation is what job managers wait for)
        if (pending_events() & event_mask) { v = event_stat & event_mask; return true; }
        if (event_mask & 0x400 && reserved) {
            if (!may_wait) return false;
            while (!(pending_events() & event_mask)) std::this_thread::sleep_for(std::chrono::microseconds(20));
            v = event_stat & event_mask;
            return true;
        }
        return false;
    }
    return false;
}
// false: the host's channel
bool SpuCore::ch_write(uint32_t ch, uint32_t v) {
    switch (ch) {
    case 16: mfc_lsa = v; return true;
    case 17: mfc_eah = v; return true;
    case 18: mfc_eal = v; return true;
    case 19: mfc_size = v & 0xFFFF; return true;
    case 20: mfc_tag = v & 31; return true;
    case 21: mfc_cmd(v); return true;
    case 22: tag_mask = v; return true;
    case 23: tag_update = v; return true;
    case 26:   // MFC_WrListStallAck: the halted list goes on
        list_stall &= ~(1u << (v & 31));
        run_list(v & 31);
        return true;
    case 1: event_mask = v; return true;
    case 2: event_stat &= ~v; return true;
    case 7: dec = v; dec_start_us = (uint32_t)now_us(); return true;
    case 14: srr0 = v; return true;
    case 9: case 12: return true;   // MFC_WrMSSyncReq, ...
    }
    return false;
}
// recompiled code's channels: 0 the interpreter does it (the host's channel, or a wait), 1 done, 2 done but it brought
// in new code over the running code's (a DMA): the code goes back to the runtime
static int rec_rdch(SpuState* s, uint32_t ch, uint32_t* v) { return ((SpuCore*)s)->ch_read(ch, *v, false) ? 1 : 0; }
static int rec_rchcnt(SpuState* s, uint32_t ch, uint32_t* v) { ((SpuCore*)s)->ch_count(ch, *v); return 1; }
static int rec_wrch(SpuState* s, uint8_t*, uint32_t ch, uint32_t v) {
    SpuCore* c = (SpuCore*)s;
    int cur = c->rec_cur;
    uint32_t epoch = c->load_epoch;
    if (!c->ch_write(ch, v)) return 0;
    // (a transfer can also put another section where this one is: the places are looked at again)
    if (epoch != c->load_epoch && c->rec_cur >= 0) { const SpuCore::Place& p = c->places[(size_t)c->rec_cur]; if (p.state != 1) c->rec_cur = -1; }
    return cur >= 0 && c->rec_cur < 0 ? 2 : 1;
}

// Code that keeps running here without recompiled code: where it was loaded from, once, in the log ("SPU code to
// recompile"), for a game's spu_images (the recompiler takes such code from the EBOOT by those numbers)
void SpuCore::learn_code(uint32_t at) {
    const Get* g = nullptr;
    for (uint32_t k = 0; k < 32; ++k)
        if (gets[k].size && at >= gets[k].lsa && at < gets[k].lsa + gets[k].size) { g = &gets[k]; break; }
    if (!g) return;
    uint32_t lsa = g->lsa, ea = g->ea, end = g->lsa + g->size;
    for (bool grew = true; grew;) {   // transfers that continue it (code comes in pieces)
        grew = false;
        for (uint32_t k = 0; k < 32; ++k) {
            const Get& o = gets[k];
            if (!o.size) continue;
            if (o.lsa == end && o.ea == ea + (end - lsa)) { end += o.size; grew = true; }
            else if (o.lsa + o.size == lsa && o.ea + o.size == ea) { lsa = o.lsa; ea = o.ea; grew = true; }
        }
    }
    static std::mutex m;
    static std::set<uint64_t> seen;
    std::lock_guard<std::mutex> lk(m);
    if (!seen.insert((uint64_t)ea << 32 | lsa).second) return;
    log("SPU code to recompile: ea %08X size %X at %05X (running at %05X)", ea, end - lsa, lsa, at);
}

uint32_t SpuCore::rec_run() {
    if (!rec_on) return 0;
    if (rec_cur < 0 || pc < places[(size_t)rec_cur].lo || pc >= places[(size_t)rec_cur].hi) {
        rec_cur = rec_find(pc);
        if (rec_cur < 0) return 0;
    }
    // with interrupts on (SPURS code returns with them enabled), only a short way, so the interpreter's loop looks for a
    // pending one often
    const int32_t B = ints ? 256 : 4096;
    budget = B;
    const Place& p = places[(size_t)rec_cur];
    delta = p.delta;
    g_spu_sections[p.sec].fn(this);
    uint32_t taken = (uint32_t)(B - std::max(budget, 0));
    g_rec_branches += taken;
    if (code_written) {   // it changed its own code: look at the bytes again
        code_written = 0;
        for (Place& q : places) q.state = -1;
        rec_cur = -1;
    }
    return taken + 1;
}

static void dma(SpuCore& s, uint32_t cmd, uint32_t lsa, uint32_t ea, uint32_t size) {
    bool put = (cmd & 0xF0) == 0x20;   // PUT 0x2x, GET 0x4x
    if (!size) return;
    lsa &= LS_SIZE - 1;
    if (lsa + size > LS_SIZE) size = LS_SIZE - lsa;
    static const char* watch = getenv("KILN_SPU_WATCH");   // desktop: KILN_SPU_WATCH=start-end (hex) logs SPU DMA touching it
    if (watch) {
        static uint32_t w0 = strtoul(watch, nullptr, 16), w1 = strchr(watch, '-') ? strtoul(strchr(watch, '-') + 1, nullptr, 16) : 0;
        static std::atomic<int> left{40};
        if (ea < w1 && ea + size > w0 && left-- > 0) log("SPU %s: %s %08X (%X bytes) ls %05X", s.name.c_str(), put ? "PUT" : "GET", ea, size, lsa);
    }
    // (transfers are seen in the order they were asked for, as after the tag waits, fences and barriers of real ones, which
    // do nothing here: what an SPU puts out before it says so is there when that is read. See r32_after)
    if (put) {
        std::atomic_thread_fence(std::memory_order_release);
        memcpy(PPUMEM + ea, s.ls + lsa, size);
    } else {
        memcpy(s.ls + lsa, PPUMEM + ea, size);
        std::atomic_thread_fence(std::memory_order_acquire);
        s.got_bytes += size;
        s.ls_written(lsa, size);
        s.note_load(lsa, ea, size);
        if (size >= 256) s.gets[s.ngets++ % 32] = {lsa, ea, size};   // (where code came from: see learn_code)
    }
}

// a list transfer goes element by element; an element with the stall-and-notify flag halts the list once its own transfer is
// done, raises the SN event, and the rest waits for the SPU's MFC_WrListStallAck (it may rewrite the elements meanwhile)
void SpuCore::run_list(uint32_t tag) {
    StalledList& l = stalled[tag];
    while (l.active && l.next < l.count) {
        uint32_t e = l.la + 8 * l.next++;
        uint32_t ts = ls32(e), ea = ls32(e + 4);
        uint32_t sz = ts & 0x7FFF;
        if (sz) {
            dma(*this, l.cmd, l.lsa | (ea & 15), ea, sz);
            l.lsa += sz < 16 ? 16 : (sz + 15) & ~15u;
        }
        if (ts & 0x80000000u) {
            list_stall |= 1u << tag;
            event_stat |= 0x2;   // SN
            return;
        }
    }
    l.active = false;
}

uint32_t SpuCore::pending_events() {
    if ((event_mask & 0x400) && reserved && !(event_stat & 0x400)) {
        // (looked at without the lock first: this is asked very often, and as a rule nothing has changed)
        if (!memcmp(PPUMEM + reserve_ea, reserve_data, 128)) return event_stat;
        LineLock g(reserve_ea);
        if (memcmp(PPUMEM + reserve_ea, reserve_data, 128)) { event_stat |= 0x400; reserved = false; }
    }
    return event_stat;
}

void SpuCore::mfc_cmd(uint32_t cmd) {
    uint32_t c = cmd & 0xFF;
    if (g_trace >= 2) log("SPU %s at %05X: MFC %02X ls %05X ea %08X size %X tag %u", name.c_str(), pc, c, mfc_lsa, mfc_eal, mfc_size, mfc_tag);
    switch (c) {
    case 0x20: case 0x21: case 0x22: case 0x40: case 0x41: case 0x42: case 0x28: case 0x29: case 0x2A:   // PUT/GET (+B/F)
        dma(*this, c, mfc_lsa, mfc_eal, mfc_size);
        return;
    case 0x24: case 0x25: case 0x26: case 0x44: case 0x45: case 0x46: case 0x2C: case 0x2D: case 0x2E: {   // list forms
        StalledList& l = stalled[mfc_tag & 31];
        l.cmd = c & ~4u;
        l.lsa = mfc_lsa & ~15u;
        l.la = mfc_eal & (LS_SIZE - 8);
        l.next = 0;
        l.count = mfc_size / 8;
        l.active = true;
        run_list(mfc_tag & 31);
        return;
    }
    case 0xD0: {   // GETLLAR
        uint32_t ea = mfc_eal & ~127u;
        {
            LineLock g(ea);
            memcpy(reserve_data, PPUMEM + ea, 128);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        memcpy(ls + (mfc_lsa & (LS_SIZE - 128)), reserve_data, 128);
        ls_written(mfc_lsa & (LS_SIZE - 128), 128);
        reserved = true;
        reserve_ea = ea;
        atomic_stat = 4;
        return;
    }
    case 0xB4: {   // PUTLLC
        uint32_t ea = mfc_eal & ~127u;
        LineLock g(ea);
        if (reserved && reserve_ea == ea && !memcmp(PPUMEM + ea, reserve_data, 128)) {
            // only the bytes the SPU changed: a PPU thread's plain store elsewhere in the line at this moment stays
            const uint8_t* now = ls + (mfc_lsa & (LS_SIZE - 128));
            std::atomic_thread_fence(std::memory_order_release);   // (taking the lock alone lets earlier PUTs come after)
            for (int i = 0; i < 128; ++i) if (now[i] != reserve_data[i]) __atomic_store_n(PPUMEM + ea + i, now[i], __ATOMIC_RELAXED);
            atomic_stat = 0;
        } else {
            atomic_stat = 1;
        }
        reserved = false;
        return;
    }
    case 0xB0: case 0xB8: {   // PUTLLUC / PUTQLLUC
        uint32_t ea = mfc_eal & ~127u;
        LineLock g(ea);
        std::atomic_thread_fence(std::memory_order_release);
        memcpy(PPUMEM + ea, ls + (mfc_lsa & (LS_SIZE - 128)), 128);
        if (reserved && reserve_ea == ea) reserved = false;
        atomic_stat = 2;
        return;
    }
    case 0xC0: case 0xC8: case 0xCC: return;   // barrier, eieio, sync
    case 0xA0: case 0xA1: case 0xA2: {          // SNDSIG
        if (on_wrch) on_wrch(*this, 0x1000 | c, mfc_eal);
        return;
    }
    }
    log("SPU %s: MFC command %02X not handled", name.c_str(), c);
}

static inline int32_t sx(uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }

static void ctrl_insert(PV& rt, uint32_t addr, int size) {
    // insertion control mask: identity of rb (0x10..0x1F) with 0x00.. at the slot
    for (int i = 0; i < 16; ++i) VB(rt, i) = (uint8_t)(0x10 + i);
    uint32_t t = addr & (16 - size);
    static const uint8_t pat8[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    if (size == 1) VB(rt, t) = 0x03;
    else if (size == 2) { VB(rt, t) = 0x02; VB(rt, t + 1) = 0x03; }
    else for (int i = 0; i < size; ++i) VB(rt, t + i) = pat8[i];
}

static inline uint32_t clz32(uint32_t x) { return x ? __builtin_clz(x) : 32; }

bool SpuCore::run(uint64_t max) {
    SpuFpMode fp;
    auto set_ints = [this](uint32_t w) {   // the E (bit 13) and D (bit 12) fields of the branch-indirect forms
        if (w & 0x40000) ints = true;
        if (w & 0x80000) ints = false;
    };
    uint64_t n = 0;
    while (!stopped) {
        if (max && n++ >= max) return true;
        if (ints && (pending_events() & event_mask)) {   // take the interrupt: SRR0 holds where to come back to
            srr0 = pc;
            pc = 0;
            ints = false;
        }
        if (rec_on) {   // recompiled code runs as far as it can; the interpreter does the instruction it stops at
            uint32_t ran = rec_run();
            n += 8 * (uint64_t)ran;   // about 8 instructions a branch, for `max`
            if (ran && ints && (pending_events() & event_mask)) continue;   // an interrupt to take first
            if (ran) interp_run = 0;
            else if (++interp_run >= 20000) { learn_code(pc); interp_run = 0; }   // (code with none, run for a while)
            if (max && n >= max) return true;
            // it stopped to be looked at (its branches used up, or interrupts switched), not at an instruction it
            // leaves to the interpreter: straight back in
            if (ran && budget < 0) continue;
            // or it went on into another section (a job calling the job manager, and the way back)
            if (ran && rec_cur >= 0 && (pc < places[(size_t)rec_cur].lo || pc >= places[(size_t)rec_cur].hi)) continue;
        }
        if ((++insns & 0xFFFF) == 0) spu_stats(0x10000);
        { static const bool prof = getenv("KILN_SPU_PROF"); if (prof) spu_prof(pc, name.rfind("spurs", 0) != 0); }
        uint32_t w = ls32(pc);
        // A program's own save or restore of all its registers, written out in local store as a run of stores or loads
        // (inFAMOUS's jobs that wait do that: some 130 of them at each change of job): one after the other
        if (rec_on && rec_cur < 0) {
            uint32_t n9;
            int k = 0;
            for (; k < 256 && ((n9 = w >> 23) == 0x061 || n9 == 0x067 || n9 == 0x041 || n9 == 0x047); ++k) {
                uint32_t at = ((uint32_t)((int32_t)(int16_t)((w >> 7) & 0xFFFF) * 4) + (n9 == 0x067 || n9 == 0x047 ? pc : 0)) & (LS_SIZE - 16);
                if (n9 & 0x020) ldq(at, r[w & 0x7F]); else stq(at, r[w & 0x7F]);
                pc = (pc + 4) & (LS_SIZE - 4);
                w = ls32(pc);
            }
            if (k) { insns += (uint64_t)k; continue; }
        }
        if (g_trace >= 4) log("SPU %s %05X: %08X  r3 %08X r4 %08X r5 %08X", name.c_str(), pc, w, VW(r[3], 0), VW(r[4], 0), VW(r[5], 0));
        uint32_t npc = (pc + 4) & (LS_SIZE - 4);
        int rt = w & 0x7F, ra = (w >> 7) & 0x7F, rb = (w >> 14) & 0x7F;
        PV& T = r[rt];
        const PV A = r[ra], B = r[rb];
        uint32_t op4 = w >> 28, op7 = w >> 25, op8 = w >> 24, op9 = w >> 23, op10 = w >> 22, op11 = w >> 21;

        // ---- RRR (4-bit opcodes)
        if (op4 >= 8) {
            int rT = (w >> 21) & 0x7F, rC = w & 0x7F;
            const PV C = r[rC];
            PV& D = r[rT];
            PV res;
            switch (op4) {
            case 0x8: for (int i = 0; i < 2; ++i) res.u64[i] = (A.u64[i] & ~C.u64[i]) | (B.u64[i] & C.u64[i]); break;   // selb
            case 0xB:   // shufb
                for (int i = 0; i < 16; ++i) {
                    uint8_t c = VB(C, i);
                    uint8_t v;
                    if (c & 0x80) v = (c & 0xE0) == 0xC0 ? 0xFF : (c & 0xE0) == 0xE0 ? 0x80 : 0x00;
                    else { c &= 0x1F; v = c < 16 ? VB(A, c) : VB(B, c - 16); }
                    VB(res, i) = v;
                }
                break;
            case 0xC: for (int i = 0; i < 4; ++i) res.s32[i] = (int32_t)(int16_t)A.u32[i] * (int16_t)B.u32[i] + C.s32[i]; break;   // mpya
            case 0xD: for (int i = 0; i < 4; ++i) res.f32[i] = spu_out(spu_in(C.f32[i]) - spu_in(A.f32[i]) * spu_in(B.f32[i])); break;   // fnms
            case 0xE: for (int i = 0; i < 4; ++i) res.f32[i] = spu_out(spu_in(A.f32[i]) * spu_in(B.f32[i]) + spu_in(C.f32[i])); break;   // fma
            case 0xF: for (int i = 0; i < 4; ++i) res.f32[i] = spu_out(spu_in(A.f32[i]) * spu_in(B.f32[i]) - spu_in(C.f32[i])); break;   // fms
            default: goto bad;
            }
            D = res;
            pc = npc;
            continue;
        }
        // ---- RI18 (7-bit)
        if (op7 == 0x21) { uint32_t v = (w >> 7) & 0x3FFFF; for (int i = 0; i < 4; ++i) T.u32[i] = v; pc = npc; continue; }   // ila
        if (op7 == 0x08 || op7 == 0x09) { pc = npc; continue; }   // hbra / hbrr
        // ---- RI10 (8-bit)
        {
            int32_t i10 = sx((w >> 14) & 0x3FF, 10);
            bool done = true;
            PV res;
            switch (op8) {
            case 0x34: { uint32_t a = (VW(A, 0) + (i10 << 4)) & (LS_SIZE - 16); ldq(a, T); pc = npc; continue; }   // lqd
            case 0x24: { uint32_t a = (VW(A, 0) + (i10 << 4)) & (LS_SIZE - 16); stq(a, T); pc = npc; continue; }   // stqd
            case 0x1C: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] + i10; break;   // ai
            case 0x1D: for (int i = 0; i < 8; ++i) res.u16[i] = (uint16_t)(A.u16[i] + i10); break;   // ahi
            case 0x0C: for (int i = 0; i < 4; ++i) res.u32[i] = (uint32_t)i10 - A.u32[i]; break;   // sfi
            case 0x0D: for (int i = 0; i < 8; ++i) res.u16[i] = (uint16_t)(i10 - A.u16[i]); break;   // sfhi
            case 0x14: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] & (uint32_t)i10; break;   // andi
            case 0x15: for (int i = 0; i < 8; ++i) res.u16[i] = A.u16[i] & (uint16_t)i10; break;
            case 0x16: for (int i = 0; i < 16; ++i) res.u8[i] = A.u8[i] & (uint8_t)i10; break;
            case 0x04: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] | (uint32_t)i10; break;   // ori
            case 0x05: for (int i = 0; i < 8; ++i) res.u16[i] = A.u16[i] | (uint16_t)i10; break;
            case 0x06: for (int i = 0; i < 16; ++i) res.u8[i] = A.u8[i] | (uint8_t)i10; break;
            case 0x44: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] ^ (uint32_t)i10; break;   // xori
            case 0x45: for (int i = 0; i < 8; ++i) res.u16[i] = A.u16[i] ^ (uint16_t)i10; break;
            case 0x46: for (int i = 0; i < 16; ++i) res.u8[i] = A.u8[i] ^ (uint8_t)i10; break;
            case 0x74: for (int i = 0; i < 4; ++i) res.s32[i] = (int32_t)(int16_t)A.u32[i] * i10; break;   // mpyi
            case 0x75: for (int i = 0; i < 4; ++i) res.u32[i] = (uint32_t)(uint16_t)A.u32[i] * (uint16_t)i10; break;   // mpyui
            case 0x7C: for (int i = 0; i < 4; ++i) res.u32[i] = A.s32[i] == i10 ? ~0u : 0; break;   // ceqi
            case 0x7D: for (int i = 0; i < 8; ++i) res.u16[i] = A.s16[i] == (int16_t)i10 ? 0xFFFF : 0; break;
            case 0x7E: for (int i = 0; i < 16; ++i) res.u8[i] = A.u8[i] == (uint8_t)i10 ? 0xFF : 0; break;
            case 0x4C: for (int i = 0; i < 4; ++i) res.u32[i] = A.s32[i] > i10 ? ~0u : 0; break;   // cgti
            case 0x4D: for (int i = 0; i < 8; ++i) res.u16[i] = A.s16[i] > (int16_t)i10 ? 0xFFFF : 0; break;
            case 0x4E: for (int i = 0; i < 16; ++i) res.u8[i] = A.s8[i] > (int8_t)i10 ? 0xFF : 0; break;
            case 0x5C: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] > (uint32_t)i10 ? ~0u : 0; break;   // clgti
            case 0x5D: for (int i = 0; i < 8; ++i) res.u16[i] = A.u16[i] > (uint16_t)i10 ? 0xFFFF : 0; break;
            case 0x5E: for (int i = 0; i < 16; ++i) res.u8[i] = A.u8[i] > (uint8_t)i10 ? 0xFF : 0; break;
            case 0x7F: case 0x4F: case 0x5F: {   // heqi / hgti / hlgti
                bool h = op8 == 0x7F ? VSW(A, 0) == i10 : op8 == 0x4F ? VSW(A, 0) > i10 : VW(A, 0) > (uint32_t)i10;
                if (h) { log("SPU %s: halt at %05X", name.c_str(), pc); stopped = true; return false; }
                pc = npc;
                continue;
            }
            default: done = false;
            }
            if (done) { T = res; pc = npc; continue; }
        }
        // ---- RI16 (9-bit)
        {
            uint32_t i16 = (w >> 7) & 0xFFFF;
            int32_t rel = sx(i16, 16) << 2;
            bool done = true;
            switch (op9) {
            case 0x064: npc = (pc + rel) & (LS_SIZE - 4); break;   // br
            case 0x060: npc = rel & (LS_SIZE - 4); break;          // bra
            case 0x066: memset(&T, 0, 16); VW(T, 0) = npc; npc = (pc + rel) & (LS_SIZE - 4); break;   // brsl
            case 0x062: memset(&T, 0, 16); VW(T, 0) = npc; npc = rel & (LS_SIZE - 4); break;          // brasl
            case 0x042: if (VW(T, 0) != 0) npc = (pc + rel) & (LS_SIZE - 4); break;   // brnz
            case 0x040: if (VW(T, 0) == 0) npc = (pc + rel) & (LS_SIZE - 4); break;   // brz
            case 0x046: if (VH(T, 1) != 0) npc = (pc + rel) & (LS_SIZE - 4); break;   // brhnz
            case 0x044: if (VH(T, 1) == 0) npc = (pc + rel) & (LS_SIZE - 4); break;   // brhz
            case 0x081: for (int i = 0; i < 4; ++i) T.s32[i] = sx(i16, 16); break;     // il
            case 0x083: for (int i = 0; i < 8; ++i) T.u16[i] = (uint16_t)i16; break;   // ilh
            case 0x082: for (int i = 0; i < 4; ++i) T.u32[i] = i16 << 16; break;       // ilhu
            case 0x0C1: for (int i = 0; i < 4; ++i) T.u32[i] |= i16; break;            // iohl
            case 0x065: for (int i = 0; i < 16; ++i) VB(T, i) = (i16 >> (15 - i)) & 1 ? 0xFF : 0; break;   // fsmbi
            case 0x061: ldq(rel & (LS_SIZE - 16), T); break;                           // lqa
            case 0x067: ldq((pc + rel) & (LS_SIZE - 16), T); break;                    // lqr
            case 0x041: stq(rel & (LS_SIZE - 16), T); break;                           // stqa
            case 0x047: stq((pc + rel) & (LS_SIZE - 16), T); break;                    // stqr
            default: done = false;
            }
            if (done) { pc = npc; continue; }
        }
        // ---- RI8 (10-bit): float <-> int conversions
        {
            uint32_t i8 = (w >> 14) & 0xFF;
            bool done = true;
            PV res;
            switch (op10) {
            case 0x1D8: {   // cflts
                double sc = std::ldexp(1.0, 173 - (int)i8);
                for (int i = 0; i < 4; ++i) {
                    double v = (double)spu_in(A.f32[i]) * sc;
                    res.s32[i] = std::isnan(v) ? 0 : v >= 2147483647.0 ? 0x7FFFFFFF : v <= -2147483648.0 ? (int32_t)0x80000000u : (int32_t)v;
                }
                break;
            }
            case 0x1D9: {   // cfltu
                double sc = std::ldexp(1.0, 173 - (int)i8);
                for (int i = 0; i < 4; ++i) {
                    double v = (double)spu_in(A.f32[i]) * sc;
                    res.u32[i] = std::isnan(v) || v <= 0 ? 0 : v >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)v;
                }
                break;
            }
            case 0x1DA: { double sc = std::ldexp(1.0, (int)i8 - 155); for (int i = 0; i < 4; ++i) res.f32[i] = (float)((double)A.s32[i] * sc); break; }   // csflt
            case 0x1DB: { double sc = std::ldexp(1.0, (int)i8 - 155); for (int i = 0; i < 4; ++i) res.f32[i] = (float)((double)A.u32[i] * sc); break; }   // cuflt
            default: done = false;
            }
            if (done) { T = res; pc = npc; continue; }
        }
        // ---- RR / RI7 (11-bit)
        {
            PV res;
            int32_t i7 = sx((w >> 14) & 0x7F, 7);
            uint32_t sh;
            switch (op11) {
            case 0x000: case 0x140: {   // stop / stopd
                pc = npc;
                stop_code = w & 0x3FFF;
                if (!on_stop || !on_stop(*this, stop_code)) { stopped = true; return false; }
                continue;
            }
            case 0x001: case 0x201: case 0x002: case 0x003: case 0x1AC: pc = npc; continue;   // lnop nop sync dsync hbr
            case 0x00C: memset(&T, 0, 16); pc = npc; continue;   // mfspr
            case 0x10C: pc = npc; continue;                      // mtspr
            case 0x00D: case 0x00F: {   // rdch / rchcnt
                uint32_t ch = ra, v = 0;
                if (op11 == 0x00F) ch_count(ch, v);
                else if (!ch_read(ch, v, true) && (!on_rdch || !on_rdch(*this, ch, v))) { stopped = true; return false; }
                memset(&T, 0, 16);
                VW(T, 0) = v;
                pc = npc;
                continue;
            }
            case 0x10D: {   // wrch
                uint32_t ch = ra, v = VW(T, 0);
                if (!ch_write(ch, v) && (!on_wrch || !on_wrch(*this, ch, v))) { stopped = true; return false; }
                pc = npc;
                continue;
            }
            // branches (indirect)
            case 0x1A8: npc = VW(A, 0) & (LS_SIZE - 4); pc = npc; set_ints(w); continue;   // bi
            case 0x1A9: case 0x1AB: { uint32_t t = VW(A, 0) & (LS_SIZE - 4); memset(&T, 0, 16); VW(T, 0) = npc; pc = t; set_ints(w); continue; }   // bisl / bisled
            case 0x1AA: pc = srr0 & (LS_SIZE - 4); set_ints(w); continue;   // iret
            case 0x128: pc = VW(T, 0) == 0 ? VW(A, 0) & (LS_SIZE - 4) : npc; set_ints(w); continue;   // biz
            case 0x129: pc = VW(T, 0) != 0 ? VW(A, 0) & (LS_SIZE - 4) : npc; set_ints(w); continue;   // binz
            case 0x12A: pc = VH(T, 1) == 0 ? VW(A, 0) & (LS_SIZE - 4) : npc; set_ints(w); continue;   // bihz
            case 0x12B: pc = VH(T, 1) != 0 ? VW(A, 0) & (LS_SIZE - 4) : npc; set_ints(w); continue;   // bihnz
            // loads / stores (indexed)
            case 0x1C4: ldq((VW(A, 0) + VW(B, 0)) & (LS_SIZE - 16), T); pc = npc; continue;   // lqx
            case 0x144: stq((VW(A, 0) + VW(B, 0)) & (LS_SIZE - 16), T); pc = npc; continue;   // stqx
            // insertion controls
            case 0x1F4: ctrl_insert(res, VW(A, 0) + i7, 1); break;   // cbd
            case 0x1F5: ctrl_insert(res, VW(A, 0) + i7, 2); break;
            case 0x1F6: ctrl_insert(res, VW(A, 0) + i7, 4); break;
            case 0x1F7: ctrl_insert(res, VW(A, 0) + i7, 8); break;
            case 0x1D4: ctrl_insert(res, VW(A, 0) + VW(B, 0), 1); break;   // cbx
            case 0x1D5: ctrl_insert(res, VW(A, 0) + VW(B, 0), 2); break;
            case 0x1D6: ctrl_insert(res, VW(A, 0) + VW(B, 0), 4); break;
            case 0x1D7: ctrl_insert(res, VW(A, 0) + VW(B, 0), 8); break;
            // integer
            case 0x0C0: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] + B.u32[i]; break;   // a
            case 0x0C8: for (int i = 0; i < 8; ++i) res.u16[i] = (uint16_t)(A.u16[i] + B.u16[i]); break;   // ah
            case 0x040: for (int i = 0; i < 4; ++i) res.u32[i] = B.u32[i] - A.u32[i]; break;   // sf
            case 0x048: for (int i = 0; i < 8; ++i) res.u16[i] = (uint16_t)(B.u16[i] - A.u16[i]); break;   // sfh
            case 0x0C2: for (int i = 0; i < 4; ++i) res.u32[i] = (uint32_t)(((uint64_t)A.u32[i] + B.u32[i]) >> 32); break;   // cg
            case 0x042: for (int i = 0; i < 4; ++i) res.u32[i] = B.u32[i] >= A.u32[i] ? 1 : 0; break;   // bg
            case 0x340: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] + B.u32[i] + (T.u32[i] & 1); break;   // addx
            case 0x341: for (int i = 0; i < 4; ++i) res.u32[i] = B.u32[i] - A.u32[i] - (1 - (T.u32[i] & 1)); break;   // sfx
            case 0x342: for (int i = 0; i < 4; ++i) res.u32[i] = (uint32_t)(((uint64_t)A.u32[i] + B.u32[i] + (T.u32[i] & 1)) >> 32); break;   // cgx
            case 0x343: for (int i = 0; i < 4; ++i) res.u32[i] = ((int64_t)B.u32[i] - A.u32[i] - (1 - (T.u32[i] & 1))) >= 0 ? 1 : 0; break;   // bgx
            case 0x3C4: for (int i = 0; i < 4; ++i) res.s32[i] = (int32_t)(int16_t)A.u32[i] * (int16_t)B.u32[i]; break;   // mpy
            case 0x3CC: for (int i = 0; i < 4; ++i) res.u32[i] = (uint32_t)(uint16_t)A.u32[i] * (uint16_t)B.u32[i]; break;   // mpyu
            case 0x3C5: for (int i = 0; i < 4; ++i) res.u32[i] = ((A.u32[i] >> 16) * (B.u32[i] & 0xFFFF)) << 16; break;   // mpyh
            case 0x3C6: for (int i = 0; i < 4; ++i) res.s32[i] = (int32_t)(int16_t)(A.u32[i] >> 16) * (int16_t)(B.u32[i] >> 16); break;   // mpyhh
            case 0x3CE: for (int i = 0; i < 4; ++i) res.u32[i] = (A.u32[i] >> 16) * (B.u32[i] >> 16); break;   // mpyhhu
            case 0x3C7: for (int i = 0; i < 4; ++i) res.s32[i] = ((int32_t)(int16_t)A.u32[i] * (int16_t)B.u32[i]) >> 16; break;   // mpys
            case 0x346: for (int i = 0; i < 4; ++i) res.s32[i] = T.s32[i] + (int32_t)(int16_t)(A.u32[i] >> 16) * (int16_t)(B.u32[i] >> 16); break;   // mpyhha
            case 0x34E: for (int i = 0; i < 4; ++i) res.u32[i] = T.u32[i] + (A.u32[i] >> 16) * (B.u32[i] >> 16); break;   // mpyhhau
            case 0x0C1: for (int i = 0; i < 2; ++i) res.u64[i] = A.u64[i] & B.u64[i]; break;    // and
            case 0x2C1: for (int i = 0; i < 2; ++i) res.u64[i] = A.u64[i] & ~B.u64[i]; break;   // andc
            case 0x041: for (int i = 0; i < 2; ++i) res.u64[i] = A.u64[i] | B.u64[i]; break;    // or
            case 0x2C9: for (int i = 0; i < 2; ++i) res.u64[i] = A.u64[i] | ~B.u64[i]; break;   // orc
            case 0x241: for (int i = 0; i < 2; ++i) res.u64[i] = A.u64[i] ^ B.u64[i]; break;    // xor
            case 0x0C9: for (int i = 0; i < 2; ++i) res.u64[i] = ~(A.u64[i] & B.u64[i]); break; // nand
            case 0x049: for (int i = 0; i < 2; ++i) res.u64[i] = ~(A.u64[i] | B.u64[i]); break; // nor
            case 0x249: for (int i = 0; i < 2; ++i) res.u64[i] = ~(A.u64[i] ^ B.u64[i]); break; // eqv
            case 0x1F0: memset(&res, 0, 16); VW(res, 0) = A.u32[0] | A.u32[1] | A.u32[2] | A.u32[3]; break;   // orx
            case 0x2A5: for (int i = 0; i < 4; ++i) res.u32[i] = clz32(A.u32[i]); break;   // clz
            case 0x2B4: for (int i = 0; i < 16; ++i) res.u8[i] = (uint8_t)__builtin_popcount(A.u8[i]); break;   // cntb
            case 0x0D3: for (int i = 0; i < 16; ++i) res.u8[i] = (uint8_t)((A.u8[i] + B.u8[i] + 1) >> 1); break;   // avgb
            case 0x053: for (int i = 0; i < 16; ++i) res.u8[i] = A.u8[i] > B.u8[i] ? A.u8[i] - B.u8[i] : B.u8[i] - A.u8[i]; break;   // absdb
            case 0x253:   // sumb
                for (int i = 0; i < 4; ++i) {
                    uint32_t sa = 0, sb = 0;
                    for (int k = 0; k < 4; ++k) { sa += VB(A, 4 * i + k); sb += VB(B, 4 * i + k); }
                    VH(res, 2 * i) = (uint16_t)sb;
                    VH(res, 2 * i + 1) = (uint16_t)sa;
                }
                break;
            case 0x2B6: for (int i = 0; i < 8; ++i) res.s16[i] = (int8_t)A.u16[i]; break;   // xsbh
            case 0x2AE: for (int i = 0; i < 4; ++i) res.s32[i] = (int16_t)A.u32[i]; break;  // xshw
            case 0x2A6: for (int i = 0; i < 2; ++i) res.u64[i] = (uint64_t)(int64_t)(int32_t)A.u64[i]; break;   // xswd
            case 0x1B0: memset(&res, 0, 16); for (int i = 0; i < 4; ++i) VW(res, 0) |= (VW(A, i) & 1) << (3 - i); break;    // gb
            case 0x1B1: memset(&res, 0, 16); for (int i = 0; i < 8; ++i) VW(res, 0) |= (VH(A, i) & 1) << (7 - i); break;    // gbh
            case 0x1B2: memset(&res, 0, 16); for (int i = 0; i < 16; ++i) VW(res, 0) |= (VB(A, i) & 1) << (15 - i); break;  // gbb
            case 0x1B4: for (int i = 0; i < 4; ++i) VW(res, i) = (VW(A, 0) >> (3 - i)) & 1 ? ~0u : 0; break;        // fsm
            case 0x1B5: for (int i = 0; i < 8; ++i) VH(res, i) = (VW(A, 0) >> (7 - i)) & 1 ? 0xFFFF : 0; break;     // fsmh
            case 0x1B6: for (int i = 0; i < 16; ++i) VB(res, i) = (VW(A, 0) >> (15 - i)) & 1 ? 0xFF : 0; break;     // fsmb
            // compares
            case 0x3C0: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] == B.u32[i] ? ~0u : 0; break;   // ceq
            case 0x3C8: for (int i = 0; i < 8; ++i) res.u16[i] = A.u16[i] == B.u16[i] ? 0xFFFF : 0; break;
            case 0x3D0: for (int i = 0; i < 16; ++i) res.u8[i] = A.u8[i] == B.u8[i] ? 0xFF : 0; break;
            case 0x240: for (int i = 0; i < 4; ++i) res.u32[i] = A.s32[i] > B.s32[i] ? ~0u : 0; break;   // cgt
            case 0x248: for (int i = 0; i < 8; ++i) res.u16[i] = A.s16[i] > B.s16[i] ? 0xFFFF : 0; break;
            case 0x250: for (int i = 0; i < 16; ++i) res.u8[i] = A.s8[i] > B.s8[i] ? 0xFF : 0; break;
            case 0x2C0: for (int i = 0; i < 4; ++i) res.u32[i] = A.u32[i] > B.u32[i] ? ~0u : 0; break;   // clgt
            case 0x2C8: for (int i = 0; i < 8; ++i) res.u16[i] = A.u16[i] > B.u16[i] ? 0xFFFF : 0; break;
            case 0x2D0: for (int i = 0; i < 16; ++i) res.u8[i] = A.u8[i] > B.u8[i] ? 0xFF : 0; break;
            case 0x3D8: case 0x258: case 0x2D8: {   // heq / hgt / hlgt
                bool h = op11 == 0x3D8 ? VW(A, 0) == VW(B, 0) : op11 == 0x258 ? VSW(A, 0) > VSW(B, 0) : VW(A, 0) > VW(B, 0);
                if (h) { log("SPU %s: halt at %05X", name.c_str(), pc); stopped = true; return false; }
                pc = npc;
                continue;
            }
            // word / halfword shifts and rotates
            case 0x05B: for (int i = 0; i < 4; ++i) { sh = B.u32[i] & 0x3F; res.u32[i] = sh > 31 ? 0 : A.u32[i] << sh; } break;   // shl
            case 0x07B: sh = i7 & 0x3F; for (int i = 0; i < 4; ++i) res.u32[i] = sh > 31 ? 0 : A.u32[i] << sh; break;            // shli
            case 0x05F: for (int i = 0; i < 8; ++i) { sh = B.u16[i] & 0x1F; res.u16[i] = sh > 15 ? 0 : (uint16_t)(A.u16[i] << sh); } break;   // shlh
            case 0x07F: sh = i7 & 0x1F; for (int i = 0; i < 8; ++i) res.u16[i] = sh > 15 ? 0 : (uint16_t)(A.u16[i] << sh); break;
            case 0x058: for (int i = 0; i < 4; ++i) { sh = B.u32[i] & 31; res.u32[i] = sh ? (A.u32[i] << sh) | (A.u32[i] >> (32 - sh)) : A.u32[i]; } break;   // rot
            case 0x078: sh = i7 & 31; for (int i = 0; i < 4; ++i) res.u32[i] = sh ? (A.u32[i] << sh) | (A.u32[i] >> (32 - sh)) : A.u32[i]; break;
            case 0x05C: for (int i = 0; i < 8; ++i) { sh = B.u16[i] & 15; res.u16[i] = sh ? (uint16_t)((A.u16[i] << sh) | (A.u16[i] >> (16 - sh))) : A.u16[i]; } break;   // roth
            case 0x07C: sh = i7 & 15; for (int i = 0; i < 8; ++i) res.u16[i] = sh ? (uint16_t)((A.u16[i] << sh) | (A.u16[i] >> (16 - sh))) : A.u16[i]; break;
            case 0x059: for (int i = 0; i < 4; ++i) { sh = (0u - B.u32[i]) & 0x3F; res.u32[i] = sh > 31 ? 0 : A.u32[i] >> sh; } break;   // rotm
            case 0x079: sh = (0u - (uint32_t)i7) & 0x3F; for (int i = 0; i < 4; ++i) res.u32[i] = sh > 31 ? 0 : A.u32[i] >> sh; break;
            case 0x05D: for (int i = 0; i < 8; ++i) { sh = (0u - B.u16[i]) & 0x1F; res.u16[i] = sh > 15 ? 0 : A.u16[i] >> sh; } break;   // rothm
            case 0x07D: sh = (0u - (uint32_t)i7) & 0x1F; for (int i = 0; i < 8; ++i) res.u16[i] = sh > 15 ? 0 : A.u16[i] >> sh; break;
            case 0x05A: for (int i = 0; i < 4; ++i) { sh = (0u - B.u32[i]) & 0x3F; res.s32[i] = A.s32[i] >> (sh > 31 ? 31 : sh); } break;   // rotma
            case 0x07A: sh = (0u - (uint32_t)i7) & 0x3F; for (int i = 0; i < 4; ++i) res.s32[i] = A.s32[i] >> (sh > 31 ? 31 : sh); break;
            case 0x05E: for (int i = 0; i < 8; ++i) { sh = (0u - B.u16[i]) & 0x1F; res.s16[i] = (int16_t)(A.s16[i] >> (sh > 15 ? 15 : sh)); } break;   // rotmah
            case 0x07E: sh = (0u - (uint32_t)i7) & 0x1F; for (int i = 0; i < 8; ++i) res.s16[i] = (int16_t)(A.s16[i] >> (sh > 15 ? 15 : sh)); break;
            // quadword shifts and rotates
            case 0x1DB: sh = VW(B, 0) & 7; setq(res, q(A) << sh); break;                   // shlqbi
            case 0x1FB: sh = i7 & 7; setq(res, q(A) << sh); break;                         // shlqbii
            case 0x1DF: sh = VW(B, 0) & 0x1F; setq(res, sh > 15 ? 0 : q(A) << (8 * sh)); break;   // shlqby
            case 0x1FF: sh = i7 & 0x1F; setq(res, sh > 15 ? 0 : q(A) << (8 * sh)); break;         // shlqbyi
            case 0x1CF: sh = (VW(B, 0) >> 3) & 0x1F; setq(res, sh > 15 ? 0 : q(A) << (8 * sh)); break;   // shlqbybi
            case 0x1D8: sh = VW(B, 0) & 7; setq(res, sh ? (q(A) << sh) | (q(A) >> (128 - sh)) : q(A)); break;   // rotqbi
            case 0x1F8: sh = i7 & 7; setq(res, sh ? (q(A) << sh) | (q(A) >> (128 - sh)) : q(A)); break;         // rotqbii
            case 0x1DC: sh = (VW(B, 0) & 15) * 8; setq(res, sh ? (q(A) << sh) | (q(A) >> (128 - sh)) : q(A)); break;   // rotqby
            case 0x1FC: sh = (i7 & 15) * 8; setq(res, sh ? (q(A) << sh) | (q(A) >> (128 - sh)) : q(A)); break;         // rotqbyi
            case 0x1CC: sh = ((VW(B, 0) >> 3) & 15) * 8; setq(res, sh ? (q(A) << sh) | (q(A) >> (128 - sh)) : q(A)); break;   // rotqbybi
            case 0x1D9: sh = (0u - VW(B, 0)) & 7; setq(res, q(A) >> sh); break;            // rotqmbi
            case 0x1F9: sh = (0u - (uint32_t)i7) & 7; setq(res, q(A) >> sh); break;        // rotqmbii
            case 0x1DD: sh = (0u - VW(B, 0)) & 0x1F; setq(res, sh > 15 ? 0 : q(A) >> (8 * sh)); break;   // rotqmby
            case 0x1FD: sh = (0u - (uint32_t)i7) & 0x1F; setq(res, sh > 15 ? 0 : q(A) >> (8 * sh)); break;   // rotqmbyi
            case 0x1CD: sh = (0u - (VW(B, 0) >> 3)) & 0x1F; setq(res, sh > 15 ? 0 : q(A) >> (8 * sh)); break;   // rotqmbybi
            // single precision
            case 0x2C4: for (int i = 0; i < 4; ++i) res.f32[i] = spu_out(spu_in(A.f32[i]) + spu_in(B.f32[i])); break;   // fa
            case 0x2C5: for (int i = 0; i < 4; ++i) res.f32[i] = spu_out(spu_in(A.f32[i]) - spu_in(B.f32[i])); break;   // fs
            case 0x2C6: for (int i = 0; i < 4; ++i) res.f32[i] = spu_out(spu_in(A.f32[i]) * spu_in(B.f32[i])); break;   // fm
            case 0x3C2: for (int i = 0; i < 4; ++i) res.u32[i] = spu_key(A.u32[i]) == spu_key(B.u32[i]) ? ~0u : 0; break;   // fceq
            case 0x2C2: for (int i = 0; i < 4; ++i) res.u32[i] = spu_key(A.u32[i]) > spu_key(B.u32[i]) ? ~0u : 0; break;    // fcgt
            case 0x3CA: for (int i = 0; i < 4; ++i) res.u32[i] = spu_key(A.u32[i] & 0x7FFFFFFFu) == spu_key(B.u32[i] & 0x7FFFFFFFu) ? ~0u : 0; break;   // fcmeq
            case 0x2CA: for (int i = 0; i < 4; ++i) res.u32[i] = spu_key(A.u32[i] & 0x7FFFFFFFu) > spu_key(B.u32[i] & 0x7FFFFFFFu) ? ~0u : 0; break;    // fcmgt
            case 0x1B8: for (int i = 0; i < 4; ++i) res.f32[i] = spu_rcp(A.f32[i]); break;                 // frest (full precision)
            case 0x1B9: for (int i = 0; i < 4; ++i) res.f32[i] = spu_rsq(A.f32[i]); break;   // frsqest
            case 0x3D4: res = B; break;                                                                   // fi: the estimate is exact already
            case 0x398: memset(&res, 0, 16); break;   // fscrrd
            case 0x3BA: pc = npc; continue;           // fscrwr
            // double precision
            case 0x2CC: case 0x2CD: case 0x2CE: case 0x35C: case 0x35D: case 0x35E: case 0x35F: {
                for (int i = 0; i < 2; ++i) {
                    double a, b, t, v = 0;
                    memcpy(&a, &A.u64[i], 8); memcpy(&b, &B.u64[i], 8); memcpy(&t, &T.u64[i], 8);
                    switch (op11) {
                    case 0x2CC: v = a + b; break;
                    case 0x2CD: v = a - b; break;
                    case 0x2CE: v = a * b; break;
                    case 0x35C: v = a * b + t; break;
                    case 0x35D: v = a * b - t; break;
                    case 0x35E: v = t - a * b; break;
                    case 0x35F: v = -(a * b + t); break;
                    }
                    memcpy(&res.u64[i], &v, 8);
                }
                break;
            }
            case 0x3B8:   // fesd: words 0 and 2 -> doubles
                for (int i = 0; i < 2; ++i) { double d = VF(A, 2 * i); memcpy(&res.u64[1 - i], &d, 8); }
                break;
            case 0x3B9:   // frds
                memset(&res, 0, 16);
                for (int i = 0; i < 2; ++i) { double d; memcpy(&d, &A.u64[1 - i], 8); VF(res, 2 * i) = (float)d; }
                break;
            default: goto bad;
            }
            T = res;
            pc = npc;
            continue;
        }
    bad:
        log("SPU %s: unknown instruction %08X at %05X", name.c_str(), w, pc);
        stopped = true;
        return false;
    }
    return false;
}

}  // namespace ps3
