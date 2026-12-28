// PocketKiln PS3 runtime - sceNpTrophy: a game's trophies, kept on the phone.
//
// The game unlocks a trophy by its number and asks which ones are unlocked already. The set (TROPHY.TRP, on the game's
// own disc) says which numbers there are and which one is the platinum, which the console gives itself once the rest are
// unlocked. Unlocks go to achievements.txt in the save folder ("<place in the set> <unix time>" per line), the file the
// other players keep, which the app reads for its list and pop-up.
// SPDX-License-Identifier: MIT
#include <dirent.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "ppu_host.h"

namespace ps3 {
#define A(n) (c->r[3 + (n)])
#define A32(n) ((uint32_t)c->r[3 + (n)])
#define HLE(name) static uint64_t name(PPU* c)

namespace {
struct Trophy { int id; bool platinum, in_set; };   // in_set: one the platinum waits for
std::mutex g_mu;
bool g_ready = false;
std::vector<Trophy> g_set;
std::set<int> g_got;          // by id
std::deque<int> g_new;        // places in the set, for the app's pop-up

std::string attr(const std::string& tag, const char* name) {
    size_t a = tag.find(std::string(" ") + name + "=\"");
    if (a == std::string::npos) return "";
    a += std::strlen(name) + 3;
    size_t b = tag.find('"', a);
    return b == std::string::npos ? "" : tag.substr(a, b - a);
}

/** The trophies in a TROPHY.TRP: from its TROPCONF.SFM, in the order it has them. */
std::vector<Trophy> read_set(const std::string& path) {
    std::vector<Trophy> out;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    auto be = [](const uint8_t* p, int n) { uint64_t v = 0; for (int i = 0; i < n; ++i) v = v << 8 | p[i]; return v; };
    uint8_t h[64];
    std::string text;
    if (std::fread(h, 1, 64, f) == 64 && be(h, 4) == 0xDCA24D00) {
        const uint64_t n = be(h + 16, 4), size = be(h + 20, 4);
        for (uint64_t i = 0; i < n && n <= 4096 && size >= 48 && size <= 4096; ++i) {
            uint8_t e[48];
            if (std::fseek(f, (long)(64 + i * size), SEEK_SET) || std::fread(e, 1, 48, f) != 48) break;
            if (std::strncmp((const char*)e, "TROPCONF.SFM", 32)) continue;
            const uint64_t at = be(e + 32, 8), len = be(e + 40, 8);
            if (len > 4u << 20 || at > 1u << 30) break;
            text.resize(len);
            if (std::fseek(f, (long)at, SEEK_SET) || std::fread(&text[0], 1, len, f) != len) text.clear();
            break;
        }
    }
    std::fclose(f);
    for (size_t a = 0; (a = text.find("<trophy ", a)) != std::string::npos;) {
        size_t b = text.find('>', a);
        if (b == std::string::npos) break;
        const std::string tag = text.substr(a, b - a), id = attr(tag, "id"), pid = attr(tag, "pid");
        a = b;
        if (!id.empty() && out.size() < 128) out.push_back({std::atoi(id.c_str()), attr(tag, "ttype") == "P", pid.empty() || std::atoi(pid.c_str()) >= 0});
    }
    return out;
}

std::string kept() { return g_proc.save_root + "/achievements.txt"; }

void ready() {   // (g_mu held)
    if (g_ready) return;
    g_ready = true;
    const std::string dir = g_proc.root + "/PS3_GAME/TROPDIR";
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.' || !g_set.empty()) continue;
            g_set = read_set(dir + "/" + e->d_name + "/TROPHY.TRP");
        }
        closedir(d);
    }
    if (g_set.empty()) log("trophies: no set in %s", dir.c_str());
    if (FILE* f = std::fopen(kept().c_str(), "r")) {
        char line[64];
        while (std::fgets(line, sizeof line, f)) {
            const int i = std::atoi(line);
            if (line[0] >= '0' && line[0] <= '9' && i < (int)g_set.size()) g_got.insert(g_set[i].id);
        }
        std::fclose(f);
    }
    log("trophies: %zu in the set, %zu unlocked", g_set.size(), g_got.size());
}

void unlock(size_t i) {   // (g_mu held)
    if (!g_got.insert(g_set[i].id).second) return;
    log("trophy unlocked: %d", g_set[i].id);
    if (FILE* f = std::fopen(kept().c_str(), "a")) {
        std::fprintf(f, "%zu %lld\n", i, (long long)std::time(nullptr));
        std::fclose(f);
    } else log("trophies: couldn't write %s", kept().c_str());
    g_new.push_back((int)i);
}
}  // namespace

HLE(sceNpTrophyCreateContext) { w32(A32(0), 1); return CELL_OK; }
HLE(sceNpTrophyCreateHandle) { w32(A32(0), 1); return CELL_OK; }
HLE(sceNpTrophyRegisterContext) {   // (ctx, handle, statusCb, arg, options): report "installed"
    { std::lock_guard<std::mutex> lk(g_mu); ready(); }
    if (A32(2)) call_guest(A32(2), {A(0), 6 /* SCE_NP_TROPHY_STATUS_PROCESSING_COMPLETE */, 0, 0, A(3)});
    return CELL_OK;
}
HLE(sceNpTrophyUnlockTrophy) {   // (ctx, handle, id, s32 *platinum: its id if this unlocked it, else -1)
    const int id = (int)A32(2);
    int platinum = -1;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ready();
        bool known = false, rest = true;
        for (size_t i = 0; i < g_set.size(); ++i)
            if (g_set[i].id == id && !g_set[i].platinum) { known = true; unlock(i); }
        if (!known) log("trophy %d isn't in the set", id);
        for (auto& t : g_set) if (!t.platinum && t.in_set && !g_got.count(t.id)) rest = false;
        for (size_t i = 0; known && rest && i < g_set.size(); ++i)
            if (g_set[i].platinum && !g_got.count(g_set[i].id)) { platinum = g_set[i].id; unlock(i); }
    }
    if (A32(3)) w32(A32(3), (uint32_t)platinum);
    return CELL_OK;
}
HLE(sceNpTrophyGetTrophyUnlockState) {   // (ctx, handle, flags*{u32 bits[4]}, u32 *count)
    std::lock_guard<std::mutex> lk(g_mu);
    ready();
    uint32_t bits[4] = {};
    for (int id : g_got) if (id >= 0 && id < 128) bits[id >> 5] |= 1u << (id & 31);
    for (int i = 0; i < 4; ++i) w32(A32(2) + 4 * i, bits[i]);
    if (A32(3)) w32(A32(3), (uint32_t)g_set.size());
    return CELL_OK;
}

void trophy_register() {
#define R(n) hle_register(#n, n)
    R(sceNpTrophyCreateContext); R(sceNpTrophyCreateHandle); R(sceNpTrophyRegisterContext); R(sceNpTrophyUnlockTrophy);
    R(sceNpTrophyGetTrophyUnlockState);
#undef R
}

int trophy_poll() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_new.empty()) return -1;
    const int i = g_new.front();
    g_new.pop_front();
    return i;
}

}  // namespace ps3
