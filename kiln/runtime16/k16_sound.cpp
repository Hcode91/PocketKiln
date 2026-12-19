// PocketKiln - PC-98 sound: the PC-9801-86 board. Its YM2608 (OPNA: FM, SSG, ADPCM-B) is ymfm's, at ports
// 188h-18Eh with its timers and interrupt; its PCM FIFO ("86 PCM", A466h-A46Eh) plays 8/16-bit samples at the board's
// rates. Everything is generated on the CPU thread up to the present moment, so timers, FIFO levels and interrupts
// follow the same clock the game sees; the host takes the mixed result from a ring buffer.
// (ADPCM-A, the YM2608's drum samples, needs Yamaha's internal ROM, which isn't included: drums are silent.)
// SPDX-License-Identifier: MIT
#include "k16_sound.h"

#include "../../third_party/ymfm/ymfm_opn.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace k16snd {
namespace {

constexpr uint32_t OPNA_CLOCK = 7987200;            // the 86 board's crystal
constexpr int OUT_RATE = 44100;                     // what the ring buffer holds (stereo, 16-bit)
constexpr uint32_t PCM86_RATES[8] = {44100, 33075, 22050, 16538, 11025, 8269, 5513, 4134};

std::mutex mu;

struct Opna : ymfm::ymfm_interface {
    ymfm::ym2608 chip{*this};
    double timer_due[2] = {-1, -1};                 // host microseconds, -1: stopped
    bool irq = false;
    std::vector<uint8_t> adpcm_ram = std::vector<uint8_t>(256 * 1024, 0);
    double now = 0;
    void ymfm_set_timer(uint32_t tnum, int32_t clocks) override {
        if (tnum < 2) timer_due[tnum] = clocks < 0 ? -1 : now + clocks * 1e6 / OPNA_CLOCK;
    }
    void ymfm_update_irq(bool asserted) override { irq = asserted; }
    void expire(uint32_t t) { m_engine->engine_timer_expired(t); }
    uint8_t ymfm_external_read(ymfm::access_class type, uint32_t a) override {
        if (type == ymfm::ACCESS_ADPCM_B) return adpcm_ram[a & (adpcm_ram.size() - 1)];
        return 0;   // ADPCM-A (the rhythm ROM): not included
    }
    void ymfm_external_write(ymfm::access_class type, uint32_t a, uint8_t d) override {
        if (type == ymfm::ACCESS_ADPCM_B) adpcm_ram[a & (adpcm_ram.size() - 1)] = d;
    }
};
Opna* opna = nullptr;
uint32_t chip_rate = 0;                             // the samples ymfm makes per second
double chip_phase = 0;                              // chip samples owed, fractional
uint8_t a460 = 0;                                   // the board's control (bit 0: OPNA on)

// 86 PCM
struct Pcm86 {
    std::deque<uint8_t> fifo;                       // (32 KB on the board)
    uint8_t ctrl = 0;                               // A468: 80 play, 20 irq enable, 10 irq flag, 08 reset, 07 rate
    uint8_t dac = 0x32;                             // A46A: 40 8-bit, 20 left, 10 right
    uint32_t irq_level = 0x7FFC;                    // interrupt when the FIFO drops to this
    bool irq = false;
    uint8_t vol = 0;
    double phase = 0;                               // board samples owed
    int16_t l = 0, r = 0;                           // the last sample played
} pcm;

double last_us = -1;
// KILN_TRACE_SND: once a second, what the board did
struct Stats { uint32_t fm_writes = 0, fm_hi_writes = 0, pcm_bytes = 0, timer_fires = 0, irqs = 0; double next = 0; uint8_t last_regs[4]; } stats;
const bool trace_snd = getenv("KILN_TRACE_SND") != nullptr;
std::vector<int16_t> ring;                          // stereo frames at OUT_RATE
size_t ring_r = 0, ring_w = 0;
double out_phase = 0;
double acc_l = 0, acc_r = 0; int acc_n = 0;

void ring_push(int16_t l, int16_t r) {
    if (ring.empty()) ring.assign(OUT_RATE * 2 * 2, 0);    // 2 s
    ring[ring_w] = l; ring[ring_w + 1] = r;
    ring_w = (ring_w + 2) % ring.size();
    if (ring_w == ring_r) ring_r = (ring_r + 2) % ring.size();   // full: drop the oldest
}

bool pcm_playing() { return (pcm.ctrl & 0x80) != 0; }
uint32_t pcm_frame_bytes() {
    int ch = ((pcm.dac & 0x20) ? 1 : 0) + ((pcm.dac & 0x10) ? 1 : 0);
    if (!ch) ch = 1;
    return (uint32_t)ch * ((pcm.dac & 0x40) ? 1 : 2);
}
void pcm_take_sample() {
    uint32_t n = pcm_frame_bytes();
    if (pcm.fifo.size() < n) return;   // underrun: hold the last sample
    auto rd = [&]() -> int16_t {
        if (pcm.dac & 0x40) { int8_t b = (int8_t)pcm.fifo.front(); pcm.fifo.pop_front(); return (int16_t)(b << 8); }
        uint8_t hi = pcm.fifo.front(); pcm.fifo.pop_front();   // 16-bit samples: big-endian
        uint8_t lo = pcm.fifo.front(); pcm.fifo.pop_front();
        return (int16_t)(hi << 8 | lo);
    };
    bool L = pcm.dac & 0x20, R = pcm.dac & 0x10;
    if (L && R) { pcm.l = rd(); pcm.r = rd(); }
    else if (L) { pcm.l = rd(); pcm.r = pcm.l; }
    else { pcm.r = rd(); pcm.l = pcm.r; }
    if ((pcm.ctrl & 0x20) && pcm.fifo.size() <= pcm.irq_level) pcm.irq = true;
}

// makes sound up to host time t (microseconds)
void run_to(double t) {
    if (last_us < 0) { last_us = t; return; }
    double dt = (t - last_us) / 1e6;
    if (dt <= 0) return;
    if (dt > 0.25) dt = 0.25;   // a long pause (the game stopped): don't catch up for seconds
    last_us = t;
    ymfm::ym2608::output_data o;
    double frames = dt * OUT_RATE;
    double chip_per_out = (double)chip_rate / OUT_RATE;
    double pcm_rate = PCM86_RATES[pcm.ctrl & 7];
    double pcm_per_out = pcm_rate / OUT_RATE;
    out_phase += frames;
    while (out_phase >= 1.0) {
        out_phase -= 1.0;
        // the chip's samples for this output frame, averaged
        chip_phase += chip_per_out;
        double sl = 0, sr = 0;
        int k = 0;
        while (chip_phase >= 1.0) {
            chip_phase -= 1.0;
            opna->chip.generate(&o);
            sl += o.data[0] + o.data[2] * 0.5;   // FM left + SSG
            sr += o.data[1] + o.data[2] * 0.5;
            ++k;
        }
        if (k) { sl /= k; sr /= k; }
        if (pcm_playing()) {
            pcm.phase += pcm_per_out;
            while (pcm.phase >= 1.0) { pcm.phase -= 1.0; pcm_take_sample(); }
        }
        double v = (15 - (pcm.vol & 15)) / 15.0;   // A466 write: attenuation
        sl += pcm.l * v * 0.7; sr += pcm.r * v * 0.7;
        auto clip = [](double x) { return (int16_t)std::clamp(x, -32768.0, 32767.0); };
        ring_push(clip(sl), clip(sr));
    }
}

}  // namespace

