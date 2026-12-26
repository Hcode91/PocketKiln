// PocketKiln PS3 runtime - cellGcmSys and the RSX command processor. The game writes RSX commands into a FIFO in
// main memory and moves the PUT pointer; the RSX thread here follows GET up to PUT: jumps, calls, semaphores,
// labels, flips and handler calls. Drawing methods go to the renderer (rsx_gl.cpp on the GPU, else rsx_soft.cpp).
// SPDX-License-Identifier: MIT
#include "ppu_host.h"

#include <chrono>
#include <set>
#include <thread>

namespace ps3 {

struct Gcm {
    uint32_t context_addr = 0, control_addr = 0, label_addr = 0;
    uint32_t io_address = 0, io_size = 0, cmd_size = 0;
    uint32_t fragments = 0;
    uint32_t io_table = 0, ea_table = 0;   // offset tables (u16 per MB)
    uint32_t flip_handler = 0, vblank_handler = 0, user_handler = 0, queue_handler = 0, graphics_handler = 0;
    uint32_t flip_mode = 0;
    struct Disp { uint32_t offset, pitch, width, height; } disp[8]{};
    std::atomic<uint64_t> flips{0};
    std::atomic<bool> started{false};
    uint32_t sem_offset_406e = 0, sem_offset_4097 = 0;
    uint32_t callback_opd = 0;
    uint64_t draws = 0;
} g_gcm;

constexpr uint32_t LOCAL_SIZE = 0x0F900000;

// io offset <-> effective address
static uint32_t io_to_ea(uint32_t off) {
    uint32_t mb = r16(g_gcm.io_table + (off >> 20) * 2);
    if (mb == 0xFFFF) return 0;
    return (mb << 20) | (off & 0xFFFFF);
}
static uint32_t offset_to_ea(uint32_t off, bool local) { return local ? MEM_RSX + off : io_to_ea(off); }
static void map_io(uint32_t ea, uint32_t io, uint32_t size) {
    for (uint32_t i = 0; i < (size + 0xFFFFF) >> 20; ++i) {
        w16(g_gcm.io_table + ((io >> 20) + i) * 2, (uint16_t)((ea >> 20) + i));
        w16(g_gcm.ea_table + ((ea >> 20) + i) * 2, (uint16_t)((io >> 20) + i));
    }
}

// ---------------------------------------------------------------- the RSX thread
static uint32_t ctrl_put() { return r32_after(g_gcm.control_addr); }
static uint32_t ctrl_get() { return r32_after(g_gcm.control_addr + 4); }

void rsx_method(uint32_t m, uint32_t arg);   // rsx_soft.cpp
bool rsx_gl_active();                        // rsx_gl.cpp
bool rsx_gl_present(uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch);
void rsx_gl_poll();
bool rsx_write_png(const std::string& path, uint32_t ea, uint32_t w, uint32_t h, uint32_t pitch);
uint64_t rsx_draw_count();
uint64_t rsx_tri_count();

uint32_t gcm_offset_to_ea(uint32_t off, uint32_t location) {
    return location == 0 ? MEM_RSX + (off & 0x0FFFFFFF) : io_to_ea(off);
}

uint64_t gcm_flip_count() { return g_gcm.flips.load(); }
// what the RSX thread spent waiting, in microseconds: for the game's commands, and in showing the picture (where a
// driver holds it up when the GPU is behind). For the speed line of the log
static std::atomic<uint64_t> g_wait_us{0}, g_show_us{0};
void gcm_waits(uint64_t& commands_us, uint64_t& show_us) { commands_us = g_wait_us.load(); show_us = g_show_us.load(); }
struct Waited {
    std::atomic<uint64_t>& to;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~Waited() { to += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count(); }
};
static void do_flip(uint32_t buffer) {
    uint64_t n = ++g_gcm.flips;
    if (g_trace) log("flip buffer %u", buffer);
    // desktop: KILN_PS3_SHOTS=dir[,every] writes the displayed buffer as PNGs
    static const char* shots = getenv("KILN_PS3_SHOTS");
    if (shots && buffer < 8) {
        std::string dir = shots;
        uint64_t every = 30;
        size_t comma = dir.find(',');
        if (comma != std::string::npos) { every = strtoull(dir.c_str() + comma + 1, nullptr, 10); dir.resize(comma); }
        if (every && (n == 1 || n % every == 0)) {
            auto& d = g_gcm.disp[buffer];
            char name[64];
            snprintf(name, sizeof name, "/flip%05llu.png", (unsigned long long)n);
            rsx_write_png(dir + name, MEM_RSX + d.offset, d.width, d.height, d.pitch);
            // KILN_PS3_SURFS=ea:w:h:pitch,...: other render targets beside each shot (desktop checks of the passes)
            if (const char* sf = getenv("KILN_PS3_SURFS")) {
                int k = 0;
                for (const char* q = sf; *q; ++k) {
                    uint32_t ea = strtoul(q, (char**)&q, 16), w = 0, h = 0, pitch = 0;
                    if (*q == ':') w = strtoul(q + 1, (char**)&q, 10);
                    if (*q == ':') h = strtoul(q + 1, (char**)&q, 10);
                    if (*q == ':') pitch = strtoul(q + 1, (char**)&q, 10);
                    char nm[96];
                    snprintf(nm, sizeof nm, "/flip%05llu_%08X.png", (unsigned long long)n, ea);
                    if (w && h && pitch) rsx_write_png(dir + nm, ea, w, h, pitch);
                    if (*q == ',') ++q; else break;
                }
            }
            log("flip %llu: buffer %u -> %s%s (%llu draws, %llu triangles so far)", (unsigned long long)n, buffer, dir.c_str(), name,
                (unsigned long long)rsx_draw_count(), (unsigned long long)rsx_tri_count());
        }
    }
    if (buffer < 8) {
        auto& d = g_gcm.disp[buffer];
        Waited w{g_show_us};
        if (d.width && d.height && !rsx_gl_present(MEM_RSX + d.offset, d.width, d.height, d.pitch) && g_present)
            g_present(PPUMEM + MEM_RSX + d.offset, d.width, d.height, d.pitch);
    }
    if (g_gcm.flip_handler) call_guest(g_gcm.flip_handler, {1});
}

static void method(uint32_t m, uint32_t arg) {
    static const bool list_methods = getenv("KILN_RSX_METHODS") != nullptr;
    if (list_methods) {   // desktop: name each method the game uses, once
        static std::mutex mm;
        static std::set<uint32_t> seen;
        std::lock_guard<std::mutex> g(mm);
        if (seen.insert(m).second) log("RSX method %04X first used (%08X)", m, arg);
    }
    rsx_method(m, arg);
    switch (m) {
    case 0x0050: w32_after(g_gcm.control_addr + 8, arg); break;                   // SET_REFERENCE
    case 0x0064: g_gcm.sem_offset_406e = arg; break;                       // SEMAPHORE_OFFSET
    case 0x0068: {                                                          // SEMAPHORE_ACQUIRE
        uint32_t a = g_gcm.label_addr + g_gcm.sem_offset_406e;
        auto t0 = std::chrono::steady_clock::now();
        while (r32_after(a) != arg) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) {
                log("RSX: semaphore %08X stuck at %X (waiting for %X); going on", a, r32_after(a), arg);
                break;
            }
        }
        break;
    }
    case 0x006C: w32_after(g_gcm.label_addr + g_gcm.sem_offset_406e, arg); break;   // SEMAPHORE_RELEASE
    case 0x1D6C: g_gcm.sem_offset_4097 = arg; break;
    case 0x1D70:   // BACK_END_WRITE_SEMAPHORE_RELEASE
        w32_after(g_gcm.label_addr + g_gcm.sem_offset_4097, (arg & 0xFF00FF00) | ((arg & 0xFF) << 16) | ((arg >> 16) & 0xFF));
        break;
    case 0x1D74: w32_after(g_gcm.label_addr + g_gcm.sem_offset_4097, arg); break;   // TEXTURE_READ_SEMAPHORE_RELEASE
    case 0xFEAC: do_flip(arg); break;                                       // GCM_FLIP_COMMAND
    case 0xEB00: if (g_gcm.user_handler) call_guest(g_gcm.user_handler, {arg}); break;   // GCM_SET_USER_COMMAND
    case 0xE944: if (g_gcm.queue_handler) call_guest(g_gcm.queue_handler, {1}); break;   // GCM_DRIVER_QUEUE
    default: break;
    }
}

