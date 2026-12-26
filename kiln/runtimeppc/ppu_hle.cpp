// PocketKiln PS3 runtime - high-level versions of the system library functions a game imports (sysPrxForUser,
// cellSysutil, cellFs, cellGcmSys, cellAudio, cellPad, ...). Each takes its arguments from r3-r10 and returns r3.
// Functions not written yet log their first call and return CELL_OK.
// SPDX-License-Identifier: MIT
#include "ppu_host.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utime.h>

namespace ps3 {

void gcm_register();   // ppu_gcm.cpp
void audio_register(); // ppu_audio.cpp
void spurs_register(); // ppu_spurs.cpp
void savedata_register();   // ppu_savedata.cpp

static std::mutex g_hle_m;
static std::map<std::string, HleFn> g_hle_by_name;
struct HleSlot { std::string name; HleFn fn; };
static std::vector<HleSlot> g_slots;

void hle_register(const char* name, HleFn fn) { g_hle_by_name[name] = fn; }

uint32_t hle_opd_for(const std::string& module, const std::string& name) {
    std::lock_guard<std::mutex> g(g_hle_m);
    uint32_t i = (uint32_t)g_slots.size();
    auto it = g_hle_by_name.find(name);
    g_slots.push_back({name.empty() ? module + "?" : name, it == g_hle_by_name.end() ? nullptr : it->second});
    uint32_t opd = HLE_OPD + i * 8;
    w32(opd, HLE_CODE + i * 4);
    w32(opd + 4, g_proc.toc);
    return opd;
}

void hle_dispatch(PPU* c, uint32_t code) {
    uint32_t i = (code - HLE_CODE) / 4;
    HleSlot* s;
    {
        std::lock_guard<std::mutex> g(g_hle_m);
        if (i >= g_slots.size()) { log("bad HLE call %08X", code); std::abort(); }
        s = &g_slots[i];
    }
    if (!s->fn) {
        static std::set<std::string> seen;
        static std::mutex m;
        std::lock_guard<std::mutex> g(m);
        if (seen.insert(s->name).second)
            log("HLE %s not written yet: returning 0 (r3 %llX r4 %llX r5 %llX)", s->name.c_str(),
                (unsigned long long)c->r[3], (unsigned long long)c->r[4], (unsigned long long)c->r[5]);
        c->r[3] = 0;
        return;
    }
    if (g_trace) log("%s(%llX, %llX, %llX, %llX)", s->name.c_str(), (unsigned long long)c->r[3], (unsigned long long)c->r[4],
                     (unsigned long long)c->r[5], (unsigned long long)c->r[6]);
    Thread* t = cur();
    uint32_t was = 0, was_arg = 0;
    if (t) { was = t->in_hle.exchange(i + 1); was_arg = t->in_arg.exchange((uint32_t)c->r[3]); }
    c->r[3] = s->fn(c);
    if (t) { t->in_hle = was; t->in_arg = was_arg; }
}
std::string hle_name(uint32_t slot) {
    std::lock_guard<std::mutex> g(g_hle_m);
    return slot < g_slots.size() ? g_slots[slot].name : std::string("?");
}

#define A(i) (c->r[3 + (i)])
#define A32(i) ((uint32_t)c->r[3 + (i)])
#define HLE(name) static uint64_t name(PPU* c)

// ================================================================ sysPrxForUser
static std::shared_ptr<KMutex> lwm(uint32_t p) { return kobj_get<KMutex>(r32(p + 0x10)); }

HLE(sys_initialize_tls) {
    c->r[13] = tls_alloc();
    return CELL_OK;
}
HLE(sys_lwmutex_create) {   // (lwmutex*, attr{protocol, recursive, name[8]})
    auto m = std::make_shared<KMutex>();
    m->recursive = r32(A32(1) + 4) == 0x10;
    uint32_t id = kobj_add(m, 0x95);
    uint32_t p = A32(0);
    w32(p, 0); w32(p + 4, 0); w32(p + 8, r32(A32(1)) | r32(A32(1) + 4)); w32(p + 12, 0); w32(p + 16, id); w32(p + 20, 0);
    return CELL_OK;
}
HLE(sys_lwmutex_destroy) { kobj_remove(r32(A32(0) + 0x10)); w32(A32(0) + 0x10, 0); return CELL_OK; }
HLE(sys_lwmutex_lock) {
    auto m = lwm(A32(0));
    if (!m) return CELL_ESRCH;
    uint32_t r = m->lock(c->id, A(1));
    if (!r) w32(A32(0), c->id);
    return r;
}
HLE(sys_lwmutex_trylock) {
    auto m = lwm(A32(0));
    if (!m) return CELL_ESRCH;
    uint32_t r = m->trylock(c->id);
    if (!r) w32(A32(0), c->id);
    return r;
}
HLE(sys_lwmutex_unlock) {
    auto m = lwm(A32(0));
    if (!m) return CELL_ESRCH;
    if (m->owner == c->id && m->count == 1) w32(A32(0), 0);
    return m->unlock(c->id);
}
HLE(sys_lwcond_create) {   // (lwcond*, lwmutex*, attr)
    auto cv = std::make_shared<KCond>();
    cv->mx = lwm(A32(1));
    if (!cv->mx) return CELL_ESRCH;
    w32(A32(0), A32(1));
    w32(A32(0) + 4, kobj_add(cv, 0x97));
    return CELL_OK;
}
HLE(sys_lwcond_destroy) { kobj_remove(r32(A32(0) + 4)); return CELL_OK; }
HLE(sys_lwcond_wait) {
    auto cv = kobj_get<KCond>(r32(A32(0) + 4));
    if (!cv) return CELL_ESRCH;
    uint32_t mp = r32(A32(0));
    w32(mp, 0);
    uint32_t r = cv->wait(c->id, A(1));
    w32(mp, c->id);
    return r;
}
HLE(sys_lwcond_signal) { auto cv = kobj_get<KCond>(r32(A32(0) + 4)); if (!cv) return CELL_ESRCH; cv->signal(false); return CELL_OK; }
HLE(sys_lwcond_signal_all) { auto cv = kobj_get<KCond>(r32(A32(0) + 4)); if (!cv) return CELL_ESRCH; cv->signal(true); return CELL_OK; }
HLE(sys_ppu_thread_create) {   // (u64 *id, entry opd, arg, prio, stack, flags, name)
    // the id must be in place before the thread runs: threads look themselves up by it
    uint32_t id = thread_create(A32(1), A(2), A32(3), A32(4), (A(5) & 1) != 0, rstr(A32(6), 27), false);
    w64(A32(0), id);
    thread_start(id);
    return CELL_OK;
}
HLE(sys_ppu_thread_get_id) { w64(A32(0), c->id); return CELL_OK; }
HLE(sys_ppu_thread_exit) { thread_exit(A(0)); }
HLE(sys_time_get_system_time) { (void)c; return now_us(); }
HLE(sys_process_is_stack) { return A32(0) >= MEM_STACK && A32(0) < MEM_STACK_END ? 1 : 0; }
HLE(sys_process_exit) { log("sys_process_exit(%d)", (int)A(0)); std::fflush(stderr); _exit((int)A(0)); }
HLE(hle_ok) { (void)c; return CELL_OK; }

HLE(sys_spu_image_import) {   // (sys_spu_image*, src, type): the SPU ELF at src as its loadable segments
    if (!spu_image_from_elf(A32(0), A32(1))) {
        log("sys_spu_image_import(%08X): not an SPU ELF", A32(1));
        return CELL_ENOEXEC;
    }
    return CELL_OK;
}

// ================================================================ cellFs
static std::mutex g_fs_m;
struct FsFile {
    int fd = -1; DIR* dir = nullptr; std::string path;
    bool same_only = false;   // a disc file opened to write: each write must match what is there (see cellFsOpen)
};
static std::map<uint32_t, FsFile> g_files;
static uint32_t g_next_fd = 3;
static std::atomic<uint32_t> g_movie_tmp{0};

static uint32_t fs_err() {
    switch (errno) {
    case ENOENT: return CELL_ENOENT;
    case EEXIST: return CELL_EEXIST;
    case EISDIR: return CELL_EISDIR;
    case ENOTDIR: return CELL_ENOTDIR;
    case EBUSY: return CELL_EBUSY;
    case EBADF: return CELL_EBADF;
    default: return 0x80010023;   // CELL_FS_EIO
    }
}
static void mkdirs(const std::string& p) {
    for (size_t i = 1; i < p.size(); ++i)
        if (p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
}
// Game files on the host are links to the player's own copies or read-only files. A game writing there (an installer
// copying the disc to the HDD, say) must never change them: a write through a link replaces the link with a new file of
// its own, and a read-only file stays read-only even though the runtime may run with the rights to change it.
// the game's disc (the player's own folder: /dev_bdvd, /app_home) is read-only, as a Blu-ray is: nothing the game
// does may change, add to or remove from it
static bool on_disc(const std::string& h) {
    const std::string& r = g_proc.root;
    return !r.empty() && h.compare(0, r.size(), r) == 0 && (h.size() == r.size() || h[r.size()] == '/') &&
           h.compare(0, g_proc.save_root.size(), g_proc.save_root) != 0;
}
static bool writes_allowed(const std::string& h, bool writing, int& fl) {
    if (!writing) return true;
    if (on_disc(h)) return false;
    struct stat st;
    if (lstat(h.c_str(), &st) != 0) return true;
    if (S_ISLNK(st.st_mode)) {
        if (!(fl & O_CREAT)) return false;
        unlink(h.c_str());   // only the link goes: what it pointed at is untouched
        return true;
    }
    return (st.st_mode & S_IWUSR) != 0;
}
HLE(cellFsOpen) {   // (path, flags, fd*, arg, size)
    std::string g = rstr(A32(0)), h = host_path(g);
    uint32_t f = A32(1);
    int fl = (f & 3) == 0 ? O_RDONLY : (f & 3) == 1 ? O_WRONLY : O_RDWR;
    if (f & 0x40) fl |= O_CREAT;
    if (f & 0x80) fl |= O_EXCL;
    if (f & 0x200) fl |= O_TRUNC;
    if (f & 0x400) fl |= O_APPEND;
    if (fl & O_CREAT) mkdirs(h);
    bool same_only = false;
    if (!writes_allowed(h, (fl & (O_WRONLY | O_RDWR | O_TRUNC)) != 0, fl)) {
        // A file of the game's own folder opened to write: an installer copying the disc to the HDD, which here are the
        // same file (the player's installed cache beside the disc data). It stays untouched: the file is opened to
        // read, and each write is accepted only if it matches the bytes already there (a copy onto itself).
        struct stat st;
        if (!on_disc(h) || stat(h.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || (fl & O_APPEND)) {
            log("cellFsOpen %s (flags %X): refused a write to a protected file (%s)", g.c_str(), f, h.c_str());
            return 0x80010034;   // CELL_FS_EACCES
        }
        log("cellFsOpen %s (flags %X): the game's own file; writes are checked against it, not made", g.c_str(), f);
        fl = O_RDONLY;
        same_only = true;
    }
    int fd = -1;
    // a full-screen movie: the player shows it, and the game gets its first picture alone (ppu_movie.cpp)
    std::vector<uint8_t> stub;
    if (fl == O_RDONLY && movie_stub(h, stub)) {
        std::string tmp = g_proc.save_root + "/.kiln_movie_" + std::to_string(getpid()) + "_" + std::to_string(g_movie_tmp++);
        fd = open(tmp.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            unlink(tmp.c_str());   // (the player's own scratch file: it lives only as long as it is open)
            if (write(fd, stub.data(), stub.size()) != (ssize_t)stub.size()) { close(fd); fd = -1; }
            else { lseek(fd, 0, SEEK_SET); movie_play(h); }
        }
    }
    if (fd < 0) fd = open(h.c_str(), fl, 0644);
    if (fd < 0) {
        uint32_t e = fs_err();
        log("cellFsOpen %s: not found (%s)", g.c_str(), h.c_str());
        return e;
    }
    std::lock_guard<std::mutex> lk(g_fs_m);
    uint32_t id = g_next_fd++;
    g_files[id] = {fd, nullptr, g, same_only};
    w32(A32(2), id);
    if (g_trace) log("cellFsOpen %s -> %u", g.c_str(), id);
    else if (g.find("cache/") != std::string::npos) {   // a game's install cache (inFAMOUS): worth seeing in the log
        struct stat st{};
        fstat(fd, &st);
        log("cellFsOpen %s (%lld bytes)", g.c_str(), (long long)st.st_size);
    }
    return CELL_OK;
}
static int host_fd(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_fs_m);
    auto it = g_files.find(id);
    return it == g_files.end() ? -1 : it->second.fd;
}
HLE(cellFsRead) {   // (fd, buf, n, u64 *nread)
    int fd = host_fd(A32(0));
    if (fd < 0) return CELL_EBADF;
    ssize_t n = read(fd, mem(A32(1)), (size_t)A(2));
    if (n < 0) return fs_err();
    if (A32(3)) w64(A32(3), (uint64_t)n);
    return CELL_OK;
}
static bool fs_same_only(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_fs_m);
    auto it = g_files.find(id);
    return it != g_files.end() && it->second.same_only;
}
HLE(cellFsWrite) {
    int fd = host_fd(A32(0));
    if (fd < 0) return CELL_EBADF;
    if (fs_same_only(A32(0))) {   // must match what is there; then the position moves on as a write's would
        size_t len = (size_t)A(2);
        off_t at = lseek(fd, 0, SEEK_CUR);
        std::vector<uint8_t> cur(len);
        ssize_t got = pread(fd, cur.data(), len, at);
        if (got != (ssize_t)len || memcmp(cur.data(), mem(A32(1)), len) != 0) {
            log("cellFsWrite: a write that would change the game's own file (at %lld, %zu bytes): refused", (long long)at, len);
            return 0x80010034;   // CELL_FS_EACCES
        }
        lseek(fd, (off_t)len, SEEK_CUR);
        if (A32(3)) w64(A32(3), (uint64_t)len);
        return CELL_OK;
    }
    ssize_t n = write(fd, mem(A32(1)), (size_t)A(2));
    if (n < 0) return fs_err();
    if (A32(3)) w64(A32(3), (uint64_t)n);
    return CELL_OK;
}
HLE(cellFsClose) {
    std::lock_guard<std::mutex> lk(g_fs_m);
    auto it = g_files.find(A32(0));
    if (it == g_files.end()) return CELL_EBADF;
    if (it->second.fd >= 0) close(it->second.fd);
    if (it->second.dir) closedir(it->second.dir);
    g_files.erase(it);
    return CELL_OK;
}
HLE(cellFsLseek) {   // (fd, offset, whence, u64 *pos)
    int fd = host_fd(A32(0));
    if (fd < 0) return CELL_EBADF;
    off_t r = lseek(fd, (off_t)(int64_t)A(1), (int)A(2));
    if (r < 0) return fs_err();
    w64(A32(3), (uint64_t)r);
    return CELL_OK;
}
static void write_stat(uint32_t p, const struct stat& st) {
    bool dir = S_ISDIR(st.st_mode);
    w32(p, dir ? 0040777 : 0100666);
    w32(p + 4, 0); w32(p + 8, 0);
    w64(p + 12, st.st_atime); w64(p + 20, st.st_mtime); w64(p + 28, st.st_ctime);
    w64(p + 36, dir ? 4096 : (uint64_t)st.st_size);
    w64(p + 44, 4096);
}
HLE(cellFsStat) {
    std::string g = rstr(A32(0));
    struct stat st;
    if (stat(host_path(g).c_str(), &st) != 0) {
        if (g_trace) log("cellFsStat %s: missing", g.c_str());
        return CELL_ENOENT;
    }
    std::vector<uint8_t> stub;   // (a movie the player shows: the size of what the game will be given)
    if (S_ISREG(st.st_mode) && movie_stub(host_path(g), stub)) st.st_size = (off_t)stub.size();
    write_stat(A32(1), st);
    return CELL_OK;
}
HLE(cellFsFstat) {
    int fd = host_fd(A32(0));
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) return CELL_EBADF;
    write_stat(A32(1), st);
    return CELL_OK;
}
HLE(cellFsOpendir) {
    std::string g = rstr(A32(0));
    DIR* d = opendir(host_path(g).c_str());
    if (!d) return fs_err();
    std::lock_guard<std::mutex> lk(g_fs_m);
    uint32_t id = g_next_fd++;
    g_files[id] = {-1, d, g};
    w32(A32(1), id);
    return CELL_OK;
}
HLE(cellFsReaddir) {   // (fd, CellFsDirent*{u8 type, u8 namlen, char name[256]}, u64 *nread)
    std::lock_guard<std::mutex> lk(g_fs_m);
    auto it = g_files.find(A32(0));
    if (it == g_files.end() || !it->second.dir) return CELL_EBADF;
    struct dirent* e = readdir(it->second.dir);
    if (!e) { w64(A32(2), 0); return CELL_OK; }
    uint32_t p = A32(1);
    std::string n = e->d_name;
    PPUMEM[p] = e->d_type == DT_DIR ? 1 : 2;
    PPUMEM[p + 1] = (uint8_t)n.size();
    wstr(p + 2, n, 256);
    w64(A32(2), 258);
    return CELL_OK;
}
constexpr uint32_t CELL_FS_EROFS = 0x80010035;   // the disc is read-only
HLE(cellFsMkdir) {
    std::string h = host_path(rstr(A32(0)));
    struct stat st;
    if (on_disc(h)) return stat(h.c_str(), &st) == 0 ? CELL_EEXIST : CELL_FS_EROFS;   // one the disc has: there already
    mkdirs(h + "/");
    return CELL_OK;
}
HLE(cellFsRmdir) { std::string h = host_path(rstr(A32(0))); if (on_disc(h)) return CELL_FS_EROFS; return rmdir(h.c_str()) ? fs_err() : CELL_OK; }
HLE(cellFsUnlink) { std::string h = host_path(rstr(A32(0))); if (on_disc(h)) return CELL_FS_EROFS; return unlink(h.c_str()) ? fs_err() : CELL_OK; }
HLE(cellFsRename) {
    std::string a = host_path(rstr(A32(0))), b = host_path(rstr(A32(1)));
    if (on_disc(a) || on_disc(b)) return CELL_FS_EROFS;
    return rename(a.c_str(), b.c_str()) ? fs_err() : CELL_OK;
}
HLE(cellFsFsync) { int fd = host_fd(A32(0)); if (fd >= 0) fsync(fd); return CELL_OK; }

