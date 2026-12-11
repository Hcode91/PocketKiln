// PocketKiln - a stand-in for the GodotSteam plugin, for Godot games run on Android.
// SPDX-License-Identifier: MIT
//
// Godot games sold on Steam often use GodotSteam (https://godotsteam.com), a plugin that adds a "Steam" class and
// singleton. Its config names a library per platform, and on Android Godot looks for that library by file name among
// the app's own. Without one, every script that mentions Steam fails to load. This library has the same file name
// and adds a Steam class with the GodotSteam methods, signals and constants games use, answering as Steam does when
// it isn't running: steamInitEx() reports failure and restartAppIfNecessary() false, so games carry on without Steam
// (no achievements, leaderboards or cloud saves). Built with Godot's C interface only (no godot-cpp).
//
// Methods take any arguments (vararg) and return a plain value; a game that checks steamInitEx's status never calls
// the rest, but they have to exist for its scripts to load.
#include "gdextension_interface.h"

#include <cstdint>
#include <cstring>

namespace {

GDExtensionInterfaceGetProcAddress gp;
GDExtensionClassLibraryPtr g_lib;

GDExtensionInterfaceStringNameNewWithLatin1Chars sn_new;
GDExtensionInterfaceStringNewWithUtf8Chars str_new;
GDExtensionInterfaceClassdbRegisterExtensionClass4 reg_class;
GDExtensionInterfaceClassdbRegisterExtensionClassMethod reg_method;
GDExtensionInterfaceClassdbRegisterExtensionClassIntegerConstant reg_const;
GDExtensionInterfaceClassdbRegisterExtensionClassSignal reg_signal;
GDExtensionInterfaceClassdbUnregisterExtensionClass unreg_class;
GDExtensionInterfaceClassdbConstructObject2 construct;
GDExtensionInterfaceObjectSetInstance set_instance;
GDExtensionInterfaceObjectDestroy destroy_object;
GDExtensionInterfaceGlobalGetSingleton get_singleton;
GDExtensionInterfaceClassdbGetMethodBind get_method_bind;
GDExtensionInterfaceObjectMethodBindPtrcall ptrcall;
GDExtensionInterfaceGetVariantFromTypeConstructor from_type;
GDExtensionInterfaceVariantGetPtrConstructor ptr_constructor;
GDExtensionInterfaceVariantGetPtrDestructor ptr_destructor;
GDExtensionInterfaceVariantGetPtrKeyedSetter keyed_setter;
GDExtensionInterfaceVariantNewNil new_nil;
GDExtensionInterfaceVariantDestroy variant_destroy;

// Opaque storage for Godot's value types (sizes as in a 64-bit build with single-precision floats).
struct SN { void* p = nullptr; };          // StringName
struct Str { void* p = nullptr; };         // String
struct Dict { void* p = nullptr; };        // Dictionary
struct Var { alignas(8) uint8_t b[24] = {}; };  // Variant

// A StringName for a literal (kept for the life of the library).
SN* name(const char* s) {
    SN* n = new SN;
    sn_new(n, s, true);
    return n;
}

// --- return values ---
void ret_bool(GDExtensionVariantPtr r, bool v) {
    GDExtensionBool b = v;
    from_type(GDEXTENSION_VARIANT_TYPE_BOOL)(r, &b);
}
void ret_int(GDExtensionVariantPtr r, int64_t v) { from_type(GDEXTENSION_VARIANT_TYPE_INT)(r, &v); }
void ret_string(GDExtensionVariantPtr r, const char* v) {
    Str s;
    str_new(&s, v);
    from_type(GDEXTENSION_VARIANT_TYPE_STRING)(r, &s);
    ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING)(&s);
}
// A Dictionary of (key, value) pairs, values being ints, bools or strings as given by the callers below.
struct Entry { const char* key; int kind; int64_t i; const char* s; };   // kind: 0 int, 1 bool, 2 string
void ret_dict(GDExtensionVariantPtr r, const Entry* e, int n) {
    Dict d;
    ptr_constructor(GDEXTENSION_VARIANT_TYPE_DICTIONARY, 0)(&d, nullptr);
    for (int k = 0; k < n; ++k) {
        Var key, val;
        ret_string(&key, e[k].key);
        if (e[k].kind == 0) ret_int(&val, e[k].i);
        else if (e[k].kind == 1) ret_bool(&val, e[k].i != 0);
        else ret_string(&val, e[k].s);
        keyed_setter(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(&d, &key, &val);
        variant_destroy(&key);
        variant_destroy(&val);
    }
    from_type(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(r, &d);
    ptr_destructor(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(&d);
}

// What each method answers, Steam not running.
enum Answer { NIL, FALSE, ZERO, EMPTY_STRING, INIT_FAILED, NO_ACHIEVEMENT, EMPTY_DICT };
struct Method { const char* name; Answer answer; };
const Method kMethods[] = {
    // start-up
    {"restartAppIfNecessary", FALSE}, {"steamInit", FALSE}, {"steamInitEx", INIT_FAILED}, {"steamShutdown", NIL},
    {"isSteamRunning", FALSE}, {"run_callbacks", NIL}, {"getSteamID", ZERO}, {"getAppID", ZERO}, {"loggedOn", FALSE},
    {"isSteamRunningOnSteamDeck", FALSE}, {"isSubscribed", FALSE}, {"isDLCInstalled", FALSE}, {"getDLCCount", ZERO},
    {"getCurrentGameLanguage", EMPTY_STRING}, {"getSteamUILanguage", EMPTY_STRING}, {"getPersonaName", EMPTY_STRING},
    {"getServerRealTime", ZERO}, {"isOverlayEnabled", FALSE}, {"activateGameOverlay", NIL},
    {"activateGameOverlayToWebPage", NIL}, {"hookScreenshots", NIL}, {"writeScreenshot", ZERO},
    {"triggerScreenshot", NIL}, {"showGamepadTextInput", FALSE}, {"showFloatingGamepadTextInput", FALSE},
    {"getEnteredGamepadTextInput", EMPTY_DICT},
    // stats and achievements
    {"requestCurrentStats", FALSE}, {"requestUserStats", NIL}, {"requestGlobalStats", NIL}, {"storeStats", FALSE},
    {"resetAllStats", FALSE}, {"getAchievement", NO_ACHIEVEMENT}, {"setAchievement", FALSE},
    {"clearAchievement", FALSE}, {"getNumAchievements", ZERO}, {"getAchievementName", EMPTY_STRING},
    {"indicateAchievementProgress", FALSE}, {"getStatInt", ZERO}, {"getStatFloat", ZERO}, {"setStatInt", FALSE},
    {"setStatFloat", FALSE}, {"getGlobalStatInt", ZERO}, {"getGlobalStatFloat", ZERO},
    // leaderboards
    {"findLeaderboard", NIL}, {"findOrCreateLeaderboard", NIL}, {"getLeaderboardName", EMPTY_STRING},
    {"getLeaderboardEntryCount", ZERO}, {"downloadLeaderboardEntries", NIL},
    {"downloadLeaderboardEntriesForUsers", NIL}, {"uploadLeaderboardScore", NIL},
    // friends and presence
    {"getPlayerAvatar", NIL}, {"getFriendPersonaName", EMPTY_STRING}, {"hasFriend", FALSE},
    {"getFriendCount", ZERO}, {"setRichPresence", FALSE}, {"clearRichPresence", NIL},
    // cloud
    {"isCloudEnabledForApp", FALSE}, {"isCloudEnabledForAccount", FALSE}, {"fileExists", FALSE},
    {"fileWrite", FALSE}, {"fileDelete", FALSE},
};

void method_call(void* ud, GDExtensionClassInstancePtr, const GDExtensionConstVariantPtr*, GDExtensionInt,
                 GDExtensionVariantPtr r, GDExtensionCallError* err) {
    err->error = GDEXTENSION_CALL_OK;
    switch (((const Method*)ud)->answer) {
    case NIL: new_nil(r); break;
    case FALSE: ret_bool(r, false); break;
    case ZERO: ret_int(r, 0); break;
    case EMPTY_STRING: ret_string(r, ""); break;
    case INIT_FAILED: {
        // GodotSteam's status 2: the Steam client isn't running
        const Entry e[] = {{"status", 0, 2, nullptr}, {"verbal", 2, 0, "Steam isn't available on Android (PocketKiln)"}};
        ret_dict(r, e, 2);
        break;
    }
    case NO_ACHIEVEMENT: {
        const Entry e[] = {{"ret", 1, 0, nullptr}, {"achieved", 1, 0, nullptr}};
        ret_dict(r, e, 2);
        break;
    }
    case EMPTY_DICT: ret_dict(r, nullptr, 0); break;
    }
}
// Vararg methods are always called through method_call; this is only here because Godot wants one.
void method_ptrcall(void*, GDExtensionClassInstancePtr, const GDExtensionConstTypePtr*, GDExtensionTypePtr) {}

// Signals games connect to (never emitted).
const char* const kSignals[] = {
    "steamworks_error", "current_stats_received", "user_stats_received", "user_stats_stored",
    "user_achievement_stored", "global_stats_received", "leaderboard_find_result", "leaderboard_scores_downloaded",
    "leaderboard_score_uploaded", "leaderboard_ugc_set", "avatar_loaded", "avatar_image_loaded",
    "screenshot_ready", "screenshot_requested", "gamepad_text_input_dismissed", "overlay_toggled",
    "dlc_installed", "persona_state_change", "join_requested", "file_write_async_complete", "file_read_async_complete",
};

// Constants, under the enums GodotSteam declares them in.
struct Const { const char* enum_name; const char* name; int64_t value; bool bitfield; };
const Const kConsts[] = {
    {"AvatarSizes", "AVATAR_SMALL", 1, false}, {"AvatarSizes", "AVATAR_MEDIUM", 2, false},
    {"AvatarSizes", "AVATAR_LARGE", 3, false},
    {"FriendFlags", "FRIEND_FLAG_NONE", 0, true}, {"FriendFlags", "FRIEND_FLAG_BLOCKED", 1, true},
    {"FriendFlags", "FRIEND_FLAG_FRIENDSHIP_REQUESTED", 2, true}, {"FriendFlags", "FRIEND_FLAG_IMMEDIATE", 4, true},
    {"FriendFlags", "FRIEND_FLAG_ALL", 65535, true},
    {"GamepadTextInputMode", "GAMEPAD_TEXT_INPUT_MODE_NORMAL", 0, false},
    {"GamepadTextInputMode", "GAMEPAD_TEXT_INPUT_MODE_PASSWORD", 1, false},
    {"GamepadTextInputLineMode", "GAMEPAD_TEXT_INPUT_LINE_MODE_SINGLE_LINE", 0, false},
    {"GamepadTextInputLineMode", "GAMEPAD_TEXT_INPUT_LINE_MODE_MULTIPLE_LINES", 1, false},
    {"LeaderboardDataRequest", "LEADERBOARD_DATA_REQUEST_GLOBAL", 0, false},
    {"LeaderboardDataRequest", "LEADERBOARD_DATA_REQUEST_GLOBAL_AROUND_USER", 1, false},
    {"LeaderboardDataRequest", "LEADERBOARD_DATA_REQUEST_FRIENDS", 2, false},
    {"LeaderboardDataRequest", "LEADERBOARD_DATA_REQUEST_USERS", 3, false},
    {"LeaderboardDisplayType", "LEADERBOARD_DISPLAY_TYPE_NONE", 0, false},
    {"LeaderboardDisplayType", "LEADERBOARD_DISPLAY_TYPE_NUMERIC", 1, false},
    {"LeaderboardDisplayType", "LEADERBOARD_DISPLAY_TYPE_TIME_SECONDS", 2, false},
    {"LeaderboardDisplayType", "LEADERBOARD_DISPLAY_TYPE_TIME_MILLISECONDS", 3, false},
    {"LeaderboardSortMethod", "LEADERBOARD_SORT_METHOD_NONE", 0, false},
    {"LeaderboardSortMethod", "LEADERBOARD_SORT_METHOD_ASCENDING", 1, false},
    {"LeaderboardSortMethod", "LEADERBOARD_SORT_METHOD_DESCENDING", 2, false},
    {"LeaderboardUploadScoreMethod", "LEADERBOARD_UPLOAD_SCORE_METHOD_NONE", 0, false},
    {"LeaderboardUploadScoreMethod", "LEADERBOARD_UPLOAD_SCORE_METHOD_KEEP_BEST", 1, false},
    {"LeaderboardUploadScoreMethod", "LEADERBOARD_UPLOAD_SCORE_METHOD_FORCE_UPDATE", 2, false},
    {"OverlayToStoreFlag", "OVERLAY_TO_STORE_FLAG_NONE", 0, false},
    {"OverlayToStoreFlag", "OVERLAY_TO_STORE_FLAG_ADD_TO_CART", 1, false},
};

int g_instance;                     // the class keeps no state
GDExtensionObjectPtr g_singleton;
SN* g_class;

GDExtensionObjectPtr create_instance(void*, GDExtensionBool) {
    GDExtensionObjectPtr o = construct(name("Object"));
    set_instance(o, g_class, &g_instance);
    return o;
}
void free_instance(void*, GDExtensionClassInstancePtr) {}

// Engine.register_singleton / unregister_singleton (hashes from Godot's extension_api.json; stable across 4.x)
void engine_call(const char* method, int64_t hash, bool with_object) {
    GDExtensionObjectPtr engine = get_singleton(name("Engine"));
    GDExtensionMethodBindPtr mb = get_method_bind(name("Engine"), name(method), hash);
    if (!engine || !mb) return;
    GDExtensionConstTypePtr args[2] = {g_class, &g_singleton};
    ptrcall(mb, engine, args, nullptr);
    (void)with_object;
}

void initialize(void*, GDExtensionInitializationLevel level) {
    if (level != GDEXTENSION_INITIALIZATION_SCENE) return;
    g_class = name("Steam");
    GDExtensionClassCreationInfo4 info = {};
    info.is_exposed = true;
    info.create_instance_func = create_instance;
    info.free_instance_func = free_instance;
    reg_class(g_lib, g_class, name("Object"), &info);

    Str empty;
    str_new(&empty, "");
    for (const Method& m : kMethods) {
        GDExtensionPropertyInfo ret = {GDEXTENSION_VARIANT_TYPE_NIL, name(""), name(""), 0, &empty, 131072};   // any value
        GDExtensionClassMethodInfo mi = {};
        mi.name = name(m.name);
        mi.method_userdata = (void*)&m;
        mi.call_func = method_call;
        mi.ptrcall_func = method_ptrcall;
        mi.method_flags = GDEXTENSION_METHOD_FLAGS_DEFAULT | GDEXTENSION_METHOD_FLAG_VARARG;
        mi.has_return_value = true;
        mi.return_value_info = &ret;
        reg_method(g_lib, g_class, &mi);
    }
    for (const char* s : kSignals) reg_signal(g_lib, g_class, name(s), nullptr, 0);
    for (const Const& c : kConsts) reg_const(g_lib, g_class, name(c.enum_name), name(c.name), c.value, c.bitfield);

    g_singleton = construct(g_class);
    engine_call("register_singleton", 965313290, true);
}

void deinitialize(void*, GDExtensionInitializationLevel level) {
    if (level != GDEXTENSION_INITIALIZATION_SCENE) return;
    if (g_singleton) {
        engine_call("unregister_singleton", 3304788590, false);
        destroy_object(g_singleton);
        g_singleton = nullptr;
    }
    unreg_class(g_lib, g_class);
}

template <class T> void load(T& f, const char* n) { f = (T)gp(n); }

} // namespace

// The entry point GodotSteam's .gdextension file names.
extern "C" __attribute__((visibility("default"))) GDExtensionBool godotsteam_init(
    GDExtensionInterfaceGetProcAddress get_proc_address, GDExtensionClassLibraryPtr library, GDExtensionInitialization* init) {
    gp = get_proc_address;
    g_lib = library;
    load(sn_new, "string_name_new_with_latin1_chars");
    load(str_new, "string_new_with_utf8_chars");
    load(reg_class, "classdb_register_extension_class4");
    load(reg_method, "classdb_register_extension_class_method");
    load(reg_const, "classdb_register_extension_class_integer_constant");
    load(reg_signal, "classdb_register_extension_class_signal");
    load(unreg_class, "classdb_unregister_extension_class");
    load(construct, "classdb_construct_object2");
    load(set_instance, "object_set_instance");
    load(destroy_object, "object_destroy");
    load(get_singleton, "global_get_singleton");
    load(get_method_bind, "classdb_get_method_bind");
    load(ptrcall, "object_method_bind_ptrcall");
    load(from_type, "get_variant_from_type_constructor");
    load(ptr_constructor, "variant_get_ptr_constructor");
    load(ptr_destructor, "variant_get_ptr_destructor");
    load(keyed_setter, "variant_get_ptr_keyed_setter");
    load(new_nil, "variant_new_nil");
    load(variant_destroy, "variant_destroy");
    if (!sn_new || !reg_class || !construct || !from_type) return false;
    init->minimum_initialization_level = GDEXTENSION_INITIALIZATION_SCENE;
    init->userdata = nullptr;
    init->initialize = initialize;
    init->deinitialize = deinitialize;
    return true;
}
