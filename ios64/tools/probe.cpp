// Desktop/phone probe: loads a 64-bit iPhone Mach-O image, applies its fixups and lists what it imports that
// PocketKiln doesn't provide yet. (Testing tool; the game's files are read from where the player keeps them.)
// SPDX-License-Identifier: MIT
#include "../loader/macho.h"
#include "../runtime/ios64_rt.h"
#include <cstdio>
#include <cstring>
int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "probe <macho> [init]\n"); return 2; }
    ios64::Image img;
    std::string err;
    if (!img.load(argv[1], err)) { fprintf(stderr, "load: %s\n", err.c_str()); return 1; }
    printf("loaded at %llx (slide %llx), %zu sections, %zu libraries\n", (unsigned long long)img.base(),
           (unsigned long long)img.slide(), img.sections().size(), img.libs().size());
    if (!img.fix([](const ios64::Import& im) -> uint64_t { if (im.lib == "weak") return ios64::cxx_lookup(im.name); return ios64::resolve_system(im.name); }, err)) { fprintf(stderr, "fix: %s\n", err.c_str()); return 1; }
    printf("%zu imports not provided\n", img.missing().size());
    for (auto& [k, v] : img.missing()) if (argc > 2 && !strcmp(argv[2], "list")) printf("  %s (%d)\n", k.c_str(), v);
    if (argc > 2 && !strcmp(argv[2], "init")) {
        ios64::add_image(&img, argv[1]);
        const char* args[] = {"game", nullptr};
        const char* env[] = {nullptr};
        printf("running initialisers\n");
        fflush(stdout);
        img.init(1, args, env);
        printf("initialisers done\n");
    }
    return 0;
}