// the LV2 file system calls FIOS and the C library make directly: the same as cellFs, arguments mostly in the same order
uint64_t fs_syscall(PPU* c, uint32_t num, bool& handled) {
    handled = true;
    switch (num) {
    case 801: {   // sys_fs_open(path, flags, fd*, mode, arg, size)
        c->r[6] = c->r[7];
        c->r[7] = c->r[8];
        return cellFsOpen(c);
    }
    case 802: return cellFsRead(c);
    case 803: return cellFsWrite(c);
    case 804: case 807: return cellFsClose(c);
    case 805: return cellFsOpendir(c);
    case 806: return cellFsReaddir(c);
    case 808: return cellFsStat(c);
    case 809: return cellFsFstat(c);
    case 811: return cellFsMkdir(c);
    case 812: return cellFsRename(c);
    case 813: return cellFsRmdir(c);
    case 814: return cellFsUnlink(c);
    case 815: return CELL_OK;   // utime
    case 817: return CELL_OK;   // fcntl
    case 818: return cellFsLseek(c);
    case 819: case 820: return cellFsFsync(c);
    case 821: case 822: {   // fget_block_size(fd, sector*, block*, ...) / get_block_size(path, ...)
        if (A32(1)) w64(A32(1), 512);
        if (A32(2)) w64(A32(2), 4096);
        return CELL_OK;
    }
    case 831: {
        std::string h = host_path(rstr(A32(0)));
        int fl = 0;
        if (!writes_allowed(h, true, fl)) return 0x80010034;
        return truncate(h.c_str(), (off_t)A(1)) ? CELL_ENOENT : CELL_OK;
    }
    case 832: { int fd = host_fd(A32(0)); return fd < 0 || ftruncate(fd, (off_t)A(1)) ? CELL_EBADF : CELL_OK; }
    case 834: return CELL_OK;   // chmod
    case 837: case 838: case 839: return CELL_OK;
    case 840: {   // disk_free(path, total*, avail*)
        w64(A32(1), 40ull << 30);
        w64(A32(2), 20ull << 30);
        return CELL_OK;
    }
    }
    handled = false;
    return 0;
}