static void rsx_thread() {
    adopt_host_thread("rsx");
    rsx_gl_active();   // the GPU renderer's context is this thread's
    std::vector<uint32_t> call_stack;
    for (;;) {
        rsx_gl_poll();
        uint32_t get = ctrl_get(), put = ctrl_put();
        if (get == put) {
            Waited w{g_wait_us};
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            continue;
        }
        uint32_t ea = io_to_ea(get);
        if (!ea) {
            log("RSX: GET %08X isn't mapped; stopping the FIFO", get);
            return;
        }
        uint32_t cmd = r32_after(ea);   // (it may be one patched in just now)
        if (g_trace >= 3) log("RSX %08X: %08X (put %08X)", get, cmd, put);
        if ((cmd & 0xE0000003) == 0x20000000) { w32_after(g_gcm.control_addr + 4, cmd & 0x1FFFFFFC); continue; }   // old jump
        if ((cmd & 3) == 1) { w32_after(g_gcm.control_addr + 4, cmd & 0xFFFFFFFC); continue; }                       // jump
        if ((cmd & 3) == 2) { call_stack.push_back(get + 4); w32_after(g_gcm.control_addr + 4, cmd & 0xFFFFFFFC); continue; }
        if (cmd == 0x00020000) {   // return
            if (call_stack.empty()) { log("RSX: return with no call"); return; }
            w32_after(g_gcm.control_addr + 4, call_stack.back());
            call_stack.pop_back();
            continue;
        }
        if (cmd == 0) { w32_after(g_gcm.control_addr + 4, get + 4); continue; }   // NOP
        if (cmd == 0xFFFFFFFF) {
            // a jump the game patches in later (to a segment an SPU job builds). Wait for it a while; if it never
            // comes, step over it (what follows is NOPs up to the next segment) so frames keep going
            static uint32_t stuck_at = 0;
            static std::chrono::steady_clock::time_point since;
            if (stuck_at != get) { stuck_at = get; since = std::chrono::steady_clock::now(); }
            if (std::chrono::steady_clock::now() - since < std::chrono::milliseconds(100)) {
                Waited w{g_wait_us};
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                continue;
            }
            static int warned = 0;
            if (warned++ < 5) log("RSX: unpatched jump at %08X; stepping over it", get);
            w32_after(g_gcm.control_addr + 4, get + 4);
            continue;
        }
        uint32_t count = (cmd >> 18) & 0x7FF, m = cmd & 0xFFFC;
        bool noinc = (cmd & 0x40000000) != 0;
        for (uint32_t i = 0; i < count; ++i) method(noinc ? m : m + 4 * i, r32(ea + 4 + 4 * i));
        w32_after(g_gcm.control_addr + 4, get + 4 + 4 * count);
    }
}

