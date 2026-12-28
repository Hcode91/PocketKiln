// PocketKiln runtime - process start: map the game image, resolve imports, run the entry point.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "kiln_start.h"
#include "rt_host.h"

#include "kiln/pe.h"
#include "kiln/config.h"
#include "kiln/modules.h"
#include <cmath>
#include <cstdio>
#include <functional>
#include "platform.h"
#include <unordered_map>

#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <fstream>
#include <map>

#include <cstdlib>
#include <cstring>
#include <vector>

namespace krt {
void bind_main_thread(KCpu* c);
void cheat_add(uint32_t addr, uint32_t size, uint32_t value);
void tasks_configure(uint32_t current_ptr, uint32_t sp_offset, uint32_t scheduler, uint32_t exit_handler, KCpu* cpu);
void register_d3dx9();
void register_d3dx9_shader(bool fast_effects);
void stall_watch_start();
}

namespace krt {
// The game's own modules: the exe and, for a game split over DLLs, each DLL (recompiled together)
struct GameMod {
    GameModuleInfo info;
    bool attached = false;
    std::shared_ptr<kiln::PeImage> pe;
    std::unordered_map<std::string, uint32_t> exports;   // name or "#ordinal" -> address
    std::unordered_map<std::string, std::string> forwards;   // name or "#ordinal" -> "DLL.Name"
};
static std::vector<GameMod> g_game_mods;
static std::string lower_s(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
static std::map<std::string, std::string> g_module_aliases;   // GameConfig::module_aliases
const GameModuleInfo* game_module_named(const std::string& name) {
    std::string n = lower_s(name);
    size_t sl = n.find_last_of("\\/");
    if (sl != std::string::npos) n = n.substr(sl + 1);
    if (n.find('.') == std::string::npos) n += ".dll";
    for (auto& m : g_game_mods) if (lower_s(m.info.file) == n) return &m.info;
    if (auto a = g_module_aliases.find(n); a != g_module_aliases.end())
        for (auto& m : g_game_mods) if (lower_s(m.info.file) == a->second) return &m.info;
    return nullptr;
}
bool game_has_modules() { return !g_game_mods.empty(); }
std::vector<GameModuleInfo> game_modules() { std::vector<GameModuleInfo> v; for (auto& m : g_game_mods) v.push_back(m.info); return v; }
const GameModuleInfo* game_module_at(uint32_t base) {
    for (auto& m : g_game_mods) if (m.info.base == base) return &m.info;
    return nullptr;
}
uint32_t game_module_export(const GameModuleInfo& mi, const std::string& name) {
    for (auto& m : g_game_mods) {
        if (&m.info != &mi) continue;
        auto f = m.forwards.find(name);
        if (f != m.forwards.end()) {   // "DLL.Name": the other module's export, or a host function
            size_t dot = f->second.find('.');
            std::string dll = f->second.substr(0, dot), fn = f->second.substr(dot + 1);
            if (const GameModuleInfo* o = game_module_named(dll)) return o == &mi ? 0 : game_module_export(*o, fn);
            return resolve_import_optional(dll + ".dll", fn);
        }
        auto e = m.exports.find(name);
        return e == m.exports.end() ? 0 : e->second;
    }
    return 0;
}
void game_module_attach(const GameModuleInfo& mi, KCpu* c) {
    GameMod* gm = nullptr;
    for (auto& m : g_game_mods) if (&m.info == &mi) gm = &m;
    if (!gm || gm->attached) return;
    gm->attached = true;
    // the DLLs it imports from start first
    for (const auto& im : gm->pe->imports())
        if (const GameModuleInfo* d = game_module_named(im.dll)) game_module_attach(*d, c);
    const kiln::PeImage& pe = *gm->pe;
    if (&g_game_mods[0] == gm || pe.entry_va() == pe.image_base()) return;   // the exe, or no entry point
    uint32_t r = call_guest(c, pe.entry_va(), {pe.image_base(), 1, 0});
    log("%s started%s", mi.file.c_str(), r ? "" : " (DllMain returned FALSE)");
}
// a thread of the game's has started (reason 2) or is ending (3): its DLLs' entry points hear of it
bool g_dll_thread_calls = false;
void game_modules_thread(KCpu* c, uint32_t reason) {
    if (!g_dll_thread_calls) return;
    for (size_t i = 1; i < g_game_mods.size(); ++i) {
        GameMod& m = g_game_mods[i];
        const kiln::PeImage& pe = *m.pe;
        if (m.attached && pe.entry_va() != pe.image_base()) call_guest(c, pe.entry_va(), {pe.image_base(), reason, 0});
    }
}
} // namespace krt

using namespace krt;

uint32_t krt::g_fill_w = 0, krt::g_fill_h = 0;

// Sets the game's ini files (the save folder's copies) to the screen's shape: see GameConfig::fill_ini.
static void ini_set(const std::string& path, const std::string& section, const std::string& key, const std::string& value) {
    std::string text;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        fclose(f);
    }
    const std::string nl = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    auto lower = [](std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; };
    auto trim = [](const std::string& s) {
        size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    std::vector<std::string> lines;
    for (size_t i = 0; i <= text.size();) {
        size_t j = text.find('\n', i);
        if (j == std::string::npos) { if (i < text.size()) lines.push_back(text.substr(i)); break; }
        lines.push_back(text.substr(i, j - i));
        i = j + 1;
    }
    const std::string want = "[" + lower(section) + "]", lkey = lower(key);
    int sec = -1, end = (int)lines.size();
    for (int k = 0; k < (int)lines.size(); ++k) {
        std::string t = lower(trim(lines[k]));
        if (sec < 0) { if (t == want) sec = k; continue; }
        if (!t.empty() && t[0] == '[') { end = k; break; }
        size_t eq = t.find('=');
        if (eq != std::string::npos && trim(t.substr(0, eq)) == lkey) {
            lines[k] = key + "=" + value + (lines[k].size() && lines[k].back() == '\r' ? "\r" : "");
            sec = -2;
            break;
        }
    }
    if (sec == -1) { lines.push_back(""); lines.push_back("[" + section + "]"); lines.push_back(key + "=" + value); }
    else if (sec >= 0) {
        int at = end;
        while (at > sec + 1 && trim(lines[at - 1]).empty()) --at;   // after the section's last setting
        lines.insert(lines.begin() + at, key + "=" + value + (nl == "\r\n" ? "\r" : ""));
    }
    std::string out;
    for (size_t k = 0; k < lines.size(); ++k) {
        std::string l = lines[k];
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out += l;
        if (k + 1 < lines.size() || !text.empty()) out += nl;
    }
    if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
}

// The save folder's copy of a settings file the runtime changes (path relative to the game folder), made from the
// game's own (or, first run, from <from>, the default file the game makes it from) if there isn't one yet. With a mod
// on, a file in the exe's folder is the mod's copy. "" if there's none to start from.
// A settings file's path in the game folder (with a mod on, a file in the exe's folder is the mod's copy).
static std::string settings_rel(const kiln::GameConfig& gc, const std::string& file) {
    std::string rel = file;
    for (auto& ch : rel) if (ch == '\\') ch = '/';
    if (!gc.work_dir.empty()) {
        std::string exe_dir = g_proc.exe_rel;
        for (auto& ch : exe_dir) if (ch == '\\') ch = '/';
        exe_dir = exe_dir.substr(0, exe_dir.find_last_of('/') + 1);
        if (!exe_dir.empty() && rel.compare(0, exe_dir.size(), exe_dir) == 0) rel = gc.work_dir + "/" + rel.substr(exe_dir.size());
    }
    return rel;
}
static std::string saved_settings(const kiln::GameConfig& gc, const std::string& file, const std::string& from, bool create = false) {
    std::string rel = settings_rel(gc, file);
    std::string dst = g_proc.save_dir + "/" + rel;
    struct stat st;
    if (stat(dst.c_str(), &st) == 0) return dst;
    auto game_file = [](const std::string& f) {
        std::string win = "C:\\Game\\" + f;
        for (auto& ch : win) if (ch == '/') ch = '\\';
        return host_path(win);
    };
    std::string src = game_file(rel);
    if (src.empty() && !from.empty()) src = game_file(from);
    if (src.empty() && !create) { log("settings: %s not found", rel.c_str()); return ""; }
    for (size_t k = g_proc.save_dir.size() + 1; (k = dst.find('/', k)) != std::string::npos; ++k)
        mkdir(dst.substr(0, k).c_str(), 0755);
    if (src.empty()) {   // started empty: the game fills in the rest of its settings itself
        if (FILE* o = fopen(dst.c_str(), "wb")) fclose(o);
        return dst;
    }
    FILE* in = fopen(src.c_str(), "rb");
    FILE* o = fopen(dst.c_str(), "wb");
    char buf[65536];
    size_t n;
    while (in && o && (n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, o);
    if (in) fclose(in);
    if (o) fclose(o);
    return dst;
}

// GameConfig::ini_replace: text replaced in settings files at each start (SWAT 4: its largest fonts, which don't draw
// here, swapped for the next size down)
static void ini_replace(const kiln::GameConfig& gc) {
    for (const auto& e : gc.ini_replace) {
        std::string dst = saved_settings(gc, e.file, "");
        if (dst.empty()) continue;
        std::string text;
        {
            FILE* f = fopen(dst.c_str(), "rb");
            if (!f) continue;
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
            fclose(f);
        }
        size_t count = 0;
        for (size_t at = 0; (at = text.find(e.from, at)) != std::string::npos; at += e.to.size(), ++count) text.replace(at, e.from.size(), e.to);
        if (!count) continue;
        if (FILE* f = fopen(dst.c_str(), "wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
        log("settings: %s: \"%s\" -> \"%s\" (%zu)", e.file.c_str(), e.from.c_str(), e.to.c_str(), count);
    }
}

static bool same_file(std::string a, std::string b) {
    for (auto* t : {&a, &b}) for (auto& ch : *t) { if (ch == '\\') ch = '/'; ch = (char)tolower((unsigned char)ch); }
    return a == b;
}
static bool online_original(const kiln::GameConfig& gc, const std::string& file) {
    if (!gc.online) return false;
    for (const auto& f : gc.online_original_files) if (same_file(f, file)) return true;
    return false;
}
// Online play: the save folder's copies of the files servers check go, so the game reads its own unchanged ones.
static void online_play(const kiln::GameConfig& gc) {
    for (const auto& f : gc.online_original_files) {
        std::string dst = g_proc.save_dir + "/" + settings_rel(gc, f);
        if (unlink(dst.c_str()) == 0) log("online play: %s back to the game's own", f.c_str());
    }
}

static void fill_screen(const kiln::GameConfig& gc) {
    int dw = 0, dh = 0;
    if (!kplat::display_size(&dw, &dh)) { log("fill screen: display size not known"); return; }
    uint32_t h = gc.fill_height;
    uint32_t w = (uint32_t)((double)h * dw / dh / 2 + 0.5) * 2;
    if (gc.fill_max_width && w > gc.fill_max_width) {
        w = gc.fill_max_width & ~1u;
        h = (uint32_t)((double)w * dh / dw + 0.5);
    }
    if (w * 3 <= h * 4) { log("fill screen: the display is %dx%d, no wider than 4:3", dw, dh); return; }
    g_fill_w = w; g_fill_h = h;
    for (const auto& e : gc.fill_ini) {
        if (online_original(gc, e.file)) continue;   // online play: left as the game has it
        std::string v = e.value, out;
        for (size_t i = 0; i < v.size();) {
            if (v.compare(i, 3, "{w}") == 0) { out += std::to_string(w); i += 3; continue; }
            if (v.compare(i, 3, "{h}") == 0) { out += std::to_string(h); i += 3; continue; }
            if (v.compare(i, 5, "{fov:") == 0) {
                size_t j = v.find('}', i);
                double base = atof(v.substr(i + 5, j - i - 5).c_str());
                double fov = 2 * atan(tan(base * M_PI / 360) * ((double)w / h) / (4.0 / 3.0)) * 180 / M_PI;
                char b[32];
                snprintf(b, sizeof b, "%.6f", fov);
                out += b;
                i = j + 1;
                continue;
            }
            out += v[i++];
        }
        std::string dst = saved_settings(gc, e.file, e.from, e.create);
        if (dst.empty()) continue;
        ini_set(dst, e.section, e.key, out);
    }
    log("fill screen: %ux%u for a %dx%d display", w, h, dw, dh);
}

// Files the game writes live in the save folder and are read from there from then on, so a mod that replaces one in
// the game folder (a settings file the game rewrites) would be ignored. At each start: for every saved file, what
// its game-folder counterpart looks like (size and date, or none) is remembered; if that has changed since (a mod
// put in or taken out), the saved copy goes and the game folder's file is read again, as on Windows.
static void drop_overridden_saves() {
    const std::string manifest = g_proc.save_dir + "/kiln_game_files.txt";
    std::map<std::string, std::string> before, now;
    {
        std::ifstream in(manifest);
        std::string line;
        while (std::getline(in, line)) {
            size_t t = line.find('\t');
            if (t != std::string::npos) before[line.substr(0, t)] = line.substr(t + 1);
        }
    }
    std::function<void(const std::string&)> walk = [&](const std::string& rel) {
        std::string dir = g_proc.save_dir + (rel.empty() ? "" : "/" + rel);
        DIR* d = opendir(dir.c_str());
        if (!d) return;
        std::vector<std::pair<std::string, bool>> items;
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == ".." || n.rfind("kiln_", 0) == 0 || n == "shadercache") continue;
            struct stat st;
            if (stat((dir + "/" + n).c_str(), &st) == 0) items.push_back({n, S_ISDIR(st.st_mode)});
        }
        closedir(d);
        for (auto& [n, is_dir] : items) {
            std::string r = rel.empty() ? n : rel + "/" + n;
            if (is_dir) { walk(r); continue; }
            std::string g = game_folder_path(r);
            struct stat st;
            std::string sig = !g.empty() && stat(g.c_str(), &st) == 0
                ? std::to_string((long long)st.st_size) + " " + std::to_string((long long)st.st_mtime) : "none";
            auto b = before.find(r);
            if (b != before.end() && b->second != sig) {
                log("game folder's %s changed (a mod?): using it instead of the saved copy", r.c_str());
                ::unlink((g_proc.save_dir + "/" + r).c_str());
                continue;
            }
            now[r] = sig;
        }
    };
    walk("");
    std::ofstream out(manifest, std::ios::trunc);
    for (auto& [r, sig] : now) out << r << '\t' << sig << '\n';
}

int kiln_start(const KilnStartInfo& si) {
    g_trace_imports = si.trace_imports;
    g_perf_overlay = si.perf_overlay != 0;
    if (!mem_init()) return 10;

    kiln::GameConfig gc;
    bool have_config = false;
    if (!si.config_path.empty()) {
        std::string err;
        if (!kiln::load_game_config(si.config_path, gc, err)) log("config: %s", err.c_str());
        else have_config = true;
    }
    // the exe, and for a game split over DLLs those too, placed where the recompiler put them
    std::vector<kiln::GameModule> mods;
    {
        std::string err;
        if (have_config) g_module_aliases = gc.module_aliases;
        if (have_config && gc.menus_by_recentring) cursor_menus_by_recentring();
        if (have_config && gc.render_thread) d3d9_use_render_thread(true);
        if (!kiln::load_game_modules(si.exe_path, have_config ? gc.modules : std::vector<std::string>{}, mods, err)) {
            log("cannot load the game: %s", err.c_str());
            return 11;
        }
    }
    const kiln::PeImage& pe = *mods[0].pe;

    g_proc.exe_path = si.exe_path;
    g_proc.game_dir = si.game_dir;
    g_proc.save_dir = si.save_dir;
    mkdir(si.save_dir.c_str(), 0755);
    size_t slash = si.exe_path.find_last_of('/');
    g_proc.exe_name = slash == std::string::npos ? si.exe_path : si.exe_path.substr(slash + 1);
    g_proc.image_base = pe.image_base();

    // the exe's place in the game folder (C:\Game), which is where the game starts
    std::string exe_dir_win = "C:\\Game";
    if (si.exe_path.compare(0, si.game_dir.size() + 1, si.game_dir + "/") == 0) {
        std::string rel = si.exe_path.substr(si.game_dir.size() + 1);
        for (auto& ch : rel) if (ch == '/') ch = '\\';
        g_proc.exe_rel = rel;
        size_t b = rel.find_last_of('\\');
        if (b != std::string::npos) exe_dir_win += "\\" + rel.substr(0, b);
    }
    // a mod: the game starts in the mod's folder, so its settings and scripts are the ones read
    if (have_config && !gc.work_dir.empty()) {
        std::string w = gc.work_dir;
        for (auto& ch : w) if (ch == '/') ch = '\\';
        log("mod: starting in %s", gc.work_dir.c_str());
        // and its folder stands in for the exe's (see mod_overlay)
        std::string ov = g_proc.exe_rel;
        for (auto& ch : ov) ch = ch == '\\' ? '/' : (char)tolower((unsigned char)ch);
        g_proc.mod_over = ov.substr(0, ov.find_last_of('/'));
        g_proc.mod_dir = gc.work_dir;
        set_current_dir("C:\\Game\\" + w);
    } else {
        set_current_dir(exe_dir_win);
    }
    drop_overridden_saves();
    if (have_config) {
        for (const auto& f : gc.skip_files) {
            std::string p = si.game_dir + "/" + f;
            for (auto& ch : p) { if (ch == '\\') ch = '/'; ch = (char)tolower((unsigned char)ch); }
            g_proc.skip_files.push_back(p);
        }
        if (gc.online) online_play(gc);
        if (gc.fill_height && !gc.fill_ini.empty()) fill_screen(gc);
        if (!gc.ini_replace.empty()) ini_replace(gc);
        for (const auto& e : gc.ini_set) {   // GameConfig::ini_set
            std::string dst = saved_settings(gc, e.file, e.from, e.create);
            if (dst.empty()) continue;
            ini_set(dst, e.section, e.key, e.value);
            log("settings: %s: [%s] %s=%s", e.file.c_str(), e.section.c_str(), e.key.c_str(), e.value.c_str());
        }
        if (!gc.registry.empty() || gc.runtime_code) registry_configure(gc.registry);
        if (!gc.host_aliases.empty()) winsock_host_aliases(gc.host_aliases);
        winsock_ws2_sockets(gc.ws2_sockets);
        user_folders_outside_game(gc.user_folders_outside_game);
        user32_show_sends_size(gc.show_sends_size);
        dinput_hide_pad(gc.no_dinput_pad);
        if (gc.steam_running) steam_running(gc.steam_app);
        g_runtime_code = gc.runtime_code;
        user32_create_sends_no_size(gc.create_sends_no_size);
        g_dll_thread_calls = gc.dll_thread_calls;
        g_stop_threads = gc.stop_threads;
        if (gc.cpu_count) set_cpu_count(gc.cpu_count);
        {
            std::vector<FirstOpenSet> rules;
            for (const auto& r : gc.first_open_set) rules.push_back({r.ext, r.when, r.set, r.repeat});
            files_first_open_set(rules);
        }
    }

    // map the images
    for (auto& m : mods) {
        const kiln::PeImage& im = *m.pe;
        memcpy(KMEM + im.image_base(), im.mapped(), im.size_of_image());
        mem_reserve(im.image_base(), im.image_base() + ((im.size_of_image() + 0xFFFFu) & ~0xFFFFu));
        GameMod gm;
        gm.info.file = m.file;
        gm.info.win_path = exe_dir_win + "\\" + m.file;
        gm.info.base = im.image_base();
        gm.info.size = im.size_of_image();
        gm.info.original_base = im.original_base();
        gm.pe = m.pe;
        for (const auto& e : im.exports()) {
            std::string ord = "#" + std::to_string(e.ordinal);
            if (!e.forward.empty()) {
                gm.forwards[ord] = e.forward;
                if (!e.name.empty()) gm.forwards[e.name] = e.forward;
                continue;
            }
            gm.exports[ord] = im.image_base() + e.rva;
            if (!e.name.empty()) gm.exports[e.name] = im.image_base() + e.rva;
        }
        g_game_mods.push_back(std::move(gm));
        log("mapped %s at %08X (%u bytes), entry %08X", m.file.c_str(), im.image_base(), im.size_of_image(), im.entry_va());
    }

    // host modules
    register_kernel32();
    register_user32();
    register_misc();
    register_d3d9();
    register_d3d10();
    register_d3dx9();
    register_d3dx9_shader(have_config && gc.id == "witcher-ee-gog");
    register_audio_input();
    register_fmod3();
    register_xaudio2();
    register_glu();
    register_winsock();
    register_gmotor_net();
    // a Delphi program (GameMaker 8's runner): what its run-time library and the VCL need (rt_vcl.cpp), which
    // replaces a few of the stand-ins above with working functions
    if (!mods.empty() && kiln::image_is_delphi(*mods[0].pe)) register_vcl();
    if (have_config && gc.gui) register_gui(gc.gui_w, gc.gui_h);
    if (have_config && gc.gui && gc.ddraw) { register_ddraw(); start_tap_menus(gc); }
    stall_watch_start();

    // imports: another of the game's modules' exports, or host functions
    for (auto& m : mods)
        for (const auto& im : m.pe->imports()) {
            std::string name = im.name.empty() ? "#" + std::to_string(im.ordinal) : im.name;
            uint32_t t = 0;
            if (const GameModuleInfo* g = game_module_named(im.dll)) {
                t = game_module_export(*g, name);
                if (!t) {
                    log("%s imports %s!%s, which isn't exported", m.file.c_str(), im.dll.c_str(), name.c_str());
                    t = resolve_import(im.dll, name);
                }
            } else t = resolve_import(im.dll, name);
            wr32(im.iat_va, t);
        }

    // the exe's static TLS, before the first thread is made
    {
        const uint8_t* h = pe.mapped();
        uint32_t lfanew, rva = 0;
        memcpy(&lfanew, h + 0x3C, 4);
        if (lfanew + 24 + 96 + 10 * 8 <= pe.size_of_image()) memcpy(&rva, h + lfanew + 24 + 96 + 9 * 8, 4);   // data directory 9
        if (rva) {
            uint32_t d = pe.image_base() + rva;
            if (rd32(d + 12) && rd32(rd32(d + 12))) log("the exe has TLS callbacks, which aren't run");
            static_tls_configure(rd32(d), rd32(d + 4), rd32(d + 16), rd32(d + 8));
        }
    }

    // PEB + command line
    g_proc.peb = galloc(0x1000, true);
    wr32(g_proc.peb + 0x08, pe.image_base());
    std::string cmd = "\"C:\\Game\\" + (g_proc.exe_rel.empty() ? g_proc.exe_name : g_proc.exe_rel) + "\"" + (si.args.empty() ? "" : " " + si.args);
    g_proc.cmdline_a = gstrdup(cmd);

    KCpu* c = cpu_new(8u << 20);
    bind_main_thread(c);
    if (!si.cheat_table.empty()) cheat_table_load(si.cheat_table);
    if (have_config) {
        {
            std::string want = "," + si.cheats + ",";
            for (auto& [id, ch] : gc.cheats)
                if (want.find("," + id + ",") != std::string::npos) {
                    for (auto& w : ch.writes) cheat_add(w.addr, w.size, w.value);
                    log("cheat on: %s", ch.name.c_str());
                }
        }
        if (gc.mode_addr) {
            touch_modes_configure(gc.mode_addr, gc.play_modes, gc.mode_size);
            menu_touch_configure(gc.highlight_cols);
            pause_configure(gc.pause_addr);
            log("touch: mode at %08X, %d gameplay modes", gc.mode_addr, (int)gc.play_modes.size());
        }
        if (gc.ach_count) {
            achievements_configure(gc.ach_array, gc.ach_stride, gc.ach_count, g_proc.save_dir);
            log("achievements: %u, table at %08X", gc.ach_count, gc.ach_array);
        }
        achievements_from_names(g_proc.save_dir);   // a Steam game's list from the app, when its config has none
        for (auto& [f, t] : gc.lock_alias) { cs_alias_add(f, t); log("lock %08X taken as %08X", f, t); }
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
    // the DLLs the exe imports from start now (DllMain, each after the DLLs it imports from); the rest start
    // when the game loads them, as on Windows (Unreal loads most of its DLLs by name, after setting itself up)
    if (mods.size() > 1) game_module_attach(g_game_mods[0].info, c);
    log("starting game");
    kpush(c, KRET_MAGIC);
    kiln_call(c, pe.entry_va());
    log("entry point returned eax=%08X", c->eax);
    return (int)c->eax;
}