// ================================================================ cellSysutil
struct SysutilCb { uint32_t func = 0, userdata = 0; };
static SysutilCb g_sysutil_cb[4];
static std::mutex g_sysutil_m;
static std::vector<std::pair<uint32_t, std::vector<uint64_t>>> g_sysutil_queue;   // guest callbacks to run
void sysutil_queue(uint32_t opd, std::vector<uint64_t> args) {
    std::lock_guard<std::mutex> g(g_sysutil_m);
    g_sysutil_queue.push_back({opd, std::move(args)});
}
HLE(cellSysutilRegisterCallback) { if (A32(0) < 4) g_sysutil_cb[A32(0)] = {A32(1), A32(2)}; return CELL_OK; }
HLE(cellSysutilUnregisterCallback) { if (A32(0) < 4) g_sysutil_cb[A32(0)] = {}; return CELL_OK; }
HLE(cellSysutilCheckCallback) {
    (void)c;
    std::vector<std::pair<uint32_t, std::vector<uint64_t>>> q;
    {
        std::lock_guard<std::mutex> g(g_sysutil_m);
        q.swap(g_sysutil_queue);
    }
    for (auto& [opd, args] : q) {
        uint64_t a[4] = {0, 0, 0, 0};
        for (size_t i = 0; i < args.size() && i < 4; ++i) a[i] = args[i];
        call_guest(opd, {a[0], a[1], a[2], a[3]});
    }
    return CELL_OK;
}
HLE(cellSysutilGetSystemParamInt) {
    uint32_t v = 0;
    switch (A32(0)) {
    case 0x111: v = 18; break;   // language: English (UK)
    case 0x112: v = 1; break;    // enter button: cross
    case 0x114: v = 2; break;    // date format DDMMYYYY
    case 0x115: v = 1; break;    // 24 hour clock
    case 0x116: v = 0; break;    // time zone
    case 0x117: v = 0; break;    // summer time
    case 0x121: v = 9; break;    // parental level
    case 0x123: v = 0; break;    // license area SCEE? (0 = SCEJ...); unused by most games
    case 0x141: v = 0; break;    // camera PLFREQ
    case 0x151: v = 0; break;    // pad rumble
    case 0x152: v = 0; break;    // keyboard type
    case 0x153: v = 0; break;    // Japanese keyboard entry
    case 0x154: v = 0; break;
    case 0x155: v = 0; break;
    case 0x156: v = 1; break;    // rumble on
    }
    w32(A32(1), v);
    return CELL_OK;
}
HLE(cellSysutilGetSystemParamString) { wstr(A32(1), A32(0) == 0x113 ? "Player" : "", A32(2) ? A32(2) : 64); return CELL_OK; }
HLE(cellVideoOutGetState) {   // (out, device, state*)
    uint32_t p = A32(2);
    memset(mem(p), 0, 16);
    PPUMEM[p] = 2;          // enabled
    PPUMEM[p + 1] = 1;      // RGB
    PPUMEM[p + 8] = 2;      // 1280x720
    PPUMEM[p + 9] = 1;      // progressive
    PPUMEM[p + 11] = 2;     // 16:9
    w16(p + 14, 4);         // 59.94 Hz
    return CELL_OK;
}
HLE(cellVideoOutGetResolution) {   // (id, {u16 w, u16 h}*)
    static const uint16_t wh[][2] = {{0, 0}, {1920, 1080}, {1280, 720}, {0, 0}, {720, 480}, {720, 576}};
    uint32_t id = A32(0) < 6 ? A32(0) : 2;
    w16(A32(1), wh[id][0]);
    w16(A32(1) + 2, wh[id][1]);
    return CELL_OK;
}
HLE(cellVideoOutGetResolutionAvailability) { uint32_t id = A32(1); return id == 2 || id == 4 || id == 5 ? 1 : 0; }
HLE(cellVideoOutGetNumberOfDevice) { (void)c; return 1; }
HLE(cellVideoOutGetDeviceInfo) { memset(mem(A32(2)), 0, 0x30); PPUMEM[A32(2) + 2] = 2; return CELL_OK; }
HLE(cellAudioOutGetState) {   // (out, device, state*)
    uint32_t p = A32(2);
    memset(mem(p), 0, 16);
    PPUMEM[p] = 2;          // enabled
    PPUMEM[p + 12] = 0;     // LPCM
    PPUMEM[p + 13] = 2;     // 2 channels
    PPUMEM[p + 14] = 4;     // 48 kHz
    return CELL_OK;
}
HLE(cellAudioOutGetSoundAvailability) { return A32(1) == 0 && A32(2) == 4 ? 2 : 0; }   // LPCM 48 kHz: stereo
HLE(cellAudioOutGetNumberOfDevice) { (void)c; return 1; }
HLE(cellAudioOutGetDeviceInfo) { memset(mem(A32(2)), 0, 0x20); PPUMEM[A32(2) + 2] = 2; return CELL_OK; }
HLE(cellMsgDialogOpen2) {   // (type, msg, callback, userdata, extparam)
    log("message dialog: %s", rstr(A32(1)).c_str());
    uint32_t button_type = (A32(0) >> 4) & 7;
    if (button_type && A32(2)) sysutil_queue(A32(2), {1, A(3)});   // "Yes" / "OK"
    return CELL_OK;
}
HLE(cellDiscGameGetBootDiscInfo) {   // (info*{u32 systemVersion, char titleId[10]})
    memset(mem(A32(0)), 0, 16);
    wstr(A32(0) + 4, g_proc.title_id, 10);
    return CELL_OK;
}
HLE(cellGameDataCheckCreate2) {   // (version, dirName, errDialog, funcStat(cbResult, get, set), container)
    std::string dir = rstr(A32(1), 32);
    std::string content = "/dev_hdd0/game/" + dir, data = content + "/USRDIR";
    struct stat st;
    bool exists = stat(host_path(data).c_str(), &st) == 0;
    if (!exists) mkdirs(host_path(data) + "/");
    uint32_t blk = mem_alloc_hle(0x1400, 16);
    uint32_t res = blk, get = blk + 0x40, set = blk + 0x1000;
    memset(mem(blk), 0, 0x1400);
    w32(get, 20 * 1024 * 1024);              // hddFreeSizeKB
    w32(get + 4, exists ? 0 : 1);            // isNewData
    wstr(get + 8, content, 128);             // contentInfoPath
    wstr(get + 136, data, 128);              // gameDataPath
    // getParam (CellGameDataSystemFileParam) at +0x120: title, ..., titleId
    wstr(get + 0x120, "inFAMOUS", 128);
    wstr(get + 0x120 + 128 + 20 * 128, g_proc.title_id, 10);
    w32(get + 0x120 + 0xE40, 1024);          // sizeKB (after getParam)
    log("game data '%s' -> %s (%s)", dir.c_str(), host_path(data).c_str(), exists ? "exists" : "new");
    if (A32(3)) call_guest(A32(3), {res, get, set});
    int32_t r = (int32_t)r32(res);
    if (r < 0) log("game data callback answered %d", r);
    return CELL_OK;
}

