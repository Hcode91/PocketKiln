// PocketKiln runtime - Steam's interfaces for 32-bit games that need Steam running ("steam_running" in the config).
//
// A game built with Steamworks SDK 1.37 or later reaches Steam through a CSteamAPIContext: a list of interface
// pointers (ISteamClient, ISteamUser, ISteamFriends...) its SteamUser()-style accessors read. Here that context is
// filled with stand-in interfaces: Steam is signed in and offline, the game is owned and in English, there are no
// friends, items, workshop files or cloud files, and nothing is ever finished on Steam's side.
//
// Interfaces are C++ objects: their methods are thiscall (this in ecx, the method pops its stack arguments), so every
// method needs its exact argument count. Methods not written out below stop the game with a message naming the
// interface and the method's place in it, so a game that needs one says so.
// SPDX-License-Identifier: MIT
#include "rt_host.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <utility>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

namespace {

// the interfaces in a CSteamAPIContext, in its order
const char* const k_ifaces[] = {"ISteamClient", "ISteamUser", "ISteamFriends", "ISteamUtils", "ISteamMatchmaking",
                                "ISteamUserStats", "ISteamApps", "ISteamMatchmakingServers", "ISteamNetworking",
                                "ISteamRemoteStorage", "ISteamScreenshots", "ISteamHTTP", "ISteamController", "ISteamUGC",
                                "ISteamAppList", "ISteamMusic", "ISteamMusicRemote", "ISteamHTMLSurface", "ISteamInventory",
                                "ISteamVideo", "ISteamParentalSettings"};
constexpr int k_niface = sizeof k_ifaces / sizeof k_ifaces[0];
constexpr int k_nmethods = 64;
uint32_t g_app = 0;

template <int I, int M> void trap(KCpu*) { fatal("Steam: %s method %d isn't implemented (its arguments aren't known)", k_ifaces[I], M); }
template <int I, int... M> std::vector<HostFn> traps(std::integer_sequence<int, M...>) { return {trap<I, M>...}; }

// returns: a value, after popping n stack arguments (thiscall)
template <int N, uint32_t V> void R(KCpu* c) { ret(c, N, V); }
// a 64-bit result (SteamAPICall_t, uint64): 0 in edx:eax
template <int N> void R64(KCpu* c) { c->edx = 0; ret(c, N, 0); }
uint32_t gstring(const char* s) {
    static std::vector<std::pair<std::string, uint32_t>> kept;
    for (auto& [k, v] : kept) if (k == s) return v;
    uint32_t p = gstrdup(s);
    kept.push_back({s, p});
    return p;
}
const uint64_t k_steam_id = 0x0110000100000001ull;   // an individual account in the public universe
void write_id(uint32_t p) { if (p) { wr32(p, (uint32_t)k_steam_id); wr32(p + 4, (uint32_t)(k_steam_id >> 32)); } }

// ---------------------------------------------------------------- ISteamApps008
void Apps_Language(KCpu* c) { ret(c, 0, gstring("english")); }
void Apps_GetCurrentBetaName(KCpu* c) { ret(c, 2, 0); }
void Apps_GetAppInstallDir(KCpu* c) {   // (app, buffer, size): the game's folder
    std::string d = "C:\\Game";
    if (A(1) && A(2) > d.size()) gputs(A(1), d);
    ret(c, 3, (uint32_t)d.size());
}
void Apps_GetAppOwner(KCpu* c) { write_id(A(0)); ret(c, 1, A(0)); }   // CSteamID returned through a hidden pointer
std::vector<std::pair<int, HostFn>> apps() {
    return {{0, R<0, 1>}, {1, R<0, 0>}, {2, R<0, 0>}, {3, R<0, 0>}, {4, Apps_Language}, {5, Apps_Language}, {6, R<1, 1>},
            {7, R<1, 0>}, {8, R<1, 0>}, {9, R<0, 0>}, {10, R<0, 0>}, {11, R<5, 0>}, {12, R<1, 0>}, {13, R<1, 0>},
            {14, R<1, 0>}, {15, Apps_GetCurrentBetaName}, {16, R<1, 0>}, {17, R<3, 0>}, {18, Apps_GetAppInstallDir},
            {19, R<1, 1>}, {20, Apps_GetAppOwner}, {21, R<1, 0>}, {22, R<3, 0>}, {23, R<0, 0>}, {24, R<0, 0>}, {25, R64<1>}};
}

// ---------------------------------------------------------------- ISteamUser019
void User_GetSteamID(KCpu* c) { write_id(A(0)); ret(c, 1, A(0)); }
void User_GetUserDataFolder(KCpu* c) { ret(c, 2, 0); }
void User_GetAvailableVoice(KCpu* c) { if (A(0)) wr32(A(0), 0); if (A(1)) wr32(A(1), 0); ret(c, 3, 2); }   // k_EVoiceResultNotRecording
std::vector<std::pair<int, HostFn>> user() {
    return {{0, R<0, 1>}, {1, R<0, 1>}, {2, User_GetSteamID}, {3, R<7, 0>}, {4, R<2, 0>}, {5, R<4, 0>},
            {6, User_GetUserDataFolder}, {7, R<0, 0>}, {8, R<0, 0>}, {9, User_GetAvailableVoice}, {10, R<9, 2>}, {11, R<6, 2>},
            {12, R<0, 11025>}, {13, R<3, 0>}, {14, R<4, 1>}, {15, R<2, 0>}, {16, R<1, 0>}, {17, R<3, 0>}, {18, R<0, 0>},
            {19, R<4, 0>}, {20, R64<2>}, {21, R<3, 0>}, {22, R<2, 0>}, {23, R<0, 1>}, {24, R64<1>}, {25, R<0, 0>},
            {26, R<0, 0>}, {27, R<0, 0>}, {28, R<0, 0>}};
}

// ---------------------------------------------------------------- ISteamUtils009
void Utils_ServerTime(KCpu* c) { ret(c, 0, (uint32_t)time(nullptr)); }
void Utils_Country(KCpu* c) { ret(c, 0, gstring("GB")); }
void Utils_AppID(KCpu* c) { ret(c, 0, g_app); }
void Utils_Language(KCpu* c) { ret(c, 0, gstring("english")); }
void Utils_ApiCallCompleted(KCpu* c) { if (A(2)) wr8(A(2), 1); ret(c, 3, 0); }   // (call as two dwords, bool* failed)
void Utils_ApiCallResult(KCpu* c) { if (A(5)) wr8(A(5), 1); ret(c, 6, 0); }
std::vector<std::pair<int, HostFn>> utils() {
    return {{0, R<0, 60>}, {1, R<0, 60>}, {2, R<0, 1>}, {3, Utils_ServerTime}, {4, Utils_Country}, {5, R<3, 0>}, {6, R<3, 0>},
            {7, R<2, 0>}, {8, R<0, 255>}, {9, Utils_AppID}, {10, R<1, 0>}, {11, Utils_ApiCallCompleted}, {12, R<2, 0>},
            {13, Utils_ApiCallResult}, {14, R<0, 0>}, {15, R<0, 0>}, {16, R<1, 0>}, {17, R<0, 0>}, {18, R<0, 0>},
            {19, R64<1>}, {20, R<5, 0>}, {21, R<0, 0>}, {22, R<2, 0>}, {23, Utils_Language}, {24, R<0, 0>}, {25, R<2, 0>},
            {26, R<0, 0>}, {27, R<0, 0>}};
}

// ---------------------------------------------------------------- ISteamUserStats011: stats arrive at once, and what
// the game sets is kept in steam_stats.txt (rt_achieve.cpp), which the app sends to the player's Steam account.
// MSVC lays overloaded virtual methods out in reverse order, so GetStat(float) comes before GetStat(int32) and
// SetStat(float) before SetStat(int32).
void post_stats(int id) {   // UserStatsReceived_t (1101) / UserStatsStored_t (1102): game id, result OK, user
    uint8_t d[24] = {};
    std::memcpy(d, &g_app, 4);
    uint32_t ok = 1;
    std::memcpy(d + 8, &ok, 4);
    if (id == 1101) std::memcpy(d + 16, &k_steam_id, 8);
    steam_post(id, d, id == 1101 ? 24 : 16);
}
std::string name_arg(KCpu* c, int n) { return A(n) ? gstr(A(n)) : std::string(); }
void Stats_Request(KCpu* c) { post_stats(1101); ret(c, 0, 1); }
void Stats_Store(KCpu* c) { steam_stats_store(); post_stats(1102); ret(c, 0, 1); }
void Stats_GetFloat(KCpu* c) {   // (name, float*)
    std::string v;
    float f = steam_stat_get(name_arg(c, 0), v) ? std::strtof(v.c_str(), nullptr) : 0.0f;
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    if (A(1)) wr32(A(1), bits);
    ret(c, 2, 1);
}
void Stats_GetInt(KCpu* c) {     // (name, int32*)
    std::string v;
    if (A(1)) wr32(A(1), steam_stat_get(name_arg(c, 0), v) ? (uint32_t)std::strtol(v.c_str(), nullptr, 10) : 0);
    ret(c, 2, 1);
}
void Stats_SetFloat(KCpu* c) {   // (name, float)
    uint32_t bits = A(1);
    float f;
    std::memcpy(&f, &bits, 4);
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.9g", (double)f);
    steam_stat_set(name_arg(c, 0), buf);
    ret(c, 2, 1);
}
void Stats_SetInt(KCpu* c) { steam_stat_set(name_arg(c, 0), std::to_string((int32_t)A(1))); ret(c, 2, 1); }   // (name, int32)
void Stats_GetAchievement(KCpu* c) { if (A(1)) wr8(A(1), steam_ach_get(name_arg(c, 0)) ? 1 : 0); ret(c, 2, 1); }   // (name, bool*)
void Stats_SetAchievement(KCpu* c) { steam_ach_set(name_arg(c, 0)); ret(c, 1, 1); }                               // (name)
void Stats_ClearAchievement(KCpu* c) { steam_ach_clear(name_arg(c, 0)); ret(c, 1, 1); }
void Stats_GetAchievementAndTime(KCpu* c) {   // (name, bool*, uint32* unlock time)
    bool have = steam_ach_get(name_arg(c, 0));
    if (A(1)) wr8(A(1), have ? 1 : 0);
    if (A(2)) wr32(A(2), have ? (uint32_t)time(nullptr) : 0);
    ret(c, 3, 1);
}
void Stats_NumAchievements(KCpu* c) { ret(c, 0, (uint32_t)achievement_names().size()); }
void Stats_AchievementName(KCpu* c) {   // (index) -> const char*
    auto n = achievement_names();
    ret(c, 1, A(0) < n.size() ? gstring(n[A(0)].c_str()) : 0);
}
std::vector<std::pair<int, HostFn>> user_stats() {
    // RequestCurrentStats, GetStat (float, then int32), SetStat (float, then int32), UpdateAvgRateStat, GetAchievement,
    // SetAchievement, ClearAchievement, GetAchievementAndUnlockTime, StoreStats, GetAchievementIcon,
    // GetAchievementDisplayAttribute, IndicateAchievementProgress, GetNumAchievements, GetAchievementName
    return {{0, Stats_Request}, {1, Stats_GetFloat}, {2, Stats_GetInt}, {3, Stats_SetFloat}, {4, Stats_SetInt}, {5, R<4, 1>},
            {6, Stats_GetAchievement}, {7, Stats_SetAchievement}, {8, Stats_ClearAchievement}, {9, Stats_GetAchievementAndTime},
            {10, Stats_Store}, {11, R<1, 0>}, {12, R<2, 0>}, {13, R<3, 1>}, {14, Stats_NumAchievements}, {15, Stats_AchievementName}};
}

// ---------------------------------------------------------------- ISteamFriends015 (the start of it)
void Friends_Name(KCpu* c) { ret(c, 0, gstring("Player")); }
std::vector<std::pair<int, HostFn>> friends() {
    // GetPersonaName, SetPersonaName, GetPersonaState, GetFriendCount
    return {{0, Friends_Name}, {1, R64<1>}, {2, R<0, 1>}, {3, R<1, 0>}};
}

// ---------------------------------------------------------------- ISteamClient017
uint32_t g_iface[k_niface];
// the interface for a version string ("SteamUser019" -> ISteamUser)
uint32_t iface_for(const std::string& ver) {
    static const struct { const char* prefix; int i; } map[] = {
        {"SteamUser0", 1}, {"SteamFriends0", 2}, {"SteamUtils0", 3}, {"SteamMatchMaking0", 4}, {"STEAMUSERSTATS_", 5},
        {"STEAMAPPS_", 6}, {"SteamMatchMakingServers0", 7}, {"SteamNetworking0", 8}, {"STEAMREMOTESTORAGE_", 9},
        {"STEAMSCREENSHOTS_", 10}, {"STEAMHTTP_", 11}, {"SteamController0", 12}, {"STEAMUGC_", 13}, {"STEAMAPPLIST_", 14},
        {"STEAMMUSIC_", 15}, {"STEAMMUSICREMOTE_", 16}, {"STEAMHTMLSURFACE_", 17}, {"STEAMINVENTORY_", 18}, {"STEAMVIDEO_", 19},
        {"STEAMPARENTALSETTINGS_", 20}, {"SteamClient0", 0}};
    for (auto& m : map) if (ver.compare(0, std::strlen(m.prefix), m.prefix) == 0) {
        if (m.i == 16 && ver.find("MUSICREMOTE") == std::string::npos) continue;
        return g_iface[m.i];
    }
    return 0;
}
void Client_GetInterface3(KCpu* c) { ret(c, 3, A(2) ? iface_for(gstr(A(2))) : 0); }   // (user, pipe, version)
void Client_GetInterface2(KCpu* c) { ret(c, 2, A(1) ? iface_for(gstr(A(1))) : 0); }   // (pipe, version)
std::vector<std::pair<int, HostFn>> client() {
    return {{0, R<0, 1>}, {1, R<1, 1>}, {2, R<1, 1>}, {3, R<2, 1>}, {4, R<2, 0>}, {5, Client_GetInterface3}, {6, R<3, 0>},
            {7, R<2, 0>}, {8, Client_GetInterface3}, {9, Client_GetInterface2}, {10, Client_GetInterface3},
            {11, Client_GetInterface3}, {12, Client_GetInterface3}, {13, Client_GetInterface3}, {14, R<3, 0>},
            {15, Client_GetInterface3}, {16, Client_GetInterface3}, {17, Client_GetInterface3}, {18, Client_GetInterface3},
            {19, R<0, 0>}, {20, R<0, 0>}, {21, R<1, 0>}, {22, R<0, 1>}, {23, Client_GetInterface3}, {24, R<3, 0>},
            {25, Client_GetInterface3}, {26, Client_GetInterface3}, {27, Client_GetInterface3}, {28, Client_GetInterface3},
            {29, Client_GetInterface3}, {30, Client_GetInterface3}, {31, R<1, 0>}, {32, R<1, 0>}, {33, R<1, 0>},
            {34, Client_GetInterface3}, {35, Client_GetInterface3}, {36, Client_GetInterface3}};
}

template <int I> uint32_t make_iface(std::vector<std::pair<int, HostFn>> known) {
    static ComClass cls{k_ifaces[I]};
    std::vector<HostFn> fns = traps<I>(std::make_integer_sequence<int, k_nmethods>{});
    for (auto& [m, f] : known) fns[m] = f;
    static std::vector<std::string> names;   // "ISteamUtils#11": what the call reports show
    for (int m = 0; m < k_nmethods; ++m) names.push_back(std::string(k_ifaces[I]) + "#" + std::to_string(m));
    for (int m = 0; m < k_nmethods; ++m) cls.methods.push_back({names[m].c_str(), 0, fns[m]});
    return com_new(cls, nullptr);
}
template <int... I> void make_all(std::integer_sequence<int, I...>) {
    auto known = [](int i) -> std::vector<std::pair<int, HostFn>> {
        switch (i) {
        case 0: return client(); case 1: return user(); case 2: return friends(); case 3: return utils();
        case 5: return user_stats(); case 6: return apps(); default: return {};
        }
    };
    ((g_iface[I] = make_iface<I>(known(I))), ...);
}

} // namespace

// fills a CSteamAPIContext (k_niface pointers) with the stand-in interfaces
void steam_context_fill(uint32_t ctx, uint32_t app) {
    static bool made = false;
    if (!made) { made = true; g_app = app; make_all(std::make_integer_sequence<int, k_niface>{}); log("Steam stand-in: interfaces made"); }
    for (int i = 0; i < k_niface; ++i) wr32(ctx + 4 * i, g_iface[i]);
}
uint32_t steam_client_interface(uint32_t app) {
    uint32_t tmp = galloc(4 * k_niface, true);
    steam_context_fill(tmp, app);
    return g_iface[0];
}

} // namespace krt
