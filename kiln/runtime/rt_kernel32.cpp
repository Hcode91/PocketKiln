// PocketKiln runtime - KERNEL32 replacement.
// SPDX-License-Identifier: MIT
#include "kiln/debug_switches.h"
#include "rt_host.h"

#include <dirent.h>
#include <fstream>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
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
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace krt {

void bind_main_thread(KCpu* c);

// ------------------------------------------------------------------ paths
static std::string g_cwd_win = "C:\\Game";   // current directory (Windows form)
static std::mutex g_fs_mu;

static std::string to_lower(std::string s) {
    for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}
static std::u16string utf8_to_utf16(const std::string& s) {
    std::u16string w;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp = (unsigned char)s[i];
        int n = cp < 0x80 ? 0 : cp < 0xE0 ? 1 : cp < 0xF0 ? 2 : 3;
        cp = n == 0 ? cp : n == 1 ? cp & 0x1F : n == 2 ? cp & 0x0F : cp & 0x07;
        ++i;
        for (int k = 0; k < n && i < s.size(); ++k, ++i) cp = (cp << 6) | ((unsigned char)s[i] & 0x3F);
        if (cp >= 0x10000) { cp -= 0x10000; w += (char16_t)(0xD800 + (cp >> 10)); w += (char16_t)(0xDC00 + (cp & 0x3FF)); }
        else w += (char16_t)cp;
    }
    return w;
}

// Normalise a Windows path to a game-relative path with '/' separators (no leading slash).
static std::string win_rel(const std::string& in) {
    std::string p = in;
    for (auto& ch : p) if (ch == '/') ch = '\\';
    std::string full;
    if (p.size() >= 3 && p[1] == ':' && p[2] == '\\') full = p;
    // "C:" or "C:name" (no slash after the drive) is relative to the current directory
    else if (p.size() >= 2 && p[1] == ':') full = g_cwd_win + (p.size() > 2 ? "\\" + p.substr(2) : "");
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

// The game folder is never written (writes go to the save folder), so its listings are read once and kept: a game
// that probes many paths for each file it loads (Unreal Engine 2 tries every package path) would otherwise list a
// folder for every miss, which is slow on the phone's shared storage.
static std::unordered_map<std::string, std::unordered_map<std::string, std::string>> g_game_dirs;
static std::mutex g_game_dirs_mu;   // games look files up from several threads
static const std::unordered_map<std::string, std::string>& game_listing(const std::string& dir) {
    auto it = g_game_dirs.find(dir);
    if (it != g_game_dirs.end()) return it->second;
    std::unordered_map<std::string, std::string> names;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            names.emplace(to_lower(n), n);
        }
        closedir(d);
    }
    return g_game_dirs.emplace(dir, std::move(names)).first->second;
}
static std::string resolve_game(const std::string& root, const std::string& rel) {
    std::lock_guard<std::mutex> lk(g_game_dirs_mu);
    std::string cur = root;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        std::string seg = rel.substr(i, j - i);
        i = j + 1;
        if (seg.empty()) continue;
        const auto& names = game_listing(cur);
        auto f = names.find(to_lower(seg));
        if (f == names.end()) return "";
        cur += "/" + f->second;
    }
    return cur;
}

std::string game_folder_path(const std::string& rel) {
    std::lock_guard<std::mutex> lk(g_fs_mu);
    return resolve_game(g_proc.game_dir, rel);
}

// A mod's folder overlays the exe's: a file in the exe's folder that the mod has too (its settings) is the mod's,
// for reading and for saving. The game reads its main settings from where its exe is, but a mod is started from
// its own folder so that its settings are the ones used (on Windows, by starting the game inside the mod's folder).
static std::string mod_overlay(const std::string& rel) {
    if (g_proc.mod_dir.empty() || rel.size() <= g_proc.mod_over.size() + 1) return rel;
    if (to_lower(rel.substr(0, g_proc.mod_over.size() + 1)) != g_proc.mod_over + "/") return rel;
    std::string in_mod = g_proc.mod_dir + "/" + rel.substr(g_proc.mod_over.size() + 1);
    if (!resolve_ci(g_proc.save_dir, in_mod, false).empty() || !resolve_game(g_proc.game_dir, in_mod).empty()) return in_mod;
    return rel;
}

// Folders made in the save folder for rel's folders (all of them, or all but the last part): an existing folder is
// used whatever the case of its name, so that a game naming one folder in different cases ("UserData", "USERDATA")
// gets one folder, as on Windows, and not two on a file system that tells them apart. The host path made.
static std::string save_dirs_make(const std::string& rel, bool last_too) {
    std::string full = g_proc.save_dir;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) { if (!last_too) break; j = rel.size(); }
        std::string seg = rel.substr(i, j - i);
        i = j + 1;
        if (seg.empty()) continue;
        std::string got = resolve_ci(full, seg, false);
        if (got.empty()) { got = full + "/" + seg; mkdir(got.c_str(), 0755); }
        full = got;
    }
    return full;
}

std::string host_path(const std::string& winpath, bool for_create) {
    std::lock_guard<std::mutex> lk(g_fs_mu);
    std::string rel = mod_overlay(win_rel(winpath));
    // saves / anything written lives in save_dir and shadows the game dir
    std::string s = resolve_ci(g_proc.save_dir, rel, false);
    if (!s.empty()) return s;
    if (for_create) {
        // create parent directories in the save dir (reusing ones there already, whatever their case)
        size_t slash = rel.rfind('/');
        std::string dir = save_dirs_make(rel, false);
        return dir + "/" + (slash == std::string::npos ? rel : rel.substr(slash + 1));
    }
    return resolve_game(g_proc.game_dir, rel);
}

