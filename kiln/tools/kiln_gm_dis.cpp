// PocketKiln - GameMaker data.win survey and disassembler
// Usage: kiln-gm-dis <data.win> [code entry name to list]
// SPDX-License-Identifier: MIT
#include "kiln/gm.h"

#include <cstdio>
#include <map>
#include <string>

using namespace kiln::gm;

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <data.win> [code entry, or * for all]\n", argv[0]); return 2; }
    DataWin dw;
    if (!dw.load(argv[1])) { std::fprintf(stderr, "error: %s\n", dw.error().c_str()); return 1; }
    std::printf("%s: bytecode %d, %zu strings, %zu code entries, %zu variables, %zu functions\n", dw.game_name().c_str(),
                dw.bytecode_version(), dw.strings().size(), dw.code().size(), dw.variables().size(), dw.functions().size());
    std::map<std::string, uint64_t> ops, breaks;
    uint64_t total = 0, failed = 0, unresolved_var = 0, unresolved_fn = 0;
    std::vector<Insn> v;
    for (const auto& e : dw.code()) {
        std::string err;
        bool ok = dw.decode(e, v, err);
        if (!ok) { if (failed++ < 10) std::printf("  decode failed: %s\n", err.c_str()); continue; }
        for (const auto& in : v) {
            total++;
            ops[std::string(op_name(in.op)) + "." + type_name(in.t1) + (in.op == Op::Conv || in.op == Op::Pop || in.op == Op::Cmp || in.op >= Op::Conv && in.op <= Op::Shr ? std::string(".") + type_name(in.t2) : "")]++;
            if (in.op == Op::Break) breaks[std::to_string(in.value16)]++;
            bool varop = (in.op == Op::Pop && in.t1 != Type::Int16) || ((in.op == Op::Push || in.op == Op::PushLoc || in.op == Op::PushGlb || in.op == Op::PushBltn) && in.t1 == Type::Variable);
            if (varop && in.var < 0) unresolved_var++;
            if (in.op == Op::Call && in.func < 0) unresolved_fn++;
        }
        if (argc > 2 && (e.name == argv[2] || std::string(argv[2]) == "*")) {
            if (std::string(argv[2]) == "*") std::printf("== %s\n", e.name.c_str());
            for (const auto& in : v) {
                std::printf("%6u  %s.%s.%s", in.addr, op_name(in.op), type_name(in.t1), type_name(in.t2));
                if (in.var >= 0) std::printf("  %s [%d kind %#x]", dw.variables()[in.var].name.c_str(), in.value16, (unsigned)in.var_kind);
                if (in.func >= 0) std::printf("  %s(%d)", dw.functions()[in.func].name.c_str(), in.value16);
                if (in.op == Op::Push && in.t1 == Type::String && in.ival < (int64_t)dw.strings().size()) std::printf("  \"%s\"", dw.strings()[in.ival].c_str());
                else if (in.op == Op::Cmp) std::printf("  cmp %d", in.cmp);
                else if (in.branch) std::printf("  -> %d", (int)in.addr + in.branch);
                else if (in.t1 == Type::Double || in.t1 == Type::Float) std::printf("  %g", in.dval);
                else if (in.op != Op::Call && in.var < 0) std::printf("  %lld", (long long)in.ival);
                std::printf("\n");
            }
        }
    }
    std::printf("%llu instructions, %llu entries failed, %llu unresolved variable refs, %llu unresolved calls\n",
                (unsigned long long)total, (unsigned long long)failed, (unsigned long long)unresolved_var, (unsigned long long)unresolved_fn);
    std::printf("forms (%zu):", ops.size());
    for (auto& [k, n] : ops) std::printf(" %s=%llu", k.c_str(), (unsigned long long)n);
    std::printf("\nbreak codes:");
    for (auto& [k, n] : breaks) std::printf(" %s=%llu", k.c_str(), (unsigned long long)n);
    std::printf("\n");
    return failed ? 1 : 0;
}
