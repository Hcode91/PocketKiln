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
K64* cur();                       // this thread's guest CPU

// ---------- threads ----------
struct ThreadInfo;
uint64_t teb_of_current();
uint32_t current_tid();
void set_last_error(uint32_t e);
uint32_t last_error();
// Starts a guest thread running fn(param); returns its id. The handle is managed by kernel32.
uint32_t start_thread(uint64_t fn, uint64_t param, bool suspended, struct ThreadObj* obj);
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
// Steam achievements (k64_steam.cpp): the game's API names in list order, set before run_game
void set_achievement_names(const std::vector<std::string>& names);
void register_steam(const std::string& save_dir);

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

int run_game(const std::string& exe, const std::string& game_dir, const std::string& save_dir);

} // namespace k64
