// PocketKiln - 64-bit iPhone games: the Mach-O loader.
// A modern iPhone game (arm64) is run as it is, on the phone's own ARM64 CPU: its Mach-O image (the player's own
// decrypted copy, e.g. a Unity game's UnityFramework) is mapped into memory, its fixups are applied (rebases, and
// binds to PocketKiln's own iOS libraries: libSystem, libc++, libobjc, Foundation, UIKit, Metal...), its
// thread-local variables are set up and its initialisers are run. No game code is changed or stored.
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace ios64 {

struct Section {
    std::string seg, name;
    uint64_t addr = 0, size = 0;   // addr: where it is in memory (after loading)
    uint32_t flags = 0;
};

// How a symbol an image imports was resolved: an address, or nothing (the loader then makes a stub that reports it).
struct Import {
    std::string lib;      // the library's short name ("libSystem", "UIKit", "self")
    std::string name;     // the symbol, with its leading underscore ("_malloc")
    bool weak = false;
};
using Resolver = std::function<uint64_t(const Import&)>;

class Image {
public:
    // Reads and maps the file. False with err if it isn't a thin (or fat with arm64) 64-bit ARM Mach-O.
    bool load(const std::string& path, std::string& err);
    // Applies rebases and binds (lazy binds too: nothing is bound later). Imports the resolver can't find are bound
    // to stubs that log their name when called (functions) or to zeroed memory (data).
    bool fix(const Resolver& resolve, std::string& err);
    // Sets up its thread-local variables and runs its initialisers (__mod_init_func).
    void init(int argc, const char** argv, const char** envp);

    uint64_t base() const { return base_; }
    uint64_t slide() const { return slide_; }
    const std::vector<Section>& sections() const { return sects_; }
    const Section* section(const char* seg, const char* name) const;
    // An exported symbol's address ("_main", "_UnityFrameworkLoad"), 0 if none.
    uint64_t exported(const std::string& name) const;
    // Imports that weren't resolved, with how often they're bound.
    const std::map<std::string, int>& missing() const { return missing_; }
    const std::vector<std::string>& libs() const { return libs_; }

private:
    bool parse_exports(const uint8_t* p, size_t n);
    bool run_rebase(const uint8_t* p, size_t n, std::string& err);
    bool run_bind(const uint8_t* p, size_t n, bool lazy, bool weak, const Resolver& resolve, std::string& err);
    uint64_t seg_addr(int seg, uint64_t off, bool& ok) const;
    uint64_t stub_for(const Import& im);

    std::vector<uint8_t> file_;
    uint64_t base_ = 0, slide_ = 0, size_ = 0, pref_ = 0;
    struct Seg { std::string name; uint64_t vmaddr, vmsize, fileoff, filesize; uint32_t prot; };
    std::vector<Seg> segs_;
    std::vector<Section> sects_;
    std::vector<std::string> libs_;
    std::map<std::string, uint64_t> exports_;
    std::map<std::string, int> missing_;
    std::map<std::string, uint64_t> stubs_;
    uint32_t dyld_info_[10] = {};   // rebase off/size, bind, weak bind, lazy bind, export
};

// Reports an unresolved function's name when the game calls it (set by the runtime; logs and stops by default).
extern void (*g_missing_called)(const char* name);

} // namespace ios64
