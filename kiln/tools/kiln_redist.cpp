// kiln-redist <installer> <out dir> <sha1>=<name> ...: takes those files out of a redistributable installer
// SPDX-License-Identifier: MIT
#include "kiln/redist.h"
#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s <installer> <out dir> <sha1>=<name> ...\n", argv[0]); return 2; }
    std::map<std::string, std::string> want;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        size_t eq = a.find('=');
        if (eq != std::string::npos) want[a.substr(0, eq)] = a.substr(eq + 1);
    }
    std::string err;
    int n = kiln::redist_extract(argv[1], argv[2], want, err);
    printf("%d of %zu files written%s%s\n", n, want.size(), err.empty() ? "" : ": ", err.c_str());
    return n == (int)want.size() ? 0 : 1;
}
