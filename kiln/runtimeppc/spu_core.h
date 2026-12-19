// PocketKiln PS3 runtime - an SPU: 256 KB local store, 128 vector registers, the MFC (DMA to and from main
// memory, atomic reservations, tag groups) and the channel interface. Runs code with an interpreter; recompiled
// code (later) uses the same state.
// SPDX-License-Identifier: MIT
#pragma once
#include "ppu_rt.h"
#include <cstdint>
#include <functional>
#include <string>

namespace ps3 {

constexpr uint32_t LS_SIZE = 0x40000;

struct SpuCore {
    PV r[128];
    uint32_t pc = 0;
    alignas(16) uint8_t ls[LS_SIZE];
    // MFC command parameters (channels 16-21)
    uint32_t mfc_lsa = 0, mfc_eah = 0, mfc_eal = 0, mfc_size = 0, mfc_tag = 0;
    uint32_t tag_mask = 0, tag_update = 0;
    uint32_t atomic_stat = 0;   // result of the last GETLLAR / PUTLLC / PUTLLUC
    bool reserved = false;
    uint32_t reserve_ea = 0;
    alignas(16) uint8_t reserve_data[128];
    uint32_t srr0 = 0, event_mask = 0, event_stat = 0, dec = 0, dec_start_us = 0;
    uint32_t list_stall = 0;
    bool ints = false;   // interrupts enabled (bie/bid, iret): a pending enabled event branches to LS 0
    struct StalledList { uint32_t cmd = 0, lsa = 0, la = 0, next = 0, count = 0; bool active = false; };
    StalledList stalled[32];   // list DMAs halted on a stall-and-notify element, by tag, until MFC_WrListStallAck
    void run_list(uint32_t tag);
    uint32_t pending_events();   // event_stat after looking for new events (lost reservation)
    bool stopped = false;
    uint32_t stop_code = 0;
    uint64_t insns = 0;
    std::string name;

    // the host's side of channels and stop: return false to stop running
    std::function<bool(SpuCore&, uint32_t code)> on_stop;                  // stop / stopd: code
    std::function<bool(SpuCore&, uint32_t ch, uint32_t& v)> on_rdch;        // other channels (mailboxes, signals, events)
    std::function<bool(SpuCore&, uint32_t ch, uint32_t v)> on_wrch;
    std::function<uint32_t(SpuCore&, uint32_t ch)> on_rchcnt;

    SpuCore();
    // run from pc until stopped, or until `max` instructions (0: no limit); returns false when stopped
    bool run(uint64_t max = 0);
    void mfc_cmd(uint32_t cmd);
    uint32_t ls32(uint32_t a) const { uint32_t v; memcpy(&v, ls + (a & (LS_SIZE - 4)), 4); return __builtin_bswap32(v); }
    void ls32w(uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(ls + (a & (LS_SIZE - 4)), &v, 4); }
    void ldq(uint32_t a, PV& v) const { const uint8_t* p = ls + (a & (LS_SIZE - 16)); for (int i = 0; i < 16; ++i) v.u8[15 - i] = p[i]; }
    void stq(uint32_t a, const PV& v) { uint8_t* p = ls + (a & (LS_SIZE - 16)); for (int i = 0; i < 16; ++i) p[i] = v.u8[15 - i]; }
};

}  // namespace ps3
