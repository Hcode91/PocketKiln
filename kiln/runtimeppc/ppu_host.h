// PocketKiln PS3 runtime - the host side shared by the LV2 kernel, the HLE modules and the runner: guest memory,
// PPU threads, kernel objects and the import table.
// SPDX-License-Identifier: MIT
#pragma once
#include "ppu_rt.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ps3 {

// ---- error codes (CELL_* / LV2) ----
enum : uint32_t {
    CELL_OK = 0,
    CELL_EAGAIN = 0x80010001, CELL_EINVAL = 0x80010002, CELL_ENOSYS = 0x80010003, CELL_ENOMEM = 0x80010004,
    CELL_ESRCH = 0x80010005, CELL_ENOENT = 0x80010006, CELL_ENOEXEC = 0x80010007, CELL_EDEADLK = 0x80010008,
    CELL_EPERM = 0x80010009, CELL_EBUSY = 0x8001000A, CELL_ETIMEDOUT = 0x8001000B, CELL_EABORT = 0x8001000C,
    CELL_EFAULT = 0x8001000D, CELL_ESTAT = 0x8001000F, CELL_EALIGN = 0x80010010, CELL_EKRESOURCE = 0x80010011,
    CELL_EISDIR = 0x80010012, CELL_ECANCELED = 0x80010013, CELL_EEXIST = 0x80010014, CELL_EISCONN = 0x80010015,
    CELL_ENOTCONN = 0x80010016, CELL_EBADF = 0x8001002A, CELL_ENOTDIR = 0x8001002B,
};

// ---- guest memory map ----
constexpr uint32_t MEM_USER = 0x30000000, MEM_USER_SIZE = 0x10000000;    // sys_memory_allocate
constexpr uint32_t MEM_MMAP = 0x40000000, MEM_MMAP_END = 0xC0000000;     // sys_mmapper addresses
constexpr uint32_t MEM_RSX = 0xC0000000, MEM_RSX_SIZE = 0x10000000;      // RSX local memory
constexpr uint32_t MEM_STACK = 0xD0000000, MEM_STACK_END = 0xE0000000;   // thread stacks
constexpr uint32_t MEM_HLE = 0xE8000000, MEM_HLE_SIZE = 0x08000000;      // runtime-owned guest memory
constexpr uint32_t HLE_CODE = 0xFFF00000;                                // fake code addresses of HLE functions
constexpr uint32_t HLE_OPD = 0xFFF80000;                                 // their descriptors

inline uint8_t* mem(uint32_t a) { return PPUMEM + a; }
inline uint32_t r32(uint32_t a) { uint32_t v; memcpy(&v, PPUMEM + a, 4); return __builtin_bswap32(v); }
inline uint64_t r64(uint32_t a) { uint64_t v; memcpy(&v, PPUMEM + a, 8); return __builtin_bswap64(v); }
inline uint16_t r16(uint32_t a) { uint16_t v; memcpy(&v, PPUMEM + a, 2); return __builtin_bswap16(v); }
inline void w32(uint32_t a, uint32_t v) { st32(a, v); }
inline void w64(uint32_t a, uint64_t v) { st64(a, v); }
inline void w16(uint32_t a, uint16_t v) { st16(a, v); }
// A word that tells another thread that something else in memory is ready (or done with): the RSX's PUT and GET, its
// labels, a command that is patched in. The PS3's processors and its MFC keep such things in order where a program asks;
// a phone's processor moves plain reads and writes past each other freely (a PC's hardly does), and the reader then saw
// the word before what it stands for: half of a model's vertices, or an old matrix.
inline uint32_t r32_after(uint32_t a) { return __builtin_bswap32(__atomic_load_n((const uint32_t*)(PPUMEM + a), __ATOMIC_ACQUIRE)); }
inline void w32_after(uint32_t a, uint32_t v) { __atomic_store_n((uint32_t*)(PPUMEM + a), __builtin_bswap32(v), __ATOMIC_RELEASE); }
inline std::string rstr(uint32_t a, size_t max = 4096) {
    std::string s;
    if (!a) return s;
    for (size_t i = 0; i < max && PPUMEM[a + i]; ++i) s += (char)PPUMEM[a + i];
    return s;
}
inline void wstr(uint32_t a, const std::string& s, size_t cap) {
    size_t n = s.size() < cap - 1 ? s.size() : cap - 1;
    memcpy(PPUMEM + a, s.data(), n);
    PPUMEM[a + n] = 0;
}

