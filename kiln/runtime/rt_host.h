// PocketKiln runtime - internal host-side API shared by the Win32 replacement modules.
// SPDX-License-Identifier: MIT
#pragma once

#include "kiln_rt.h"

#include <cstdarg>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace kiln { struct GameConfig; }

namespace krt {

// ---------- logging ----------
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
extern bool g_perf_overlay; // FPS / timing overlay on screen (rt_d3d9.cpp)
void cheats_apply();
// Cheat Engine tables (rt_cheats.cpp)
bool cheat_table_load(const std::string& path);
std::string cheat_table_json();
std::string cheat_table_set(int idx, const std::string& value, int hold);
void cheat_table_apply();
// one-shot writes ("addr:size:value,..."), made once the condition ("addr:size:value" or "") holds: a level select
void warp_request(const std::string& writes, const std::string& when);
void screen_size_for_taps(float* w, float* h);   // rt_dxvk9.cpp: the screen taps are mapped from
void touch_modes_configure(uint32_t addr, const std::vector<uint32_t>& play, uint32_t size = 2);
extern "C" int kiln_in_menu();
void menu_touch_configure(const std::vector<uint32_t>& highlight_cols);
void pause_configure(uint32_t addr);
extern "C" int kiln_is_paused();
void achievements_configure(uint32_t table, uint32_t stride, uint32_t count, const std::string& save_dir);
extern "C" int kiln_poll_achievement();
bool achievements_enabled();
int achievement_index(uint32_t name_ptr);   // -1 if not one of the game's achievements
bool achievement_unlocked(int i);
void achievement_unlock(int i);
// Steam API names (rt_achieve.cpp): the app's list order, and stats/achievements kept in steam_stats.txt
void set_achievement_names(const std::vector<std::string>& names);
void achievements_from_names(const std::string& save_dir);
bool steam_ach_get(const std::string& api);
void steam_ach_set(const std::string& api);
void steam_ach_clear(const std::string& api);
bool steam_stat_get(const std::string& name, std::string& value);
void steam_stat_set(const std::string& name, const std::string& value);
void steam_stats_store();
std::vector<std::string> achievement_names();
// static TLS (rt_core.cpp) and the TLS slot kept for it (rt_kernel32.cpp)
void static_tls_configure(uint32_t start, uint32_t end, uint32_t zero_fill, uint32_t index_va);
int tls_reserve_slot();
void cs_alias_add(uint32_t from, uint32_t to);   // critical sections taken as one (rt_kernel32.cpp)
// time this thread spent in runtime calls since the last call: [0] other [1] rendering [2] audio [3] waiting
void perf_take(double secs[4], uint32_t calls[4]);
void perf_log_top(uint32_t frames, int n);     // writes the enabled cheat values (called once per presented frame)
void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
extern int g_trace_imports; // 1 = log every import call

// ---------- guest memory ----------
bool mem_init();
uint32_t galloc(uint32_t size, bool zero = false);   // 16-byte aligned, 0 on failure
void mem_reserve(uint32_t lo, uint32_t hi);          // keeps the heap out of [lo, hi) (where the game's modules are)
void gfree(uint32_t p);
uint32_t grealloc(uint32_t p, uint32_t size);
uint32_t gsize(uint32_t p);
uint32_t gsize_requested(uint32_t p);   // the size the block was asked for (what HeapSize reports)
void dump_guest_ring();   // the last guest functions entered (crash reports)
inline uint8_t* hptr(uint32_t a) { return KMEM + a; }
std::string gstr(uint32_t a, size_t max = 4096);          // read guest char*
const size_t GSTR_ALL = 0x10000000;                       // (as max: the whole string, however long)
std::u16string gwstr(uint32_t a, size_t max = 4096);      // read guest wchar_t*
std::string gwstr_utf8(uint32_t a, size_t max = 4096);
void gputs(uint32_t a, const std::string& s);              // write NUL-terminated
void gputws(uint32_t a, const std::u16string& s);
uint32_t gstrdup(const std::string& s);

// ---------- host functions callable from the guest ----------
using HostFn = void (*)(KCpu*);
uint32_t reg_thunk(const std::string& name, HostFn fn); // returns guest thunk address
void user_folders_outside_game(bool on);   // rt_more.cpp: where Windows' user folders are reported
bool user_folders_outside();
void reg_import(const char* dll, const char* name, HostFn fn);
// A Windows function that only needs an answer: pops [nargs] arguments (stdcall) and returns [value]
void reg_import_stub(const char* dll, const char* name, int nargs, uint32_t value);
// an import that is data (a variable), size bytes of zeroed guest memory
void reg_data_import(const char* dll, const char* name, uint32_t size);
uint32_t resolve_import(const std::string& dll, const std::string& name);   // thunk address (stub if missing)
uint32_t resolve_import_optional(const std::string& dll, const std::string& name); // 0 if missing

// stdcall argument access / return
inline uint32_t arg(KCpu* c, int n) { return rd32(c->esp + 4 + 4 * n); }
inline void ret(KCpu* c, int nargs, uint32_t v) { c->eax = v; c->esp += 4 + 4 * nargs; }
inline void ret_cdecl(KCpu* c, uint32_t v) { c->eax = v; c->esp += 4; }
inline float argf(KCpu* c, int n) { float f; uint32_t v = arg(c, n); memcpy(&f, &v, 4); return f; }

// call a guest function from the host (stdcall/cdecl args pushed right to left)
uint32_t call_guest(KCpu* c, uint32_t fn, std::initializer_list<uint32_t> args, bool cdecl_ = false);
// RaiseException brackets its handler calls with these so a jump to a catch continuation can unwind the host stack
void seh_dispatch_begin();
void seh_dispatch_end();

// ---------- COM-style objects living in guest memory ----------
struct ComMethod {
    const char* name;
    int nargs;      // including `this`
    HostFn fn;      // nullptr = log + return default
    uint32_t def = 0;
};
struct ComClass {
    std::string name;
    std::vector<ComMethod> methods;
    uint32_t vtbl = 0; // guest address, built lazily
};
uint32_t com_new(ComClass& cls, void* host, uint32_t extra_bytes = 0);
void* com_host(uint32_t obj);           // host object registered for a guest object
void com_set_host(uint32_t obj, void* host);
// generic IUnknown handlers usable in method tables
void com_addref(KCpu* c);
void com_release(KCpu* c);
uint32_t com_refcount(uint32_t obj);

// ---------- threads / CPU ----------
KCpu* cpu_new(uint32_t stack_size);
KCpu* cpu_current();
uint32_t create_thread(uint32_t start, uint32_t param, bool suspended, uint32_t* tid);
[[noreturn]] void exit_thread(uint32_t code);   // ends the calling thread, as ExitThread does
uint32_t resume_thread(uint32_t handle);  // returns the previous suspend count
uint32_t suspend_thread(uint32_t handle);

// ---------- handles ----------
struct KObject {
    virtual ~KObject() = default;
    virtual bool wait(uint32_t ms) { (void)ms; return true; } // true = signalled
    // the game closed its last handle; objects still in use (a running thread) free themselves later
    virtual void release() { delete this; }
};
uint32_t handle_new(KObject* o);
KObject* handle_get(uint32_t h);
void handle_close(uint32_t h);

// ---------- process info ----------
struct Process {
    std::string exe_path;     // host path of the game exe
    std::string game_dir;     // host directory (current directory at start)
    std::string save_dir;     // host directory for user data
    std::string exe_name;     // e.g. "Sonic Adventure DX.exe"
    std::string exe_rel;      // the exe's path under the game folder, Windows style (e.g. Content\System\Swat4.exe)
    // a mod that's on: its System folder ("sef/system") overlays the exe's ("contentexpansion/system"), lower case
    std::string mod_dir, mod_over;
    uint32_t image_base = 0;
    uint32_t cmdline_a = 0, cmdline_w = 0;
    uint32_t peb = 0;
    uint32_t main_hwnd = 0;
    std::vector<std::string> skip_files;   // host paths (lower case) of game files treated as missing
};
extern Process g_proc;
// the resolution the game was set to fill the screen with (0 if none), offered among the display modes
extern uint32_t g_fill_w, g_fill_h;

// last error (per thread)
void set_last_error(uint32_t e);
uint32_t get_last_error();

// filesystem: map a Windows path to a host path (case-insensitive lookup)
std::string host_path(const std::string& winpath, bool for_create = false);
// the game folder's own file for a path relative to it ("Content/System/x.ini"), ignoring saved copies; "" if none
std::string game_folder_path(const std::string& rel);

// The game's own modules (a game split over an exe and DLLs, recompiled together; rt_start.cpp)
struct GameModuleInfo {
    std::string file;      // e.g. Core.dll
    std::string win_path;  // e.g. C:\Game\Content\System\Core.dll
    uint32_t base = 0, size = 0;
    uint32_t original_base = 0;   // where the file asks to be (tables of addresses made on Windows use it)
};
const GameModuleInfo* game_module_named(const std::string& name);   // by file name, any case, ".dll" optional
const GameModuleInfo* game_module_at(uint32_t base);
bool game_has_modules();                       // the game is split over its own DLLs
std::vector<GameModuleInfo> game_modules();    // the exe and its DLLs (empty for a game that is one exe)
bool runtime_has_dll(const std::string& dll);
bool import_is_failing_stub(const std::string& dll, const std::string& name);   // a stand-in that only returns an error HRESULT  // the runtime provides functions for this system DLL
uint32_t game_module_export(const GameModuleInfo& m, const std::string& name);   // "#n" for an ordinal; 0 if none
// Starts a game DLL (DllMain, DLL_PROCESS_ATTACH) the first time it's loaded, after the game DLLs it imports from
void game_module_attach(const GameModuleInfo& m, KCpu* c);
void set_current_dir(const std::string& win);

// module registration (called from rt_start)
void register_kernel32();
void register_user32();
void register_misc();
bool run_apcs(KCpu* c);   // rt_kernel32.cpp: runs the thread's queued I/O completion routines
void set_cpu_count(uint32_t n);   // rt_kernel32.cpp: GameConfig::cpu_count (before the game starts)
// rt_core.cpp: threads another thread can stop (GameConfig::stop_threads)
extern bool g_stop_threads;
bool stop_threads_on();
uint32_t thread_dup_current();
bool thread_exit_code(uint32_t h, uint32_t* code);
bool thread_context(uint32_t h, uint32_t ctx);
void user32_create_sends_no_size(bool on);   // rt_user32.cpp: GameConfig::create_sends_no_size
extern bool g_runtime_code;         // rt_core.cpp: GameConfig::runtime_code (unknown code addresses are interpreted)
void steam_running(uint32_t app);   // rt_misc.cpp: GameConfig::steam_running (before the game starts)
uint32_t steam_client_interface(uint32_t app);
void steam_post(int id, const void* data, size_t size);   // rt_misc.cpp: a callback for SteamAPI_RunCallbacks   // rt_steam.cpp: the stand-in ISteamClient
void register_d3d9();
void register_vcl();    // rt_vcl.cpp: Delphi programs
struct BuiltinGlyph { int w, h, xoff, yoff; float advance; const uint8_t* coverage; int ascent, descent; };
bool builtin_glyph(int height, bool bold, uint32_t codepoint, BuiltinGlyph* out);   // rt_gui.cpp: the built-in font (Arimo)
void register_d3d10();
void d3d10_capture(const char* dir);   // the app's "Capture a frame" (rt_d3d10.cpp)   // rt_d3d10.cpp: Direct3D 10 and DXGI
void register_audio_input();
void register_fmod3();   // rt_fmod3.cpp
void register_xaudio2();   // rt_xaudio2.cpp
void register_glu();   // rt_glu.cpp
void register_gui(int screen_w, int screen_h);
void register_gdi_only();   // rt_gui.cpp: gdi32 without the windows
// rt_gui.cpp, for DirectDraw (rt_ddraw.cpp)
void gui_set_fullscreen(bool (*src)(uint32_t* screen, int w, int h));
void gui_set_screen_size(int w, int h);
void gui_set_screen_bpp(int bpp);
void gui_frame_ready();
void gui_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
uint32_t gui_surface_dc(uint32_t bits, int w, int h, int bpp, int stride, const uint32_t* pal, uint32_t rmask, uint32_t gmask, uint32_t bmask);
void gui_surface_dc_release(uint32_t hdc);
void register_ddraw();   // rt_ddraw.cpp
bool ddraw_pixel(int x, int y, uint32_t* rgb);   // the screen's colour at a point (0xRRGGBB), false before a mode is set
// keys: the player's, and those pressed for them (rt_tapmenu.cpp, tapping menus)
bool key_held(int vk);
void key_inject(int vk, bool down);
void start_tap_menus(const kiln::GameConfig& gc);   // rt_tapmenu.cpp
// rt_cdaudio.cpp: MCI cdaudio devices, playing the CD's audio tracks (cdda.toc in the game folder)
uint32_t cdaudio_open(uint32_t flags, uint32_t open_parms, uint32_t id);
bool cdaudio_is(uint32_t dev);
uint32_t cdaudio_command(uint32_t msg, uint32_t flags, uint32_t parms);
void cdaudio_poll();   // rt_gui.cpp: GameConfig::gui
void audio_start();      // rt_dsound.cpp: the software mixer, started once
void audio_add_source(void (*fn)(float* lr, int frames));   // mixed into the output (stereo, 44.1 kHz)
void register_winsock();
void register_gmotor_net();   // rt_netstub.cpp
void window_fit_mode(uint32_t hwnd, int w, int h);   // rt_user32.cpp
void cursor_menus_by_recentring();   // rt_user32.cpp: GameConfig::menus_by_recentring
void d3d9_use_render_thread(bool on);   // rt_d3d9.cpp: GameConfig::render_thread
void window_fit_windowed(uint32_t hwnd, int w, int h);   // rt_user32.cpp: only when the shapes differ
void winsock_host_aliases(const std::map<std::string, std::string>& a);
void registry_configure(const std::map<std::string, std::string>& values);   // rt_misc.cpp: GameConfig::registry
// GameConfig::first_open_set, as plain data: file ending, the Key="value" lines that must hold, the ones to set
struct FirstOpenSet { std::string ext; std::vector<std::pair<std::string, std::string>> when, set; bool repeat = false; };
void files_first_open_set(const std::vector<FirstOpenSet>& rules);
void user32_show_sends_size(bool on);   // GameConfig::show_sends_size
void dinput_hide_pad(bool on);          // GameConfig::no_dinput_pad
void winsock_ws2_sockets(bool on);   // GameConfig::ws2_sockets (before register_winsock)
void winsock_async_poll();            // WSAAsyncSelect: posts the sockets' window messages (from the message pump)
void post_window_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);   // as PostMessage
uint32_t vk_char(uint32_t vk, bool shift);   // a US keyboard punctuation key's character (0: none)

// time
double now_seconds();
// The game's view of the mouse: motion from the player (touch drags on the phone) moves a cursor kept inside the game's
// window (GetCursorPos) and is also handed, once, to whoever reads raw motion (DirectInput).
struct MouseMotion { int dx = 0, dy = 0, wheel = 0; uint32_t buttons = 0; };
MouseMotion mouse_take_motion();
void mouse_cursor(int* x, int* y);
uint32_t mouse_buttons();
int mouse_take_wheel_msgs();

} // namespace krt
