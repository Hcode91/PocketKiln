// PocketKiln runtime - achievements kept on the phone.
// SPDX-License-Identifier: MIT
//
// The game unlocks achievements through its Steam calls (rt_misc.cpp, rt_steam.cpp). Each unlock is written to
// achievements.txt in the save folder ("<index> <unix time>" per line), which the app reads for its list,
// and queued so the app can show the unlock pop-up.
//
// Games that reach Steam by name (rt_steam.cpp) also keep their stats and achievements in steam_stats.txt
// ("name<TAB>value" per line, achievements as "ach:<api name>"), the same file the 64-bit runtime keeps, which the
// app merges with the player's Steam account before and after playing (SteamStats.kt).
#include "rt_host.h"

#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace krt {

static uint32_t g_table = 0, g_stride = 0, g_count = 0;
static std::string g_file;
static std::vector<bool> g_have;
static std::deque<int> g_new;
static std::mutex g_mu;
static std::vector<std::string> g_names;   // the game's achievement API names in the app's list order (may be empty)

// ---------------------------------------------------------------- steam_stats.txt (g_mu held)
static std::map<std::string, std::string> g_stats;
static bool g_stats_loaded = false;
struct Progress { std::string ach, stat; double at; };
static std::vector<Progress> g_progress;   // achievements Steam unlocks itself when a stat reaches a value
static std::string stats_file() { return g_proc.save_dir + "/steam_stats.txt"; }
static std::string trim_eol(std::string l) { while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back(); return l; }
static void stats_load() {
    if (g_stats_loaded) return;
    g_stats_loaded = true;
    if (FILE* f = std::fopen((g_proc.save_dir + "/steam_progress.txt").c_str(), "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            std::string l = trim_eol(line);
            size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
            if (b != std::string::npos) g_progress.push_back({l.substr(0, a), l.substr(a + 1, b - a - 1), std::strtod(l.c_str() + b + 1, nullptr)});
        }
        std::fclose(f);
    }
    if (FILE* f = std::fopen(stats_file().c_str(), "r")) {
        char line[1024];
        while (std::fgets(line, sizeof line, f)) {
            std::string l = trim_eol(line);
            size_t t = l.find('\t');
            if (t != std::string::npos) g_stats[l.substr(0, t)] = l.substr(t + 1);
        }
        std::fclose(f);
    }
}
static void stats_save() {
    std::string tmp = stats_file() + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return;
    for (auto& [k, v] : g_stats) std::fprintf(f, "%s\t%s\n", k.c_str(), v.c_str());
    std::fclose(f);
    std::rename(tmp.c_str(), stats_file().c_str());
}

void achievements_configure(uint32_t table, uint32_t stride, uint32_t count, const std::string& save_dir) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_table = table; g_stride = stride; g_count = count;
    g_have.assign(count, false);
    g_file = save_dir + "/achievements.txt";
    if (FILE* f = fopen(g_file.c_str(), "r")) {
        int i;
        long long t;
        while (fscanf(f, "%d %lld", &i, &t) == 2)
            if (i >= 0 && i < (int)count) g_have[i] = true;
        fclose(f);
    }
}

bool achievements_enabled() { return g_count != 0; }

int achievement_index(uint32_t p) {
    if (!g_count || !p) return -1;
    // the game passes the name field of its own achievement record; work out which record
    if (g_stride && p >= g_table && p < g_table + g_stride * g_count && (p - g_table) % g_stride == 0) return (int)((p - g_table) / g_stride);
    // or a Steam API name, NEW_ACHIEVEMENT_1_<n>
    std::string s = gstr(p);
    const std::string pre = "NEW_ACHIEVEMENT_1_";
    if (s.compare(0, pre.size(), pre) == 0) {
        int i = atoi(s.c_str() + pre.size());
        if (i >= 0 && i < (int)g_count) return i;
    }
    return -1;
}

bool achievement_unlocked(int i) {
    std::lock_guard<std::mutex> lk(g_mu);
    return i >= 0 && i < (int)g_have.size() && g_have[i];
}

// (g_mu held) PocketKiln's list and pop-up
static void unlock_index_locked(int i) {
    if (i < 0 || i >= (int)g_have.size() || g_have[i]) return;
    g_have[i] = true;
    if (FILE* f = fopen(g_file.c_str(), "a")) {
        fprintf(f, "%d %lld\n", i, (long long)time(nullptr));
        fclose(f);
    }
    g_new.push_back(i);
    log("achievement unlocked: %d", i);
}

void achievement_unlock(int i) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (i < 0 || i >= (int)g_have.size() || g_have[i]) return;
    unlock_index_locked(i);
    if (i < (int)g_names.size() && !g_names[i].empty()) {   // and for Steam
        stats_load();
        g_stats["ach:" + g_names[i]] = "1";
        stats_save();
    }
}

// ---------------------------------------------------------------- by Steam API name
void set_achievement_names(const std::vector<std::string>& names) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_names = names;
}
// the list for games whose config has none: the app's names (set before the game starts)
void achievements_from_names(const std::string& save_dir) {
    size_t n;
    { std::lock_guard<std::mutex> lk(g_mu); n = g_names.size(); }
    if (n && !g_count) achievements_configure(0, 0, (uint32_t)n, save_dir);
}
// (g_mu held)
static void unlock_api_locked(const std::string& api) {
    stats_load();
    if (g_stats.count("ach:" + api)) return;
    log("Steam achievement unlocked: %s", api.c_str());
    g_stats["ach:" + api] = "1";
    stats_save();   // kept at once: a game that's ended from outside never reaches StoreStats
    for (size_t i = 0; i < g_names.size(); ++i) if (g_names[i] == api) unlock_index_locked((int)i);
}
static void check_progress_locked(const std::string& stat) {
    for (auto& p : g_progress) {
        if (p.stat != stat || g_stats.count("ach:" + p.ach)) continue;
        if (std::strtod(g_stats[stat].c_str(), nullptr) >= p.at) unlock_api_locked(p.ach);
    }
}
bool steam_ach_get(const std::string& api) { std::lock_guard<std::mutex> lk(g_mu); stats_load(); return g_stats.count("ach:" + api) != 0; }
void steam_ach_set(const std::string& api) { std::lock_guard<std::mutex> lk(g_mu); unlock_api_locked(api); }
void steam_ach_clear(const std::string& api) { std::lock_guard<std::mutex> lk(g_mu); stats_load(); g_stats.erase("ach:" + api); }
bool steam_stat_get(const std::string& name, std::string& value) {
    std::lock_guard<std::mutex> lk(g_mu);
    stats_load();
    auto it = g_stats.find(name);
    if (it == g_stats.end()) return false;
    value = it->second;
    return true;
}
void steam_stat_set(const std::string& name, const std::string& value) {
    std::lock_guard<std::mutex> lk(g_mu);
    stats_load();
    g_stats[name] = value;
    check_progress_locked(name);
}
std::vector<std::string> achievement_names() { std::lock_guard<std::mutex> lk(g_mu); return g_names; }
void steam_stats_store() { std::lock_guard<std::mutex> lk(g_mu); stats_load(); stats_save(); }

} // namespace krt

// Next newly unlocked achievement for the pop-up, or -1.
extern "C" int kiln_poll_achievement() {
    std::lock_guard<std::mutex> lk(krt::g_mu);
    if (krt::g_new.empty()) return -1;
    int i = krt::g_new.front();
    krt::g_new.pop_front();
    return i;
}
