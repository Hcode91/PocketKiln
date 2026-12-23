// PocketKiln PS2 runtime - Sony's SCREAM / 989snd sound driver (the "Scream_Library" IOP module), high-level: games
// send it sound banks and "play this sound" commands; the banks' sounds are played by OpenGOAL's reimplementation of
// the driver (third_party/989snd, ISC) into the runtime's mixer. Built as C++20 with that library (kiln_989snd).
//
// The EE library sends commands by number (SvR 2007's build of it): alone (RPC function = the command) or in batches
// (function 50), each answered with one word. Known here: 4 unload a bank, 5 resolve the banks' references, 6 a
// group's volume, 13 play a bank's sound by index {bank, sound, volume, pan, pitch, bend}, 20 stop every sound,
// 61 play by name, and on the loader channel 59, a bank loaded from the EE's memory. Others answer 0.
// SPDX-License-Identifier: MIT
#include "prelude.h"

#include "game/sound/989snd/player.h"

#include "ee_internal.h"

#include <map>
#include <mutex>

namespace ps2 {

namespace {
std::mutex g_m;
snd::Player* g_player = nullptr;
std::map<uint32_t, snd::BankHandle> g_banks;   // by the handle the game was given
uint32_t g_next_bank = 0x00100000;             // (the real driver gives IOP addresses)
std::vector<std::vector<uint8_t>*> g_bank_data;

snd::Player& player() {
    if (!g_player) g_player = new snd::Player();
    return *g_player;
}
uint32_t rd(const uint8_t* p, uint32_t size, uint32_t o) { uint32_t v = 0; if (o + 4 <= size) std::memcpy(&v, p + o, 4); return v; }
snd::BankHandle bank_of(uint32_t h) { auto it = g_banks.find(h); return it == g_banks.end() ? nullptr : it->second; }
}  // namespace

// A bank file in the EE's memory (the loader channel's function 59): the handle the game plays its sounds with, 0 if
// it isn't one that can be read
uint32_t scream_load_bank(uint32_t ee_addr) {
    std::lock_guard<std::mutex> g(g_m);
    uint32_t a = ee_addr & 0x1FFFFFF;
    if (a + 24 > 0x2000000) return 0;
    // {type, chunks, then each chunk's offset and size}: the file ends where its last chunk does
    uint32_t chunks = rd(EE_RAM + a, 8, 4), size = 0;
    if (chunks == 0 || chunks > 8 || a + 8 + 8 * chunks > 0x2000000) return 0;
    for (uint32_t i = 0; i < chunks; ++i) size = std::max(size, rd(EE_RAM + a, 8 + 8 * chunks, 8 + 8 * i) + rd(EE_RAM + a, 8 + 8 * chunks, 12 + 8 * i));
    if (size < 24 || size > (16u << 20) || a + size > 0x2000000) return 0;
    auto* data = new std::vector<uint8_t>(EE_RAM + a, EE_RAM + a + size);
    snd::BankHandle b = nullptr;
    try { b = player().LoadBank(std::span<u8>(data->data(), data->size())); } catch (const std::exception& e) { log("SCREAM: the bank at %08X couldn't be read (%s)", ee_addr, e.what()); }
    if (!b) { delete data; return 0; }
    g_bank_data.push_back(data);   // (kept: the bank's sounds may point into it)
    uint32_t h = g_next_bank;
    g_next_bank += 0x10000;
    g_banks[h] = b;
    log("SCREAM: sound bank loaded from %08X (%u bytes)", ee_addr, size);
    return h;
}

// One command; the word that answers it
uint32_t scream_command(uint32_t cmd, const uint8_t* p, uint32_t size) {
    std::lock_guard<std::mutex> g(g_m);
    try {
        switch (cmd) {
        case 4: {   // unload a bank
            uint32_t h = rd(p, size, 0);
            if (snd::BankHandle b = bank_of(h)) { player().UnloadBank(b); g_banks.erase(h); }
            return 0;
        }
        case 6: player().SetMasterVolume(rd(p, size, 0), (int32_t)rd(p, size, 4)); return 0;
        case 13: {   // play {bank, sound, volume, pan, pitch, bend}
            snd::BankHandle b = bank_of(rd(p, size, 0));
            if (!b) return 0;
            uint32_t h = player().PlaySound(b, rd(p, size, 4), (int32_t)rd(p, size, 8), (int32_t)rd(p, size, 12), (int32_t)rd(p, size, 16), (int32_t)rd(p, size, 20));
            static int said = 0;
            if (said < 6) { ++said; log("SCREAM: sound %u asked for%s", rd(p, size, 4), h ? "" : " (not played)"); }
            return h;
        }
        case 61: {   // play by name {bank (or its name, 8 bytes), volume, pan, the sound's name (16 bytes), pitch, bend (16 bits each), ..., which of these are given}
            if (size < 0x2C) return 0;
            uint32_t mask = rd(p, size, 0x28);
            char name[17] = {}, bank_name[9] = {};
            std::memcpy(name, p + 0x10, 16);
            std::memcpy(bank_name, p, 8);
            snd::BankHandle b = (mask & 1) ? bank_of(rd(p, size, 0)) : nullptr;
            if ((mask & 1) && !b) return 0;
            int16_t pm, pb;
            std::memcpy(&pm, p + 0x20, 2);
            std::memcpy(&pb, p + 0x22, 2);
            uint32_t h = player().PlaySoundByName(b, (mask & 1) || !bank_name[0] ? nullptr : bank_name, name, (mask & 4) ? (int32_t)rd(p, size, 8) : 0x400,
                                                  (mask & 8) ? (int32_t)rd(p, size, 12) : -1, (mask & 0x10) ? pm : 0, (mask & 0x20) ? pb : 0);
            static int said = 0;   // (the first few, for the log: that sounds are being asked for, and found)
            if (said < 6) { ++said; log("SCREAM: sound '%s' asked for%s", name, h ? "" : " (not in the bank)"); }
            return h;
        }
        case 20: player().StopAllSounds(); return 0;
        default: {
            static std::map<uint32_t, int> seen;
            if (g_trace >= 1 && seen[cmd]++ < 2) log("SCREAM: command %u (%u bytes) isn't known; answered 0", cmd, size);
            return 0;
        }
        }
    } catch (const std::exception& e) {
        static int n = 0;
        if (n++ < 8) log("SCREAM: command %u failed (%s)", cmd, e.what());
        return 0;
    }
}

// The sounds playing, added to [out] (48 kHz stereo)
void scream_mix(int16_t* out, int frames) {
    if (!g_player) return;
    static std::vector<snd::s16Output> buf;
    buf.assign((size_t)frames, snd::s16Output{});
    try { g_player->Tick(buf.data(), frames); } catch (const std::exception&) { return; }
    for (int i = 0; i < frames; ++i) {
        out[2 * i] = (int16_t)std::clamp(out[2 * i] + buf[i].left, -32768, 32767);
        out[2 * i + 1] = (int16_t)std::clamp(out[2 * i + 1] + buf[i].right, -32768, 32767);
    }
}

}  // namespace ps2
