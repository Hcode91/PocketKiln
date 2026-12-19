// PocketKiln PS3 runtime - SPURS tasksets, event flags and lock-free queues, with native versions of well-known
// SPU tasks. A task the runtime knows (by the name in its ELF's .note.spu_name) runs as host code fed straight from
// the queue it serves; others are reported (the general taskset runtime isn't written yet).
//   edgezlib_inflate_task.spu.elf (Edge zlib): 32-byte queue elements
//     +0 src  +4 dst  +8 src size  +C dst size  +10 counter address | flag  +14 event flag  +18 u16 event bits
//     +1A u16 / +1C u16 extra dst space before / after
//   when an element is done: the counter (if any) is decremented and, when it reaches 0 (or with no counter),
//   the event bits are set.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"

#include <vector>
#include <zlib.h>

namespace ps3 {

#define A(i) (c->r[3 + (i)])
#define A32(i) ((uint32_t)c->r[3 + (i)])
#define HLE(name) static uint64_t name(PPU* c)

// ---------------------------------------------------------------- event flags
struct EventFlag {
    std::mutex m;
    std::condition_variable cv;
    uint16_t bits = 0;
    uint32_t clear_mode = 0;   // 0 auto: a satisfied waiter clears the bits it waited for
};
static std::mutex g_ef_m;
static std::map<uint32_t, std::shared_ptr<EventFlag>> g_efs;
static std::shared_ptr<EventFlag> eflag(uint32_t ea, bool create = false) {
    std::lock_guard<std::mutex> g(g_ef_m);
    auto it = g_efs.find(ea);
    if (it != g_efs.end()) return it->second;
    if (!create) return nullptr;
    auto e = std::make_shared<EventFlag>();
    g_efs[ea] = e;
    return e;
}
void spurs_event_flag_set(uint32_t ea, uint16_t bits) {
    auto e = eflag(ea, true);
    {
        std::lock_guard<std::mutex> g(e->m);
        e->bits |= bits;
        w16(ea, e->bits);
    }
    e->cv.notify_all();
}
HLE(_cellSpursEventFlagInitialize) {   // (spurs/taskset owner, taskset, eventFlag, clearMode, direction)
    uint32_t ea = A32(2);
    memset(mem(ea), 0, 128);
    PPUMEM[ea + 0x0E] = (uint8_t)A32(4);
    PPUMEM[ea + 0x0F] = (uint8_t)A32(3);
    auto e = eflag(ea, true);
    std::lock_guard<std::mutex> g(e->m);
    e->bits = 0;
    e->clear_mode = A32(3);
    return CELL_OK;
}
HLE(cellSpursEventFlagWait) {   // (eventFlag, u16 *mask, mode: 0 OR, 1 AND)
    auto e = eflag(A32(0), true);
    uint16_t want = r16(A32(1));
    bool all = A32(2) == 1;
    std::unique_lock<std::mutex> lk(e->m);
    thread_blocking();
    e->cv.wait(lk, [&] { return all ? (e->bits & want) == want : (e->bits & want) != 0; });
    w16(A32(1), e->bits);
    if (e->clear_mode == 0) e->bits &= ~want;
    w16(A32(0), e->bits);
    return CELL_OK;
}
HLE(cellSpursEventFlagClear) {
    auto e = eflag(A32(0), true);
    std::lock_guard<std::mutex> g(e->m);
    e->bits &= ~(uint16_t)A32(1);
    w16(A32(0), e->bits);
    return CELL_OK;
}

// ---------------------------------------------------------------- native tasks
struct NativeTask { std::string name; uint32_t taskset = 0; };
static std::mutex g_tasks_m;
static std::vector<NativeTask> g_native_tasks;
static bool have_native(const char* name) {
    std::lock_guard<std::mutex> g(g_tasks_m);
    for (auto& t : g_native_tasks) if (t.name == name) return true;
    return false;
}

static int g_inflate_log = 0;
static void edgezlib_element(uint32_t el) {
    uint32_t src = r32(el), dst = r32(el + 4), src_size = r32(el + 8), size = r32(el + 12);
    uint32_t counter = r32(el + 16) & ~3u, flag = r32(el + 20);
    uint16_t bits = r16(el + 24), pre = r16(el + 26), post = r16(el + 28);
    uint32_t cap = pre + size + post;
    const uint8_t* in = PPUMEM + src;
    // the stream inflates to pre + size + post bytes; only the middle `size` bytes go to dst
    static thread_local std::vector<uint8_t> tmp;
    tmp.resize(cap ? cap : 1);
    z_stream zs{};
    bool zlib_header = src_size >= 2 && (in[0] & 0x0F) == 8 && ((in[0] << 8) | in[1]) % 31 == 0;
    inflateInit2(&zs, zlib_header ? 15 : -15);
    zs.next_in = (Bytef*)in;
    zs.avail_in = src_size;
    zs.next_out = tmp.data();
    zs.avail_out = cap;
    int r = inflate(&zs, Z_FINISH);
    uint32_t out = cap - zs.avail_out;
    inflateEnd(&zs);
    if (r != Z_STREAM_END && r != Z_BUF_ERROR && src_size <= cap) {   // stored, not compressed
        memcpy(tmp.data(), in, src_size);
        out = src_size;
    }
    if (out > pre) memcpy(PPUMEM + dst, tmp.data() + pre, out - pre < size ? out - pre : size);
    if (g_trace || g_inflate_log < 8) {
        ++g_inflate_log;
        log("edgezlib: %08X (%u bytes%s) -> %08X: %u bytes (space %u+%u+%u), result %d, counter %08X|%X, flag %08X bits %X",
            src, src_size, zlib_header ? ", zlib" : "", dst, out, pre, size, post, r, counter, r32(el + 16) & 3, flag, bits);
    }
    bool fire = true;
    if (counter) {
        uint32_t* p = (uint32_t*)(PPUMEM + counter);
        uint32_t old = __atomic_load_n(p, __ATOMIC_SEQ_CST), nv;
        do { nv = __builtin_bswap32(__builtin_bswap32(old) - 1); } while (!__atomic_compare_exchange_n(p, &old, nv, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        fire = (__builtin_bswap32(old) & 0x7FFFFFFF) == 1;
    }
    if (fire && flag) spurs_event_flag_set(flag, bits);
}

// ---------------------------------------------------------------- lock-free queues
struct LFQueue { uint32_t owner = 0, buffer = 0, size = 0, depth = 0, direction = 0; };
static std::mutex g_lfq_m;
static std::map<uint32_t, LFQueue> g_lfqs;
HLE(_cellSpursLFQueueInitialize) {   // (owner, queue, buffer, size, depth, direction)
    std::lock_guard<std::mutex> g(g_lfq_m);
    g_lfqs[A32(1)] = {A32(0), A32(2), A32(3), A32(4), A32(5)};
    memset(mem(A32(1)), 0, 128);
    return CELL_OK;
}
HLE(_cellSpursLFQueuePushBody) {   // (queue, element, isBlocking)
    LFQueue q;
    {
        std::lock_guard<std::mutex> g(g_lfq_m);
        auto it = g_lfqs.find(A32(0));
        if (it == g_lfqs.end()) return CELL_ESRCH;
        q = it->second;
    }
    if (q.size == 32 && have_native("edgezlib_inflate_task.spu.elf")) {
        edgezlib_element(A32(1));
        return CELL_OK;
    }
    static bool once = false;
    if (!once) { once = true; log("LF queue %08X push (element size %u): no consumer for it yet", A32(0), q.size); }
    return CELL_OK;
}

// ---------------------------------------------------------------- tasksets and tasks
static std::string spu_elf_name(uint32_t elf) {
    if (r32(elf) != 0x7F454C46) return "";
    uint32_t shoff = r32(elf + 32);
    uint16_t shnum = r16(elf + 48), shstr = r16(elf + 50);
    uint32_t stroff = r32(elf + shoff + 40 * shstr + 16);
    for (uint32_t i = 0; i < shnum; ++i) {
        uint32_t sh = elf + shoff + 40 * i;
        if (rstr(elf + stroff + r32(sh)) == ".note.spu_name") {
            uint32_t o = elf + r32(sh + 16);
            uint32_t namesz = r32(o), descsz = r32(o + 4);
            return rstr(o + 12 + ((namesz + 3) & ~3u), descsz);
        }
    }
    return "";
}
static uint32_t g_task_ids = 0;
HLE(cellSpursCreateTasksetWithAttribute) {   // (spurs, taskset, attr)
    memset(mem(A32(1)), 0, 0x1900);
    return CELL_OK;
}
HLE(cellSpursCreateTask) {   // (taskset, *taskId, elf, context, size, lsPattern, argument)
    std::string name = spu_elf_name(A32(2));
    uint32_t id = g_task_ids++;
    w32(A32(1), id);
    if (name == "edgezlib_inflate_task.spu.elf") {
        std::lock_guard<std::mutex> g(g_tasks_m);
        g_native_tasks.push_back({name, A32(0)});
        log("SPURS task %u: %s runs natively", id, name.c_str());
        return CELL_OK;
    }
    log("SPURS task %u: '%s' (elf %08X) - SPU tasks other than the known ones aren't run yet", id, name.c_str(), A32(2));
    return CELL_OK;
}
HLE(tasks_ok) { (void)c; return CELL_OK; }

void spurs_tasks_register() {
#define R(n) hle_register(#n, n)
    R(_cellSpursEventFlagInitialize); R(cellSpursEventFlagWait); R(cellSpursEventFlagClear);
    R(_cellSpursLFQueueInitialize); R(_cellSpursLFQueuePushBody);
    R(cellSpursCreateTasksetWithAttribute); R(cellSpursCreateTask);
    for (const char* n : {"cellSpursEventFlagAttachLv2EventQueue", "cellSpursEventFlagDetachLv2EventQueue",
                          "cellSpursLFQueueAttachLv2EventQueue", "cellSpursLFQueueDetachLv2EventQueue", "cellSpursShutdownTaskset",
                          "cellSpursJoinTaskset", "_cellSpursTasksetAttributeInitialize", "cellSpursTasksetAttributeSetName"})
        hle_register(n, tasks_ok);
#undef R
}

}  // namespace ps3
