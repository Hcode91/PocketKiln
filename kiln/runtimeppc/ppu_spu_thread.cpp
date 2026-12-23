// PocketKiln PS3 runtime - SPU thread groups (LV2's sys_spu_thread_* system calls): SPU programs a game runs itself,
// outside SPURS (Bink's video decoder, for one). Each SPU thread is an SPU interpreter (spu_interp.cpp) on a host
// thread of its own, with its mailboxes, signal notification registers, event ports and queues, and the
// stop-and-signal codes of the SPU side of libsys (send/receive events, thread and group exit).
// SPDX-License-Identifier: MIT
#include "ppu_host.h"
#include "spu_core.h"

#include <deque>
#include <thread>

namespace ps3 {

namespace {

constexpr uint32_t KT_SPU_GROUP = 0x04, KT_SPU_THREAD = 0x05;
// join causes
constexpr uint32_t JOIN_GROUP_EXIT = 1, JOIN_ALL_THREADS_EXIT = 2, JOIN_TERMINATED = 4;
constexpr uint64_t EVENT_USER_KEY = 0xFFFFFFFF53505501ull;   // SYS_SPU_THREAD_EVENT_USER_KEY

struct SpuGroup;
struct SpuThr : KObj {
    uint32_t id = 0;
    int index = 0;
    SpuGroup* group = nullptr;
    std::string name;
    std::unique_ptr<SpuCore> core = std::make_unique<SpuCore>();
    uint64_t args[4] = {};
    uint32_t entry = 0;
    std::mutex m;
    std::condition_variable cv;
    std::deque<uint32_t> in_mbox;
    uint32_t out_mbox = 0;
    uint32_t snr[2] = {}, snr_set[2] = {};
    uint32_t cfg = 0;   // sys_spu_thread_set_spu_cfg: bit 0/1 = signal 1/2 in OR mode
    std::map<uint32_t, std::shared_ptr<KEventQueue>> ports;   // SPU event port -> queue (connect_event)
    std::map<uint32_t, std::shared_ptr<KEventQueue>> spuqs;   // SPU queue number -> queue (bind_queue)
    bool stop = false;
    bool running = false;
    uint32_t status = 0;
};

struct SpuGroup : KObj {
    std::string name;
    int num = 0, prio = 0;
    std::vector<std::shared_ptr<SpuThr>> threads;
    std::mutex m;
    std::condition_variable cv;
    bool started = false, stopped = false;
    int running = 0;
    uint32_t cause = 0, status = 0;
    std::map<uint32_t, std::shared_ptr<KEventQueue>> events;   // group event type -> queue
};

// an SPU ELF (32-bit, big-endian) in guest memory into sys_spu_segment entries: {type, ls_start, size, addr/value}
// with type 1 copy, 2 fill; returns the entry point, or 0 when it isn't an SPU ELF
uint32_t spu_elf_segments(uint32_t elf, std::vector<uint32_t>& segs) {
    if (r32(elf) != 0x7F454C46 || PPUMEM[elf + 4] != 1) return 0;
    uint32_t entry = r32(elf + 0x18), phoff = r32(elf + 0x1C);
    uint32_t phentsize = r16(elf + 0x2A), phnum = r16(elf + 0x2C);
    for (uint32_t i = 0; i < phnum; ++i) {
        uint32_t ph = elf + phoff + i * phentsize;
        if (r32(ph) != 1) continue;   // PT_LOAD
        uint32_t off = r32(ph + 4), va = r32(ph + 8), filesz = r32(ph + 16), memsz = r32(ph + 20);
        if (filesz) segs.insert(segs.end(), {1, va, filesz, elf + off});
        if (memsz > filesz) segs.insert(segs.end(), {2, va + filesz, memsz - filesz, 0});
    }
    return entry;
}

std::shared_ptr<KEventQueue> queue(uint32_t id) { return kobj_get<KEventQueue>(id); }

void finish_thread(SpuThr& t, bool group_exit, uint32_t status) {
    SpuGroup& g = *t.group;
    std::lock_guard<std::mutex> lk(g.m);
    t.status = status;
    if (group_exit && !g.stopped) {
        g.cause = JOIN_GROUP_EXIT;
        g.status = status;
        for (auto& o : g.threads) { std::lock_guard<std::mutex> l2(o->m); o->stop = true; o->cv.notify_all(); }
    }
    if (t.running) { t.running = false; --g.running; }
    if (g.running == 0 && !g.stopped) {
        if (!g.cause) g.cause = JOIN_ALL_THREADS_EXIT;
        g.stopped = true;
        g.cv.notify_all();
    }
}

// an SPU thread sends an event on one of its ports: (port << 24 | data0) on SPU_WrOutIntrMbox, data1 from
// SPU_WrOutMbox; bit 0x40 of the port byte: no reply wanted (throw_event)
void send_event(SpuThr& t, uint32_t v) {
    uint32_t port = (v >> 24) & 0x3F;
    bool reply = !((v >> 24) & 0x40);
    std::shared_ptr<KEventQueue> q;
    {
        std::lock_guard<std::mutex> lk(t.m);
        auto it = t.ports.find(port);
        if (it != t.ports.end()) q = it->second;
    }
    uint32_t result = CELL_OK;
    if (!q) result = CELL_ENOTCONN;
    else if (!q->push({EVENT_USER_KEY, t.id, ((uint64_t)port << 32) | (v & 0xFFFFFF), t.out_mbox})) result = CELL_EBUSY;
    static int told = 0;
    if (g_trace || told < 6) { ++told; log("SPU thread %X event port %u (%06X, %08X): %X", t.id, port, v & 0xFFFFFF, t.out_mbox, result); }
    if (reply) { std::lock_guard<std::mutex> lk(t.m); t.in_mbox.push_back(result); }
}

void spu_thread_main(std::shared_ptr<SpuThr> tp) {
    SpuThr& t = *tp;
    SpuCore& c = *t.core;
    adopt_host_thread(t.name.empty() ? "spu thread" : t.name.c_str());
    c.name = t.name;
    memset(c.r, 0, sizeof c.r);
    for (int i = 0; i < 4; ++i) c.r[3 + i].u64[1] = t.args[i];
    VW(c.r[1], 0) = LS_SIZE - 0x10;
    c.pc = t.entry & (LS_SIZE - 4);
    c.stopped = false;

    c.on_stop = [&](SpuCore& core, uint32_t code) -> bool {
        switch (code) {
        case 0x110: case 0x111: {   // sys_spu_thread_receive_event / tryreceive_event (queue number in SPU_WrOutMbox)
            static int told = 0;
            if (told++ < 6) log("SPU thread %X waits on queue %X", t.id, t.out_mbox);
            std::shared_ptr<KEventQueue> q;
            {
                std::lock_guard<std::mutex> lk(t.m);
                auto it = t.spuqs.find(t.out_mbox);
                if (it != t.spuqs.end()) q = it->second;
            }
            uint32_t vals[4] = {CELL_EINVAL, 0, 0, 0};
            if (q) {
                std::unique_lock<std::mutex> lk(q->m);
                if (code == 0x110)
                    while (q->q.empty() && !q->destroyed && !t.stop) q->cv.wait_for(lk, std::chrono::milliseconds(20));
                if (!q->q.empty()) {
                    Event e = q->q.front();
                    q->q.erase(q->q.begin());
                    vals[0] = CELL_OK; vals[1] = (uint32_t)e.d1; vals[2] = (uint32_t)e.d2; vals[3] = (uint32_t)e.d3;
                } else {
                    vals[0] = q->destroyed ? CELL_ECANCELED : CELL_EBUSY;
                }
            }
            if (t.stop) return false;
            std::lock_guard<std::mutex> lk(t.m);
            for (int i = 0; i < (vals[0] == CELL_OK ? 4 : 1); ++i) t.in_mbox.push_back(vals[i]);
            return true;
        }
        case 0x100: std::this_thread::yield(); return true;   // sys_spu_thread_group_yield
        case 0x101: finish_thread(t, true, t.out_mbox); return false;    // sys_spu_thread_group_exit
        case 0x102: finish_thread(t, false, t.out_mbox); return false;   // sys_spu_thread_exit
        default:
            log("SPU thread %X: stop %04X at %05X", t.id, code, core.pc - 4);
            finish_thread(t, false, code);
            return false;
        }
    };
    c.on_wrch = [&](SpuCore&, uint32_t ch, uint32_t v) -> bool {
        if (ch == 28) { t.out_mbox = v; return true; }
        if (ch == 30) { send_event(t, v); return true; }
        log("SPU thread %X: write to channel %u (%08X)", t.id, ch, v);
        return true;
    };
    c.on_rdch = [&](SpuCore&, uint32_t ch, uint32_t& v) -> bool {
        std::unique_lock<std::mutex> lk(t.m);
        if (ch == 29) {   // SPU_RdInMbox: waits for the PPU (or a reply)
            while (t.in_mbox.empty() && !t.stop) t.cv.wait_for(lk, std::chrono::milliseconds(20));
            if (t.stop) return false;
            v = t.in_mbox.front();
            t.in_mbox.pop_front();
            return true;
        }
        if (ch == 3 || ch == 4) {   // SPU_RdSigNotify1/2: waits for a signal
            int k = ch - 3;
            while (!t.snr_set[k] && !t.stop) t.cv.wait_for(lk, std::chrono::milliseconds(20));
            if (t.stop) return false;
            v = t.snr[k];
            t.snr[k] = 0;
            t.snr_set[k] = 0;
            return true;
        }
        log("SPU thread %X: read from channel %u", t.id, ch);
        v = 0;
        return true;
    };
    c.on_rchcnt = [&](SpuCore&, uint32_t ch) -> uint32_t {
        std::lock_guard<std::mutex> lk(t.m);
        if (ch == 29) return (uint32_t)t.in_mbox.size();
        if (ch == 3 || ch == 4) return t.snr_set[ch - 3] ? 1 : 0;
        if (ch == 28 || ch == 30) return 1;
        return 0;
    };
    if (g_trace) log("SPU thread %X '%s' starts at %05X", t.id, t.name.c_str(), c.pc);
    while (!c.stopped && !t.stop) c.run(200000);
    if (t.running) finish_thread(t, false, t.out_mbox);
    if (g_trace) log("SPU thread %X ends (%llu instructions)", t.id, (unsigned long long)c.insns);
}

} // namespace

uint64_t spu_syscall(PPU* c, uint32_t num, bool& handled) {
    auto a = [c](int i) { return c->r[3 + i]; };
    auto a32 = [c](int i) { return (uint32_t)c->r[3 + i]; };
    handled = true;
    switch (num) {
    case 169: return CELL_OK;   // sys_spu_initialize(max usable, max raw)
    case 170: {   // sys_spu_thread_group_create(id*, num, prio, attr{nsize, name*, type, container})
        auto g = std::make_shared<SpuGroup>();
        g->num = (int)a32(1);
        g->prio = (int)a32(2);
        uint32_t attr = a32(3);
        if (attr && r32(attr + 4)) g->name = rstr(r32(attr + 4), 64);
        if (g->num < 1 || g->num > 6) return CELL_EINVAL;
        g->threads.resize(8);   // by SPU number: any of 0-7, one thread each, num of them in all
        uint32_t id = kobj_add(g, KT_SPU_GROUP);
        w32(a32(0), id);
        log("SPU thread group %X '%s': %d SPUs", id, g->name.c_str(), g->num);
        return CELL_OK;
    }
    case 171: kobj_remove(a32(0)); return CELL_OK;   // sys_spu_thread_group_destroy
    case 172: {   // sys_spu_thread_initialize(thread*, group, spu_num, img*, attr{name*, nsize, option}*, arg{u64 x4}*)
        auto g = kobj_get<SpuGroup>(a32(1));
        if (!g) return CELL_ESRCH;
        uint32_t n = a32(2);
        if (n >= 8 || g->threads[n]) return CELL_EINVAL;
        auto t = std::make_shared<SpuThr>();
        t->group = g.get();
        t->index = (int)n;
        uint32_t attr = a32(4), arg = a32(5), img = a32(3);
        if (attr && r32(attr)) t->name = rstr(r32(attr), 64);
        if (arg) for (int i = 0; i < 4; ++i) t->args[i] = r64(arg + 8 * i);
        // the image: its segments into local storage
        t->entry = r32(img + 4);
        uint32_t segs = r32(img + 8), nsegs = r32(img + 12);
        for (uint32_t i = 0; i < nsegs; ++i) {
            uint32_t s = segs + 16 * i, type = r32(s), ls = r32(s + 4) & (LS_SIZE - 1), size = r32(s + 8), src = r32(s + 12);
            if (ls + size > LS_SIZE) size = LS_SIZE - ls;
            if (type == 1) { memcpy(t->core->ls + ls, PPUMEM + src, size); t->core->ls_written(ls, size); t->core->note_load(ls, src, size); t->core->gets[t->core->ngets++ % 32] = {ls, src, size}; }
            else if (type == 2) for (uint32_t k = 0; k + 4 <= size; k += 4) t->core->ls32w(ls + k, src);
        }
        t->id = kobj_add(t, KT_SPU_THREAD);
        g->threads[n] = t;
        w32(a32(0), t->id);
        log("SPU thread %X '%s' (group %X, SPU %u): entry %05X, %u segments, args %llX %llX %llX %llX", t->id, t->name.c_str(), a32(1), n, t->entry,
            nsegs, (unsigned long long)t->args[0], (unsigned long long)t->args[1], (unsigned long long)t->args[2], (unsigned long long)t->args[3]);
        return CELL_OK;
    }
    case 173: {   // sys_spu_thread_group_start
        auto g = kobj_get<SpuGroup>(a32(0));
        if (!g) return CELL_ESRCH;
        std::vector<std::shared_ptr<SpuThr>> start;
        {
            std::lock_guard<std::mutex> lk(g->m);
            g->started = true;
            g->stopped = false;
            g->cause = g->status = 0;
            g->running = 0;
            for (auto& t : g->threads)
                if (t) { t->stop = false; t->running = true; ++g->running; start.push_back(t); }
        }
        for (auto& t : start) std::thread(spu_thread_main, t).detach();
        return CELL_OK;
    }
    case 174: case 175: case 176: case 179: return CELL_OK;   // suspend, resume, yield, set priority
    case 180: w32(a32(1), 100); return CELL_OK;            // get priority
    case 177: {   // sys_spu_thread_group_terminate(group, value)
        auto g = kobj_get<SpuGroup>(a32(0));
        if (!g) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(g->m);
        g->cause = JOIN_TERMINATED;
        g->status = a32(1);
        for (auto& t : g->threads) if (t) { std::lock_guard<std::mutex> l2(t->m); t->stop = true; t->cv.notify_all(); }
        return CELL_OK;
    }
    case 178: {   // sys_spu_thread_group_join(group, cause*, status*)
        auto g = kobj_get<SpuGroup>(a32(0));
        if (!g) return CELL_ESRCH;
        std::unique_lock<std::mutex> lk(g->m);
        if (!g->stopped) thread_blocking();
        g->cv.wait(lk, [&] { return g->stopped; });
        if (a32(1)) w32(a32(1), g->cause);
        if (a32(2)) w32(a32(2), g->status);
        return CELL_OK;
    }
    case 181: {   // sys_spu_thread_write_ls(thread, lsa, value, size)
        auto t = kobj_get<SpuThr>(a32(0));
        if (!t) return CELL_ESRCH;
        uint32_t ls = a32(1) & (LS_SIZE - 1);
        uint64_t v = a(2);
        switch (a32(3)) {
        case 1: t->core->ls[ls] = (uint8_t)v; t->core->ls_written(ls, 1); break;
        case 2: t->core->ls[ls] = (uint8_t)(v >> 8); t->core->ls[ls + 1] = (uint8_t)v; t->core->ls_written(ls, 2); break;
        case 4: t->core->ls32w(ls, (uint32_t)v); break;
        case 8: t->core->ls32w(ls, (uint32_t)(v >> 32)); t->core->ls32w(ls + 4, (uint32_t)v); break;
        default: return CELL_EINVAL;
        }
        return CELL_OK;
    }
    case 182: {   // sys_spu_thread_read_ls(thread, lsa, value*, size)
        auto t = kobj_get<SpuThr>(a32(0));
        if (!t) return CELL_ESRCH;
        uint32_t ls = a32(1) & (LS_SIZE - 1);
        uint64_t v = 0;
        switch (a32(3)) {
        case 1: v = t->core->ls[ls]; break;
        case 2: v = (uint32_t)t->core->ls[ls] << 8 | t->core->ls[ls + 1]; break;
        case 4: v = t->core->ls32(ls); break;
        case 8: v = (uint64_t)t->core->ls32(ls) << 32 | t->core->ls32(ls + 4); break;
        default: return CELL_EINVAL;
        }
        w64(a32(2), v);
        return CELL_OK;
    }
    case 184: {   // sys_spu_thread_write_snr(thread, number, value)
        auto t = kobj_get<SpuThr>(a32(0));
        if (!t || a32(1) > 1) return CELL_ESRCH;
        int k = (int)a32(1);
        std::lock_guard<std::mutex> lk(t->m);
        if (t->cfg & (1u << k)) t->snr[k] |= a32(2);   // OR mode
        else t->snr[k] = a32(2);
        t->snr_set[k] = 1;
        t->cv.notify_all();
        return CELL_OK;
    }
    case 185: {   // sys_spu_thread_group_connect_event(group, queue, type)
        auto g = kobj_get<SpuGroup>(a32(0));
        if (!g) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(g->m);
        g->events[a32(2)] = queue(a32(1));
        return CELL_OK;
    }
    case 186: { auto g = kobj_get<SpuGroup>(a32(0)); if (g) { std::lock_guard<std::mutex> lk(g->m); g->events.erase(a32(1)); } return CELL_OK; }
    case 187: { auto t = kobj_get<SpuThr>(a32(0)); if (!t) return CELL_ESRCH; t->cfg = (uint32_t)a(1); return CELL_OK; }   // set_spu_cfg
    case 188: { auto t = kobj_get<SpuThr>(a32(0)); if (!t) return CELL_ESRCH; w64(a32(1), t->cfg); return CELL_OK; }
    case 190: {   // sys_spu_thread_write_spu_mb(thread, value)
        auto t = kobj_get<SpuThr>(a32(0));
        if (!t) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(t->m);
        t->in_mbox.push_back(a32(1));
        t->cv.notify_all();
        return CELL_OK;
    }
    case 191: {   // sys_spu_thread_connect_event(thread, queue, type, spup)
        auto t = kobj_get<SpuThr>(a32(0));
        if (!t) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(t->m);
        t->ports[a32(3) & 63] = queue(a32(1));
        return CELL_OK;
    }
    case 192: { auto t = kobj_get<SpuThr>(a32(0)); if (t) { std::lock_guard<std::mutex> lk(t->m); t->ports.erase(a32(2) & 63); } return CELL_OK; }
    case 193: {   // sys_spu_thread_bind_queue(thread, queue, spuq number)
        auto t = kobj_get<SpuThr>(a32(0));
        if (!t) return CELL_ESRCH;
        std::lock_guard<std::mutex> lk(t->m);
        t->spuqs[a32(2)] = queue(a32(1));
        return CELL_OK;
    }
    case 194: { auto t = kobj_get<SpuThr>(a32(0)); if (t) { std::lock_guard<std::mutex> lk(t->m); t->spuqs.erase(a32(1)); } return CELL_OK; }
    case 251: {   // sys_spu_thread_group_connect_event_all_threads(group, queue, port mask, spup*)
        auto g = kobj_get<SpuGroup>(a32(0));
        if (!g) return CELL_ESRCH;
        uint64_t req = a(2);
        auto q = queue(a32(1));
        for (uint32_t port = 0; port < 64; ++port) {
            if (!(req & (1ull << port))) continue;
            bool free = true;
            for (auto& t : g->threads) if (t && t->ports.count(port)) free = false;
            if (!free) continue;
            for (auto& t : g->threads) if (t) { std::lock_guard<std::mutex> lk(t->m); t->ports[port] = q; }
            PPUMEM[a32(3)] = (uint8_t)port;
            return CELL_OK;
        }
        return CELL_EISCONN;
    }
    case 252: {   // disconnect_event_all_threads(group, spup)
        auto g = kobj_get<SpuGroup>(a32(0));
        if (g) for (auto& t : g->threads) if (t) { std::lock_guard<std::mutex> lk(t->m); t->ports.erase(a32(1) & 63); }
        return CELL_OK;
    }
    case 156: {   // sys_spu_image_open(img*, path)
        std::string p = host_path(rstr(a32(1)));
        FILE* f = fopen(p.c_str(), "rb");
        if (!f) return CELL_ENOENT;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint32_t buf = mem_alloc_hle((uint32_t)n, 128);
        size_t got = fread(PPUMEM + buf, 1, (size_t)n, f);
        fclose(f);
        (void)got;
        return spu_image_from_elf(a32(0), buf) ? CELL_OK : CELL_ENOEXEC;
    }
    }
    handled = false;
    return 0;
}

// fills a sys_spu_image {type, entry_point, segs*, nsegs} from an SPU ELF in guest memory
bool spu_image_from_elf(uint32_t img, uint32_t elf) {
    std::vector<uint32_t> segs;
    uint32_t entry = spu_elf_segments(elf, segs);
    if (!entry && segs.empty()) return false;
    uint32_t n = (uint32_t)segs.size() / 4;
    uint32_t arr = mem_alloc_hle(n * 16 + 16, 16);
    for (size_t i = 0; i < segs.size(); ++i) w32(arr + 4 * (uint32_t)i, segs[i]);
    w32(img, 0);          // SYS_SPU_IMAGE_TYPE_USER
    w32(img + 4, entry);
    w32(img + 8, arr);
    w32(img + 12, n);
    return true;
}

}  // namespace ps3
