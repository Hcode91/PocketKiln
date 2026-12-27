// PocketKiln 64-bit runtime - host-side API shared by the Windows replacement modules.
// SPDX-License-Identifier: MIT
#pragma once

#include "k64_rt.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

namespace k64 {

// ---------- logging ----------
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log_set_file(const char* path);
extern int g_trace_imports;          // KILN_TRACE=1: log every import call

// ---------- process ----------
struct Process {
    std::string exe_path;        // host path of the game's .exe
    std::string game_dir;        // host folder holding it
    std::string save_dir;        // host folder for everything the game writes
    std::string exe_name;        // e.g. NO-SKIN_Ver1.exe
    std::string exe_rel;         // path under C:\Game with '\', e.g. KingOfRetail\Binaries\Win64\KingOfRetail-Win64-Shipping.exe
    uint64_t image_base = 0, image_size = 0, entry = 0;
    uint64_t peb = 0;
    std::wstring cmdline;
};
extern Process g_proc;

// ---------- host functions callable from game code ----------
using HostFn = void (*)(K64*);
void reg_import(const char* dll, const char* name, HostFn fn);    // dll name case-insensitive, name "#n" for ordinals
HostFn find_import(const std::string& dll, const std::string& name);
uint64_t make_thunk(const std::string& name, HostFn fn);          // an address game code can call
bool is_thunk(uint64_t a);

// Win64 calling convention
inline uint64_t arg(K64* c, int n) { return n < 4 ? c->r[n == 0 ? 1 : n == 1 ? 2 : n == 2 ? 8 : 9] : m64(c->r[4] + 8 + 8 * n); }
inline double farg(K64* c, int n) { return c->x[n].fd[0]; }
inline float fargf(K64* c, int n) { return c->x[n].f[0]; }
inline void ret(K64* c, uint64_t v) { c->r[0] = v; }
inline void retf(K64* c, double v) { c->x[0].fd[0] = v; }

// Calls game code at [fn] with up to 8 integer arguments on the current thread; returns RAX.
uint64_t call_guest(uint64_t fn, std::initializer_list<uint64_t> args);
uint64_t call_guest_sysv(uint64_t fn, std::initializer_list<uint64_t> args);   // a PS5 game's functions (SysV order)
extern bool g_ps5;                                                            // the game is a PS5 one
K64* cur();                       // this thread's guest CPU

// ---------- threads ----------
struct ThreadInfo;
uint64_t teb_of_current();
uint32_t current_tid();
void set_last_error(uint32_t e);
uint32_t last_error();
// Starts a guest thread running fn(param); returns its id. The handle is managed by kernel32.
uint32_t start_thread(uint64_t fn, uint64_t param, bool suspended, struct ThreadObj* obj);
uint32_t start_thread_sysv(uint64_t fn, uint64_t arg, uint64_t stack_size, std::function<void()> started,
                           std::function<void(uint64_t)> done);   // a PS5 game's thread
[[noreturn]] void exit_current_thread64(uint64_t code);           // pthread_exit
[[noreturn]] void exit_current_thread(uint32_t code);
// SuspendThread / ResumeThread by thread id: the previous suspend count, or -1 if there's no such thread; and a
// thread's guest registers (while it's suspended, they hold still)
int thread_suspend(uint32_t tid);
int thread_resume(uint32_t tid);
K64* thread_cpu(uint32_t tid);
// Runs [body] on a new game thread (it may call game code with call_guest).
void start_host_thread(std::function<void()> body);

// ---------- strings ----------
std::string gstr(uint64_t a, size_t max = 1 << 20);
std::u16string gwstr(uint64_t a, size_t max = 1 << 20);
std::string utf16_to_utf8(const std::u16string& s);
std::u16string utf8_to_utf16(const std::string& s);
inline std::string gwstr8(uint64_t a) { return a ? utf16_to_utf8(gwstr(a)) : std::string(); }
// writes s (NUL-terminated) into a buffer of cap characters; returns characters written without the NUL,
// or the size needed (with the NUL) if it doesn't fit
uint64_t put_str(uint64_t buf, uint64_t cap, const std::string& s);
uint64_t put_wstr(uint64_t buf, uint64_t cap, const std::u16string& s);

// ---------- kernel objects (HANDLEs) ----------
struct KObject {
    virtual ~KObject() = default;
    virtual bool wait(uint32_t ms) { (void)ms; return true; }   // true if signalled
    std::atomic<int> refs{1};
};
uint64_t handle_new(KObject* o);
KObject* handle_get(uint64_t h);
void handle_close(uint64_t h);
template <typename T> T* handle_as(uint64_t h) { return dynamic_cast<T*>(handle_get(h)); }

// ---------- files ----------
std::string host_path(const std::string& winpath, bool for_create = false);
std::string win_cwd();

// ---------- memory ----------
uint64_t vmalloc(uint64_t size);            // page-aligned, zeroed
uint64_t local_alloc(uint64_t size, bool zero);   // from the process heap: freed with LocalFree or HeapFree
bool stack_region_at(uint64_t a, uint64_t* guard, uint64_t* lo, uint64_t* hi);   // a thread's guest stack and its guard page
void vmfree(uint64_t p);

// ---------- COM ----------
// A COM object is a guest-visible pointer to a vtable of thunks; [host] points at the C++ object.
struct ComObj {
    uint64_t vtbl;
    void* host;
    std::atomic<uint32_t> refs;
};
uint64_t com_vtable(const std::string& iface, std::initializer_list<std::pair<const char*, HostFn>> methods);
uint64_t com_new(uint64_t vtbl, void* host);
template <typename T> T* com_host(uint64_t obj) { return obj ? (T*)((ComObj*)(uintptr_t)obj)->host : nullptr; }
void com_addref(K64* c);      // IUnknown::AddRef
void com_release_noop(K64* c);
uint32_t com_release(uint64_t obj);

// Registration hooks of each module
void register_kernel32();
void register_user32();
void register_misc();
void register_d3d11();
void register_winmore();
HostFn steam_api_function(const std::string& name);
std::string d3d_perf_take();
void set_thread_name(uint32_t tid, const std::string& name);
extern std::atomic<uint64_t> g_exceptions_raised;
void k64_import_jumped_out();
std::vector<std::pair<uint64_t, uint64_t>> k64_committed_ranges();   // VirtualAlloc'd memory that's committed   // RtlUnwindEx is jumping back into game code: the thread is no longer in an import   // RaiseException calls (C++ throws included), k64_seh.cpp   // for thread reports (k64_core.cpp)   // time spent in Direct3D work since the last call, for the log (k64_d3d11.cpp)   // steam_api64.dll functions made on request (k64_winmore.cpp)
extern bool g_runtime_code;        // the game makes code as it runs (it has Mono): k64_interp.cpp
extern bool g_vr;                  // a VR game, played without a headset: k64_openvr.cpp
void register_openvr();
void register_mono();             // k64_mono.cpp: what Unity's Mono asks for
void register_seh();              // k64_seh.cpp: RaiseException, RtlUnwindEx and stack unwinding
void seh_enable(bool on);         // exceptions are dispatched (games built with resume points: those split over DLLs)
void set_key_messages(bool on);     // user32: platform keys as WM_KEYDOWN/WM_KEYUP/WM_CHAR (Unreal Engine 4)
void set_mouse_messages(bool on);   // user32: the mouse (touch) as window messages, for games that read it so (Unity)   // k64_winmore.cpp: the registry, known folders, COM basics, Steam not running
// Steam achievements (k64_steam.cpp): the game's API names in list order, set before run_game
void set_achievement_names(const std::vector<std::string>& names);
void register_steam(const std::string& save_dir);
void steam_unlocked(const std::string& api);
std::string describe_handle(uint64_t h);   // for the stall report
void frame_shown();   // a frame went to the screen (for the stall report)
// The DXVK renderer (k64_dxvk.cpp): on when KILN_RENDERER=dxvk and libkilndxvk.so loads
bool dxvk_enabled();
bool dxvk_owns(uint64_t addr);            // a DXVK function (a method the game called through a DXVK object)
void dxvk_call(K64* c, uint64_t fn);      // calls it with the game's arguments (the caller pops the return address)
void* dxvk_symbol(const char* name);

// Runs the game: maps the exe, sets up the process and the main thread, calls its entry point.
// GameMaker games: recognising what's under a touch (k64_d3d11.cpp)
struct GmTouchHit { std::string sprite; int frame; bool flipped; };
std::vector<GmTouchHit> gm_touch_hits(float x, float y);
// what a tap at screen (x, y) presses: L R U D, A to confirm (in order), or "" for nothing
std::string gm_touch_tap(float x, float y);
// Touch prompts: the game's button prompt sprites, its controls screen sprite and the touch controls listed there
// (what you do, what it does); and whether the player is on touch (prompts replaced) or a controller.
void gm_touch_ui(const std::vector<std::string>& prompts, const std::string& controls_sprite,
                 const std::vector<std::pair<std::string, std::string>>& lines);
void gm_touch_mode(bool on);
}
namespace kiln::gm { struct SpriteFrame; }
namespace k64 {
void gm_touch_load(const std::vector<kiln::gm::SpriteFrame>& frames);

// A game split over an exe and DLLs (Unity): the DLLs to load with it, as the game's config lists them; set before run_game
void set_game_dlls(const std::vector<std::string>& dlls);
// The game's own modules (exe and DLLs): by name (0 if it isn't one, or isn't loaded yet); loading one (running its
// DllMain, after the modules it imports); the one holding an address; its file in the game folder; an export
uint64_t game_module(const std::string& name);
uint64_t game_module_load(const std::string& name);
uint64_t game_module_at(uint64_t addr);
std::string game_module_file(uint64_t base);
uint64_t game_module_size(uint64_t base);
uint64_t game_module_export(uint64_t base, const std::string& name);
// the RUNTIME_FUNCTION covering pc in the game's modules (0 if none), and the module's base
uint64_t lookup_function_entry(uint64_t pc, uint64_t* image_base);

int run_game(const std::string& exe, const std::string& game_dir, const std::string& save_dir);

} // namespace k64
