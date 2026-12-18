// PocketKiln - 64-bit iPhone games: the runtime's own interfaces (the iOS libraries a game imports).
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

namespace ios64 {

// where the game is: its .app folder, its home (Documents, Library), its executable's name
void set_app(const std::string& bundle_dir, const std::string& home_dir, const std::string& app_name);
const char* bundle_dir();
const char* home_dir();
const char* app_name();
// a line in the log (logcat on the phone, stderr on a PC)
void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// errno in Apple's numbering
int errno_to_apple(int e);

// libSystem.B.dylib symbols (libsystem.cpp); 0 if none
uint64_t libsystem_lookup(const std::string& name);
// blocks and libdispatch (dispatch.cpp), dyld and dlsym (dyld.cpp); 0 if none
uint64_t dispatch_lookup(const std::string& name);
uint64_t dyld_lookup(const std::string& name);
// runs what's waiting on the main dispatch queue (the main loop calls it)
void dispatch_drain_main();
class Image;
void add_image(Image* img, const std::string& path);
// any system library's symbol by name (resolve.cpp): what binds and dlsym use
uint64_t resolve_system(const std::string& name);

// libc++.1.dylib / libc++abi symbols by Apple's names, as the NDK's libc++ (cxx.cpp); 0 if none
uint64_t cxx_lookup(const std::string& name);

} // namespace ios64
