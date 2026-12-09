// PocketKiln runtime - KERNEL32 replacement.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwctype>
#include <ctime>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace krt {

void bind_main_thread(KCpu* c);

// ------------------------------------------------------------------ paths
static std::string g_cwd_win = "C:\\Game";   // current directory (Windows form)
static std::mutex g_fs_mu;

static std::string to_lower(std::string s) {
    for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}

// Normalise a Windows path to a game-relative path with '/' separators (no leading slash).
static std::string win_rel(const std::string& in) {
    std::string p = in;
    for (auto& ch : p) if (ch == '/') ch = '\\';
    std::string full;
    if (p.size() >= 2 && p[1] == ':') full = p;
    else if (!p.empty() && p[0] == '\\') full = "C:" + p;
    else full = g_cwd_win + "\\" + p;
    // split and resolve . and ..
    std::vector<std::string> parts;
    size_t i = 2;
    while (i <= full.size()) {
        size_t j = full.find('\\', i);
        if (j == std::string::npos) j = full.size();
        std::string seg = full.substr(i, j - i);
        if (seg == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!seg.empty() && seg != ".") parts.push_back(seg);
        i = j + 1;
    }
    // drop the virtual game root "Game"
    if (!parts.empty() && to_lower(parts[0]) == "game") parts.erase(parts.begin());
    std::string r;
    for (auto& s : parts) { if (!r.empty()) r += "/"; r += s; }
    return r;
}

// Case-insensitive resolution of a relative path under root. Returns "" if missing.
static std::string resolve_ci(const std::string& root, const std::string& rel, bool allow_missing_last) {
    std::string cur = root;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        std::string seg = rel.substr(i, j - i);
        bool last = j == rel.size();
        if (seg.empty()) { i = j + 1; continue; }
        std::string cand = cur + "/" + seg;
        struct stat stt;
        if (stat(cand.c_str(), &stt) == 0) { cur = cand; i = j + 1; continue; }
        std::string found;
        if (DIR* d = opendir(cur.c_str())) {
            std::string ls = to_lower(seg);
            while (dirent* e = readdir(d)) {
                if (to_lower(e->d_name) == ls) { found = e->d_name; break; }
            }
            closedir(d);
        }
        if (found.empty()) {
            if (last && allow_missing_last) return cand;
            return "";
        }
        cur += "/" + found;
        i = j + 1;
    }
    return cur;
}

std::string host_path(const std::string& winpath, bool for_create) {
    std::lock_guard<std::mutex> lk(g_fs_mu);
    std::string rel = win_rel(winpath);
    // saves / anything written lives in save_dir and shadows the game dir
    std::string s = resolve_ci(g_proc.save_dir, rel, false);
    if (!s.empty()) return s;
    if (for_create) {
        // create parent directories in the save dir
        std::string full = g_proc.save_dir;
        size_t i = 0;
        while (true) {
            size_t j = rel.find('/', i);
            if (j == std::string::npos) break;
            full += "/" + rel.substr(i, j - i);
            mkdir(full.c_str(), 0755);
            i = j + 1;
        }
        return g_proc.save_dir + "/" + rel;
    }
    std::string g = resolve_ci(g_proc.game_dir, rel, false);
    return g;
}

// ------------------------------------------------------------------ handles: files
struct FileObj : KObject {
    int fd = -1;
    int std_kind = 0; // 1 in, 2 out, 3 err
    std::string path;
    ~FileObj() override { if (fd >= 0 && !std_kind) ::close(fd); }
};

struct EventObj : KObject {
    std::mutex mu;
    std::condition_variable cv;
    bool manual = false, state = false;
    bool wait(uint32_t ms) override {
        std::unique_lock<std::mutex> lk(mu);
        auto pred = [&] { return state; };
        bool ok;
        if (ms == 0xFFFFFFFFu) { cv.wait(lk, pred); ok = true; }
        else ok = cv.wait_for(lk, std::chrono::milliseconds(ms), pred);
        if (ok && !manual) state = false;
        return ok;
    }
    void set() { { std::lock_guard<std::mutex> lk(mu); state = true; } if (manual) cv.notify_all(); else cv.notify_one(); }
    void reset() { std::lock_guard<std::mutex> lk(mu); state = false; }
};

struct MutexObj : KObject {
    std::recursive_timed_mutex mu;
    bool wait(uint32_t ms) override {
        if (ms == 0xFFFFFFFFu) { mu.lock(); return true; }
        return mu.try_lock_for(std::chrono::milliseconds(ms));
    }
};

struct FindObj : KObject {
    std::vector<std::string> names;
    std::vector<bool> dirs;
    std::vector<uint64_t> sizes;
    size_t pos = 0;
};

static uint32_t g_std[3];

#define A(n) arg(c, n)

// ------------------------------------------------------------------ heap
static void HeapCreate(KCpu* c) { ret(c, 3, 0x00500000); }
static void HeapDestroy(KCpu* c) { ret(c, 1, 1); }
static void GetProcessHeap(KCpu* c) { ret(c, 0, 0x00500000); }
static void HeapSetInformation(KCpu* c) { ret(c, 4, 1); }
static void HeapAlloc(KCpu* c) {
    uint32_t flags = A(1), size = A(2);
    uint32_t p = galloc(size, (flags & 8) != 0);
    if (!p) log("HeapAlloc(%u bytes) failed (caller %08X)", size, rd32(c->esp));
    ret(c, 3, p);
}
static void HeapFree(KCpu* c) { gfree(A(2)); ret(c, 3, 1); }
static void HeapSize(KCpu* c) { uint32_t s = gsize(A(2)); ret(c, 3, s ? s : 0xFFFFFFFFu); }
static void HeapReAlloc(KCpu* c) {
    uint32_t flags = A(1), p = A(2), size = A(3);
    uint32_t old = gsize(p);
    uint32_t n = grealloc(p, size);
    if (n && (flags & 8) && size > old) memset(KMEM + n + old, 0, size - old);
    ret(c, 4, n);
}

