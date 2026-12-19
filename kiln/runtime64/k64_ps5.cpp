#include <set>
#include <sys/uio.h>
// PocketKiln 64-bit runtime - PS5 system functions (libkernel, libc internals, libScePad, ...), written for PocketKiln.
// Games call them by NID: the first 8 bytes of SHA-1(name + a fixed suffix), little-endian, in a base64 alphabet.
// Each function is registered by its name here and its NID worked out at start-up. Arguments come in the SysV order:
// rdi, rsi, rdx, rcx, r8, r9 (pa() below).
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <sched.h>
#include <pthread.h>
#include <vector>
#include <ctime>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <deque>
#include <map>
#include <fcntl.h>
#include <linux/falloc.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>

namespace k64 {

void reg_ps5(const char* lib, const char* nid, HostFn fn);   // k64_core.cpp
uint64_t ps5_proc_param();

namespace {

// ---- NIDs
std::string sha1_nid(const std::string& name) {
    static const uint8_t suffix[16] = {0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1, 0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30};
    std::string msg = name + std::string((const char*)suffix, 16);
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint64_t bits = (uint64_t)msg.size() * 8;
    msg += (char)0x80;
    while (msg.size() % 64 != 56) msg += (char)0;
    for (int i = 7; i >= 0; --i) msg += (char)(bits >> (8 * i));
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t blk = 0; blk < msg.size(); blk += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t)(uint8_t)msg[blk + 4 * i] << 24 | (uint32_t)(uint8_t)msg[blk + 4 * i + 1] << 16 |
                   (uint32_t)(uint8_t)msg[blk + 4 * i + 2] << 8 | (uint8_t)msg[blk + 4 * i + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    // the digest's first 8 bytes as a little-endian number, written most significant 6 bits first
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    std::string out;
    for (int i = 0; i < 10; ++i) out += b64[(v >> (58 - 6 * i)) & 63];
    out += b64[(v << 2) & 63];
    return out;
}

void reg(const char* lib, const char* name, HostFn fn) { reg_ps5(lib, sha1_nid(name).c_str(), fn); }

inline uint64_t pa(K64* c, int n) {   // SysV argument n
    static const int r[6] = {7, 6, 2, 1, 8, 9};
    return n < 6 ? c->r[r[n]] : m64(c->r[4] + 8 + 8 * (n - 6));
}

constexpr int32_t SCE_OK = 0;

// ---- libkernel: process, time
void sceKernelGetProcParam(K64* c) { ret(c, ps5_proc_param()); }
void sceKernelUsleep(K64* c) { usleep((useconds_t)pa(c, 0)); ret(c, SCE_OK); }
void sceKernelGetProcessTime(K64* c) {   // microseconds
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ret(c, (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000);
}
void sceKernelReadTsc(K64* c) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ret(c, (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec);
}
void sceKernelGetTscFrequency(K64* c) { ret(c, 1000000000ull); }   // sceKernelReadTsc counts nanoseconds
void sceKernelGetProcessTimeCounter(K64* c) { sceKernelReadTsc(c); }
void sceKernelGetProcessTimeCounterFrequency(K64* c) { ret(c, 1000000000ull); }

// ---- libkernel: mutexes. A guest mutex or attribute object is 8 bytes holding a pointer to ours (0: a mutex made
// with the static initializer, created when first used). The sce* names return SCE errors, the POSIX names errno.
// the console's errno numbers are FreeBSD's: the host's (Linux's) translated where they differ
int bsd_errno(int e) {
    switch (e) {
    case EAGAIN: return 35;
    case EDEADLK: return 11;
    case ETIMEDOUT: return 60;
    case ENOSYS: return 78;
    case ENOTSUP: return 45;
    case ENAMETOOLONG: return 63;
    case ENOTEMPTY: return 66;
    case EINPROGRESS: return 36;
    case EALREADY: return 37;
    case ECONNREFUSED: return 61;
    case ECONNRESET: return 54;
    case EADDRINUSE: return 48;
    default: return e;   // EPERM, ENOENT, EINTR, EIO, EBADF, ENOMEM, EACCES, EFAULT, EBUSY, EEXIST, EINVAL... are the same
    }
}
constexpr uint32_t sce_err(int e) { return 0x80020000u + (uint32_t)e; }
struct MutexAttr { int type = 1, protocol = 0; };   // PS5 types: 1 error-check, 2 recursive, 3 normal, 4 adaptive
struct Mutex { pthread_mutex_t m; };

Mutex* new_mutex(int type) {
    auto* mx = new Mutex;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    // FreeBSD's libthr (the PS5's): an adaptive mutex (4) locked again by its owner fails with EDEADLK like an
    // error-checking one, rather than hanging like a normal one
    pthread_mutexattr_settype(&a, type == 2 ? PTHREAD_MUTEX_RECURSIVE : (type == 1 || type == 4) ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
    pthread_mutex_init(&mx->m, &a);
    pthread_mutexattr_destroy(&a);
    return mx;
}
// the mutex a guest handle refers to, made now if it was statically initialised
Mutex* mutex_of(uint64_t handle, int default_type) {
    if (!handle) return nullptr;
    uint64_t v = m64(handle);
    if (v) return (Mutex*)(uintptr_t)v;
    Mutex* mx = new_mutex(default_type);
    uint64_t expect = 0;
    if (__atomic_compare_exchange_n((uint64_t*)(uintptr_t)handle, &expect, (uint64_t)(uintptr_t)mx, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return mx;
    pthread_mutex_destroy(&mx->m);
    delete mx;
    return (Mutex*)(uintptr_t)expect;
}
int attr_init(uint64_t a, int type) {
    if (!a) return EINVAL;
    auto* at = new MutexAttr;
    at->type = type;
    w64(a, (uint64_t)(uintptr_t)at);
    return 0;
}
int attr_destroy(uint64_t a) {
    if (!a || !m64(a)) return EINVAL;
    delete (MutexAttr*)(uintptr_t)m64(a);
    w64(a, 0);
    return 0;
}
int attr_settype(uint64_t a, int type) {
    if (!a || !m64(a) || type < 1 || type > 4) return EINVAL;
    ((MutexAttr*)(uintptr_t)m64(a))->type = type;
    return 0;
}
int attr_setprotocol(uint64_t a, int p) {
    if (!a || !m64(a)) return EINVAL;
    ((MutexAttr*)(uintptr_t)m64(a))->protocol = p;
    return 0;
}
int mutex_init(uint64_t mtx, uint64_t attr, int default_type) {
    if (!mtx) return EINVAL;
    int type = default_type;
    if (attr && m64(attr)) type = ((MutexAttr*)(uintptr_t)m64(attr))->type;
    w64(mtx, (uint64_t)(uintptr_t)new_mutex(type));
    return 0;
}
int mutex_destroy(uint64_t mtx) {
    if (!mtx) return EINVAL;
    if (uint64_t v = m64(mtx)) {
        auto* mx = (Mutex*)(uintptr_t)v;
        if (pthread_mutex_destroy(&mx->m) == EBUSY) return EBUSY;
        delete mx;
        w64(mtx, 0);
    }
    return 0;
}
int mutex_lock(uint64_t mtx, int dt) { Mutex* mx = mutex_of(mtx, dt); return mx ? pthread_mutex_lock(&mx->m) : EINVAL; }
int mutex_trylock(uint64_t mtx, int dt) { Mutex* mx = mutex_of(mtx, dt); return mx ? pthread_mutex_trylock(&mx->m) : EINVAL; }
int mutex_unlock(uint64_t mtx, int dt) { Mutex* mx = mutex_of(mtx, dt); return mx ? pthread_mutex_unlock(&mx->m) : EINVAL; }

void sce(K64* c, int e) { ret(c, e ? sce_err(bsd_errno(e)) : 0); }
void px(K64* c, int e) { ret(c, (uint32_t)bsd_errno(e)); }   // POSIX names: the error number itself
void scePthreadMutexattrInit(K64* c) { sce(c, attr_init(pa(c, 0), 1)); }
void scePthreadMutexattrDestroy(K64* c) { sce(c, attr_destroy(pa(c, 0))); }
void scePthreadMutexattrSettype(K64* c) { sce(c, attr_settype(pa(c, 0), (int)pa(c, 1))); }
void scePthreadMutexattrSetprotocol(K64* c) { sce(c, attr_setprotocol(pa(c, 0), (int)pa(c, 1))); }
void scePthreadMutexInit(K64* c) { sce(c, mutex_init(pa(c, 0), pa(c, 1), 1)); }   // (a name in the third argument)
void scePthreadMutexDestroy(K64* c) { sce(c, mutex_destroy(pa(c, 0))); }
void scePthreadMutexLock(K64* c) { sce(c, mutex_lock(pa(c, 0), 1)); }
void scePthreadMutexTrylock(K64* c) { sce(c, mutex_trylock(pa(c, 0), 1)); }
void scePthreadMutexUnlock(K64* c) { sce(c, mutex_unlock(pa(c, 0), 1)); }
void pthread_mutexattr_init_(K64* c) { px(c, attr_init(pa(c, 0), 3)); }
void pthread_mutexattr_destroy_(K64* c) { px(c, attr_destroy(pa(c, 0))); }
void pthread_mutexattr_settype_(K64* c) { px(c, attr_settype(pa(c, 0), (int)pa(c, 1))); }
void pthread_mutexattr_setprotocol_(K64* c) { px(c, attr_setprotocol(pa(c, 0), (int)pa(c, 1))); }
void pthread_mutex_init_(K64* c) { px(c, mutex_init(pa(c, 0), pa(c, 1), 3)); }
void pthread_mutex_destroy_(K64* c) { px(c, mutex_destroy(pa(c, 0))); }
void pthread_mutex_lock_(K64* c) { px(c, mutex_lock(pa(c, 0), 3)); }
void pthread_mutex_trylock_(K64* c) { px(c, mutex_trylock(pa(c, 0), 3)); }
void pthread_mutex_unlock_(K64* c) { px(c, mutex_unlock(pa(c, 0), 3)); }

// ---- libkernel: condition variables (handles as for mutexes; a statically initialised one is made when first used)
struct Cond { pthread_cond_t cv; };
Cond* cond_of(uint64_t h) {
    if (!h) return nullptr;
    if (uint64_t v = m64(h)) return (Cond*)(uintptr_t)v;
    auto* cv = new Cond;
    pthread_cond_init(&cv->cv, nullptr);
    uint64_t expect = 0;
    if (__atomic_compare_exchange_n((uint64_t*)(uintptr_t)h, &expect, (uint64_t)(uintptr_t)cv, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return cv;
    pthread_cond_destroy(&cv->cv);
    delete cv;
    return (Cond*)(uintptr_t)expect;
}
int cond_init(uint64_t h) { if (!h) return EINVAL; w64(h, 0); cond_of(h); return 0; }
int cond_destroy(uint64_t h) {
    if (!h) return EINVAL;
    if (uint64_t v = m64(h)) { auto* cv = (Cond*)(uintptr_t)v; pthread_cond_destroy(&cv->cv); delete cv; w64(h, 0); }
    return 0;
}
int cond_wait(uint64_t h, uint64_t mtx, int dt, int64_t usec) {   // usec < 0: no time limit
    Cond* cv = cond_of(h);
    Mutex* mx = mutex_of(mtx, dt);
    if (!cv || !mx) return EINVAL;
    if (usec < 0) return pthread_cond_wait(&cv->cv, &mx->m);
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += usec / 1000000;
    ts.tv_nsec += (usec % 1000000) * 1000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    return pthread_cond_timedwait(&cv->cv, &mx->m, &ts);
}
int timespec_usec(uint64_t abs_ts) {   // a POSIX absolute CLOCK_REALTIME time, as microseconds from now
    timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t d = ((int64_t)m64(abs_ts) - now.tv_sec) * 1000000 + ((int64_t)m64(abs_ts + 8) - now.tv_nsec) / 1000;
    return (int)std::max<int64_t>(0, std::min<int64_t>(d, INT32_MAX));
}
void scePthreadCondInit(K64* c) { sce(c, cond_init(pa(c, 0))); }
void scePthreadCondDestroy(K64* c) { sce(c, cond_destroy(pa(c, 0))); }
void scePthreadCondSignal(K64* c) { Cond* cv = cond_of(pa(c, 0)); sce(c, cv ? pthread_cond_signal(&cv->cv) : EINVAL); }
void scePthreadCondBroadcast(K64* c) { Cond* cv = cond_of(pa(c, 0)); sce(c, cv ? pthread_cond_broadcast(&cv->cv) : EINVAL); }
void scePthreadCondWait(K64* c) { sce(c, cond_wait(pa(c, 0), pa(c, 1), 1, -1)); }
void scePthreadCondTimedwait(K64* c) { int e = cond_wait(pa(c, 0), pa(c, 1), 1, (int64_t)(uint32_t)pa(c, 2)); sce(c, e); }
void scePthreadCondattrInit(K64* c) { if (pa(c, 0)) w64(pa(c, 0), 1); ret(c, 0); }
void scePthreadCondattrDestroy(K64* c) { ret(c, 0); }
void pthread_cond_init_(K64* c) { px(c, cond_init(pa(c, 0))); }
void pthread_cond_destroy_(K64* c) { px(c, cond_destroy(pa(c, 0))); }
void pthread_cond_signal_(K64* c) { Cond* cv = cond_of(pa(c, 0)); px(c, cv ? pthread_cond_signal(&cv->cv) : EINVAL); }
void pthread_cond_broadcast_(K64* c) { Cond* cv = cond_of(pa(c, 0)); px(c, cv ? pthread_cond_broadcast(&cv->cv) : EINVAL); }
void pthread_cond_wait_(K64* c) { px(c, cond_wait(pa(c, 0), pa(c, 1), 3, -1)); }
void pthread_cond_timedwait_(K64* c) { px(c, cond_wait(pa(c, 0), pa(c, 1), 3, timespec_usec(pa(c, 2)))); }

// ---- libkernel: memory. "Direct memory" is the console's physical memory, allocated as offsets and then mapped at
// addresses (more than once, maybe): here one sparse shared-memory file, so pages only take RAM once touched.
// Flexible memory and reserved ranges are ordinary anonymous mappings.
constexpr uint64_t kDirectSize = 0x300000000ull;   // 12 GB, as a game sees on the console
constexpr int SCE_PROT_CPU_READ = 1, SCE_PROT_CPU_WRITE = 2, SCE_PROT_CPU_EXEC = 4, SCE_PROT_GPU_READ = 0x10, SCE_PROT_GPU_WRITE = 0x20;
constexpr int SCE_MAP_FIXED = 0x10, SCE_MAP_NO_OVERWRITE = 0x80;
std::mutex g_mem_lock;
int g_direct_fd = -1;
std::map<uint64_t, uint64_t> g_direct;   // allocated direct memory: start -> length
int direct_fd() {
    if (g_direct_fd < 0) {
        g_direct_fd = (int)syscall(SYS_memfd_create, "ps5-direct", 0);
        if (g_direct_fd < 0 || ftruncate(g_direct_fd, (off_t)kDirectSize) != 0) fatal("can't make the PS5 direct memory (%d)", errno);
    }
    return g_direct_fd;
}
int host_prot(int p) {
    int h = 0;
    if (p & (SCE_PROT_CPU_READ | SCE_PROT_CPU_WRITE | SCE_PROT_GPU_READ | SCE_PROT_GPU_WRITE)) h |= PROT_READ;
    if (p & (SCE_PROT_CPU_WRITE | SCE_PROT_GPU_WRITE)) h |= PROT_WRITE;
    if (p & SCE_PROT_CPU_EXEC) h |= PROT_READ;   // (game code isn't run from memory: it's recompiled)
    return h;
}
uint64_t align_up(uint64_t v, uint64_t a) { return a ? (v + a - 1) / a * a : v; }
// a mapping at the guest's address (in: *addr_ptr, a hint unless fixed), aligned; the address goes back in *addr_ptr
int map_at(uint64_t addr_ptr, uint64_t len, int prot, int flags, int fd, uint64_t off, uint64_t align) {
    if (!addr_ptr || !len) return EINVAL;
    len = align_up(len, 0x4000);
    uint64_t want = m64(addr_ptr);
    int mf = fd >= 0 ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS;
    void* p;
    if (flags & SCE_MAP_FIXED) {
        if (!want) return EINVAL;
        p = mmap((void*)(uintptr_t)want, len, prot, mf | MAP_FIXED, fd, (off_t)off);
    } else {
        align = std::max<uint64_t>(align, 0x4000);
        // over-reserve to align, then map exactly in place
        void* r = mmap(want ? (void*)(uintptr_t)align_up(want, align) : nullptr, len + align, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (r == MAP_FAILED) return ENOMEM;
        uint64_t a = align_up((uint64_t)(uintptr_t)r, align);
        if (a > (uint64_t)(uintptr_t)r) munmap(r, a - (uint64_t)(uintptr_t)r);
        uint64_t end = (uint64_t)(uintptr_t)r + len + align;
        if (end > a + len) munmap((void*)(uintptr_t)(a + len), end - (a + len));
        p = mmap((void*)(uintptr_t)a, len, prot, mf | MAP_FIXED | (fd < 0 ? MAP_NORESERVE : 0), fd, (off_t)off);
    }
    if (p == MAP_FAILED) return ENOMEM;
    w64(addr_ptr, (uint64_t)(uintptr_t)p);
    return 0;
}
int direct_alloc(uint64_t from, uint64_t to, uint64_t len, uint64_t align, uint64_t out) {
    if (!len || !out) return EINVAL;
    std::lock_guard<std::mutex> l(g_mem_lock);
    align = std::max<uint64_t>(align, 0x4000);
    len = align_up(len, 0x4000);
    if (!to || to > kDirectSize) to = kDirectSize;
    uint64_t at = align_up(from, align);
    for (auto& [s, n] : g_direct) {
        if (at + len <= s) break;
        if (s + n > at) at = align_up(s + n, align);
    }
    if (at + len > to) return EAGAIN;
    g_direct[at] = len;
    w64(out, at);
    return 0;
}
void sceKernelGetDirectMemorySize(K64* c) { ret(c, kDirectSize); }
void sceKernelAllocateDirectMemory(K64* c) {   // (search start, search end, length, alignment, type, out offset)
    sce(c, direct_alloc(pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), pa(c, 5)));
}
void sceKernelAllocateMainDirectMemory(K64* c) {   // (length, alignment, type, out offset)
    sce(c, direct_alloc(0, kDirectSize, pa(c, 0), pa(c, 1), pa(c, 3)));
}
void sceKernelReleaseDirectMemory(K64* c) {   // (start, length): the pages go back (their contents too)
    uint64_t s = pa(c, 0), n = pa(c, 1);
    std::lock_guard<std::mutex> l(g_mem_lock);
    auto it = g_direct.find(s);
    if (it == g_direct.end()) { sce(c, ENOENT); return; }
    fallocate(direct_fd(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)s, (off_t)std::max(n, it->second));
    g_direct.erase(it);
    ret(c, 0);
}
void sceKernelMapDirectMemory(K64* c) {   // (in/out address, length, protection, flags, direct offset, alignment)
    sce(c, map_at(pa(c, 0), pa(c, 1), host_prot((int)pa(c, 2)), (int)pa(c, 3), direct_fd(), pa(c, 4), pa(c, 5)));
}
void sceKernelMapDirectMemory2(K64* c) {   // (in/out address, length, memory type, protection, flags, direct offset, alignment)
    sce(c, map_at(pa(c, 0), pa(c, 1), host_prot((int)pa(c, 3)), (int)pa(c, 4), direct_fd(), pa(c, 5), pa(c, 6)));
}
void sceKernelMapNamedFlexibleMemory(K64* c) {   // (in/out address, length, protection, flags, name)
    sce(c, map_at(pa(c, 0), pa(c, 1), host_prot((int)pa(c, 2)), (int)pa(c, 3), -1, 0, 0));
}
void sceKernelReserveVirtualRange(K64* c) {   // (in/out address, length, flags, alignment): address space only
    sce(c, map_at(pa(c, 0), pa(c, 1), PROT_NONE, (int)pa(c, 2), -1, 0, pa(c, 3)));
}
void sceKernelMunmap(K64* c) { sce(c, munmap((void*)(uintptr_t)pa(c, 0), align_up(pa(c, 1), 0x4000)) ? EINVAL : 0); }
void sceKernelMprotect(K64* c) { sce(c, mprotect((void*)(uintptr_t)pa(c, 0), align_up(pa(c, 1), 0x4000), host_prot((int)pa(c, 2))) ? EINVAL : 0); }

// several mappings at once: entries of {start, offset, length, protection (byte), type (byte), reserved, operation}
void batch_map(K64* c, uint64_t entries, int n, uint64_t done_out, int flags) {
    int k = 0, e = 0;
    for (; k < n && !e; ++k) {
        uint64_t en = entries + 32ull * k;
        uint64_t start = m64(en), off = m64(en + 8), len = m64(en + 16);
        int prot = m8(en + 24), op = (int32_t)m32(en + 28);
        uint64_t addr = start, slot = (uint64_t)(uintptr_t)&addr;   // (map_at's in/out address: guest and host addresses are the same)
        switch (op) {
        case 0: e = map_at(slot, len, host_prot(prot), flags | SCE_MAP_FIXED, direct_fd(), off, 0); break;   // direct
        case 1: e = munmap((void*)(uintptr_t)start, align_up(len, 0x4000)) ? EINVAL : 0; break;           // unmap
        case 2: case 4: e = mprotect((void*)(uintptr_t)start, align_up(len, 0x4000), host_prot(prot)) ? EINVAL : 0; break;
        case 3: e = map_at(slot, len, host_prot(prot), flags | SCE_MAP_FIXED, -1, 0, 0); break;           // flexible
        default: e = EINVAL;
        }
    }
    if (done_out) w32(done_out, (uint32_t)(e ? k - 1 : k));
    sce(c, e);
}
void sceKernelBatchMap(K64* c) { batch_map(c, pa(c, 0), (int)pa(c, 1), pa(c, 2), 0); }
void sceKernelBatchMap2(K64* c) { batch_map(c, pa(c, 0), (int)pa(c, 1), pa(c, 2), (int)pa(c, 3)); }

// ---- libkernel: threads (the calling thread's handle: a block of its own the game can hold on to)
// A thread's handle is a block the game holds (ScePthread); ours is kept in a map from it.
struct Thr {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false, detached = false;
    uint64_t value = 0;
    uint32_t tid = 0;
    std::string name;
};
std::mutex g_thr_lock;
std::map<uint64_t, std::shared_ptr<Thr>> g_thr;   // handle -> thread
thread_local uint64_t t_handle = 0;
uint64_t self_handle() {
    if (!t_handle) {   // a thread the game didn't create (the main one)
        t_handle = (uint64_t)(uintptr_t)calloc(1, 0x400);
        std::lock_guard<std::mutex> l(g_thr_lock);
        auto t = std::make_shared<Thr>();
        t->name = "main";
        g_thr[t_handle] = t;
    }
    return t_handle;
}
std::shared_ptr<Thr> thr(uint64_t h) {
    std::lock_guard<std::mutex> l(g_thr_lock);
    auto it = g_thr.find(h);
    return it == g_thr.end() ? nullptr : it->second;
}
void scePthreadSelf(K64* c) { ret(c, self_handle()); }

// thread attributes: a block holding a pointer to ours
struct ThrAttr { uint64_t stack = 1 << 20; int detach = 0, inherit = 0, policy = 0, prio = 700; uint64_t affinity = 0x7F; };
ThrAttr* tattr(uint64_t a) { return a && m64(a) ? (ThrAttr*)(uintptr_t)m64(a) : nullptr; }
int tattr_init(uint64_t a) { if (!a) return EINVAL; w64(a, (uint64_t)(uintptr_t)new ThrAttr); return 0; }
int tattr_destroy(uint64_t a) { if (ThrAttr* t = tattr(a)) { delete t; w64(a, 0); return 0; } return EINVAL; }

int thread_create(uint64_t out, uint64_t attr, uint64_t entry, uint64_t arg, const std::string& name) {
    if (!out || !entry) return EINVAL;
    ThrAttr def;
    ThrAttr* at = tattr(attr) ? tattr(attr) : &def;
    uint64_t h = (uint64_t)(uintptr_t)calloc(1, 0x400);
    auto t = std::make_shared<Thr>();
    t->name = name;
    t->detached = at->detach != 0;
    {
        std::lock_guard<std::mutex> l(g_thr_lock);
        g_thr[h] = t;
    }
    w64(out, h);
    t->tid = start_thread_sysv(entry, arg, at->stack, [h] { t_handle = h; }, [t, h](uint64_t v) {
        std::lock_guard<std::mutex> l(t->mu);
        t->value = v;
        t->done = true;
        t->cv.notify_all();
        if (t->detached) { std::lock_guard<std::mutex> g(g_thr_lock); g_thr.erase(h); }
    });
    log("PS5 thread %u started: %s", t->tid, name.c_str());
    return 0;
}
int thread_join(uint64_t h, uint64_t value_out) {
    auto t = thr(h);
    if (!t) return ESRCH;
    std::unique_lock<std::mutex> l(t->mu);
    t->cv.wait(l, [&] { return t->done; });
    if (value_out) w64(value_out, t->value);
    l.unlock();
    std::lock_guard<std::mutex> g(g_thr_lock);
    g_thr.erase(h);
    return 0;
}
int thread_detach(uint64_t h) {
    auto t = thr(h);
    if (!t) return ESRCH;
    std::lock_guard<std::mutex> l(t->mu);
    t->detached = true;
    if (t->done) { std::lock_guard<std::mutex> g(g_thr_lock); g_thr.erase(h); }
    return 0;
}
void scePthreadCreate(K64* c) { sce(c, thread_create(pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), gstr(pa(c, 4), 64))); }
void pthread_create_(K64* c) { px(c, thread_create(pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), "")); }
void pthread_create_name_np_(K64* c) { px(c, thread_create(pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), gstr(pa(c, 4), 64))); }
void scePthreadJoin(K64* c) { sce(c, thread_join(pa(c, 0), pa(c, 1))); }
void pthread_join_(K64* c) { px(c, thread_join(pa(c, 0), pa(c, 1))); }
void scePthreadDetach(K64* c) { sce(c, thread_detach(pa(c, 0))); }
void pthread_detach_(K64* c) { px(c, thread_detach(pa(c, 0))); }
void scePthreadExit(K64* c) { exit_current_thread64(pa(c, 0)); }
void scePthreadEqual(K64* c) { ret(c, pa(c, 0) == pa(c, 1)); }
void scePthreadGetthreadid(K64* c) { ret(c, (uint32_t)gettid()); }
void scePthreadYield(K64* c) { sched_yield(); ret(c, 0); }
void scePthreadGetname(K64* c) {   // (thread, buffer of 32)
    auto t = thr(pa(c, 0));
    std::string n = t ? t->name : "";
    if (pa(c, 1)) { size_t k = std::min<size_t>(n.size(), 31); std::memcpy((void*)(uintptr_t)pa(c, 1), n.data(), k); w8(pa(c, 1) + k, 0); }
    sce(c, t ? 0 : ESRCH);
}
void ok0(K64* c) { ret(c, 0); }   // priorities, affinity and the like: accepted, the host's scheduler decides
void scePthreadGetaffinity(K64* c) { if (pa(c, 1)) w64(pa(c, 1), 0x7F); ret(c, 0); }
void scePthreadGetprio(K64* c) { if (pa(c, 1)) w32(pa(c, 1), 700); ret(c, 0); }
void scePthreadAttrInit(K64* c) { sce(c, tattr_init(pa(c, 0))); }
void scePthreadAttrDestroy(K64* c) { sce(c, tattr_destroy(pa(c, 0))); }
void pthread_attr_init_(K64* c) { px(c, tattr_init(pa(c, 0))); }
void pthread_attr_destroy_(K64* c) { px(c, tattr_destroy(pa(c, 0))); }
template <int Which> void attr_set(K64* c) {   // the value in the second argument
    ThrAttr* t = tattr(pa(c, 0));
    if (!t) { ret(c, sce_err(EINVAL)); return; }
    uint64_t v = pa(c, 1);
    switch (Which) {
    case 0: t->stack = v; break;
    case 1: t->detach = (int)v; break;
    case 2: t->inherit = (int)v; break;
    case 3: t->policy = (int)v; break;
    case 4: t->prio = v ? (int)m32(v) : t->prio; break;   // (a sched_param)
    case 5: t->affinity = v; break;
    }
    ret(c, 0);
}
template <int Which> void attr_get(K64* c) {
    ThrAttr* t = tattr(pa(c, 0));
    uint64_t o = pa(c, 1);
    if (!t || !o) { ret(c, sce_err(EINVAL)); return; }
    switch (Which) {
    case 0: w64(o, t->stack); break;
    case 1: w32(o, (uint32_t)t->detach); break;
    case 4: w32(o, (uint32_t)t->prio); break;
    case 5: w64(o, t->affinity); break;
    }
    ret(c, 0);
}
void scePthreadAttrGet(K64* c) {   // (thread, attribute): a thread's attributes, as made
    if (!tattr(pa(c, 1))) tattr_init(pa(c, 1));
    ret(c, 0);
}
// once: a 4-byte state then a mutex pointer on the console; here the state alone, under one lock
std::recursive_mutex g_once_lock;
void scePthreadOnce(K64* c) {
    uint64_t o = pa(c, 0), fn = pa(c, 1);
    std::lock_guard<std::recursive_mutex> l(g_once_lock);
    if (m32(o) != 2) { w32(o, 2); call_guest_sysv(fn, {}); }
    ret(c, 0);
}
// thread-specific keys
std::mutex g_key_lock;
std::vector<uint64_t> g_key_dtor;   // key -> destructor (0 free key slots too)
std::vector<bool> g_key_used;
thread_local std::map<int, uint64_t> t_specific;
int key_create(uint64_t out, uint64_t dtor) {
    std::lock_guard<std::mutex> l(g_key_lock);
    size_t k = 0;
    while (k < g_key_used.size() && g_key_used[k]) ++k;
    if (k == g_key_used.size()) { g_key_used.push_back(false); g_key_dtor.push_back(0); }
    g_key_used[k] = true;
    g_key_dtor[k] = dtor;
    w32(out, (uint32_t)k + 1);   // (keys from 1)
    return 0;
}
void scePthreadKeyCreate(K64* c) { sce(c, key_create(pa(c, 0), pa(c, 1))); }
void pthread_key_create_(K64* c) { px(c, key_create(pa(c, 0), pa(c, 1))); }
void scePthreadKeyDelete(K64* c) {
    std::lock_guard<std::mutex> l(g_key_lock);
    size_t k = (size_t)(uint32_t)pa(c, 0) - 1;
    if (k < g_key_used.size()) g_key_used[k] = false;
    ret(c, 0);
}
void scePthreadSetspecific(K64* c) { t_specific[(int)pa(c, 0)] = pa(c, 1); ret(c, 0); }
void scePthreadGetspecific(K64* c) { auto it = t_specific.find((int)pa(c, 0)); ret(c, it == t_specific.end() ? 0 : it->second); }
thread_local int32_t t_errno = 0;
void error_(K64* c) { ret(c, (uint64_t)(uintptr_t)&t_errno); }   // __error: where errno is

void gputs(int stream, const std::string& s);
// ---- libkernel: files. The console's paths, mapped to folders here:
//   /app0 (and /hostapp): the game's folder, read-only; matched without regard to case when the exact name isn't there
//   anything else (/data, /download0, /temp0, /savedata0, ...): under the save folder, by the same path
std::string lower_s(std::string v) { for (auto& ch : v) ch = (char)tolower((unsigned char)ch); return v; }
std::string find_nocase(const std::string& root, const std::string& rel) {   // root + rel, each part matched in any case
    std::string at = root;
    size_t p = 0;
    while (p < rel.size()) {
        size_t q = rel.find('/', p);
        std::string part = rel.substr(p, q == std::string::npos ? std::string::npos : q - p);
        p = q == std::string::npos ? rel.size() : q + 1;
        if (part.empty() || part == ".") continue;
        struct stat st;
        if (::stat((at + "/" + part).c_str(), &st) == 0) { at += "/" + part; continue; }
        std::string found;
        if (DIR* d = opendir(at.c_str())) {
            std::string want = lower_s(part);
            while (dirent* e = readdir(d)) if (lower_s(e->d_name) == want) { found = e->d_name; break; }
            closedir(d);
        }
        at += "/" + (found.empty() ? part : found);
    }
    return at;
}
std::string host_path(const std::string& g) {
    std::string p = g;
    if (p.empty()) return "";
    if (p[0] != '/') p = "/app0/" + p;
    // "." and ".." worked out first, never above the root: "/app0/.." is the console's root, not the folder the
    // game is in on this device (a game listing it saw the files next to its own folder)
    {
        std::vector<std::string> parts;
        size_t i = 0;
        while (i <= p.size()) {
            size_t j = p.find('/', i);
            if (j == std::string::npos) j = p.size();
            std::string part = p.substr(i, j - i);
            i = j + 1;
            if (part.empty() || part == ".") continue;
            if (part == "..") { if (!parts.empty()) parts.pop_back(); continue; }
            parts.push_back(part);
        }
        p.clear();
        for (auto& part : parts) p += "/" + part;
        if (p.empty()) p = "/";
    }
    auto under = [&](const char* pre) { size_t n = std::strlen(pre); return p.compare(0, n, pre) == 0 && (p.size() == n || p[n] == '/'); };
    if (under("/app0")) return find_nocase(g_proc.game_dir, p.substr(5));
    if (under("/hostapp")) return find_nocase(g_proc.game_dir, p.substr(8));
    std::string h = g_proc.save_dir + "/ps5" + p;
    // folders are made as needed, as the console's always exist
    for (size_t k = g_proc.save_dir.size() + 1; k < h.size(); ++k)
        if (h[k] == '/') ::mkdir(h.substr(0, k).c_str(), 0755);
    return h;
}
int host_open_flags(int f) {   // FreeBSD's open flags
    int h = (f & 3) == 1 ? O_WRONLY : (f & 3) == 2 ? O_RDWR : O_RDONLY;
    if (f & 0x8) h |= O_APPEND;
    if (f & 0x200) h |= O_CREAT;
    if (f & 0x400) h |= O_TRUNC;
    if (f & 0x800) h |= O_EXCL;
    if (f & 0x20000) h |= O_DIRECTORY;
    return h | O_CLOEXEC;
}
// the result of a call that returns -1 and sets errno (POSIX names) or an SCE error (sce*)
void fret(K64* c, bool sce_style, int64_t v) {
    if (v >= 0) { ret(c, (uint64_t)v); return; }
    int e = bsd_errno(errno);
    if (sce_style) ret(c, sce_err(e));
    else { t_errno = e; ret(c, (uint64_t)-1); }
}
int64_t do_open(uint64_t path, int flags, int mode) {
    std::string g = gstr(path, 1024), h = host_path(g);
    int fd = ::open(h.c_str(), host_open_flags(flags), mode ? mode : 0644);
    if (fd < 0 && (flags & 3) != 0 && g.compare(0, 5, "/app0") == 0) errno = EROFS;
    log("PS5 open %s (%#x) -> %d", g.c_str(), flags, fd);
    return fd;
}
template <bool Sce> void open_(K64* c) { fret(c, Sce, do_open(pa(c, 0), (int)pa(c, 1), (int)pa(c, 2))); }
void forget_listing(int fd);   // (below: a directory's listing ends with its descriptor)
template <bool Sce> void close_(K64* c) { int fd = (int)pa(c, 0); forget_listing(fd); fret(c, Sce, fd > 2 ? ::close(fd) : 0); }
template <bool Sce> void read_(K64* c) { fret(c, Sce, ::read((int)pa(c, 0), (void*)(uintptr_t)pa(c, 1), pa(c, 2))); }
template <bool Sce> void pread_(K64* c) { fret(c, Sce, ::pread((int)pa(c, 0), (void*)(uintptr_t)pa(c, 1), pa(c, 2), (off_t)pa(c, 3))); }
template <bool Sce> void pwrite_(K64* c) { fret(c, Sce, ::pwrite((int)pa(c, 0), (const void*)(uintptr_t)pa(c, 1), pa(c, 2), (off_t)pa(c, 3))); }
template <bool Sce> void lseek_(K64* c) { fret(c, Sce, ::lseek((int)pa(c, 0), (off_t)pa(c, 1), (int)pa(c, 2))); }
template <bool Sce> void write_(K64* c) {   // (fd, buffer, count): standard output and error go to the log
    int fd = (int)pa(c, 0);
    uint64_t buf = pa(c, 1), n = pa(c, 2);
    if (fd == 1 || fd == 2) {
        std::string t((const char*)(uintptr_t)buf, n);
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
        gputs(fd, t);
        ret(c, n);
        return;
    }
    fret(c, Sce, ::write(fd, (const void*)(uintptr_t)buf, n));
}
// FreeBSD's struct stat (120 bytes)
void write_stat(uint64_t o, const struct stat& st) {
    std::memset((void*)(uintptr_t)o, 0, 120);
    w32(o + 0, (uint32_t)st.st_dev); w32(o + 4, (uint32_t)st.st_ino);
    w16(o + 8, (uint16_t)st.st_mode); w16(o + 10, (uint16_t)st.st_nlink);
    w32(o + 12, st.st_uid); w32(o + 16, st.st_gid);
    auto ts = [&](uint64_t at, const timespec& t) { w64(at, (uint64_t)t.tv_sec); w64(at + 8, (uint64_t)t.tv_nsec); };
    ts(o + 24, st.st_atim); ts(o + 40, st.st_mtim); ts(o + 56, st.st_ctim);
    w64(o + 72, (uint64_t)st.st_size); w64(o + 80, (uint64_t)st.st_blocks);
    w32(o + 88, 0x10000);   // blksize
    ts(o + 104, st.st_mtim);   // birth time
}
template <bool Sce> void stat_(K64* c) {
    std::string g = gstr(pa(c, 0), 1024);
    struct stat st;
    int r = ::stat(host_path(g).c_str(), &st);
    if (r == 0) write_stat(pa(c, 1), st);
    log("PS5 stat %s -> %d", g.c_str(), r);
    fret(c, Sce, r);
}
template <bool Sce> void fstat_(K64* c) {
    struct stat st;
    int r = ::fstat((int)pa(c, 0), &st);
    if (r == 0) write_stat(pa(c, 1), st);
    fret(c, Sce, r);
}
template <bool Sce> void mkdir_(K64* c) { fret(c, Sce, ::mkdir(host_path(gstr(pa(c, 0), 1024)).c_str(), 0755)); }
template <bool Sce> void rmdir_(K64* c) { fret(c, Sce, ::rmdir(host_path(gstr(pa(c, 0), 1024)).c_str())); }
template <bool Sce> void unlink_(K64* c) { fret(c, Sce, ::unlink(host_path(gstr(pa(c, 0), 1024)).c_str())); }
template <bool Sce> void rename_(K64* c) {
    fret(c, Sce, ::rename(host_path(gstr(pa(c, 0), 1024)).c_str(), host_path(gstr(pa(c, 1), 1024)).c_str()));
}
template <bool Sce> void fsync_(K64* c) { fret(c, Sce, ::fsync((int)pa(c, 0))); }
template <bool Sce> void ftruncate_(K64* c) { fret(c, Sce, ::ftruncate((int)pa(c, 0), (off_t)pa(c, 1))); }
// directory entries, FreeBSD's layout: fileno (4), record length (2), type (1), name length (1), name, 0, to 4 bytes
std::mutex g_dir_lock;
std::map<int, DIR*> g_dirs;   // fd -> its listing
// closing a directory ends its listing: the descriptor's number is used again (Unreal lists /app0/prx, then
// /app0/echo on the same number, and got the old, finished listing: no entries, so it never found its paks)
void forget_listing(int fd) {
    std::lock_guard<std::mutex> l(g_dir_lock);
    auto it = g_dirs.find(fd);
    if (it == g_dirs.end()) return;
    if (it->second) closedir(it->second);
    g_dirs.erase(it);
}
template <bool Sce> void getdents_(K64* c) {   // (fd, buffer, size)
    int fd = (int)pa(c, 0);
    uint64_t buf = pa(c, 1), size = pa(c, 2), used = 0;
    std::lock_guard<std::mutex> l(g_dir_lock);
    DIR*& d = g_dirs[fd];
    if (!d) { int dup = ::dup(fd); d = dup >= 0 ? fdopendir(dup) : nullptr; }
    if (!d) { fret(c, Sce, -1); return; }
    while (true) {
        long here = telldir(d);
        dirent* e = readdir(d);
        if (!e) break;
        size_t nl = std::min<size_t>(std::strlen(e->d_name), 255), rl = (8 + nl + 1 + 3) & ~3ull;
        if (used + rl > size) { seekdir(d, here); break; }
        uint64_t o = buf + used;
        std::memset((void*)(uintptr_t)o, 0, rl);
        w32(o, (uint32_t)e->d_ino);
        w16(o + 4, (uint16_t)rl);
        w8(o + 6, e->d_type);   // (the same numbers: DT_DIR 4, DT_REG 8)
        w8(o + 7, (uint8_t)nl);
        std::memcpy((void*)(uintptr_t)(o + 8), e->d_name, nl);
        used += rl;
        if (getenv("KILN_TRACE_DIRS")) log("PS5 getdents %d: %s (type %d)", fd, e->d_name, e->d_type);
    }
    ret(c, used);
}
// ---- libkernel: reader/writer locks (handles as for mutexes)
struct RwLock { pthread_rwlock_t l; };
RwLock* rw_of(uint64_t h) {
    if (!h) return nullptr;
    if (uint64_t v = m64(h)) return (RwLock*)(uintptr_t)v;
    auto* r = new RwLock;
    pthread_rwlock_init(&r->l, nullptr);
    uint64_t expect = 0;
    if (__atomic_compare_exchange_n((uint64_t*)(uintptr_t)h, &expect, (uint64_t)(uintptr_t)r, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return r;
    pthread_rwlock_destroy(&r->l);
    delete r;
    return (RwLock*)(uintptr_t)expect;
}
template <int Op> int rw_op(uint64_t h) {
    if (Op == 0) { if (!h) return EINVAL; w64(h, 0); rw_of(h); return 0; }   // init
    if (Op == 1) {   // destroy
        if (!h) return EINVAL;
        if (uint64_t v = m64(h)) { auto* r = (RwLock*)(uintptr_t)v; pthread_rwlock_destroy(&r->l); delete r; w64(h, 0); }
        return 0;
    }
    RwLock* r = rw_of(h);
    if (!r) return EINVAL;
    switch (Op) {
    case 2: return pthread_rwlock_rdlock(&r->l);
    case 3: return pthread_rwlock_wrlock(&r->l);
    case 4: return pthread_rwlock_unlock(&r->l);
    case 5: return pthread_rwlock_tryrdlock(&r->l);
    default: return pthread_rwlock_trywrlock(&r->l);
    }
}
template <int Op> void sce_rw(K64* c) { sce(c, rw_op<Op>(pa(c, 0))); }
template <int Op> void px_rw(K64* c) { px(c, rw_op<Op>(pa(c, 0))); }

// ---- libkernel: asynchronous file reads and writes, done at once (the request is complete when submitted)
// a request: offset (8), length (8), buffer (8), result (8: -> {value (8), state (4)}), fd (4)
template <bool Write> void aio_submit(K64* c) {   // (requests, count, priority, ids out)
    uint64_t req = pa(c, 0), n = pa(c, 1), ids = pa(c, 3);
    static std::atomic<uint32_t> next_id{1};
    for (uint64_t k = 0; k < n; ++k) {
        uint64_t r = req + 40 * k;
        uint64_t off = m64(r), len = m64(r + 8), buf = m64(r + 16), res = m64(r + 24);
        int fd = (int)m32(r + 32);
        int64_t v = Write ? ::pwrite(fd, (const void*)(uintptr_t)buf, len, (off_t)off) : ::pread(fd, (void*)(uintptr_t)buf, len, (off_t)off);
        if (v < 0) v = (int64_t)sce_err(bsd_errno(errno));
        if (res) { w64(res, (uint64_t)v); w32(res + 8, 3); }   // completed
        if (ids) w32(ids + 4 * k, next_id++);
    }
    ret(c, 0);
}
void aio_wait(K64* c) { if (pa(c, 1)) w32(pa(c, 1), 3); ret(c, 0); }   // (id, state out, timeout): done
void aio_wait_many(K64* c) {   // (ids, count, states out, mode, timeout)
    for (uint64_t k = 0; k < pa(c, 1); ++k) if (pa(c, 2)) w32(pa(c, 2) + 4 * k, 3);
    ret(c, 0);
}
void aio_init_param(K64* c) { if (pa(c, 0)) std::memset((void*)(uintptr_t)pa(c, 0), 0, 0x40); ret(c, 0); }

// ---- the app's content: the temporary data folder is /temp0 (under the save folder, as all of the console's)
void sceAppContentTemporaryDataMount2(K64* c) {   // (option, mount point out: 16 bytes)
    if (uint64_t o = pa(c, 1)) { std::memset((void*)(uintptr_t)o, 0, 16); std::memcpy((void*)(uintptr_t)o, "/temp0", 6); }
    host_path("/temp0/x");
    ret(c, 0);
}

// the mapping holding an address (flags & 1: or the next one after it), from the process's own map:
// start (8), end (8), offset (8), protection (4), type (4), flags byte (bit 0 flexible, 1 direct, 4 committed), name
void sceKernelVirtualQuery(K64* c) {   // (address, flags, info out, info size)
    uint64_t a = pa(c, 0), out = pa(c, 2), room = pa(c, 3);
    bool next = pa(c, 1) & 1;
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) { ret(c, sce_err(EINVAL)); return; }
    char line[512];
    bool found = false;
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {};
    while (std::fgets(line, sizeof line, f)) {
        if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if ((a >= lo && a < hi) || (next && lo > a)) { found = true; break; }
    }
    std::fclose(f);
    if (!found) { ret(c, sce_err(EACCES)); return; }
    std::memset((void*)(uintptr_t)out, 0, std::min<uint64_t>(room ? room : 72, 72));
    w64(out, lo); w64(out + 8, hi);
    int prot = (perms[0] == 'r' ? SCE_PROT_CPU_READ | SCE_PROT_GPU_READ : 0) | (perms[1] == 'w' ? SCE_PROT_CPU_WRITE | SCE_PROT_GPU_WRITE : 0);
    w32(out + 24, (uint32_t)prot);
    w8(out + 32, perms[3] == 's' ? 0x12 : 0x11);   // committed; direct (shared) or flexible
    ret(c, 0);
}

// ---- Apr: the PS5's file reads by command buffer. Paths are resolved to file ids first; libSceAmpr's command buffers
// (the game's own memory) hold reads and completion signals; a submitted buffer is run on one worker thread, in order.
// The commands' format is PocketKiln's own (both sides are here): a header {opcode (4), bytes (4)} then the fields.
// The command buffer object is the game's: 0x18 bytes, as its SDK lays it out (type 2, flags 2, offset 4, commands 4,
// size 4, buffer 8).
struct AprFile { int fd = -1; uint64_t size = 0; std::string path; };
std::mutex g_apr_lock;
std::vector<AprFile> g_apr_files;   // id -> file (ids from 1)
std::map<std::string, uint32_t> g_apr_ids;
int apr_resolve(const std::string& g, uint32_t* id, uint64_t* size) {
    std::lock_guard<std::mutex> l(g_apr_lock);
    auto it = g_apr_ids.find(g);
    if (it == g_apr_ids.end()) {
        std::string h = host_path(g);
        int fd = ::open(h.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return ENOENT;
        struct stat st;
        ::fstat(fd, &st);
        g_apr_files.push_back({fd, (uint64_t)st.st_size, g});
        it = g_apr_ids.emplace(g, (uint32_t)g_apr_files.size()).first;
    }
    *id = it->second;
    *size = g_apr_files[it->second - 1].size;
    return 0;
}
// (prefix, paths, count, ids out, sizes out, error index out | results out): Each, a result per path; else stop at the
// first that fails and say which
void apr_resolve_all(K64* c, uint64_t prefix, uint64_t paths, uint64_t n, uint64_t ids, uint64_t sizes, uint64_t err_or_results, bool each) {
    std::string pre = prefix ? gstr(prefix, 1024) : "";
    int first = 0;
    for (uint64_t k = 0; k < n; ++k) {
        std::string g = pre + gstr(m64(paths + 8 * k), 1024);
        uint32_t id = 0;
        uint64_t size = 0;
        int e = apr_resolve(g, &id, &size);
        if (ids) w32(ids + 4 * k, id);
        if (sizes) w64(sizes + 8 * k, size);
        if (each) { if (err_or_results) w32(err_or_results + 4 * k, e ? sce_err(e) : 0); continue; }
        if (e) {
            log("Apr: %s not found", g.c_str());
            if (err_or_results) w32(err_or_results, (uint32_t)k);
            ret(c, sce_err(e));
            return;
        }
    }
    (void)first;
    ret(c, 0);
}
void sceKernelAprResolveFilepathsToIds(K64* c) { apr_resolve_all(c, 0, pa(c, 0), pa(c, 1), pa(c, 2), 0, pa(c, 3), false); }
void sceKernelAprResolveFilepathsToIdsAndFileSizes(K64* c) { apr_resolve_all(c, 0, pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), pa(c, 4), false); }
void sceKernelAprResolveFilepathsWithPrefixToIds(K64* c) { apr_resolve_all(c, pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), 0, pa(c, 4), false); }
void sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes(K64* c) { apr_resolve_all(c, pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), pa(c, 4), pa(c, 5), false); }
void sceKernelAprResolveFilepathsToIdsForEach(K64* c) { apr_resolve_all(c, 0, pa(c, 0), pa(c, 1), pa(c, 2), 0, pa(c, 3), true); }
void sceKernelAprResolveFilepathsToIdsAndFileSizesForEach(K64* c) { apr_resolve_all(c, 0, pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), pa(c, 4), true); }
void sceKernelAprResolveFilepathsWithPrefixToIdsForEach(K64* c) { apr_resolve_all(c, pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), 0, pa(c, 4), true); }
void sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach(K64* c) { apr_resolve_all(c, pa(c, 0), pa(c, 1), pa(c, 2), pa(c, 3), pa(c, 4), pa(c, 5), true); }
void sceKernelAprGetFileSize(K64* c) {
    std::lock_guard<std::mutex> l(g_apr_lock);
    uint32_t id = (uint32_t)pa(c, 0);
    if (!id || id > g_apr_files.size()) { ret(c, sce_err(ENOENT)); return; }
    if (pa(c, 1)) w64(pa(c, 1), g_apr_files[id - 1].size);
    ret(c, 0);
}

enum AprOp : uint32_t { OP_NOP, OP_READ, OP_WRITE_ADDR, OP_WRITE_COUNTER, OP_WAIT_ADDR, OP_WAIT_COUNTER, OP_EQUEUE,
                        OP_WRITE_TIME, OP_WRITE_FROM_COUNTER, OP_MARKER };
std::atomic<uint64_t> g_ampr_counters[256];
bool apr_compare(uint32_t cmp, uint64_t v, uint64_t ref) {
    constexpr uint64_t sign = 1ull << 63;
    switch (cmp) {
    case 0: return v == ref;
    case 1: return v > ref;
    case 2: return v < ref;
    case 3: return v != ref;
    case 4: return v - ref < sign;
    case 5: return (v ^ sign) > (ref ^ sign);
    case 6: return (v ^ sign) < (ref ^ sign);
    default: return true;
    }
}
void ps5_trigger_user_event(uint64_t equeue, int ident, uint64_t data);   // (event queues, below)
// runs one buffer's commands (copied when submitted)
void apr_run(const std::vector<uint8_t>& cmds) {
    size_t at = 0;
    auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, &cmds[o], 4); return v; };
    auto u64 = [&](size_t o) { uint64_t v; std::memcpy(&v, &cmds[o], 8); return v; };
    while (at + 8 <= cmds.size()) {
        uint32_t op = u32(at), bytes = u32(at + 4);
        if (bytes < 8 || at + bytes > cmds.size()) break;
        switch (op) {
        case OP_READ: {   // file id (4), pad (4), destination (8), length (8), offset (8)
            uint32_t id = u32(at + 8);
            uint64_t dst = u64(at + 16), len = u64(at + 24), off = u64(at + 32);
            int fd = -1;
            { std::lock_guard<std::mutex> l(g_apr_lock); if (id && id <= g_apr_files.size()) fd = g_apr_files[id - 1].fd; }
            uint64_t got = 0;
            while (fd >= 0 && got < len) {
                ssize_t r = ::pread(fd, (void*)(uintptr_t)(dst + got), len - got, (off_t)(off + got));
                if (r <= 0) break;
                got += (uint64_t)r;
            }
            if (got < len) std::memset((void*)(uintptr_t)(dst + got), 0, len - got);
            break;
        }
        case OP_WRITE_ADDR: w64(u64(at + 8), u64(at + 16)); break;
        case OP_WRITE_COUNTER: g_ampr_counters[u32(at + 8) & 255] = u64(at + 16); break;
        case OP_WAIT_ADDR: {   // address, reference, compare
            uint64_t a = u64(at + 8), ref = u64(at + 16);
            uint32_t cmp = u32(at + 24);
            for (int k = 0; !apr_compare(cmp, m64(a), ref) && k < 200000; ++k) usleep(50);
            break;
        }
        case OP_WAIT_COUNTER: {
            uint32_t ctr = u32(at + 8) & 255, cmp = u32(at + 12);
            uint64_t ref = u64(at + 16);
            for (int k = 0; !apr_compare(cmp, g_ampr_counters[ctr].load(), ref) && k < 200000; ++k) usleep(50);
            break;
        }
        case OP_EQUEUE: ps5_trigger_user_event(u64(at + 8), (int)u32(at + 16), u64(at + 24)); break;
        case OP_WRITE_TIME: {
            timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            w64(u64(at + 8), (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec);
            break;
        }
        case OP_WRITE_FROM_COUNTER: w64(u64(at + 8), g_ampr_counters[u32(at + 16) & 255].load()); break;
        default: break;   // nops and markers
        }
        at += bytes;
    }
}
// the worker: buffers in submission order; an id per submission, done when its commands have run
std::mutex g_aprq_lock;
std::condition_variable g_aprq_cv;
std::deque<std::pair<uint32_t, std::vector<uint8_t>>> g_aprq;
uint32_t g_apr_next = 1, g_apr_done = 0;
void apr_worker() {
    std::unique_lock<std::mutex> l(g_aprq_lock);
    while (true) {
        g_aprq_cv.wait(l, [] { return !g_aprq.empty(); });
        auto job = std::move(g_aprq.front());
        g_aprq.pop_front();
        l.unlock();
        apr_run(job.second);
        l.lock();
        g_apr_done = job.first;
        g_aprq_cv.notify_all();
    }
}
uint32_t apr_submit(uint64_t obj) {
    uint64_t base = m64(obj + 0x10);
    uint32_t used = m32(obj + 4);
    std::vector<uint8_t> cmds(used);
    if (base && used) std::memcpy(cmds.data(), (const void*)(uintptr_t)base, used);
    std::lock_guard<std::mutex> l(g_aprq_lock);
    static bool started = false;
    if (!started) { started = true; std::thread(apr_worker).detach(); }
    uint32_t id = g_apr_next++;
    g_aprq.push_back({id, std::move(cmds)});
    g_aprq_cv.notify_all();
    return id;
}
void apr_wait(uint32_t id) {
    std::unique_lock<std::mutex> l(g_aprq_lock);
    g_aprq_cv.wait(l, [&] { return (int32_t)(g_apr_done - id) >= 0; });
}
void sceKernelAprSubmitCommandBuffer(K64* c) { apr_submit(pa(c, 0)); ret(c, 0); }
void sceKernelAprSubmitCommandBufferAndGetId(K64* c) { uint32_t id = apr_submit(pa(c, 0)); if (pa(c, 2)) w32(pa(c, 2), id); ret(c, 0); }
void sceKernelAprSubmitCommandBufferAndGetResult(K64* c) {   // (buffer, priority, result out, id out)
    uint32_t id = apr_submit(pa(c, 0));
    if (pa(c, 2)) w32(pa(c, 2), 0);
    if (pa(c, 3)) w32(pa(c, 3), id);
    ret(c, 0);
}
void sceKernelAprWaitCommandBuffer(K64* c) { apr_wait((uint32_t)pa(c, 0)); ret(c, 0); }

// libSceAmpr: building command buffers
constexpr uint32_t AMPR_FULL = 0x80020000u + 12;   // (out of room: ENOMEM)
uint64_t cmd_bytes(uint32_t op, uint32_t extra = 0) {
    switch (op) {
    case OP_READ: return 40;
    case OP_WRITE_ADDR: case OP_WRITE_COUNTER: case OP_WRITE_FROM_COUNTER: return 24;
    case OP_WAIT_ADDR: case OP_EQUEUE: return 32;
    case OP_WAIT_COUNTER: return 24;
    case OP_WRITE_TIME: return 16;
    case OP_NOP: return std::max<uint32_t>(extra, 2) * 4;
    default: return 8;   // markers
    }
}
// appends a command: the header and the fields (written by fill at the command's start)
template <typename F> int emit(uint64_t obj, uint32_t op, uint64_t bytes, F fill) {
    uint64_t base = m64(obj + 0x10);
    uint32_t off = m32(obj + 4), size = m32(obj + 0xC);
    if (!base || off + bytes > size) return (int)AMPR_FULL;
    uint64_t at = base + off;
    std::memset((void*)(uintptr_t)at, 0, bytes);
    w32(at, op);
    w32(at + 4, (uint32_t)bytes);
    fill(at);
    w32(obj + 4, off + (uint32_t)bytes);
    w32(obj + 8, m32(obj + 8) + 1);
    return 0;
}
void ampr_ctor(K64* c) { std::memset((void*)(uintptr_t)pa(c, 0), 0, 0x18); ret(c, 0); }
void ampr_apr_ctor(K64* c) {   // (buffer, gather state, scatter state)
    std::memset((void*)(uintptr_t)pa(c, 0), 0, 0x18);
    w16(pa(c, 0), 1);   // an Apr buffer
    if (pa(c, 1)) w64(pa(c, 1), 0);
    if (pa(c, 2)) w64(pa(c, 2), 0);
    ret(c, 0);
}
void ampr_set_buffer(K64* c) {   // (buffer, memory, size)
    uint64_t o = pa(c, 0);
    w64(o + 0x10, pa(c, 1)); w32(o + 0xC, (uint32_t)pa(c, 2)); w32(o + 4, 0); w32(o + 8, 0);
    ret(c, 0);
}
void ampr_reset(K64* c) { w32(pa(c, 0) + 4, 0); w32(pa(c, 0) + 8, 0); ret(c, 0); }
void ampr_clear_buffer(K64* c) {   // gives the memory back: the buffer has none after
    uint64_t o = pa(c, 0), base = m64(o + 0x10);
    w64(o + 0x10, 0); w32(o + 0xC, 0); w32(o + 4, 0); w32(o + 8, 0);
    ret(c, base);
}
void ampr_base(K64* c) { ret(c, m64(pa(c, 0) + 0x10)); }
void ampr_offset(K64* c) { ret(c, m32(pa(c, 0) + 4)); }
void ampr_count(K64* c) { ret(c, m32(pa(c, 0) + 8)); }
void ampr_size(K64* c) { ret(c, m32(pa(c, 0) + 0xC)); }
void ampr_type(K64* c) { ret(c, m16(pa(c, 0))); }
// reads. The gather and scatter states (8 bytes each, the game's) remember the file and where the last read left off,
// for the Gather (more of the same file into the next bytes), Scatter (the file's next bytes elsewhere) forms: here
// a host record keyed by the state's address.
struct GsState { uint32_t id = 0; uint64_t dst = 0, off = 0; };
std::mutex g_gs_lock;
std::map<uint64_t, GsState> g_gs;
int ampr_read(uint64_t obj, uint32_t id, uint64_t dst, uint64_t len, uint64_t off) {
    return emit(obj, OP_READ, 40, [&](uint64_t at) { w32(at + 8, id); w64(at + 16, dst); w64(at + 24, len); w64(at + 32, off); });
}
void ampr_read_file(K64* c) {   // (buffer, gather state, scatter state, file id, destination, size, offset)
    uint64_t gs = pa(c, 1), dst = pa(c, 4), len = pa(c, 5), off = (uint64_t)pa(c, 6);
    uint32_t id = (uint32_t)pa(c, 3);
    { std::lock_guard<std::mutex> l(g_gs_lock); g_gs[gs] = {id, dst + len, off + len}; }
    ret(c, (uint32_t)ampr_read(pa(c, 0), id, dst, len, off));
}
void ampr_read_gather(K64* c) {   // (buffer, map state, gather/scatter state, size, offset): same file, next destination
    GsState st;
    { std::lock_guard<std::mutex> l(g_gs_lock); st = g_gs[pa(c, 2)]; g_gs[pa(c, 2)] = {st.id, st.dst + pa(c, 3), pa(c, 4) + pa(c, 3)}; }
    ret(c, (uint32_t)ampr_read(pa(c, 0), st.id, st.dst, pa(c, 3), pa(c, 4)));
}
void ampr_read_scatter(K64* c) {   // (buffer, map state, gather/scatter state, destination, size): same file, next bytes
    GsState st;
    { std::lock_guard<std::mutex> l(g_gs_lock); st = g_gs[pa(c, 2)]; g_gs[pa(c, 2)] = {st.id, pa(c, 3) + pa(c, 4), st.off + pa(c, 4)}; }
    ret(c, (uint32_t)ampr_read(pa(c, 0), st.id, pa(c, 3), pa(c, 4), st.off));
}
void ampr_read_gather_scatter(K64* c) {   // (buffer, map state, gather/scatter state, destination, size, offset)
    GsState st;
    { std::lock_guard<std::mutex> l(g_gs_lock); st = g_gs[pa(c, 2)]; g_gs[pa(c, 2)] = {st.id, pa(c, 3) + pa(c, 4), pa(c, 5) + pa(c, 4)}; }
    ret(c, (uint32_t)ampr_read(pa(c, 0), st.id, pa(c, 3), pa(c, 4), pa(c, 5)));
}
void ampr_reset_gs(K64* c) { ret(c, 0); }
void ampr_write_addr(K64* c) { ret(c, (uint32_t)emit(pa(c, 0), OP_WRITE_ADDR, 24, [&](uint64_t at) { w64(at + 8, pa(c, 1)); w64(at + 16, pa(c, 2)); })); }
void ampr_write_counter(K64* c) { ret(c, (uint32_t)emit(pa(c, 0), OP_WRITE_COUNTER, 24, [&](uint64_t at) { w32(at + 8, (uint8_t)pa(c, 1)); w64(at + 16, (uint32_t)pa(c, 2)); })); }
void ampr_wait_addr(K64* c) {   // (buffer, address, reference, compare, flush)
    ret(c, (uint32_t)emit(pa(c, 0), OP_WAIT_ADDR, 32, [&](uint64_t at) { w64(at + 8, pa(c, 1)); w64(at + 16, pa(c, 2)); w32(at + 24, (uint8_t)pa(c, 3)); }));
}
void ampr_wait_counter(K64* c) {   // (buffer, counter, reference, compare, flush)
    ret(c, (uint32_t)emit(pa(c, 0), OP_WAIT_COUNTER, 24, [&](uint64_t at) { w32(at + 8, (uint8_t)pa(c, 1)); w32(at + 12, (uint8_t)pa(c, 3)); w64(at + 16, (uint32_t)pa(c, 2)); }));
}
void ampr_equeue(K64* c) {   // (buffer, event queue, ident, data)
    ret(c, (uint32_t)emit(pa(c, 0), OP_EQUEUE, 32, [&](uint64_t at) { w64(at + 8, pa(c, 1)); w32(at + 16, (uint32_t)pa(c, 2)); w64(at + 24, pa(c, 3)); }));
}
void ampr_write_time(K64* c) { ret(c, (uint32_t)emit(pa(c, 0), OP_WRITE_TIME, 16, [&](uint64_t at) { w64(at + 8, pa(c, 1)); })); }
void ampr_write_from_counter(K64* c) { ret(c, (uint32_t)emit(pa(c, 0), OP_WRITE_FROM_COUNTER, 24, [&](uint64_t at) { w64(at + 8, pa(c, 1)); w32(at + 16, (uint8_t)pa(c, 2)); })); }
void ampr_nop(K64* c) { uint32_t d = (uint32_t)pa(c, 1); ret(c, (uint32_t)emit(pa(c, 0), OP_NOP, cmd_bytes(OP_NOP, d), [](uint64_t) {})); }
void ampr_marker(K64* c) { ret(c, (uint32_t)emit(pa(c, 0), OP_MARKER, 8, [](uint64_t) {})); }
template <uint32_t Op> void ampr_measure(K64* c) { ret(c, cmd_bytes(Op)); }
void ampr_measure_nop(K64* c) { ret(c, cmd_bytes(OP_NOP, (uint32_t)pa(c, 0))); }

// ---- libkernel: event queues. User events are what the game triggers (and Ampr's completions); a wait returns the
// triggered ones. An event (32 bytes): ident (8), filter (2), flags (2), fflags (4), data (8), user data (8).
struct Equeue {
    std::mutex mu;
    std::condition_variable cv;
    struct Ev { uint64_t ident; int16_t filter; uint64_t data, udata; bool triggered; };
    std::vector<Ev> evs;
    std::string name;
};
constexpr int16_t EVFILT_USER = -11;
Equeue* eq_of(uint64_t h) { return (Equeue*)(uintptr_t)h; }
void sceKernelCreateEqueue(K64* c) {   // (out, name)
    auto* q = new Equeue;
    q->name = gstr(pa(c, 1), 64);
    w64(pa(c, 0), (uint64_t)(uintptr_t)q);
    ret(c, 0);
}
void sceKernelDeleteEqueue(K64* c) { delete eq_of(pa(c, 0)); ret(c, 0); }
void add_user_event(uint64_t h, uint64_t ident, bool triggered) {
    Equeue* q = eq_of(h);
    if (!q) return;
    std::lock_guard<std::mutex> l(q->mu);
    for (auto& e : q->evs) if (e.ident == ident && e.filter == EVFILT_USER) return;
    q->evs.push_back({ident, EVFILT_USER, 0, 0, triggered});
}
void sceKernelAddUserEvent(K64* c) { add_user_event(pa(c, 0), (uint32_t)pa(c, 1), false); ret(c, 0); }
void sceKernelAddUserEventEdge(K64* c) { add_user_event(pa(c, 0), (uint32_t)pa(c, 1), false); ret(c, 0); }
void ps5_trigger_user_event(uint64_t h, int ident, uint64_t data) {
    Equeue* q = eq_of(h);
    if (!q) return;
    std::lock_guard<std::mutex> l(q->mu);
    bool found = false;
    for (auto& e : q->evs) if ((int)e.ident == ident) { e.triggered = true; e.data = data; found = true; }
    if (!found) q->evs.push_back({(uint64_t)(uint32_t)ident, EVFILT_USER, data, 0, true});
    q->cv.notify_all();
}
void sceKernelTriggerUserEvent(K64* c) { ps5_trigger_user_event(pa(c, 0), (int)pa(c, 1), pa(c, 2)); ret(c, 0); }
void sceKernelDeleteUserEvent(K64* c) {
    Equeue* q = eq_of(pa(c, 0));
    if (q) { std::lock_guard<std::mutex> l(q->mu); for (size_t k = 0; k < q->evs.size(); ++k) if ((int)q->evs[k].ident == (int)pa(c, 1)) { q->evs.erase(q->evs.begin() + k); break; } }
    ret(c, 0);
}
void sceKernelWaitEqueue(K64* c) {   // (queue, events out, room, count out, timeout in microseconds (pointer; null: no limit))
    Equeue* q = eq_of(pa(c, 0));
    uint64_t out = pa(c, 1), room = pa(c, 2), cnt = pa(c, 3), tmo = pa(c, 4);
    if (!q) { ret(c, sce_err(EBADF)); return; }
    std::unique_lock<std::mutex> l(q->mu);
    auto ready = [&] { for (auto& e : q->evs) if (e.triggered) return true; return false; };
    bool ok = true;
    if (tmo) ok = q->cv.wait_for(l, std::chrono::microseconds(m32(tmo)), ready);
    else q->cv.wait(l, ready);
    uint32_t n = 0;
    for (auto& e : q->evs) {
        if (!e.triggered || n >= room) continue;
        uint64_t o = out + 32ull * n++;
        w64(o, e.ident); w16(o + 8, (uint16_t)e.filter); w16(o + 10, 0); w32(o + 12, 0); w64(o + 16, e.data); w64(o + 24, e.udata);
        e.triggered = false;
    }
    if (cnt) w32(cnt, n);
    ret(c, ok ? 0 : sce_err(60));   // ETIMEDOUT
}
void sceKernelGetEventId(K64* c) { ret(c, m64(pa(c, 0))); }
void sceKernelGetEventFilter(K64* c) { ret(c, (uint64_t)(int64_t)(int16_t)m16(pa(c, 0) + 8)); }
void sceKernelGetEventData(K64* c) { ret(c, m64(pa(c, 0) + 16)); }
void sceKernelGetEventUserData(K64* c) { ret(c, m64(pa(c, 0) + 24)); }

// ---- libkernel: time and the process
int bsd_clock(int id) {   // FreeBSD clock ids
    switch (id) {
    case 0: return CLOCK_REALTIME;
    case 4: case 13: return CLOCK_MONOTONIC;    // MONOTONIC, MONOTONIC_PRECISE
    case 5: case 14: return CLOCK_MONOTONIC;    // UPTIME
    case 15: return CLOCK_PROCESS_CPUTIME_ID;
    case 16: return CLOCK_THREAD_CPUTIME_ID;
    default: return id == 9 || id == 10 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    }
}
template <bool Sce> void clock_gettime_(K64* c) {
    timespec ts;
    int r = ::clock_gettime(bsd_clock((int)pa(c, 0)), &ts);
    if (r == 0 && pa(c, 1)) { w64(pa(c, 1), (uint64_t)ts.tv_sec); w64(pa(c, 1) + 8, (uint64_t)ts.tv_nsec); }
    fret(c, Sce, r);
}
template <bool Sce> void gettimeofday_(K64* c) {
    timespec ts;
    ::clock_gettime(CLOCK_REALTIME, &ts);
    if (pa(c, 0)) { w64(pa(c, 0), (uint64_t)ts.tv_sec); w64(pa(c, 0) + 8, (uint64_t)(ts.tv_nsec / 1000)); }
    if (pa(c, 1)) { w32(pa(c, 1), 0); w32(pa(c, 1) + 4, 0); }
    ret(c, 0);
}
template <bool Sce> void nanosleep_(K64* c) {
    timespec ts{(time_t)m64(pa(c, 0)), (long)m64(pa(c, 0) + 8)};
    fret(c, Sce, ::nanosleep(&ts, nullptr));
}
void usleep_(K64* c) { ::usleep((useconds_t)pa(c, 0)); ret(c, 0); }
void getpid_(K64* c) { ret(c, 100); }   // (one process: the game)
void sceKernelGetCurrentCpu(K64* c) { ret(c, (uint32_t)std::max(0, sched_getcpu()) % 13); }
void getrusage_(K64* c) { if (pa(c, 1)) std::memset((void*)(uintptr_t)pa(c, 1), 0, 144); ret(c, 0); }
void sigprocmask_(K64* c) { if (pa(c, 2)) std::memset((void*)(uintptr_t)pa(c, 2), 0, 16); ret(c, 0); }
void ret_one(K64* c) { ret(c, 1); }

void sceKernelCheckReachability(K64* c) {
    struct stat st;
    ret(c, ::stat(host_path(gstr(pa(c, 0), 1024)).c_str(), &st) == 0 ? 0 : sce_err(2));
}

// ---- libc start-up: what the system's libc hands the kernel (kept; the game's exit runs them)
struct AtExit { uint64_t fn, arg, dso; };
std::mutex g_atexit_lock;
std::vector<AtExit> g_atexit;
uint64_t g_thread_dtors = 0, g_heap_api = 0;
void cxa_atexit(K64* c) {
    std::lock_guard<std::mutex> l(g_atexit_lock);
    g_atexit.push_back({pa(c, 0), pa(c, 1), pa(c, 2)});
    ret(c, 0);
}
void _sceKernelSetThreadDtors(K64* c) { g_thread_dtors = pa(c, 0); ret(c, 0); }
void _sceKernelSetThreadAtexitCount(K64* c) { ret(c, 0); }
void _sceKernelSetThreadAtexitReport(K64* c) { ret(c, 0); }
void _sceKernelRtldSetApplicationHeapAPI(K64* c) { g_heap_api = pa(c, 0); ret(c, 0); }   // the game's malloc, if it has one
void ret_zero(K64* c) { ret(c, 0); }

// ---- libc (libSceLibcInternal is a system module, not in a game's files): the host's own
// a guest function's variadic arguments in the SysV order: integers in the 6 registers then the stack, doubles in
// xmm0-7 then the stack (the two share the stack in order)
struct VaArgs {
    K64* c; int gp, fp; uint64_t stack;
    VaArgs(K64* c_, int first_gp) : c(c_), gp(first_gp), fp(0), stack(c_->r[4] + 8) {}
    uint64_t i() { static const int r[6] = {7, 6, 2, 1, 8, 9}; if (gp < 6) return c->r[r[gp++]]; uint64_t v = m64(stack); stack += 8; return v; }
    double d() { if (fp < 8) return c->x[fp++].fd[0]; double v = mf64(stack); stack += 8; return v; }
};
std::string gstr(uint64_t a, size_t max = 1 << 20) {
    std::string s;
    if (!a) return "(null)";
    for (size_t k = 0; k < max; ++k) { char ch = (char)m8(a + k); if (!ch) break; s += ch; }
    return s;
}
// printf formatting of a guest format string and arguments
std::string gformat(const std::string& f, VaArgs& va) {
    std::string out;
    for (size_t k = 0; k < f.size(); ++k) {
        if (f[k] != '%') { out += f[k]; continue; }
        size_t st = k++;
        if (k < f.size() && f[k] == '%') { out += '%'; continue; }
        std::string spec = "%";
        while (k < f.size() && std::strchr("-+ #0", f[k])) spec += f[k++];
        auto num = [&]() { if (k < f.size() && f[k] == '*') { spec += std::to_string((int)va.i()); ++k; } else while (k < f.size() && isdigit((unsigned char)f[k])) spec += f[k++]; };
        num();
        if (k < f.size() && f[k] == '.') { spec += f[k++]; num(); }
        std::string len;
        while (k < f.size() && std::strchr("hlLqjztI", f[k])) len += f[k++];
        if (k >= f.size()) { out += f.substr(st); break; }
        char conv = f[k];
        char buf[512];
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c': {
            uint64_t v = va.i();
            bool wide = len.find('l') != std::string::npos || len == "j" || len == "z" || len == "t" || len == "q" || len == "L";
            if (conv == 'c') { std::snprintf(buf, sizeof buf, (spec + "c").c_str(), (int)v); break; }
            if (wide) std::snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(), (long long)v);
            else if (len == "hh") std::snprintf(buf, sizeof buf, (spec + conv).c_str(), conv == 'd' || conv == 'i' ? (int)(int8_t)v : (int)(uint8_t)v);
            else if (len == "h") std::snprintf(buf, sizeof buf, (spec + conv).c_str(), conv == 'd' || conv == 'i' ? (int)(int16_t)v : (int)(uint16_t)v);
            else std::snprintf(buf, sizeof buf, (spec + conv).c_str(), (int)(uint32_t)v);
            break;
        }
        case 'p': std::snprintf(buf, sizeof buf, "0x%llx", (unsigned long long)va.i()); break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            std::snprintf(buf, sizeof buf, (spec + conv).c_str(), va.d()); break;
        case 's': { std::string a = gstr(va.i()); std::snprintf(buf, sizeof buf, (spec + "s").c_str(), a.c_str()); if (spec == "%") { out += a; continue; } break; }
        case 'n': va.i(); buf[0] = 0; break;
        default: out += f.substr(st, k - st + 1); continue;
        }
        out += buf;
    }
    return out;
}
void gputs(int stream, const std::string& s) { log("[game%s] %s", stream == 2 ? " stderr" : "", s.c_str()); }
void printf_(K64* c) { VaArgs va(c, 1); std::string s = gformat(gstr(pa(c, 0)), va); gputs(1, s); ret(c, s.size()); }
void fprintf_(K64* c) { VaArgs va(c, 2); std::string s = gformat(gstr(pa(c, 1)), va); gputs(2, s); ret(c, s.size()); }
void snprintf_(K64* c) {
    VaArgs va(c, 3);
    std::string s = gformat(gstr(pa(c, 2)), va);
    uint64_t dst = pa(c, 0), n = pa(c, 1);
    if (dst && n) { size_t k = std::min<size_t>(s.size(), n - 1); std::memcpy((void*)(uintptr_t)dst, s.data(), k); w8(dst + k, 0); }
    ret(c, s.size());
}
void snprintf_s_(K64* c) {   // (buffer, size, count, format, ...)
    VaArgs va(c, 4);
    std::string s = gformat(gstr(pa(c, 3)), va);
    uint64_t dst = pa(c, 0), n = pa(c, 1), cnt = pa(c, 2);
    if (!dst || !n) { ret(c, (uint64_t)-1); return; }
    size_t k = std::min<size_t>({s.size(), (size_t)n - 1, (size_t)cnt});
    std::memcpy((void*)(uintptr_t)dst, s.data(), k);
    w8(dst + k, 0);
    ret(c, k < s.size() ? (uint64_t)-1 : k);
}
template <typename T> void* P(T v) { return (void*)(uintptr_t)v; }
void memcpy_(K64* c) { std::memcpy(P(pa(c, 0)), P(pa(c, 1)), pa(c, 2)); ret(c, pa(c, 0)); }
void memmove_(K64* c) { std::memmove(P(pa(c, 0)), P(pa(c, 1)), pa(c, 2)); ret(c, pa(c, 0)); }
void memset_(K64* c) { std::memset(P(pa(c, 0)), (int)pa(c, 1), pa(c, 2)); ret(c, pa(c, 0)); }
void memcmp_(K64* c) { ret(c, (uint64_t)(int64_t)std::memcmp(P(pa(c, 0)), P(pa(c, 1)), pa(c, 2))); }
void strlen_(K64* c) { ret(c, std::strlen((const char*)P(pa(c, 0)))); }
void strcmp_(K64* c) { ret(c, (uint64_t)(int64_t)std::strcmp((const char*)P(pa(c, 0)), (const char*)P(pa(c, 1)))); }
void strncpy_(K64* c) { std::strncpy((char*)P(pa(c, 0)), (const char*)P(pa(c, 1)), pa(c, 2)); ret(c, pa(c, 0)); }
void strncat_(K64* c) { std::strncat((char*)P(pa(c, 0)), (const char*)P(pa(c, 1)), pa(c, 2)); ret(c, pa(c, 0)); }
void strstr_(K64* c) { ret(c, (uint64_t)(uintptr_t)std::strstr((const char*)P(pa(c, 0)), (const char*)P(pa(c, 1)))); }
void strncpy_s_(K64* c) {   // (dst, dst size, src, count): 0, or an error with dst emptied
    char* d = (char*)P(pa(c, 0)); uint64_t n = pa(c, 1); const char* sr = (const char*)P(pa(c, 2)); uint64_t cnt = pa(c, 3);
    if (!d || !n) { ret(c, EINVAL); return; }
    if (!sr) { d[0] = 0; ret(c, EINVAL); return; }
    size_t len = strnlen(sr, cnt);
    if (len >= n) { d[0] = 0; ret(c, ERANGE); return; }
    std::memcpy(d, sr, len); d[len] = 0; ret(c, 0);
}
void free_(K64* c) { std::free(P(pa(c, 0))); }
void memalign_(K64* c) {
    uint64_t al = std::max<uint64_t>(pa(c, 0), 16), n = pa(c, 1);
    void* p = nullptr;
    if (posix_memalign(&p, al, n ? n : 1)) p = nullptr;
    ret(c, (uint64_t)(uintptr_t)p);
}
void abort_(K64* c) { fatal("the game called abort (return address %#llx)", (unsigned long long)m64(c->r[4])); }
void pure_virtual_(K64* c) { fatal("the game called a pure virtual function (return address %#llx)", (unsigned long long)m64(c->r[4])); }
void stoul_(K64* c) {   // _Stoul(string, end pointer, base)
    char* end = nullptr;
    unsigned long v = std::strtoul((const char*)P(pa(c, 0)), &end, (int)pa(c, 2));
    if (pa(c, 1)) w64(pa(c, 1), (uint64_t)(uintptr_t)end);
    ret(c, v);
}
void qsort_(K64* c) {
    uint64_t base = pa(c, 0), n = pa(c, 1), sz = pa(c, 2), cmp = pa(c, 3);
    // insertion sort through the guest's comparator (keeps it on this thread, no host callback trampolines)
    std::vector<uint8_t> tmp(sz);
    for (uint64_t i = 1; i < n; ++i) {
        std::memcpy(tmp.data(), P(base + i * sz), sz);
        uint64_t j = i;
        while (j > 0 && (int32_t)call_guest_sysv(cmp, {base + (j - 1) * sz, (uint64_t)(uintptr_t)tmp.data()}) > 0) {
            std::memcpy(P(base + j * sz), P(base + (j - 1) * sz), sz);
            --j;
        }
        std::memcpy(P(base + j * sz), tmp.data(), sz);
    }
}
// __cxa_guard_acquire(guard): 1 if the caller must run the static's constructor (then __cxa_guard_release), 0 if done
std::recursive_mutex g_guard_lock;
void cxa_guard_acquire(K64* c) {
    uint64_t g = pa(c, 0);
    if (m8(g)) { ret(c, 0); return; }
    g_guard_lock.lock();
    if (m8(g)) { g_guard_lock.unlock(); ret(c, 0); return; }
    ret(c, 1);   // released by __cxa_guard_release (or abort)
}
void cxa_guard_release(K64* c) { w8(pa(c, 0), 1); g_guard_lock.unlock(); }
void cxa_guard_abort(K64* c) { (void)c; g_guard_lock.unlock(); }
void cxa_finalize(K64* c) { (void)c; }
// float maths: arguments and result in xmm0 (and xmm1)
float f0(K64* c) { return c->x[0].f[0]; }
float f1(K64* c) { return c->x[1].f[0]; }
void retfl(K64* c, float v) { std::memset(&c->x[0], 0, 16); c->x[0].f[0] = v; }
void sinf_(K64* c) { retfl(c, std::sin(f0(c))); }
void cosf_(K64* c) { retfl(c, std::cos(f0(c))); }
void expf_(K64* c) { retfl(c, std::exp(f0(c))); }
void logf_(K64* c) { retfl(c, std::log(f0(c))); }
void atan2f_(K64* c) { retfl(c, std::atan2(f0(c), f1(c))); }
void hypotf_(K64* c) { retfl(c, std::hypot(f0(c), f1(c))); }
void sincosf_(K64* c) { float x = f0(c); wf32(pa(c, 0), std::sin(x)); wf32(pa(c, 1), std::cos(x)); }
void ldexp_(K64* c) { double v = std::ldexp(c->x[0].fd[0], (int)pa(c, 0)); std::memset(&c->x[0], 0, 16); c->x[0].fd[0] = v; }

}  // namespace

