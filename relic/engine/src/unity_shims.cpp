// PocketKiln - the parts of Android's C library and native API that 32-bit Unity and Mono need on top of the shims
// GameMaker games use: memory mapping, sockets that are always offline, wide characters, sensors, loopers, ...
#include "unity_shims.h"

#include "abi.h"
#include "unity_threads.h"

#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <ctime>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

namespace po {

#define S(i) rt.mem.ptr<char>(c.arg(i))
#define P(i) rt.mem.host(c.arg(i))
#define W(i) rt.mem.ptr<wchar_t>(c.arg(i))

void register_unity_shims(Runtime &rt, const std::map<std::string, std::string> &properties) {
    static_assert(sizeof(wchar_t) == 4);
    auto ok = [](Cpu &c) { c.ret(0); };
    auto fail_with = [](int e) { return [e](Cpu &c) { c.set_errno(e); c.ret(static_cast<uint32_t>(-1)); }; };
    auto fail = fail_with(ENOSYS);

    // ---- data
    gaddr page = rt.data("__page_size", 4);
    rt.mem.write32(page, 4096);
    rt.def_data("__page_size", page);
    gaddr env = rt.data("environ", 8);
    gaddr empty_env = rt.malloc(8);
    rt.mem.write32(empty_env, 0);
    rt.mem.write32(env, empty_env);
    rt.def_data("environ", env);
    rt.def_data("_ZSt7nothrow", rt.data("_ZSt7nothrow", 4));
    rt.def_data("data_start", rt.data("data_start", 4));
    rt.def_data("__data_start", rt.data("__data_start", 4));

    for (const char *n : {"_ctype_", "_tolower_tab_", "_toupper_tab_"}) {  // on Android these are pointers to the tables
        gaddr p = rt.data(std::string(n) + "ptr", 4);
        rt.mem.write32(p, rt.data(n, 0));
        rt.def_data(n, p);
    }

    // ---- mapped memory
    rt.def("mmap", [&rt](Cpu &c) {
        uint32_t len = c.arg(1), flags = c.arg(3), off = c.arg(5);
        int fd = static_cast<int>(c.arg(4));
        gaddr a = c.arg(0);
        if (flags & 0x10) rt.mem.commit(a, len);  // MAP_FIXED: a range the game already holds
        else a = rt.map_pages(len);
        if (!a) { c.set_errno(ENOMEM); c.ret(static_cast<uint32_t>(-1)); return; }
        if (flags & 0x10) std::memset(rt.mem.host(a), 0, len);
        if (!(flags & 0x20) && fd >= 0)
            for (uint32_t got = 0; got < len;) {
                ssize_t n = ::pread(fd, rt.mem.host(a + got), len - got, static_cast<off_t>(off) + got);
                if (n <= 0) break;
                got += static_cast<uint32_t>(n);
            }
        c.ret(a);
    });
    rt.def("munmap", [&rt](Cpu &c) { rt.unmap_pages(c.arg(0), c.arg(1)); c.ret(0); });
    rt.def("mprotect", [&rt](Cpu &c) { if (c.arg(2) & 4) rt.invalidate_code(c.arg(0), c.arg(1)); c.ret(0); });
    rt.def("mremap", fail_with(ENOMEM));
    rt.def("madvise", ok);
    rt.def("msync", ok);
    rt.def("memalign", [&rt](Cpu &c) {
        // The heap gives 16-byte alignment; larger ones are cut out of a bigger block, which free() can't take back
        // from the middle, so they come from the page allocator's side of the heap instead.
        uint32_t al = c.arg(0), n = c.arg(1);
        c.ret(al <= 16 ? rt.malloc(n) : rt.malloc_aligned(al, n));
    });
    rt.def("__aeabi_memmove", [&rt](Cpu &c) { std::memmove(P(0), P(1), c.arg(2)); });
    rt.def("__aeabi_memset", [&rt](Cpu &c) { std::memset(P(0), static_cast<int>(c.arg(2)), c.arg(1)); });
    rt.def("__aeabi_memclr", [&rt](Cpu &c) { std::memset(P(0), 0, c.arg(1)); });
    for (const char *n : {"4", "8"}) {
        rt.alias(std::string("__aeabi_memcpy") + n, "__aeabi_memcpy");
        rt.alias(std::string("__aeabi_memmove") + n, "__aeabi_memmove");
        rt.alias(std::string("__aeabi_memset") + n, "__aeabi_memset");
        rt.alias(std::string("__aeabi_memclr") + n, "__aeabi_memclr");
    }
    rt.linux_syscall = [&rt](Cpu &c) {
        uint32_t nr = c.reg(7);
        if (nr == 0xf0002) {  // cacheflush(start, end, 0)
            uint32_t a = c.reg(0), b = c.reg(1);
            if (b > a) rt.invalidate_code(a, b - a);
            c.ret(0);
        } else if (nr == 224) c.ret(guest_tid());
        else {
            rt.log("note: the game made Linux system call %u", nr);
            c.ret(static_cast<uint32_t>(-ENOSYS));
        }
    };
    rt.def("syscall", [&rt](Cpu &c) {
        uint32_t nr = c.arg(0);
        if (nr == 224) { c.ret(guest_tid()); return; }
        rt.log("note: the game called syscall(%u)", nr);
        c.set_errno(ENOSYS);
        c.ret(static_cast<uint32_t>(-1));
    });
    rt.def("cacheflush", [&rt](Cpu &c) { rt.invalidate_code(c.arg(0), c.arg(1) - c.arg(0)); c.ret(0); });

    // ---- C++ ABI
    rt.def("__cxa_guard_acquire", [&rt](Cpu &c) {
        auto *g = rt.mem.ptr<std::atomic<uint8_t>>(c.arg(0));  // byte 0: ready, byte 1: being made
        for (;;) {
            if (g[0].load()) { c.ret(0); return; }
            uint8_t z = 0;
            if (g[1].compare_exchange_strong(z, 1)) { c.ret(g[0].load() ? (g[1] = 0, 0) : 1); return; }
            usleep(50);
            deliver_signals(c);
        }
    });
    rt.def("__cxa_guard_release", [&rt](Cpu &c) { auto *g = rt.mem.ptr<std::atomic<uint8_t>>(c.arg(0)); g[0] = 1; g[1] = 0; });
    rt.def("__cxa_guard_abort", [&rt](Cpu &c) { rt.mem.ptr<std::atomic<uint8_t>>(c.arg(0))[1] = 0; });
    rt.def("__cxa_pure_virtual", [&rt](Cpu &c) { rt.stop(StopReason::CpuException, "the game called a pure virtual function"); c.halt(); });

    // ---- system
    rt.def("sysconf", [](Cpu &c) {
        switch (c.arg(0)) {
            case 0x06: c.ret(100); return;                       // _SC_CLK_TCK
            case 0x0b: c.ret(1024); return;                      // _SC_OPEN_MAX
            case 0x27: case 0x28: c.ret(4096); return;           // _SC_PAGESIZE
            case 0x60: case 0x61: c.ret(4); return;              // processors
            case 0x62: c.ret(2u << 18); return;                  // _SC_PHYS_PAGES: 2 GB, what a 32-bit game expects
            case 0x63: c.ret(1u << 18); return;                  // _SC_AVPHYS_PAGES
            default: c.ret(static_cast<uint32_t>(-1)); return;
        }
    });
    rt.def("__system_property_get", [&rt, properties](Cpu &c) {
        auto it = properties.find(rt.read_string(c.arg(0)));
        std::string v = it == properties.end() ? "" : it->second.substr(0, 91);
        std::memcpy(P(1), v.c_str(), v.size() + 1);
        c.ret(static_cast<uint32_t>(v.size()));
    });
    static std::map<std::string, gaddr> vars;
    static std::mutex vars_mx;
    rt.def("getenv", [&rt](Cpu &c) {
        std::lock_guard<std::mutex> lk(vars_mx);
        auto it = vars.find(rt.read_string(c.arg(0)));
        c.ret(it == vars.end() ? 0 : it->second);
    });
    rt.def("setenv", [&rt](Cpu &c) {
        std::lock_guard<std::mutex> lk(vars_mx);
        std::string k = rt.read_string(c.arg(0));
        if (c.arg(2) || !vars.count(k)) vars[k] = rt.strdup(rt.read_string(c.arg(1)));
        c.ret(0);
    });
    rt.def("unsetenv", [&rt](Cpu &c) { std::lock_guard<std::mutex> lk(vars_mx); vars.erase(rt.read_string(c.arg(0))); c.ret(0); });
    rt.def("uname", [&rt](Cpu &c) {
        const char *v[] = {"Linux", "localhost", "3.4.0", "#1", "armv7l", ""};
        for (int i = 0; i < 6; i++) std::snprintf(rt.mem.ptr<char>(c.arg(0) + 65 * i), 65, "%s", v[i]);
        c.ret(0);
    });
    rt.def("getcwd", [&rt](Cpu &c) { std::snprintf(S(0), c.arg(1), "/"); c.ret(c.arg(0)); });
    rt.def("chdir", ok);
    rt.def("getdtablesize", [](Cpu &c) { c.ret(1024); });
    rt.def("getresuid", [&rt](Cpu &c) { for (int i = 0; i < 3; i++) rt.mem.write32(c.arg(i), 10000); c.ret(0); });
    rt.def("setresuid", ok);
    rt.def("getgid", [](Cpu &c) { c.ret(10000); });
    rt.def("getegid", [](Cpu &c) { c.ret(10000); });
    for (const char *n : {"getgrgid", "getgrnam", "getpwnam", "popen", "gethostbyaddr"}) rt.def(n, ok);
    rt.def("getrusage", [&rt](Cpu &c) {
        struct rusage u{};
        ::getrusage(RUSAGE_SELF, &u);
        std::memset(P(1), 0, 72);
        rt.mem.write32(c.arg(1), static_cast<uint32_t>(u.ru_utime.tv_sec));
        rt.mem.write32(c.arg(1) + 4, static_cast<uint32_t>(u.ru_utime.tv_usec));
        rt.mem.write32(c.arg(1) + 8, static_cast<uint32_t>(u.ru_stime.tv_sec));
        rt.mem.write32(c.arg(1) + 12, static_cast<uint32_t>(u.ru_stime.tv_usec));
        c.ret(0);
    });
    rt.def("prctl", ok);
    rt.def("setitimer", ok);
    rt.def("clock", [](Cpu &c) { c.ret(static_cast<uint32_t>(::clock())); });
    rt.def("clock_getres", [&rt](Cpu &c) { if (c.arg(1)) { rt.mem.write32(c.arg(1), 0); rt.mem.write32(c.arg(1) + 4, 1); } c.ret(0); });
    for (const char *n : {"fork", "execv", "execve", "execl", "system", "waitpid", "ptrace", "pipe", "dup2", "pclose"}) rt.def(n, fail);

    // ---- files
    auto path = [&rt](gaddr p) { std::string s = rt.read_string(p); return rt.map_path ? rt.map_path(s) : s; };
    auto res = [](Cpu &c, long r) { if (r < 0) c.set_errno(errno); c.ret(static_cast<uint32_t>(r)); };
    rt.def("unlink", [path, res](Cpu &c) { res(c, ::unlink(path(c.arg(0)).c_str())); });
    rt.def("rmdir", [path, res](Cpu &c) { res(c, ::rmdir(path(c.arg(0)).c_str())); });
    rt.def("lstat", rt.host_fn("stat"));
    rt.def("readlink", fail_with(EINVAL));
    rt.def("fsync", [res](Cpu &c) { res(c, ::fsync(static_cast<int>(c.arg(0)))); });
    rt.def("ftruncate", [res](Cpu &c) { res(c, ::ftruncate(static_cast<int>(c.arg(0)), c.arg(1))); });
    rt.def("truncate", [path, res](Cpu &c) { res(c, ::truncate(path(c.arg(0)).c_str(), c.arg(1))); });
    rt.def("utime", ok);
    rt.def("utimes", ok);
    rt.def("fchmod", ok);
    rt.def("fchown", ok);
    rt.def("dup", [res](Cpu &c) { res(c, ::dup(static_cast<int>(c.arg(0)))); });
    rt.def("isatty", ok);
    rt.def("sendfile", fail);
    rt.def("writev", [&rt, res](Cpu &c) {
        long sum = 0;
        for (uint32_t i = 0; i < c.arg(2); i++) {
            gaddr v = c.arg(1) + 8 * i;
            long n = ::write(static_cast<int>(c.arg(0)), rt.mem.host(rt.mem.read32(v)), rt.mem.read32(v + 4));
            if (n < 0) { res(c, sum ? sum : n); return; }
            sum += n;
        }
        c.ret(static_cast<uint32_t>(sum));
    });
    rt.alias("getc", "fgetc");
    rt.alias("__srget", "fgetc");
    rt.alias("putc", "fputc");
    rt.def("putchar", [](Cpu &c) { c.ret(c.arg(0)); });
    rt.def("ferror", ok);

    // ---- strings
    rt.def("isalnum", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::isalnum(static_cast<int>(c.arg(0)))); });
    rt.def("isalpha", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::isalpha(static_cast<int>(c.arg(0)))); });
    rt.def("isdigit", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::isdigit(static_cast<int>(c.arg(0)))); });
    rt.def("isprint", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::isprint(static_cast<int>(c.arg(0)))); });
    rt.def("isgraph", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::isgraph(static_cast<int>(c.arg(0)))); });
    static const std::pair<const char *, int (*)(int)> wide[] = {{"iswalpha", ::isalpha}, {"iswcntrl", ::iscntrl}, {"iswdigit", ::isdigit}, {"iswlower", ::islower}, {"iswprint", ::isprint},
        {"iswpunct", ::ispunct}, {"iswspace", ::isspace}, {"iswupper", ::isupper}, {"iswxdigit", ::isxdigit}};
    for (auto &w : wide) { auto f = w.second; rt.def(w.first, [f](Cpu &c) { c.ret(c.arg(0) < 128 && f(static_cast<int>(c.arg(0)))); }); }
    rt.def("wcscmp", [&rt](Cpu &c) {
        gaddr a = c.arg(0), b = c.arg(1);
        for (;; a += 4, b += 4) {
            uint32_t x = rt.mem.read32(a), y = rt.mem.read32(b);
            if (x != y || !x) { c.ret(static_cast<uint32_t>(x < y ? -1 : x > y)); return; }
        }
    });
    rt.def("wcsncpy", [&rt](Cpu &c) {
        bool end = false;
        for (uint32_t i = 0; i < c.arg(2); i++) {
            uint32_t v = end ? 0 : rt.mem.read32(c.arg(1) + i * 4);
            end |= !v;
            rt.mem.write32(c.arg(0) + i * 4, v);
        }
        c.ret(c.arg(0));
    });
    rt.def("difftime", [](Cpu &c) { c.retd(static_cast<double>(static_cast<int32_t>(c.arg(0))) - static_cast<double>(static_cast<int32_t>(c.arg(1)))); });
    rt.def("link", fail);
    rt.def("symlink", fail);
    rt.def("isspace", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::isspace(static_cast<int>(c.arg(0)))); });
    rt.def("isxdigit", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::isxdigit(static_cast<int>(c.arg(0)))); });
    rt.def("islower", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::islower(static_cast<int>(c.arg(0)))); });
    rt.def("isupper", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::isupper(static_cast<int>(c.arg(0)))); });
    rt.def("ispunct", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::ispunct(static_cast<int>(c.arg(0)))); });
    rt.def("iscntrl", [](Cpu &c) { c.ret(c.arg(0) < 128 && ::iscntrl(static_cast<int>(c.arg(0)))); });
    rt.def("strcspn", [&rt](Cpu &c) { c.ret(static_cast<uint32_t>(std::strcspn(S(0), S(1)))); });
    rt.def("tolower", [](Cpu &c) { c.ret(c.arg(0) < 128 ? static_cast<uint32_t>(::tolower(static_cast<int>(c.arg(0)))) : c.arg(0)); });
    rt.def("toupper", [](Cpu &c) { c.ret(c.arg(0) < 128 ? static_cast<uint32_t>(::toupper(static_cast<int>(c.arg(0)))) : c.arg(0)); });
    rt.def("strcasestr", [&rt](Cpu &c) { const char *r = ::strcasestr(S(0), S(1)); c.ret(r ? rt.mem.guest(r) : 0); });
    rt.def("strcoll", [&rt](Cpu &c) { c.ret(static_cast<uint32_t>(std::strcmp(S(0), S(1)))); });
    rt.def("strlcpy", [&rt](Cpu &c) {
        size_t l = std::strlen(S(1)), n = c.arg(2);
        if (n) { size_t k = std::min(l, n - 1); std::memmove(S(0), S(1), k); S(0)[k] = 0; }
        c.ret(static_cast<uint32_t>(l));
    });
    rt.def("strsep", [&rt](Cpu &c) {
        gaddr p = rt.mem.read32(c.arg(0));
        if (!p) { c.ret(0); return; }
        char *s = rt.mem.ptr<char>(p);
        size_t n = std::strcspn(s, S(1));
        rt.mem.write32(c.arg(0), s[n] ? p + static_cast<uint32_t>(n) + 1 : 0);
        s[n] = 0;
        c.ret(p);
    });
    rt.def("strxfrm", [&rt](Cpu &c) { size_t n = std::strlen(S(1)); if (c.arg(2) > n) std::memcpy(S(0), S(1), n + 1); c.ret(static_cast<uint32_t>(n)); });
    auto strtoll_fn = [&rt](bool is_signed) {
        return [&rt, is_signed](Cpu &c) {
            char *e;
            const char *s = S(0);
            uint64_t v = is_signed ? static_cast<uint64_t>(std::strtoll(s, &e, static_cast<int>(c.arg(2)))) : std::strtoull(s, &e, static_cast<int>(c.arg(2)));
            if (c.arg(1)) rt.mem.write32(c.arg(1), c.arg(0) + static_cast<uint32_t>(e - s));
            c.ret64(v);
        };
    };
    rt.def("strtoull", strtoll_fn(false));
    rt.def("strtoll", strtoll_fn(true));
    rt.def("setlocale", [&rt](Cpu &c) { static gaddr l = rt.strdup("C"); c.ret(l); });
    rt.def("bsearch", [&rt](Cpu &c) {
        gaddr key = c.arg(0), base = c.arg(1), cmp = c.arg(4);
        uint32_t n = c.arg(2), sz = c.arg(3), lo = 0, hi = n;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            int32_t r = static_cast<int32_t>(c.call(cmp, {key, base + mid * sz}));
            if (r == 0) { c.ret(base + mid * sz); return; }
            if (r < 0) hi = mid; else lo = mid + 1;
        }
        c.ret(0);
    });
    rt.def("qsort", [&rt](Cpu &c) {  // a merge sort: these lists can be long
        gaddr base = c.arg(0), cmp = c.arg(3);
        uint32_t n = c.arg(1), sz = c.arg(2);
        if (n < 2 || !sz) return;
        gaddr tmp = rt.malloc(n * sz), src = base, dst = tmp;
        for (uint32_t w = 1; w < n; w *= 2, std::swap(src, dst))
            for (uint32_t i = 0; i < n; i += 2 * w) {
                uint32_t a = i, am = std::min(n, i + w), b = am, bm = std::min(n, i + 2 * w), o = i;
                while (a < am || b < bm) {
                    bool left = b >= bm || (a < am && static_cast<int32_t>(c.call(cmp, {src + a * sz, src + b * sz})) <= 0);
                    uint32_t &from = left ? a : b;
                    std::memcpy(rt.mem.host(dst + o++ * sz), rt.mem.host(src + from++ * sz), sz);
                }
            }
        if (src != base) std::memcpy(rt.mem.host(base), rt.mem.host(src), static_cast<size_t>(n) * sz);
        rt.free(tmp);
    });

    // ---- wide characters (Android's C library had none to speak of; bytes are characters)
    rt.def("btowc", [](Cpu &c) { c.ret(c.arg(0)); });
    rt.def("wctob", [](Cpu &c) { c.ret(c.arg(0) < 256 ? c.arg(0) : static_cast<uint32_t>(-1)); });
    rt.def("mbrtowc", [&rt](Cpu &c) {
        if (!c.arg(1)) { c.ret(0); return; }
        uint8_t ch = P(1)[0];
        if (!c.arg(2)) { c.ret(static_cast<uint32_t>(-2)); return; }
        if (c.arg(0)) rt.mem.write32(c.arg(0), ch);
        c.ret(ch ? 1 : 0);
    });
    rt.def("wcrtomb", [&rt](Cpu &c) { if (c.arg(0)) P(0)[0] = static_cast<uint8_t>(c.arg(1)); c.ret(1); });
    rt.def("wmemchr", [&rt](Cpu &c) { const wchar_t *r = std::wmemchr(W(0), static_cast<wchar_t>(c.arg(1)), c.arg(2)); c.ret(r ? rt.mem.guest(r) : 0); });
    rt.def("wmemcmp", [&rt](Cpu &c) { c.ret(static_cast<uint32_t>(std::wmemcmp(W(0), W(1), c.arg(2)))); });
    rt.def("wmemcpy", [&rt](Cpu &c) { std::memcpy(P(0), P(1), c.arg(2) * 4); c.ret(c.arg(0)); });
    rt.def("wmemmove", [&rt](Cpu &c) { std::memmove(P(0), P(1), c.arg(2) * 4); c.ret(c.arg(0)); });
    rt.def("wmemset", [&rt](Cpu &c) { std::wmemset(W(0), static_cast<wchar_t>(c.arg(1)), c.arg(2)); c.ret(c.arg(0)); });
    rt.def("wcscoll", [&rt](Cpu &c) { c.ret(static_cast<uint32_t>(std::wcscmp(W(0), W(1)))); });
    rt.def("wcsxfrm", [&rt](Cpu &c) { size_t n = std::wcslen(W(1)); if (c.arg(2) > n) std::wmemcpy(W(0), W(1), n + 1); c.ret(static_cast<uint32_t>(n)); });
    static const char *kinds[] = {"", "alnum", "alpha", "blank", "cntrl", "digit", "graph", "lower", "print", "punct", "space", "upper", "xdigit"};
    rt.def("wctype", [&rt](Cpu &c) {
        std::string n = rt.read_string(c.arg(0));
        for (uint32_t i = 1; i < 13; i++) if (n == kinds[i]) { c.ret(i); return; }
        c.ret(0);
    });
    rt.def("iswctype", [](Cpu &c) { c.ret(c.arg(1) && c.arg(1) < 13 && std::iswctype(c.arg(0), std::wctype(kinds[c.arg(1)])) ? 1 : 0); });
    rt.def("towlower", [](Cpu &c) { c.ret(static_cast<uint32_t>(std::towlower(c.arg(0)))); });
    rt.def("towupper", [](Cpu &c) { c.ret(static_cast<uint32_t>(std::towupper(c.arg(0)))); });
    for (const char *n : {"wcsftime", "getwc", "putwc", "ungetwc"}) rt.def(n, fail);

    // ---- numbers
