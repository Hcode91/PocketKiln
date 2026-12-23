#include <atomic>
// PocketKiln PS3 runtime - SPURS: the shared CellSpurs block in main memory, a kernel on each SPU (host thread)
// that picks a workload and runs its policy module at local store 0xA00, and the PPU-side calls that add
// workloads and set their ready counts. Policy modules run on the SPU interpreter.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"
#include "spu_core.h"

#include <chrono>
#include <thread>

namespace ps3 {

// CellSpurs offsets
enum : uint32_t {
    SP_READY = 0x00, SP_IDLE = 0x10, SP_CONTENTION = 0x20, SP_PENDING = 0x30, SP_MINCONT = 0x40, SP_MAXCONT = 0x50,
    SP_SIGNAL1 = 0x70, SP_NSPUS = 0x76, SP_STATE1 = 0x80, SP_STATUS1 = 0x90, SP_EVENT1 = 0xA0, SP_ENABLED = 0xB0,
    SP_WKLINFO = 0xB00, SP_FLAGS = 0xD80, SP_REVISION = 0xDA0, SP_SDK = 0xDA4, SP_NAMES = 0xE00,
};
// kernel context in local store
enum : uint32_t {
    KC = 0x100, KC_SPURS = 0x1C0, KC_SPUNUM = 0x1C8, KC_TAG = 0x1CC, KC_WKLADDR = 0x1D0, KC_WKLUID = 0x1D8,
    KC_WKLID = 0x1DC, KC_EXIT = 0x1E0, KC_SELECT = 0x1E4,
    LS_SELECT = 0x290, LS_EXIT = 0x808, LS_PM = 0xA00,
    STOP_SELECT = 0x3F00, STOP_EXIT = 0x3F01,
};
enum { WKL_RUNNABLE = 2, WKL_SHUTTING_DOWN = 3 };

struct Spurs;
struct SpuThread {
    Spurs* spurs = nullptr;
    int num = 0;
    uint32_t id = 0;
    SpuCore core;
    uint32_t cur_wid = 0x20;
    uint32_t rr = 0;   // rotation among equal workloads
    uint32_t out_mbox = 0;
    std::vector<uint32_t> in_mbox;
};
struct Spurs {
    uint32_t ea = 0;
    int nspus = 0;
    uint32_t spu_prio = 250, ppu_prio = 1000, index = 0;
    bool exit_if_no_work = false;
    std::vector<SpuThread*> spus;
    std::mutex m;
    std::condition_variable cv;
    std::map<uint32_t, uint32_t> ports;   // SPU event port -> event queue id
    uint64_t port_bits = 0;
    int kicks = 0;        // SPUs still to be sent looking for work the game said there is (spurs_wake), under m
};
static std::mutex g_spurs_m;
static std::map<uint32_t, Spurs*> g_spurs;
static Spurs* spurs_at(uint32_t ea) {
    std::lock_guard<std::mutex> g(g_spurs_m);
    auto it = g_spurs.find(ea);
    return it == g_spurs.end() ? nullptr : it->second;
}
// the game says there is work for n SPUs: that many of those waiting between looks go and look
static void spurs_wake(Spurs* s, int n = 8) {
    { std::lock_guard<std::mutex> g(s->m); s->kicks = std::min(std::max(s->kicks, 0) + std::max(n, 1), s->nspus); }
    s->cv.notify_all();
}

static uint8_t rb(uint32_t a) { return __atomic_load_n(PPUMEM + a, __ATOMIC_SEQ_CST); }
static void wb(uint32_t a, uint8_t v) { LineLock g(a); __atomic_store_n(PPUMEM + a, v, __ATOMIC_SEQ_CST); }
static void add_contention(uint32_t a, int d) {
    LineLock g(a);
    int v = PPUMEM[a] + d;
    PPUMEM[a] = (uint8_t)(v < 0 ? 0 : v);
}

// the workload this SPU should run: runnable, with work (ready count above its contention), best priority
static uint32_t select_workload(SpuThread& t, uint32_t current) {
    uint32_t s = t.spurs->ea;
    uint32_t enabled = r32(s + SP_ENABLED);
    // first workloads with real demand (ready count above contention), then those that only asked for idle SPUs
    for (int pass = 0; pass < 2; ++pass) {
        uint32_t best = 0x20;
        int best_prio = 1 << 30;
        for (uint32_t w = 0; w < 16; ++w) {
            if (!(enabled & (0x80000000u >> w))) continue;
            if (rb(s + SP_STATE1 + w) != WKL_RUNNABLE) continue;
            uint32_t ready = pass == 0 ? rb(s + SP_READY + w) : (rb(s + SP_IDLE + w) & 0x0F);
            uint32_t cont = rb(s + SP_CONTENTION + w), maxc = rb(s + SP_MAXCONT + w);
            if (w == current) cont = cont ? cont - 1 : 0;   // (this SPU's own share)
            if (ready <= cont || cont >= maxc) continue;
            int prio = rb(s + SP_WKLINFO + 0x20 * w + 0x18 + t.num);
            if (prio == 0) continue;   // not allowed on this SPU
            // spread SPUs over equal-priority workloads: fewer SPUs on it already wins, then a per-SPU rotation
            int score = prio * 256 + (int)cont * 16 + (int)((w + 16 - (uint32_t)t.rr) & 15);
            if (w == current) score -= 8;   // stay put on a tie
            if (score < best_prio) { best_prio = score; best = w; }
        }
        if (best < 16) { ++t.rr; return best; }
    }
    return 0x20;
}

static void send_event(SpuThread& t, uint32_t v) {
    uint32_t port = (v >> 24) & 0x3F;
    bool reply = !((v >> 24) & 0x40);
    uint32_t qid = 0;
    {
        std::lock_guard<std::mutex> g(t.spurs->m);
        auto it = t.spurs->ports.find(port);
        if (it != t.spurs->ports.end()) qid = it->second;
    }
    uint32_t result = CELL_OK;
    auto q = kobj_get<KEventQueue>(qid);
    if (!q) result = CELL_ENOTCONN;
    else if (!q->push({0xFFFFFFFF53505501ull, t.id, ((uint64_t)port << 32) | (v & 0xFFFFFF), t.out_mbox})) result = CELL_EBUSY;
    if (g_trace) log("SPU %d event port %u (%06X, %08X) -> queue %X", t.num, port, v & 0xFFFFFF, t.out_mbox, qid);
    if (reply) t.in_mbox.push_back(result);
}

static void spu_kernel(SpuThread* tp) {
    SpuThread& t = *tp;
    SpuCore& c = t.core;
    Spurs& sp = *t.spurs;
    adopt_host_thread(("spu" + std::to_string(t.num)).c_str());
    c.name = "spurs" + std::to_string(t.num);
    c.ls32w(KC_SPURS, 0);
    c.ls32w(KC_SPURS + 4, sp.ea);
    c.ls32w(KC_SPUNUM, t.num);
    c.ls32w(KC_TAG, 0x1F);
    c.ls32w(KC_WKLID, 0x20);
    c.ls32w(KC_WKLUID, 0x20);
    c.ls32w(KC_EXIT, LS_EXIT);
    c.ls32w(KC_SELECT, LS_SELECT);
    c.ls32w(0x1F0, 0xF0020000);
    c.ls32w(0x200, 0x20000);
    c.ls32w(0x280, 0x423A3A02);
    c.ls32w(LS_SELECT, STOP_SELECT);   // stop 0x3F00 (an RR-form stop: opcode 0, code in the low 14 bits)
    c.ls32w(LS_EXIT, STOP_EXIT);

    c.on_stop = [&](SpuCore& core, uint32_t code) -> bool {
        if (code == STOP_SELECT) {   // the policy module polls: may it keep the SPU?
            std::lock_guard<std::mutex> g(sp.m);
            uint32_t w = select_workload(t, t.cur_wid);
            uint32_t status = w < 16 && rb(sp.ea + SP_READY + w) ? 1 : 0;
            core.r[3].u64[1] = ((uint64_t)w << 32) | status;
            core.r[3].u64[0] = 0;
            core.pc = VW(core.r[0], 0) & (LS_SIZE - 4);
            return true;
        }
        if (code == STOP_EXIT) return false;   // back to the kernel loop
        log("SPU %d: stop %04X at %05X in workload %u", t.num, code, core.pc - 4, t.cur_wid);
        // what it was running and where that came from, for the first few (code that isn't code: was it loaded wrong, or
        // was it right and the SPU went astray?)
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 6 && t.cur_wid < 16) {
            uint32_t info = sp.ea + SP_WKLINFO + 0x20 * t.cur_wid;
            uint32_t arg = (uint32_t)r64(info + 8), at = (core.pc - 4) & (LS_SIZE - 4);
            log("  SPU %d: r0 %08X r1 %08X r2 %08X r3 %08X r4 %08X r5 %08X; at %05X: %08X %08X %08X %08X; at 0: %08X %08X %08X %08X", t.num, VW(core.r[0], 0),
                VW(core.r[1], 0), VW(core.r[2], 0), VW(core.r[3], 0), VW(core.r[4], 0), VW(core.r[5], 0), at, core.ls32(at), core.ls32(at + 4), core.ls32(at + 8),
                core.ls32(at + 12), core.ls32(0), core.ls32(4), core.ls32(8), core.ls32(12));
            for (uint32_t k = 0; k < 64; k += 16)
                log("  SPU %d: workload's data %08X: %08X %08X %08X %08X", t.num, arg + k, r32(arg + k), r32(arg + k + 4), r32(arg + k + 8), r32(arg + k + 12));
            for (uint32_t k = 0; k < 8 && k < core.ngets; ++k) {
                const auto& g = core.gets[(core.ngets - 1 - k) % 32];
                if (!g.size) continue;
                log("  SPU %d: %X bytes from %08X to %05X: there now %08X %08X %08X, in the memory %08X %08X %08X", t.num, g.size, g.ea, g.lsa, core.ls32(g.lsa),
                    core.ls32(g.lsa + 4), core.ls32(g.lsa + 8), r32(g.ea), r32(g.ea + 4), r32(g.ea + 8));
            }
        }
        return false;
    };
    c.on_wrch = [&](SpuCore&, uint32_t ch, uint32_t v) -> bool {
        if (ch == 28) { t.out_mbox = v; return true; }
        if (ch == 30) { send_event(t, v); return true; }
        log("SPU %d: write to channel %u (%08X)", t.num, ch, v);
        return true;
    };
    c.on_rdch = [&](SpuCore&, uint32_t ch, uint32_t& v) -> bool {
        if (ch == 29) {
            if (t.in_mbox.empty()) { v = 0; return true; }
            v = t.in_mbox.front();
            t.in_mbox.erase(t.in_mbox.begin());
            return true;
        }
        log("SPU %d: read from channel %u", t.num, ch);
        v = 0;
        return true;
    };
    c.on_rchcnt = [&](SpuCore&, uint32_t ch) -> uint32_t {
        if (ch == 29) return (uint32_t)t.in_mbox.size();
        if (ch == 28 || ch == 30) return 1;
        return 0;
    };