static void vblank_thread() {
    adopt_host_thread("vblank");
    auto next = std::chrono::steady_clock::now();
    for (;;) {
        next += std::chrono::microseconds(16683);
        std::this_thread::sleep_until(next);
        if (g_gcm.vblank_handler) call_guest(g_gcm.vblank_handler, {1});
    }
}

// ---------------------------------------------------------------- cellGcmSys
#define A(i) (c->r[3 + (i)])
#define A32(i) ((uint32_t)c->r[3 + (i)])
#define HLE(name) static uint64_t name(PPU* c)

// the command buffer is used as 32 KB fragments, the first starting 4 KB in; when one fills, the game calls
// this through context->callback: jump to the next fragment once the RSX has left it
static uint64_t gcm_callback(PPU* c) {
    uint32_t ctx = A32(0);
    uint32_t cur = r32(ctx + 8);
    uint32_t base = g_gcm.io_address;
    uint32_t idx = (cur - base) / 0x8000;
    uint32_t next = (idx + 1) % g_gcm.fragments;
    uint32_t begin = base + next * 0x8000 + (next == 0 ? 0x1000 : 0);
    uint32_t frag_off = next * 0x8000, frag_end = frag_off + 0x8000;
    w32_after(g_gcm.control_addr, cur - base);   // flush: the RSX may read up to the jump
    w32(cur, 0x20000000 | (begin - base));
    // wait until GET is outside the fragment we're about to write
    for (;;) {
        uint32_t get = ctrl_get();
        if (get < frag_off || get >= frag_end) break;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    w32(ctx, begin);
    w32(ctx + 4, base + next * 0x8000 + 0x8000 - 4);
    w32(ctx + 8, begin);
    return CELL_OK;
}

HLE(_cellGcmInitBody) {   // (context**, cmdSize, ioSize, ioAddress)
    Gcm& g = g_gcm;
    g.cmd_size = A32(1);
    g.io_size = A32(2);
    g.io_address = A32(3);
    g.fragments = g.cmd_size / 0x8000;
    if (!g.fragments) g.fragments = 1;
    uint32_t area = mem_alloc_hle(0x400000, 0x100000);
    g.context_addr = area;
    g.control_addr = area + 0x100000 + 0x40;
    g.label_addr = area + 0x300000;
    g.io_table = mem_alloc_hle(512 * 2);
    g.ea_table = mem_alloc_hle(4096 * 2);
    memset(mem(g.io_table), 0xFF, 512 * 2);
    memset(mem(g.ea_table), 0xFF, 4096 * 2);
    map_io(g.io_address, 0, g.io_size);
    for (int i = 0; i < 256; ++i) w32(g.label_addr + i * 16, 0);
    if (!g.callback_opd) g.callback_opd = hle_opd_for("cellGcmSys", "gcm_internal_callback");
    uint32_t ctx = g.context_addr;
    w32(ctx, g.io_address + 0x1000);                 // begin
    w32(ctx + 4, g.io_address + 0x8000 - 4);         // end
    w32(ctx + 8, g.io_address + 0x1000);             // current
    w32(ctx + 12, g.callback_opd);                   // callback
    w32(A32(0), ctx);
    w32(g.control_addr, 0x1000);       // put
    w32(g.control_addr + 4, 0x1000);   // get
    w32(g.control_addr + 8, 0xFFFFFFFF);
    log("cellGcm: io %08X (+%X), command buffer %X", g.io_address, g.io_size, g.cmd_size);
    if (!g.started.exchange(true)) {
        std::thread(rsx_thread).detach();
        std::thread(vblank_thread).detach();
    }
    return CELL_OK;
}
HLE(cellGcmGetControlRegister) { (void)c; return g_gcm.control_addr; }
HLE(cellGcmGetLabelAddress) { return g_gcm.label_addr + 16 * (A32(0) & 0xFF); }
HLE(cellGcmGetConfiguration) {
    uint32_t p = A32(0);
    w32(p, MEM_RSX); w32(p + 4, g_gcm.io_address); w32(p + 8, LOCAL_SIZE); w32(p + 12, g_gcm.io_size);
    w32(p + 16, 650000000); w32(p + 20, 500000000);
    return CELL_OK;
}
HLE(cellGcmAddressToOffset) {   // (address, *offset)
    uint32_t a = A32(0);
    if (a >= MEM_RSX && a < MEM_RSX + LOCAL_SIZE) { w32(A32(1), a - MEM_RSX); return CELL_OK; }
    uint32_t io = r16(g_gcm.ea_table + (a >> 20) * 2);
    if (io == 0xFFFF) return 0x802100FF;
    w32(A32(1), (io << 20) | (a & 0xFFFFF));
    return CELL_OK;
}
HLE(cellGcmMapMainMemory) {   // (ea, size, *offset)
    uint32_t io = 0;
    for (; io < 512; ++io) {   // first free run of MBs
        uint32_t n = (A32(1) + 0xFFFFF) >> 20, k = 0;
        while (k < n && io + k < 512 && r16(g_gcm.io_table + (io + k) * 2) == 0xFFFF) ++k;
        if (k == n) break;
    }
    if (io >= 512) return 0x80210005;
    map_io(A32(0), io << 20, A32(1));
    w32(A32(2), io << 20);
    return CELL_OK;
}
HLE(cellGcmUnmapIoAddress) {
    uint32_t io = A32(0) >> 20;
    uint32_t ea = r16(g_gcm.io_table + io * 2);
    if (ea != 0xFFFF) { w16(g_gcm.io_table + io * 2, 0xFFFF); w16(g_gcm.ea_table + ea * 2, 0xFFFF); }
    return CELL_OK;
}
// CellGcmOffsetTable {ioAddress, eaAddress}: ioAddress is indexed by effective-address MB and gives the IO MB,
// eaAddress is indexed by IO MB and gives the effective-address MB
HLE(cellGcmGetOffsetTable) { w32(A32(0), g_gcm.ea_table); w32(A32(0) + 4, g_gcm.io_table); return CELL_OK; }
HLE(cellGcmSetDisplayBuffer) {   // (id, offset, pitch, width, height)
    if (A32(0) < 8) g_gcm.disp[A32(0)] = {A32(1), A32(2), A32(3), A32(4)};
    log("display buffer %u: offset %X, %ux%u pitch %u", A32(0), A32(1), A32(3), A32(4), A32(2));
    return CELL_OK;
}
HLE(cellGcmSetFlipMode) { g_gcm.flip_mode = A32(0); return CELL_OK; }
HLE(cellGcmSetFlipHandler) { g_gcm.flip_handler = A32(0); return CELL_OK; }
HLE(cellGcmSetVBlankHandler) { g_gcm.vblank_handler = A32(0); return CELL_OK; }
HLE(cellGcmSetUserHandler) { g_gcm.user_handler = A32(0); return CELL_OK; }
HLE(cellGcmSetQueueHandler) { g_gcm.queue_handler = A32(0); return CELL_OK; }
HLE(cellGcmSetGraphicsHandler) { g_gcm.graphics_handler = A32(0); return CELL_OK; }
static void put_cmds(uint32_t ctx, std::initializer_list<uint32_t> words, PPU* c) {
    uint32_t cur = r32(ctx + 8), end = r32(ctx + 4);
    if (cur + 4 * words.size() > end) {
        uint64_t saved = c->r[3];
        c->r[3] = ctx;
        gcm_callback(c);
        c->r[3] = saved;
        cur = r32(ctx + 8);
    }
    for (uint32_t w : words) { w32(cur, w); cur += 4; }
    w32(ctx + 8, cur);
}
HLE(_cellGcmSetFlipCommand) { put_cmds(A32(0), {(1u << 18) | 0xFEAC, A32(1)}, c); return CELL_OK; }
HLE(_cellGcmSetFlipCommandWithWaitLabel) {   // (ctx, id, label, value)
    put_cmds(A32(0), {(1u << 18) | 0xFEAC, A32(1)}, c);
    w32(g_gcm.label_addr + 16 * (A32(2) & 0xFF), A32(3));
    return CELL_OK;
}
HLE(cellGcmSetFlipImmediate) { do_flip(A32(0)); return CELL_OK; }
HLE(gcm_ok) { (void)c; return CELL_OK; }

void gcm_register() {
#define R(n) hle_register(#n, n)
    hle_register("gcm_internal_callback", gcm_callback);
    R(_cellGcmInitBody); R(cellGcmGetControlRegister); R(cellGcmGetLabelAddress); R(cellGcmGetConfiguration);
    R(cellGcmAddressToOffset); R(cellGcmMapMainMemory); R(cellGcmUnmapIoAddress); R(cellGcmGetOffsetTable);
    R(cellGcmSetDisplayBuffer); R(cellGcmSetFlipMode); R(cellGcmSetFlipHandler); R(cellGcmSetVBlankHandler);
    R(cellGcmSetUserHandler); R(cellGcmSetQueueHandler); R(cellGcmSetGraphicsHandler); R(_cellGcmSetFlipCommand);
    R(_cellGcmSetFlipCommandWithWaitLabel); R(cellGcmSetFlipImmediate);
    for (const char* n : {"cellGcmSetDebugOutputLevel", "cellGcmSetTileInfo", "cellGcmBindTile", "cellGcmUnbindTile",
                          "cellGcmBindZcull", "cellGcmUnbindZcull", "cellGcmSortRemapEaIoAddress", "_cellGcmFunc15"})
        hle_register(n, gcm_ok);
#undef R
}

}  // namespace ps3