// ================================================================ cellPad / keyboard / mouse
std::atomic<uint32_t> g_pad_buttons{0};      // digital1 << 8 | digital2 (PS3 layout)
std::atomic<uint32_t> g_pad_sticks{0x80808080};   // RX RY LX LY
HLE(cellPadGetInfo2) {
    uint32_t p = A32(0);
    memset(mem(p), 0, 0x7C);   // CellPadInfo2: 3 words and 4 lists of 7 (a byte more is the caller's own stack)
    w32(p, 7); w32(p + 4, 1);
    w32(p + 12, 1);          // port 0 connected
    w32(p + 12 + 28, 2);     // port setting: press mode off, sensor off
    w32(p + 12 + 56, 1 | 4); // capability: PS3 conformity, hp analog stick
    return CELL_OK;
}
HLE(cellPadGetData) {   // (port, data*{s32 len, u16 button[64]})
    uint32_t p = A32(1);
    if (A32(0) != 0) { w32(p, 0); return CELL_OK; }
    w32(p, 24);
    uint32_t b = g_pad_buttons.load(), s = g_pad_sticks.load();
    w16(p + 4, 0); w16(p + 6, 0x70);   // reserved, len/status
    w16(p + 8, (b >> 8) & 0xFF);
    w16(p + 10, b & 0xFF);
    w16(p + 12, (s >> 24) & 0xFF); w16(p + 14, (s >> 16) & 0xFF); w16(p + 16, (s >> 8) & 0xFF); w16(p + 18, s & 0xFF);
    for (int i = 0; i < 12; ++i) w16(p + 20 + 2 * i, 0);
    return CELL_OK;
}
HLE(cellKbGetInfo) { memset(mem(A32(0)), 0, 0x30); w32(A32(0), 7); return CELL_OK; }
HLE(cellMouseGetInfo) { memset(mem(A32(0)), 0, 0x30); w32(A32(0), 2); return CELL_OK; }
HLE(cellKbRead) { memset(mem(A32(1)), 0, 16); return CELL_OK; }
HLE(cellMouseGetDataList) { memset(mem(A32(1)), 0, 16); return CELL_OK; }