    // A workload's policy module asked to run when it has no work looks through its lists and comes back (inFAMOUS's
    // job manager: about 4000 branches, with some hundreds of bytes fetched; a job fetches its code and data, far
    // more). A real SPU does that flat out. Here an SPU that found nothing waits before it looks again, a little
    // longer each time up to 2 ms, and at once when the game says there is work (kicks: cellSpursReadyCountStore,
    // which inFAMOUS calls for its jobs, with how many SPUs it wants: that many go). Before, every SPU looked every 0.3 ms whatever happened, 20,000 looks for
    // each picture of the city: one whole second of processor time a frame.
    int looks = 0;   // in a row that found nothing
    for (;;) {
        uint32_t w;
        {
            std::unique_lock<std::mutex> lk(sp.m);
            w = select_workload(t, 0x20);
            if (w >= 16) {
                sp.cv.wait_for(lk, std::chrono::milliseconds(2));
                continue;
            }
            add_contention(sp.ea + SP_CONTENTION + w, 1);
        }
        uint32_t info = sp.ea + SP_WKLINFO + 0x20 * w;
        uint32_t addr = (uint32_t)r64(info), size = r32(info + 0x10);
        uint64_t arg = r64(info + 8);
        if (size > LS_SIZE - LS_PM) size = LS_SIZE - LS_PM;
        memcpy(c.ls + LS_PM, PPUMEM + addr, size);
        c.ls_written(LS_PM, size);
        c.note_load(LS_PM, addr, size);
        c.gets[c.ngets++ % 32] = {LS_PM, addr, size};
        c.ls32w(KC_WKLADDR, 0);
        c.ls32w(KC_WKLADDR + 4, addr);
        c.ls32w(KC_WKLUID, rb(info + 0x14));
        c.ls32w(KC_WKLID, w);
        t.cur_wid = w;
        memset(c.r, 0, sizeof c.r);
        VW(c.r[0], 0) = LS_EXIT;
        VW(c.r[1], 0) = 0x3FFB0;
        VW(c.r[3], 0) = KC;
        c.r[4].u64[1] = arg;
        VW(c.r[5], 0) = 1;   // poll status: ready count
        c.pc = LS_PM;
        c.stopped = false;
        c.ints = false;
        c.event_mask = c.event_stat = c.list_stall = 0;
        for (auto& l : c.stalled) l.active = false;
        uint64_t before = c.insns, before_got = c.got_bytes;
        if (g_trace >= 2) log("SPU %d runs workload %u (module %08X, %X bytes, arg %llX)", t.num, w, addr, size, (unsigned long long)arg);
        c.run();
        if (g_trace >= 2) log("SPU %d leaves workload %u at %05X (%llu instructions so far)", t.num, w, c.pc, (unsigned long long)c.insns);
        {
            std::lock_guard<std::mutex> g(sp.m);
            add_contention(sp.ea + SP_CONTENTION + w, -1);
        }
        t.cur_wid = 0x20;
        c.ls32w(KC_WKLID, 0x20);
        // a policy module that found nothing to do: wait before the next look, unless the game has said since that
        // there is work
        if (c.insns - before < 5000 && c.got_bytes - before_got < 2048) {
            std::unique_lock<std::mutex> lk(sp.m);
            int us = looks < 2 ? 100 : looks < 6 ? 300 : looks < 12 ? 1000 : 2000;
            if (looks < 100) ++looks;
            if (sp.cv.wait_for(lk, std::chrono::microseconds(us), [&] { return sp.kicks > 0; })) { --sp.kicks; looks = std::min(looks, 2); }
        } else looks = 0;
        if (c.pc != LS_EXIT + 4 && c.stop_code != STOP_EXIT) std::this_thread::sleep_for(std::chrono::milliseconds(50));   // a fault: don't spin
    }
}

