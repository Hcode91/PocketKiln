// PocketKiln - desktop runner for a recompiled PS3 game: loads the EBOOT's data into guest memory, binds its
// imports to the HLE modules and runs the primary thread through the recompiled code it's linked with.
//   kiln-run-ps3 <EBOOT.elf> <game folder (holding PS3_GAME)> [save folder]
// Environment: KILN_PS3_TRACE=1|2, KILN_PS3_SECONDS=n (stop after n seconds)
// SPDX-License-Identifier: MIT
#include "kiln/ps3elf.h"
#include "../runtimeppc/ppu_host.h"

#include <cstdio>
#include <cstdlib>
#include <vector>
#include <thread>
#include <unistd.h>

using namespace ps3;

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <EBOOT.elf> <game folder> [save folder]\n", argv[0]);
        return 2;
    }
    kiln::Ps3Elf elf;
    std::string err;
    if (!elf.load(std::string(argv[1]), err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    if (const char* t = getenv("KILN_PS3_TRACE")) g_trace = atoi(t);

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
    g_proc.root = argv[2];
    g_proc.save_root = argc > 3 ? argv[3] : std::string(argv[2]) + "/../ps3save";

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
    std::fprintf(stderr, "ps3: %zu imports bound (%d without a known name), entry %08X\n", elf.imports.size(), missing, elf.entry);

    if (getenv("KILN_PS3_FTRACE")) ppu_trace_flag = 1;
    if (const char* s = getenv("KILN_PS3_SECONDS")) {
        int secs = atoi(s);
        std::thread([secs] {
            std::this_thread::sleep_for(std::chrono::seconds(secs));
            if (ppu_trace_flag) dump_threads("time's up");
            std::fprintf(stderr, "ps3: stopping after %d s\n", secs);
            std::fflush(stderr);
            _exit(0);
        }).detach();
    }

    // argv for the game: one string, "/app_home/EBOOT.BIN"
    uint32_t args = mem_alloc_hle(64);
    wstr(args + 16, "/app_home/EBOOT.BIN", 32);
    w32(args, args + 16);
    w32(args + 4, 0);
    run_primary(args, args + 8, 1);
    std::fflush(stderr);
    return 0;
}
