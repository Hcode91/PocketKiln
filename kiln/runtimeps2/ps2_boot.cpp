// PocketKiln PS2 runtime - starting a game: its memory, its executable loaded, its disc, the code tables, the kernel.
// Shared by the desktop runner and the Android player.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"
#include "kiln/recomp_ee.h"

#include <cstdlib>
#include <sys/stat.h>

namespace ps2 {

std::string boot(const std::string& elf_path, const std::string& disc, const EeTableEntry* table, unsigned n, const EeOverlay* const* overlays) {
    struct stat st;
    g_disc = (stat(disc.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) ? open_dir(disc) : open_iso(disc);
    if (!g_disc) return "can't open the disc " + disc;
    // the executable: the one given, else the one the disc's SYSTEM.CNF boots
    kiln::Ps2Elf e;
    std::string err, name = elf_path;
    if (!elf_path.empty()) {
        if (!e.load(elf_path, err)) return err;
    } else {
        auto file = [](const std::string& path, std::vector<uint8_t>& out) {
            uint32_t lba, size;
            if (!g_disc->find(path, lba, size)) return false;
            out.resize(((size_t)size + 2047) / 2048 * 2048);
            if (!g_disc->read(lba, (uint32_t)(out.size() / 2048), out.data())) return false;
            out.resize(size);
            return true;
        };
        std::vector<uint8_t> cnf, elf;
        if (!file("SYSTEM.CNF", cnf)) return "the disc has no SYSTEM.CNF";
        std::string t(cnf.begin(), cnf.end());
        auto b = t.find("BOOT2"), eq = t.find('=', b);
        if (b == std::string::npos || eq == std::string::npos) return "SYSTEM.CNF has no BOOT2";
        name = t.substr(eq + 1, t.find_first_of("\r\n", eq) - eq - 1);
        while (!name.empty() && name[0] == ' ') name.erase(0, 1);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
        if (!file(name, elf)) return "the disc has no " + name;
        if (!e.load(elf, err)) return err;
        if (auto c = name.find(':'); c != std::string::npos) name = name.substr(c + 1);
        if (auto c = name.find(';'); c != std::string::npos) name = name.substr(0, c);
    }
    EE_RAM = (uint8_t*)calloc(1, 0x02000000);
    EE_SPR = (uint8_t*)calloc(1, 0x4000);
    IOP_RAM = (uint8_t*)calloc(1, 0x200000);
    for (int u = 0; u < 2; ++u) {
        VU_MEM[u] = (uint8_t*)calloc(1, 0x4000);
        VU_CODE[u] = (uint8_t*)calloc(1, 0x4000);
    }
    EE_VU0 = &g_vu[0];
    EE_VU0->vf[0].f[3] = 1.0f;
    g_vu[1].vf[0].f[3] = 1.0f;
    for (auto& s : e.segs) std::memcpy(EE_RAM + (s.va & 0x1FFFFFF), s.data.data(), s.data.size());
    register_table(table, n);
    for (int i = 0; overlays && overlays[i]; ++i) register_overlay(overlays[i]);
    if (auto s = name.find_last_of("/\\"); s != std::string::npos) name = name.substr(s + 1);
    kernel_init(e.entry, 0, "cdrom0:\\" + name + ";1");
    sif_init();
    kernel_run();
    return "";
}

} // namespace ps2