void mem_init();
uint32_t mem_alloc_user(uint32_t size, uint32_t align);   // the user-memory area (0 when full)
void mem_free_user(uint32_t addr);
uint32_t mem_alloc_hle(uint32_t size, uint32_t align = 16);   // runtime-owned, never freed
uint32_t mem_alloc_stack(uint32_t size);
uint64_t mem_user_used();

// ---- logging ----
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
extern int g_trace;   // KILN_PS3_TRACE: 1 HLE calls and syscalls, 2 also every indirect call

// ---- threads ----
struct Thread {
    PPU c{};
    uint32_t id = 0;
    std::string name;
    uint32_t entry_opd = 0, stack_addr = 0, stack_size = 0, prio = 0;
    uint64_t arg = 0, exit_value = 0;
    bool joinable = false, finished = false;
    std::mutex m;
    std::condition_variable cv;
    void* jmp = nullptr;   // the thread's exit point
    std::atomic<bool> blocked_once{false};
    struct TraceEntry { uint32_t addr, r3; };
    TraceEntry ftrace[256]{};   // the last function entries (KILN_PS3_FTRACE)
    std::atomic<uint32_t> ftrace_n{0};   // has it waited on anything yet (see thread_start)
    // what it is inside of right now, for the report when the game stops showing frames (stuck_report)
    std::atomic<uint32_t> in_hle{0}, in_sys{0}, in_arg{0};   // an import's slot + 1; a system call's number; its first argument
};
Thread* cur();   // the calling thread
uint32_t thread_create(uint32_t entry_opd, uint64_t arg, uint32_t prio, uint32_t stack_size, bool joinable,
                       const std::string& name, bool start = true);
void thread_start(uint32_t id);
// the calling thread is about to block: a creator of lower priority waiting for it to settle may go on
void thread_blocking();
// A 128-byte line of the memory that SPUs update with GETLLAR / PUTLLC: held for the moment of an update there, by the
// SPUs' atomic commands, the PPU's stwcx. / stdcx. and the runtime's own writes to such lines. Without it a PUTLLC's
// compare-then-copy could run between a PPU thread's load and store and wipe out its update (on a phone, with five
// SPU threads really running at once, inFAMOUS's batch job list lost jobs that way and its SPUs ran off to address 0).
extern std::atomic_flag g_line_locks[1024];
struct LineLock {
    std::atomic_flag& f;
    explicit LineLock(uint32_t ea) : f(g_line_locks[(ea >> 7) & 1023]) { while (f.test_and_set(std::memory_order_acquire)) {} }
    ~LineLock() { f.clear(std::memory_order_release); }
    LineLock(const LineLock&) = delete;
};
std::string cpu_report(uint64_t frames);   // each thread's processor time for each of [frames] frames since the last call
void stuck_report();   // each thread and what it is waiting in, to the log
std::string hle_name(uint32_t slot);
void dump_threads(const char* why);   // each thread: name and its last function entries
[[noreturn]] void thread_exit(uint64_t value);
uint32_t thread_join(uint32_t id, uint64_t* value);
Thread* adopt_host_thread(const char* name);
void run_primary(uint32_t argv, uint32_t envp, int argc);
extern const PpuTableEntry* g_ppu_table;   // the game's recompiled functions (set before ps3_boot)
extern unsigned g_ppu_table_n;
// loads the game's EBOOT (decrypted ELF) into guest memory, binds its imports and runs its primary thread (returns
// when the game exits); root holds PS3_GAME, save_root is where /dev_hdd0 lives. "" on success, else what went wrong
std::string ps3_boot(const std::string& eboot, const std::string& root, const std::string& save_root);
// the host shows each flipped frame: X8R8G8B8 rows, big-endian in memory, pitch bytes apart
extern void (*g_present)(const uint8_t* pixels, uint32_t w, uint32_t h, uint32_t pitch);
// the host's OpenGL ES 3 for the GPU renderer (rsx_gl.cpp), all called on the RSX thread; none (or init failing): the
// software renderer, and g_present shows frames
struct GlHost {
    bool (*init)();                         // makes a GLES 3 context current on this thread
    bool (*begin_frame)(int* w, int* h);    // framebuffer 0 ready to draw a frame into, and its size; false: no window now
    void (*end_frame)();                    // shows it
};
extern const GlHost* g_gl_host;
extern std::atomic<uint32_t> g_pad_buttons, g_pad_sticks;
// ---- full-screen Bink movies shown by the player (ppu_movie.cpp) ----
bool movie_stub(const std::string& host, std::vector<uint8_t>& stub);   // the game opens one: what it gets in its place
void movie_play(const std::string& host);
bool movie_showing();                                                   // one is on the screen: the game's pictures wait
bool movie_take_frame(std::vector<uint8_t>& rgba, int& w, int& h);      // (the RSX thread) a new picture to show
void movie_audio(float* out, int frames);                               // (the sound thread) its sound, added
uint32_t tls_alloc();   // a TLS block for the calling/new thread; returns the value for r13
void run_guest(PPU* c, uint32_t opd);   // call a guest function through its descriptor (r3.. already set)
uint64_t call_guest(uint32_t opd, std::initializer_list<uint64_t> args);   // from a host callback, on this thread

