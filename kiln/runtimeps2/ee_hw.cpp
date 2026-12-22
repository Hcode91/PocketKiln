// PocketKiln PS2 runtime - the EE's hardware registers: timers, the DMA controller (transfers are done at once,
// when started), the interrupt controller, the VU memories and the GS's privileged registers.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <algorithm>
#include <cstring>

namespace ps2 {

uint32_t g_intc_stat = 0, g_intc_mask = 0;
uint32_t g_dmac_stat = 0;

namespace {

struct DmaCh { uint32_t chcr = 0, madr = 0, qwc = 0, tadr = 0, asr0 = 0, asr1 = 0, sadr = 0; };
DmaCh g_dma[10];
bool g_ipu4_chain = false, g_ipu4_end = false;   // channel 4 (to the IPU): chain mode, its last tag read
uint32_t g_dctrl = 1, g_dpcr = 0, g_dsqwc = 0, g_drbsr = 0, g_drbor = 0, g_dstadr = 0, g_denable = 0x1201;
// timer 3's compare interrupt starts on: the kernel uses it for alarms (so the game's library doesn't add its
// own alarm code to the kernel; SetAlarm is done here)
uint32_t g_timer_mode[4] = {0, 0, 0, 0x100}, g_timer_comp[4], g_timer_hold[4];
// a timer's count: count0 + the ticks since bus0; prev: the unwrapped count when interrupts were last looked at
uint64_t g_t_count0[4], g_t_bus0[4], g_t_prev[4];
uint32_t g_vif_regs[2][0x80];
uint32_t g_gif_regs[0x40];

// the DMA channel for a register block
int dma_index(uint32_t a) {
    switch (a & 0xFFFFFC00) {
    case 0x10008000: return 0;
    case 0x10009000: return 1;
    case 0x1000A000: return 2;
    case 0x1000B000: return 3;
    case 0x1000B400: return 4;
    case 0x1000C000: return 5;
    case 0x1000C400: return 6;
    case 0x1000C800: return 7;
    case 0x1000D000: return 8;
    case 0x1000D400: return 9;
    }
    return -1;
}

uint8_t* dma_mem(uint32_t addr, bool spr) {
    if (spr || (addr & 0x80000000u)) return EE_SPR + (addr & 0x3FF0);
    return EE_RAM + (addr & 0x1FFFFF0);
}

uint64_t bus_now() { return cycles() / 2; }   // the bus clock: 147.456 MHz

// ticks counted since the timer was last set (not wrapped)
uint64_t timer_ticks(int t) {
    uint32_t mode = g_timer_mode[t];
    if (!(mode & 0x80)) return g_t_count0[t];
    static const uint64_t div[4] = {1, 16, 256, 9437};   // bus clock, /16, /256, PAL h-blanks
    return g_t_count0[t] + (bus_now() - g_t_bus0[t]) / div[mode & 3];
}

uint32_t timer_period(int t) {   // ZRET: the count goes back to 0 after COMP
    return (g_timer_mode[t] & 0x40) && g_timer_comp[t] ? (g_timer_comp[t] & 0xFFFF) + 1 : 0x10000;
}

uint32_t timer_count(int t) { return (uint32_t)(timer_ticks(t) % timer_period(t)); }

// restarts counting from the count it shows now (when its settings change)
void timer_rebase(int t, uint32_t count) {
    g_t_count0[t] = count;
    g_t_bus0[t] = bus_now();
    g_t_prev[t] = count;
}

void run_chain(int ch, const std::function<void(const uint8_t*, size_t)>& sink, bool tte) {
    // TTE: the tag's upper half goes to the VIF too (as two words of commands)
    DmaCh& d = g_dma[ch];
    uint32_t stack[2] = {0, 0};
    int sp = 0;
    for (int guard = 0; guard < 1 << 20; ++guard) {
        uint32_t tadr = d.tadr;
        const uint8_t* tp = dma_mem(tadr, false);
        uint64_t tag;
        std::memcpy(&tag, tp, 8);
        uint32_t qwc = tag & 0xFFFF, id = (tag >> 28) & 7, addr = (uint32_t)(tag >> 32) & 0x7FFFFFF0, irq = (tag >> 31) & 1;
        bool spr = (tag >> 63) & 1;
        if (tte) { if (ch == 1) mt_vif1_words((const uint32_t*)(tp + 8), 2); else vif_words(ch, (const uint32_t*)(tp + 8), 2); }
        bool end = false;
        uint32_t data = 0;
        switch (id) {
        case 0: data = addr; d.tadr += 16; end = true; break;                  // refe
        case 1: data = tadr + 16; d.tadr = data + qwc * 16; break;               // cnt
        case 2: data = tadr + 16; d.tadr = addr; break;                          // next
        case 3: case 4: data = addr; d.tadr += 16; break;                        // ref / refs
        case 5: data = tadr + 16; if (sp < 2) stack[sp++] = data + qwc * 16; d.tadr = addr; break;   // call
        case 6: data = tadr + 16; if (sp > 0) d.tadr = stack[--sp]; else end = true; break;          // ret
        case 7: data = tadr + 16; end = true; break;                                                  // end
        }
        if (qwc) sink(dma_mem(data, spr && (id == 0 || id == 3 || id == 4)), qwc);
        if (end || (irq && (d.chcr & 0x80))) break;
    }
}

void dma_start(int ch) {
    DmaCh& d = g_dma[ch];
    bool chain = ((d.chcr >> 2) & 3) == 1;
    bool tte = (d.chcr >> 6) & 1;
    if (g_trace >= 2) log("DMA %d: chcr %08X madr %08X qwc %X tadr %08X", ch, d.chcr, d.madr, d.qwc, d.tadr);
    auto normal = [&](const std::function<void(const uint8_t*, size_t)>& sink) {
        if (d.qwc) sink(dma_mem(d.madr, (d.madr & 0x80000000u) != 0), d.qwc);
        d.madr += d.qwc * 16;
        d.qwc = 0;
    };
    switch (ch) {
    case 1:
        if (!(d.chcr & 1)) {   // VIF1 to memory: what the GS sends back (a local -> host transfer)
            mt_sync();
            if (d.qwc) gs_readback(dma_mem(d.madr, (d.madr & 0x80000000u) != 0), d.qwc * 16);
            d.madr += d.qwc * 16;
            d.qwc = 0;
            break;
        }
        [[fallthrough]];
    case 0: {
        auto sink = [ch](const uint8_t* p, size_t n) { if (ch == 1) mt_vif1(p, n); else vif_transfer(0, p, n); };
        if (chain) {
            if (d.qwc) normal(sink);
            run_chain(ch, sink, tte && ch <= 1);
        } else {
            normal(sink);
        }
        break;
    }
    case 2: {
        auto sink = [](const uint8_t* p, size_t n) { mt_gif(p, n); };
        if (chain) {
            if (d.qwc) normal(sink);
            run_chain(ch, sink, false);
        } else {
            normal(sink);
        }
        break;
    }
    case 8: {   // from scratchpad: SADR -> MADR
        if (d.qwc) std::memmove(dma_mem(d.madr, false), EE_SPR + (d.sadr & 0x3FF0), d.qwc * 16);
        d.madr += d.qwc * 16;
        d.sadr += d.qwc * 16;
        d.qwc = 0;
        break;
    }
    case 9: {   // to scratchpad
        auto sink = [&d](const uint8_t* p, size_t n) {
            for (size_t i = 0; i < n; ++i) {
                std::memcpy(EE_SPR + (d.sadr & 0x3FF0), p + i * 16, 16);
                d.sadr += 16;
            }
        };
        if (chain) {
            if (d.qwc) normal(sink);
            run_chain(ch, sink, false);
        } else {
            normal(sink);
        }
        break;
    }
    case 3: case 4:   // from / to the IPU: they run as it takes and gives data, and finish then
        if (ch == 4) g_ipu4_chain = chain, g_ipu4_end = false;
        ipu_dma_kick();
        return;
    default:
        log("DMA channel %d started: not done yet", ch);
        d.qwc = 0;
        break;
    }
    if (ch == 1 || ch == 2) mt_sent();
    d.chcr &= ~0x100u;
    raise_dmac(ch);
}

void dma_finish(int ch) {
    g_dma[ch].chcr &= ~0x100u;
    raise_dmac(ch);
}

} // namespace

// channel 4 (to the IPU): one quadword as the IPU asks for it; normal or chain mode
bool dma_ipu_pull(uint8_t* qw) {
    DmaCh& d = g_dma[4];
    if (!(d.chcr & 0x100)) return false;
    while (d.qwc == 0) {
        if (!g_ipu4_chain || g_ipu4_end) { dma_finish(4); return false; }
        uint64_t tag;
        std::memcpy(&tag, dma_mem(d.tadr, false), 8);
        uint32_t qwc = tag & 0xFFFF, id = (tag >> 28) & 7, addr = (uint32_t)(tag >> 32) & 0x7FFFFFF0;
        d.chcr = (d.chcr & 0xFFFF) | (uint32_t)(tag & 0xFFFF0000u);
        switch (id) {
        case 0: d.madr = addr; d.tadr += 16; g_ipu4_end = true; break;          // refe
        case 1: d.madr = d.tadr + 16; d.tadr = d.madr + qwc * 16; break;        // cnt
        case 2: d.madr = d.tadr + 16; d.tadr = addr; break;                      // next
        case 3: case 4: d.madr = addr; d.tadr += 16; break;                      // ref
        default: d.madr = d.tadr + 16; g_ipu4_end = true; break;                 // end (and call/ret, not used here)
        }
        d.qwc = qwc;
        if (((tag >> 31) & 1) && (d.chcr & 0x80)) g_ipu4_end = true;
    }
    std::memcpy(qw, dma_mem(d.madr, (d.madr & 0x80000000u) != 0), 16);
    d.madr += 16;
    d.qwc--;
    if (d.qwc == 0 && (!g_ipu4_chain || g_ipu4_end)) dma_finish(4);
    return true;
}

// channel 3 (from the IPU): one quadword into memory while it runs
bool dma_ipu_push(const uint8_t* qw) {
    DmaCh& d = g_dma[3];
    if (!(d.chcr & 0x100) || d.qwc == 0) return false;
    std::memcpy(dma_mem(d.madr, (d.madr & 0x80000000u) != 0), qw, 16);
    d.madr += 16;
    if (--d.qwc == 0) dma_finish(3);
    return true;
}

void hw_vsync(bool start) { hw_vsync_gs(start); }

// the timers' compare and overflow interrupts since they were last looked at (INTC 9-12)
void timers_poll() {
    for (int t = 0; t < 4; ++t) {
        uint32_t mode = g_timer_mode[t];
        if (!(mode & 0x80) || !(mode & 0x300)) continue;
        uint64_t now = timer_ticks(t), prev = g_t_prev[t];
        if (now <= prev) continue;
        g_t_prev[t] = now;
        uint64_t per = timer_period(t), comp = g_timer_comp[t] & 0xFFFF;
        bool hit = false;
        if (mode & 0x100) {   // CMPE: the count reached COMP
            uint64_t k = (prev / per) * per + comp;
            if (k <= prev) k += per;
            if (k <= now) { g_timer_mode[t] |= 0x400; hit = true; }
        }
        if ((mode & 0x200) && per == 0x10000 && (now >> 16) != (prev >> 16)) { g_timer_mode[t] |= 0x800; hit = true; }   // OVFE
        if (hit) raise_intc(9 + t);
    }
}

uint32_t hw_read(uint32_t a, int size) {
    if (a >= 0x12000000 && a < 0x12002000) return (uint32_t)(mt_read_priv(a & ~7u) >> ((a & 4) * 8));
    if (a >= 0x11000000 && a < 0x11010000) {
        if (a >= 0x11008000) mt_sync();   // VU1's
        uint8_t* p = a < 0x11004000 ? VU_CODE[0] + (a & 0xFFF) : a < 0x11008000 ? VU_MEM[0] + (a & 0xFFF) : a < 0x1100C000 ? VU_CODE[1] + (a & 0x3FFF) : VU_MEM[1] + (a & 0x3FFF);
        uint32_t v = 0;
        std::memcpy(&v, p, size);
        return v;
    }
    if (a >= 0x10002000 && a < 0x10002040) return (uint32_t)(ipu_read(a & ~7u) >> ((a & 4) * 8));
    if (a < 0x10002000) {
        int t = (a >> 11) & 3;
        switch (a & 0x7F0) {
        case 0x00: return timer_count(t);
        case 0x10: return g_timer_mode[t];
        case 0x20: return g_timer_comp[t];
        case 0x30: return g_timer_hold[t];
        }
        return 0;
    }
    int ch = dma_index(a);
    if (ch >= 0) {
        DmaCh& d = g_dma[ch];
        switch (a & 0xF0) {
        case 0x00: return d.chcr;
        case 0x10: return d.madr;
        case 0x20: return d.qwc;
        case 0x30: return d.tadr;
        case 0x40: return d.asr0;
        case 0x50: return d.asr1;
        case 0x80: return d.sadr;
        }
        return 0;
    }
    switch (a) {
    case 0x1000E000: return g_dctrl;
    case 0x1000E010: return g_dmac_stat;
    case 0x1000E020: return g_dpcr;
    case 0x1000E030: return g_dsqwc;
    case 0x1000E040: return g_drbsr;
    case 0x1000E050: return g_drbor;
    case 0x1000E060: return g_dstadr;
    case 0x1000F000: if (g_gs_irq.exchange(false)) raise_intc(0); return g_intc_stat;
    case 0x1000F010: return g_intc_mask;
    case 0x1000F520: return g_denable;
    case 0x1000F200: return sif_get_reg(1);
    case 0x1000F210: return sif_get_reg(2);
    case 0x1000F220: return sif_get_reg(3);
    case 0x1000F230: return sif_get_reg(4);
    case 0x1000F240: return 0x60000000;   // SBUS_F240
    case 0x10003020: return 0;            // GIF_STAT: idle
    case 0x10003800: return 0;            // VIF0_STAT: idle
    case 0x10003C00: {                    // VIF1_STAT: idle; reading back from the GS (FDR), the quadwords that have arrived (FQC)
        if (!(g_vif_regs[1][0] & 0x800000)) return 0;
        mt_sync();
        return 0x800000u | (uint32_t)std::min<size_t>(gs_readback_left(), 16) << 24;
    }
    case 0x1000F130: return 0;
    case 0x1000F430: case 0x1000F440: return 0;
    }
    if ((a & 0xFFFFF000) == 0x10003000) {
        if (a >= 0x10003800) return g_vif_regs[(a >> 10) & 1][(a & 0x3FF) >> 4];
        return g_gif_regs[(a & 0xFF) >> 4];
    }
    if (g_trace >= 2) log("hardware read %08X (%d)", a, size);
    return 0;
}

void hw_write(uint32_t a, uint64_t v64, int size) {
    uint32_t v = (uint32_t)v64;
    if (a >= 0x12000000 && a < 0x12002000) {
        if (size == 8) mt_write_priv(a, v64);
        else {
            uint64_t old = mt_read_priv(a & ~7u);
            int sh = (a & 4) * 8;
            mt_write_priv(a & ~7u, (old & ~(0xFFFFFFFFull << sh)) | ((uint64_t)v << sh));
        }
        return;
    }
    if (a >= 0x11000000 && a < 0x11010000) {
        if (a >= 0x11008000) mt_sync();   // VU1's
        uint8_t* p = a < 0x11004000 ? VU_CODE[0] + (a & 0xFFF) : a < 0x11008000 ? VU_MEM[0] + (a & 0xFFF) : a < 0x1100C000 ? VU_CODE[1] + (a & 0x3FFF) : VU_MEM[1] + (a & 0x3FFF);
        if (a < 0x11004000 || (a >= 0x11008000 && a < 0x1100C000)) vu_code_changed(a >= 0x11008000);
        std::memcpy(p, &v64, size);
        return;
    }
    if (a >= 0x10002000 && a < 0x10002040) { if (!(a & 4)) ipu_write(a, v); return; }
    if (a < 0x10002000) {
        int t = (a >> 11) & 3;
        switch (a & 0x7F0) {
        case 0x00: timer_rebase(t, v & 0xFFFF); break;
        case 0x10: {
            uint32_t now = timer_count(t);
            // the flags (EQUF, OVFF) clear when 1 is written to them
            g_timer_mode[t] = (v & 0x3FF) | (g_timer_mode[t] & 0xC00 & ~(v & 0xC00));
            timer_rebase(t, now);
            break;
        }
        case 0x20: { uint32_t now = timer_count(t); g_timer_comp[t] = v & 0xFFFF; timer_rebase(t, now); break; }
        case 0x30: g_timer_hold[t] = v; break;
        }
        return;
    }
    int ch = dma_index(a);
    if (ch >= 0) {
        DmaCh& d = g_dma[ch];
        switch (a & 0xF0) {
        case 0x00:
            d.chcr = v;
            if (v & 0x100) dma_start(ch);   // (D_CTRL.DMAE is on from the BIOS)
            break;
        case 0x10: d.madr = v; break;
        case 0x20: d.qwc = v & 0xFFFF; break;
        case 0x30: d.tadr = v; break;
        case 0x40: d.asr0 = v; break;
        case 0x50: d.asr1 = v; break;
        case 0x80: d.sadr = v; break;
        }
        return;
    }
    switch (a) {
    case 0x1000E000: g_dctrl = v; return;
    case 0x1000E010: g_pend_dmac &= ~(v & 0x3FF); g_dmac_stat = (g_dmac_stat & ~(v & 0xFFFF)) ^ (v & 0xFFFF0000u); return;
    case 0x1000E020: g_dpcr = v; return;
    case 0x1000E030: g_dsqwc = v; return;
    case 0x1000E040: g_drbsr = v; return;
    case 0x1000E050: g_drbor = v; return;
    case 0x1000E060: g_dstadr = v; return;
    case 0x1000F000: g_intc_stat &= ~v; g_pend_intc &= ~v; return;
    case 0x1000F010: g_intc_mask ^= v; return;
    case 0x1000F590: g_denable = v; return;
    case 0x1000F200: sif_set_reg(1, v); return;
    case 0x1000F210: sif_set_reg(2, v); return;
    case 0x1000F220: sif_set_reg(3, v); return;
    case 0x1000F230: sif_set_reg(4, v); return;
    }
    if ((a & 0xFFFFF000) == 0x10003000) {
        if (a >= 0x10003800) {
            int u = (a >> 10) & 1;
            g_vif_regs[u][(a & 0x3FF) >> 4] = v;
            if ((a & 0x3FF) == 0x10 && (v & 1)) std::memset(g_vif_regs[u], 0, sizeof g_vif_regs[u]);   // FBRST reset
        } else {
            g_gif_regs[(a & 0xFF) >> 4] = v;
        }
        return;
    }
    if (g_trace >= 2) log("hardware write %08X = %08X (%d)", a, v, size);
}

void hw_write128(uint32_t a, const EeR* v) {
    if (a == 0x10007010) { ipu_fifo_write((const uint8_t*)v); return; }
    if (a == 0x10006000) { mt_gif((const uint8_t*)v, 1); mt_sent(); return; }
    if (a == 0x10005000) { mt_vif1((const uint8_t*)v, 1); mt_sent(); return; }
    if (a == 0x10004000) { vif_transfer(0, (const uint8_t*)v, 1); return; }
    if (a >= 0x11000000 && a < 0x11010000) {
        for (int i = 0; i < 4; ++i) hw_write(a + 4 * i, v->w[i], 4);
        return;
    }
    if (g_trace >= 2) log("hardware write128 %08X", a);
}

void hw_read128(uint32_t a, EeR* v) {
    if (a == 0x10007000) { ipu_fifo_read((uint8_t*)v); return; }
    if (a == 0x10005000) { mt_sync(); gs_readback((uint8_t*)v, 16); return; }   // VIF1's FIFO, from the GS
    for (int i = 0; i < 4; ++i) v->w[i] = hw_read(a + 4 * i, 4);
}

} // namespace ps2