// ================================================================ network (offline)
static uint32_t g_net_errno = 0;
HLE(_sys_net_errno_loc) { (void)c; if (!g_net_errno) g_net_errno = mem_alloc_hle(4); return g_net_errno; }
HLE(net_fail) { (void)c; if (!g_net_errno) g_net_errno = mem_alloc_hle(4); w32(g_net_errno, 50); return (uint64_t)(int64_t)-1; }   // ENETDOWN
HLE(cellNetCtlGetState) { w32(A32(0), 0); return CELL_OK; }   // not connected
HLE(cellNetCtlGetInfo) { (void)c; return 0x80130106; }       // CELL_NET_CTL_ERROR_NOT_CONNECTED
HLE(inet_addr) { (void)c; return 0xFFFFFFFF; }

// ================================================================ NP / trophies
HLE(sceNpTrophyCreateContext) { w32(A32(0), 1); return CELL_OK; }
HLE(sceNpTrophyCreateHandle) { w32(A32(0), 1); return CELL_OK; }
HLE(sceNpTrophyRegisterContext) {   // (ctx, handle, statusCb, arg, options): report "installed"
    if (A32(2)) call_guest(A32(2), {A(0), 6 /* SCE_NP_TROPHY_STATUS_PROCESSING_COMPLETE */, 0, 0, A(3)});
    return CELL_OK;
}
HLE(sceNpTrophyUnlockTrophy) {
    log("trophy unlocked: %d", (int)A(2));
    if (A32(3)) w32(A32(3), 0xFFFFFFFF);
    return CELL_OK;
}
HLE(sceNpTrophyGetTrophyUnlockState) { memset(mem(A32(2)), 0, 16); if (A32(3)) w32(A32(3), 0); return CELL_OK; }