// ---------------------------------------------------------------- PPU side
#define A(i) (c->r[3 + (i)])
#define A32(i) ((uint32_t)c->r[3 + (i)])
#define HLE(name) static uint64_t name(PPU* c)

HLE(_cellSpursAttributeInitialize) {   // (attr, revision, sdk, nSpus, spuPriority, ppuPriority, exitIfNoWork)
    uint32_t a = A32(0);
    memset(mem(a), 0, 512);
    w32(a, A32(1));
    w32(a + 4, A32(2));
    w32(a + 8, A32(3));
    w32(a + 12, A32(4));
    w32(a + 16, A32(5));
    PPUMEM[a + 20] = (uint8_t)A32(6);
    return CELL_OK;
}
HLE(cellSpursInitializeWithAttribute) {   // (spurs, attr)
    uint32_t s = A32(0), a = A32(1);
    memset(mem(s), 0, 0x1000);
    auto* sp = new Spurs;
    sp->ea = s;
    sp->nspus = (int)r32(a + 8);
    if (sp->nspus < 1 || sp->nspus > 6) sp->nspus = 5;
    sp->spu_prio = r32(a + 12);
    sp->ppu_prio = r32(a + 16);
    sp->exit_if_no_work = PPUMEM[a + 20] != 0;
    wb(s + SP_NSPUS, (uint8_t)sp->nspus);
    for (int i = 0; i < 16; ++i) wb(s + SP_MAXCONT + i, 8);
    w32(s + SP_REVISION, r32(a));
    w32(s + SP_SDK, r32(a + 4));
    {
        std::lock_guard<std::mutex> g(g_spurs_m);
        sp->index = (uint32_t)g_spurs.size();
        g_spurs[s] = sp;
    }
    log("SPURS at %08X: %d SPUs", s, sp->nspus);
    for (int i = 0; i < sp->nspus; ++i) {
        auto* t = new SpuThread;
        t->spurs = sp;
        t->num = i;
        t->id = 0x02000000 + sp->index * 8 + i;
        sp->spus.push_back(t);
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 1u << 20);
        pthread_t th;
        pthread_create(&th, &at, [](void* p) -> void* { spu_kernel((SpuThread*)p); return nullptr; }, t);
        pthread_detach(th);
        pthread_attr_destroy(&at);
    }
    return CELL_OK;
}
HLE(_cellSpursWorkloadAttributeInitialize) {   // (attr, revision, sdk, pm, size, data, priority*, minCnt, maxCnt [stack])
    uint32_t a = A32(0);
    memset(mem(a), 0, 512);
    w32(a, A32(1));
    w32(a + 4, A32(2));
    w32(a + 8, A32(3));
    w32(a + 12, A32(4));
    w64(a + 16, A(5));
    if (A32(6)) memcpy(mem(a + 24), mem(A32(6)), 8);
    w32(a + 32, A32(7));
    w32(a + 36, (uint32_t)r64((uint32_t)c->r[1] + 0x70));   // 9th argument
    return CELL_OK;
}
HLE(cellSpursWorkloadAttributeSetName) { w32(A32(0) + 40, A32(1)); w32(A32(0) + 44, A32(2)); return CELL_OK; }
HLE(cellSpursAddWorkloadWithAttribute) {   // (spurs, *wid, attr)
    uint32_t s = A32(0), a = A32(2);
    Spurs* sp = spurs_at(s);
    if (!sp) return CELL_ESRCH;
    std::lock_guard<std::mutex> g(sp->m);
    uint32_t en = r32(s + SP_ENABLED), w = 0;
    while (w < 16 && (en & (0x80000000u >> w))) ++w;
    if (w >= 16) return 0x80410709;   // CELL_SPURS_POLICY_MODULE_ERROR_AGAIN
    uint32_t info = s + SP_WKLINFO + 0x20 * w;
    w64(info, r32(a + 8));         // policy module
    w64(info + 8, r64(a + 16));    // argument
    w32(info + 16, r32(a + 12));   // size
    wb(info + 0x14, (uint8_t)w);
    memcpy(mem(info + 0x18), mem(a + 24), 8);
    uint32_t maxc = r32(a + 36);
    wb(s + SP_MAXCONT + w, (uint8_t)(maxc ? (maxc > 8 ? 8 : maxc) : 8));
    wb(s + SP_MINCONT + w, (uint8_t)r32(a + 32));
    wb(s + SP_READY + w, 0);
    wb(s + SP_CONTENTION + w, 0);
    wb(s + SP_STATE1 + w, WKL_RUNNABLE);
    w32(s + SP_NAMES + 16 * w, r32(a + 40));
    w32(s + SP_NAMES + 16 * w + 4, r32(a + 44));
    w32(s + SP_ENABLED, en | (0x80000000u >> w));
    w32(A32(1), w);
    log("SPURS workload %u: '%s' module %08X (%X bytes), arg %llX, max %u SPUs", w, rstr(r32(a + 44)).c_str(), r32(a + 8),
        r32(a + 12), (unsigned long long)r64(a + 16), maxc);
    return CELL_OK;
}
HLE(cellSpursReadyCountStore) {   // (spurs, wid, value)
    Spurs* sp = spurs_at(A32(0));
    if (!sp || A32(1) >= 16) return CELL_ESRCH;
    {
        std::lock_guard<std::mutex> g(sp->m);
        wb(sp->ea + SP_READY + A32(1), (uint8_t)A32(2));
    }
    spurs_wake(sp, (int)A32(2));
    return CELL_OK;
}
HLE(cellSpursGetInfo) {   // (spurs, info*): CellSpursInfo is 0x118 bytes
    Spurs* sp = spurs_at(A32(0));
    uint32_t o = A32(1);
    if (!sp) return CELL_ESRCH;
    memset(mem(o), 0, 0x118);
    w32(o, sp->nspus);
    w32(o + 4, sp->spu_prio);
    w32(o + 8, sp->ppu_prio);
    PPUMEM[o + 12] = sp->exit_if_no_work;
    w32(o + 0x24, 0x04000100 + sp->index);   // SPU thread group
    for (int i = 0; i < sp->nspus && i < 8; ++i) w32(o + 0x28 + 4 * i, sp->spus[i]->id);
    w64(o + 0x48, 0x01000100 + sp->index * 2);       // handler threads
    w64(o + 0x50, 0x01000101 + sp->index * 2);
    return CELL_OK;
}
HLE(cellSpursGetWorkloadInfo) {   // (spurs, wid, info*): {u64 data, u8 priority[8], u32 pm, u32 size, nameClass, nameInstance, ...}
    uint32_t s = A32(0), w = A32(1), o = A32(2);
    if (w >= 16) return CELL_EINVAL;
    uint32_t info = s + SP_WKLINFO + 0x20 * w;
    memset(mem(o), 0, 0x30);
    w64(o, r64(info + 8));
    memcpy(mem(o + 8), mem(info + 0x18), 8);
    w32(o + 16, (uint32_t)r64(info));
    w32(o + 20, r32(info + 16));
    w32(o + 24, r32(s + SP_NAMES + 16 * w));
    w32(o + 28, r32(s + SP_NAMES + 16 * w + 4));
    wb(o + 0x20, rb(s + SP_CONTENTION + w));
    wb(o + 0x21, rb(s + SP_MINCONT + w));
    wb(o + 0x22, rb(s + SP_MAXCONT + w));
    wb(o + 0x23, rb(s + SP_READY + w));
    return CELL_OK;
}
HLE(cellSpursAttachLv2EventQueue) {   // (spurs, queue, *port, isDynamic)
    Spurs* sp = spurs_at(A32(0));
    if (!sp) return CELL_ESRCH;
    std::lock_guard<std::mutex> g(sp->m);
    uint32_t port = PPUMEM[A32(2)];
    if (A32(3)) {   // dynamic: the first free port from 16
        port = 16;
        while (port < 63 && (sp->port_bits & (1ull << port))) ++port;
    }
    sp->port_bits |= 1ull << port;
    sp->ports[port] = A32(1);
    PPUMEM[A32(2)] = (uint8_t)port;
    return CELL_OK;
}
HLE(cellSpursDetachLv2EventQueue) {   // (spurs, port)
    Spurs* sp = spurs_at(A32(0));
    if (!sp) return CELL_ESRCH;
    std::lock_guard<std::mutex> g(sp->m);
    sp->ports.erase(A32(1) & 0xFF);
    sp->port_bits &= ~(1ull << (A32(1) & 63));
    return CELL_OK;
}
HLE(cellSpursShutdownWorkload) {
    Spurs* sp = spurs_at(A32(0));
    if (!sp || A32(1) >= 16) return CELL_ESRCH;
    std::lock_guard<std::mutex> g(sp->m);
    wb(sp->ea + SP_STATE1 + A32(1), WKL_SHUTTING_DOWN);
    return CELL_OK;
}
HLE(cellSpursRemoveWorkload) {
    Spurs* sp = spurs_at(A32(0));
    if (!sp || A32(1) >= 16) return CELL_ESRCH;
    std::lock_guard<std::mutex> g(sp->m);
    wb(sp->ea + SP_STATE1 + A32(1), 0);
    w32(sp->ea + SP_ENABLED, r32(sp->ea + SP_ENABLED) & ~(0x80000000u >> A32(1)));
    return CELL_OK;
}
HLE(cellSpursRequestIdleSpu) {   // (spurs, wid, count)
    Spurs* sp = spurs_at(A32(0));
    if (!sp || A32(1) >= 16) return CELL_ESRCH;
    {
        std::lock_guard<std::mutex> g(sp->m);
        wb(sp->ea + SP_IDLE + A32(1), (uint8_t)(A32(2) > 15 ? 15 : A32(2)));
    }
    spurs_wake(sp);
    return CELL_OK;
}
HLE(spurs_ok) { (void)c; return CELL_OK; }

void spurs_tasks_register();
void spurs_register() {
#define R(n) hle_register(#n, n)
    R(_cellSpursAttributeInitialize); R(cellSpursInitializeWithAttribute); R(_cellSpursWorkloadAttributeInitialize);
    R(cellSpursWorkloadAttributeSetName); R(cellSpursAddWorkloadWithAttribute); R(cellSpursReadyCountStore);
    R(cellSpursGetInfo); R(cellSpursGetWorkloadInfo); R(cellSpursAttachLv2EventQueue); R(cellSpursDetachLv2EventQueue);
    R(cellSpursShutdownWorkload); R(cellSpursRemoveWorkload); R(cellSpursRequestIdleSpu);
    for (const char* n : {"cellSpursSetExceptionEventHandler", "cellSpursSetPriorities",
                          "cellSpursWaitForWorkloadShutdown", "cellSpursFinalize"})
        hle_register(n, spurs_ok);
#undef R
    spurs_tasks_register();
}

}  // namespace ps3