void reset() {
    std::lock_guard<std::mutex> l(mu);
    delete opna;
    opna = new Opna;
    opna->chip.set_fidelity(ymfm::OPN_FIDELITY_MIN);
    opna->chip.reset();
    chip_rate = opna->chip.sample_rate(OPNA_CLOCK);
    pcm = Pcm86{};
    last_us = -1;
    ring.clear(); ring_r = ring_w = 0;
}

bool io_in(uint32_t port, double now_us, uint32_t& v) {
    std::lock_guard<std::mutex> l(mu);
    if (!opna) return false;
    run_to(now_us);
    opna->now = now_us;
    switch (port) {
    case 0x188: v = opna->chip.read(0); return true;    // status
    case 0x18A: v = opna->chip.read(1); return true;    // data (SSG registers, FFh: the chip's id)
    case 0x18C: v = opna->chip.read(2); return true;    // status: ADPCM
    case 0x18E: v = opna->chip.read(3); return true;
    case 0xA460: v = 0x40 | (a460 & 3); return true;    // 86 board, at 188h
    case 0xA466: {   // PCM status: 80 FIFO full, 40 empty
        uint32_t s = 0;
        if (pcm.fifo.size() >= 0x8000) s |= 0x80;
        else if (pcm.fifo.empty()) s |= 0x40;
        v = s;
        return true;
    }
    case 0xA468: v = (pcm.ctrl & ~0x10) | (pcm.irq ? 0x10 : 0); return true;
    case 0xA46A: v = pcm.dac; return true;
    case 0xA46C: v = 0; return true;
    case 0xA46E: v = 0; return true;
    default: return false;
    }
}