#define D1(name, fn) rt.def(name, [](Cpu &c) { c.retd(fn(c.argd(0))); })
    D1("acos", acos); D1("asin", asin); D1("atan", atan); D1("cosh", cosh); D1("sinh", sinh); D1("tanh", tanh);
    D1("rint", rint); D1("round", round); D1("trunc", trunc); D1("cbrt", cbrt); D1("exp2", exp2); D1("log2", log2); D1("fabs", fabs);
    rt.def("roundf", [](Cpu &c) { c.retf(roundf(c.argf(0))); });
    rt.def("truncf", [](Cpu &c) { c.retf(truncf(c.argf(0))); });
    rt.def("fabsf", [](Cpu &c) { c.retf(fabsf(c.argf(0))); });
    rt.def("fminf", [](Cpu &c) { c.retf(fminf(c.argf(0), c.argf(1))); });
    rt.def("fmaxf", [](Cpu &c) { c.retf(fmaxf(c.argf(0), c.argf(1))); });
    rt.def("fmaf", [](Cpu &c) { c.retf(fmaf(c.argf(0), c.argf(1), c.argf(2))); });
    rt.def("nextafterf", [](Cpu &c) { c.retf(nextafterf(c.argf(0), c.argf(1))); });
    rt.def("frexp", [&rt](Cpu &c) { int e; double r = frexp(c.argd(0), &e); rt.mem.write32(c.arg(2), static_cast<uint32_t>(e)); c.retd(r); });
    rt.def("ldexp", [](Cpu &c) { c.retd(ldexp(c.argd(0), static_cast<int>(c.arg(2)))); });
    rt.def("isnan", [](Cpu &c) { c.ret(std::isnan(c.argd(0))); });
    rt.def("__isnan", [](Cpu &c) { c.ret(std::isnan(c.argd(0))); });
    rt.def("isinf", [](Cpu &c) { c.ret(std::isinf(c.argd(0))); });
    rt.def("__fpclassifyf", [](Cpu &c) {  // Android's values: INFINITE 1, NAN 2, NORMAL 4, SUBNORMAL 8, ZERO 16
        float v = c.argf(0);
        c.ret(std::isinf(v) ? 1 : std::isnan(v) ? 2 : v == 0 ? 16 : std::fpclassify(v) == FP_SUBNORMAL ? 8 : 4);
    });
    rt.def("div", [&rt](Cpu &c) {
        int32_t n = static_cast<int32_t>(c.arg(1)), d = static_cast<int32_t>(c.arg(2));
        rt.mem.write32(c.arg(0), static_cast<uint32_t>(n / d));
        rt.mem.write32(c.arg(0) + 4, static_cast<uint32_t>(n % d));
    });

    // ---- network: always offline (the servers these games knew are gone)
    for (const char *n : {"socket", "bind", "connect", "listen", "accept", "send", "sendto", "sendmsg", "recv", "recvfrom", "recvmsg",
                          "setsockopt", "getsockopt", "getsockname", "getpeername", "shutdown"})
        rt.def(n, fail_with(ENETDOWN));
    gaddr herr = rt.malloc(4);
    rt.mem.write32(herr, 1);
    rt.def("__get_h_errno", [herr](Cpu &c) { c.ret(herr); });
    rt.def("gethostname", [&rt](Cpu &c) { std::snprintf(S(0), c.arg(1), "localhost"); c.ret(0); });
    rt.def("gai_strerror", [&rt](Cpu &c) { static gaddr m = rt.strdup("offline"); c.ret(m); });
    rt.def("inet_aton", ok);
    rt.def("epoll_create", fail);
    rt.def("epoll_ctl", fail);
    rt.def("epoll_wait", fail);

    // ---- Android's native API. Input and sensors reach the game through Java, so these are empty here.
    rt.def("ALooper_forThread", [](Cpu &c) { c.ret(0x1000); });
    rt.def("ALooper_prepare", [](Cpu &c) { c.ret(0x1000); });
    rt.def("ALooper_pollAll", [&rt](Cpu &c) {
        for (int i = 1; i < 4; i++) if (c.arg(i)) rt.mem.write32(c.arg(i), 0);
        c.ret(static_cast<uint32_t>(-3));  // ALOOPER_POLL_TIMEOUT
    });
    rt.def("ALooper_wake", ok);
    for (const char *n : {"AInputQueue_attachLooper", "AInputQueue_detachLooper", "AInputQueue_finishEvent", "AInputQueue_preDispatchEvent"}) rt.def(n, ok);
    rt.def("AInputQueue_getEvent", fail);
    rt.def("ASensorManager_getInstance", [](Cpu &c) { c.ret(0x1100); });
    rt.def("ASensorManager_getDefaultSensor", ok);
    rt.def("ASensorManager_getSensorList", [&rt](Cpu &c) { if (c.arg(1)) rt.mem.write32(c.arg(1), 0); c.ret(0); });
    rt.def("ASensorManager_createEventQueue", [](Cpu &c) { c.ret(0x1200); });
    for (const char *n : {"ASensorManager_destroyEventQueue", "ASensorEventQueue_disableSensor", "ASensorEventQueue_enableSensor",
                          "ASensorEventQueue_getEvents", "ASensorEventQueue_hasEvents", "ASensorEventQueue_setEventRate", "ASensor_getMinDelay",
                          "ASensor_getName", "ASensor_getResolution", "ASensor_getType", "ASensor_getVendor"})
        rt.def(n, ok);
    rt.def("AConfiguration_new", [&rt](Cpu &c) { c.ret(rt.malloc(64)); });
    rt.def("AConfiguration_delete", [&rt](Cpu &c) { rt.free(c.arg(0)); });
    rt.def("AConfiguration_fromAssetManager", ok);
    rt.def("AAssetManager_fromJava", ok);
}

}  // namespace po