// Message dialogs (sceMsgDialog): a game shows errors with them. The text is logged (found by following the
// parameters' pointers, safely) and the dialog reported as closed with OK.
static bool safe_read(uint64_t a, void* out, size_t n) {
    struct iovec l{out, n}, r{(void*)a, n};
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n;
}
static void log_strings(uint64_t p, int depth, std::set<uint64_t>& seen) {
    if (depth > 2 || !p || !seen.insert(p).second) return;
    uint64_t words[24];
    if (!safe_read(p, words, sizeof words)) return;
    for (uint64_t w : words) {
        char buf[512];
        if (w < 0x10000 || !safe_read(w, buf, 64)) continue;
        size_t n = 0;
        while (n < 64 && buf[n] && ((uint8_t)buf[n] >= 0x20 || buf[n] == '\n')) ++n;
        if (n >= 4 && (n == 64 || !buf[n])) {
            if (safe_read(w, buf, sizeof buf - 1)) { buf[sizeof buf - 1] = 0; log("PS5 message dialog text: %s", buf); }
        } else log_strings(w, depth + 1, seen);
    }
}
static void sceMsgDialogOpen(K64* c) {
    std::set<uint64_t> seen;
    log("PS5 message dialog opened");
    log_strings(c->r[7], 0, seen);
    c->r[0] = 0;
}
static void sceMsgDialogUpdateStatus(K64* c) { c->r[0] = 3; }   // finished
static void sceMsgDialogGetResult(K64* c) {
    uint64_t r = c->r[7];
    if (r) { uint32_t z[2] = {0, 1}; memcpy((void*)r, z, 8); }   // result OK, the first button
    c->r[0] = 0;
}
static void sce_ok(K64* c) { c->r[0] = 0; }