bool io_out(uint32_t port, uint32_t val, double now_us) {
    std::lock_guard<std::mutex> l(mu);
    if (!opna) return false;
    uint8_t b = (uint8_t)val;
    run_to(now_us);
    opna->now = now_us;
    switch (port) {
    case 0x188: opna->chip.write(0, b); return true;
    case 0x18A: opna->chip.write(1, b); ++stats.fm_writes; return true;
    case 0x18C: opna->chip.write(2, b); return true;
    case 0x18E: opna->chip.write(3, b); ++stats.fm_hi_writes; return true;
    case 0xA460: a460 = b; return true;
    case 0xA466: pcm.vol = b; return true;
    case 0xA468:
        if (b & 0x08) pcm.fifo.clear();
        if (!(b & 0x10)) pcm.irq = false;   // writing 0 to the flag clears it
        pcm.ctrl = b & ~0x10;
        return true;
    case 0xA46A:
        if (pcm.ctrl & 0x20) pcm.irq_level = b == 0xFF ? 0x7FFC : (uint32_t)(b + 1) << 7;   // (with irq enable: the level)
        else pcm.dac = b;
        return true;
    case 0xA46C: if (pcm.fifo.size() < 0x8000) pcm.fifo.push_back(b); ++stats.pcm_bytes; return true;
    case 0xA46E: return true;
    default: return false;
    }
}

bool update(double now_us) {
    std::lock_guard<std::mutex> l(mu);
    if (!opna) return false;
    run_to(now_us);
    opna->now = now_us;
    for (int t = 0; t < 2; ++t)
        if (opna->timer_due[t] >= 0 && now_us >= opna->timer_due[t]) {
            opna->timer_due[t] = -1;
            opna->expire((uint32_t)t);   // (sets the next one through ymfm_set_timer)
            ++stats.timer_fires;
        }
    if (opna->irq || pcm.irq) ++stats.irqs;
    if (trace_snd && now_us >= stats.next) {
        if (stats.next > 0)
            fprintf(stderr, "[snd] FM writes %u+%u, timer fires %u, irq checks %u, PCM %u bytes (fifo %zu, ctrl %02X dac %02X), timers %s/%s, irq %d/%d\n",
                    stats.fm_writes, stats.fm_hi_writes, stats.timer_fires, stats.irqs, stats.pcm_bytes, pcm.fifo.size(), pcm.ctrl, pcm.dac,
                    opna->timer_due[0] >= 0 ? "A" : "-", opna->timer_due[1] >= 0 ? "B" : "-", opna->irq, pcm.irq);
        stats = Stats{};
        stats.next = now_us + 1e6;
    }
    return opna->irq || pcm.irq;
}

int take(int16_t* out, int frames) {
    std::lock_guard<std::mutex> l(mu);
    int n = 0;
    while (n < frames && ring_r != ring_w) {
        out[2 * n] = ring[ring_r]; out[2 * n + 1] = ring[ring_r + 1];
        ring_r = (ring_r + 2) % ring.size();
        ++n;
    }
    return n;
}

int rate() { return OUT_RATE; }

}  // namespace k16snd
