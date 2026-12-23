// PocketKiln PS3 runtime - cellAudio. Every 256 samples (48 kHz) the audio thread takes the next block of each
// running port, mixes it to stereo for the host sink and advances the port's read index and block tags, which is
// how the game knows which block to fill next.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"

#include <chrono>
#include <cstdio>
#include <thread>

namespace ps3 {

void (*g_audio_sink)(const float* stereo, int frames) = nullptr;   // set by the host (AAudio, a WAV writer, ...)

struct Port {
    bool open = false, running = false;
    uint32_t channels = 2, blocks = 8, addr = 0, size = 0, index_addr = 0;
    float level = 1.0f;
    uint64_t tags[16]{};
};
static Port g_ports[8];
static std::mutex g_audio_m;
static std::atomic<bool> g_audio_started{false};
static uint64_t g_tag = 1;

static void audio_thread() {
    adopt_host_thread("audio");
    float out[256 * 2];
    auto next = std::chrono::steady_clock::now();
    for (;;) {
        next += std::chrono::microseconds(5333);
        std::this_thread::sleep_until(next);
        memset(out, 0, sizeof out);
        std::lock_guard<std::mutex> g(g_audio_m);
        ++g_tag;
        for (Port& p : g_ports) {
            if (!p.running) continue;
            uint32_t idx = (uint32_t)r64(p.index_addr) % p.blocks;
            uint32_t blk = p.addr + idx * p.channels * 256 * 4;
            for (int s = 0; s < 256; ++s) {
                float l = 0, r = 0;
                for (uint32_t ch = 0; ch < p.channels; ++ch) {
                    uint32_t u = r32(blk + (s * p.channels + ch) * 4);
                    float v;
                    memcpy(&v, &u, 4);
                    if (ch == 0 || ch == 4) l += v;         // L, surround L
                    else if (ch == 1 || ch == 5) r += v;    // R, surround R
                    else if (ch == 2) { l += v * 0.7f; r += v * 0.7f; }   // centre
                }
                out[2 * s] += l * p.level;
                out[2 * s + 1] += r * p.level;
            }
            memset(mem(blk), 0, p.channels * 256 * 4);   // played blocks read back as silence
            p.tags[idx] = g_tag;
            w64(p.index_addr, (idx + 1) % p.blocks);
        }
        movie_audio(out, 256);
        if (g_audio_sink) g_audio_sink(out, 256);
    }
}

#define A(i) (c->r[3 + (i)])
#define A32(i) ((uint32_t)c->r[3 + (i)])
#define HLE(name) static uint64_t name(PPU* c)

void audio_start() {   // (also for the player's own movies, which may come before the game starts its sound)
    if (!g_audio_started.exchange(true)) std::thread(audio_thread).detach();
}
HLE(cellAudioInit) {
    (void)c;
    audio_start();
    return CELL_OK;
}
HLE(cellAudioPortOpen) {   // (param{u64 nChannel, u64 nBlock, u64 attr, float level}*, *portNum)
    uint32_t prm = A32(0);
    std::lock_guard<std::mutex> g(g_audio_m);
    for (uint32_t i = 0; i < 8; ++i) {
        Port& p = g_ports[i];
        if (p.open) continue;
        p = Port{};
        p.open = true;
        p.channels = (uint32_t)r64(prm);
        p.blocks = (uint32_t)r64(prm + 8);
        uint64_t attr = r64(prm + 16);
        if (attr & 0x1000) { uint32_t u = r32(prm + 24); memcpy(&p.level, &u, 4); }   // CELL_AUDIO_PORTATTR_INITLEVEL
        if (p.blocks > 16) p.blocks = 16;
        p.size = p.channels * p.blocks * 256 * 4;
        p.addr = mem_alloc_hle(p.size, 0x100);
        p.index_addr = mem_alloc_hle(8, 8);
        w32(A32(1), i);
        log("audio port %u: %u channels, %u blocks", i, p.channels, p.blocks);
        return CELL_OK;
    }
    return 0x80310705;   // CELL_AUDIO_ERROR_PORT_FULL
}
HLE(cellAudioGetPortConfig) {   // (port, config*)
    if (A32(0) >= 8) return 0x80310704;
    Port& p = g_ports[A32(0)];
    uint32_t o = A32(1);
    w32(o, p.index_addr);
    w32(o + 4, !p.open ? 0x1010 : p.running ? 2 : 1);
    w64(o + 8, p.channels);
    w64(o + 16, p.blocks);
    w32(o + 24, p.size);
    w32(o + 28, p.addr);
    return CELL_OK;
}
HLE(cellAudioPortStart) { std::lock_guard<std::mutex> g(g_audio_m); if (A32(0) < 8) g_ports[A32(0)].running = true; return CELL_OK; }
HLE(cellAudioPortStop) { std::lock_guard<std::mutex> g(g_audio_m); if (A32(0) < 8) g_ports[A32(0)].running = false; return CELL_OK; }
HLE(cellAudioPortClose) { std::lock_guard<std::mutex> g(g_audio_m); if (A32(0) < 8) g_ports[A32(0)] = Port{}; return CELL_OK; }
HLE(cellAudioGetPortBlockTag) {   // (port, block, u64 *tag)
    if (A32(0) >= 8 || A32(1) >= 16) return 0x80310702;
    std::lock_guard<std::mutex> g(g_audio_m);
    w64(A32(2), g_ports[A32(0)].tags[A32(1)]);
    return CELL_OK;
}
HLE(audio_ok) { (void)c; return CELL_OK; }

void audio_register() {
#define R(n) hle_register(#n, n)
    R(cellAudioInit); R(cellAudioPortOpen); R(cellAudioGetPortConfig); R(cellAudioPortStart); R(cellAudioPortStop);
    R(cellAudioPortClose); R(cellAudioGetPortBlockTag);
    hle_register("cellAudioQuit", audio_ok);
#undef R
}

}  // namespace ps3