void register_ps5() {
    // NIDs worked out here must match the games': a known one checks the hash
    if (sha1_nid("printf") != "hcuQgD53UxM") fatal("PS5 NID computation is wrong (%s)", sha1_nid("printf").c_str());
    reg("libkernel", "sceKernelGetProcParam", sceKernelGetProcParam);
    reg("libSceMsgDialog", "sceMsgDialogInitialize", sce_ok);
    reg("libSceMsgDialog", "sceMsgDialogOpen", sceMsgDialogOpen);
    reg("libSceMsgDialog", "sceMsgDialogUpdateStatus", sceMsgDialogUpdateStatus);
    reg("libSceMsgDialog", "sceMsgDialogGetResult", sceMsgDialogGetResult);
    reg("libSceMsgDialog", "sceMsgDialogTerminate", sce_ok);
    reg("libSceMsgDialog", "sceMsgDialogClose", sce_ok);
    reg("libSceCommonDialog", "sceCommonDialogInitialize", sce_ok);
    reg("libkernel", "sceKernelUsleep", sceKernelUsleep);
    reg("libkernel", "sceKernelGetProcessTime", sceKernelGetProcessTime);
    reg("libkernel", "sceKernelReadTsc", sceKernelReadTsc);
    reg("libkernel", "sceKernelGetTscFrequency", sceKernelGetTscFrequency);
    reg("libkernel", "sceKernelGetProcessTimeCounter", sceKernelGetProcessTimeCounter);
    reg("libkernel", "sceKernelGetProcessTimeCounterFrequency", sceKernelGetProcessTimeCounterFrequency);
    // mutexes (the POSIX names live in libkernel and libScePosix)
    reg("libkernel", "scePthreadMutexattrInit", scePthreadMutexattrInit);
    reg("libkernel", "scePthreadMutexattrDestroy", scePthreadMutexattrDestroy);
    reg("libkernel", "scePthreadMutexattrSettype", scePthreadMutexattrSettype);
    reg("libkernel", "scePthreadMutexattrSetprotocol", scePthreadMutexattrSetprotocol);
    reg("libkernel", "scePthreadMutexInit", scePthreadMutexInit);
    reg("libkernel", "scePthreadMutexDestroy", scePthreadMutexDestroy);
    reg("libkernel", "scePthreadMutexLock", scePthreadMutexLock);
    reg("libkernel", "scePthreadMutexTrylock", scePthreadMutexTrylock);
    reg("libkernel", "scePthreadMutexUnlock", scePthreadMutexUnlock);
    for (const char* lib : {"libkernel", "libScePosix"}) {
        reg(lib, "pthread_mutexattr_init", pthread_mutexattr_init_);
        reg(lib, "pthread_mutexattr_destroy", pthread_mutexattr_destroy_);
        reg(lib, "pthread_mutexattr_settype", pthread_mutexattr_settype_);
        reg(lib, "pthread_mutexattr_setprotocol", pthread_mutexattr_setprotocol_);
        reg(lib, "pthread_mutex_init", pthread_mutex_init_);
        reg(lib, "pthread_mutex_destroy", pthread_mutex_destroy_);
        reg(lib, "pthread_mutex_lock", pthread_mutex_lock_);
        reg(lib, "pthread_mutex_trylock", pthread_mutex_trylock_);
        reg(lib, "pthread_mutex_unlock", pthread_mutex_unlock_);
    }
    // condition variables
    reg("libkernel", "scePthreadCondInit", scePthreadCondInit); reg("libkernel", "scePthreadCondDestroy", scePthreadCondDestroy);
    reg("libkernel", "scePthreadCondSignal", scePthreadCondSignal); reg("libkernel", "scePthreadCondBroadcast", scePthreadCondBroadcast);
    reg("libkernel", "scePthreadCondWait", scePthreadCondWait); reg("libkernel", "scePthreadCondTimedwait", scePthreadCondTimedwait);
    reg("libkernel", "scePthreadCondattrInit", scePthreadCondattrInit); reg("libkernel", "scePthreadCondattrDestroy", scePthreadCondattrDestroy);
    for (const char* lib : {"libkernel", "libScePosix"}) {
        reg(lib, "pthread_cond_init", pthread_cond_init_); reg(lib, "pthread_cond_destroy", pthread_cond_destroy_);
        reg(lib, "pthread_cond_signal", pthread_cond_signal_); reg(lib, "pthread_cond_broadcast", pthread_cond_broadcast_);
        reg(lib, "pthread_cond_wait", pthread_cond_wait_); reg(lib, "pthread_cond_timedwait", pthread_cond_timedwait_);
    }
    // memory
    reg("libkernel", "sceKernelBatchMap", sceKernelBatchMap);
    reg("libkernel", "sceKernelBatchMap2", sceKernelBatchMap2);
    reg("libkernel", "scePthreadSelf", scePthreadSelf);
    reg("libkernel", "pthread_self", scePthreadSelf);
    reg("libScePosix", "pthread_self", scePthreadSelf);
    reg("libkernel", "__error", error_);
    // threads
    const char* lk = "libkernel";
    reg(lk, "scePthreadCreate", scePthreadCreate); reg(lk, "scePthreadJoin", scePthreadJoin);
    reg(lk, "scePthreadDetach", scePthreadDetach); reg(lk, "scePthreadExit", scePthreadExit);
    reg(lk, "scePthreadEqual", scePthreadEqual); reg(lk, "scePthreadGetthreadid", scePthreadGetthreadid);
    reg(lk, "scePthreadYield", scePthreadYield); reg(lk, "scePthreadGetname", scePthreadGetname);
    reg(lk, "scePthreadSetaffinity", ok0); reg(lk, "scePthreadGetaffinity", scePthreadGetaffinity);
    reg(lk, "scePthreadSetprio", ok0); reg(lk, "scePthreadGetprio", scePthreadGetprio);
    reg(lk, "scePthreadRename", ok0); reg(lk, "scePthreadSetName", ok0);
    reg(lk, "scePthreadAttrInit", scePthreadAttrInit); reg(lk, "scePthreadAttrDestroy", scePthreadAttrDestroy);
    reg(lk, "scePthreadAttrSetstacksize", attr_set<0>); reg(lk, "scePthreadAttrGetstacksize", attr_get<0>);
    reg(lk, "scePthreadAttrSetdetachstate", attr_set<1>); reg(lk, "scePthreadAttrGetdetachstate", attr_get<1>);
    reg(lk, "scePthreadAttrSetinheritsched", attr_set<2>); reg(lk, "scePthreadAttrSetschedpolicy", attr_set<3>);
    reg(lk, "scePthreadAttrSetschedparam", attr_set<4>); reg(lk, "scePthreadAttrGetschedparam", attr_get<4>);
    reg(lk, "scePthreadAttrSetaffinity", attr_set<5>); reg(lk, "scePthreadAttrGetaffinity", attr_get<5>);
    reg(lk, "scePthreadAttrGet", scePthreadAttrGet);
    reg(lk, "scePthreadOnce", scePthreadOnce);
    reg(lk, "scePthreadKeyCreate", scePthreadKeyCreate); reg(lk, "scePthreadKeyDelete", scePthreadKeyDelete);
    reg(lk, "scePthreadSetspecific", scePthreadSetspecific); reg(lk, "scePthreadGetspecific", scePthreadGetspecific);
    for (const char* lib : {"libkernel", "libScePosix"}) {
        reg(lib, "pthread_create", pthread_create_); reg(lib, "pthread_create_name_np", pthread_create_name_np_);
        reg(lib, "pthread_join", pthread_join_); reg(lib, "pthread_detach", pthread_detach_);
        reg(lib, "pthread_exit", scePthreadExit); reg(lib, "pthread_equal", scePthreadEqual);
        reg(lib, "sched_yield", scePthreadYield); reg(lib, "pthread_yield", scePthreadYield);
        reg(lib, "pthread_attr_init", pthread_attr_init_); reg(lib, "pthread_attr_destroy", pthread_attr_destroy_);
        reg(lib, "pthread_attr_setstacksize", attr_set<0>); reg(lib, "pthread_attr_getstacksize", attr_get<0>);
        reg(lib, "pthread_attr_setdetachstate", attr_set<1>); reg(lib, "pthread_attr_getdetachstate", attr_get<1>);
        reg(lib, "pthread_attr_setinheritsched", attr_set<2>); reg(lib, "pthread_attr_setschedpolicy", attr_set<3>);
        reg(lib, "pthread_attr_setschedparam", attr_set<4>); reg(lib, "pthread_attr_getschedparam", attr_get<4>);
        reg(lib, "pthread_attr_setsolosched_np", ok0);
        reg(lib, "pthread_getschedparam", ok0); reg(lib, "pthread_setschedparam", ok0);
        reg(lib, "sched_get_priority_max", ok0); reg(lib, "sched_get_priority_min", ok0);
        reg(lib, "pthread_once", scePthreadOnce);
        reg(lib, "pthread_key_create", pthread_key_create_); reg(lib, "pthread_key_delete", scePthreadKeyDelete);
        reg(lib, "pthread_setspecific", scePthreadSetspecific); reg(lib, "pthread_getspecific", scePthreadGetspecific);
    }
    // files: sce* names return SCE errors, the others -1 and errno
    for (const char* lib : {"libkernel", "libScePosix"}) {
        for (const char* n : {"open", "_open"}) reg(lib, n, open_<false>);
        for (const char* n : {"close", "_close"}) reg(lib, n, close_<false>);
        for (const char* n : {"read", "_read"}) reg(lib, n, read_<false>);
        for (const char* n : {"write", "_write"}) reg(lib, n, write_<false>);
        reg(lib, "pread", pread_<false>); reg(lib, "pwrite", pwrite_<false>); reg(lib, "lseek", lseek_<false>);
        reg(lib, "stat", stat_<false>); reg(lib, "fstat", fstat_<false>); reg(lib, "mkdir", mkdir_<false>);
        reg(lib, "rmdir", rmdir_<false>); reg(lib, "unlink", unlink_<false>); reg(lib, "rename", rename_<false>);
        reg(lib, "fsync", fsync_<false>); reg(lib, "ftruncate", ftruncate_<false>); reg(lib, "getdents", getdents_<false>);
    }
    reg("libkernel", "sceKernelOpen", open_<true>); reg("libkernel", "sceKernelClose", close_<true>);
    reg("libkernel", "sceKernelRead", read_<true>); reg("libkernel", "sceKernelWrite", write_<true>);
    reg("libkernel", "sceKernelPread", pread_<true>); reg("libkernel", "sceKernelPwrite", pwrite_<true>);
    reg("libkernel", "sceKernelLseek", lseek_<true>); reg("libkernel", "sceKernelStat", stat_<true>);
    reg("libkernel", "sceKernelFstat", fstat_<true>); reg("libkernel", "sceKernelMkdir", mkdir_<true>);
    reg("libkernel", "sceKernelRmdir", rmdir_<true>); reg("libkernel", "sceKernelUnlink", unlink_<true>);
    reg("libkernel", "sceKernelRename", rename_<true>); reg("libkernel", "sceKernelFsync", fsync_<true>);
    reg("libkernel", "sceKernelFtruncate", ftruncate_<true>); reg("libkernel", "sceKernelGetdents", getdents_<true>);
    reg("libkernel", "sceKernelCheckReachability", sceKernelCheckReachability);
    // reader/writer locks
    reg("libkernel", "scePthreadRwlockInit", sce_rw<0>); reg("libkernel", "scePthreadRwlockDestroy", sce_rw<1>);
    reg("libkernel", "scePthreadRwlockRdlock", sce_rw<2>); reg("libkernel", "scePthreadRwlockWrlock", sce_rw<3>);
    reg("libkernel", "scePthreadRwlockUnlock", sce_rw<4>); reg("libkernel", "scePthreadRwlockTryrdlock", sce_rw<5>);
    reg("libkernel", "scePthreadRwlockTrywrlock", sce_rw<6>);
    for (const char* lib : {"libkernel", "libScePosix"}) {
        reg(lib, "pthread_rwlock_init", px_rw<0>); reg(lib, "pthread_rwlock_destroy", px_rw<1>);
        reg(lib, "pthread_rwlock_rdlock", px_rw<2>); reg(lib, "pthread_rwlock_wrlock", px_rw<3>);
        reg(lib, "pthread_rwlock_unlock", px_rw<4>); reg(lib, "pthread_rwlock_tryrdlock", px_rw<5>);
        reg(lib, "pthread_rwlock_trywrlock", px_rw<6>);
    }
    // asynchronous files
    reg("libkernel", "sceKernelAioInitializeParam", aio_init_param); reg("libkernel", "sceKernelAioInitializeImpl", ret_zero);
    reg("libkernel", "sceKernelAioSubmitReadCommands", aio_submit<false>);
    reg("libkernel", "sceKernelAioSubmitReadCommandsMultiple", aio_submit<false>);
    reg("libkernel", "sceKernelAioSubmitWriteCommands", aio_submit<true>);
    reg("libkernel", "sceKernelAioSubmitWriteCommandsMultiple", aio_submit<true>);
    reg("libkernel", "sceKernelAioWaitRequest", aio_wait); reg("libkernel", "sceKernelAioPollRequest", aio_wait);
    reg("libkernel", "sceKernelAioWaitRequests", aio_wait_many); reg("libkernel", "sceKernelAioPollRequests", aio_wait_many);
    reg("libkernel", "sceKernelAioDeleteRequest", ret_zero); reg("libkernel", "sceKernelAioDeleteRequests", ret_zero);
    reg("libkernel", "sceKernelAioCancelRequest", ret_zero);
    // system modules are all loaded already; the app's content
    reg("libSceSysmodule", "sceSysmoduleLoadModule", ret_zero); reg("libSceSysmodule", "sceSysmoduleUnloadModule", ret_zero);
    reg("libSceSysmodule", "sceSysmoduleIsLoaded", ret_zero); reg("libSceSysmodule", "sceSysmoduleLoadModuleInternal", ret_zero);
    reg("libSceAppContent", "sceAppContentInitialize", ret_zero);
    reg("libSceAppContent", "sceAppContentTemporaryDataMount2", sceAppContentTemporaryDataMount2);
    reg(lk, "sceKernelVirtualQuery", sceKernelVirtualQuery);
    // Apr and Ampr
    reg(lk, "sceKernelAprResolveFilepathsToIds", sceKernelAprResolveFilepathsToIds);
    reg(lk, "sceKernelAprResolveFilepathsToIdsAndFileSizes", sceKernelAprResolveFilepathsToIdsAndFileSizes);
    reg(lk, "sceKernelAprResolveFilepathsWithPrefixToIds", sceKernelAprResolveFilepathsWithPrefixToIds);
    reg(lk, "sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes", sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes);
    reg(lk, "sceKernelAprResolveFilepathsToIdsForEach", sceKernelAprResolveFilepathsToIdsForEach);
    reg(lk, "sceKernelAprResolveFilepathsToIdsAndFileSizesForEach", sceKernelAprResolveFilepathsToIdsAndFileSizesForEach);
    reg(lk, "sceKernelAprResolveFilepathsWithPrefixToIdsForEach", sceKernelAprResolveFilepathsWithPrefixToIdsForEach);
    reg(lk, "sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach", sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach);
    reg(lk, "sceKernelAprGetFileSize", sceKernelAprGetFileSize);
    reg(lk, "sceKernelAprSubmitCommandBuffer", sceKernelAprSubmitCommandBuffer);
    reg(lk, "sceKernelAprSubmitCommandBufferAndGetId", sceKernelAprSubmitCommandBufferAndGetId);
    reg(lk, "sceKernelAprSubmitCommandBufferAndGetResult", sceKernelAprSubmitCommandBufferAndGetResult);
    reg(lk, "sceKernelAprWaitCommandBuffer", sceKernelAprWaitCommandBuffer);
    const char* am = "libSceAmpr";
    reg(am, "sceAmprCommandBufferConstructor", ampr_ctor); reg(am, "sceAmprCommandBufferDestructor", ret_zero);
    reg(am, "sceAmprAprCommandBufferConstructor", ampr_apr_ctor); reg(am, "sceAmprAprCommandBufferDestructor", ret_zero);
    reg(am, "sceAmprCommandBufferSetBuffer", ampr_set_buffer); reg(am, "sceAmprCommandBufferReset", ampr_reset);
    reg(am, "sceAmprCommandBufferClearBuffer", ampr_clear_buffer);
    reg(am, "sceAmprCommandBufferGetBufferBaseAddress", ampr_base); reg(am, "sceAmprCommandBufferGetCurrentOffset", ampr_offset);
    reg(am, "sceAmprCommandBufferGetNumCommands", ampr_count); reg(am, "sceAmprCommandBufferGetSize", ampr_size);
    reg(am, "sceAmprCommandBufferGetType", ampr_type);
    reg(am, "sceAmprAprCommandBufferReadFile", ampr_read_file);
    reg(am, "sceAmprAprCommandBufferReadFileGather", ampr_read_gather);
    reg(am, "sceAmprAprCommandBufferReadFileScatter", ampr_read_scatter);
    reg(am, "sceAmprAprCommandBufferReadFileGatherScatter", ampr_read_gather_scatter);
    reg(am, "sceAmprAprCommandBufferResetGatherScatterState", ampr_reset_gs);
    reg(am, "sceAmprCommandBufferWriteAddressOnCompletion", ampr_write_addr);
    reg(am, "sceAmprCommandBufferWriteCounterOnCompletion", ampr_write_counter);
    reg(am, "sceAmprCommandBufferWaitOnAddress", ampr_wait_addr); reg(am, "sceAmprCommandBufferWaitOnCounter", ampr_wait_counter);
    reg(am, "sceAmprCommandBufferWriteKernelEventQueueOnCompletion", ampr_equeue);
    reg(am, "sceAmprCommandBufferWriteAddressFromTimeCounterOnCompletion", ampr_write_time);
    reg(am, "sceAmprCommandBufferWriteAddressFromCounterOnCompletion", ampr_write_from_counter);
    reg(am, "sceAmprCommandBufferWriteAddressFromCounterPairOnCompletion", ampr_write_from_counter);
    reg(am, "sceAmprCommandBufferNop", ampr_nop); reg(am, "sceAmprCommandBufferNopWithData", ampr_nop);
    reg(am, "sceAmprCommandBufferConstructNop", ampr_marker); reg(am, "sceAmprCommandBufferConstructMarker", ampr_marker);
    for (const char* n : {"sceAmprCommandBufferPushMarker", "sceAmprCommandBufferPushMarkerWithColor", "sceAmprCommandBufferPopMarker",
                          "sceAmprCommandBufferSetMarker", "sceAmprCommandBufferSetMarkerWithColor"})
        reg(am, n, ampr_marker);
    reg(am, "sceAmprMeasureCommandSizeReadFile", ampr_measure<OP_READ>);
    reg(am, "sceAmprMeasureCommandSizeReadFileGather", ampr_measure<OP_READ>);
    reg(am, "sceAmprMeasureCommandSizeReadFileScatter", ampr_measure<OP_READ>);
    reg(am, "sceAmprMeasureCommandSizeReadFileGatherScatter", ampr_measure<OP_READ>);
    reg(am, "sceAmprMeasureCommandSizeResetGatherScatterState", ampr_measure<OP_MARKER>);
    reg(am, "sceAmprMeasureCommandSizeWriteAddressOnCompletion", ampr_measure<OP_WRITE_ADDR>);
    reg(am, "sceAmprMeasureCommandSizeWriteCounterOnCompletion", ampr_measure<OP_WRITE_COUNTER>);
    reg(am, "sceAmprMeasureCommandSizeWaitOnAddress", ampr_measure<OP_WAIT_ADDR>);
    reg(am, "sceAmprMeasureCommandSizeWaitOnCounter", ampr_measure<OP_WAIT_COUNTER>);
    reg(am, "sceAmprMeasureCommandSizeWriteKernelEventQueueOnCompletion", ampr_measure<OP_EQUEUE>);
    reg(am, "sceAmprMeasureCommandSizeNop", ampr_measure_nop); reg(am, "sceAmprMeasureCommandSizeNopWithData", ampr_measure_nop);
    for (const char* n : {"sceAmprMeasureCommandSizePushMarker", "sceAmprMeasureCommandSizePushMarkerWithColor",
                          "sceAmprMeasureCommandSizePopMarker", "sceAmprMeasureCommandSizeSetMarker", "sceAmprMeasureCommandSizeSetMarkerWithColor"})
        reg(am, n, ampr_measure<OP_MARKER>);
    // event queues
    reg(lk, "sceKernelCreateEqueue", sceKernelCreateEqueue); reg(lk, "sceKernelDeleteEqueue", sceKernelDeleteEqueue);
    reg(lk, "sceKernelAddUserEvent", sceKernelAddUserEvent); reg(lk, "sceKernelAddUserEventEdge", sceKernelAddUserEventEdge);
    reg(lk, "sceKernelTriggerUserEvent", sceKernelTriggerUserEvent); reg(lk, "sceKernelDeleteUserEvent", sceKernelDeleteUserEvent);
    reg(lk, "sceKernelWaitEqueue", sceKernelWaitEqueue);
    reg(lk, "sceKernelGetEventId", sceKernelGetEventId); reg(lk, "sceKernelGetEventFilter", sceKernelGetEventFilter);
    reg(lk, "sceKernelGetEventData", sceKernelGetEventData); reg(lk, "sceKernelGetEventUserData", sceKernelGetEventUserData);
    // time and the process
    for (const char* lib : {"libkernel", "libScePosix"}) {
        reg(lib, "clock_gettime", clock_gettime_<false>); reg(lib, "gettimeofday", gettimeofday_<false>);
        reg(lib, "nanosleep", nanosleep_<false>); reg(lib, "_nanosleep", nanosleep_<false>); reg(lib, "usleep", usleep_);
        reg(lib, "getpid", getpid_); reg(lib, "getrusage", getrusage_); reg(lib, "_sigprocmask", sigprocmask_);
        reg(lib, "sigprocmask", sigprocmask_);
    }
    reg("libkernel", "sceKernelClockGettime", clock_gettime_<true>); reg("libkernel", "sceKernelGettimeofday", gettimeofday_<true>);
    reg("libkernel", "sceKernelNanosleep", nanosleep_<true>); reg("libkernel", "sceKernelGetCurrentCpu", sceKernelGetCurrentCpu);
    reg("libkernel", "sceKernelIsNeoMode", ret_zero); reg("libkernel", "sceKernelIsAddressSanitizerEnabled", ret_zero);
    reg("libkernel", "sceKernelGetSanitizerMallocReplaceExternal", ret_zero);
    reg("libkernel", "sceKernelGetDirectMemorySize", sceKernelGetDirectMemorySize);
    reg("libkernel", "sceKernelAllocateDirectMemory", sceKernelAllocateDirectMemory);
    reg("libkernel", "sceKernelAllocateMainDirectMemory", sceKernelAllocateMainDirectMemory);
    reg("libkernel", "sceKernelReleaseDirectMemory", sceKernelReleaseDirectMemory);
    reg("libkernel", "sceKernelMapDirectMemory", sceKernelMapDirectMemory);
    reg("libkernel", "sceKernelMapDirectMemory2", sceKernelMapDirectMemory2);
    reg("libkernel", "sceKernelMapNamedFlexibleMemory", sceKernelMapNamedFlexibleMemory);
    reg("libkernel", "sceKernelReserveVirtualRange", sceKernelReserveVirtualRange);
    reg("libkernel", "sceKernelMunmap", sceKernelMunmap);
    reg("libkernel", "sceKernelMprotect", sceKernelMprotect);
    // libc
    const char* lc = "libSceLibcInternal";
    reg(lc, "printf", printf_); reg(lc, "fprintf", fprintf_); reg(lc, "snprintf", snprintf_); reg(lc, "snprintf_s", snprintf_s_);
    reg(lc, "memcpy", memcpy_); reg(lc, "memmove", memmove_); reg(lc, "memset", memset_); reg(lc, "memcmp", memcmp_);
    reg(lc, "strlen", strlen_); reg(lc, "strcmp", strcmp_); reg(lc, "strncpy", strncpy_); reg(lc, "strncat", strncat_);
    reg(lc, "strstr", strstr_); reg(lc, "strncpy_s", strncpy_s_); reg(lc, "_Stoul", stoul_); reg(lc, "qsort", qsort_);
    reg(lc, "free", free_); reg(lc, "memalign", memalign_); reg(lc, "_ZdlPv", free_);
    reg(lc, "abort", abort_); reg(lc, "__cxa_pure_virtual", pure_virtual_); reg(lc, "__cxa_finalize", cxa_finalize);
    reg(lc, "__cxa_guard_acquire", cxa_guard_acquire); reg(lc, "__cxa_guard_release", cxa_guard_release);
    reg(lc, "__cxa_guard_abort", cxa_guard_abort);
    reg(lc, "sinf", sinf_); reg(lc, "cosf", cosf_); reg(lc, "expf", expf_); reg(lc, "logf", logf_);
    reg(lc, "atan2f", atan2f_); reg(lc, "hypotf", hypotf_); reg(lc, "sincosf", sincosf_); reg(lc, "ldexp", ldexp_);
    // libc start-up
    reg("libSceLibcInternal", "__cxa_atexit", cxa_atexit);
    reg("libkernel", "_sceKernelSetThreadDtors", _sceKernelSetThreadDtors);
    reg("libkernel", "_sceKernelSetThreadAtexitCount", _sceKernelSetThreadAtexitCount);
    reg("libkernel", "_sceKernelSetThreadAtexitReport", _sceKernelSetThreadAtexitReport);
    reg("libkernel", "_sceKernelRtldSetApplicationHeapAPI", _sceKernelRtldSetApplicationHeapAPI);
    reg("libkernel", "sceKernelGetSanitizerNewReplaceExternal", ret_zero);   // no sanitizer: no replacement new
    reg("libSceLibcInternalExt", "sceLibcHeapGetTraceInfo", ret_zero);
}

}  // namespace k64
