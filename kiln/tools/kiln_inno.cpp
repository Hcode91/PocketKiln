// PocketKiln - host tool: list or unpack an Inno Setup (GOG) installer the way the app does.
// Usage: kiln-inno <setup.exe>            (information)
//        kiln-inno <setup.exe> <out_dir>  (unpack the application folder)
//        kiln-inno <setup.exe> <out_dir> <folder/>  (only the files under that folder, such as __redist/)
// SPDX-License-Identifier: MIT
#include "kiln/inno.h"

#include <cstdio>

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <setup.exe> [out_dir]\n", argv[0]); return 2; }
    std::string err;
    kiln::InnoInfo info;
    if (!kiln::inno_read_info(argv[1], info, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::printf("%s (Inno Setup %s): %u files, %.1f MB\n", info.app_name.c_str(), info.version.c_str(), info.app_files,
                info.app_bytes / 1048576.0);
    if (argc < 3) return 0;
    if (argc > 3) {
        if (!kiln::inno_extract_folder(argv[1], argv[2], argv[3], err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
        std::printf("done\n");
        return 0;
    }
    int last = -1;
    bool ok = kiln::inno_extract(argv[1], argv[2], err, [&](uint64_t done, uint64_t total, const std::string&) {
        int pct = total ? (int)(done * 100 / total) : 100;
        if (pct / 10 != last / 10) { std::fprintf(stderr, "%d%%\n", pct); last = pct; }
        return true;
    });
    if (!ok) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
    std::printf("done\n");
    return 0;
}
