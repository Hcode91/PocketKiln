// PocketKiln - host command-line recompiler for 64-bit Windows games
// Usage: kiln-recomp64 <game.exe> <out_dir> [--gm <data.win>] [--hook <hex va> <C code>]... [--decl <C declaration>]...
// --dll <file>: a DLL of the game, recompiled with it (path relative to the exe's folder; repeat for each)
// --ps5-game: the input is a PS5 game's folder (eboot.bin and its .prx modules), recompiled together
//   --only <file>: build only the eboot functions listed there (hex addresses, one a line; also its entry, start
//   functions and exports) and what they call, --depth <n> calls deep (default 1); the rest are "not built" stubs;
//   --siblings: also the listed functions' neighbours in tables of function pointers (vtables)
// --ps5 <hex base>: the input is a PS5 module (eboot.bin, .prx; fake-signed SELF or ELF), laid out at that base
// --gm: a GameMaker game: its bytecode is translated to C too (gm_native_*.c) and the runner's interpreter runs it
// SPDX-License-Identifier: MIT
#include "kiln/pe64.h"
#include "kiln/recomp64.h"
#include "kiln/modules64.h"
#include "kiln/gm_native.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <algorithm>

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s <game.exe> <out_dir> [--hook <hex va> <C code>]... [--decl <C>]...\n", argv[0]); return 2; }
    for (int a = 3; a < argc; ++a)
        if (std::string(argv[a]) == "--ps5-game") {
            kiln::Recomp64Options opt;
            opt.out_dir = argv[2];
            for (int b = 3; b < argc; ++b) {
                std::string k = argv[b];
                if (k == "--siblings") opt.siblings = true;
                if (b + 1 >= argc) continue;
                if (k == "--depth") opt.only_depth = std::atoi(argv[b + 1]);
                if (k == "--only") {
                    opt.selective = true;
                    FILE* f = std::fopen(argv[b + 1], "r");
                    if (!f) { std::fprintf(stderr, "error: can't read %s\n", argv[b + 1]); return 1; }
                    char line[64];
                    while (std::fgets(line, sizeof line, f)) {
                        uint64_t va = std::strtoull(line, nullptr, 16);
                        if (va) opt.only.insert(va);
                    }
                    std::fclose(f);
                }
            }
            kiln::Modules64Stats ms;
            std::string err;
            auto t0 = std::chrono::steady_clock::now();
            if (!kiln::recompile_ps5_modules(argv[1], opt, ms, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
            const auto& st = ms.total;
            std::printf("%zu modules: %llu functions, %llu instructions, %llu files, %llu jump tables, %llu unresolved jumps, %llu bad decodes (%.1fs)\n",
                        ms.modules, (unsigned long long)st.functions, (unsigned long long)st.instructions, (unsigned long long)st.files,
                        (unsigned long long)st.jump_tables, (unsigned long long)st.unresolved_jumps, (unsigned long long)st.bad_decodes,
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
            if (opt.selective) std::printf("eboot: %llu functions built\n", (unsigned long long)st.built);
            std::printf("unimplemented:");
            for (auto& [n, c] : st.unimplemented) std::printf(" %s=%llu", n.c_str(), (unsigned long long)c);
            std::printf("\n");
            return 0;
        }
    kiln::Pe64Image pe;
    uint64_t ps5_base = 0;
    for (int a = 3; a + 1 < argc; ++a) if (std::string(argv[a]) == "--ps5") ps5_base = std::strtoull(argv[a + 1], nullptr, 16);
    if (ps5_base) {
        if (!pe.load_ps5(argv[1], ps5_base)) { std::fprintf(stderr, "error: %s\n", pe.error().c_str()); return 1; }
        const auto& p = pe.ps5();
        size_t data = 0;
        for (const auto& im : pe.imports()) data += im.data;
        std::printf("PS5 module %s: %zu functions, %zu imports (%zu data), %zu exports, %zu TLS relocations, %llu other relocations, "
                    "TLS %llu bytes, %zu needed modules\n", p.module.c_str(), pe.functions().size(), pe.imports().size(), data,
                    pe.exports().size(), p.tls_relocs.size(), (unsigned long long)p.other_relocs, (unsigned long long)p.tls_memsz, p.needed.size());
    } else if (!pe.load(argv[1])) { std::fprintf(stderr, "error: %s\n", pe.error().c_str()); return 1; }
    kiln::Recomp64Options opt;
    opt.out_dir = argv[2];
    std::string gm_path;
    std::vector<std::string> dlls;
    for (int a = 3; a < argc; ++a) {
        std::string k = argv[a];
        if (k == "--hook" && a + 2 < argc) { opt.hooks[std::strtoull(argv[a + 1], nullptr, 16)] = argv[a + 2]; a += 2; }
        else if (k == "--dll" && a + 1 < argc) { dlls.push_back(argv[a + 1]); a += 1; }
        else if (k == "--ps5" && a + 1 < argc) { a += 1; }
        else if (k == "--gm" && a + 1 < argc) { gm_path = argv[a + 1]; a += 1; }
        else if (k == "--decl" && a + 1 < argc) { opt.extra_decls += std::string(argv[a + 1]) + "\n"; a += 1; }
        else { std::fprintf(stderr, "unknown option %s\n", argv[a]); return 2; }
    }
    kiln::Recomp64Stats st;
    std::string err;
    if (!gm_path.empty()) {
        kiln::gm::DataWin dw;
        if (!dw.load(gm_path)) { std::fprintf(stderr, "error: %s\n", dw.error().c_str()); return 1; }
        kiln::gm::GmVm vm;
        std::string why;
        if (!kiln::gm::gm_find_vm(pe, vm, why)) { std::fprintf(stderr, "GameMaker interpreter not recognised (%s): bytecode stays interpreted\n", why.c_str()); }
        else {
            std::printf("interpreter loop at %#llx: vm=r%d sp=r%d handler=r%d, pc+%d end+%d code+%d idx+%d handlers+%d, exception flag %#llx\n",
                        (unsigned long long)vm.loop_top, vm.vm_reg, vm.sp_reg, vm.h_reg, vm.pc_off, vm.end_off, vm.code_off, vm.idx_off,
                        vm.handlers_off, (unsigned long long)vm.exc_flag);
            kiln::gm::GmNativeStats gs;
            if (!kiln::gm::gm_native(dw, vm, opt.out_dir, gs, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
            std::printf("bytecode: %llu blobs (%llu distinct), %llu instructions, %llu files, %llu skipped\n", (unsigned long long)gs.blobs,
                        (unsigned long long)gs.unique, (unsigned long long)gs.instructions, (unsigned long long)gs.files, (unsigned long long)gs.skipped);
            for (auto& [va, code] : kiln::gm::gm_hooks(vm)) opt.hooks[va] = code;
            opt.extra_decls += kiln::gm::gm_hook_decls();
        }
    }
    auto t0 = std::chrono::steady_clock::now();
    if (!dlls.empty()) {
        kiln::Modules64Stats ms;
        if (!kiln::recompile_game_modules64(argv[1], dlls, opt, ms, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        st = ms.total;
        std::printf("%zu modules, %llu functions with exception handlers, %llu catch continuations\n", ms.modules,
                    (unsigned long long)st.eh_frames, (unsigned long long)st.eh_continuations);
    } else if (!kiln::recompile64(pe, opt, st, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%llu functions, %llu instructions, %llu files, %llu jump tables, %llu unresolved jumps, %llu bad decodes (%.1fs)\n",
                (unsigned long long)st.functions, (unsigned long long)st.instructions, (unsigned long long)st.files,
                (unsigned long long)st.jump_tables, (unsigned long long)st.unresolved_jumps, (unsigned long long)st.bad_decodes, secs);
    auto top = [](const char* t, const std::map<std::string, uint64_t>& m) {
        std::vector<std::pair<uint64_t, std::string>> v;
        for (auto& [k, n] : m) v.push_back({n, k});
        std::sort(v.rbegin(), v.rend());
        std::printf("%s (%zu):", t, v.size());
        for (auto& [n, k] : v) std::printf(" %s=%llu", k.c_str(), (unsigned long long)n);
        std::printf("\n");
    };
    top("unimplemented", st.unimplemented);
    top("via runtime", st.via_runtime);
    return 0;
}
