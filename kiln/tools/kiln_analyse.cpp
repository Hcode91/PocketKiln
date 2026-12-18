// PocketKiln - host command-line analyser
// Usage: kiln-analyse <game.exe> [report.json] [functions.tsv]
// SPDX-License-Identifier: MIT
#include "kiln/analyse.h"
#include "kiln/pe.h"

#include <chrono>
#include <cstdio>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <game.exe> [report.json] [functions.tsv]\n", argv[0]);
        return 2;
    }
    kiln::PeImage pe;
    if (!pe.load(argv[1])) {
        std::fprintf(stderr, "load failed: %s\n", pe.error().c_str());
        return 1;
    }
    auto t0 = std::chrono::steady_clock::now();
    kiln::Analyser a(pe);
    kiln::AnalysisOptions opt;
    opt.progress = [](const char* phase, uint64_t done, uint64_t total) {
        std::fprintf(stderr, "\r%s %llu/%llu   ", phase, (unsigned long long)done, (unsigned long long)total);
    };
    // exported functions are entry points, as when a game's modules are recompiled (modules.cpp)
    for (const auto& e : pe.exports())
        if (e.rva && pe.is_code_va(pe.image_base() + e.rva)) opt.extra_entries.push_back(pe.image_base() + e.rva);
    a.run(opt);
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr, "\nanalysed in %.2fs\n", secs);

    std::string json = a.report_json();
    if (argc >= 3) {
        FILE* f = std::fopen(argv[2], "wb");
        if (f) { std::fwrite(json.data(), 1, json.size(), f); std::fclose(f); }
    } else {
        std::fputs(json.c_str(), stdout);
    }
    if (argc >= 4) {
        FILE* f = std::fopen(argv[3], "wb");
        if (f) {
            std::fprintf(f, "start\tsize\tinsns\tblocks\torigin\tunresolved\tindirect_calls\n");
            static const char* on[] = {"entry", "call", "dataptr", "gap", "config"};
            for (const auto& [va, fn] : a.functions())
                std::fprintf(f, "%08X\t%u\t%u\t%u\t%s\t%zu\t%zu\n", va, fn.end - fn.start, fn.insn_count, fn.block_count,
                             on[(int)fn.origin], fn.unresolved_jumps.size(), fn.indirect_calls.size());
            std::fclose(f);
        }
    }
    return 0;
}
