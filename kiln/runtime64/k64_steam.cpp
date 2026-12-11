// PocketKiln 64-bit runtime - Steam achievements kept on the phone.
// SPDX-License-Identifier: MIT
//
// GameMaker games talk to Steam through GameMaker's Steamworks extension (Steamworks_x64.dll). This stands in for
// the handful of its functions that achievements need. The app passes the game's achievement API names in the
// game's own list order (set_achievement_names); each unlock is appended to achievements.txt in the save folder as
// "<index> <unix time>", the same file the 32-bit runtime writes, and queued for the app's unlock pop-up.
//
// With no achievement list the DLL's functions stay missing, so the game behaves as it does without Steam.
#include "k64_host.h"

#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace k64 {

#define A(n) arg(c, n)
#define FN(name) static void name(K64* c)

static std::mutex g_mu;
static std::vector<std::string> g_names;    // API names, in the order the app lists them
static std::vector<bool> g_have;
static std::deque<int> g_new;
static std::string g_file;

void set_achievement_names(const std::vector<std::string>& names) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_names = names;
}

static void achievements_load(const std::string& save_dir) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_have.assign(g_names.size(), false);
    g_new.clear();
    g_file = save_dir + "/achievements.txt";
    if (FILE* f = fopen(g_file.c_str(), "r")) {
        int i;
        long long t;
        while (fscanf(f, "%d %lld", &i, &t) == 2)
            if (i >= 0 && i < (int)g_have.size()) g_have[i] = true;
        fclose(f);
    }
}

static int index_of(const std::string& api) {
    for (size_t i = 0; i < g_names.size(); i++)
        if (g_names[i] == api) return (int)i;
    return -1;
}

// Steamworks_x64.dll functions are plain C functions: string arguments are char pointers and double ones come in
// the xmm register of their position (Win64); they return a double in xmm0, or a char pointer.
static std::string arg_string(K64* c, int i) { return A(i) ? gstr(A(i), 256) : std::string(); }

FN(steam_init) { retf(c, 1); }
FN(steam_initialised) { retf(c, 1); }
FN(steam_stats_ready) { retf(c, 1); }
FN(steam_update) { retf(c, 0); }
FN(steam_is_screenshot_requested) { retf(c, 0); }
FN(steam_send_screenshot) { retf(c, 0); }
FN(steam_get_achievement) {
    std::string api = arg_string(c, 0);
    bool have;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        int i = index_of(api);
        have = i >= 0 && g_have[i];
    }
    retf(c, have ? 1 : 0);
}
FN(steam_set_achievement) {
    std::string api = arg_string(c, 0);
    std::lock_guard<std::mutex> lk(g_mu);
    int i = index_of(api);
    if (i < 0) {
        log("steam_set_achievement(%s): not in this game's list", api.c_str());
        retf(c, 0);
        return;
    }
    if (!g_have[i]) {
        g_have[i] = true;
        if (FILE* f = fopen(g_file.c_str(), "a")) {
            fprintf(f, "%d %lld\n", i, (long long)time(nullptr));
            fclose(f);
        }
        g_new.push_back(i);
        log("achievement unlocked: %d %s", i, api.c_str());
    }
    retf(c, 1);
}
// an unlock from a game that uses steam_api64.dll (k64_winmore.cpp): into the same list and pop-up
void steam_unlocked(const std::string& api) {
    std::lock_guard<std::mutex> lk(g_mu);
    int i = index_of(api);
    if (i < 0 || i >= (int)g_have.size() || g_have[i]) return;
    g_have[i] = true;
    if (FILE* f = fopen(g_file.c_str(), "a")) {
        fprintf(f, "%d %lld\n", i, (long long)time(nullptr));
        fclose(f);
    }
    g_new.push_back(i);
}
// Unlocks stay: clearing one (games do that only for testing) is ignored.
FN(steam_clear_achievement) { retf(c, 0); }
// A plain DLL function returning a string
FN(steam_shutdown) {
    static const char empty[1] = "";
    ret(c, (uint64_t)(uintptr_t)empty);
}

void register_steam(const std::string& save_dir) {
    achievements_load(save_dir);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_names.empty()) return;
        log("Steam achievements: %zu in this game's list", g_names.size());
    }
#define R(name) reg_import("steamworks_x64.dll", #name, name)
    R(steam_init); R(steam_initialised); R(steam_stats_ready); R(steam_update);
    R(steam_is_screenshot_requested); R(steam_send_screenshot);
    R(steam_get_achievement); R(steam_set_achievement); R(steam_clear_achievement);
    R(steam_shutdown);
#undef R
}

} // namespace k64

// Next newly unlocked achievement for the pop-up, or -1.
extern "C" int kiln_poll_achievement64() {
    std::lock_guard<std::mutex> lk(k64::g_mu);
    if (k64::g_new.empty()) return -1;
    int i = k64::g_new.front();
    k64::g_new.pop_front();
    return i;
}
