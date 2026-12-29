// kiln-recomp-espresso <game.rpx|rpl> <out dir>: a Wii U executable's code into C.
// SPDX-License-Identifier: MIT
#include "kiln/recomp_espresso.h"
#include <cstdio>
int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: kiln-recomp-espresso <game.rpx|rpl> <out dir>\n"); return 2; }
    kiln::Rpl r; std::string err; kiln::RecompEspressoStats st;
    if (!r.load(argv[1], err) || !kiln::recomp_espresso(r, {}, argv[2], st, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    printf("%zu functions, %zu instructions of %zu words, %zu files, %zu switches, %zu jumps through pointers, %zu imports, %zu relocations\n", st.functions, st.instructions,
           st.code_words, st.files, st.jump_tables, st.unknown_jumps, r.imports.size(), r.relocs.size());
    for (auto& [k, n] : st.unimplemented) printf("  not translated: %s x%zu\n", k.c_str(), n);
    return 0;
}