// ---- kernel objects ----
struct KObj { virtual ~KObj() {} uint32_t type = 0; };
uint32_t kobj_add(std::shared_ptr<KObj> o, uint32_t type);
template <class T> std::shared_ptr<T> kobj_get(uint32_t id) {
    extern std::shared_ptr<KObj> kobj_find(uint32_t id);
    return std::dynamic_pointer_cast<T>(kobj_find(id));
}
bool kobj_remove(uint32_t id);

struct KMutex : KObj {
    std::mutex m;
    std::condition_variable cv;
    uint32_t owner = 0;
    int count = 0;
    bool recursive = false;
    uint32_t lock(uint32_t tid, uint64_t timeout_us);   // CELL_OK / ETIMEDOUT / EDEADLK
    uint32_t trylock(uint32_t tid);
    uint32_t unlock(uint32_t tid);
};
struct KCond : KObj {
    std::shared_ptr<KMutex> mx;
    std::condition_variable cv;
    std::vector<bool*> waiting;   // waiters in arrival order (each wakes only when its own flag is set)
    uint32_t wait(uint32_t tid, uint64_t timeout_us);
    void signal(bool all);
};
struct KSema : KObj {
    std::mutex m;
    std::condition_variable cv;
    int32_t val = 0, max = 0;
};
struct KEventFlag : KObj {
    std::mutex m;
    std::condition_variable cv;
    uint64_t bits = 0;
    uint32_t attr = 0;
};
struct Event { uint64_t source, d1, d2, d3; };
struct KEventQueue : KObj {
    std::mutex m;
    std::condition_variable cv;
    std::vector<Event> q;
    uint32_t size = 127;
    uint64_t key = 0;
    bool destroyed = false;
    bool push(const Event& e);
};
struct KEventPort : KObj {
    std::shared_ptr<KEventQueue> queue;
    uint64_t name = 0;
};
std::shared_ptr<KEventQueue> event_queue_by_key(uint64_t key);

// ---- syscalls and HLE ----
uint64_t lv2_syscall(PPU* c, uint32_t num);
uint64_t spu_syscall(PPU* c, uint32_t num, bool& handled);   // ppu_spu_thread.cpp: SPU thread groups, SPU images
bool spu_image_from_elf(uint32_t img, uint32_t elf);         // sys_spu_image from an SPU ELF in guest memory
using HleFn = uint64_t (*)(PPU* c);
void hle_register(const char* name, HleFn fn);
int trophy_poll();   // ppu_trophy.cpp: the next newly unlocked trophy (its place in the set), or -1
void hle_init();
void hle_bind(const std::string& name, uint32_t index);   // import slot index -> handler
uint32_t hle_opd_for(const std::string& module, const std::string& name);   // a descriptor for an import
void hle_dispatch(PPU* c, uint32_t code);

// ---- the loaded game ----
struct Process {
    uint32_t toc = 0, entry_opd = 0, sdk_version = 0, primary_prio = 0, primary_stack = 0, malloc_pagesize = 0;
    uint32_t tls_va = 0, tls_filesz = 0, tls_memsz = 0;
    uint32_t text_start = 0, text_end = 0, bss_end = 0;
    std::string root;        // host folder holding the game's files (PS3_GAME/...)
    std::string save_root;   // host folder for /dev_hdd0
    std::string title_id = "NPXX00000";   // from PARAM.SFO
};
extern Process g_proc;
std::string host_path(const std::string& guest);   // "/dev_bdvd/PS3_GAME/USRDIR/x" -> host path

uint64_t now_us();
}  // namespace ps3

