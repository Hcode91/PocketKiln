// PocketKiln PS3 runtime - an SPU: 256 KB local store, 128 vector registers, the MFC (DMA to and from main
// memory, atomic reservations, tag groups) and the channel interface. Runs code with an interpreter; recompiled
// code (spu_rec.h, from the SPU programs in the EBOOT) uses the same state and runs wherever its bytes are loaded.
// SPDX-License-Identifier: MIT
#pragma once
#include "spu_rec.h"
#include <vector>
#include <cstdint>
#include <functional>
#include <string>

namespace ps3 {

constexpr uint32_t LS_SIZE = 0x40000;

extern const SpuSection* g_spu_sections;   // the game's recompiled SPU code (set before ps3_boot; may be none)
extern unsigned g_spu_sections_n;

// The host's floating point as the SPU's while its code runs on this thread: denormals are zero, going in and coming out
struct SpuFpMode {
#if defined(__aarch64__)
    uint64_t was;
    SpuFpMode() { __asm__("mrs %0, fpcr" : "=r"(was)); if (!(was & (1u << 24))) { uint64_t v = was | 1u << 24; __asm__("msr fpcr, %0" : : "r"(v)); } }
    ~SpuFpMode() { if (!(was & (1u << 24))) __asm__("msr fpcr, %0" : : "r"(was)); }
#elif defined(__SSE2__)
    unsigned was = __builtin_ia32_stmxcsr();
    SpuFpMode() { __builtin_ia32_ldmxcsr(was | 0x8040); }
    ~SpuFpMode() { __builtin_ia32_ldmxcsr(was); }
#endif
};

struct SpuCore : SpuState {   // r, pc, ls (and what recompiled code needs) are in SpuState
    // MFC command parameters (channels 16-21)
    uint32_t mfc_lsa = 0, mfc_eah = 0, mfc_eal = 0, mfc_size = 0, mfc_tag = 0;
    uint32_t tag_mask = 0, tag_update = 0;
    uint32_t atomic_stat = 0;   // result of the last GETLLAR / PUTLLC / PUTLLUC
    bool reserved = false;
    uint32_t reserve_ea = 0;
    alignas(16) uint8_t reserve_data[128];
    uint32_t srr0 = 0, event_mask = 0, event_stat = 0, dec = 0, dec_start_us = 0;
    uint32_t list_stall = 0;
    // (ints, in SpuState: interrupts enabled (bie/bid, iret): a pending enabled event branches to LS 0)
    struct StalledList { uint32_t cmd = 0, lsa = 0, la = 0, next = 0, count = 0; bool active = false; };
    StalledList stalled[32];   // list DMAs halted on a stall-and-notify element, by tag, until MFC_WrListStallAck
    void run_list(uint32_t tag);
    uint32_t pending_events();   // event_stat after looking for new events (lost reservation)
    bool stopped = false;
    uint32_t stop_code = 0;
    uint64_t insns = 0;
    uint64_t got_bytes = 0;   // fetched from main memory by plain GETs (how the SPURS kernel tells work from a look for work)
    std::string name;

    // the host's side of channels and stop: return false to stop running
    std::function<bool(SpuCore&, uint32_t code)> on_stop;                  // stop / stopd: code
    std::function<bool(SpuCore&, uint32_t ch, uint32_t& v)> on_rdch;        // other channels (mailboxes, signals, events)
    std::function<bool(SpuCore&, uint32_t ch, uint32_t v)> on_wrch;
    std::function<uint32_t(SpuCore&, uint32_t ch)> on_rchcnt;

    // Recompiled code. A section runs where its bytes are in local store: at the address it was built for, or
    // (SPURS jobs are position-independent and go wherever there's room) anywhere else in steps of 16 bytes. places:
    // the sections thought to be in local store now and where, newest first; found when a transfer brings bytes from
    // where a section's are in the game's memory, or by looking at pc for a section built for there.
    struct Place { int sec = -1; uint32_t delta = 0, lo = 0, hi = 0; int8_t state = -1; };   // state: its code lines match (-1: not looked at since they changed)
    std::vector<Place> places;
    int rec_cur = -1;                 // the place pc was last in, if it matches
    bool rec_on = false;
    uint32_t pl_lo = 0, pl_hi = 0;    // the span the places are in
    uint32_t load_epoch = 1;          // counts transfers into local store
    uint32_t miss_epoch[SPU_LS_SIZE >> 8] = {};   // by 256 bytes of pc: no section was found for there, as of that count
    void note_load(uint32_t lsa, uint32_t ea, uint32_t size);   // bytes from main memory arrived
    int add_place(int sec, uint32_t delta, int8_t state);
    // where code came from: the last DMA transfers into local store, so code that runs a lot and isn't recompiled can
    // be named (main memory address, size, local store address) for the recompiler
    struct Get { uint32_t lsa = 0, ea = 0, size = 0; };
    Get gets[32];
    uint32_t ngets = 0, interp_run = 0;   // interp_run: instructions run with no recompiled code for them
    void learn_code(uint32_t at);
    uint32_t rec_run();               // runs recompiled code from pc if there is any: branches taken + 1, or 0 when there isn't
    int rec_find(uint32_t pc);
    bool code_matches(const SpuSection& s, uint32_t delta) const;
    // local store [a, a+n) was written by something other than recompiled code (DMA, the host, interpreted stores)
    void ls_written(uint32_t a, uint32_t n) {
        if (a < pl_hi && a + n > pl_lo) ls_written_slow(a, n);
    }
    void ls_written_slow(uint32_t a, uint32_t n);

    SpuCore();
    // run from pc until stopped, or until `max` instructions (0: no limit); returns false when stopped
    bool run(uint64_t max = 0);
    void mfc_cmd(uint32_t cmd);
    void ch_count(uint32_t ch, uint32_t& v);
    bool ch_read(uint32_t ch, uint32_t& v, bool may_wait);
    bool ch_write(uint32_t ch, uint32_t v);
    uint32_t ls32(uint32_t a) const { uint32_t v; memcpy(&v, ls + (a & (LS_SIZE - 4)), 4); return __builtin_bswap32(v); }
    void ls32w(uint32_t a, uint32_t v) { a &= LS_SIZE - 4; v = __builtin_bswap32(v); memcpy(ls + a, &v, 4); ls_written(a, 4); }
    void ldq(uint32_t a, PV& v) const { const uint8_t* p = ls + (a & (LS_SIZE - 16)); for (int i = 0; i < 16; ++i) v.u8[15 - i] = p[i]; }
    void stq(uint32_t a, const PV& v) { a &= LS_SIZE - 16; uint8_t* p = ls + a; for (int i = 0; i < 16; ++i) p[i] = v.u8[15 - i]; ls_written(a, 16); }
};

}  // namespace ps3
