// PocketKiln - 64-bit iPhone games: libSystem (libc, libm, pthreads, dyld and mach calls) on Android's bionic.
// Most of it is bionic's own function: the C library is the same API on the same CPU. What differs is wrapped:
//  - error numbers above 34, open/fcntl/mmap flags, signal numbers, and other constants Apple numbers differently;
//  - structures with another layout (stat, dirent, statvfs, utsname, passwd, sockaddr, jmp_buf, fenv_t);
//  - pthread objects initialised statically (Apple's initialisers are signatures that bionic doesn't know);
//  - variadic functions: Apple passes the variable arguments on the stack, so they come in through a small
//    assembly entry that hands the C code a pointer to them, which becomes an AAPCS va_list with no register part.
// SPDX-License-Identifier: MIT
#include "ios64_rt.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <locale.h>
#include <malloc.h>
#include <math.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

extern "C" unsigned __int128 __udivti3(unsigned __int128, unsigned __int128);
extern "C" int __cxa_atexit(void (*)(void*), void*, void*);
extern "C" void _Unwind_Resume(void*);

namespace ios64 {

// ------------------------------------------------------------------ the variadic entries
// IOS64_VARIADIC(name, k): the entry ios64_v_<name>, whose fixed arguments are x0..x(k-1); the C function ios64_vi_<name> gets them
// and then a pointer to the variable arguments (the caller's stack).
#define IOS64_STR2(x) #x
#define IOS64_STR(x) IOS64_STR2(x)
#if defined(__aarch64__)
#define IOS64_VARIADIC(name, k)                                                                                       \
    extern "C" void ios64_v_##name();                                                                                 \
    __asm__(".text\n.p2align 2\n.globl ios64_v_" #name "\nios64_v_" #name ":\n  mov x" IOS64_STR(k) ", sp\n  b ios64_vi_" #name "\n");
#else
#define IOS64_VARIADIC(name, k) extern "C" void ios64_v_##name() {}
#endif

// an Apple va_list (a pointer to 8-byte slots) as an AAPCS one whose register parts are used up
static va_list as_va(char* ap) {
    va_list v;
    memset(&v, 0, sizeof v);
#if defined(__aarch64__)
    v.__stack = ap;
    v.__gr_offs = 0;
    v.__vr_offs = 0;
#endif
    return v;
}

// ------------------------------------------------------------------ errno
// Apple numbers 1-34 like Linux; from 35 they differ
static const int k_apple_to_linux[][2] = {
    {35, EAGAIN}, {36, EINPROGRESS}, {37, EALREADY}, {38, ENOTSOCK}, {39, EDESTADDRREQ}, {40, EMSGSIZE}, {41, EPROTOTYPE},
    {42, ENOPROTOOPT}, {43, EPROTONOSUPPORT}, {44, ESOCKTNOSUPPORT}, {45, ENOTSUP}, {46, EPFNOSUPPORT}, {47, EAFNOSUPPORT},
    {48, EADDRINUSE}, {49, EADDRNOTAVAIL}, {50, ENETDOWN}, {51, ENETUNREACH}, {52, ENETRESET}, {53, ECONNABORTED},
    {54, ECONNRESET}, {55, ENOBUFS}, {56, EISCONN}, {57, ENOTCONN}, {58, ESHUTDOWN}, {59, ETOOMANYREFS}, {60, ETIMEDOUT},
    {61, ECONNREFUSED}, {62, ELOOP}, {63, ENAMETOOLONG}, {64, EHOSTDOWN}, {65, EHOSTUNREACH}, {66, ENOTEMPTY},
    {68, EUSERS}, {69, EDQUOT}, {70, ESTALE}, {77, ENOLCK}, {78, ENOSYS}, {84, EOVERFLOW}, {89, ECANCELED}, {90, EIDRM},
    {91, ENOMSG}, {92, EILSEQ}, {96, ENODATA}, {98, ENOSR}, {99, ENOSTR}, {101, ETIME}, {102, EOPNOTSUPP},
};
int errno_to_apple(int e) {
    if (e <= 34) return e;
    for (auto& m : k_apple_to_linux) if (m[1] == e) return m[0];
    return 35 <= e ? 5 : e;   // (EIO for anything else)
}
static int errno_to_linux(int e) {
    if (e <= 34) return e;
    for (auto& m : k_apple_to_linux) if (m[0] == e) return m[1];
    return EIO;
}
// ___error: the thread's errno in Apple's numbering. What the game writes there is carried back to bionic's.
static thread_local int t_errno_apple = 0, t_errno_given = 0;
extern "C" int* ios64___error() {
    if (t_errno_apple != t_errno_given) errno = errno_to_linux(t_errno_apple);   // the game set it (errno = 0)
    t_errno_apple = t_errno_given = errno_to_apple(errno);
    return &t_errno_apple;
}

// ------------------------------------------------------------------ files
static int oflags_to_linux(int f) {
    int r = f & 3;
    if (f & 0x4) r |= O_NONBLOCK;
    if (f & 0x8) r |= O_APPEND;
    if (f & 0x80) r |= O_SYNC;
    if (f & 0x200) r |= O_CREAT;
    if (f & 0x400) r |= O_TRUNC;
    if (f & 0x800) r |= O_EXCL;
    if (f & 0x20000) r |= O_NOCTTY;
    if (f & 0x100000) r |= O_DIRECTORY;
    if (f & 0x1000000) r |= O_CLOEXEC;
    if (f & 0x100) r |= O_NOFOLLOW;
    return r;
}
static int oflags_to_apple(int f) {
    int r = f & 3;
    if (f & O_NONBLOCK) r |= 0x4;
    if (f & O_APPEND) r |= 0x8;
    if (f & O_CREAT) r |= 0x200;
    if (f & O_TRUNC) r |= 0x400;
    if (f & O_EXCL) r |= 0x800;
    return r;
}
extern "C" int ios64_vi_open(const char* path, int flags, char* ap) {
    int mode = (flags & 0x200) ? *(int*)ap : 0;
    return open(path, oflags_to_linux(flags), mode);
}
IOS64_VARIADIC(open, 2)
extern "C" int ios64_vi_fcntl(int fd, int cmd, char* ap) {
    long arg = *(long*)ap;
    switch (cmd) {
    case 1: return fcntl(fd, F_GETFD);
    case 2: return fcntl(fd, F_SETFD, (int)arg);
    case 3: { int r = fcntl(fd, F_GETFL); return r < 0 ? r : oflags_to_apple(r); }
    case 4: return fcntl(fd, F_SETFL, oflags_to_linux((int)arg));
    case 0: return fcntl(fd, F_DUPFD, (int)arg);
    case 67: return fcntl(fd, F_DUPFD_CLOEXEC, (int)arg);
    case 48: case 51: case 45: case 44: return 0;   // F_NOCACHE, F_FULLFSYNC, F_RDAHEAD, F_PREALLOCATE...: fine as is
    default: errno = EINVAL; return -1;
    }
}
IOS64_VARIADIC(fcntl, 2)
extern "C" int ios64_vi_ioctl(int fd, unsigned long req, char* ap) {
    if (req == 0x8004667Eul) {   // FIONBIO
        int on = **(int**)ap;
        int fl = fcntl(fd, F_GETFL);
        return fcntl(fd, F_SETFL, on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
    }
    if (req == 0x4004667Ful) return ioctl(fd, FIONREAD, *(int**)ap);   // FIONREAD
    errno = ENOTTY;
    return -1;
}
IOS64_VARIADIC(ioctl, 2)

struct AppleStat {
    int32_t dev; uint16_t mode, nlink; uint64_t ino; uint32_t uid, gid; int32_t rdev, pad;
    struct timespec atime, mtime, ctime, btime;
    int64_t size, blocks; int32_t blksize; uint32_t flags, gen; int32_t lspare; int64_t qspare[2];
};
static_assert(sizeof(AppleStat) == 144, "Apple's struct stat");
static void to_apple(const struct stat& s, AppleStat* a) {
    memset(a, 0, sizeof *a);
    a->dev = (int32_t)s.st_dev; a->mode = (uint16_t)s.st_mode; a->nlink = (uint16_t)s.st_nlink; a->ino = s.st_ino;
    a->uid = s.st_uid; a->gid = s.st_gid; a->rdev = (int32_t)s.st_rdev;
    a->atime = s.st_atim; a->mtime = s.st_mtim; a->ctime = s.st_ctim; a->btime = s.st_mtim;
    a->size = s.st_size; a->blocks = s.st_blocks; a->blksize = (int32_t)s.st_blksize;
}
extern "C" int ios64_stat(const char* p, AppleStat* a) { struct stat s; int r = stat(p, &s); if (!r) to_apple(s, a); return r; }
extern "C" int ios64_lstat(const char* p, AppleStat* a) { struct stat s; int r = lstat(p, &s); if (!r) to_apple(s, a); return r; }
extern "C" int ios64_fstat(int fd, AppleStat* a) { struct stat s; int r = fstat(fd, &s); if (!r) to_apple(s, a); return r; }

// struct dirent { ino 8, seekoff 8, reclen 2, namlen 2, type 1, name[1024] }
struct AppleDirent { uint64_t ino, seekoff; uint16_t reclen, namlen; uint8_t type; char name[1024]; };
static thread_local AppleDirent t_dirent;
extern "C" AppleDirent* ios64_readdir(DIR* d) {
    dirent* e = readdir(d);
    if (!e) return nullptr;
    memset(&t_dirent, 0, sizeof t_dirent);
    t_dirent.ino = e->d_ino;
    t_dirent.type = e->d_type;   // DT_ values match
    size_t n = strnlen(e->d_name, 1023);
    memcpy(t_dirent.name, e->d_name, n);
    t_dirent.namlen = (uint16_t)n;
    t_dirent.reclen = (uint16_t)sizeof t_dirent;
    return &t_dirent;
}
struct AppleStatvfs { unsigned long bsize, frsize; uint32_t blocks, bfree, bavail, files, ffree, favail; unsigned long fsid, flag, namemax; };
extern "C" int ios64_statvfs(const char* p, AppleStatvfs* a) {
    struct statvfs s;
    int r = statvfs(p, &s);
    if (r) return r;
    // block counts are 32-bit on Apple: in bigger blocks so the free space still fits
    unsigned long scale = 1;
    while (s.f_blocks / scale > 0xFFFFFFFFull) scale *= 2;
    a->bsize = s.f_bsize * scale; a->frsize = s.f_frsize * scale;
    a->blocks = (uint32_t)(s.f_blocks / scale); a->bfree = (uint32_t)(s.f_bfree / scale); a->bavail = (uint32_t)(s.f_bavail / scale);
    a->files = (uint32_t)std::min<unsigned long>(s.f_files, 0xFFFFFFFF); a->ffree = (uint32_t)std::min<unsigned long>(s.f_ffree, 0xFFFFFFFF);
    a->favail = (uint32_t)std::min<unsigned long>(s.f_favail, 0xFFFFFFFF);
    a->fsid = s.f_fsid; a->flag = s.f_flag; a->namemax = s.f_namemax;
    return 0;
}
extern "C" int ios64_flock(int fd, int op) { return flock(fd, op); }
extern "C" int ios64_fcopyfile(int, int, void*, uint32_t) { errno = ENOTSUP; return -1; }
extern "C" int ios64_lchflags(const char*, uint32_t) { return 0; }
extern "C" int ios64_setxattr(const char*, const char*, const void*, size_t, uint32_t, int) { return 0; }
extern "C" int ios64_removexattr(const char*, const char*, int) { return 0; }

// ------------------------------------------------------------------ memory
static int mflags_to_linux(int f) {
    int r = f & 3;                      // MAP_SHARED, MAP_PRIVATE
    if (f & 0x10) r |= MAP_FIXED;
    if (f & 0x1000) r |= MAP_ANONYMOUS;
    return r;                           // MAP_JIT, MAP_NORESERVE...: nothing to do
}
extern "C" void* ios64_mmap(void* a, size_t n, int prot, int flags, int fd, off_t off) {
    void* r = mmap(a, n, prot, mflags_to_linux(flags), (flags & 0x1000) ? -1 : fd, off);
    return r;
}
extern "C" int ios64_madvise(void* a, size_t n, int adv) {
    if (adv == 5 || adv == 7 || adv == 8) adv = MADV_DONTNEED;   // MADV_FREE, MADV_ZERO_WIRED_PAGES, MADV_FREE_REUSABLE
    if (adv == 9) return 0;                                      // MADV_FREE_REUSE
    return madvise(a, n, adv);
}
extern "C" size_t ios64_malloc_size(const void* p) { return p ? malloc_usable_size(p) : 0; }
extern "C" void ios64_memset_pattern16(void* b, const void* pat, size_t n) {
    uint8_t* d = (uint8_t*)b;
    for (size_t i = 0; i < n; ++i) d[i] = ((const uint8_t*)pat)[i & 15];
}
extern "C" void* ios64_memcpy_chk(void* d, const void* s, size_t n, size_t) { return memcpy(d, s, n); }
extern "C" void* ios64_memmove_chk(void* d, const void* s, size_t n, size_t) { return memmove(d, s, n); }
extern "C" void* ios64_memset_chk(void* d, int c, size_t n, size_t) { return memset(d, c, n); }
extern "C" int ios64_getpagesize() { return 16384; }
extern "C" void ios64_bzero(void* p, size_t n) { memset(p, 0, n); }

// ------------------------------------------------------------------ stdio (variadic)
extern "C" int ios64_vi_printf(const char* f, char* ap) { va_list v = as_va(ap); return vprintf(f, v); }
IOS64_VARIADIC(printf, 1)
extern "C" int ios64_vi_fprintf(FILE* s, const char* f, char* ap) { va_list v = as_va(ap); return vfprintf(s, f, v); }
IOS64_VARIADIC(fprintf, 2)
extern "C" int ios64_vi_sprintf(char* b, const char* f, char* ap) { va_list v = as_va(ap); return vsprintf(b, f, v); }
IOS64_VARIADIC(sprintf, 2)
extern "C" int ios64_vi_snprintf(char* b, size_t n, const char* f, char* ap) { va_list v = as_va(ap); return vsnprintf(b, n, f, v); }
IOS64_VARIADIC(snprintf, 3)
extern "C" int ios64_vi_sscanf(const char* s, const char* f, char* ap) { va_list v = as_va(ap); return vsscanf(s, f, v); }
IOS64_VARIADIC(sscanf, 2)
// the v-functions get an Apple va_list (a pointer) in a register
extern "C" int ios64_vprintf(const char* f, char* ap) { return ios64_vi_printf(f, ap); }
extern "C" int ios64_vfprintf(FILE* s, const char* f, char* ap) { return ios64_vi_fprintf(s, f, ap); }
extern "C" int ios64_vsnprintf(char* b, size_t n, const char* f, char* ap) { return ios64_vi_snprintf(b, n, f, ap); }
extern "C" int ios64_vi_asl_log(void*, void*, int, const char* f, char* ap) { va_list v = as_va(ap); vfprintf(stderr, f, v); fputc('\n', stderr); return 0; }
IOS64_VARIADIC(asl_log, 4)

static FILE* g_stderr_p = nullptr;
static FILE* g_stdout_p = nullptr;

// ------------------------------------------------------------------ strings, ctype, locale
extern "C" char* ios64_strerror(int e) { return strerror(errno_to_linux(e)); }
extern "C" int ios64_strerror_r(int e, char* b, size_t n) {
    snprintf(b, n, "%s", strerror(errno_to_linux(e)));
    return 0;
}
// _DefaultRuneLocale: the character classes inline isalpha() & co read (c < 256), and the case maps
struct RuneLocale {
    char magic[8], encoding[32];
    void* sgetrune; void* sputrune;
    int32_t invalid_rune, pad;
    uint32_t runetype[256];
    int32_t maplower[256], mapupper[256];
    uint8_t rest[4096];   // range tables etc.: left empty
};
static RuneLocale g_rune = [] {
    RuneLocale r{};
    memcpy(r.magic, "RuneMagA", 8);
    memcpy(r.encoding, "NONE", 4);
    r.invalid_rune = 0xFFFD;
    for (int c = 0; c < 256; ++c) {
        uint32_t t = 0;
        if (c < 128) {
            if (isalpha(c)) t |= 0x100;   // _CTYPE_A
            if (iscntrl(c)) t |= 0x200;   // C
            if (isdigit(c)) t |= 0x400 | (uint32_t)(c - '0');   // D (and the digit value)
            if (isgraph(c)) t |= 0x800;   // G
            if (islower(c)) t |= 0x1000;  // L
            if (ispunct(c)) t |= 0x2000;  // P
            if (isspace(c)) t |= 0x4000;  // S
            if (isupper(c)) t |= 0x8000;  // U
            if (isxdigit(c)) t |= 0x10000;   // X
            if (c == ' ' || c == '\t') t |= 0x20000;   // B
            if (isprint(c)) t |= 0x40000;  // R
        }
        r.runetype[c] = t;
        r.maplower[c] = c < 128 ? tolower(c) : c;
        r.mapupper[c] = c < 128 ? toupper(c) : c;
    }
    return r;
}();
extern "C" unsigned long ios64_maskrune(int c, unsigned long mask) { return (c >= 0 && c < 256) ? (g_rune.runetype[c] & mask) : 0; }
extern "C" int ios64_tolower(int c) { return (c >= 0 && c < 256) ? g_rune.maplower[c] : c; }
static char g_locale_dummy[64];
extern "C" void* ios64_newlocale(int, const char*, void*) { return g_locale_dummy; }
extern "C" void ios64_freelocale(void*) {}
extern "C" char* ios64_setlocale(int, const char*) { static char c[] = "C"; return c; }

// ------------------------------------------------------------------ maths Apple has that bionic names otherwise
struct SinCos { double s, c; };
struct SinCosF { float s, c; };
extern "C" SinCos ios64_sincos_stret(double x) { return {sin(x), cos(x)}; }
extern "C" SinCosF ios64_sincosf_stret(float x) { return {sinf(x), cosf(x)}; }
extern "C" double ios64_exp10(double x) { return pow(10.0, x); }
extern "C" float ios64_exp10f(float x) { return powf(10.0f, x); }
// fenv_t on Apple arm64 is { fpsr, fpcr } as 64-bit values
struct AppleFenv { uint64_t fpsr, fpcr; };
static AppleFenv g_fe_dfl = {0, 0};
extern "C" int ios64_fegetenv(AppleFenv* e) {
#if defined(__aarch64__)
    uint64_t sr, cr;
    __asm__ volatile("mrs %0, fpsr" : "=r"(sr));
    __asm__ volatile("mrs %0, fpcr" : "=r"(cr));
    e->fpsr = sr; e->fpcr = cr;
#endif
    return 0;
}
extern "C" int ios64_fesetenv(const AppleFenv* e) {
#if defined(__aarch64__)
    __asm__ volatile("msr fpsr, %0" ::"r"(e->fpsr));
    __asm__ volatile("msr fpcr, %0" ::"r"(e->fpcr));
#endif
    return 0;
}

// ------------------------------------------------------------------ setjmp / longjmp (Apple's jmp_buf is 192 bytes)
// saved: x19-x28, x29, x30, sp, d8-d15
#if defined(__aarch64__)
extern "C" int ios64_setjmp(void*);
extern "C" void ios64_longjmp(void*, int);
__asm__(
    ".text\n.p2align 2\n.globl ios64_setjmp\nios64_setjmp:\n"
    "  stp x19, x20, [x0, #0]\n  stp x21, x22, [x0, #16]\n  stp x23, x24, [x0, #32]\n  stp x25, x26, [x0, #48]\n"
    "  stp x27, x28, [x0, #64]\n  stp x29, x30, [x0, #80]\n  mov x9, sp\n  str x9, [x0, #96]\n"
    "  stp d8, d9, [x0, #104]\n  stp d10, d11, [x0, #120]\n  stp d12, d13, [x0, #136]\n  stp d14, d15, [x0, #152]\n"
    "  mov x0, #0\n  ret\n"
    ".globl ios64_longjmp\nios64_longjmp:\n"
    "  ldp x19, x20, [x0, #0]\n  ldp x21, x22, [x0, #16]\n  ldp x23, x24, [x0, #32]\n  ldp x25, x26, [x0, #48]\n"
    "  ldp x27, x28, [x0, #64]\n  ldp x29, x30, [x0, #80]\n  ldr x9, [x0, #96]\n  mov sp, x9\n"
    "  ldp d8, d9, [x0, #104]\n  ldp d10, d11, [x0, #120]\n  ldp d12, d13, [x0, #136]\n  ldp d14, d15, [x0, #152]\n"
    "  cmp w1, #0\n  csinc w0, w1, wzr, ne\n  br x30\n");
#else
extern "C" int ios64_setjmp(void*) { return 0; }
extern "C" void ios64_longjmp(void*, int) { abort(); }
#endif

// ------------------------------------------------------------------ pthreads
// Apple's static initialisers are signatures in the first word; bionic's are zeros. A mutex, condition or once
// still holding Apple's signature is set up for bionic on first use.
static std::mutex g_pt_init;
static void fix_mutex(pthread_mutex_t* m) {
    uint64_t sig = *(volatile uint64_t*)m;
    if (sig != 0x32AAABA7 && sig != 0x32AAABA2 && sig != 0x32AAABA1 && sig != 0x32AAABA3) return;
    std::lock_guard<std::mutex> lk(g_pt_init);
    sig = *(volatile uint64_t*)m;
    if (sig != 0x32AAABA7 && sig != 0x32AAABA2 && sig != 0x32AAABA1 && sig != 0x32AAABA3) return;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    if (sig == 0x32AAABA2) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    if (sig == 0x32AAABA1) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
    memset(m, 0, 64);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}
extern "C" int ios64_mutex_lock(pthread_mutex_t* m) { fix_mutex(m); return pthread_mutex_lock(m); }
extern "C" int ios64_mutex_trylock(pthread_mutex_t* m) { fix_mutex(m); int r = pthread_mutex_trylock(m); return r == EBUSY ? 16 : r; }
extern "C" int ios64_mutex_unlock(pthread_mutex_t* m) { fix_mutex(m); return pthread_mutex_unlock(m); }
extern "C" int ios64_mutex_destroy(pthread_mutex_t* m) { fix_mutex(m); return pthread_mutex_destroy(m); }
extern "C" int ios64_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) { memset(m, 0, 64); return pthread_mutex_init(m, a); }
extern "C" int ios64_mutexattr_settype(pthread_mutexattr_t* a, int t) {
    // Apple: 0 normal, 1 error check, 2 recursive
    return pthread_mutexattr_settype(a, t == 2 ? PTHREAD_MUTEX_RECURSIVE : t == 1 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
}
extern "C" int ios64_mutexattr_setprotocol(pthread_mutexattr_t*, int) { return 0; }
static void fix_cond(pthread_cond_t* c) {
    if (*(volatile uint64_t*)c != 0x3CB0B1BB) return;
    std::lock_guard<std::mutex> lk(g_pt_init);
    if (*(volatile uint64_t*)c != 0x3CB0B1BB) return;
    memset(c, 0, 48);
    pthread_cond_init(c, nullptr);
}
extern "C" int ios64_cond_init(pthread_cond_t* c, const pthread_condattr_t* a) { memset(c, 0, 48); return pthread_cond_init(c, a); }
extern "C" int ios64_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) { fix_cond(c); fix_mutex(m); return pthread_cond_wait(c, m); }
extern "C" int ios64_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const timespec* t) {
    fix_cond(c); fix_mutex(m);
    int r = pthread_cond_timedwait(c, m, t);
    return r == ETIMEDOUT ? 60 : r;
}
extern "C" int ios64_cond_signal(pthread_cond_t* c) { fix_cond(c); return pthread_cond_signal(c); }
extern "C" int ios64_cond_broadcast(pthread_cond_t* c) { fix_cond(c); return pthread_cond_broadcast(c); }
extern "C" int ios64_cond_destroy(pthread_cond_t* c) { fix_cond(c); return pthread_cond_destroy(c); }
// pthread_once_t { long sig; char opaque[8] }: the state lives in the opaque part
extern "C" int ios64_pthread_once(int64_t* once, void (*fn)()) {
    std::atomic<int>* st = (std::atomic<int>*)(once + 1);
    int s = st->load(std::memory_order_acquire);
    if (s == 2) return 0;
    int zero = 0;
    if (st->compare_exchange_strong(zero, 1)) {
        fn();
        st->store(2, std::memory_order_release);
        return 0;
    }
    while (st->load(std::memory_order_acquire) != 2) sched_yield();
    return 0;
}
extern "C" int ios64_attr_setdetachstate(pthread_attr_t* a, int s) {   // Apple: 1 joinable, 2 detached
    return pthread_attr_setdetachstate(a, s == 2 ? PTHREAD_CREATE_DETACHED : PTHREAD_CREATE_JOINABLE);
}
extern "C" int ios64_attr_init(pthread_attr_t* a) { memset(a, 0, 64); return pthread_attr_init(a); }
extern "C" int ios64_ok0() { return 0; }
extern "C" int ios64_pthread_setname_np(const char* n) {
    char b[16];
    snprintf(b, sizeof b, "%s", n ? n : "");
    return pthread_setname_np(pthread_self(), b);
}
extern "C" void* ios64_pthread_get_stackaddr_np(pthread_t t) {
    pthread_attr_t a;
    void* base = nullptr;
    size_t size = 0;
    if (pthread_getattr_np(t, &a) == 0) { pthread_attr_getstack(&a, &base, &size); pthread_attr_destroy(&a); }
    return (uint8_t*)base + size;   // Apple's is the top of the stack
}
extern "C" uint32_t ios64_pthread_mach_thread_np(pthread_t t) { return (uint32_t)pthread_gettid_np(t); }
extern "C" int ios64_getschedparam(pthread_t, int* pol, sched_param* p) { if (pol) *pol = 1; if (p) p->sched_priority = 31; return 0; }
extern "C" int ios64_sched_prio_max(int) { return 47; }
extern "C" int ios64_sched_prio_min(int) { return 15; }

// ------------------------------------------------------------------ time
extern "C" uint64_t ios64_mach_absolute_time() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
extern "C" int ios64_mach_timebase_info(uint32_t* tb) { tb[0] = 1; tb[1] = 1; return 0; }
extern "C" uint64_t ios64_clock_gettime_nsec_np(int clock) {
    timespec t;
    clock_gettime(clock == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

// ------------------------------------------------------------------ system information
struct AppleUtsname { char sysname[256], nodename[256], release[256], version[256], machine[256]; };
extern "C" int ios64_uname(AppleUtsname* u) {
    memset(u, 0, sizeof *u);
    strcpy(u->sysname, "Darwin");
    strcpy(u->nodename, "iPhone");
    strcpy(u->release, "23.2.0");
    strcpy(u->version, "Darwin Kernel Version 23.2.0");
    strcpy(u->machine, "iPhone15,2");
    return 0;
}
static int ncpu() { long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? (int)n : 4; }
static uint64_t memsize() { return (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE); }
// sysctlbyname: the names games ask about
extern "C" int ios64_sysctlbyname(const char* name, void* out, size_t* outlen, const void*, size_t) {
    std::string n = name ? name : "";
    auto put_str = [&](const char* s) {
        size_t l = strlen(s) + 1;
        if (out && outlen && *outlen >= l) memcpy(out, s, l);
        if (outlen) *outlen = l;
        return 0;
    };
    auto put_int = [&](int64_t v, size_t sz) {
        if (out && outlen && *outlen >= sz) memcpy(out, &v, sz);
        if (outlen) *outlen = sz;
        return 0;
    };
    if (n == "hw.machine" || n == "hw.product") return put_str("iPhone15,2");
    if (n == "hw.model") return put_str("D73AP");
    if (n == "kern.osversion") return put_str("21C62");
    if (n == "kern.osrelease") return put_str("23.2.0");
    if (n == "kern.ostype") return put_str("Darwin");
    if (n == "kern.hostname") return put_str("iPhone");
    if (n == "hw.memsize") return put_int((int64_t)memsize(), outlen && *outlen == 4 ? 4 : 8);
    if (n == "hw.ncpu" || n == "hw.activecpu" || n == "hw.physicalcpu" || n == "hw.logicalcpu" || n == "hw.physicalcpu_max" ||
        n == "hw.logicalcpu_max" || n == "hw.perflevel0.physicalcpu")
        return put_int(ncpu(), outlen && *outlen == 8 ? 8 : 4);
    if (n == "hw.cpufamily") return put_int(0xDA33D83D, 4);
    if (n == "hw.cachelinesize") return put_int(128, outlen && *outlen == 8 ? 8 : 4);
    if (n == "hw.pagesize") return put_int(16384, outlen && *outlen == 8 ? 8 : 4);
    if (n == "kern.boottime") { timeval t{}; gettimeofday(&t, nullptr); t.tv_sec -= 3600; if (out && outlen && *outlen >= sizeof t) memcpy(out, &t, sizeof t); if (outlen) *outlen = sizeof t; return 0; }
    if (n.rfind("hw.optional.", 0) == 0) return put_int(1, 4);
    errno = ENOENT;
    return -1;
}
// sysctl(mib): CTL_HW (6) HW_MACHINE (1), HW_NCPU (3), HW_MEMSIZE (24), HW_PAGESIZE (7); CTL_KERN (1) KERN_PROC (14)...
extern "C" int ios64_sysctl(int* mib, unsigned n, void* out, size_t* outlen, void* in, size_t inlen) {
    if (n >= 2 && mib[0] == 6) {
        switch (mib[1]) {
        case 1: return ios64_sysctlbyname("hw.machine", out, outlen, in, inlen);
        case 2: return ios64_sysctlbyname("hw.model", out, outlen, in, inlen);
        case 3: case 25: return ios64_sysctlbyname("hw.ncpu", out, outlen, in, inlen);
        case 7: return ios64_sysctlbyname("hw.pagesize", out, outlen, in, inlen);
        case 24: return ios64_sysctlbyname("hw.memsize", out, outlen, in, inlen);
        }
    }
    if (n >= 2 && mib[0] == 1) {
        if (mib[1] == 21) return ios64_sysctlbyname("kern.boottime", out, outlen, in, inlen);
        if (mib[1] == 14 && out && outlen) { memset(out, 0, *outlen); return 0; }   // KERN_PROC: no debugger, nothing set
    }
    errno = ENOENT;
    return -1;
}
extern "C" long ios64_sysconf(int name) {
    switch (name) {
    case 29: return 16384;                     // _SC_PAGESIZE
    case 57: case 58: return ncpu();           // _SC_NPROCESSORS_CONF / ONLN
    case 5: return 256;                        // _SC_OPEN_MAX
    case 3: return 100;                        // _SC_CLK_TCK
    case 200: return (long)(memsize() / 16384);   // _SC_PHYS_PAGES
    default: return -1;
    }
}
extern "C" int ios64_getrlimit(int r, struct rlimit* l) {
    int lr = r == 8 ? RLIMIT_NOFILE : r == 3 ? RLIMIT_STACK : r == 5 ? RLIMIT_DATA : r == 4 ? RLIMIT_CORE : r;
    return getrlimit(lr, l);
}
struct ApplePasswd { char* name; char* passwd; uint32_t uid, gid; long change; char* cls; char* gecos; char* dir; char* shell; long expire; };
extern "C" ApplePasswd* ios64_getpwuid(uint32_t uid) {
    static ApplePasswd p;
    static char name[] = "mobile", star[] = "*", empty[] = "", shell[] = "/bin/sh";
    p = {};
    p.name = name; p.passwd = star; p.uid = uid; p.gid = uid; p.cls = empty; p.gecos = name; p.shell = shell;
    p.dir = (char*)home_dir();
    return &p;
}
extern "C" const char* ios64_getprogname() { return app_name(); }
extern "C" int ios64_NSGetExecutablePath(char* b, uint32_t* n) {
    std::string p = std::string(bundle_dir()) + "/" + app_name();
    if (*n < p.size() + 1) { *n = (uint32_t)p.size() + 1; return -1; }
    memcpy(b, p.c_str(), p.size() + 1);
    return 0;
}
// NXArchInfo { name, cputype, cpusubtype, byteorder, description }
struct NXArchInfo { const char* name; int cputype, cpusubtype, byteorder; const char* desc; };
extern "C" const NXArchInfo* ios64_NXGetLocalArchInfo() { static NXArchInfo a = {"arm64", 0x0100000C, 0, 1, "arm64"}; return &a; }
extern "C" int ios64_availability_version_check(uint32_t, void*) { return 1; }

// ------------------------------------------------------------------ signals (the game's crash reporter: not installed)
extern "C" int ios64_sigaction(int, const void*, void* old) { if (old) memset(old, 0, 16); return 0; }
extern "C" void* ios64_signal(int, void*) { return nullptr; }
extern "C" int ios64_sigaltstack(const void*, void* old) { if (old) memset(old, 0, 24); return 0; }
extern "C" int ios64_raise(int sig) {
    if (sig == 6) abort();
    fprintf(stderr, "[ios64] raise(%d) ignored\n", sig);
    return 0;
}

// ------------------------------------------------------------------ sockets: offline for now (no game here needs them)
extern "C" int ios64_socket(int, int, int) { errno = EAFNOSUPPORT; return -1; }
extern "C" int ios64_getaddrinfo(const char*, const char*, const void*, void** res) { if (res) *res = nullptr; return 8; }   // EAI_NONAME
extern "C" void ios64_freeaddrinfo(void*) {}
extern "C" int ios64_getifaddrs(void** r) { *r = nullptr; return 0; }
extern "C" void ios64_freeifaddrs(void*) {}
extern "C" void* ios64_null() { return nullptr; }
extern "C" int ios64_fail_enosys() { errno = ENOSYS; return -1; }
extern "C" int ios64_getnameinfo(const void*, uint32_t, char*, size_t, char*, size_t, int) { return 8; }
extern "C" int ios64_gethostname(char* b, size_t n) { snprintf(b, n, "iPhone"); return 0; }
extern "C" int ios64_inet_pton(int af, const char* s, void* d) { return inet_pton(af == 30 ? AF_INET6 : af, s, d); }
extern "C" const char* ios64_inet_ntop(int af, const void* s, char* d, socklen_t n) { return inet_ntop(af == 30 ? AF_INET6 : af, s, d, n); }
extern "C" int ios64_darwin_check_fd_set_overflow(int, const void*, int) { return 1; }

// ------------------------------------------------------------------ mach (kernel calls): time, memory, and "no" to the rest
extern "C" int ios64_kern_failure() { return 5; }   // KERN_FAILURE
extern "C" int ios64_kern_success() { return 0; }
extern "C" uint32_t ios64_mach_host_self() { return 0x103; }
extern "C" uint32_t ios64_mach_thread_self() { return (uint32_t)gettid(); }
extern "C" int ios64_vm_allocate(uint32_t, uint64_t* addr, uint64_t size, int flags) {
    void* p = mmap((flags & 1) ? nullptr : (void*)(uintptr_t)*addr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 3;   // KERN_NO_SPACE
    *addr = (uint64_t)(uintptr_t)p;
    return 0;
}
extern "C" int ios64_vm_deallocate(uint32_t, uint64_t addr, uint64_t size) { munmap((void*)(uintptr_t)addr, size); return 0; }
extern "C" int ios64_vm_read_overwrite(uint32_t, uint64_t a, uint64_t n, uint64_t d, uint64_t* got) {
    memcpy((void*)(uintptr_t)d, (const void*)(uintptr_t)a, n);
    if (got) *got = n;
    return 0;
}
// semaphore_create(task, &sem, policy, value): a heap sem_t as the port name
extern "C" int ios64_semaphore_create(uint32_t, uint64_t* s, int, int v) {
    sem_t* p = new sem_t;
    sem_init(p, 0, (unsigned)v);
    *s = (uint64_t)(uintptr_t)p;
    return 0;
}
extern "C" int ios64_semaphore_destroy(uint32_t, uint64_t s) { sem_destroy((sem_t*)(uintptr_t)s); delete (sem_t*)(uintptr_t)s; return 0; }
extern "C" int ios64_semaphore_signal(uint64_t s) { sem_post((sem_t*)(uintptr_t)s); return 0; }
extern "C" int ios64_semaphore_wait(uint64_t s) { while (sem_wait((sem_t*)(uintptr_t)s) != 0 && errno == EINTR) {} return 0; }
// task_info / host_statistics64: memory figures some engines log
extern "C" int ios64_task_info(uint32_t, int flavor, int* info, uint32_t* count) {
    if (flavor == 22 && info && count && *count >= 2) memset(info, 0, *count * 4);   // TASK_VM_INFO: zeros
    return flavor == 22 ? 0 : 5;
}
extern "C" int ios64_host_statistics64(uint32_t, int, int* info, uint32_t* count) {
    if (info && count) memset(info, 0, *count * 4);
    if (info && count && *count >= 2) info[0] = (int)(memsize() / 16384 / 2);   // free pages: half the memory
    return 0;
}
static uint32_t g_task_self = 0x203;
static uint64_t g_vm_page_size = 16384, g_vm_page_mask = 16383;
static int g_ndr[2] = {0, 0x01000000};

// ------------------------------------------------------------------ atomics (OSAtomic)
extern "C" int32_t ios64_OSAtomicAdd32Barrier(int32_t v, int32_t* p) { return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST); }
extern "C" int64_t ios64_OSAtomicAdd64Barrier(int64_t v, int64_t* p) { return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST); }
extern "C" bool ios64_OSAtomicCAS32Barrier(int32_t o, int32_t n, int32_t* p) { return __atomic_compare_exchange_n(p, &o, n, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
extern "C" bool ios64_OSAtomicCASPtrBarrier(void* o, void* n, void** p) { return __atomic_compare_exchange_n(p, &o, n, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
extern "C" void ios64_OSMemoryBarrier() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
extern "C" void ios64_OSSpinLockLock(int32_t* l) { while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) sched_yield(); }
extern "C" void ios64_OSSpinLockUnlock(int32_t* l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

// ------------------------------------------------------------------ misc
extern "C" void ios64_assert_rtn(const char* fn, const char* file, int line, const char* expr) {
    fprintf(stderr, "[ios64] assertion failed: %s, %s, %s:%d\n", expr ? expr : "?", fn ? fn : "?", file ? file : "?", line);
    abort();
}
extern "C" void ios64_stack_chk_fail() {
    fprintf(stderr, "[ios64] stack overflow detected in the game's code\n");
    abort();
}
static uint64_t g_stack_guard = 0x5A1E5A1E00C0FFEEull;
extern "C" int ios64_backtrace(void**, int) { return 0; }
extern "C" char** ios64_backtrace_symbols(void* const*, int n) { return (char**)calloc((size_t)n + 1, sizeof(char*)); }
extern "C" void ios64_os_log_impl(void*, void*, int, const char* fmt, const uint8_t*, uint32_t) {
    log("os_log: %s", fmt ? fmt : "");   // (arguments are in os_log's own packed buffer: the format alone)
}
extern "C" bool ios64_os_log_type_enabled(void*, int) { return false; }
static char g_os_log_default[64];
extern "C" int ios64_tcfail() { errno = ENOTTY; return -1; }
extern "C" int ios64_atexit(void (*fn)()) { return atexit(fn); }
extern "C" int ios64_cxa_atexit(void (*fn)(void*), void* arg, void*) { return __cxa_atexit(fn, arg, nullptr); }

// ------------------------------------------------------------------ the table
struct Sym { const char* name; const void* addr; };
struct DirectSym { const char* name; const void* addr; };
extern "C" const DirectSym ios64_direct[];   // libsystem_direct.c
#define D(n) {"_" #n, (const void*)&n}
#define W(n, f) {n, (const void*)&f}
static const Sym k_libsystem[] = {
    // wrapped
    W("___error", ios64___error), W("_open", ios64_v_open), W("_fcntl", ios64_v_fcntl), W("_ioctl", ios64_v_ioctl),
    W("_stat", ios64_stat), W("_lstat", ios64_lstat), W("_fstat", ios64_fstat), W("_readdir", ios64_readdir),
    W("_statvfs", ios64_statvfs), W("_flock", ios64_flock), W("_fcopyfile", ios64_fcopyfile), W("_lchflags", ios64_lchflags),
    W("_setxattr", ios64_setxattr), W("_removexattr", ios64_removexattr),
    W("_mmap", ios64_mmap), W("_madvise", ios64_madvise), W("_malloc_size", ios64_malloc_size),
    W("_memset_pattern16", ios64_memset_pattern16), W("___memcpy_chk", ios64_memcpy_chk), W("___memmove_chk", ios64_memmove_chk),
    W("___memset_chk", ios64_memset_chk), W("_getpagesize", ios64_getpagesize), W("_bzero", ios64_bzero),
    W("_printf", ios64_v_printf), W("_fprintf", ios64_v_fprintf), W("_sprintf", ios64_v_sprintf), W("_snprintf", ios64_v_snprintf), W("_sscanf", ios64_v_sscanf),
    W("_vprintf", ios64_vprintf), W("_vfprintf", ios64_vfprintf), W("_vsnprintf", ios64_vsnprintf), W("_asl_log", ios64_v_asl_log),
    W("___stderrp", g_stderr_p), W("___stdoutp", g_stdout_p),
    W("_strerror", ios64_strerror), W("_strerror_r", ios64_strerror_r), W("__DefaultRuneLocale", g_rune),
    W("___maskrune", ios64_maskrune), W("___tolower", ios64_tolower), W("_newlocale", ios64_newlocale),
    W("_freelocale", ios64_freelocale), W("_setlocale", ios64_setlocale),
    W("___sincos_stret", ios64_sincos_stret), W("___sincosf_stret", ios64_sincosf_stret), W("___exp10", ios64_exp10),
    W("___exp10f", ios64_exp10f), W("_fegetenv", ios64_fegetenv), W("_fesetenv", ios64_fesetenv), W("__FE_DFL_ENV", g_fe_dfl),
    W("_setjmp", ios64_setjmp), W("__setjmp", ios64_setjmp), W("_longjmp", ios64_longjmp),
    W("_pthread_mutex_lock", ios64_mutex_lock), W("_pthread_mutex_trylock", ios64_mutex_trylock),
    W("_pthread_mutex_unlock", ios64_mutex_unlock), W("_pthread_mutex_destroy", ios64_mutex_destroy),
    W("_pthread_mutex_init", ios64_mutex_init), W("_pthread_mutexattr_settype", ios64_mutexattr_settype),
    W("_pthread_mutexattr_setprotocol", ios64_mutexattr_setprotocol),
    W("_pthread_cond_init", ios64_cond_init), W("_pthread_cond_wait", ios64_cond_wait),
    W("_pthread_cond_timedwait", ios64_cond_timedwait), W("_pthread_cond_signal", ios64_cond_signal),
    W("_pthread_cond_broadcast", ios64_cond_broadcast), W("_pthread_cond_destroy", ios64_cond_destroy),
    W("_pthread_once", ios64_pthread_once), W("_pthread_attr_init", ios64_attr_init),
    W("_pthread_attr_setdetachstate", ios64_attr_setdetachstate), W("_pthread_attr_setschedparam", ios64_ok0),
    W("_pthread_attr_setschedpolicy", ios64_ok0), W("_pthread_setcancelstate", ios64_ok0),
    W("_pthread_setname_np", ios64_pthread_setname_np), W("_pthread_get_stackaddr_np", ios64_pthread_get_stackaddr_np),
    W("_pthread_mach_thread_np", ios64_pthread_mach_thread_np), W("_pthread_getschedparam", ios64_getschedparam),
    W("_pthread_setschedparam", ios64_ok0), W("_sched_get_priority_max", ios64_sched_prio_max),
    W("_sched_get_priority_min", ios64_sched_prio_min),
    W("_mach_absolute_time", ios64_mach_absolute_time), W("_mach_timebase_info", ios64_mach_timebase_info),
    W("_clock_gettime_nsec_np", ios64_clock_gettime_nsec_np),
    W("_uname", ios64_uname), W("_sysctlbyname", ios64_sysctlbyname), W("_sysctl", ios64_sysctl), W("_sysconf", ios64_sysconf),
    W("_getrlimit", ios64_getrlimit), W("_getpwuid", ios64_getpwuid), W("_getprogname", ios64_getprogname),
    W("__NSGetExecutablePath", ios64_NSGetExecutablePath), W("_NXGetLocalArchInfo", ios64_NXGetLocalArchInfo),
    W("__availability_version_check", ios64_availability_version_check),
    W("_sigaction", ios64_sigaction), W("_signal", ios64_signal), W("_sigaltstack", ios64_sigaltstack), W("_raise", ios64_raise),
    W("_socket", ios64_socket), W("_getaddrinfo", ios64_getaddrinfo), W("_freeaddrinfo", ios64_freeaddrinfo),
    W("_getifaddrs", ios64_getifaddrs), W("_freeifaddrs", ios64_freeifaddrs), W("_gethostbyname", ios64_null),
    W("_gethostbyaddr", ios64_null), W("_getnameinfo", ios64_getnameinfo), W("_gethostname", ios64_gethostname),
    W("_inet_pton", ios64_inet_pton), W("_inet_ntop", ios64_inet_ntop), W("_if_nametoindex", ios64_ok0),
    W("___darwin_check_fd_set_overflow", ios64_darwin_check_fd_set_overflow),
    W("_tcgetattr", ios64_tcfail), W("_tcsetattr", ios64_tcfail), W("_tcflush", ios64_tcfail),
    W("_mach_host_self", ios64_mach_host_self), W("_mach_thread_self", ios64_mach_thread_self),
    W("_mach_task_self_", g_task_self), W("_vm_page_size", g_vm_page_size), W("_vm_page_mask", g_vm_page_mask),
    W("_NDR_record", g_ndr),
    W("_vm_allocate", ios64_vm_allocate), W("_vm_deallocate", ios64_vm_deallocate), W("_vm_read_overwrite", ios64_vm_read_overwrite),
    W("_vm_map", ios64_kern_failure), W("_mach_make_memory_entry_64", ios64_kern_failure), W("_mach_msg", ios64_kern_failure),
    W("_mach_port_allocate", ios64_kern_failure), W("_mach_port_deallocate", ios64_kern_success),
    W("_mach_port_insert_right", ios64_kern_failure), W("_mach_port_mod_refs", ios64_kern_success),
    W("_mach_port_move_member", ios64_kern_failure), W("_mach_port_request_notification", ios64_kern_failure),
    W("_exception_raise", ios64_kern_failure), W("_exception_raise_state", ios64_kern_failure),
    W("_exception_raise_state_identity", ios64_kern_failure), W("_task_get_exception_ports", ios64_kern_failure),
    W("_task_swap_exception_ports", ios64_kern_failure), W("_thread_get_exception_ports", ios64_kern_failure),
    W("_thread_swap_exception_ports", ios64_kern_failure), W("_task_threads", ios64_kern_failure),
    W("_thread_get_state", ios64_kern_failure), W("_thread_suspend", ios64_kern_failure), W("_thread_resume", ios64_kern_failure),
    W("_task_info", ios64_task_info), W("_host_statistics64", ios64_host_statistics64),
    W("_semaphore_create", ios64_semaphore_create), W("_semaphore_destroy", ios64_semaphore_destroy),
    W("_semaphore_signal", ios64_semaphore_signal), W("_semaphore_wait", ios64_semaphore_wait),
    W("_OSAtomicAdd32Barrier", ios64_OSAtomicAdd32Barrier), W("_OSAtomicAdd64Barrier", ios64_OSAtomicAdd64Barrier),
    W("_OSAtomicCompareAndSwap32Barrier", ios64_OSAtomicCAS32Barrier), W("_OSAtomicCompareAndSwapPtrBarrier", ios64_OSAtomicCASPtrBarrier),
    W("_OSMemoryBarrier", ios64_OSMemoryBarrier), W("_OSSpinLockLock", ios64_OSSpinLockLock), W("_OSSpinLockUnlock", ios64_OSSpinLockUnlock),
    W("___assert_rtn", ios64_assert_rtn), W("___stack_chk_fail", ios64_stack_chk_fail), W("___stack_chk_guard", g_stack_guard),
    W("_backtrace", ios64_backtrace), W("_backtrace_symbols", ios64_backtrace_symbols),
    W("__os_log_impl", ios64_os_log_impl), W("_os_log_type_enabled", ios64_os_log_type_enabled), W("__os_log_default", g_os_log_default),
    W("_atexit", ios64_atexit), W("___cxa_atexit", ios64_cxa_atexit), W("___udivti3", __udivti3),
    W("__Unwind_Resume", _Unwind_Resume),
};
#undef D
#undef W

uint64_t libsystem_lookup(const std::string& name) {
    static std::map<std::string, const void*> m = [] {
        g_stderr_p = stderr;
        g_stdout_p = stdout;
        std::map<std::string, const void*> r;
        for (const DirectSym* d = ios64_direct; d->name; ++d) r[d->name] = d->addr;
        for (auto& s : k_libsystem) r[s.name] = s.addr;
        return r;
    }();
    auto it = m.find(name);
    return it == m.end() ? 0 : (uint64_t)(uintptr_t)it->second;
}

} // namespace ios64