// ================================================================ cellSpurs (placeholder until the SPU side exists)
static uint32_t g_spurs_next = 1;
HLE(spurs_write_id1) { w32(A32(1), g_spurs_next++); return CELL_OK; }   // (spurs, *id, ...)
HLE(cellSpursCreateTask) { w32(A32(1), g_spurs_next++); log("SPURS task %08X (elf %08X)", A32(1), A32(2)); return CELL_OK; }
HLE(cellSpursGetInfo) { memset(mem(A32(1)), 0, 0x280); return CELL_OK; }
HLE(cellSpursEventFlagWait) { log("cellSpursEventFlagWait(%08X): SPU side not written yet", A32(0)); return CELL_OK; }

void hle_init() {
#define R(n) hle_register(#n, n)
    R(sys_initialize_tls); R(sys_lwmutex_create); R(sys_lwmutex_destroy); R(sys_lwmutex_lock); R(sys_lwmutex_trylock);
    R(sys_lwmutex_unlock); R(sys_lwcond_create); R(sys_lwcond_destroy); R(sys_lwcond_wait); R(sys_lwcond_signal);
    R(sys_lwcond_signal_all); R(sys_ppu_thread_create); R(sys_ppu_thread_get_id); R(sys_ppu_thread_exit);
    R(sys_time_get_system_time); R(sys_process_is_stack); R(sys_process_exit); R(sys_spu_image_import);
    hle_register("sys_prx_register_library", hle_ok);
    hle_register("_sys_process_atexitspawn", hle_ok);
    hle_register("_sys_process_at_Exitspawn", hle_ok);
    hle_register("sys_prx_exitspawn_with_level", hle_ok);
    hle_register("sys_spu_image_close", hle_ok);
    for (const char* n : {"cellSysmoduleInitialize", "cellSysmoduleLoadModule", "cellSysmoduleUnloadModule"}) hle_register(n, hle_ok);

    R(cellFsOpen); R(cellFsRead); R(cellFsWrite); R(cellFsClose); R(cellFsLseek); R(cellFsStat); R(cellFsFstat);
    R(cellFsOpendir); R(cellFsReaddir); R(cellFsMkdir); R(cellFsRmdir); R(cellFsUnlink); R(cellFsRename); R(cellFsFsync);
    hle_register("cellFsClosedir", cellFsClose);
    hle_register("cellFsUtime", hle_ok);

    R(cellSysutilRegisterCallback); R(cellSysutilUnregisterCallback); R(cellSysutilCheckCallback);
    R(cellSysutilGetSystemParamInt); R(cellSysutilGetSystemParamString); R(cellVideoOutGetState); R(cellVideoOutGetResolution);
    R(cellVideoOutGetResolutionAvailability); R(cellVideoOutGetNumberOfDevice); R(cellVideoOutGetDeviceInfo);
    R(cellAudioOutGetState); R(cellAudioOutGetSoundAvailability); R(cellAudioOutGetNumberOfDevice); R(cellAudioOutGetDeviceInfo);
    R(cellMsgDialogOpen2); R(cellDiscGameGetBootDiscInfo); R(cellGameDataCheckCreate2);
    for (const char* n : {"cellVideoOutConfigure", "cellAudioOutConfigure", "cellMsgDialogClose", "cellMsgDialogAbort",
                          "cellDiscGameRegisterDiscChangeCallback", "cellDiscGameUnregisterDiscChangeCallback", "cellGameDataGetSizeKB"})
        hle_register(n, hle_ok);
    savedata_register();

    R(cellPadGetInfo2); R(cellPadGetData); R(cellKbGetInfo); R(cellMouseGetInfo); R(cellKbRead); R(cellMouseGetDataList);
    for (const char* n : {"cellPadInit", "cellPadEnd", "cellPadSetPortSetting", "cellPadSetActDirect", "cellKbInit", "cellKbEnd",
                          "cellKbClearBuf", "cellKbSetLEDStatus", "cellKbSetCodeType", "cellKbSetReadMode", "cellMouseInit",
                          "cellMouseEnd", "cellMouseClearBuf"})
        hle_register(n, hle_ok);

    R(_sys_net_errno_loc); R(cellNetCtlGetState); R(cellNetCtlGetInfo); R(inet_addr);
    for (const char* n : {"sys_net_initialize_network_ex", "sys_net_finalize_network", "cellNetCtlInit", "cellNetCtlTerm",
                          "sys_net_show_ifconfig", "sys_net_close_dump", "sys_net_read_dump", "socketclose", "shutdown"})
        hle_register(n, hle_ok);
    for (const char* n : {"socket", "connect", "bind", "listen", "accept", "send", "recv", "sendto", "recvfrom", "socketselect",
                          "getsockopt", "setsockopt", "sys_net_open_dump"})
        hle_register(n, net_fail);

    R(sceNpTrophyCreateContext); R(sceNpTrophyCreateHandle); R(sceNpTrophyRegisterContext); R(sceNpTrophyUnlockTrophy);
    R(sceNpTrophyGetTrophyUnlockState);
    for (const char* n : {"sceNpTrophyInit", "sceNpTrophyTerm", "sceNpTrophyDestroyContext", "sceNpTrophyDestroyHandle", "sceNpInit",
                          "sceNpTerm", "sceNpDrmIsAvailable"})
        hle_register(n, hle_ok);

    for (const char* n : {"cellSpursAddWorkloadWithAttribute", "cellSpursCreateTasksetWithAttribute"}) hle_register(n, spurs_write_id1);
    R(cellSpursCreateTask); R(cellSpursGetInfo); R(cellSpursEventFlagWait);
    for (const char* n : {"_cellSpursAttributeInitialize", "cellSpursInitializeWithAttribute", "_cellSpursWorkloadAttributeInitialize",
                          "cellSpursWorkloadAttributeSetName", "_cellSpursTasksetAttributeInitialize", "cellSpursTasksetAttributeSetName",
                          "cellSpursSetPriorities", "cellSpursReadyCountStore", "cellSpursRequestIdleSpu", "cellSpursSetExceptionEventHandler",
                          "cellSpursAttachLv2EventQueue", "cellSpursDetachLv2EventQueue", "_cellSpursEventFlagInitialize",
                          "cellSpursEventFlagAttachLv2EventQueue", "cellSpursEventFlagDetachLv2EventQueue", "cellSpursEventFlagClear",
                          "_cellSpursLFQueueInitialize", "cellSpursLFQueueAttachLv2EventQueue", "cellSpursLFQueueDetachLv2EventQueue",
                          "cellSpursShutdownWorkload", "cellSpursWaitForWorkloadShutdown", "cellSpursRemoveWorkload",
                          "cellSpursShutdownTaskset", "cellSpursJoinTaskset", "cellSpursFinalize", "cellSpursGetWorkloadInfo"})
        hle_register(n, hle_ok);
#undef R
    gcm_register();
    audio_register();
    spurs_register();
}

}  // namespace ps3