// ------------------------------------------------------------------ files
// The Steam version fills the space beside its 4:3 picture with system\BackGround\Border.dds (a purple
// pattern). Hand it a black copy instead: same DDS header, all-zero DXT1 blocks (black, opaque),
// made once in the save folder. Only that file is affected; the game's own copy is left alone.
static std::string black_border(const std::string& name, const std::string& hp, bool write) {
    std::string low;
    for (char ch : name) low += (char)tolower((unsigned char)(ch == '/' ? '\\' : ch));
    static const std::string want = "background\\border.dds";
    if (write || low.size() < want.size() || low.compare(low.size() - want.size(), want.size(), want) != 0) return hp;
    std::string out = g_proc.save_dir + "/kiln_black_border.dds";
    struct stat st;
    if (stat(out.c_str(), &st) == 0) return out;
    int in = ::open(hp.c_str(), O_RDONLY);
    if (in < 0) return hp;
    std::vector<uint8_t> data;
    uint8_t buf[65536];
    ssize_t n;
    while ((n = ::read(in, buf, sizeof buf)) > 0) data.insert(data.end(), buf, buf + n);
    ::close(in);
    if (data.size() < 128 || memcmp(data.data(), "DDS ", 4) != 0 || memcmp(data.data() + 84, "DXT1", 4) != 0) return hp;
    std::fill(data.begin() + 128, data.end(), 0);
    std::string tmp = out + ".tmp";
    int o = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (o < 0) return hp;
    bool ok = ::write(o, data.data(), data.size()) == (ssize_t)data.size();
    ::close(o);
    if (!ok || rename(tmp.c_str(), out.c_str()) != 0) return hp;
    log("border: using a black %s", out.c_str());
    return out;
}

