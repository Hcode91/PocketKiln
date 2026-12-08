// PocketKiln runtime - achievements kept on the phone.
// SPDX-License-Identifier: MIT
//
// The game unlocks achievements through its Steam calls (rt_misc.cpp). Each unlock is written to
// achievements.txt in the save folder ("<index> <unix time>" per line), which the app reads for its list,
// and queued so the app can show the unlock pop-up.
#include "rt_host.h"

#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace krt {

static uint32_t g_table = 0, g_stride = 0, g_count = 0;
static std::string g_file;
static std::vector<bool> g_have;
static std::deque<int> g_new;
static std::mutex g_mu;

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

void achievement_unlock(int i) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (i < 0 || i >= (int)g_have.size() || g_have[i]) return;
    g_have[i] = true;
    if (FILE* f = fopen(g_file.c_str(), "a")) {
        fprintf(f, "%d %lld\n", i, (long long)time(nullptr));
        fclose(f);
    }
    g_new.push_back(i);
    log("achievement unlocked: %d", i);
}

} // namespace krt

// Next newly unlocked achievement for the pop-up, or -1.
extern "C" int kiln_poll_achievement() {
    std::lock_guard<std::mutex> lk(krt::g_mu);
    if (krt::g_new.empty()) return -1;
    int i = krt::g_new.front();
    krt::g_new.pop_front();
    return i;
}