// ------------------------------------------------------------------ handles: files
struct FileObj : KObject {
    int fd = -1;
    int std_kind = 0; // 1 in, 2 out, 3 err
    std::string path;
    // Game files opened only for reading are mapped and read from memory: games read packages in small pieces
    // (Unreal Engine 2 in 1-4 KB reads), and each read() of the phone's shared storage is slow.
    const uint8_t* map = nullptr;
    uint64_t size = 0, pos = 0;
    ~FileObj() override {
        if (map) munmap((void*)map, size);
        if (fd >= 0 && !std_kind) ::close(fd);
    }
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

// A waitable timer: signalled when its due time comes (and again every period), worked out when it's waited on
struct TimerObj : KObject {
    std::mutex mu;
    std::condition_variable cv;
    bool manual = false, state = false, active = false;
    std::chrono::steady_clock::time_point due;
    uint32_t period_ms = 0;
    void update(std::chrono::steady_clock::time_point now) {
        if (!active || now < due) return;
        state = true;
        if (period_ms) { while (due <= now) due += std::chrono::milliseconds(period_ms); }
        else active = false;
    }
    bool wait(uint32_t ms) override {
        std::unique_lock<std::mutex> lk(mu);
        auto end = ms == 0xFFFFFFFFu ? std::chrono::steady_clock::time_point::max()
                                      : std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        for (;;) {
            auto now = std::chrono::steady_clock::now();
            update(now);
            if (state) { if (!manual) state = false; return true; }
            if (now >= end) return false;
            auto until = active && due < end ? due : end;
            if (until == std::chrono::steady_clock::time_point::max()) cv.wait(lk);
            else cv.wait_until(lk, until);
        }
    }
};

// A Windows mutex: owned by one thread, taken again by its owner without blocking, and released only by
// its owner (ReleaseMutex from any other thread fails with ERROR_NOT_OWNER and changes nothing). Games
// rely on that: Miles Sound System can release its lock without having taken it, which Windows refuses.
// std::recursive_timed_mutex isn't safe for this: Android's libc++ doesn't check the owner on unlock, so
// such a release corrupts its count and the lock never frees again.
struct MutexObj : KObject {
    std::mutex mu;
    std::condition_variable cv;
    std::thread::id owner;
    uint32_t count = 0;
    bool wait(uint32_t ms) override {
        std::unique_lock<std::mutex> lk(mu);
        auto me = std::this_thread::get_id();
        if (count && owner == me) { ++count; return true; }
        auto pred = [&] { return count == 0; };
        if (ms == 0xFFFFFFFFu) cv.wait(lk, pred);
        else if (!cv.wait_for(lk, std::chrono::milliseconds(ms), pred)) return false;
        owner = me;
        count = 1;
        return true;
    }
    bool unlock() {
        std::unique_lock<std::mutex> lk(mu);
        if (!count || owner != std::this_thread::get_id()) return false;
        if (--count == 0) { owner = std::thread::id(); lk.unlock(); cv.notify_one(); }
        return true;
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
// the size asked for, as Windows reports it (a game's own allocator can tell its blocks apart by it)
static void HeapSize(KCpu* c) { uint32_t s = gsize(A(2)) ? gsize_requested(A(2)) : 0xFFFFFFFFu; ret(c, 3, s); }
static void HeapReAlloc(KCpu* c) {
    uint32_t flags = A(1), p = A(2), size = A(3);
    uint32_t old = gsize_requested(p);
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
    // A plain read (most opens, while a game loads) is looked up once and opened straight away; a folder is found by
    // fstat after opening it. Each stat of the phone's shared storage is slow, and games open thousands of files.
    const bool plain_read = !write && !create;
    if (!plain_read) {
        // an existing folder (FILE_FLAG_BACKUP_SEMANTICS): a handle to it, writable or not, as everything here is
        std::string dir = host_path(name, false);
        struct stat ds;
        if (!dir.empty() && stat(dir.c_str(), &ds) == 0 && S_ISDIR(ds.st_mode)) {
            if (disp != 3 && disp != 4) { set_last_error(5); return 0xFFFFFFFFu; }
            FileObj* f = new FileObj();
            f->fd = ::open(dir.c_str(), O_RDONLY);
            f->path = dir;
            set_last_error(0);
            return handle_new(f);
        }
    }
    std::string hp = host_path(name, write || create);
    if (hp.empty()) { set_last_error(2); return 0xFFFFFFFFu; }
    if (!g_proc.skip_files.empty() && !write) {
        std::string l = hp;
        for (auto& ch : l) ch = (char)tolower((unsigned char)ch);
        for (const auto& s : g_proc.skip_files) if (l == s) { set_last_error(2); return 0xFFFFFFFFu; }
    }
    hp = black_border(name, hp, write || create);
    // A game file opened for writing that isn't in the save folder yet: host_path gives its place there, so the
    // game's copy is put there first (else a database opened read-write, such as Cube World's data*.db, came up
    // empty in the save folder)
    if (write && disp != 2 && disp != 5 && hp.rfind(g_proc.save_dir, 0) == 0 && ::access(hp.c_str(), F_OK) != 0) {
        std::string src = host_path(name, false);
        if (!src.empty() && src.rfind(g_proc.save_dir, 0) != 0) {
            int in = ::open(src.c_str(), O_RDONLY);
            int out = in >= 0 ? ::open(hp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
            char buf[65536];
            ssize_t n;
            while (in >= 0 && out >= 0 && (n = ::read(in, buf, sizeof buf)) > 0) (void)!::write(out, buf, n);
            if (in >= 0) ::close(in);
            if (out >= 0) ::close(out);
        }
    }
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
    struct stat st = {};
    if (!plain_read && stat(hp.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) { set_last_error(5); return 0xFFFFFFFFu; }
    int fd = ::open(hp.c_str(), flags, 0644);
    if (fd < 0) { set_last_error(errno == ENOENT ? 2 : 5); return 0xFFFFFFFFu; }
    bool have_st = false;
    if (plain_read) {
        have_st = fstat(fd, &st) == 0;
        if (have_st && S_ISDIR(st.st_mode)) {
            // a folder opened for reading (FILE_FLAG_BACKUP_SEMANTICS): a handle to it, as above
            if (disp != 3) { ::close(fd); set_last_error(5); return 0xFFFFFFFFu; }
            FileObj* d = new FileObj();
            d->fd = fd;
            d->path = hp;
            set_last_error(0);
            return handle_new(d);
        }
    }
    FileObj* f = new FileObj();
    f->fd = fd;
    f->path = hp;
    if (plain_read && hp.rfind(g_proc.game_dir, 0) == 0 && have_st && S_ISREG(st.st_mode) && st.st_size > 0) {
        void* m = mmap(nullptr, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m != MAP_FAILED) {
            f->map = (const uint8_t*)m;
            f->size = (uint64_t)st.st_size;
            madvise(m, (size_t)st.st_size, MADV_SEQUENTIAL);
        }
    }
    set_last_error((disp == 2 || disp == 4) && st.st_size ? 183 : 0);
    return handle_new(f);
}
static uint32_t g_dbg_movie_handle = 0;  // KILN_MOVIELOG: the last .sfd opened
// ---- GameConfig::first_open_set: a save file's settings changed once, the first time the game reads it
static std::vector<FirstOpenSet> g_first_open;
void files_first_open_set(const std::vector<FirstOpenSet>& rules) { g_first_open = rules; }

// The value of a Key="value" line (at the start of a line), as [begin, end) offsets, or false.
static bool kv_find(const std::string& t, const std::string& key, size_t& b, size_t& e) {
    std::string pat = key + "=\"";
    for (size_t at = t.find(pat); at != std::string::npos; at = t.find(pat, at + 1)) {
        if (at != 0 && t[at - 1] != '\n') continue;
        b = at + pat.size();
        e = t.find('"', b);
        size_t nl = t.find('\n', b);
        if (e == std::string::npos || (nl != std::string::npos && e > nl)) return false;
        return true;
    }
    return false;
}

static void first_open(const std::string& name, uint32_t access, uint32_t disp) {
    if (g_first_open.empty() || (access & 0x50000000u) || disp != 3) return;   // read-only opens of existing files
    std::string l = name;
    for (auto& ch : l) ch = (char)tolower((unsigned char)ch);
    std::vector<size_t> rules;
    for (size_t k = 0; k < g_first_open.size(); ++k) {
        const auto& r = g_first_open[k];
        if (l.size() >= r.ext.size() && l.compare(l.size() - r.ext.size(), r.ext.size(), r.ext) == 0) rules.push_back(k);
    }
    if (rules.empty()) return;
    std::string hp = host_path(name, false);
    if (hp.empty() || hp.rfind(g_proc.save_dir, 0) != 0) return;   // only the player's own files, in the save folder
    std::string rel = hp.substr(g_proc.save_dir.size());
    for (auto& ch : rel) ch = (char)tolower((unsigned char)ch);
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    std::string list_path = g_proc.save_dir + "/kiln_first_open_set.txt";
    std::string list;
    if (FILE* f = fopen(list_path.c_str(), "rb")) {
        char buf[4096];
        size_t k;
        while ((k = fread(buf, 1, sizeof buf, f)) > 0) list.append(buf, k);
        fclose(f);
    }
    std::string t;
    if (FILE* f = fopen(hp.c_str(), "rb")) {
        char buf[65536];
        size_t k;
        while ((k = fread(buf, 1, sizeof buf, f)) > 0) t.append(buf, k);
        fclose(f);
    }
    if (t.empty()) return;   // nothing written yet: decide when there is
    // Each rule in order; a "once" rule is listed by the file's path (the first rule) or path#n (rule n), and a
    // file listed for it is left as the player has it.
    std::string listed_now;
    size_t changed = 0;
    for (size_t k : rules) {
        const auto& rule = g_first_open[k];
        std::string key = k == 0 ? rel : rel + "#" + std::to_string(k);
        if (!rule.repeat && ("\n" + list).find("\n" + key + "\n") != std::string::npos) continue;
        bool match = true;
        for (const auto& [kk, v] : rule.when) {
            size_t b, e;
            if (!kv_find(t, kk, b, e) || t.compare(b, e - b, v) != 0) { match = false; break; }
        }
        if (match) {
            for (const auto& [kk, v] : rule.set) {
                size_t b, e;
                if (kv_find(t, kk, b, e)) t.replace(b, e - b, v);
            }
            changed += rule.set.size();
            log("first_open_set: %s: rule %zu: %zu settings changed%s", rel.c_str(), k, rule.set.size(), rule.repeat ? "" : " (once)");
        } else if (!rule.repeat) {
            log("first_open_set: %s: rule %zu: the file has its own settings: left as it is", rel.c_str(), k);
        }
        if (!rule.repeat) listed_now += key + "\n";
    }
    if (changed) {
        std::string tmp = hp + ".kiln_tmp";
        bool ok = false;
        if (FILE* f = fopen(tmp.c_str(), "wb")) {
            ok = fwrite(t.data(), 1, t.size(), f) == t.size();
            ok = fclose(f) == 0 && ok;
        }
        if (ok) ok = rename(tmp.c_str(), hp.c_str()) == 0;
        if (!ok) { unlink(tmp.c_str()); log("first_open_set: couldn't update %s", rel.c_str()); return; }
    }
    if (!listed_now.empty())
        if (FILE* f = fopen(list_path.c_str(), "ab")) { fputs(listed_now.c_str(), f); fclose(f); }
}

static void CreateFileA(KCpu* c) {
    std::string n = gstr(A(0));
    first_open(n, A(1), A(4));
    uint32_t h = open_file(n, A(1), A(4));
    if (n.find(".sfd") != std::string::npos || n.find(".SFD") != std::string::npos) g_dbg_movie_handle = h;
    static const bool file_log = kiln_switch("KILN_FILELOG") != nullptr;
    // KILN_TRACE_AFTER=<text>: start import tracing once a file whose name contains <text> is opened
    static const char* trace_after = kiln_switch("KILN_TRACE_AFTER");
    if (trace_after && n.find(trace_after) != std::string::npos) g_trace_imports = 1;
    if (g_trace_imports || file_log) log("CreateFileA(\"%s\") -> %X", n.c_str(), h);
    else if (h == 0xFFFFFFFFu) {
        // a missing file once each: some games look for the same missing picture every frame (GTR2's results
        // screen), which would push everything else out of the log
        static std::mutex mu;
        static std::unordered_set<std::string> seen;
        bool first;
        {
            std::lock_guard<std::mutex> lk(mu);
            first = seen.size() < 20000 && seen.insert(n).second;
        }
        if (first) log("CreateFileA(\"%s\") -> %X", n.c_str(), h);
    }
    ret(c, 7, h);
}
static void CreateFileW(KCpu* c) {
    std::string n = gwstr_utf8(A(0));
    uint32_t h = open_file(n, A(1), A(4));
    static const char* trace_after = kiln_switch("KILN_TRACE_AFTER");
    if (trace_after && n.find(trace_after) != std::string::npos) g_trace_imports = 1;
    static const bool file_log = kiln_switch("KILN_FILELOG") != nullptr;
    if (g_trace_imports || file_log) log("CreateFileW(\"%s\") -> %X", n.c_str(), h);
    else if (h == 0xFFFFFFFFu) {
        // games that search several folders for each file miss thousands of times while loading: log the first ones
        static std::atomic<int> misses{0};
        int k = ++misses;
        if (k <= 300) log("CreateFileW(\"%s\") -> %X", n.c_str(), h);
        if (k == 300) log("(more files not found: not logged)");
    }
    ret(c, 7, h);
}
static FileObj* fobj(uint32_t h) { return dynamic_cast<FileObj*>(handle_get(h)); }
static void ReadFile(KCpu* c) {
    FileObj* f = fobj(A(0));
    uint32_t buf = A(1), n = A(2), pread_ = A(3);
    if (!f) { ret(c, 5, 0); return; }
    // An OVERLAPPED on a file opened without FILE_FLAG_OVERLAPPED reads at its offset and leaves the file pointer
    // after what was read (SQLite reads its databases this way: Cube World's data*.db)
    if (uint32_t ovl = A(4); ovl && !f->std_kind) {
        uint64_t off = rd32(ovl + 8) | (uint64_t)rd32(ovl + 12) << 32, got = 0;
        if (f->map) {
            got = off < f->size ? std::min<uint64_t>(n, f->size - off) : 0;
            memcpy(KMEM + buf, f->map + off, (size_t)got);
            f->pos = off + got;
        } else {
            ssize_t r = ::pread(f->fd, KMEM + buf, n, (off_t)off);
            got = r > 0 ? (uint64_t)r : 0;
            lseek(f->fd, (off_t)(off + got), SEEK_SET);
        }
        wr32(ovl, 0); wr32(ovl + 4, (uint32_t)got);
        if (pread_) wr32(pread_, (uint32_t)got);
        ret(c, 5, 1);
        return;
    }
    if (f->map) {
        uint64_t k = f->pos < f->size ? std::min<uint64_t>(n, f->size - f->pos) : 0;
        memcpy(KMEM + buf, f->map + f->pos, (size_t)k);
        f->pos += k;
        if (pread_) wr32(pread_, (uint32_t)k);
        ret(c, 5, 1);
        return;
    }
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
    if (f->std_kind) {   // a line at a time in the log (a console program may write a character at a time: Cube World's server)
        static std::mutex mu;
        static std::string line;
        std::lock_guard<std::mutex> lk(mu);
        for (uint32_t k = 0; k < n; ++k) {
            char ch = (char)KMEM[buf + k];
            if (ch == '\n' || line.size() >= 400) { if (!line.empty()) log("stdout: %s", line.c_str()); line.clear(); }
            if (ch != '\n' && ch != '\r') line += ch;
        }
        r = n;
    }
    else if (uint32_t ovl = A(4)) {   // at the OVERLAPPED's offset (see ReadFile)
        uint64_t off = rd32(ovl + 8) | (uint64_t)rd32(ovl + 12) << 32;
        r = ::pwrite(f->fd, KMEM + buf, n, (off_t)off);
        if (r >= 0) { lseek(f->fd, (off_t)(off + (uint64_t)r), SEEK_SET); wr32(ovl, 0); wr32(ovl + 4, (uint32_t)r); }
    }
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
    off_t r;
    if (f->map) {
        int64_t base = method == 0 ? 0 : method == 1 ? (int64_t)f->pos : (int64_t)f->size;
        int64_t to = base + dist;
        if (to < 0) { set_last_error(131); ret(c, 4, 0xFFFFFFFFu); return; }
        f->pos = (uint64_t)to;
        r = (off_t)to;
    } else {
        r = lseek(f->fd, dist, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
        // before the start: ERROR_NEGATIVE_SEEK, as on Windows (the C runtime opening an empty file for appending
        // in text mode seeks to its last byte, and only goes on if that is the error)
        if (r < 0) { set_last_error(errno == EINVAL ? 131 : 6); if (phigh) wr32(phigh, 0xFFFFFFFFu); ret(c, 4, 0xFFFFFFFFu); return; }
    }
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
// The 16-bit file functions Windows 95 games still call (_lopen and friends, OpenFile), on the same file objects.
// HFILE_ERROR is -1. Mode / style: 0 read, 1 write, 2 read and write.
static uint32_t hfile_open(const std::string& name, uint32_t mode, bool create) {
    uint32_t access = (mode & 3) == 0 ? 0x80000000u : (mode & 3) == 1 ? 0x40000000u : 0xC0000000u;
    uint32_t h = open_file(name, access, create ? 2 : 3);
    return h ? h : 0xFFFFFFFFu;
}
static int64_t hfile_read(uint32_t h, uint32_t buf, uint32_t n) {
    FileObj* f = fobj(h);
    if (!f || f->std_kind) return -1;
    if (f->map) {
        uint64_t k = f->pos < f->size ? std::min<uint64_t>(n, f->size - f->pos) : 0;
        memcpy(KMEM + buf, f->map + f->pos, (size_t)k);
        f->pos += k;
        return (int64_t)k;
    }
    ssize_t r = ::read(f->fd, KMEM + buf, n);
    return r < 0 ? -1 : r;
}
static void _lopen(KCpu* c) { ret(c, 2, hfile_open(gstr(A(0)), A(1), false)); }
static void _lcreat(KCpu* c) { ret(c, 2, hfile_open(gstr(A(0)), 2, true)); }
static void _lread(KCpu* c) { ret(c, 3, (uint32_t)hfile_read(A(0), A(1), A(2))); }
static void _lwrite(KCpu* c) {
    FileObj* f = fobj(A(0));
    ssize_t r = f && !f->std_kind && f->fd >= 0 ? ::write(f->fd, KMEM + A(1), A(2)) : -1;
    ret(c, 3, (uint32_t)(r < 0 ? -1 : r));
}
static void _llseek(KCpu* c) {
    FileObj* f = fobj(A(0));
    int64_t dist = (int32_t)A(1);
    uint32_t method = A(2);
    if (!f || f->std_kind) { ret(c, 3, 0xFFFFFFFFu); return; }
    if (f->map) {
        int64_t to = (method == 0 ? 0 : method == 1 ? (int64_t)f->pos : (int64_t)f->size) + dist;
        if (to < 0) { ret(c, 3, 0xFFFFFFFFu); return; }
        f->pos = (uint64_t)to;
        ret(c, 3, (uint32_t)to);
        return;
    }
    off_t r = lseek(f->fd, dist, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    ret(c, 3, (uint32_t)(r < 0 ? -1 : r));
}
static void _lclose(KCpu* c) { handle_close(A(0)); ret(c, 1, 0); }
// OpenFile (name, OFSTRUCT*, style): OF_EXIST (0x4000) checks and closes; OF_CREATE (0x1000) creates
static void OpenFile(KCpu* c) {
    std::string name = gstr(A(0));
    uint32_t of = A(1), style = A(2);
    uint32_t h = hfile_open(name, style & 3, (style & 0x1000) != 0);
    if (of) {
        memset(KMEM + of, 0, 136);
        KMEM[of] = 136;
        KMEM[of + 1] = 1;   // fFixedDisk
        if (h == 0xFFFFFFFFu) wr16(of + 2, 2);   // ERROR_FILE_NOT_FOUND
        gputs(of + 8, name.substr(0, 127));
    }
    if (h != 0xFFFFFFFFu && (style & 0x4000)) { handle_close(h); h = 1; }
    ret(c, 3, h);
}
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
    std::lock_guard<std::mutex> lk(g_fs_mu);
    save_dirs_make(rel, true);
    ret(c, 2, 1);
}
static void GetFileAttributesA(KCpu* c) {
    std::string n = gstr(A(0));
    std::string hp = host_path(n);
    struct stat st;
    if (hp.empty() || stat(hp.c_str(), &st) != 0) {
        static std::atomic<int> misses{0};
        if (++misses <= 50) log("GetFileAttributesA(\"%s\"): not found", n.c_str());
        set_last_error(2);
        ret(c, 1, 0xFFFFFFFFu);
        return;
    }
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
static FindObj* find_first(std::string pat) {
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
                // as on Windows, a mask ending in ".*" also matches names without a dot ("*.*" is everything)
                bool any_ext = mask.size() >= 2 && mask.compare(mask.size() - 2, 2, ".*") == 0;
                if (!wild_match(mask.c_str(), e->d_name) &&
                    !(any_ext && !strchr(e->d_name, '.') && wild_match(mask.substr(0, mask.size() - 2).c_str(), e->d_name)))
                    continue;
                struct stat st{};
                stat((hd + "/" + e->d_name).c_str(), &st);
                seen[e->d_name] = {S_ISDIR(st.st_mode), (uint64_t)st.st_size};
            }
            closedir(d);
        }
    }
    for (auto& [n, v] : seen) { f->names.push_back(n); f->dirs.push_back(v.first); f->sizes.push_back(v.second); }
    if (f->names.empty()) { delete f; set_last_error(2); return nullptr; }
    return f;
}
static void FindFirstFileA(KCpu* c) {
    FindObj* f = find_first(gstr(A(0)));
    static const bool file_log = kiln_switch("KILN_FILELOG") != nullptr;
    if (file_log) log("FindFirstFileA(\"%s\") in %s: %zu found", gstr(A(0)).c_str(), g_cwd_win.c_str(), f ? f->names.size() : (size_t)0);
    if (!f) { ret(c, 2, 0xFFFFFFFFu); return; }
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
    { std::string in = gstr(A(0)); if (!in.empty() && (in.back() == '\\' || in.back() == '/') && full.back() != '\\') full += '\\'; }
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
    static const bool file_log = kiln_switch("KILN_FILELOG") != nullptr;
    if (file_log) log("SetCurrentDirectoryA(\"%s\") -> %s", gstr(A(0)).c_str(), full.c_str());
    g_cwd_win = full;
    ret(c, 1, 1);
}
void set_current_dir(const std::string& win) { g_cwd_win = win; }
// a module's Windows path: the exe's, a game DLL's, or a system DLL's
static std::string module_win_path(uint32_t h) {
    if (const GameModuleInfo* m = h ? game_module_at(h) : nullptr) return m->win_path;
    return "C:\\Game\\" + (g_proc.exe_rel.empty() ? g_proc.exe_name : g_proc.exe_rel);
}
static void GetModuleFileNameA(KCpu* c) {
    std::string p = module_win_path(A(0));
    uint32_t buf = A(1), n = A(2);
    std::string s = p.substr(0, n ? n - 1 : 0);
    gputs(buf, s);
    ret(c, 3, (uint32_t)s.size());
}
static void GetModuleFileNameW(KCpu* c) {
    std::string p = module_win_path(A(0));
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
static std::atomic<uint32_t> g_cs_gen{1};
// "lock_alias" in a game's config: critical sections taken as one (a game that takes two locks in both orders, which
// can stop two threads for good, as Shantae's loader and main thread did now and then at start)
static std::vector<std::pair<uint32_t, uint32_t>> g_cs_alias;
void cs_alias_add(uint32_t from, uint32_t to) { g_cs_alias.push_back({from, to}); }
static inline uint32_t cs_key(uint32_t a) {
    for (auto& [f, t] : g_cs_alias) if (f == a) return t;
    return a;
}   // bumped when a critical section is (re)made: the per-thread caches start over
static std::recursive_mutex* cs_get(uint32_t a) {
    a = cs_key(a);
    // per-thread direct-mapped cache in front of the shared table (mutexes are never freed)
    static thread_local uint32_t t_addr[64];
    static thread_local std::recursive_mutex* t_mu[64];
    static thread_local uint32_t t_gen = 0;
    uint32_t gen = g_cs_gen.load(std::memory_order_acquire);
    if (t_gen != gen) { memset(t_addr, 0, sizeof t_addr); t_gen = gen; }
    uint32_t slot = (a >> 3) & 63;
    if (t_addr[slot] == a && t_mu[slot]) return t_mu[slot];
    std::lock_guard<std::mutex> lk(g_cs_mu);
    auto& m = g_cs[a];
    if (!m) m = new std::recursive_mutex();
    t_addr[slot] = a;
    t_mu[slot] = m;
    return m;
}
// A critical section made where an earlier one was (an object freed and another allocated at its address) is a new,
// free one, as on Windows: the earlier one's mutex may still be held (its owner gone without leaving it), which left
// the new one locked forever (Shantae's loader thread and main thread now and then both stopped at start)
static void cs_init(uint32_t a) {
    a = cs_key(a);
    {
        std::lock_guard<std::mutex> lk(g_cs_mu);
        g_cs[a] = new std::recursive_mutex();   // the old one is left alone (another thread may still hold it)
    }
    g_cs_gen.fetch_add(1, std::memory_order_release);
}
static void InitializeCriticalSection(KCpu* c) { memset(KMEM + A(0), 0, 24); cs_init(A(0)); ret(c, 1, 0); }
static void InitializeCriticalSectionAndSpinCount(KCpu* c) { memset(KMEM + A(0), 0, 24); cs_init(A(0)); ret(c, 2, 1); }
static void EnterCriticalSection(KCpu* c) { cs_get(A(0))->lock(); ret(c, 1, 0); }
static void LeaveCriticalSection(KCpu* c) { cs_get(A(0))->unlock(); ret(c, 1, 0); }
static void DeleteCriticalSection(KCpu* c) { ret(c, 1, 0); }
// An address that isn't a multiple of 4 can't take the processor's atomic instructions on ARM (a bus error), and x86
// programs do use such addresses: Mono patches a call's target inside its generated code with InterlockedExchange.
// Those go under one lock.
static std::mutex g_unaligned_mu;
template <class F> static uint32_t unaligned_rmw(uint32_t a, F f) {   // f(old) -> new; the old value is returned
    std::lock_guard<std::mutex> g(g_unaligned_mu);
    uint32_t old = rd32(a);
    wr32(a, f(old));
    return old;
}
static void InterlockedIncrement(KCpu* c) {
    if (A(0) & 3) { ret(c, 1, unaligned_rmw(A(0), [](uint32_t v) { return v + 1; }) + 1); return; }
    ret(c, 1, __atomic_add_fetch((uint32_t*)(KMEM + A(0)), 1u, __ATOMIC_SEQ_CST));
}
static void InterlockedDecrement(KCpu* c) {
    if (A(0) & 3) { ret(c, 1, unaligned_rmw(A(0), [](uint32_t v) { return v - 1; }) - 1); return; }
    ret(c, 1, __atomic_sub_fetch((uint32_t*)(KMEM + A(0)), 1u, __ATOMIC_SEQ_CST));
}
static void InterlockedExchange(KCpu* c) {
    uint32_t nv = A(1);
    if (A(0) & 3) { ret(c, 2, unaligned_rmw(A(0), [nv](uint32_t) { return nv; })); return; }
    ret(c, 2, __atomic_exchange_n((uint32_t*)(KMEM + A(0)), nv, __ATOMIC_SEQ_CST));
}
static void CreateEventA(KCpu* c) {
    EventObj* e = new EventObj();
    e->manual = A(1) != 0;
    e->state = A(2) != 0;
    ret(c, 4, handle_new(e));
}
// CreateWaitableTimerA/W (attributes, manual reset, name)
static void CreateWaitableTimerA(KCpu* c) {
    TimerObj* t = new TimerObj();
    t->manual = A(1) != 0;
    ret(c, 3, handle_new(t));
}
// SetWaitableTimer(timer, due time (100 ns units: negative = from now, positive = a FILETIME), period ms, completion
// routine, its argument, resume)
static void SetWaitableTimer(KCpu* c) {
    auto* t = dynamic_cast<TimerObj*>(handle_get(A(0)));
    if (!t) { set_last_error(6); ret(c, 6, 0); return; }
    int64_t due = (int64_t)((uint64_t)rd32(A(1)) | ((uint64_t)rd32(A(1) + 4) << 32));
    int64_t rel100ns = due;
    if (due > 0) {   // absolute: from 1601 in 100 ns units
        int64_t now = (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count() / 100 + 116444736000000000LL;
        rel100ns = now - due;   // (negative while it's in the future)
    }
    if (A(3)) log("SetWaitableTimer: completion routine not called");
    {
        std::lock_guard<std::mutex> lk(t->mu);
        t->due = std::chrono::steady_clock::now() + std::chrono::microseconds(rel100ns < 0 ? -rel100ns / 10 : 0);
        t->period_ms = A(2);
        t->active = true;
        t->state = false;
    }
    t->cv.notify_all();
    ret(c, 6, 1);
}
static void CancelWaitableTimer(KCpu* c) {
    if (auto* t = dynamic_cast<TimerObj*>(handle_get(A(0)))) { std::lock_guard<std::mutex> lk(t->mu); t->active = false; }
    ret(c, 1, 1);
}
// OpenEventA (access, inherit, name): events aren't shared by name here, so there's none to open
static void OpenEventA(KCpu* c) { set_last_error(2); ret(c, 3, 0); }
// GlobalSize (memory): the size it was allocated with
static void GlobalSize(KCpu* c) { ret(c, 1, gsize(A(0)) ? gsize_requested(A(0)) : 0); }
// GetCPInfoExA (code page, flags, CPINFOEXA*): single-byte, '?' for what can't be shown
static void GetCPInfoExA(KCpu* c) {
    uint32_t p = A(2);
    memset(KMEM + p, 0, 284);
    wr32(p, 1);
    wr8(p + 4, '?');
    wr16(p + 20, '?');                     // UnicodeDefaultChar
    wr32(p + 22, A(0) ? A(0) : 1252);      // CodePage
    const char* name = "1252  (ANSI - Latin I)";
    memcpy(KMEM + p + 26, name, strlen(name));
    ret(c, 3, 1);
}

static void SetEvent(KCpu* c) { if (auto* e = dynamic_cast<EventObj*>(handle_get(A(0)))) e->set(); ret(c, 1, 1); }
static void ResetEvent(KCpu* c) { if (auto* e = dynamic_cast<EventObj*>(handle_get(A(0)))) e->reset(); ret(c, 1, 1); }
static void CreateMutexA(KCpu* c) {
    MutexObj* m = new MutexObj();
    if (A(1)) m->wait(0xFFFFFFFFu);   // created owned by this thread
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
// the processors the game is told about: 1 unless its config says otherwise ("cpu_count")
static uint32_t g_cpu_count = 1;
void set_cpu_count(uint32_t n) { g_cpu_count = n ? n : 1; log("reporting %u processors", g_cpu_count); }
static uint32_t cpu_mask() { return g_cpu_count >= 32 ? 0xFFFFFFFFu : (1u << g_cpu_count) - 1; }
static void GetProcessAffinityMask(KCpu* c) { if (A(1)) wr32(A(1), cpu_mask()); if (A(2)) wr32(A(2), cpu_mask()); ret(c, 3, 1); }
static void Sleep(KCpu* c) {
    uint32_t ms = A(0);
    if (ms == 0) sched_yield(); else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    ret(c, 1, 0);
}
static void SetThreadExecutionState(KCpu* c) { ret(c, 1, 0x80000000u); }

// TLS: per-thread array at TEB+0x2C (64 slots)
static std::atomic<uint32_t> g_tls_next{0};
int tls_reserve_slot() { return (int)g_tls_next.fetch_add(1); }
static void TlsAlloc(KCpu* c) { uint32_t s = g_tls_next.fetch_add(1); ret(c, 0, s < 64 ? s : 0xFFFFFFFFu); }
static void TlsFree(KCpu* c) { ret(c, 1, 1); }
// (where Windows keeps them: the TEB's TlsSlots, at 0xE10. Code may read a slot straight from there: Mono's JIT
// compiles "the current thread" to "mov eax, fs:[0xE10 + 4 * index]".)
static uint32_t tls_slot(uint32_t i) { return cpu_current()->fs_base + 0xE10 + 4 * i; }
static void TlsGetValue(KCpu* c) { uint32_t i = A(0); set_last_error(0); ret(c, 1, i < 64 ? rd32(tls_slot(i)) : 0); }
static void TlsSetValue(KCpu* c) { uint32_t i = A(0); if (i < 64) wr32(tls_slot(i), A(1)); ret(c, 2, i < 64); }

// ------------------------------------------------------------------ process / modules
static std::unordered_map<uint32_t, std::string> g_modules; // handle -> dll name (system DLLs; host functions)
static uint32_t g_next_module = 0xF8000000u;   // stand-in handles, clear of the heap and the game's modules
static std::mutex g_mod_mu;
// A game can carry DLLs inside its own data and unpack them to a temporary folder when it starts (GameMaker 8's
// extensions). They're game code like the rest, but the build couldn't see them. The first time one is loaded, every
// DLL unpacked beside it is copied to the save folder's kiln_unpacked and the game soon ends: the app then builds the
// game again with them (as modules, by full path) and from then on they're found like the game folder's own.
static void keep_unpacked(const std::string& winpath, const std::string& name) {
    if (g_proc.save_dir.empty() || winpath.find_first_of("\\/") == std::string::npos) return;
    std::string host = host_path(winpath);
    if (host.compare(0, g_proc.save_dir.size() + 1, g_proc.save_dir + "/") != 0) return;   // the game folder's: not unpacked
    std::string dir = host.substr(0, host.find_last_of('/'));
    const std::string keep = g_proc.save_dir + "/kiln_unpacked";
    if (dir == keep) return;
    auto is_pe32 = [](const std::string& p) {
        std::ifstream in(p, std::ios::binary);
        uint8_t h[0x40] = {}, sig[6] = {};
        if (!in.read((char*)h, sizeof h) || h[0] != 'M' || h[1] != 'Z') return false;
        uint32_t lfa = h[0x3C] | h[0x3D] << 8 | h[0x3E] << 16 | (uint32_t)h[0x3F] << 24;
        in.seekg(lfa);
        return in.read((char*)sig, 6) && sig[0] == 'P' && sig[1] == 'E' && !sig[2] && !sig[3] && sig[4] == 0x4C && sig[5] == 0x01;
    };
    std::string kept;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string f = e->d_name, lf;
            for (char ch : f) lf += (char)tolower((unsigned char)ch);
            if (lf.size() < 5 || lf.substr(lf.size() - 4) != ".dll") continue;
            if (game_module_named(lf) || runtime_has_dll(lf) || !is_pe32(dir + "/" + f)) continue;
            // already kept and still not part of the game: building it again didn't help, so the game isn't ended again
            struct stat a{}, b{};
            if (!stat((dir + "/" + f).c_str(), &a) && !stat((keep + "/" + f).c_str(), &b) && a.st_size == b.st_size) continue;
            mkdir(keep.c_str(), 0755);
            std::ifstream in(dir + "/" + f, std::ios::binary);
            std::ofstream out(keep + "/" + f + ".part", std::ios::binary | std::ios::trunc);
            out << in.rdbuf();
            out.close();
            if (!out || rename((keep + "/" + f + ".part").c_str(), (keep + "/" + f).c_str())) { log("%s couldn't be kept", f.c_str()); continue; }
            kept += (kept.empty() ? "" : ", ") + f;
        }
        closedir(d);
    }
    if (kept.empty()) return;
    log("The game unpacked more of its code (%s, asked for %s): it has to be built again to include it", kept.c_str(), name.c_str());
    // the game goes on for a moment without it, as it may unpack and ask for more (one library per extension), and
    // ends 4 seconds after the last
    static std::atomic<int64_t> last{0};
    auto now = [] { return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    if (!last.exchange(now()))
        std::thread([now] {
            while (now() - last.load() < 4000) usleep(100000);
            log("Ending the game so it can be built again with the code it unpacked");
            std::fflush(stderr);
            _exit(0);
        }).detach();
}

static uint32_t load_module(const std::string& n) {
    std::string l;
    for (char ch : n) l += (char)tolower((unsigned char)ch);
    size_t s = l.find_last_of("\\/");
    if (s != std::string::npos) l = l.substr(s + 1);
    if (l.size() < 4 || l.substr(l.size() - 4) != ".dll") l += ".dll";
    if (const GameModuleInfo* m = game_module_named(l)) {   // one of the game's own DLLs: started the first time
        game_module_attach(*m, cpu_current());
        return m->base;
    }
    // A game split over its own DLLs (Unreal Engine) probes for optional ones, e.g. a "<package>.dll"
    // of native code for each package it loads: one that is neither the game's nor a system DLL the
    // runtime provides doesn't exist, as on Windows.
    if (!runtime_has_dll(l)) keep_unpacked(n, l);
    if (game_has_modules() && !runtime_has_dll(l)) {
        static std::atomic<int> misses{0};
        int k = ++misses;
        if (k <= 100 || g_trace_imports) log("LoadLibrary(%s): not found", l.c_str());
        if (k == 100) log("(more DLLs not found: not logged)");
        set_last_error(126);
        return 0;
    }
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
static void GetModuleHandleA(KCpu* c) {
    if (!A(0)) { ret(c, 1, g_proc.image_base); return; }
    ret(c, 1, load_module(gstr(A(0))));
}
static void LoadLibraryExA(KCpu* c) { ret(c, 3, load_module(gstr(A(0)))); }
static void LoadLibraryExW(KCpu* c) { ret(c, 3, load_module(gwstr_utf8(A(0)))); }
static void GetProcAddress(KCpu* c) {
    uint32_t h = A(0), name = A(1);
    std::string dll;
    { std::lock_guard<std::mutex> lk(g_mod_mu); auto it = g_modules.find(h); if (it != g_modules.end()) dll = it->second; }
    if (h == g_proc.image_base) dll = "game.exe";
    std::string fn = name < 0x10000 ? "#" + std::to_string(name) : gstr(name);
    if (const GameModuleInfo* m = game_module_at(h)) {   // one of the game's own DLLs: its export
        uint32_t t = game_module_export(*m, fn);
        if (!t) { log("GetProcAddress(%s, %s): not exported", m->file.c_str(), fn.c_str()); set_last_error(127); }
        ret(c, 2, t);
        return;
    }
    if (dll.empty()) { ret(c, 2, 0); return; }
    // A stand-in that only fails (e.g. DirectDrawCreate, there for games that import it) is reported as missing to
    // a game that looks it up: such games often call it without checking the result (Sonic Adventure DX did).
    uint32_t t = import_is_failing_stub(dll, fn) ? 0 : resolve_import_optional(dll, fn);
    {
        // each name once: D3DX looks up the same functions for every effect it compiles (thousands while loading)
        static std::mutex mu;
        static std::unordered_set<std::string> seen;
        bool first;
        { std::lock_guard<std::mutex> lk(mu); first = g_trace_imports || (seen.size() < 4096 && seen.insert(dll + "!" + fn).second); }
        if (first) log("GetProcAddress(%s, %s) -> %08X", dll.c_str(), fn.c_str(), t);
    }
    if (!t) set_last_error(127);
    ret(c, 2, t);
}
static void GetCurrentProcess(KCpu* c) { ret(c, 0, 0xFFFFFFFFu); }
static void GetCurrentProcessId(KCpu* c) { ret(c, 0, 1); }
static void ExitProcess(KCpu* c) {
    log("ExitProcess(%u)", A(0));
    {   // where the game decided to quit (return addresses on the stack), for a game that quits unexpectedly
        std::string st;
        for (int k = 0, n = 0; k < 1024 && n < 24; ++k) { uint32_t v = rd32(c->esp + 4 * k); if (v < 0x00400000u || v > 0x7FFFFFFFu || (v & 0xFFF00000u) == 0x08800000u) continue; char b[12]; snprintf(b, sizeof b, " %08X", v); st += b; ++n; }
        log("  stack:%s", st.c_str());
    }
    std::fflush(stderr);
    _exit((int)A(0));
}
static void TerminateProcess(KCpu* c) {
    log("TerminateProcess(%u)", A(1));
    if (A(1)) {   // an abnormal exit (a CRT error, a failed check): show where it came from
        std::string st;
        for (int k = 0, n = 0; k < 1024 && n < 40; ++k) { uint32_t v = rd32(c->esp + 4 * k); if (v < 0x00400000u || v > 0x7FFFFFFFu || (v & 0xFFF00000u) == 0x08800000u) continue; char b[12]; snprintf(b, sizeof b, " %08X", v); st += b; ++n; }
        log("  stack:%s", st.c_str());
        dump_guest_ring();
    }
    std::fflush(stderr); _exit((int)A(1));
}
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
    wr32(p + 16, cpu_mask());          // active processor mask
    wr32(p + 20, g_cpu_count);         // number of processors
    wr32(p + 24, 586);                 // processor type
    wr32(p + 28, 0x10000);             // allocation granularity
    wr16(p + 32, 6);
    ret(c, 1, 0);
}
static void IsProcessorFeaturePresent(KCpu* c) { uint32_t f = A(0); ret(c, 1, f == 6 || f == 10 || f == 3); }
static void IsDebuggerPresent(KCpu* c) { ret(c, 0, 0); }
static void SetUnhandledExceptionFilter(KCpu* c) { ret(c, 1, 0); }
static void UnhandledExceptionFilter(KCpu* c) { ret(c, 1, 0); }
// Win32 structured exceptions: records for the guest's handlers are built below the stack, then the fs:[0]
// registration chain is walked. MSVC's C++ handler finds the catch, calls RtlUnwind, runs the catch block and jumps to
// the continuation (see seh_try_resume); a handler that returns ExceptionContinueExecution resumes after the raise.
static uint32_t seh_records(KCpu* c, uint32_t eip, uint32_t esp_after, uint32_t& ctx, uint32_t& dc) {
    uint32_t sp = (c->esp - 0x800u) & ~15u;
    for (uint32_t k = 0; k < 0x400; k += 4) wr32(sp + k, 0);
    ctx = sp + 0x60;
    dc = sp + 0x360;
    wr32(ctx + 0x00, 0x10007u);
    wr32(ctx + 0x9C, c->edi); wr32(ctx + 0xA0, c->esi); wr32(ctx + 0xA4, c->ebx); wr32(ctx + 0xA8, c->edx);
    wr32(ctx + 0xAC, c->ecx); wr32(ctx + 0xB0, c->eax); wr32(ctx + 0xB4, c->ebp); wr32(ctx + 0xB8, eip);
    wr32(ctx + 0xBC, 0x1B); wr32(ctx + 0xC0, 0x202); wr32(ctx + 0xC4, esp_after); wr32(ctx + 0xC8, 0x23);
    return sp;
}
// Windows links a registration of its own (the dispatcher's "nested exception" frame) at the head of fs:[0] while
// each handler runs. MSVC relies on it: _UnwindNestedFrames saves the head, unwinds to the catching frame and links
// the saved head back on top, and _JumpToContinuation unlinks it again before jumping to the code after the catch.
// Without this frame the saved head is the catching frame itself, which then gets linked to itself (a loop).
static void seh_nt_frame_handler(KCpu* c) { ret(c, 4, 1); }   // ExceptionContinueSearch, for dispatch and unwind
static uint32_t seh_nt_handler_addr() {
    static const uint32_t a = reg_thunk("ntdll!ExceptionDispatcherFrame", seh_nt_frame_handler);
    return a;
}
static void RaiseException(KCpu* c) {
    uint32_t code = A(0), flags = A(1), nargs = A(2), args = A(3);
    // 0x406D1388 names a thread for a debugger; with no debugger, Windows' own handler lets it go on (the game's
    // __except around it would otherwise jump into the middle of a function)
    if (code == 0x406D1388u) { ret(c, 4, 0); return; }
    uint32_t esp0 = c->esp, eip = rd32(esp0);
    uint32_t ebx = c->ebx, esi = c->esi, edi = c->edi, ebp = c->ebp;
    uint32_t ctx, dc, rec = seh_records(c, eip, esp0 + 20, ctx, dc);
    uint32_t n = nargs > 15 ? 15 : nargs;
    wr32(rec + 0, code); wr32(rec + 4, flags & 1); wr32(rec + 12, eip); wr32(rec + 16, n);
    for (uint32_t k = 0; k < n; ++k) wr32(rec + 20 + 4 * k, rd32(args + 4 * k));
    if (g_trace_imports) {
        std::string chain;
        uint32_t r2 = rd32(c->fs_base);
        for (int k = 0; k < 16 && r2 && r2 != 0xFFFFFFFFu; ++k, r2 = rd32(r2)) {
            char b[40]; snprintf(b, sizeof b, " %08X(h=%08X)", r2, rd32(r2 + 4)); chain += b;
        }
        log("RaiseException %08X at %08X esp=%08X chain:%s", code, eip, esp0, chain.c_str());
        std::string st;
        for (int k = 0; k < 24; ++k) { char b[12]; snprintf(b, sizeof b, " %08X", rd32(esp0 + 4 * k)); st += b; }
        log("  stack:%s", st.c_str());
    }
    uint32_t ntframe = rec - 32;   // 8 bytes: next, handler
    c->esp = ntframe - 16;
    seh_dispatch_begin();
    uint32_t walked = 0;
    for (uint32_t reg = rd32(c->fs_base); reg && reg != 0xFFFFFFFFu; reg = rd32(reg)) {
        if (++walked > 4096) {   // a broken (circular) chain would otherwise spin here for ever
            std::string chain;
            uint32_t r2 = rd32(c->fs_base);
            for (int k = 0; k < 12 && r2 && r2 != 0xFFFFFFFFu; ++k, r2 = rd32(r2)) {
                char b[40]; snprintf(b, sizeof b, " %08X(h=%08X)", r2, rd32(r2 + 4)); chain += b;
            }
            fatal("exception %08X at %08X: handler chain loops:%s", code, eip, chain.c_str());
        }
        uint32_t head = rd32(c->fs_base);
        wr32(ntframe, head);
        wr32(ntframe + 4, seh_nt_handler_addr());
        wr32(c->fs_base, ntframe);
        uint32_t r = call_guest(c, rd32(reg + 4), {rec, reg, ctx, dc}, true);
        if (rd32(c->fs_base) == ntframe) wr32(c->fs_base, rd32(ntframe));
        if (r == 0) {  // ExceptionContinueExecution
            seh_dispatch_end();
            if (flags & 1) fatal("handler tried to continue a non-continuable exception %08X", code);
            c->esp = esp0; c->ebx = ebx; c->esi = esi; c->edi = edi; c->ebp = ebp;
            ret(c, 4, 0);
            return;
        }
        if (r != 1) log("exception handler at %08X returned %u", rd32(reg + 4), r);
    }
    seh_dispatch_end();
    c->esp = esp0;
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
        if (obj && rd32(obj)) {  // UE2 throws a TCHAR* (wide string pointer)
            std::string w; uint32_t sp = rd32(obj);
            for (int k = 0; k < 300; ++k) { uint16_t ch = rd16(sp + 2 * k); if (!ch) break; w += ch < 128 ? (char)ch : '?'; }
            fprintf(stderr, "[kiln] C++ throw wide message: \"%s\"\n", w.c_str());
        }
        fatal("unhandled C++ exception: type %s, message \"%s\" (object %08X)", type.c_str(), what.c_str(), obj);
    }
    fatal("unhandled exception code=%08X flags=%X", code, A(1));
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
    if (!src || (dn && !dst)) { set_last_error(87 /* ERROR_INVALID_PARAMETER */); ret(c, 8, 0); return; }   // as Windows: no string, no result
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
// GetThreadTimes / GetProcessTimes (handle, creation, exit, kernel, user FILETIMEs): the process's CPU time as user time
static void cpu_times(uint32_t creation, uint32_t exit_, uint32_t kernel, uint32_t user, clockid_t clk) {
    timespec ts{};
    clock_gettime(clk, &ts);
    uint64_t u = (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100;
    for (uint32_t p : {creation, exit_, kernel}) if (p) { wr32(p, 0); wr32(p + 4, 0); }
    if (user) { wr32(user, (uint32_t)u); wr32(user + 4, (uint32_t)(u >> 32)); }
}
static void GetThreadTimes(KCpu* c) { cpu_times(arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4), CLOCK_THREAD_CPUTIME_ID); ret(c, 5, 1); }
static void GetProcessTimes(KCpu* c) { cpu_times(arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4), CLOCK_PROCESS_CPUTIME_ID); ret(c, 5, 1); }
extern bool g_ddraw_on;   // rt_ddraw.cpp
static void GetTickCount(KCpu* c) {
    uint32_t t = (uint32_t)((now_seconds() - g_t0) * 1000.0) + 100000;
    // A DirectDraw game of the 1990s keeps its speed by asking for the time over and over: after a while of the same
    // answer it waits for the next one asleep, which is all the same to it and saves the battery
    if (g_ddraw_on) {
        static thread_local uint32_t last = 0, same = 0;
        if (t != last) { if (t - last > 2) same = 0; last = t; }
        if (++same > 200) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
            t = (uint32_t)((now_seconds() - g_t0) * 1000.0) + 100000;
        }
    }
    ret(c, 0, t);
}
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
static void GetExitCodeThread(KCpu* c) {
    uint32_t code = 0;
    if (stop_threads_on() && thread_exit_code(A(0), &code)) { wr32(A(1), code); ret(c, 2, 1); return; }
    wr32(A(1), 0); ret(c, 2, 1);
}
// RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue): call each registration's handler with the
// unwinding flag, unlinking it, until TargetFrame is reached; then return normally (TargetIp is the return address
// in MSVC's callers).
static void RtlUnwind(KCpu* c) {
    uint32_t target = A(0), rec = A(2), rv = A(3);
    uint32_t esp0 = c->esp;
    uint32_t ebx = c->ebx, esi = c->esi, edi = c->edi, ebp = c->ebp;
    uint32_t ctx, dc, own = seh_records(c, rd32(esp0), esp0 + 20, ctx, dc);
    if (!rec) { rec = own; wr32(rec, 0xC0000027u); }
    wr32(rec + 4, rd32(rec + 4) | 2u | (target ? 0u : 4u));
    c->esp = own - 16;
    uint32_t reg = rd32(c->fs_base);
    if (g_trace_imports) log("RtlUnwind target=%08X head=%08X esp=%08X", target, reg, esp0);
    while (reg && reg != 0xFFFFFFFFu && reg != target) {
        call_guest(c, rd32(reg + 4), {rec, reg, ctx, dc}, true);
        uint32_t next = rd32(reg);
        wr32(c->fs_base, next);
        reg = next;
    }
    c->esp = esp0; c->ebx = ebx; c->esi = esi; c->edi = edi; c->ebp = ebp;
    ret(c, 4, rv);
}
static void ExitThread(KCpu* c) { log("ExitThread(%u)", A(0)); pthread_exit(nullptr); }
// fiber-local storage maps onto TLS
static void FlsAlloc(KCpu* c) { uint32_t s = g_tls_next.fetch_add(1); ret(c, 1, s < 64 ? s : 0xFFFFFFFFu); }
static void FlsGetValue(KCpu* c) { uint32_t i = A(0); ret(c, 1, i < 64 ? rd32(tls_slot(i)) : 0); }
static void FlsSetValue(KCpu* c) { uint32_t i = A(0); if (i < 64) wr32(tls_slot(i), A(1)); ret(c, 2, i < 64); }
static void FlsFree(KCpu* c) { ret(c, 1, 1); }

// ------------------------------------------------------------------ more of KERNEL32 (Unreal Engine 2 games)
// strings
// the lstr* functions take strings of any length (WWF With Authority!'s card scripts run past 10 KB)
static void lstrlenA(KCpu* c) { ret(c, 1, A(0) ? (uint32_t)strnlen((const char*)KMEM + A(0), GSTR_ALL) : 0); }
static int ci_cmp(const std::string& a, const std::string& b) {
    for (size_t k = 0;; ++k) {
        int x = k < a.size() ? tolower((unsigned char)a[k]) : 0, y = k < b.size() ? tolower((unsigned char)b[k]) : 0;
        if (x != y || !x) return x - y;
    }
}
static void lstrcmpiA(KCpu* c) { int r = ci_cmp(gstr(A(0), GSTR_ALL), gstr(A(1), GSTR_ALL)); ret(c, 2, (uint32_t)(r < 0 ? -1 : r > 0)); }
static void lstrcmpiW(KCpu* c) { int r = ci_cmp(gwstr_utf8(A(0)), gwstr_utf8(A(1))); ret(c, 2, (uint32_t)(r < 0 ? -1 : r > 0)); }
static void CompareStringA(KCpu* c) {   // (lcid, flags, s1, n1, s2, n2): 1 less, 2 equal, 3 greater
    int32_t n1 = (int32_t)A(3), n2 = (int32_t)A(5);
    std::string a = n1 < 0 ? gstr(A(2)) : std::string((const char*)KMEM + A(2), (size_t)n1);
    std::string b = n2 < 0 ? gstr(A(4)) : std::string((const char*)KMEM + A(4), (size_t)n2);
    int r = (A(1) & 1) ? ci_cmp(a, b) : a.compare(b);
    ret(c, 6, r < 0 ? 1 : r == 0 ? 2 : 3);
}
static void GetStringTypeA(KCpu* c) {   // (lcid, CT_CTYPE1, src, n, out)
    int32_t n = (int32_t)A(3);
    std::string s = n < 0 ? gstr(A(2)) + std::string(1, '\0') : std::string((const char*)KMEM + A(2), (size_t)n);
    for (size_t k = 0; k < s.size(); ++k) {
        unsigned char ch = (unsigned char)s[k];
        uint16_t t = 0;
        if (isupper(ch)) t |= 0x001; if (islower(ch)) t |= 0x002; if (isdigit(ch)) t |= 0x004; if (isspace(ch)) t |= 0x008;
        if (ispunct(ch)) t |= 0x010; if (iscntrl(ch)) t |= 0x020; if (ch == ' ') t |= 0x040; if (isxdigit(ch)) t |= 0x080;
        if (isalpha(ch)) t |= 0x100;
        wr16(A(4) + 2 * (uint32_t)k, t);
    }
    ret(c, 5, 1);
}
static void LCMapStringA(KCpu* c) {   // (lcid, flags, src, n, dst, dn)
    int32_t n = (int32_t)A(3);
    std::string s = n < 0 ? gstr(A(2)) + std::string(1, '\0') : std::string((const char*)KMEM + A(2), (size_t)n);
    for (auto& ch : s) {
        if (A(1) & 0x100) ch = (char)tolower((unsigned char)ch);
        if (A(1) & 0x200) ch = (char)toupper((unsigned char)ch);
    }
    if (!A(5)) { ret(c, 6, (uint32_t)s.size()); return; }
    uint32_t m = std::min<uint32_t>((uint32_t)s.size(), A(5));
    memcpy(KMEM + A(4), s.data(), m);
    ret(c, 6, m);
}
static void IsDBCSLeadByteEx(KCpu* c) { ret(c, 2, 0); }
static void MulDiv(KCpu* c) {
    int32_t d = (int32_t)A(2);
    ret(c, 3, d ? (uint32_t)(int32_t)(((int64_t)(int32_t)A(0) * (int32_t)A(1) + (d / 2)) / d) : 0xFFFFFFFFu);
}
static void GetCommandLineW(KCpu* c) {
    if (!g_proc.cmdline_w) {
        std::string a = gstr(g_proc.cmdline_a);
        g_proc.cmdline_w = galloc(2 * (uint32_t)a.size() + 2, true);
        gputws(g_proc.cmdline_w, std::u16string(a.begin(), a.end()));
    }
    ret(c, 0, g_proc.cmdline_w);
}
// environment: empty
static void GetEnvironmentVariableA(KCpu* c) { set_last_error(203); ret(c, 3, 0); }
static void GetEnvironmentStrings(KCpu* c) { static uint32_t e = 0; if (!e) e = galloc(4, true); ret(c, 0, e); }
static void FreeEnvironmentStringsA(KCpu* c) { ret(c, 1, 1); }
static void SetEnvironmentVariableW(KCpu* c) { ret(c, 2, 1); }

// sync
static void CreateEventW(KCpu* c) { CreateEventA(c); }
static void OpenEventW(KCpu* c) { set_last_error(2); ret(c, 3, 0); }
static void CreateMutexW(KCpu* c) { CreateMutexA(c); }
static void ReleaseMutex(KCpu* c) {
    auto* m = dynamic_cast<MutexObj*>(handle_get(A(0)));
    if (!m) { set_last_error(6); ret(c, 1, 0); return; }
    if (!m->unlock()) {
        static std::atomic<int> n{0};
        if (++n <= 5) log("ReleaseMutex(%X) by a thread that doesn't own it: refused, as on Windows (caller %08X)", A(0), rd32(c->esp));
        set_last_error(288);   // ERROR_NOT_OWNER
        ret(c, 1, 0);
        return;
    }
    ret(c, 1, 1);
}
static void WaitForSingleObjectEx(KCpu* c) {   // (handle, ms, alertable)
    if (A(2) && run_apcs(c)) { ret(c, 3, 0xC0); return; }   // WAIT_IO_COMPLETION
    KObject* o = handle_get(A(0));
    if (!o) { ret(c, 3, 0xFFFFFFFFu); return; }
    ret(c, 3, o->wait(A(1)) ? 0 : 0x102);
}
static void WaitForMultipleObjects(KCpu* c) {   // (count, handles, wait all, ms): polled
    uint32_t n = A(0), hs = A(1), all = A(2), ms = A(3);
    auto t0 = std::chrono::steady_clock::now();
    std::vector<bool> done(n, false);
    for (;;) {
        uint32_t got = 0;
        for (uint32_t k = 0; k < n; ++k) {
            if (done[k]) { ++got; continue; }
            KObject* o = handle_get(rd32(hs + 4 * k));
            if (o && o->wait(0)) {
                if (!all) { ret(c, 4, k); return; }
                done[k] = true;
                ++got;
            }
        }
        if (all && got == n) { ret(c, 4, 0); return; }
        if (ms != 0xFFFFFFFFu && std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(ms)) { ret(c, 4, 0x102); return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
static void InterlockedCompareExchange(KCpu* c) {
    uint32_t want = A(2);
    if (A(0) & 3) { uint32_t nv = A(1); ret(c, 3, unaligned_rmw(A(0), [want, nv](uint32_t v) { return v == want ? nv : v; })); return; }
    __atomic_compare_exchange_n((uint32_t*)(KMEM + A(0)), &want, A(1), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    ret(c, 3, want);
}
static void DuplicateHandle(KCpu* c) {
    // the "current thread" pseudo-handle becomes a handle other threads can use for this one (when they can stop it)
    if (stop_threads_on() && A(1) == 0xFFFFFFFEu && A(3)) { wr32(A(3), thread_dup_current()); ret(c, 7, 1); return; }
    if (A(3)) wr32(A(3), A(1)); ret(c, 7, 1);
}
static void GetCurrentThread(KCpu* c) { ret(c, 0, 0xFFFFFFFEu); }
static void TerminateThread(KCpu* c) { log("TerminateThread(%X) isn't supported", A(0)); ret(c, 2, 0); }
static void GetThreadContext(KCpu* c) { ret(c, 2, stop_threads_on() && thread_context(A(0), A(1)) ? 1 : 0); }
static void DisableThreadLibraryCalls(KCpu* c) { ret(c, 1, 1); }
static void SetErrorMode(KCpu* c) { ret(c, 1, 0); }

// files, wide forms and the rest
static std::string win_dir_of(uint32_t w) { return gwstr_utf8(w); }
static void put_ft(uint32_t p, time_t t) { wr64(p, (uint64_t)t * 10000000ull + 116444736000000000ull); }
static bool stat_win(const std::string& n, struct stat& st) {
    std::string hp = host_path(n);
    if (hp.empty()) return false;
    // files in the (read-only) game folder: each stat() of the phone's shared storage is slow, so keep them
    if (hp.rfind(g_proc.game_dir, 0) == 0) {
        static std::unordered_map<std::string, struct stat> cache;
        static std::mutex mu;
        {
            std::lock_guard<std::mutex> lk(mu);
            auto it = cache.find(hp);
            if (it != cache.end()) { st = it->second; return true; }
        }
        if (stat(hp.c_str(), &st) != 0) return false;
        std::lock_guard<std::mutex> lk(mu);
        cache[hp] = st;
        return true;
    }
    return stat(hp.c_str(), &st) == 0;
}
static void GetFileAttributesW(KCpu* c) {
    struct stat st;
    if (g_trace_imports) log("GetFileAttributesW(\"%s\") -> %s", gwstr_utf8(A(0)).c_str(), stat_win(gwstr_utf8(A(0)), st) ? "found" : "missing");
    if (!stat_win(gwstr_utf8(A(0)), st)) { set_last_error(2); ret(c, 1, 0xFFFFFFFFu); return; }
    ret(c, 1, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
}
static void file_attr_data(KCpu* c, const std::string& n) {   // WIN32_FILE_ATTRIBUTE_DATA
    struct stat st;
    if (!stat_win(n, st)) { set_last_error(2); ret(c, 3, 0); return; }
    uint32_t p = A(2);
    wr32(p, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
    put_ft(p + 4, st.st_mtime); put_ft(p + 12, st.st_mtime); put_ft(p + 20, st.st_mtime);
    wr32(p + 28, (uint32_t)((uint64_t)st.st_size >> 32)); wr32(p + 32, (uint32_t)st.st_size);
    ret(c, 3, 1);
}
static void GetFileAttributesExA(KCpu* c) { file_attr_data(c, gstr(A(0))); }
static void GetFileAttributesExW(KCpu* c) { file_attr_data(c, gwstr_utf8(A(0))); }
static void SetFileAttributesA(KCpu* c) { ret(c, 2, 1); }
static void SetFileAttributesW(KCpu* c) { ret(c, 2, 1); }
static void GetFileInformationByHandle(KCpu* c) {
    FileObj* f = fobj(A(0));
    struct stat st{};
    if (!f || f->std_kind || fstat(f->fd, &st) != 0) { ret(c, 2, 0); return; }
    uint32_t p = A(1);
    memset(KMEM + p, 0, 52);
    wr32(p, 0x80);
    put_ft(p + 4, st.st_mtime); put_ft(p + 12, st.st_mtime); put_ft(p + 20, st.st_mtime);
    wr32(p + 28, 0x4B494C4E);
    wr32(p + 32, (uint32_t)((uint64_t)st.st_size >> 32)); wr32(p + 36, (uint32_t)st.st_size);
    wr32(p + 40, 1);
    wr32(p + 44, (uint32_t)((uint64_t)st.st_ino >> 32)); wr32(p + 48, (uint32_t)st.st_ino);
    ret(c, 2, 1);
}
static void DeleteFileW(KCpu* c) {
    std::string hp = host_path(gwstr_utf8(A(0)));
    ret(c, 1, !hp.empty() && hp.rfind(g_proc.save_dir, 0) == 0 && ::unlink(hp.c_str()) == 0);
}
static void MoveFileW(KCpu* c) {
    std::string a = host_path(gwstr_utf8(A(0))), b = host_path(gwstr_utf8(A(1)), true);
    ret(c, 2, !a.empty() && ::rename(a.c_str(), b.c_str()) == 0);
}
static bool copy_file(const std::string& from, const std::string& to, bool fail_if_exists) {
    std::string a = host_path(from);
    if (a.empty()) return false;
    std::string existing = host_path(to);
    if (fail_if_exists && !existing.empty()) return false;
    std::string b = host_path(to, true);
    int in = ::open(a.c_str(), O_RDONLY), out = ::open(b.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    bool ok = in >= 0 && out >= 0;
    char buf[65536];
    for (ssize_t n; ok && (n = ::read(in, buf, sizeof buf)) > 0;) ok = ::write(out, buf, (size_t)n) == n;
    if (in >= 0) ::close(in);
    if (out >= 0) ::close(out);
    return ok;
}
static void CopyFileA(KCpu* c) { ret(c, 3, copy_file(gstr(A(0)), gstr(A(1)), A(2) != 0)); }
static void CopyFileW(KCpu* c) { ret(c, 3, copy_file(gwstr_utf8(A(0)), gwstr_utf8(A(1)), A(2) != 0)); }
static void make_dirs(const std::string& win) {
    std::string rel = win_rel(win);
    std::lock_guard<std::mutex> lk(g_fs_mu);
    save_dirs_make(rel, true);
}
static void CreateDirectoryW(KCpu* c) { make_dirs(gwstr_utf8(A(0))); ret(c, 2, 1); }
static void remove_dir(KCpu* c, const std::string& n) {
    std::string hp = host_path(n);
    ret(c, 1, !hp.empty() && hp.rfind(g_proc.save_dir, 0) == 0 && ::rmdir(hp.c_str()) == 0);
}
static void RemoveDirectoryA(KCpu* c) { remove_dir(c, gstr(A(0))); }
static void RemoveDirectoryW(KCpu* c) { remove_dir(c, gwstr_utf8(A(0))); }
static void fill_findw(uint32_t fd, FindObj* f) {   // WIN32_FIND_DATAW
    memset(KMEM + fd, 0, 592);
    wr32(fd, f->dirs[f->pos] ? 0x10 : 0x80);
    wr32(fd + 28, (uint32_t)(f->sizes[f->pos] >> 32));
    wr32(fd + 32, (uint32_t)f->sizes[f->pos]);
    std::string n = f->names[f->pos].substr(0, 259);
    gputws(fd + 44, utf8_to_utf16(n));
}
static void FindFirstFileW(KCpu* c) {
    FindObj* f = find_first(gwstr_utf8(A(0)));
    static const bool file_log = kiln_switch("KILN_FILELOG") != nullptr;
    if (file_log) log("FindFirstFileW(\"%s\") -> %zu", gwstr_utf8(A(0)).c_str(), f ? f->names.size() : (size_t)0);
    if (!f) { ret(c, 2, 0xFFFFFFFFu); return; }
    fill_findw(A(1), f);
    ret(c, 2, handle_new(f));
}
static void FindNextFileW(KCpu* c) {
    FindObj* f = dynamic_cast<FindObj*>(handle_get(A(0)));
    if (!f || ++f->pos >= f->names.size()) { set_last_error(18); ret(c, 2, 0); return; }
    fill_findw(A(1), f);
    ret(c, 2, 1);
}
static std::string full_win(const std::string& n) {
    std::string rel = win_rel(n), full = "C:\\Game";
    // the user folders of a game that has them outside its own folder (C:\Users\...) keep their own name
    if (user_folders_outside() && rel.size() >= 6 && to_lower(rel.substr(0, 6)) == "users/") full = "C:";
    if (!rel.empty()) { full += "\\"; for (char ch : rel) full += ch == '/' ? '\\' : ch; }
    // as Windows does, a path given with a trailing separator keeps it (games compare folder prefixes)
    if (!n.empty() && (n.back() == '\\' || n.back() == '/') && full.back() != '\\') full += '\\';
    return full;
}
static void GetFullPathNameW(KCpu* c) {
    std::u16string w = utf8_to_utf16(full_win(gwstr_utf8(A(0))));
    uint32_t n = A(1), buf = A(2), part = A(3);
    static const bool file_log = kiln_switch("KILN_FILELOG") != nullptr;
    if (file_log) log("GetFullPathNameW(\"%s\", %u) -> %s", gwstr_utf8(A(0)).c_str(), n, full_win(gwstr_utf8(A(0))).c_str());
    if (w.size() + 1 > n) { ret(c, 4, (uint32_t)w.size() + 1); return; }
    gputws(buf, w);
    if (part) wr32(part, buf + 2 * (uint32_t)(w.rfind(u'\\') + 1));
    ret(c, 4, (uint32_t)w.size());
}
static void GetCurrentDirectoryW(KCpu* c) {
    std::u16string w = utf8_to_utf16(g_cwd_win);
    if (w.size() + 1 > A(0)) { ret(c, 2, (uint32_t)w.size() + 1); return; }
    gputws(A(1), w);
    ret(c, 2, (uint32_t)w.size());
}
static void SetCurrentDirectoryW(KCpu* c) { g_cwd_win = full_win(gwstr_utf8(A(0))); ret(c, 1, 1); }
static void LockFile(KCpu* c) { ret(c, 5, 1); }
static void UnlockFile(KCpu* c) { ret(c, 5, 1); }
static void LockFileEx(KCpu* c) { ret(c, 6, 1); }
static void UnlockFileEx(KCpu* c) { ret(c, 5, 1); }
static void GetTempPathA(KCpu* c) {
    make_dirs("C:\\Game\\Temp");
    std::string t = "C:\\Game\\Temp\\";
    if (t.size() + 1 > A(0)) { ret(c, 2, (uint32_t)t.size() + 1); return; }
    gputs(A(1), t);
    ret(c, 2, (uint32_t)t.size());
}
static void GetTempFileNameA(KCpu* c) {   // (dir, prefix, unique, out)
    static std::atomic<uint32_t> n{1};
    char b[32];
    uint32_t u = A(2) ? A(2) : n++;
    snprintf(b, sizeof b, "%.3s%04X.tmp", gstr(A(1)).c_str(), u & 0xFFFF);
    std::string d = gstr(A(0));
    if (!d.empty() && d.back() != '\\') d += "\\";
    gputs(A(3), d + b);
    ret(c, 4, u);
}
static void GetDiskFreeSpaceA(KCpu* c) {
    if (A(1)) wr32(A(1), 8); if (A(2)) wr32(A(2), 512); if (A(3)) wr32(A(3), 0x40000); if (A(4)) wr32(A(4), 0x70000);   // 1 GB free of 1.75: games of its time count the bytes in 32 bits
    ret(c, 5, 1);
}
static void GetDiskFreeSpaceExW(KCpu* c) {
    uint64_t v = 8ull << 30;
    if (A(1)) wr64(A(1), v); if (A(2)) wr64(A(2), v * 2); if (A(3)) wr64(A(3), v);
    ret(c, 4, 1);
}
// A game added from its CD image has the disc's files in its folder, and any drive letter leads there: D: is the CD drive.
static bool has_cd() { static const bool b = ::access((g_proc.game_dir + "/cdda.toc").c_str(), F_OK) == 0; return b; }
static uint32_t drive_type(uint32_t letter) { return has_cd() && (letter | 0x20) == 'd' ? 5 : 3; }   // DRIVE_CDROM, DRIVE_FIXED
static void GetDriveTypeA(KCpu* c) { ret(c, 1, drive_type(A(0) ? rd8(A(0)) : 'c')); }
static void GetDriveTypeW(KCpu* c) { ret(c, 1, drive_type(A(0) ? rd8(A(0)) : 'c')); }
static void GetLogicalDrives(KCpu* c) { ret(c, 0, has_cd() ? 12 : 4); }   // C:, and D: with a CD
static void GetVolumeInformationA(KCpu* c) {
    if (A(1) && A(2)) gputs(A(1), "GAME");
    if (A(3)) wr32(A(3), 0x4B494C4E);
    if (A(4)) wr32(A(4), 255);
    if (A(5)) wr32(A(5), 0x3);
    if (A(6) && A(7)) gputs(A(6), "NTFS");
    ret(c, 8, 1);
}
static void put_dir(KCpu* c, const std::string& d, bool wide) {
    if (d.size() + 1 > A(1)) { ret(c, 2, (uint32_t)d.size() + 1); return; }
    if (wide) gputws(A(0), utf8_to_utf16(d)); else gputs(A(0), d);
    ret(c, 2, (uint32_t)d.size());
}
static void GetSystemDirectoryA(KCpu* c) { put_dir(c, "C:\\Windows\\System32", false); }
static void GetSystemDirectoryW(KCpu* c) { put_dir(c, "C:\\Windows\\System32", true); }
static void GetWindowsDirectoryA(KCpu* c) { put_dir(c, "C:\\Windows", false); }
static void GetWindowsDirectoryW(KCpu* c) { put_dir(c, "C:\\Windows", true); }

// memory: everything is readable and writable; reserving and committing both allocate. Blocks start on 64 KB
// boundaries, Windows' allocation granularity (allocators such as Unreal's find a block's records from its top bits).
static std::mutex g_va_mu;
static std::unordered_map<uint32_t, uint32_t> g_va_blocks;   // aligned address -> heap block
static void VirtualAlloc(KCpu* c) {   // (addr, size, type, protect)
    uint32_t want = A(0), size = A(1);
    if (want) { ret(c, 4, want); return; }   // committing part of a reservation made earlier
    uint32_t raw = galloc(((size + 0xFFFFu) & ~0xFFFFu) + 0x10000, true);
    if (!raw) { set_last_error(8); ret(c, 4, 0); return; }
    uint32_t p = (raw + 0xFFFFu) & ~0xFFFFu;
    { std::lock_guard<std::mutex> lk(g_va_mu); g_va_blocks[p] = raw; }
    ret(c, 4, p);
}
static void VirtualFree(KCpu* c) {
    if (A(2) & 0x8000) {   // MEM_RELEASE
        std::lock_guard<std::mutex> lk(g_va_mu);
        auto it = g_va_blocks.find(A(0));
        if (it != g_va_blocks.end()) { gfree(it->second); g_va_blocks.erase(it); }
    }
    ret(c, 3, 1);
}
static void VirtualProtect(KCpu* c) { if (A(3)) wr32(A(3), 0x04); ret(c, 4, 1); }
static void VirtualQuery(KCpu* c) {   // MEMORY_BASIC_INFORMATION
    uint32_t a = A(0) & ~0xFFFu, p = A(1);
    if (!p || A(2) < 28) { ret(c, 3, 0); return; }
    wr32(p, a); wr32(p + 4, a); wr32(p + 8, 0x04); wr32(p + 12, 0x1000);
    wr32(p + 16, 0x1000); wr32(p + 20, 0x04); wr32(p + 24, 0x20000);
    // inside the calling thread's own stack: one region from that page to the stack's top (a garbage collector
    // finds where the stack ends this way)
    if (c->fs_base) {
        uint32_t top = rd32(c->fs_base + 4), low = rd32(c->fs_base + 8);
        if (low < top && a >= low && a < top) { wr32(p + 4, low); wr32(p + 12, top - a); }
    }
    ret(c, 3, 28);
}
static void GlobalAlloc(KCpu* c) { ret(c, 2, galloc(A(1) ? A(1) : 1, (A(0) & 0x40) != 0)); }
static void GlobalLock(KCpu* c) { ret(c, 1, A(0)); }
static void GlobalHandle(KCpu* c) { ret(c, 1, A(0)); }   // (a block is its own handle here)
static void GlobalUnlock(KCpu* c) { ret(c, 1, 1); }
static void LocalFree(KCpu* c) { gfree(A(0)); ret(c, 1, 0); }
static void GlobalMemoryStatus(KCpu* c) {   // MEMORYSTATUS
    uint32_t p = A(0);
    wr32(p, 32); wr32(p + 4, 30);
    wr32(p + 8, 1024u << 20); wr32(p + 12, 768u << 20);
    wr32(p + 16, 2047u << 20); wr32(p + 20, 1536u << 20);
    wr32(p + 24, 2047u << 20); wr32(p + 28, 1536u << 20);
    ret(c, 1, 0);
}
static void GetProcessWorkingSetSize(KCpu* c) { if (A(1)) wr32(A(1), 64u << 20); if (A(2)) wr32(A(2), 512u << 20); ret(c, 3, 1); }
static void HeapCompact(KCpu* c) { ret(c, 2, 0x100000); }
static void HeapValidate(KCpu* c) { ret(c, 3, 1); }
static void HeapWalk(KCpu* c) { set_last_error(259); ret(c, 2, 0); }
static void IsBadReadPtr(KCpu* c) { ret(c, 2, A(0) < 0x10000); }
static void IsBadWritePtr(KCpu* c) { ret(c, 2, A(0) < 0x10000); }
static void IsBadCodePtr(KCpu* c) { ret(c, 1, A(0) < 0x10000); }
// file mappings: memory backed by the page file (a file's own mapping is read once)
struct MappingObj : KObject { uint32_t mem = 0, size = 0; };
static void CreateFileMappingA(KCpu* c) {   // (file, sa, protect, size high, size low, name)
    MappingObj* m = new MappingObj();
    m->size = A(4);
    FileObj* f = A(0) != 0xFFFFFFFFu ? fobj(A(0)) : nullptr;
    struct stat st{};
    if (f && !f->std_kind && fstat(f->fd, &st) == 0 && !m->size) m->size = (uint32_t)st.st_size;
    m->mem = galloc(m->size ? m->size : 1, true);
    if (f && !f->std_kind) { off_t at = lseek(f->fd, 0, SEEK_CUR); (void)!pread(f->fd, KMEM + m->mem, m->size, 0); lseek(f->fd, at, SEEK_SET); }
    ret(c, 6, handle_new(m));
}
static void MapViewOfFile(KCpu* c) {   // (mapping, access, offset high, offset low, size)
    auto* m = dynamic_cast<MappingObj*>(handle_get(A(0)));
    ret(c, 5, m ? m->mem + A(3) : 0);
}
static void UnmapViewOfFile(KCpu* c) { ret(c, 1, 1); }

// time
static void put_systemtime(uint32_t p, const struct tm& t, int ms) {
    wr16(p, (uint16_t)(t.tm_year + 1900)); wr16(p + 2, (uint16_t)(t.tm_mon + 1)); wr16(p + 4, (uint16_t)t.tm_wday);
    wr16(p + 6, (uint16_t)t.tm_mday); wr16(p + 8, (uint16_t)t.tm_hour); wr16(p + 10, (uint16_t)t.tm_min);
    wr16(p + 12, (uint16_t)t.tm_sec); wr16(p + 14, (uint16_t)ms);
}
static void get_time(KCpu* c, bool local) {
    auto now = std::chrono::system_clock::now();
    time_t t = std::chrono::system_clock::to_time_t(now);
    int ms = (int)(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
    struct tm v;
    if (local) localtime_r(&t, &v); else gmtime_r(&t, &v);
    put_systemtime(A(0), v, ms);
    ret(c, 1, 0);
}
static void GetLocalTime(KCpu* c) { get_time(c, true); }
static void GetSystemTime(KCpu* c) { get_time(c, false); }
static void SetLocalTime(KCpu* c) { ret(c, 1, 0); }
static void SystemTimeToFileTime(KCpu* c) {
    uint32_t p = A(0);
    struct tm v{};
    v.tm_year = rd16(p) - 1900; v.tm_mon = rd16(p + 2) - 1; v.tm_mday = rd16(p + 6);
    v.tm_hour = rd16(p + 8); v.tm_min = rd16(p + 10); v.tm_sec = rd16(p + 12);
    time_t t = timegm(&v);
    wr64(A(1), (uint64_t)t * 10000000ull + 116444736000000000ull + (uint64_t)rd16(p + 14) * 10000ull);
    ret(c, 2, 1);
}
static void LocalFileTimeToFileTime(KCpu* c) { wr64(A(1), rd64(A(0))); ret(c, 2, 1); }
static void date_time_format(KCpu* c, bool date) {   // (lcid, flags, systemtime or null, format, out, n)
    struct tm v{};
    if (A(2)) {
        uint32_t p = A(2);
        v.tm_year = rd16(p) - 1900; v.tm_mon = rd16(p + 2) - 1; v.tm_mday = rd16(p + 6);
        v.tm_hour = rd16(p + 8); v.tm_min = rd16(p + 10); v.tm_sec = rd16(p + 12);
    } else { time_t t = time(nullptr); localtime_r(&t, &v); }
    char b[64];
    strftime(b, sizeof b, date ? "%d/%m/%Y" : "%H:%M:%S", &v);
    std::string s = b;
    if (!A(5)) { ret(c, 6, (uint32_t)s.size() + 1); return; }
    if (s.size() + 1 > A(5)) { ret(c, 6, 0); return; }
    gputs(A(4), s);
    ret(c, 6, (uint32_t)s.size() + 1);
}
static void GetDateFormatA(KCpu* c) { date_time_format(c, true); }
static void GetTimeFormatA(KCpu* c) { date_time_format(c, false); }

// process and system
static void CreateProcessA(KCpu* c) { log("CreateProcessA(%s) isn't supported", A(1) ? gstr(A(1)).c_str() : ""); set_last_error(2); ret(c, 10, 0); }
static void CreateProcessW(KCpu* c) { log("CreateProcessW(%s) isn't supported", A(1) ? gwstr_utf8(A(1)).c_str() : ""); set_last_error(2); ret(c, 10, 0); }
static void GetExitCodeProcess(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 2, 1); }
static void GetStartupInfoA(KCpu* c) { memset(KMEM + A(0), 0, 68); wr32(A(0), 68); ret(c, 1, 0); }
static void GetVersion(KCpu* c) { ret(c, 0, 0x1DB10106); }   // 6.1 build 7601
static void GetVersionExW(KCpu* c) {
    uint32_t p = A(0);
    wr32(p + 4, 6); wr32(p + 8, 1); wr32(p + 12, 7601); wr32(p + 16, 2);
    gputws(p + 20, u"Service Pack 1");
    ret(c, 1, 1);
}
static void computer_name(KCpu* c, bool wide) {
    std::string n = "POCKETKILN";
    if (A(1) && rd32(A(1)) <= n.size()) { wr32(A(1), (uint32_t)n.size() + 1); set_last_error(111); ret(c, 2, 0); return; }
    if (wide) gputws(A(0), utf8_to_utf16(n)); else gputs(A(0), n);
    if (A(1)) wr32(A(1), (uint32_t)n.size());
    ret(c, 2, 1);
}
static void GetComputerNameA(KCpu* c) { computer_name(c, false); }
static void GetComputerNameW(KCpu* c) { computer_name(c, true); }
static void GetSystemDefaultLangID(KCpu* c) { ret(c, 0, 0x0409); }
static void FormatMessageA(KCpu* c) { ret(c, 7, 0); }
static void FormatMessageW(KCpu* c) { ret(c, 7, 0); }
static void Beep(KCpu* c) { ret(c, 2, 1); }
static void DebugBreak(KCpu* c) { log("DebugBreak"); ret(c, 0, 0); }
// Resources of the game's exe and DLLs, from their mapped images: an HRSRC is the guest address of the resource's
// IMAGE_RESOURCE_DATA_ENTRY, and LoadResource hands back the data's address
static uint32_t res_module(uint32_t h) {
    uint32_t b = h ? h : g_proc.image_base;
    return b && rd16(b) == 0x5A4Du ? b : 0;   // "MZ": one of the game's own modules (the bytes after it vary: Delphi's linker writes "MZP")
}
// a name or type: an integer id (<= 0xFFFF) or a string, compared as Windows does (case-insensitive)
static bool res_entry_matches(uint32_t root, uint32_t entry, uint32_t want, bool wide) {
    uint32_t name = rd32(entry);
    if (want <= 0xFFFF) return !(name & 0x80000000u) && (name & 0xFFFF) == want;
    std::string w = wide ? gwstr_utf8(want) : gstr(want);
    if (!w.empty() && w[0] == '#') {   // "#123" is the id 123 (Avernum 3 names its sounds so)
        uint32_t id = (uint32_t)strtoul(w.c_str() + 1, nullptr, 10);
        return !(name & 0x80000000u) && (name & 0xFFFF) == id;
    }
    if (!(name & 0x80000000u)) return false;
    uint32_t sp = root + (name & 0x7FFFFFFFu);
    uint32_t len = rd32(sp) & 0xFFFF;
    if (w.size() != len) return false;
    for (uint32_t k = 0; k < len; ++k) {
        uint32_t ch = rd32(sp + 2 + 2 * k) & 0xFFFF;
        if (toupper((int)ch) != toupper((unsigned char)w[k])) return false;
    }
    return true;
}
static uint32_t res_find(uint32_t module, uint32_t name, uint32_t type, bool wide) {
    uint32_t base = res_module(module);
    if (!base) return 0;
    uint32_t pe = base + rd32(base + 0x3C);
    uint32_t rva = rd32(pe + 24 + 96 + 2 * 8);
    if (!rva) return 0;
    uint32_t root = base + rva;
    // a directory's entries: after its 16-byte header, the named entries then the id entries, 8 bytes each
    auto find_in = [&](uint32_t dir, uint32_t want, bool any) -> uint32_t {
        uint32_t n = (rd32(dir + 12) & 0xFFFF) + (rd32(dir + 12) >> 16);
        for (uint32_t k = 0; k < n; ++k) {
            uint32_t e = dir + 16 + 8 * k;
            if (any || res_entry_matches(root, e, want, wide)) return rd32(e + 4);
        }
        return 0xFFFFFFFFu;
    };
    uint32_t t = find_in(root, type, false);
    if (t == 0xFFFFFFFFu || !(t & 0x80000000u)) return 0;
    uint32_t n = find_in(root + (t & 0x7FFFFFFFu), name, false);
    if (n == 0xFFFFFFFFu || !(n & 0x80000000u)) return 0;
    uint32_t l = find_in(root + (n & 0x7FFFFFFFu), 0, true);   // the first language
    if (l == 0xFFFFFFFFu || (l & 0x80000000u)) return 0;
    return root + l;
}
uint32_t resource_find(uint32_t module, uint32_t name, uint32_t type) { return res_find(module, name, type, false); }
uint32_t resource_data(uint32_t module, uint32_t hrsrc, uint32_t* size) {
    uint32_t base = res_module(module);
    if (size) *size = hrsrc ? rd32(hrsrc + 4) : 0;
    return base && hrsrc ? base + rd32(hrsrc) : 0;
}
static void FindResourceA(KCpu* c) {
    uint32_t r = res_find(A(0), A(1), A(2), false);
    if (!r) {
        set_last_error(1814);
        static int n = 0;
        if (n++ < 20) log("FindResourceA(%X, %s, %s): not found", A(0), A(1) > 0xFFFF ? gstr(A(1)).c_str() : std::to_string(A(1)).c_str(),
                          A(2) > 0xFFFF ? gstr(A(2)).c_str() : std::to_string(A(2)).c_str());
    }
    ret(c, 3, r);
}
static void FindResourceW(KCpu* c) {
    uint32_t r = res_find(A(0), A(1), A(2), true);
    if (!r) {
        set_last_error(1814);
        static int n = 0;
        if (n++ < 20) log("FindResourceW(%X, %s, %s): not found", A(0), A(1) > 0xFFFF ? gwstr_utf8(A(1)).c_str() : std::to_string(A(1)).c_str(),
                          A(2) > 0xFFFF ? gwstr_utf8(A(2)).c_str() : std::to_string(A(2)).c_str());
    }
    ret(c, 3, r);
}
static void LoadResource(KCpu* c) {   // (module, HRSRC) -> the data
    uint32_t base = res_module(A(0));
    ret(c, 2, base && A(1) ? base + rd32(A(1)) : 0);
}
static void LockResource(KCpu* c) { ret(c, 1, A(0)); }
static void FreeResource(KCpu* c) { ret(c, 1, 0); }
static void SizeofResource(KCpu* c) { ret(c, 2, A(1) ? rd32(A(1) + 4) : 0); }
static std::atomic<uint32_t> g_atoms{0xC000};
static void GlobalAddAtomW(KCpu* c) { ret(c, 1, g_atoms++); }
static void GlobalDeleteAtom(KCpu* c) { ret(c, 1, 0); }
static void CreatePipe(KCpu* c) { ret(c, 4, 0); }
static void PeekNamedPipe(KCpu* c) { ret(c, 6, 0); }
static void SetHandleInformation(KCpu* c) { ret(c, 3, 1); }
// console (the dedicated server's; the game has none)
static void GetConsoleOutputCP(KCpu* c) { ret(c, 0, 437); }
static void GetNumberOfConsoleInputEvents(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 2, 1); }
static void PeekConsoleInputA(KCpu* c) { if (A(3)) wr32(A(3), 0); ret(c, 4, 1); }
static void ReadConsoleA(KCpu* c) { if (A(3)) wr32(A(3), 0); ret(c, 5, 0); }
static void ReadConsoleW(KCpu* c) { if (A(3)) wr32(A(3), 0); ret(c, 5, 0); }
static void ReadConsoleInputA(KCpu* c) { if (A(3)) wr32(A(3), 0); ret(c, 4, 0); }
static void ReadConsoleInputW(KCpu* c) { if (A(3)) wr32(A(3), 0); ret(c, 4, 0); }
static void SetConsoleCtrlHandler(KCpu* c) { ret(c, 2, 1); }
static void SetConsoleMode(KCpu* c) { ret(c, 2, 1); }
static void WriteConsoleA(KCpu* c) { log("console: %.*s", (int)A(2), (const char*)(KMEM + A(1))); if (A(3)) wr32(A(3), A(2)); ret(c, 5, 1); }

void register_kernel32_more() {
#define R(n) reg_import("kernel32.dll", #n, n)
    R(lstrlenA); R(lstrcmpiA); R(lstrcmpiW); R(CompareStringA); R(GetStringTypeA); R(LCMapStringA); R(IsDBCSLeadByteEx); R(MulDiv);
    R(GetCommandLineW); R(GetEnvironmentVariableA); R(GetEnvironmentStrings); R(FreeEnvironmentStringsA); R(SetEnvironmentVariableW);
    R(CreateEventW); R(OpenEventW); R(CreateMutexW); R(ReleaseMutex); R(WaitForSingleObjectEx); R(WaitForMultipleObjects);
    R(InterlockedCompareExchange); R(DuplicateHandle); R(GetCurrentThread); R(TerminateThread); R(GetThreadContext);
    R(DisableThreadLibraryCalls); R(SetErrorMode);
    R(GetFileAttributesW); R(GetFileAttributesExA); R(GetFileAttributesExW); R(SetFileAttributesA); R(SetFileAttributesW);
    R(GetFileInformationByHandle); R(DeleteFileW); R(MoveFileW); R(CopyFileA); R(CopyFileW); R(CreateDirectoryW);
    R(RemoveDirectoryA); R(RemoveDirectoryW); R(FindFirstFileW); R(FindNextFileW); R(GetFullPathNameW);
    R(GetCurrentDirectoryW); R(SetCurrentDirectoryW); R(LockFile); R(UnlockFile); R(LockFileEx); R(UnlockFileEx);
    R(_lopen); R(_lcreat); R(_lread); R(_lwrite); R(_llseek); R(_lclose); R(OpenFile);
    reg_import("kernel32.dll", "_hread", _lread);
    reg_import("kernel32.dll", "_hwrite", _lwrite);
    R(GetTempPathA); R(GetTempFileNameA); R(GetDiskFreeSpaceA); R(GetDiskFreeSpaceExW); R(GetDriveTypeA); R(GetDriveTypeW);
    R(GetLogicalDrives); R(GetVolumeInformationA); R(GetSystemDirectoryA); R(GetSystemDirectoryW); R(GetWindowsDirectoryA);
    R(GetWindowsDirectoryW);
    R(VirtualAlloc); R(VirtualFree); R(VirtualProtect); R(VirtualQuery); R(GlobalAlloc); R(GlobalLock); R(GlobalUnlock);
    R(LocalFree); R(GlobalMemoryStatus); R(GetProcessWorkingSetSize); R(HeapCompact); R(HeapValidate); R(HeapWalk);
    R(IsBadReadPtr); R(IsBadWritePtr); R(IsBadCodePtr); R(CreateFileMappingA); R(MapViewOfFile); R(UnmapViewOfFile);
    R(GetLocalTime); R(GetSystemTime); R(SetLocalTime); R(SystemTimeToFileTime); R(LocalFileTimeToFileTime);
    R(GetDateFormatA); R(GetTimeFormatA);
    R(CreateProcessA); R(CreateProcessW); R(GetExitCodeProcess); R(GetStartupInfoA); R(GetVersion); R(GetVersionExW);
    R(GetComputerNameA); R(GetComputerNameW); R(GetSystemDefaultLangID); R(FormatMessageA); R(FormatMessageW);
    R(Beep); R(DebugBreak); R(FreeResource); R(FindResourceA); R(LoadResource); R(LockResource); R(GlobalAddAtomW); R(GlobalDeleteAtom);
    R(CreatePipe); R(PeekNamedPipe); R(SetHandleInformation);
    R(GetConsoleOutputCP); R(GetNumberOfConsoleInputEvents); R(PeekConsoleInputA); R(ReadConsoleA); R(ReadConsoleW);
    R(ReadConsoleInputA); R(ReadConsoleInputW); R(SetConsoleCtrlHandler); R(SetConsoleMode); R(WriteConsoleA);
#undef R
}

// ------------------------------------------------------------------ more of KERNEL32 (Devil May Cry 4 Special Edition)
static void MoveFileExW(KCpu* c) {   // (from, to, flags): a rename, replacing the target
    std::string from = host_path(gwstr_utf8(A(0))), to = A(1) ? host_path(gwstr_utf8(A(1)), true) : "";
    bool ok = to.empty() ? ::unlink(from.c_str()) == 0 : ::rename(from.c_str(), to.c_str()) == 0;
    if (!ok) set_last_error(2);
    ret(c, 3, ok ? 1 : 0);
}
static void GetDiskFreeSpaceExA(KCpu* c) {   // (dir, free to caller, total, free): plenty, as 64-bit values
    const uint64_t free_ = 64ull << 30, total = 256ull << 30;
    for (int k = 1; k <= 3; ++k) if (A(k)) { uint64_t v = k == 2 ? total : free_; wr32(A(k), (uint32_t)v); wr32(A(k) + 4, (uint32_t)(v >> 32)); }
    ret(c, 4, 1);
}
static void lstrcpyA(KCpu* c) { gputs(A(0), gstr(A(1), GSTR_ALL)); ret(c, 2, A(0)); }
static void lstrcpynA(KCpu* c) {   // (dst, src, n): at most n - 1 characters and the NUL
    int n = (int32_t)A(2);
    if (n <= 0 || !A(0)) { ret(c, 3, A(0)); return; }
    std::string v = A(1) ? gstr(A(1), (size_t)(n - 1)) : std::string();
    gputs(A(0), v);
    ret(c, 3, A(0));
}
static void lstrcmpA(KCpu* c) {
    std::string a = A(0) ? gstr(A(0), GSTR_ALL) : std::string(), b = A(1) ? gstr(A(1), GSTR_ALL) : std::string();
    int r = strcmp(a.c_str(), b.c_str());
    ret(c, 2, (uint32_t)(r < 0 ? -1 : r > 0));
}
static void ExpandEnvironmentStringsA(KCpu* c) {   // (src, dst, size): no variables to expand here
    std::string s = gstr(A(0));
    if (A(1) && A(2) > s.size()) gputs(A(1), s);
    ret(c, 3, (uint32_t)s.size() + 1);
}
static void GetUserDefaultLangID(KCpu* c) { ret(c, 0, 0x409); }
static void AreFileApisANSI(KCpu* c) { ret(c, 0, 1); }
static void SetFilePointerEx(KCpu* c) {   // (file, distance low, distance high, LARGE_INTEGER* new position, method)
    FileObj* f = fobj(A(0));
    int64_t dist = (int64_t)(((uint64_t)A(2) << 32) | A(1));
    uint32_t out = A(3), method = A(4);
    if (!f || f->std_kind) { set_last_error(6); ret(c, 5, 0); return; }
    int64_t r;
    if (f->map) {
        int64_t base = method == 0 ? 0 : method == 1 ? (int64_t)f->pos : (int64_t)f->size;
        r = base + dist;
        if (r < 0) { set_last_error(131); ret(c, 5, 0); return; }
        f->pos = (uint64_t)r;
    } else {
        r = lseek(f->fd, dist, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
        if (r < 0) { set_last_error(errno == EINVAL ? 131 : 6); ret(c, 5, 0); return; }
    }
    if (out) { wr32(out, (uint32_t)r); wr32(out + 4, (uint32_t)((uint64_t)r >> 32)); }
    ret(c, 5, 1);
}
static void GetModuleHandleExW(KCpu* c) {   // (flags, name or address, HMODULE*)
    uint32_t flags = A(0), h;
    if (flags & 4) h = g_proc.image_base;   // FROM_ADDRESS: code asking which module it's in (the exe here)
    else h = A(1) ? load_module(gwstr_utf8(A(1))) : g_proc.image_base;
    if (A(2)) wr32(A(2), h);
    ret(c, 3, h ? 1 : 0);
}
static void GetModuleFileNameExA(KCpu* c) {   // (process, module, buffer, size): this process's
    std::string p = module_win_path(A(1));
    uint32_t n = A(3);
    std::string t = p.substr(0, n ? n - 1 : 0);
    gputs(A(2), t);
    ret(c, 4, (uint32_t)t.size());
}
// ReadFileEx: an overlapped read whose completion routine runs on the reading thread, at its next alertable wait
// (SleepEx or WaitFor...Ex with alertable set). The read itself is done at once; only the routine waits.
struct Apc { uint32_t fn, a0, a1, a2; };
static thread_local std::vector<Apc> t_apcs;
bool run_apcs(KCpu* c) {   // runs the thread's queued completion routines; true if there were any
    if (t_apcs.empty()) return false;
    std::vector<Apc> q;
    q.swap(t_apcs);
    for (auto& a : q) call_guest(c, a.fn, {a.a0, a.a1, a.a2}, false);
    return true;
}
static void ReadFileEx(KCpu* c) {   // (file, buffer, bytes, OVERLAPPED*, completion routine)
    FileObj* f = fobj(A(0));
    uint32_t buf = A(1), n = A(2), ovl = A(3), fn = A(4);
    if (!f || f->std_kind || !ovl) { set_last_error(6); ret(c, 5, 0); return; }
    uint64_t off = rd32(ovl + 8) | (uint64_t)rd32(ovl + 12) << 32;
    uint64_t got = 0;
    if (f->map) {
        got = off < f->size ? std::min<uint64_t>(n, f->size - off) : 0;
        memcpy(KMEM + buf, f->map + off, (size_t)got);
    } else {
        ssize_t r = ::pread(f->fd, KMEM + buf, n, (off_t)off);
        got = r > 0 ? (uint64_t)r : 0;
    }
    uint32_t err = got ? 0 : 38;   // ERROR_HANDLE_EOF when nothing was read
    wr32(ovl, err ? 0xC0000011u : 0);   // Internal: the status
    wr32(ovl + 4, (uint32_t)got);       // InternalHigh: bytes read
    if (fn) t_apcs.push_back({fn, err, (uint32_t)got, ovl});
    set_last_error(0);
    ret(c, 5, 1);
}
static void InterlockedExchangeAdd(KCpu* c) {
    uint32_t add = A(1);
    if (A(0) & 3) { ret(c, 2, unaligned_rmw(A(0), [add](uint32_t v) { return v + add; })); return; }
    ret(c, 2, __atomic_fetch_add((uint32_t*)(KMEM + A(0)), add, __ATOMIC_SEQ_CST));
}
static void TryEnterCriticalSection(KCpu* c) { ret(c, 1, cs_get(A(0))->try_lock() ? 1 : 0); }
// semaphores
struct SemObj : KObject {
    std::mutex mu;
    std::condition_variable cv;
    int64_t count = 0, max = 0;
    bool wait(uint32_t ms) override {
        std::unique_lock<std::mutex> lk(mu);
        auto ready = [&] { return count > 0; };
        bool ok = ms == 0xFFFFFFFFu ? (cv.wait(lk, ready), true) : cv.wait_for(lk, std::chrono::milliseconds(ms), ready);
        if (ok) count--;
        return ok;
    }
};
static void CreateSemaphoreA(KCpu* c) {   // (attributes, initial, maximum, name)
    auto* s = new SemObj;
    s->count = (int32_t)A(1);
    s->max = (int32_t)A(2);
    ret(c, 4, handle_new(s));
}
static void ReleaseSemaphore(KCpu* c) {   // (semaphore, release count, previous count*)
    auto* s = dynamic_cast<SemObj*>(handle_get(A(0)));
    if (!s) { set_last_error(6); ret(c, 3, 0); return; }
    int64_t n = (int32_t)A(1);
    {
        std::lock_guard<std::mutex> lk(s->mu);
        if (A(2)) wr32(A(2), (uint32_t)s->count);
        if (s->max && s->count + n > s->max) { set_last_error(298); ret(c, 3, 0); return; }
        s->count += n;
    }
    for (int64_t k = 0; k < n; ++k) s->cv.notify_one();
    ret(c, 3, 1);
}
// version checks: (condition mask as two dwords, type mask, condition) -> the mask with that condition added
static void VerSetConditionMask(KCpu* c) {
    uint64_t mask = ((uint64_t)A(1) << 32) | A(0);
    uint32_t type = A(2), cond = A(3) & 7;
    for (int bit = 0; bit < 8; ++bit) if (type & (1u << bit)) mask |= (uint64_t)cond << (bit * 3);
    c->edx = (uint32_t)(mask >> 32);
    ret(c, 4, (uint32_t)mask);
}
static void VerifyVersionInfoA(KCpu* c) { ret(c, 4, 1); }   // (info, type mask, condition mask as two dwords): a new enough Windows
// .ini files: [section] key=value, read and written in the game's folders
static std::string ini_path(uint32_t file) {
    std::string f = gstr(file);
    if (f.find('\\') == std::string::npos && f.find('/') == std::string::npos && f.find(':') == std::string::npos) f = "C:\\Windows\\" + f;
    return f;
}
static std::vector<std::string> ini_lines(const std::string& host) {
    std::vector<std::string> v;
    if (FILE* fp = std::fopen(host.c_str(), "rb")) {
        char line[2048];
        while (std::fgets(line, sizeof line, fp)) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            v.push_back(l);
        }
        std::fclose(fp);
    }
    return v;
}
static std::string ini_trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}
static bool ieq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    return true;
}
static void GetPrivateProfileStringA(KCpu* c) {   // (section, key, default, buffer, size, file)
    std::string sec = A(0) ? gstr(A(0)) : "", key = A(1) ? gstr(A(1)) : "", def = A(2) ? gstr(A(2)) : "";
    uint32_t buf = A(3), size = A(4);
    std::string out = def;
    bool in = false;
    for (auto& l : ini_lines(host_path(ini_path(A(5))))) {
        std::string t = ini_trim(l);
        if (!t.empty() && t[0] == '[') { in = ieq(ini_trim(t.substr(1, t.find(']') - 1)), sec); continue; }
        size_t eq = t.find('=');
        if (in && eq != std::string::npos && ieq(ini_trim(t.substr(0, eq)), key)) {
            out = ini_trim(t.substr(eq + 1));
            if (out.size() >= 2 && (out[0] == '"' || out[0] == '\'') && out.back() == out[0]) out = out.substr(1, out.size() - 2);   // quotes around it go
            break;
        }
    }
    if (!size) { ret(c, 6, 0); return; }
    if (out.size() > size - 1) out = out.substr(0, size - 1);
    gputs(buf, out);
    ret(c, 6, (uint32_t)out.size());
}
static void GetPrivateProfileIntA(KCpu* c) {   // (section, key, default, file)
    std::string sec = A(0) ? gstr(A(0)) : "", key = A(1) ? gstr(A(1)) : "";
    uint32_t v = A(2);
    bool in = false;
    for (auto& l : ini_lines(host_path(ini_path(A(3))))) {
        std::string t = ini_trim(l);
        if (!t.empty() && t[0] == '[') { in = ieq(ini_trim(t.substr(1, t.find(']') - 1)), sec); continue; }
        size_t eq = t.find('=');
        if (in && eq != std::string::npos && ieq(ini_trim(t.substr(0, eq)), key)) { v = (uint32_t)std::strtol(ini_trim(t.substr(eq + 1)).c_str(), nullptr, 0); break; }
    }
    ret(c, 4, v);
}
static void GetPrivateProfileSectionA(KCpu* c) {   // (section, buffer, size, file): its "key=value" lines, each ended by a 0, then one more
    std::string sec = A(0) ? gstr(A(0)) : "", out;
    uint32_t buf = A(1), size = A(2);
    bool in = false;
    for (auto& l : ini_lines(host_path(ini_path(A(3))))) {
        std::string t = ini_trim(l);
        if (!t.empty() && t[0] == '[') { in = ieq(ini_trim(t.substr(1, t.find(']') - 1)), sec); continue; }
        if (!in || t.empty() || t[0] == ';') continue;
        size_t eq = t.find('=');
        if (eq != std::string::npos) t = ini_trim(t.substr(0, eq)) + "=" + ini_trim(t.substr(eq + 1));
        out += t + '\0';
    }
    if (size < 2) { ret(c, 4, 0); return; }
    uint32_t n = (uint32_t)std::min<size_t>(out.size(), size - 2);
    for (uint32_t i = 0; i < n; ++i) wr8(buf + i, (uint8_t)out[i]);
    wr8(buf + n, 0); wr8(buf + n + 1, 0);
    ret(c, 4, n < out.size() ? size - 2 : n);
}
static void WritePrivateProfileStringA(KCpu* c) {   // (section, key, value, file)
    std::string sec = A(0) ? gstr(A(0)) : "", key = A(1) ? gstr(A(1)) : "";
    bool del = !A(2);
    std::string val = del ? "" : gstr(A(2));
    std::string host = host_path(ini_path(A(3)), true);
    auto lines = ini_lines(host);
    int sec_at = -1, key_at = -1, sec_end = (int)lines.size();
    for (int i = 0; i < (int)lines.size(); ++i) {
        std::string t = ini_trim(lines[i]);
        if (!t.empty() && t[0] == '[') {
            if (sec_at >= 0 && sec_end == (int)lines.size()) sec_end = i;
            if (ieq(ini_trim(t.substr(1, t.find(']') - 1)), sec)) sec_at = i;
            continue;
        }
        size_t eq = t.find('=');
        if (sec_at >= 0 && sec_end == (int)lines.size() && eq != std::string::npos && ieq(ini_trim(t.substr(0, eq)), key)) key_at = i;
    }
    if (A(1) == 0) {}   // removing a whole section: not needed here
    else if (key_at >= 0) { if (del) lines.erase(lines.begin() + key_at); else lines[key_at] = key + "=" + val; }
    else if (!del) {
        if (sec_at < 0) { lines.push_back("[" + sec + "]"); lines.push_back(key + "=" + val); }
        else lines.insert(lines.begin() + sec_end, key + "=" + val);
    }
    if (FILE* fp = std::fopen(host.c_str(), "wb")) {
        for (auto& l : lines) std::fprintf(fp, "%s\r\n", l.c_str());
        std::fclose(fp);
    }
    ret(c, 4, 1);
}

#undef A

#define A(n) arg(c, n)
// MsgWaitForMultipleObjectsEx: the handles waited on as above, but a game waiting for window messages too gets
// "a message may be there" (count) after a short wait, so its message loop runs
static void MsgWaitForMultipleObjectsEx(KCpu* c) {   // (count, handles, ms, wake mask, flags)
    uint32_t n = A(0), hs = A(1), ms = A(2), mask = A(3), flags = A(4);
    uint32_t limit = mask ? std::min(ms, 10u) : ms;
    auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        for (uint32_t k = 0; k < n; ++k) {
            KObject* o = handle_get(rd32(hs + 4 * k));
            if (o && o->wait(0) && !(flags & 1)) { ret(c, 5, k); return; }
        }
        if (limit != 0xFFFFFFFFu && std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(limit)) {
            ret(c, 5, mask && limit < ms ? n : 0x102);
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
static void MsgWaitForMultipleObjects(KCpu* c) {   // (count, handles, wait all, ms, wake mask)
    uint32_t n = A(0), hs = A(1), ms = A(3), mask = A(4);
    uint32_t sp = c->esp;
    c->esp -= 24;
    wr32(c->esp, rd32(sp)); wr32(c->esp + 4, n); wr32(c->esp + 8, hs); wr32(c->esp + 12, ms); wr32(c->esp + 16, mask); wr32(c->esp + 20, 0);
    MsgWaitForMultipleObjectsEx(c);
    c->esp = sp + 4 + 20;
}
// interlocked singly linked lists (SLIST_HEADER: first entry, then depth and sequence), under one lock
static std::mutex g_slist_mu;
static void InitializeSListHead(KCpu* c) { wr32(A(0), 0); wr32(A(0) + 4, 0); ret(c, 1, 0); }
static void InterlockedPushEntrySList(KCpu* c) {   // (head, entry) -> previous first
    std::lock_guard<std::mutex> lk(g_slist_mu);
    uint32_t h = A(0), e = A(1), first = rd32(h);
    wr32(e, first); wr32(h, e); wr32(h + 4, rd32(h + 4) + 0x10001);
    ret(c, 2, first);
}
static void InterlockedPopEntrySList(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_slist_mu);
    uint32_t h = A(0), first = rd32(h);
    if (first) { wr32(h, rd32(first)); wr32(h + 4, rd32(h + 4) - 1 + 0x10000); }
    ret(c, 1, first);
}
static void InterlockedFlushSList(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_slist_mu);
    uint32_t h = A(0), first = rd32(h);
    wr32(h, 0); wr32(h + 4, rd32(h + 4) & 0xFFFF0000u);
    ret(c, 1, first);
}
static void QueryDepthSList(KCpu* c) { std::lock_guard<std::mutex> lk(g_slist_mu); ret(c, 1, rd32(A(0) + 4) & 0xFFFF); }
static void GetFileSizeEx(KCpu* c) {   // (file, LARGE_INTEGER*)
    FileObj* f = fobj(A(0));
    struct stat st{};
    if (!f) { set_last_error(6); ret(c, 2, 0); return; }
    if (!f->std_kind) fstat(f->fd, &st);
    if (A(1)) { wr32(A(1), (uint32_t)st.st_size); wr32(A(1) + 4, (uint32_t)((uint64_t)st.st_size >> 32)); }
    ret(c, 2, 1);
}
static void FindFirstFileExW(KCpu* c) {   // (name, info level, data, search op, filter, flags): as FindFirstFileW
    FindObj* f = find_first(gwstr_utf8(A(0)));
    if (!f) { ret(c, 6, 0xFFFFFFFFu); return; }
    fill_findw(A(2), f);
    ret(c, 6, handle_new(f));
}
static void CreateSemaphoreExW(KCpu* c) {   // (attributes, initial, maximum, name, flags, access)
    auto* s = new SemObj;
    s->count = (int32_t)A(1);
    s->max = (int32_t)A(2);
    ret(c, 6, handle_new(s));
}
static void GetEnvironmentVariableW(KCpu* c) { set_last_error(203); ret(c, 3, 0); }
static void GetUserDefaultUILanguage(KCpu* c) { ret(c, 0, 0x409); }
static void GetThreadId(KCpu* c) { KCpu* t = cpu_current(); ret(c, 1, A(0) == 0xFFFFFFFEu && t ? t->thread_id : (A(0) & 0xFFFF) + 1); }
static void EnumResourceNamesW(KCpu* c) { set_last_error(1813); ret(c, 4, 0); }
static void SystemFunction036(KCpu* c) {   // RtlGenRandom (buffer, length)
    static std::mt19937 rng{std::random_device{}()};
    for (uint32_t k = 0; k < A(1); ++k) hptr(A(0))[k] = (uint8_t)rng();
    ret(c, 2, 1);
}
static void AvSetMmThreadCharacteristicsW(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 2, 0x5A5A); }
static void AvRevertMmThreadCharacteristics(KCpu* c) { ret(c, 1, 1); }
#undef A

#define A(n) arg(c, n)
// ------------------------------------------------------------------ for the Visual C++ 2012 runtime (Cube World)
// atoms (the C runtime keeps a process-wide marker in one): names to numbers from 0xC000
static std::mutex g_atom_mu;
static std::vector<std::string> g_local_atoms;
static uint32_t atom_find(const std::string& n) {
    for (size_t i = 0; i < g_local_atoms.size(); ++i) if (strcasecmp(g_local_atoms[i].c_str(), n.c_str()) == 0) return 0xC000u + (uint32_t)i;
    return 0;
}
static void AddAtomA(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_atom_mu);
    if (A(0) < 0x10000) { ret(c, 1, A(0)); return; }   // an integer atom is itself
    std::string n = gstr(A(0));
    uint32_t a = atom_find(n);
    if (!a) { g_local_atoms.push_back(n); a = 0xC000u + (uint32_t)g_local_atoms.size() - 1; }
    ret(c, 1, a);
}
static void FindAtomA(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_atom_mu);
    if (A(0) < 0x10000) { ret(c, 1, A(0)); return; }
    uint32_t a = atom_find(gstr(A(0)));
    if (!a) set_last_error(2);
    ret(c, 1, a);
}
static void GetAtomNameA(KCpu* c) {   // (atom, buffer, size)
    std::lock_guard<std::mutex> lk(g_atom_mu);
    uint32_t i = A(0) - 0xC000u;
    if (A(0) < 0xC000u || i >= g_local_atoms.size() || !A(2)) { ret(c, 3, 0); return; }
    std::string n = g_local_atoms[i].substr(0, A(2) - 1);
    gputs(A(1), n);
    ret(c, 3, (uint32_t)n.size());
}

// timer queues and registered waits (the Concurrency Runtime's): each timer or wait is a thread of its own that
// calls the game's callback (parameter, fired-by-timeout) on a guest CPU of its own
struct CallbackThread : KObject {
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    uint32_t fn = 0, param = 0, due = 0, period = 0, handle = 0, gen = 0;
    bool once = false;
    void cancel() { std::lock_guard<std::mutex> lk(mu); stop = true; cv.notify_all(); }
    void release() override { cancel(); }   // the thread ends by itself (and is never freed: they're few)
};
static void run_timer(CallbackThread* t) {
    KCpu* c = cpu_new(1u << 20);
    bind_main_thread(c);
    std::unique_lock<std::mutex> lk(t->mu);
    uint32_t gen = t->gen, wait = t->due;
    for (;;) {
        // waits for the time (forever for a one-shot that fired), or for ChangeTimerQueueTimer / deleting it
        auto changed = [&] { return t->stop || t->gen != gen; };
        bool woke = wait == 0xFFFFFFFFu ? (t->cv.wait(lk, changed), true) : t->cv.wait_for(lk, std::chrono::milliseconds(wait), changed);
        if (t->stop) return;
        if (woke) { gen = t->gen; wait = t->due; continue; }
        uint32_t fn = t->fn, param = t->param;
        lk.unlock();
        call_guest(c, fn, {param, 1});
        lk.lock();
        wait = t->period ? t->period : 0xFFFFFFFFu;
    }
}
static void run_wait(CallbackThread* t) {
    KCpu* c = cpu_new(1u << 20);
    bind_main_thread(c);
    for (;;) {
        KObject* o = handle_get(t->handle);
        bool fired = false, timeout = false;
        uint32_t step = std::min<uint32_t>(t->due, 50);
        uint32_t waited = 0;
        while (true) {
            { std::lock_guard<std::mutex> lk(t->mu); if (t->stop) return; }
            if (o && o->wait(step)) { fired = true; break; }
            waited += step;
            if (t->due != 0xFFFFFFFFu && waited >= t->due) { timeout = true; break; }
            o = handle_get(t->handle);
            if (!o) return;
        }
        call_guest(c, t->fn, {t->param, timeout ? 1u : 0u});
        if (t->once || (!fired && !timeout)) return;
    }
}
static void CreateTimerQueue(KCpu* c) { ret(c, 0, handle_new(new EventObj())); }
static void DeleteTimerQueueEx(KCpu* c) { ret(c, 2, 1); }
static void CreateTimerQueueTimer(KCpu* c) {   // (out timer, queue, callback, parameter, due ms, period ms, flags)
    auto* t = new CallbackThread;
    t->fn = A(2); t->param = A(3); t->due = A(4); t->period = A(5);
    uint32_t h = handle_new(t);
    wr32(A(0), h);
    std::thread(run_timer, t).detach();
    ret(c, 7, 1);
}
static void ChangeTimerQueueTimer(KCpu* c) {   // (queue, timer, due, period): the timer starts again
    if (auto* t = dynamic_cast<CallbackThread*>(handle_get(A(1)))) {
        std::lock_guard<std::mutex> lk(t->mu);
        t->due = A(2); t->period = A(3); t->gen++;
        t->cv.notify_all();
    }
    ret(c, 4, 1);
}
static void DeleteTimerQueueTimer(KCpu* c) { if (auto* t = dynamic_cast<CallbackThread*>(handle_get(A(1)))) t->cancel(); ret(c, 3, 1); }
static void RegisterWaitForSingleObject(KCpu* c) {   // (out wait, object, callback, context, ms, flags)
    auto* t = new CallbackThread;
    t->handle = A(1); t->fn = A(2); t->param = A(3); t->due = A(4); t->once = (A(5) & 8) != 0;   // WT_EXECUTEONLYONCE
    uint32_t h = handle_new(t);
    wr32(A(0), h);
    std::thread(run_wait, t).detach();
    ret(c, 6, 1);
}
static void UnregisterWait(KCpu* c) { if (auto* t = dynamic_cast<CallbackThread*>(handle_get(A(0)))) t->cancel(); ret(c, 1, 1); }
static void UnregisterWaitEx(KCpu* c) { if (auto* t = dynamic_cast<CallbackThread*>(handle_get(A(0)))) t->cancel(); ret(c, 2, 1); }

static void SignalObjectAndWait(KCpu* c) {   // (signal, wait on, ms, alertable)
    KObject* s = handle_get(A(0));
    if (auto* e = dynamic_cast<EventObj*>(s)) e->set();
    else if (auto* sem = dynamic_cast<SemObj*>(s)) { std::lock_guard<std::mutex> lk(sem->mu); sem->count++; sem->cv.notify_one(); }
    else if (auto* m = dynamic_cast<MutexObj*>(s)) m->unlock();
    KObject* o = handle_get(A(1));
    ret(c, 4, o ? (o->wait(A(2)) ? 0 : 0x102) : 0xFFFFFFFFu);
}
static void CreateSemaphoreW(KCpu* c) {   // (attributes, initial, maximum, name)
    auto* s = new SemObj;
    s->count = (int32_t)A(1);
    s->max = (int32_t)A(2);
    ret(c, 4, handle_new(s));
}
static void EnumSystemLocalesW(KCpu* c) {   // (callback, flags): English (United States)
    if (A(0)) { uint32_t b = galloc(32, true); const char* id = "00000409"; for (int i = 0; id[i]; ++i) wr16(b + 2u * i, (uint8_t)id[i]); call_guest(c, A(0), {b}); gfree(b); }
    ret(c, 2, 1);
}
static void date_time_format_w(KCpu* c, bool date) {   // GetDateFormatW / GetTimeFormatW (lcid, flags, time, format, out, n)
    struct tm v{};
    if (A(2)) {
        uint32_t p = A(2);
        v.tm_year = rd16(p) - 1900; v.tm_mon = rd16(p + 2) - 1; v.tm_mday = rd16(p + 6);
        v.tm_hour = rd16(p + 8); v.tm_min = rd16(p + 10); v.tm_sec = rd16(p + 12);
    } else { time_t t = time(nullptr); localtime_r(&t, &v); }
    char b[64];
    strftime(b, sizeof b, date ? "%d/%m/%Y" : "%H:%M:%S", &v);
    uint32_t n = (uint32_t)strlen(b) + 1;
    if (!A(5)) { ret(c, 6, n); return; }
    if (n > A(5)) { set_last_error(122); ret(c, 6, 0); return; }
    for (uint32_t i = 0; i < n; ++i) wr16(A(4) + 2 * i, (uint8_t)b[i]);
    ret(c, 6, n);
}
static void GetDateFormatW(KCpu* c) { date_time_format_w(c, true); }
static void GetTimeFormatW(KCpu* c) { date_time_format_w(c, false); }
static void FindFirstFileExA(KCpu* c) {   // (name, info level, data, search op, filter, flags): as FindFirstFileA
    FindObj* f = find_first(gstr(A(0)));
    if (!f) { ret(c, 6, 0xFFFFFFFFu); return; }
    fill_find(A(2), f);
    ret(c, 6, handle_new(f));
}
static void FreeLibraryAndExitThread(KCpu* c) { log("FreeLibraryAndExitThread(%u)", A(1)); pthread_exit(nullptr); }
static void GetDiskFreeSpaceW(KCpu* c) {
    if (A(1)) wr32(A(1), 8); if (A(2)) wr32(A(2), 512); if (A(3)) wr32(A(3), 0x100000); if (A(4)) wr32(A(4), 0x200000);
    ret(c, 5, 1);
}
static void GetNumaHighestNodeNumber(KCpu* c) { wr32(A(0), 0); ret(c, 1, 1); }
static void HeapQueryInformation(KCpu* c) { set_last_error(50); ret(c, 5, 0); }
static void SystemTimeToTzSpecificLocalTime(KCpu* c) { memcpy(KMEM + A(2), KMEM + A(1), 16); ret(c, 3, 1); }
static void CreateHardLinkW(KCpu* c) { set_last_error(5); ret(c, 3, 0); }

// processor topology (the Concurrency Runtime's resource manager, on Windows 7 and later): one group, one
// package, one NUMA node, a core per processor, no caches listed
static uint32_t all_cpus() { return g_cpu_count >= 32 ? 0xFFFFFFFFu : (1u << g_cpu_count) - 1; }
static void group_affinity(uint32_t p, uint32_t mask) { memset(KMEM + p, 0, 12); wr32(p, mask); }   // GROUP_AFFINITY
static void GetThreadGroupAffinity(KCpu* c) { group_affinity(A(1), all_cpus()); ret(c, 2, 1); }
static void SetThreadGroupAffinity(KCpu* c) { if (A(2)) group_affinity(A(2), all_cpus()); ret(c, 3, 1); }
static void GetNumaNodeProcessorMaskEx(KCpu* c) { group_affinity(A(1), all_cpus()); ret(c, 2, 1); }
static void GetNumaNodeProcessorMask(KCpu* c) { wr32(A(1), all_cpus()); wr32(A(1) + 4, 0); ret(c, 2, 1); }
static void GetCurrentProcessorNumber(KCpu* c) { ret(c, 0, 0); }
static void GetCurrentProcessorNumberEx(KCpu* c) { wr32(A(0), 0); ret(c, 1, 0); }
static void GetActiveProcessorCount(KCpu* c) { ret(c, 1, (uint32_t)g_cpu_count); }
static void GetActiveProcessorGroupCount(KCpu* c) { ret(c, 0, 1); }
// GetLogicalProcessorInformationEx (relation, buffer, length*): SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX records
static void GetLogicalProcessorInformationEx(KCpu* c) {
    uint32_t rel = A(0), buf = A(1), lenp = A(2);
    std::vector<uint8_t> out;
    auto rec = [&](uint32_t r, uint32_t size) { size_t at = out.size(); out.resize(at + size, 0); memcpy(&out[at], &r, 4); memcpy(&out[at + 4], &size, 4); return at; };
    auto put32 = [&](size_t at, uint32_t v) { memcpy(&out[at], &v, 4); };
    auto put16 = [&](size_t at, uint16_t v) { memcpy(&out[at], &v, 2); };
    bool all = rel == 0xFFFF;
    if (all || rel == 0)   // RelationProcessorCore: one per processor
        for (int i = 0; i < g_cpu_count; ++i) { size_t at = rec(0, 44); put16(at + 8 + 22, 1); put32(at + 8 + 24, 1u << i); }
    if (all || rel == 1) { size_t at = rec(1, 44); put32(at + 8, 0); put32(at + 8 + 24, all_cpus()); }   // RelationNumaNode
    if (all || rel == 3) { size_t at = rec(3, 44); put16(at + 8 + 22, 1); put32(at + 8 + 24, all_cpus()); }   // RelationProcessorPackage
    if (all || rel == 4) {   // RelationGroup
        size_t at = rec(4, 76);
        put16(at + 8, 1); put16(at + 10, 1);
        out[at + 8 + 24] = (uint8_t)g_cpu_count; out[at + 8 + 25] = (uint8_t)g_cpu_count;
        put32(at + 8 + 24 + 40, all_cpus());
    }
    uint32_t have = lenp ? rd32(lenp) : 0;
    if (lenp) wr32(lenp, (uint32_t)out.size());
    if (!buf || have < out.size()) { set_last_error(122); ret(c, 3, 0); return; }   // ERROR_INSUFFICIENT_BUFFER
    memcpy(KMEM + buf, out.data(), out.size());
    ret(c, 3, 1);
}
// GetLogicalProcessorInformation (buffer, length*): 24-byte records (mask, relation, 16 bytes)
static void GetLogicalProcessorInformation(KCpu* c) {
    uint32_t buf = A(0), lenp = A(1);
    std::vector<uint32_t> recs;   // 6 words each
    for (int i = 0; i < g_cpu_count; ++i) recs.insert(recs.end(), {1u << i, 0, 1, 0, 0, 0});   // RelationProcessorCore
    recs.insert(recs.end(), {all_cpus(), 1, 0, 0, 0, 0});                                       // RelationNumaNode 0
    recs.insert(recs.end(), {all_cpus(), 3, 0, 0, 0, 0});                                       // RelationProcessorPackage
    uint32_t bytes = 4 * (uint32_t)recs.size(), have = rd32(lenp);
    wr32(lenp, bytes);
    if (!buf || have < bytes) { set_last_error(122); ret(c, 2, 0); return; }
    memcpy(KMEM + buf, recs.data(), bytes);
    ret(c, 2, 1);
}

// Vista's thread pool waits and timers (the Concurrency Runtime's, on Windows 7): each is a thread of its own that
// waits and then calls the game's callback (instance 0, context, the object, [wait result]) on a guest CPU of its own
struct TpObj {
    std::mutex mu;
    std::condition_variable cv;
    uint32_t fn = 0, ctx = 0, obj = 0;
    bool timer = false, closed = false;
    uint32_t gen = 0;        // a new Set* starts it again
    bool armed = false;
    uint32_t handle = 0;     // a wait's object
    int64_t due_ms = -1;     // -1: forever
    uint32_t period = 0;
    bool started = false;
};
static std::mutex g_tp_mu;
static std::map<uint32_t, TpObj*> g_tp;
static TpObj* tp(uint32_t o) { std::lock_guard<std::mutex> lk(g_tp_mu); auto it = g_tp.find(o); return it == g_tp.end() ? nullptr : it->second; }
static void tp_run(TpObj* t) {
    KCpu* c = cpu_new(1u << 20);
    bind_main_thread(c);
    std::unique_lock<std::mutex> lk(t->mu);
    for (;;) {
        t->cv.wait(lk, [&] { return t->closed || t->armed; });
        if (t->closed) return;
        uint32_t gen = t->gen;
        auto changed = [&] { return t->closed || t->gen != gen; };
        uint32_t result = 0;
        if (t->timer) {
            bool woke = t->due_ms < 0 ? (t->cv.wait(lk, changed), true) : t->cv.wait_for(lk, std::chrono::milliseconds(t->due_ms), changed);
            if (woke) continue;
        } else {
            // the wait: on the object, a slice at a time so a new SetThreadpoolWait or closing it is seen
            int64_t left = t->due_ms;
            bool fired = false;
            while (!changed()) {
                uint32_t h = t->handle;
                lk.unlock();
                KObject* o = handle_get(h);
                uint32_t step = left < 0 ? 50 : (uint32_t)std::min<int64_t>(left, 50);
                bool ok = o ? o->wait(step) : (std::this_thread::sleep_for(std::chrono::milliseconds(step)), false);
                lk.lock();
                if (ok) { fired = true; break; }
                if (left >= 0 && (left -= step) <= 0) break;
            }
            if (changed()) continue;
            result = fired ? 0 : 0x102;   // WAIT_OBJECT_0 / WAIT_TIMEOUT
        }
        // fired: a wait is used once; a timer goes on with its period
        uint32_t fn = t->fn, ctx = t->ctx, obj = t->obj;
        if (t->timer && t->period) t->due_ms = t->period; else t->armed = false;
        lk.unlock();
        if (t->timer) call_guest(c, fn, {0, ctx, obj});
        else call_guest(c, fn, {0, ctx, obj, result});
        lk.lock();
    }
}
static uint32_t tp_new(uint32_t fn, uint32_t ctx, bool timer) {
    auto* t = new TpObj;
    t->fn = fn; t->ctx = ctx; t->timer = timer;
    t->obj = galloc(16, true);
    { std::lock_guard<std::mutex> lk(g_tp_mu); g_tp[t->obj] = t; }
    std::thread(tp_run, t).detach();
    return t->obj;
}
// a FILETIME* due time: negative is relative (100 ns), positive an absolute time (taken as now); null: none
static int64_t tp_due(uint32_t p) {
    if (!p) return -2;
    int64_t v = (int64_t)rd64(p);
    return v < 0 ? (-v) / 10000 : 0;
}
static void CreateThreadpoolWait(KCpu* c) { ret(c, 3, tp_new(A(0), A(1), false)); }
static void SetThreadpoolWait(KCpu* c) {   // (wait, handle, timeout*)
    if (TpObj* t = tp(A(0))) {
        std::lock_guard<std::mutex> lk(t->mu);
        t->gen++;
        t->handle = A(1);
        t->armed = A(1) != 0;
        int64_t d = tp_due(A(2));
        t->due_ms = d == -2 ? -1 : d;
        t->cv.notify_all();
    }
    ret(c, 3, 0);
}
static void CreateThreadpoolTimer(KCpu* c) { ret(c, 3, tp_new(A(0), A(1), true)); }
static void SetThreadpoolTimer(KCpu* c) {   // (timer, due*, period ms, window ms)
    if (TpObj* t = tp(A(0))) {
        std::lock_guard<std::mutex> lk(t->mu);
        t->gen++;
        int64_t d = tp_due(A(1));
        t->armed = d != -2;
        t->due_ms = d < 0 ? 0 : d;
        t->period = A(2);
        t->cv.notify_all();
    }
    ret(c, 4, 0);
}
static void tp_cancel(uint32_t o, bool close) {
    if (TpObj* t = tp(o)) {
        std::lock_guard<std::mutex> lk(t->mu);
        t->gen++;
        t->armed = false;
        if (close) t->closed = true;
        t->cv.notify_all();
    }
}
static void WaitForThreadpoolTimerCallbacks(KCpu* c) { if (A(1)) tp_cancel(A(0), false); ret(c, 2, 0); }
static void WaitForThreadpoolWaitCallbacks(KCpu* c) { if (A(1)) tp_cancel(A(0), false); ret(c, 2, 0); }
static void CloseThreadpoolTimer(KCpu* c) { tp_cancel(A(0), true); ret(c, 1, 0); }
static void CloseThreadpoolWait(KCpu* c) { tp_cancel(A(0), true); ret(c, 1, 0); }
static void FreeLibraryWhenCallbackReturns(KCpu* c) { ret(c, 2, 0); }
static void FlushProcessWriteBuffers(KCpu* c) { __atomic_thread_fence(__ATOMIC_SEQ_CST); ret(c, 0, 0); }
static void InitializeCriticalSectionEx(KCpu* c) { memset(KMEM + A(0), 0, 24); cs_init(A(0)); ret(c, 3, 1); }
static void SwitchToThread(KCpu* c) { sched_yield(); ret(c, 0, 1); }
static void SetThreadStackGuarantee(KCpu* c) { if (A(0)) wr32(A(0), 0); ret(c, 1, 1); }

#undef A

void register_kernel32() {
    for (int k = 0; k < 3; ++k) {
        FileObj* f = new FileObj();
        f->std_kind = k + 1;
        g_std[k] = handle_new(f);
    }
#define R(n) reg_import("kernel32.dll", #n, n)
    R(MsgWaitForMultipleObjects); R(InitializeSListHead); R(InterlockedPushEntrySList); R(InterlockedPopEntrySList);
    R(InterlockedFlushSList); R(QueryDepthSList); R(GetFileSizeEx); R(FindFirstFileExW); R(CreateSemaphoreExW);
    R(GetEnvironmentVariableW); R(GetUserDefaultUILanguage); R(GetThreadId); R(FindResourceW); R(SizeofResource); R(EnumResourceNamesW);
    reg_import("user32.dll", "MsgWaitForMultipleObjectsEx", MsgWaitForMultipleObjectsEx);
    reg_import("user32.dll", "MsgWaitForMultipleObjects", MsgWaitForMultipleObjects);
    reg_import("advapi32.dll", "SystemFunction036", SystemFunction036);
    reg_import("avrt.dll", "AvSetMmThreadCharacteristicsW", AvSetMmThreadCharacteristicsW);
    reg_import("avrt.dll", "AvRevertMmThreadCharacteristics", AvRevertMmThreadCharacteristics);
    R(HeapCreate); R(HeapDestroy); R(GetProcessHeap); R(HeapSetInformation); R(HeapAlloc); R(HeapFree); R(HeapSize); R(HeapReAlloc);
    R(CreateFileA); R(CreateFileW); R(ReadFile); R(WriteFile); R(SetFilePointer); R(GetFileSize); R(GetFileType);
    R(FlushFileBuffers); R(SetEndOfFile); R(SetFileTime); R(CloseHandle); R(DeleteFileA); R(MoveFileA); R(CreateDirectoryA);
    R(GetFileAttributesA); R(FindFirstFileA); R(FindNextFileA); R(FindClose); R(GetFullPathNameA); R(GetCurrentDirectoryA);
    R(SetCurrentDirectoryA); R(GetModuleFileNameA); R(GetModuleFileNameW);
    R(MoveFileExW); R(GetDiskFreeSpaceExA); R(lstrcpyA); R(lstrcpynA); R(lstrcmpA); R(ExpandEnvironmentStringsA); R(GetUserDefaultLangID);
    R(AreFileApisANSI); R(SetFilePointerEx); R(GetModuleHandleExW); R(ReadFileEx); R(InterlockedExchangeAdd);
    R(TryEnterCriticalSection); R(CreateSemaphoreA); R(ReleaseSemaphore); R(VerSetConditionMask); R(VerifyVersionInfoA);
    R(GetPrivateProfileStringA); R(WritePrivateProfileStringA); R(GetPrivateProfileIntA); R(GetPrivateProfileSectionA); R(GlobalHandle);
    reg_import("psapi.dll", "GetModuleFileNameExA", GetModuleFileNameExA);
    R(GetStdHandle); R(SetStdHandle); R(WriteConsoleW); R(GetConsoleMode); R(GetConsoleCP);
    R(InitializeCriticalSection); R(InitializeCriticalSectionAndSpinCount); R(EnterCriticalSection); R(LeaveCriticalSection);
    R(DeleteCriticalSection); R(InterlockedIncrement); R(InterlockedDecrement); R(InterlockedExchange);
    R(CreateEventA); R(SetEvent); R(ResetEvent); R(CreateMutexA); R(WaitForSingleObject);
    R(CreateWaitableTimerA); R(SetWaitableTimer); R(CancelWaitableTimer); R(OpenEventA); R(GlobalSize); R(GetCPInfoExA);
    reg_import("kernel32.dll", "CreateWaitableTimerW", CreateWaitableTimerA);
    R(CreateThread); R(ResumeThread); R(GetCurrentThreadId); R(GetThreadPriority); R(SetThreadPriority);
    R(SetThreadAffinityMask); R(SetThreadIdealProcessor); R(GetProcessAffinityMask); R(Sleep); R(SetThreadExecutionState);
    R(TlsAlloc); R(TlsFree); R(TlsGetValue); R(TlsSetValue);
    R(LoadLibraryA); R(LoadLibraryW); R(LoadLibraryExA); R(LoadLibraryExW); R(FreeLibrary); R(GetModuleHandleW); R(GetModuleHandleA);
    R(GetProcAddress); R(GetCurrentProcess);
    R(GetCurrentProcessId); R(ExitProcess); R(TerminateProcess); R(GetCommandLineA); R(GetStartupInfoW); R(GetVersionExA);
    R(GetSystemInfo); R(IsProcessorFeaturePresent); R(IsDebuggerPresent); R(SetUnhandledExceptionFilter);
    R(UnhandledExceptionFilter); R(RaiseException); R(EncodePointer); R(DecodePointer); R(OutputDebugStringA);
    R(OutputDebugStringW); R(GetLastError); R(SetLastError); R(SetHandleCount);
    R(GetEnvironmentStringsW); R(FreeEnvironmentStringsW); R(SetEnvironmentVariableA); R(GetACP); R(GetOEMCP); R(GetCPInfo);
    R(IsValidCodePage); R(GetUserDefaultLCID); R(IsValidLocale); R(EnumSystemLocalesA); R(GetLocaleInfoW);
    R(MultiByteToWideChar); R(WideCharToMultiByte); R(CompareStringW); R(GetStringTypeW);
    R(GetThreadTimes); R(GetProcessTimes);
    R(AddAtomA); R(FindAtomA); R(GetAtomNameA); R(CreateTimerQueue); R(DeleteTimerQueueEx); R(CreateTimerQueueTimer);
    R(ChangeTimerQueueTimer); R(DeleteTimerQueueTimer); R(RegisterWaitForSingleObject); R(UnregisterWait); R(UnregisterWaitEx);
    R(SignalObjectAndWait); R(CreateSemaphoreW); R(EnumSystemLocalesW); R(GetDateFormatW); R(GetTimeFormatW);
    R(FindFirstFileExA); R(FreeLibraryAndExitThread); R(GetDiskFreeSpaceW); R(GetNumaHighestNodeNumber);
    R(HeapQueryInformation); R(SystemTimeToTzSpecificLocalTime); R(CreateHardLinkW);
    R(GetThreadGroupAffinity); R(SetThreadGroupAffinity); R(GetNumaNodeProcessorMaskEx); R(GetNumaNodeProcessorMask);
    R(GetCurrentProcessorNumber); R(GetCurrentProcessorNumberEx); R(GetActiveProcessorCount); R(GetActiveProcessorGroupCount);
    R(GetLogicalProcessorInformationEx); R(GetLogicalProcessorInformation);
    R(CreateThreadpoolWait); R(SetThreadpoolWait); R(CreateThreadpoolTimer); R(SetThreadpoolTimer);
    R(WaitForThreadpoolTimerCallbacks); R(WaitForThreadpoolWaitCallbacks); R(CloseThreadpoolTimer); R(CloseThreadpoolWait);
    R(FreeLibraryWhenCallbackReturns); R(FlushProcessWriteBuffers); R(InitializeCriticalSectionEx); R(SetThreadStackGuarantee); R(SwitchToThread);
    R(GetTickCount); R(QueryPerformanceCounter); R(QueryPerformanceFrequency); R(GetSystemTimeAsFileTime);
    R(GetTimeZoneInformation); R(FileTimeToLocalFileTime); R(FileTimeToSystemTime);
    R(GetLocaleInfoA); R(LCMapStringW); R(SuspendThread); R(GetExitCodeThread); R(RtlUnwind); R(ExitThread);
    R(FlsAlloc); R(FlsGetValue); R(FlsSetValue); R(FlsFree);
#undef R
    register_kernel32_more();
}

} // namespace krt
