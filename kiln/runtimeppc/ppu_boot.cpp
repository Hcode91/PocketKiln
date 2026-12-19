// PocketKiln PS3 runtime - starting a game: its EBOOT's data into guest memory, its imports bound to the HLE
// modules, PARAM.SFO's title id, then the primary thread through the recompiled code. Used by the desktop runner
// (tools/kiln_run_ps3.cpp) and the phone's player (app/src/main/cpp/ps3_player.cpp).
// SPDX-License-Identifier: MIT
#include "kiln/ps3elf.h"
#include "ppu_host.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace ps3 {

void (*g_present)(const uint8_t* pixels, uint32_t w, uint32_t h, uint32_t pitch) = nullptr;

std::string ps3_boot(const std::string& eboot, const std::string& root, const std::string& save_root) {
    kiln::Ps3Elf elf;
    std::string err;
    if (!elf.load(eboot, err)) return err;
    if (!g_ppu_table || !g_ppu_table_n) return "the game's code isn't loaded";
    mem_init();
    for (auto& s : elf.segs) {
        memcpy(PPUMEM + s.va, s.data.data(), s.filesz);
        if (s.memsz > s.filesz) memset(PPUMEM + s.va + s.filesz, 0, s.memsz - s.filesz);
    }
    g_proc.toc = elf.toc;
    g_proc.entry_opd = elf.entry_opd;
    g_proc.sdk_version = elf.sdk_version;
    g_proc.primary_prio = elf.primary_prio;
    g_proc.primary_stack = elf.primary_stack;
    g_proc.malloc_pagesize = elf.malloc_pagesize;
    g_proc.tls_va = elf.tls_va;
    g_proc.tls_filesz = elf.tls_filesz;
    g_proc.tls_memsz = elf.tls_memsz;
    g_proc.text_start = elf.text_start;
    g_proc.text_end = elf.text_end;
    g_proc.bss_end = elf.bss_end;
    g_proc.root = root;
    g_proc.save_root = save_root;

    // PARAM.SFO: the title id
    if (FILE* f = fopen((g_proc.root + "/PS3_GAME/PARAM.SFO").c_str(), "rb")) {
        std::vector<uint8_t> sfo(65536);
        sfo.resize(fread(sfo.data(), 1, sfo.size(), f));
        fclose(f);
        auto u32le = [&](size_t o) { return o + 4 <= sfo.size() ? sfo[o] | sfo[o + 1] << 8 | sfo[o + 2] << 16 | (uint32_t)sfo[o + 3] << 24 : 0u; };
        auto u16le = [&](size_t o) { return o + 2 <= sfo.size() ? (uint32_t)(sfo[o] | sfo[o + 1] << 8) : 0u; };
        if (sfo.size() > 20 && !memcmp(sfo.data(), "\0PSF", 4)) {
            uint32_t keys = u32le(8), data = u32le(12), n = u32le(16);
            for (uint32_t i = 0; i < n; ++i) {
                size_t e = 20 + 16 * i;
                std::string key((const char*)sfo.data() + keys + u16le(e));
                if (key == "TITLE_ID") g_proc.title_id = (const char*)sfo.data() + data + u32le(e + 12);
            }
        }
    }
    hle_init();
    int missing = 0;
    for (auto& im : elf.imports) {
        if (im.variable) {
            w32(im.slot, mem_alloc_hle(0x100));
            continue;
        }
        w32(im.slot, hle_opd_for(im.module, im.name));
        if (im.name.empty()) ++missing;
    }
    log("%zu imports bound (%d without a known name), entry %08X, title %s", elf.imports.size(), missing, elf.entry, g_proc.title_id.c_str());

    // argv for the game: one string, "/app_home/EBOOT.BIN"
    uint32_t args = mem_alloc_hle(64);
    wstr(args + 16, "/app_home/EBOOT.BIN", 32);
    w32(args, args + 16);
    w32(args + 4, 0);
    run_primary(args, args + 8, 1);
    return "";
}

}  // namespace ps3
