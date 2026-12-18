// PocketKiln - 64-bit iPhone games: where the game is, and the log.
// SPDX-License-Identifier: MIT
#include "ios64_rt.h"

#include <cstdarg>
#include <cstdio>
#if defined(KILN_IOS64_LOGCAT)
#include <android/log.h>
#endif

namespace ios64 {

static std::string g_bundle = ".", g_home = ".", g_name = "game";
void set_app(const std::string& b, const std::string& h, const std::string& n) { g_bundle = b; g_home = h; g_name = n; }
const char* bundle_dir() { return g_bundle.c_str(); }
const char* home_dir() { return g_home.c_str(); }
const char* app_name() { return g_name.c_str(); }

void log(const char* fmt, ...) {
    char b[1024];
    va_list v;
    va_start(v, fmt);
    vsnprintf(b, sizeof b, fmt, v);
    va_end(v);
#if defined(KILN_IOS64_LOGCAT)
    __android_log_print(ANDROID_LOG_INFO, "PocketKiln", "[ios64] %s", b);
#endif
    fprintf(stderr, "[ios64] %s\n", b);
}

} // namespace ios64
