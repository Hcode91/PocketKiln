// PocketKiln PS2 runtime - what the runtime's parts share (not seen by generated code).
// SPDX-License-Identifier: MIT
#pragma once
#include "ee_rt.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace ps2 {

void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
extern int g_trace;
extern int g_eie;     // interrupts enabled (Status.EIE: EI / DI)   // KILN_PS2_TRACE: 1 syscalls, 2 + hardware, 3 + every call through the table

// starts the game (returns when it ends, with what went wrong if anything)
std::string boot(const std::string& elf_path, const std::string& disc, const EeTableEntry* table, unsigned n, const EeOverlay* const* overlays);

// ---- code ----
void register_table(const EeTableEntry* t, unsigned n);   // the game's table (sorted)
void register_overlay(const EeOverlay* o);                 // code the game loads at run time
EeFunc lookup(uint32_t addr);
void run_at(Ee* c, uint32_t pc);                           // until it returns to EXIT_MAGIC
constexpr uint32_t EXIT_MAGIC = 0x0000FFF0u;

// ---- memory ----
inline uint8_t* ram(uint32_t a) { return EE_RAM + (a & 0x1FFFFFF); }
inline uint32_t r32(uint32_t a) { uint32_t v; std::memcpy(&v, ram(a), 4); return v; }
inline void w32(uint32_t a, uint32_t v) { std::memcpy(ram(a), &v, 4); }
std::string cstr(uint32_t a, size_t max = 256);

// ---- kernel ----
void kernel_init(uint32_t entry, uint32_t gp, const std::string& argv0);
void kernel_run();                 // runs the main thread to the end of the game
void syscall(Ee* c, int n);
int current_thread();
void raise_intc(int line);         // an interrupt request (INTC line)
void raise_dmac(int ch);           // a DMA channel finished
void tick(Ee* c);
uint64_t cycles();                 // EE cycles (294.912 MHz) since boot
void wait_events();                // idle: deliver interrupts until something wakes
void request_reschedule();

// ---- hardware ----
uint32_t hw_read(uint32_t a, int size);
void hw_write(uint32_t a, uint64_t v, int size);
void hw_write128(uint32_t a, const EeR* v);
void hw_read128(uint32_t a, EeR* v);
void hw_vsync(bool start);
void timers_poll();         // the GS's CSR on a vertical blank
extern uint32_t g_intc_stat, g_intc_mask;
extern uint32_t g_pend_intc, g_pend_dmac;   // raised, their handlers not run yet
extern uint32_t g_dmac_stat;       // D_STAT: low 16 bits channel interrupts, high 16 masks

// ---- GS (gs.cpp) ----
void gs_write_priv(uint32_t a, uint64_t v);
uint64_t gs_read_priv(uint32_t a);
void gif_transfer(const uint8_t* qw, size_t nqw, int path);
size_t gs_readback(uint8_t* dst, size_t n);
size_t gs_readback_left();         // quadwords of it not read yet (the GS sends them eight at a time)
// ---- the same, and VU1, from the game's side: done on a thread of their own (gs_mt.cpp) ----
void mt_vif1(const uint8_t* qw, size_t nqw);
void mt_vif1_words(const uint32_t* w, size_t n);
void mt_gif(const uint8_t* qw, size_t nqw);          // PATH3
void mt_sent();                    // a transfer's end: that thread can start on it
void mt_sync();                    // waits until all of it has been done
void mt_present();
void mt_write_priv(uint32_t a, uint64_t v);
uint64_t mt_read_priv(uint32_t a);
extern std::atomic<bool> g_gs_irq;        // a GS interrupt (SIGNAL, FINISH) to deliver
extern std::atomic<uint64_t> g_us_wait, g_n_sync;   // for the speed line: time the game waited for that thread, and waits for its results
// ---- memory cards (mcserv.cpp) ----
extern std::string g_save_dir;   // where card 1's folder (mc0) is kept
void mc_rpc(uint32_t fn, const uint8_t* in, uint32_t in_size, std::vector<uint8_t>& out);
// ---- IPU (ipu.cpp) ----
uint64_t ipu_read(uint32_t a);
void ipu_write(uint32_t a, uint32_t v);
void ipu_fifo_write(const uint8_t* qw);
void ipu_fifo_read(uint8_t* qw);
void ipu_dma_kick();   // local -> host pixels into memory
void gs_record(const char* path);   // development: what's sent to the GS from now on, to a file (null: stop)
void gs_record_vif1(const void* p, size_t n);   // null: it's been dealt with
void vu1_state(std::vector<uint8_t>& b, bool save);
bool gs_replay(const char* path, int limit);
void gs_finish();                  // waits for the GPU renderer to be done
void gs_present();                 // at each vertical blank: show the display buffer
// OpenGL ES from the host, for the GPU renderer: called on its thread. begin: makes the window current and gives its
// size (false: no window now); end: shows it.
struct GsGl {
    bool (*init)();
    bool (*begin)(int* w, int* h);
    void (*end)();
};
struct GsHost {
    std::function<void(const uint32_t* rgba, int w, int h)> frame;   // a finished frame (RGBA8); with [gl], optional
    const GsGl* gl = nullptr;                                        // the GPU renderer draws if it's set
};
extern GsHost g_gs_host;
bool gs_use_gpu();   // starts the GPU renderer; false if it can't draw here (software then)

// ---- VIF / VU (vif.cpp, vu.cpp) ----
void vif_transfer(int unit, const uint8_t* qw, size_t nqw);
void vif_words(int unit, const uint32_t* w, size_t n);
void hw_vsync_gs(bool start);
void vu_run(int unit, uint32_t pc);
void vu_code_changed(int unit);     // micro code was loaded
extern VuRegs g_vu[2];
extern uint64_t g_ns_vu, g_ns_ipu;   // host time in the VUs and the IPU (movies), for the speed line
extern uint8_t* VU_MEM[2];         // data memory: 4 KB / 16 KB
extern uint8_t* VU_CODE[2];        // micro memory: 4 KB / 16 KB

// ---- IOP and the SIF (iop_hle.cpp) ----
void sif_init();
int sif_set_dma(uint32_t list, int n);   // the SifSetDma system call
uint32_t sif_get_reg(uint32_t r);
void sif_set_reg(uint32_t r, uint32_t v);
void iop_poll();
void pad_vsync();                         // replies that are due
// SCREAM / 989snd sound banks and commands (scream.cpp)
uint32_t scream_load_bank(uint32_t ee_addr);
uint32_t scream_command(uint32_t cmd, const uint8_t* args, uint32_t size);
void scream_mix(int16_t* stereo, int frames);
void audio_mix(int16_t* stereo, int frames);   // the game's sound, 48 kHz: the host's sound output calls it as it plays
extern uint8_t* IOP_RAM;                 // 2 MB

// ---- the disc ----
struct Disc {
    virtual ~Disc() {}
    virtual bool read(uint32_t lba, uint32_t count, uint8_t* out) = 0;   // 2048-byte sectors
    virtual bool find(const std::string& path, uint32_t& lba, uint32_t& size) = 0;   // "\DIR\FILE.EXT;1"
};
extern Disc* g_disc;
Disc* open_iso(const std::string& path);
Disc* open_dir(const std::string& dir);   // loose files (desktop tests): sectors are made up per file

// ---- pads ----
extern uint16_t g_pad_buttons;            // PS2 order, active low as the pad reports it
extern uint8_t g_pad_axes[4];             // rx ry lx ly, 0x80 centre

} // namespace ps2
