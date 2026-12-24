// PocketKiln - game config (games/*.json) reader
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <map>
#include <array>
#include <string>
#include <vector>

namespace kiln {

struct GameConfig {
    std::string id, title, platform, exe, sha1;
    std::vector<uint32_t> extra_entries;
    // A game split over DLLs: the ones recompiled with the exe, in the order they're placed (file names in the
    // exe's folder). Empty for a single-exe game.
    std::vector<std::string> modules;
    // DLL names a module stands in for (lower case, e.g. "msvcrt.dll" -> "msvcr71.dll": a DLL built against the
    // system C runtime uses the game's own one, which exports the same functions)
    std::map<std::string, std::string> module_aliases;
    std::map<uint32_t, std::string> hle;            // guest function -> runtime replacement name
    std::map<std::string, uint32_t> tasks;          // task-system parameters (see rt_fiber.cpp)
    struct CheatWrite { uint32_t addr; uint32_t size; uint32_t value; };
    struct Cheat { std::string name; std::vector<CheatWrite> writes; };
    std::map<std::string, Cheat> cheats;            // id -> memory values held every frame while enabled
    // Touch controls: the game's mode variable (16-bit) and the mode values that are gameplay. Other values
    // (title screens, menus, movies) get tap / swipe controls instead of the stick and camera.
    uint32_t mode_addr = 0;
    uint32_t mode_size = 2;   // bytes read at mode_addr (2, or 4 for a pointer that's set while a menu is open)
    std::vector<uint32_t> play_modes;
    std::vector<uint32_t> highlight_cols;  // vertex colours (ARGB) of the menu highlights, for tapping menu items
    uint32_t pause_addr = 0;               // 32-bit value that is non-zero while the game's pause menu is open
    // "lock_alias": pairs of critical sections (guest addresses) taken as one lock
    std::vector<std::pair<uint32_t, uint32_t>> lock_alias;
    // Achievements: the game's table of achievement records (SetAchievement is handed a pointer into it)
    // and the number of achievements; their names live in the app.
    uint32_t ach_array = 0, ach_stride = 0, ach_count = 0;
    // Game files treated as missing (paths in the game folder), e.g. logo movies the game skips when they're gone
    std::vector<std::string> skip_files;
    // Filling the screen: the height the game renders at, and the settings (in the game's ini files, written to the
    // save folder's copies at each start) that give it the screen's shape. Values may use {w}, {h} (the resolution)
    // and {fov:N} (a 4:3 horizontal field of view N widened to the screen's shape).
    // from: the file the game makes it from, if it isn't there yet; create: if neither is there, start it empty
    // (a settings file the game writes itself on its first start)
    struct IniSet { std::string file, section, key, value, from; bool create = false; };
    // where the game starts, if not in its exe's folder (a mod's System folder: "SEF/System"); set by the app
    std::string work_dir;
    // "menus_by_recentring": the game hides the pointer and draws its own, and puts the pointer back in the middle on
    // every frame of gameplay (it looks with the mouse): the touch controls take frames without that as a menu
    // "render_thread": Direct3D 9's GL calls are played on a drawing thread of their own, so the driver's work for a
    // frame overlaps the game's work on the next (runtime/gl_thread.h)
    bool render_thread = false;
    bool menus_by_recentring = false;
    uint32_t fill_max_width = 0;   // if wider, narrower and shorter instead (same shape)
    uint32_t fill_height = 0;
    std::vector<IniSet> fill_ini;
    // text replaced in a game's settings file at each start (in the save folder's copy): "file", "from", "to"
    struct IniReplace { std::string file, from, to; };
    std::vector<IniReplace> ini_replace;
    // settings set in a game's ini files (the save folder's copies) at each start: as fill_screen's entries, but always
    std::vector<IniSet> ini_set;
    // host names looked up as others ("swat4.master.gamespy.com" -> a community master server's address), like
    // lines in a Windows hosts file: for online services whose own servers are gone
    std::map<std::string, std::string> host_aliases;
    // "registry": { "HKLM\\Software\\Company\\Game\\Value": "text" }: values the game's installer would have written
    // (strings; "dword:N" for a REG_DWORD; a key is there when one of its values is). Keys are matched in any case.
    std::map<std::string, std::string> registry;
    // "ws2_sockets": true: ws2_32's sockets are real, for a game whose own networking (even single player: GTR2 runs
    // a local session) uses ws2_32. Without it they fail, which in-game advert clients (SWAT 4's) need.
    bool ws2_sockets = false;
    // "user_folders_outside_game": true: Windows' user folders (My Documents, AppData...) are reported under C:\Users
    // instead of inside the game's own folder. GameMaker's runner takes a path inside the game's folder for one of the
    // game's own files and moves what's written there into its save folder, so a save folder inside the game's folder
    // was written to a second copy of its path, and never read back.
    bool user_folders_outside_game = false;
    // "show_sends_size": true: ShowWindow sends WM_SIZE when it shows, maximizes or restores the window, as Windows
    // does. For games that size their interface there (The Witcher); off by default so other games see no change.
    bool show_sends_size = false;
    // "no_dinput_pad": true: DirectInput EnumDevices skips the virtual game controller. For games that read both
    // XInput and DirectInput at once (Sonic Adventure DX), where the same button fires two actions simultaneously.
    bool no_dinput_pad = false;
    // "gui": { "screen": [800, 600] }: the game draws with GDI in ordinary windows and dialog boxes (no Direct3D):
    // PocketKiln's own windows, dialogs, GDI drawing and text (rt_gui.cpp) take over user32 and gdi32, on a screen
    // of this size
    bool gui = false;
    int gui_w = 800, gui_h = 600;
    // "gui": { "ddraw": true }: DirectDraw (rt_ddraw.cpp) for a game that draws through it; without it
    // DirectDrawCreate fails, and games that can draw with GDI instead do so
    bool ddraw = false;
    // "gui": { "tap_menus": [...], "tap_skip": {...} }: tapping a 2D game's menus (rt_tapmenu.cpp). Each menu is its
    // items' rectangles (screen pixels), the colour its highlighted item is drawn in, and the keys (Windows virtual
    // keys) that move to the previous and next item and choose. A tap on an item finds the highlighted one by that
    // colour, steps to the tapped one and chooses it. A tap elsewhere presses tap_skip's key (splash screens, "press
    // start"), unless every one of its "unless" points has its colour (the game is being played).
    // ("marks": where to look for the highlight colour, item by item, when it isn't the whole item)
    // ("others": the colour the other items are drawn in, and how many such pixels the marks must have in all, so a
    // lone patch of the highlight colour elsewhere, such as a title's "press start", isn't taken for the menu)
    struct TapMenu {
        std::vector<std::array<int, 4>> items, marks;
        uint32_t rgb = 0, others_rgb = 0;
        int tol = 6, min = 20, prev = 0, next = 0, ok = 0, others_tol = 8, others_min = 0;
        std::vector<int> oks;   // "oks": an item's own key in place of ok (0: ok)
        bool again = false;     // "again": a tap moves to the item; a tap on the highlighted item presses its key
    };
    std::vector<TapMenu> tap_menus;
    int tap_skip_key = 0;
    std::vector<std::array<int, 6>> tap_skip_unless;   // x, y, r, g, b, tolerance
    // "first_open_set": settings changed in a game's own save files (Key="value" lines, as gMotor2's .PLR profiles
    // have) once per file: the first time the game opens it for reading, and only if every "if" line still has its
    // value (the game's defaults). Each file is then listed in the save folder's kiln_first_open_set.txt and left
    // alone after that, so a player who changes those settings back keeps them.
    struct FirstOpenSet {
        std::string ext;                                        // files whose names end so (".plr"), any case
        std::vector<std::pair<std::string, std::string>> when;  // key -> value each must have
        std::vector<std::pair<std::string, std::string>> set;   // key -> new value
        bool repeat = false;   // applied whenever the "if" lines hold, each time the file is read, not just once
    };
    std::vector<FirstOpenSet> first_open_set;
    // "online_play": { "original_files": [...] }: settings files online servers check against their own copy. With
    // "online" on (set by the app, the game page's Online play switch) these are left as the game has them: the
    // runtime's changes to them (fill_screen) are skipped and its earlier changed copies dropped.
    std::vector<std::string> online_original_files;
    bool online = false;
    // "steam_running": true: steam_api.dll reports Steam running and signed in (for a game that quits without it);
    // "steam_app": its Steam app id, which the game may ask for
    bool steam_running = false;
    uint32_t steam_app = 0;
    // "runtime_code": true: the game makes x86 code as it runs (an old Unity game: Mono's JIT). Calls to addresses
    // no recompiled function starts at are run by the runtime's interpreter (rt_x86interp.cpp), not an error.
    bool runtime_code = false;
    // "create_sends_no_size": true: CreateWindowEx doesn't send WM_SIZE for a window made hidden (Windows sends it
    // when the window is first shown). Unity's player resizes its graphics device on WM_SIZE, before it has one.
    bool create_sends_no_size = false;
    // "dll_thread_calls": true: the game's own DLLs are told of each new thread and of its end (DllMain with
    // DLL_THREAD_ATTACH / DETACH), as Windows does. Mono's garbage collector learns of threads that way.
    bool dll_thread_calls = false;
    // "stop_threads": true: SuspendThread really stops another thread (at its next safe point), GetThreadContext
    // gives its registers, GetExitCodeThread says whether it still runs, and a duplicated "current thread" handle
    // works from other threads. A garbage collector that stops the world (Mono's) needs all four.
    bool stop_threads = false;
    // "cpu_count": the number of processors GetSystemInfo reports (default 1). Devil May Cry 4 takes a buggy
    // single-core loading path with 1 (it crashes on the first mission's character models)
    uint32_t cpu_count = 0;
};

bool load_game_config(const std::string& path, GameConfig& out, std::string& err);
bool parse_game_config(const std::string& text, GameConfig& out, std::string& err);

} // namespace kiln
