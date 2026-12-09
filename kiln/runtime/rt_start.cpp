// PocketKiln runtime - process start: map the game image, resolve imports, run the entry point.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "kiln_start.h"
#include "rt_host.h"

#include "kiln/pe.h"
#include "kiln/config.h"

#include <sys/stat.h>

#include <cstdlib>
#include <cstring>
#include <vector>

namespace krt {
void bind_main_thread(KCpu* c);
void cheat_add(uint32_t addr, uint32_t size, uint32_t value);
void tasks_configure(uint32_t current_ptr, uint32_t sp_offset, uint32_t scheduler, uint32_t exit_handler, KCpu* cpu);
void register_d3dx9();
}

using namespace krt;

int kiln_start(const KilnStartInfo& si) {
    g_trace_imports = si.trace_imports;
    g_perf_overlay = si.perf_overlay != 0;
    if (!mem_init()) return 10;

    kiln::PeImage pe;
    if (!pe.load(si.exe_path)) { log("cannot load %s: %s", si.exe_path.c_str(), pe.error().c_str()); return 11; }

    g_proc.exe_path = si.exe_path;
    g_proc.game_dir = si.game_dir;
    g_proc.save_dir = si.save_dir;
    mkdir(si.save_dir.c_str(), 0755);
    size_t slash = si.exe_path.find_last_of('/');
    g_proc.exe_name = slash == std::string::npos ? si.exe_path : si.exe_path.substr(slash + 1);
    g_proc.image_base = pe.image_base();

    // map image
    memcpy(KMEM + pe.image_base(), pe.mapped(), pe.size_of_image());
    log("mapped %s at %08X (%u bytes), entry %08X", g_proc.exe_name.c_str(), pe.image_base(), pe.size_of_image(), pe.entry_va());

    // host modules
    register_kernel32();
    register_user32();
    register_misc();
    register_d3d9();
    register_d3dx9();
    register_audio_input();

    // imports
    int missing = 0;
    for (const auto& im : pe.imports()) {
        std::string name = im.name.empty() ? "#" + std::to_string(im.ordinal) : im.name;
        uint32_t t = resolve_import(im.dll, name);
        wr32(im.iat_va, t);
        (void)missing;
    }

    // PEB + command line
    g_proc.peb = galloc(0x1000, true);
    wr32(g_proc.peb + 0x08, pe.image_base());
    std::string cmd = "\"C:\\Game\\" + g_proc.exe_name + "\"" + (si.args.empty() ? "" : " " + si.args);
    g_proc.cmdline_a = gstrdup(cmd);

    KCpu* c = cpu_new(8u << 20);
    bind_main_thread(c);
    if (!si.config_path.empty()) {
        kiln::GameConfig gc;
        std::string err;
        if (!kiln::load_game_config(si.config_path, gc, err)) log("config: %s", err.c_str());
        else {
            std::string want = "," + si.cheats + ",";
            for (auto& [id, ch] : gc.cheats)
                if (want.find("," + id + ",") != std::string::npos) {
                    for (auto& w : ch.writes) cheat_add(w.addr, w.size, w.value);
                    log("cheat on: %s", ch.name.c_str());
                }
        }
        if (gc.mode_addr) {
            touch_modes_configure(gc.mode_addr, gc.play_modes);
            menu_touch_configure(gc.highlight_cols);
            pause_configure(gc.pause_addr);
            log("touch: mode at %08X, %d gameplay modes", gc.mode_addr, (int)gc.play_modes.size());
        }
        if (gc.ach_count) {
            achievements_configure(gc.ach_array, gc.ach_stride, gc.ach_count, g_proc.save_dir);
            log("achievements: %u, table at %08X", gc.ach_count, gc.ach_array);
        }
        if (gc.tasks.count("current_task_ptr")) {
            tasks_configure(gc.tasks["current_task_ptr"], gc.tasks.count("sp_offset") ? gc.tasks["sp_offset"] : 0x10,
                            gc.tasks["scheduler"], gc.tasks["exit_handler"], c);
            log("task system: current=%08X scheduler=%08X", gc.tasks["current_task_ptr"], gc.tasks["scheduler"]);
        }
    }
    // test mode: KILN_TEST_CALL=addr,arg,arg...  (args starting with ' are strings)
    if (const char* tc = kiln_switch("KILN_TEST_CALL")) {
        std::vector<std::string> parts;
        std::string all = tc;
        size_t i = 0;
        while (i <= all.size()) { size_t j = all.find(',', i); if (j == std::string::npos) j = all.size(); parts.push_back(all.substr(i, j - i)); i = j + 1; }
        uint32_t fn = (uint32_t)strtoul(parts[0].c_str(), nullptr, 16);
        std::vector<uint32_t> args;
        for (size_t k = 1; k < parts.size(); ++k)
        {
            if (parts[k][0] == 'S') { // MSVC std::string with small-string buffer
                std::string t = parts[k].substr(2);
                uint32_t o = galloc(32, true);
                if (t.size() < 16) gputs(o, t); else wr32(o, gstrdup(t));
                wr32(o + 16, (uint32_t)t.size());
                wr32(o + 20, t.size() < 16 ? 15 : (uint32_t)t.size());
                args.push_back(o);
                continue;
            }
            args.push_back(parts[k][0] == '\'' ? gstrdup(parts[k].substr(1)) : (uint32_t)strtoul(parts[k].c_str(), nullptr, 0));
        }
        for (auto it = args.rbegin(); it != args.rend(); ++it) kpush(c, *it);
        kpush(c, KRET_MAGIC);
        kiln_call(c, fn);
        log("TEST %08X -> eax=%08X edx=%08X", fn, c->eax, c->edx);
        for (size_t k = 0; k < args.size(); ++k)
            if (parts[k + 1][0] == '\'') log("  arg%zu now \"%s\"", k, gstr(args[k], 64).c_str());
        return 0;
    }
    log("starting game");
    kpush(c, KRET_MAGIC);
    kiln_call(c, pe.entry_va());
    log("entry point returned eax=%08X", c->eax);
    return (int)c->eax;
}
