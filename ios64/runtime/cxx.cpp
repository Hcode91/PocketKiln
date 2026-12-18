// PocketKiln - 64-bit iPhone games: libc++.1.dylib and libc++abi, as the NDK's own libc++ (see cxx_table.inc).
// SPDX-License-Identifier: MIT
#include "ios64_rt.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <vector>

#define X(apple, id, ndk) extern "C" char id __asm__(ndk);
#include "cxx_table.inc"
#undef X

namespace ios64 {

struct CxxSym { const char* apple; const void* addr; };
static const CxxSym k_cxx[] = {
#define X(apple, id, ndk) {apple, &id},
#include "cxx_table.inc"
#undef X
};

uint64_t cxx_lookup(const std::string& name) {
    static std::vector<CxxSym> sorted = [] {
        std::vector<CxxSym> v(std::begin(k_cxx), std::end(k_cxx));
        std::sort(v.begin(), v.end(), [](const CxxSym& a, const CxxSym& b) { return strcmp(a.apple, b.apple) < 0; });
        return v;
    }();
    auto it = std::lower_bound(sorted.begin(), sorted.end(), name, [](const CxxSym& s, const std::string& n) { return strcmp(s.apple, n.c_str()) < 0; });
    return it != sorted.end() && name == it->apple ? (uint64_t)(uintptr_t)it->addr : 0;
}

} // namespace ios64