static uint32_t open_file(const std::string& name, uint32_t access, uint32_t disp) {
    // disp: 1 CREATE_NEW 2 CREATE_ALWAYS 3 OPEN_EXISTING 4 OPEN_ALWAYS 5 TRUNCATE_EXISTING
    bool write = (access & 0x40000000u) || (access & 0x10000000u);
    bool create = disp == 1 || disp == 2 || disp == 4;
    std::string hp = host_path(name, write || create);
    if (hp.empty()) { set_last_error(2); return 0xFFFFFFFFu; }
    hp = black_border(name, hp, write || create);
    if (write && hp.rfind(g_proc.save_dir, 0) != 0) {
        // copy-on-write from the game dir into the save dir
        std::string dst = host_path(name, true);
        if (disp != 2 && disp != 5) {
            int in = ::open(hp.c_str(), O_RDONLY);
            int out = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            char buf[65536];
            ssize_t n;
            while (in >= 0 && out >= 0 && (n = ::read(in, buf, sizeof buf)) > 0) (void)!::write(out, buf, n);
            if (in >= 0) ::close(in);
            if (out >= 0) ::close(out);
        }
        hp = dst;
    }
    int flags = write ? ((access & 0x80000000u) ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (create) flags |= O_CREAT;
    if (disp == 1) flags |= O_EXCL;
    if (disp == 2 || disp == 5) flags |= O_TRUNC;
    struct stat st;
    if (stat(hp.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) { set_last_error(5); return 0xFFFFFFFFu; }
    int fd = ::open(hp.c_str(), flags, 0644);
    if (fd < 0) { set_last_error(errno == ENOENT ? 2 : 5); return 0xFFFFFFFFu; }
    FileObj* f = new FileObj();
    f->fd = fd;
    f->path = hp;
    set_last_error((disp == 2 || disp == 4) && st.st_size ? 183 : 0);
    return handle_new(f);
}
static uint32_t g_dbg_movie_handle = 0;  // KILN_MOVIELOG: the last .sfd opened
static void CreateFileA(KCpu* c) {
    std::string n = gstr(A(0));
    uint32_t h = open_file(n, A(1), A(4));
    if (n.find(".sfd") != std::string::npos || n.find(".SFD") != std::string::npos) g_dbg_movie_handle = h;
    static const bool file_log = kiln_switch("KILN_FILELOG") != nullptr;
    // KILN_TRACE_AFTER=<text>: start import tracing once a file whose name contains <text> is opened
    static const char* trace_after = kiln_switch("KILN_TRACE_AFTER");
    if (trace_after && n.find(trace_after) != std::string::npos) g_trace_imports = 1;
    if (g_trace_imports || file_log || h == 0xFFFFFFFFu) log("CreateFileA(\"%s\") -> %X", n.c_str(), h);
    ret(c, 7, h);
}
static void CreateFileW(KCpu* c) {
    std::string n = gwstr_utf8(A(0));
    uint32_t h = open_file(n, A(1), A(4));
    if (g_trace_imports || h == 0xFFFFFFFFu) log("CreateFileW(\"%s\") -> %X", n.c_str(), h);
    ret(c, 7, h);
}
static FileObj* fobj(uint32_t h) { return dynamic_cast<FileObj*>(handle_get(h)); }
static void ReadFile(KCpu* c) {
    FileObj* f = fobj(A(0));
    uint32_t buf = A(1), n = A(2), pread_ = A(3);
    if (!f) { ret(c, 5, 0); return; }
    ssize_t r = f->std_kind ? 0 : ::read(f->fd, KMEM + buf, n);
    if (r < 0) r = 0;
    if (kiln_switch("KILN_MOVIELOG") && A(0) == g_dbg_movie_handle) {
        static int k = 0;
        if (k++ < 40) log("ReadFile h=%X n=%u -> %d (pos now %lld) ovl=%08X thread %u", A(0), n, (int)r, (long long)lseek(f->fd, 0, SEEK_CUR), A(4), cpu_current()->thread_id);
    }
    if (pread_) wr32(pread_, (uint32_t)r);
    ret(c, 5, 1);
}
static void WriteFile(KCpu* c) {
    FileObj* f = fobj(A(0));
    uint32_t buf = A(1), n = A(2), pw = A(3);
    if (!f) { ret(c, 5, 0); return; }
    ssize_t r;
    if (f->std_kind) { log("stdout: %.*s", (int)n, (const char*)(KMEM + buf)); r = n; }
    else r = ::write(f->fd, KMEM + buf, n);
    if (pw) wr32(pw, r < 0 ? 0 : (uint32_t)r);
    ret(c, 5, r >= 0);
}
static void SetFilePointer(KCpu* c) {
    FileObj* f = fobj(A(0));
    int64_t dist = (int32_t)A(1);
    uint32_t phigh = A(2), method = A(3);
    if (phigh) dist = (int64_t)(((uint64_t)rd32(phigh) << 32) | A(1));
    if (!f || f->std_kind) { ret(c, 4, 0xFFFFFFFFu); return; }
    off_t r = lseek(f->fd, dist, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    if (phigh) wr32(phigh, (uint32_t)((uint64_t)r >> 32));
    ret(c, 4, (uint32_t)r);
}
static void GetFileSize(KCpu* c) {
    FileObj* f = fobj(A(0));
    struct stat st{};
    if (f && !f->std_kind) fstat(f->fd, &st);
    if (A(1)) wr32(A(1), (uint32_t)((uint64_t)st.st_size >> 32));
    ret(c, 2, (uint32_t)st.st_size);
}
static void GetFileType(KCpu* c) { FileObj* f = fobj(A(0)); ret(c, 1, f ? (f->std_kind ? 2 : 1) : 0); }
static void FlushFileBuffers(KCpu* c) { ret(c, 1, 1); }
static void SetEndOfFile(KCpu* c) {
    FileObj* f = fobj(A(0));
    if (f && !f->std_kind) { off_t p = lseek(f->fd, 0, SEEK_CUR); (void)!ftruncate(f->fd, p); }
    ret(c, 1, 1);
}
static void SetFileTime(KCpu* c) { ret(c, 4, 1); }
static void CloseHandle(KCpu* c) { handle_close(A(0)); ret(c, 1, 1); }
static void DeleteFileA(KCpu* c) {
    std::string hp = host_path(gstr(A(0)));
    bool ok = !hp.empty() && hp.rfind(g_proc.save_dir, 0) == 0 && ::unlink(hp.c_str()) == 0;
    ret(c, 1, ok);
}
static void MoveFileA(KCpu* c) {
    std::string a = host_path(gstr(A(0))), b = host_path(gstr(A(1)), true);
    ret(c, 2, !a.empty() && ::rename(a.c_str(), b.c_str()) == 0);
}
static void CreateDirectoryA(KCpu* c) {
    std::string rel = win_rel(gstr(A(0)));
    std::string full = g_proc.save_dir;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        full += "/" + rel.substr(i, j - i);
        mkdir(full.c_str(), 0755);
        i = j + 1;
    }
    ret(c, 2, 1);
}
static void GetFileAttributesA(KCpu* c) {
    std::string n = gstr(A(0));
    std::string hp = host_path(n);
    struct stat st;
    if (hp.empty() || stat(hp.c_str(), &st) != 0) { set_last_error(2); ret(c, 1, 0xFFFFFFFFu); return; }
    ret(c, 1, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
}
static void fill_find(uint32_t fd, FindObj* f) {
    memset(KMEM + fd, 0, 320);
    wr32(fd, f->dirs[f->pos] ? 0x10 : 0x80);
    wr32(fd + 28, (uint32_t)(f->sizes[f->pos] >> 32));
    wr32(fd + 32, (uint32_t)f->sizes[f->pos]);
    std::string n = f->names[f->pos].substr(0, 259);
    gputs(fd + 44, n);
}
static bool wild_match(const char* p, const char* s) {
    if (!*p) return !*s;
    if (*p == '*') return wild_match(p + 1, s) || (*s && wild_match(p, s + 1));
    if (*p == '?') return *s && wild_match(p + 1, s + 1);
    return tolower((unsigned char)*p) == tolower((unsigned char)*s) && wild_match(p + 1, s + 1);
}
static void FindFirstFileA(KCpu* c) {
    std::string pat = gstr(A(0));
    for (auto& ch : pat) if (ch == '/') ch = '\\';
    size_t slash = pat.rfind('\\');
    std::string dir = slash == std::string::npos ? "." : pat.substr(0, slash);
    std::string mask = slash == std::string::npos ? pat : pat.substr(slash + 1);
    FindObj* f = new FindObj();
    std::map<std::string, std::pair<bool, uint64_t>> seen;
    for (const std::string& root : {g_proc.game_dir, g_proc.save_dir}) {
        std::lock_guard<std::mutex> lk(g_fs_mu);
        std::string hd = resolve_ci(root, win_rel(dir), false);
        if (hd.empty()) continue;
        if (DIR* d = opendir(hd.c_str())) {
            while (dirent* e = readdir(d)) {
                if (!wild_match(mask.c_str(), e->d_name)) continue;
                struct stat st{};
                stat((hd + "/" + e->d_name).c_str(), &st);
                seen[e->d_name] = {S_ISDIR(st.st_mode), (uint64_t)st.st_size};
            }
            closedir(d);
        }
    }
    for (auto& [n, v] : seen) { f->names.push_back(n); f->dirs.push_back(v.first); f->sizes.push_back(v.second); }
    if (f->names.empty()) { delete f; set_last_error(2); ret(c, 2, 0xFFFFFFFFu); return; }
    fill_find(A(1), f);
    ret(c, 2, handle_new(f));
}
static void FindNextFileA(KCpu* c) {
    FindObj* f = dynamic_cast<FindObj*>(handle_get(A(0)));
    if (!f || ++f->pos >= f->names.size()) { set_last_error(18); ret(c, 2, 0); return; }
    fill_find(A(1), f);
    ret(c, 2, 1);
}
static void FindClose(KCpu* c) { handle_close(A(0)); ret(c, 1, 1); }
static void GetFullPathNameA(KCpu* c) {
    std::string rel = win_rel(gstr(A(0)));
    std::string full = "C:\\Game";
    if (!rel.empty()) { full += "\\"; for (char ch : rel) full += ch == '/' ? '\\' : ch; }
    uint32_t n = A(1), buf = A(2), part = A(3);
    if (full.size() + 1 > n) { ret(c, 4, (uint32_t)full.size() + 1); return; }
    gputs(buf, full);
    if (part) wr32(part, buf + (uint32_t)full.rfind('\\') + 1);
    ret(c, 4, (uint32_t)full.size());
}
static void GetCurrentDirectoryA(KCpu* c) {
    uint32_t n = A(0), buf = A(1);
    if (g_cwd_win.size() + 1 > n) { ret(c, 2, (uint32_t)g_cwd_win.size() + 1); return; }
    gputs(buf, g_cwd_win);
    ret(c, 2, (uint32_t)g_cwd_win.size());
}
static void SetCurrentDirectoryA(KCpu* c) {
    std::string rel = win_rel(gstr(A(0)));
    std::string full = "C:\\Game";
    if (!rel.empty()) { full += "\\"; for (char ch : rel) full += ch == '/' ? '\\' : ch; }
    g_cwd_win = full;
    ret(c, 1, 1);
}
static void GetModuleFileNameA(KCpu* c) {
    std::string p = "C:\\Game\\" + g_proc.exe_name;
    uint32_t buf = A(1), n = A(2);
    std::string s = p.substr(0, n ? n - 1 : 0);
    gputs(buf, s);
    ret(c, 3, (uint32_t)s.size());
}
static void GetModuleFileNameW(KCpu* c) {
    std::string p = "C:\\Game\\" + g_proc.exe_name;
    uint32_t buf = A(1), n = A(2);
    std::u16string w(p.begin(), p.end());
    if (n) w = w.substr(0, n - 1);
    gputws(buf, w);
    ret(c, 3, (uint32_t)w.size());
}

// ------------------------------------------------------------------ console / std
static void GetStdHandle(KCpu* c) {
    int32_t which = (int32_t)A(0);
    int k = which == -10 ? 0 : which == -11 ? 1 : 2;
    ret(c, 1, g_std[k]);
}
static void SetStdHandle(KCpu* c) { ret(c, 2, 1); }
static void WriteConsoleW(KCpu* c) {
    log("console: %s", gwstr_utf8(A(1), A(2)).c_str());
    if (A(3)) wr32(A(3), A(2));
    ret(c, 5, 1);
}
static void GetConsoleMode(KCpu* c) { ret(c, 2, 0); }
static void GetConsoleCP(KCpu* c) { ret(c, 0, 437); }

// ------------------------------------------------------------------ sync
static std::mutex g_cs_mu;
static std::unordered_map<uint32_t, std::recursive_mutex*> g_cs;
static std::recursive_mutex* cs_get(uint32_t a) {
    // per-thread direct-mapped cache in front of the shared table (mutexes are never freed)
    static thread_local uint32_t t_addr[64];
    static thread_local std::recursive_mutex* t_mu[64];
    uint32_t slot = (a >> 3) & 63;
    if (t_addr[slot] == a && t_mu[slot]) return t_mu[slot];
    std::lock_guard<std::mutex> lk(g_cs_mu);
    auto& m = g_cs[a];
    if (!m) m = new std::recursive_mutex();
    t_addr[slot] = a;
    t_mu[slot] = m;
    return m;
}
static void InitializeCriticalSection(KCpu* c) { memset(KMEM + A(0), 0, 24); cs_get(A(0)); ret(c, 1, 0); }
static void InitializeCriticalSectionAndSpinCount(KCpu* c) { memset(KMEM + A(0), 0, 24); cs_get(A(0)); ret(c, 2, 1); }
static void EnterCriticalSection(KCpu* c) { cs_get(A(0))->lock(); ret(c, 1, 0); }
static void LeaveCriticalSection(KCpu* c) { cs_get(A(0))->unlock(); ret(c, 1, 0); }
static void DeleteCriticalSection(KCpu* c) { ret(c, 1, 0); }
static void InterlockedIncrement(KCpu* c) { ret(c, 1, __atomic_add_fetch((uint32_t*)(KMEM + A(0)), 1u, __ATOMIC_SEQ_CST)); }
static void InterlockedDecrement(KCpu* c) { ret(c, 1, __atomic_sub_fetch((uint32_t*)(KMEM + A(0)), 1u, __ATOMIC_SEQ_CST)); }
static void InterlockedExchange(KCpu* c) { ret(c, 2, __atomic_exchange_n((uint32_t*)(KMEM + A(0)), A(1), __ATOMIC_SEQ_CST)); }
static void CreateEventA(KCpu* c) {
    EventObj* e = new EventObj();
    e->manual = A(1) != 0;
    e->state = A(2) != 0;
    ret(c, 4, handle_new(e));
}
static void SetEvent(KCpu* c) { if (auto* e = dynamic_cast<EventObj*>(handle_get(A(0)))) e->set(); ret(c, 1, 1); }
static void ResetEvent(KCpu* c) { if (auto* e = dynamic_cast<EventObj*>(handle_get(A(0)))) e->reset(); ret(c, 1, 1); }
static void CreateMutexA(KCpu* c) {
    MutexObj* m = new MutexObj();
    if (A(1)) m->mu.lock();
    ret(c, 3, handle_new(m));
}
static void WaitForSingleObject(KCpu* c) {
    KObject* o = handle_get(A(0));
    if (!o) { ret(c, 2, 0xFFFFFFFFu); return; }
    ret(c, 2, o->wait(A(1)) ? 0 : 0x102);
}

// ------------------------------------------------------------------ threads
static void CreateThread(KCpu* c) {
    uint32_t tid = 0;
    uint32_t h = create_thread(A(2), A(3), (A(4) & 4) != 0, &tid);
    if (A(5)) wr32(A(5), tid);
    ret(c, 6, h);
}
static void ResumeThread(KCpu* c) { ret(c, 1, resume_thread(A(0))); }
static void GetCurrentThreadId(KCpu* c) { KCpu* t = cpu_current(); ret(c, 0, t ? t->thread_id : 1); }
static void GetThreadPriority(KCpu* c) { ret(c, 1, 0); }
static void SetThreadPriority(KCpu* c) { ret(c, 2, 1); }
static void SetThreadAffinityMask(KCpu* c) { ret(c, 2, 1); }
static void SetThreadIdealProcessor(KCpu* c) { ret(c, 2, 0); }
static void GetProcessAffinityMask(KCpu* c) { if (A(1)) wr32(A(1), 1); if (A(2)) wr32(A(2), 1); ret(c, 3, 1); }
static void Sleep(KCpu* c) {
    uint32_t ms = A(0);
    if (ms == 0) sched_yield(); else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    ret(c, 1, 0);
}
static void SetThreadExecutionState(KCpu* c) { ret(c, 1, 0x80000000u); }

// TLS: per-thread array at TEB+0x2C (64 slots)
static std::atomic<uint32_t> g_tls_next{0};
static void TlsAlloc(KCpu* c) { uint32_t s = g_tls_next.fetch_add(1); ret(c, 0, s < 64 ? s : 0xFFFFFFFFu); }
static void TlsFree(KCpu* c) { ret(c, 1, 1); }
static uint32_t tls_slot(uint32_t i) { return rd32(cpu_current()->fs_base + 0x2C) + 4 * i; }
static void TlsGetValue(KCpu* c) { uint32_t i = A(0); set_last_error(0); ret(c, 1, i < 64 ? rd32(tls_slot(i)) : 0); }
static void TlsSetValue(KCpu* c) { uint32_t i = A(0); if (i < 64) wr32(tls_slot(i), A(1)); ret(c, 2, i < 64); }

// ------------------------------------------------------------------ process / modules
static std::unordered_map<uint32_t, std::string> g_modules; // handle -> dll name
static uint32_t g_next_module = 0x10000000u;
static std::mutex g_mod_mu;
static uint32_t load_module(const std::string& n) {
    std::string l;
    for (char ch : n) l += (char)tolower((unsigned char)ch);
    size_t s = l.find_last_of("\\/");
    if (s != std::string::npos) l = l.substr(s + 1);
    if (l.size() < 4 || l.substr(l.size() - 4) != ".dll") l += ".dll";
    std::lock_guard<std::mutex> lk(g_mod_mu);
    for (auto& [h, m] : g_modules) if (m == l) return h;
    uint32_t h = g_next_module;
    g_next_module += 0x10000;
    g_modules[h] = l;
    log("LoadLibrary(%s) -> %08X", l.c_str(), h);
    return h;
}
static void LoadLibraryA(KCpu* c) { ret(c, 1, load_module(gstr(A(0)))); }
static void LoadLibraryW(KCpu* c) { ret(c, 1, load_module(gwstr_utf8(A(0)))); }
static void FreeLibrary(KCpu* c) { ret(c, 1, 1); }
static void GetModuleHandleW(KCpu* c) {
    if (!A(0)) { ret(c, 1, g_proc.image_base); return; }
    std::string n = gwstr_utf8(A(0));
    ret(c, 1, load_module(n));
}
static void GetProcAddress(KCpu* c) {
    uint32_t h = A(0), name = A(1);
    std::string dll;
    { std::lock_guard<std::mutex> lk(g_mod_mu); auto it = g_modules.find(h); if (it != g_modules.end()) dll = it->second; }
    if (h == g_proc.image_base) dll = "game.exe";
    std::string fn = name < 0x10000 ? "#" + std::to_string(name) : gstr(name);
    if (dll.empty()) { ret(c, 2, 0); return; }
    uint32_t t = resolve_import_optional(dll, fn);
    log("GetProcAddress(%s, %s) -> %08X", dll.c_str(), fn.c_str(), t);
    if (!t) set_last_error(127);
    ret(c, 2, t);
}
static void GetCurrentProcess(KCpu* c) { ret(c, 0, 0xFFFFFFFFu); }
static void GetCurrentProcessId(KCpu* c) { ret(c, 0, 1); }
static void ExitProcess(KCpu* c) { log("ExitProcess(%u)", A(0)); std::fflush(stderr); _exit((int)A(0)); }
static void TerminateProcess(KCpu* c) { log("TerminateProcess(%u)", A(1)); std::fflush(stderr); _exit((int)A(1)); }
static void GetCommandLineA(KCpu* c) { ret(c, 0, g_proc.cmdline_a); }
static void GetStartupInfoW(KCpu* c) { memset(KMEM + A(0), 0, 68); wr32(A(0), 68); ret(c, 1, 0); }
static void GetVersionExA(KCpu* c) {
    uint32_t p = A(0);
    wr32(p + 4, 6); wr32(p + 8, 1); wr32(p + 12, 7601); wr32(p + 16, 2);
    gputs(p + 20, "Service Pack 1");
    ret(c, 1, 1);
}
static void GetSystemInfo(KCpu* c) {
    uint32_t p = A(0);
    memset(KMEM + p, 0, 36);
    wr32(p + 4, 4096);                 // page size
    wr32(p + 8, 0x10000);              // min app address
    wr32(p + 12, 0x7FFEFFFF);          // max app address
    wr32(p + 16, 1);                   // active processor mask
    wr32(p + 20, 1);                   // number of processors
    wr32(p + 24, 586);                 // processor type
    wr32(p + 28, 0x10000);             // allocation granularity
    wr16(p + 32, 6);
    ret(c, 1, 0);
}
static void IsProcessorFeaturePresent(KCpu* c) { uint32_t f = A(0); ret(c, 1, f == 6 || f == 10 || f == 3); }
static void IsDebuggerPresent(KCpu* c) { ret(c, 0, 0); }
static void SetUnhandledExceptionFilter(KCpu* c) { ret(c, 1, 0); }
static void UnhandledExceptionFilter(KCpu* c) { ret(c, 1, 0); }
static void RaiseException(KCpu* c) {
    uint32_t code = A(0), nargs = A(2), args = A(3);
    if (code == 0xE06D7363u && nargs >= 3) {
        uint32_t obj = rd32(args + 4), ti = rd32(args + 8);
        std::string type = "?";
        if (ti) {
            uint32_t cta = rd32(ti + 12);
            if (cta && rd32(cta)) {
                uint32_t ct = rd32(cta + 4);
                uint32_t td = ct ? rd32(ct + 4) : 0;
                if (td) type = gstr(td + 8, 128);
            }
        }
        std::string what = obj && rd32(obj + 4) ? gstr(rd32(obj + 4), 256) : "";
        fatal("C++ exception thrown: type %s, message \"%s\" (object %08X)", type.c_str(), what.c_str(), obj);
    }
    fatal("RaiseException code=%08X flags=%X", code, A(1));
}
static void EncodePointer(KCpu* c) { ret(c, 1, A(0)); }
static void DecodePointer(KCpu* c) { ret(c, 1, A(0)); }
static void OutputDebugStringA(KCpu* c) { log("debug: %s", gstr(A(0)).c_str()); ret(c, 1, 0); }
static void OutputDebugStringW(KCpu* c) { log("debug: %s", gwstr_utf8(A(0)).c_str()); ret(c, 1, 0); }
static void GetLastError(KCpu* c) { ret(c, 0, get_last_error()); }
static void SetLastError(KCpu* c) { set_last_error(A(0)); ret(c, 1, 0); }
static void SetHandleCount(KCpu* c) { ret(c, 1, A(0)); }

// ------------------------------------------------------------------ environment / locale / text
static void GetEnvironmentStringsW(KCpu* c) {
    uint32_t p = galloc(64, true);
    std::u16string s = u"PROCESSOR_ARCHITECTURE=x86";
    gputws(p, s);
    wr16(p + 2 * (uint32_t)s.size() + 2, 0);
    ret(c, 0, p);
}
static void FreeEnvironmentStringsW(KCpu* c) { ret(c, 1, 1); }
static void SetEnvironmentVariableA(KCpu* c) { ret(c, 2, 1); }
static void GetACP(KCpu* c) { ret(c, 0, 1252); }
static void GetOEMCP(KCpu* c) { ret(c, 0, 437); }
static void GetCPInfo(KCpu* c) {
    uint32_t p = A(1);
    memset(KMEM + p, 0, 20);
    wr32(p, 1);
    wr8(p + 4, '?');
    ret(c, 2, 1);
}
static void IsValidCodePage(KCpu* c) { ret(c, 1, 1); }
static void GetUserDefaultLCID(KCpu* c) { ret(c, 0, 0x409); }
static void IsValidLocale(KCpu* c) { ret(c, 2, 1); }
static void EnumSystemLocalesA(KCpu* c) { ret(c, 2, 1); }
static void GetLocaleInfoW(KCpu* c) {
    uint32_t type = A(1) & 0xFFFF, buf = A(2), n = A(3);
    std::u16string v;
    switch (type) {
    case 0x1004: v = u"1252"; break;   // LOCALE_IDEFAULTANSICODEPAGE
    case 0x000B: v = u"437"; break;    // LOCALE_IDEFAULTCODEPAGE
    case 0x0059: v = u"en"; break;     // LOCALE_SISO639LANGNAME
    case 0x005A: v = u"US"; break;     // LOCALE_SISO3166CTRYNAME
    case 0x0001: v = u"0409"; break;
    default: v = u""; break;
    }
    if (!n) { ret(c, 4, (uint32_t)v.size() + 1); return; }
    gputws(buf, v.substr(0, n - 1));
    ret(c, 4, (uint32_t)v.size() + 1);
}
static void MultiByteToWideChar(KCpu* c) {
    uint32_t src = A(2), dst = A(4), dn = A(5);
    int32_t sn = (int32_t)A(3);
    std::string s = sn < 0 ? gstr(src) + std::string(1, '\0') : std::string((const char*)KMEM + src, (size_t)sn);
    uint32_t need = (uint32_t)s.size();
    if (!dn) { ret(c, 6, need); return; }
    uint32_t n = std::min(need, dn);
    for (uint32_t k = 0; k < n; ++k) wr16(dst + 2 * k, (uint8_t)s[k]);
    ret(c, 6, n);
}
static void WideCharToMultiByte(KCpu* c) {
    uint32_t src = A(2), dst = A(4), dn = A(5);
    int32_t sn = (int32_t)A(3);
    std::u16string w = sn < 0 ? gwstr(src) + std::u16string(1, u'\0') : std::u16string((const char16_t*)(KMEM + src), (size_t)sn);
    uint32_t need = (uint32_t)w.size();
    if (A(7)) wr32(A(7), 0);
    if (!dn) { ret(c, 8, need); return; }
    uint32_t n = std::min(need, dn);
    for (uint32_t k = 0; k < n; ++k) wr8(dst + k, w[k] < 256 ? (uint8_t)w[k] : '?');
    ret(c, 8, n);
}
static void CompareStringW(KCpu* c) {
    std::u16string a = (int32_t)A(3) < 0 ? gwstr(A(2)) : std::u16string((const char16_t*)(KMEM + A(2)), A(3));
    std::u16string b = (int32_t)A(5) < 0 ? gwstr(A(4)) : std::u16string((const char16_t*)(KMEM + A(4)), A(5));
    bool ic = A(1) & 1;
    if (ic) { for (auto& ch : a) ch = (char16_t)towlower(ch); for (auto& ch : b) ch = (char16_t)towlower(ch); }
    int r = a < b ? 1 : a == b ? 2 : 3;
    ret(c, 6, r);
}
static void GetStringTypeW(KCpu* c) {
    uint32_t type = A(0), src = A(1), out = A(3);
    int32_t n = (int32_t)A(2);
    std::u16string s = n < 0 ? gwstr(src) + std::u16string(1, u'\0') : std::u16string((const char16_t*)(KMEM + src), (size_t)n);
    for (size_t k = 0; k < s.size(); ++k) {
        uint16_t f = 0;
        unsigned ch = s[k];
        if (type == 1 && ch < 128) {
            if (isupper(ch)) f |= 0x001;
            if (islower(ch)) f |= 0x002;
            if (isdigit(ch)) f |= 0x004;
            if (isspace(ch)) f |= 0x008;
            if (ispunct(ch)) f |= 0x010;
            if (iscntrl(ch)) f |= 0x020;
            if (ch == ' ' || ch == '\t') f |= 0x040;
            if (isxdigit(ch)) f |= 0x080;
            if (isalpha(ch)) f |= 0x100;
        } else if (type == 1 && ch >= 0xC0 && ch < 0x100) {
            f = 0x100 | (ch < 0xDF ? 0x001 : 0x002);
        }
        wr16(out + 2 * (uint32_t)k, f);
    }
    ret(c, 4, 1);
}

// ------------------------------------------------------------------ time
static double g_t0 = now_seconds();
static void GetTickCount(KCpu* c) { ret(c, 0, (uint32_t)((now_seconds() - g_t0) * 1000.0) + 100000); }
static void QueryPerformanceCounter(KCpu* c) {
    uint64_t v = (uint64_t)((now_seconds() - g_t0) * 10000000.0);
    wr64(A(0), v);
    ret(c, 1, 1);
}
static void QueryPerformanceFrequency(KCpu* c) { wr64(A(0), 10000000ull); ret(c, 1, 1); }
static void GetSystemTimeAsFileTime(KCpu* c) {
    uint64_t ft = (uint64_t)time(nullptr) * 10000000ull + 116444736000000000ull;
    wr64(A(0), ft);
    ret(c, 1, 0);
}
static void GetTimeZoneInformation(KCpu* c) { memset(KMEM + A(0), 0, 172); ret(c, 1, 0); }
static void FileTimeToLocalFileTime(KCpu* c) { wr64(A(1), rd64(A(0))); ret(c, 2, 1); }
static void FileTimeToSystemTime(KCpu* c) {
    uint64_t ft = rd64(A(0));
    time_t t = (time_t)((ft - 116444736000000000ull) / 10000000ull);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    uint32_t p = A(1);
    wr16(p, (uint16_t)(tmv.tm_year + 1900)); wr16(p + 2, (uint16_t)(tmv.tm_mon + 1)); wr16(p + 4, (uint16_t)tmv.tm_wday);
    wr16(p + 6, (uint16_t)tmv.tm_mday); wr16(p + 8, (uint16_t)tmv.tm_hour); wr16(p + 10, (uint16_t)tmv.tm_min);
    wr16(p + 12, (uint16_t)tmv.tm_sec); wr16(p + 14, 0);
    ret(c, 2, 1);
}

static void GetLocaleInfoA(KCpu* c) {
    uint32_t type = A(1) & 0xFFFF, buf = A(2), n = A(3);
    std::string v = type == 0x1004 ? "1252" : type == 0x000B ? "437" : "";
    if (!n) { ret(c, 4, (uint32_t)v.size() + 1); return; }
    gputs(buf, v.substr(0, n - 1));
    ret(c, 4, (uint32_t)v.size() + 1);
}
static void LCMapStringW(KCpu* c) {
    uint32_t flags = A(1), src = A(2), dst = A(4), dn = A(5);
    int32_t sn = (int32_t)A(3);
    std::u16string w = sn < 0 ? gwstr(src) + std::u16string(1, u'\0') : std::u16string((const char16_t*)(KMEM + src), (size_t)sn);
    for (auto& ch : w) {
        if (flags & 0x100) ch = (char16_t)towlower(ch);
        if (flags & 0x200) ch = (char16_t)towupper(ch);
    }
    if (!dn) { ret(c, 6, (uint32_t)w.size()); return; }
    uint32_t n = std::min<uint32_t>((uint32_t)w.size(), dn);
    for (uint32_t k = 0; k < n; ++k) wr16(dst + 2 * k, w[k]);
    ret(c, 6, n);
}
static void SuspendThread(KCpu* c) { ret(c, 1, suspend_thread(A(0))); }
static void GetExitCodeThread(KCpu* c) { wr32(A(1), 0); ret(c, 2, 1); }
static void RtlUnwind(KCpu* c) { fatal("RtlUnwind (C++ exception unwinding) not supported"); }
static void ExitThread(KCpu* c) { log("ExitThread(%u)", A(0)); pthread_exit(nullptr); }
// fiber-local storage maps onto TLS
static void FlsAlloc(KCpu* c) { uint32_t s = g_tls_next.fetch_add(1); ret(c, 1, s < 64 ? s : 0xFFFFFFFFu); }
static void FlsGetValue(KCpu* c) { uint32_t i = A(0); ret(c, 1, i < 64 ? rd32(tls_slot(i)) : 0); }
static void FlsSetValue(KCpu* c) { uint32_t i = A(0); if (i < 64) wr32(tls_slot(i), A(1)); ret(c, 2, i < 64); }
static void FlsFree(KCpu* c) { ret(c, 1, 1); }

#undef A

void register_kernel32() {
    for (int k = 0; k < 3; ++k) {
        FileObj* f = new FileObj();
        f->std_kind = k + 1;
        g_std[k] = handle_new(f);
    }
#define R(n) reg_import("kernel32.dll", #n, n)
    R(HeapCreate); R(HeapDestroy); R(GetProcessHeap); R(HeapSetInformation); R(HeapAlloc); R(HeapFree); R(HeapSize); R(HeapReAlloc);
    R(CreateFileA); R(CreateFileW); R(ReadFile); R(WriteFile); R(SetFilePointer); R(GetFileSize); R(GetFileType);
    R(FlushFileBuffers); R(SetEndOfFile); R(SetFileTime); R(CloseHandle); R(DeleteFileA); R(MoveFileA); R(CreateDirectoryA);
    R(GetFileAttributesA); R(FindFirstFileA); R(FindNextFileA); R(FindClose); R(GetFullPathNameA); R(GetCurrentDirectoryA);
    R(SetCurrentDirectoryA); R(GetModuleFileNameA); R(GetModuleFileNameW);
    R(GetStdHandle); R(SetStdHandle); R(WriteConsoleW); R(GetConsoleMode); R(GetConsoleCP);
    R(InitializeCriticalSection); R(InitializeCriticalSectionAndSpinCount); R(EnterCriticalSection); R(LeaveCriticalSection);
    R(DeleteCriticalSection); R(InterlockedIncrement); R(InterlockedDecrement); R(InterlockedExchange);
    R(CreateEventA); R(SetEvent); R(ResetEvent); R(CreateMutexA); R(WaitForSingleObject);
    R(CreateThread); R(ResumeThread); R(GetCurrentThreadId); R(GetThreadPriority); R(SetThreadPriority);
    R(SetThreadAffinityMask); R(SetThreadIdealProcessor); R(GetProcessAffinityMask); R(Sleep); R(SetThreadExecutionState);
    R(TlsAlloc); R(TlsFree); R(TlsGetValue); R(TlsSetValue);
    R(LoadLibraryA); R(LoadLibraryW); R(FreeLibrary); R(GetModuleHandleW); R(GetProcAddress); R(GetCurrentProcess);
    R(GetCurrentProcessId); R(ExitProcess); R(TerminateProcess); R(GetCommandLineA); R(GetStartupInfoW); R(GetVersionExA);
    R(GetSystemInfo); R(IsProcessorFeaturePresent); R(IsDebuggerPresent); R(SetUnhandledExceptionFilter);
    R(UnhandledExceptionFilter); R(RaiseException); R(EncodePointer); R(DecodePointer); R(OutputDebugStringA);
    R(OutputDebugStringW); R(GetLastError); R(SetLastError); R(SetHandleCount);
    R(GetEnvironmentStringsW); R(FreeEnvironmentStringsW); R(SetEnvironmentVariableA); R(GetACP); R(GetOEMCP); R(GetCPInfo);
    R(IsValidCodePage); R(GetUserDefaultLCID); R(IsValidLocale); R(EnumSystemLocalesA); R(GetLocaleInfoW);
    R(MultiByteToWideChar); R(WideCharToMultiByte); R(CompareStringW); R(GetStringTypeW);
    R(GetTickCount); R(QueryPerformanceCounter); R(QueryPerformanceFrequency); R(GetSystemTimeAsFileTime);
    R(GetTimeZoneInformation); R(FileTimeToLocalFileTime); R(FileTimeToSystemTime);
    R(GetLocaleInfoA); R(LCMapStringW); R(SuspendThread); R(GetExitCodeThread); R(RtlUnwind); R(ExitThread);
    R(FlsAlloc); R(FlsGetValue); R(FlsSetValue); R(FlsFree);
#undef R
}

} // namespace krt
