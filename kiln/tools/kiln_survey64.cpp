// PocketKiln - survey of a 64-bit Windows executable: what the x86-64 recompiler has to handle.
// Usage: kiln-survey64 <game.exe>
// Decodes every function the exception directory lists and counts instruction kinds, ISA extensions,
// indirect calls and jumps, RIP-relative references and the imports actually called.
// SPDX-License-Identifier: MIT
#include "kiln/pe64.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 2) { std::fprintf(stderr, "usage: %s <game.exe>\n", argv[0]); return 2; }
    kiln::Pe64Image pe;
    if (!pe.load(argv[1])) { std::fprintf(stderr, "error: %s\n", pe.error().c_str()); return 1; }
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);

    std::map<std::string, uint64_t> mnem, isa, cat;
    std::map<std::string, uint64_t> called_imports;
    uint64_t insns = 0, bytes = 0, bad = 0, ripref = 0, icall = 0, ijmp = 0, chunks = 0, x87 = 0;
    std::set<uint32_t> primaries;
    const uint64_t base = pe.image_base();
    for (const auto& f : pe.functions()) {
        if (f.parent) chunks++; else primaries.insert(f.begin);
        bytes += f.end - f.begin;
        for (uint32_t r = f.begin; r < f.end;) {
            ZydisDecodedInstruction in;
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
            if (ZYAN_FAILED(ZydisDecoderDecodeFull(&dec, pe.mapped() + r, f.end - r, &in, ops))) { bad++; r++; continue; }
            insns++;
            mnem[ZydisMnemonicGetString(in.mnemonic)]++;
            isa[ZydisISAExtGetString(in.meta.isa_ext)]++;
            cat[ZydisCategoryGetString(in.meta.category)]++;
            if (in.meta.category == ZYDIS_CATEGORY_X87_ALU || in.meta.isa_ext == ZYDIS_ISA_EXT_X87) x87++;
            for (int k = 0; k < in.operand_count_visible; ++k) {
                const auto& o = ops[k];
                if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.base == ZYDIS_REGISTER_RIP) {
                    ripref++;
                    uint64_t t = base + r + in.length + o.mem.disp.value;
                    if ((in.mnemonic == ZYDIS_MNEMONIC_CALL || in.mnemonic == ZYDIS_MNEMONIC_JMP)) {
                        if (auto* imp = pe.import_for_iat(t)) called_imports[imp->dll + "!" + (imp->name.empty() ? "#" + std::to_string(imp->ordinal) : imp->name)]++;
                    }
                }
            }
            if ((in.mnemonic == ZYDIS_MNEMONIC_CALL || in.mnemonic == ZYDIS_MNEMONIC_JMP) && ops[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                bool iat = ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[0].mem.base == ZYDIS_REGISTER_RIP;
                if (!iat) (in.mnemonic == ZYDIS_MNEMONIC_CALL ? icall : ijmp)++;
            }
            r += in.length;
        }
    }
    uint64_t text = 0;
    for (auto& s : pe.sections()) if (s.executable()) text += s.vsize;
    std::printf("image base %#llx, entry %#llx, %u imports, relocations: %s, TLS: %s\n", (unsigned long long)base,
                (unsigned long long)pe.entry_va(), (unsigned)pe.imports().size(), pe.has_relocs() ? "yes" : "no",
                pe.tls_rva() ? "yes" : "no");
    std::printf("functions %zu (+%llu chained chunks), %llu of %llu code bytes covered (%.1f%%)\n", primaries.size(),
                (unsigned long long)chunks, (unsigned long long)bytes, (unsigned long long)text, 100.0 * bytes / text);
    std::printf("instructions %llu, undecodable bytes %llu, RIP-relative %llu, indirect calls %llu, indirect jumps %llu, x87 %llu\n",
                (unsigned long long)insns, (unsigned long long)bad, (unsigned long long)ripref, (unsigned long long)icall,
                (unsigned long long)ijmp, (unsigned long long)x87);
    auto top = [](const char* title, const std::map<std::string, uint64_t>& m, size_t n) {
        std::vector<std::pair<uint64_t, std::string>> v;
        for (auto& [k, c] : m) v.push_back({c, k});
        std::sort(v.rbegin(), v.rend());
        std::printf("%s (%zu kinds):", title, m.size());
        for (size_t i = 0; i < v.size() && i < n; ++i) std::printf(" %s=%llu", v[i].second.c_str(), (unsigned long long)v[i].first);
        std::printf("\n");
    };
    top("ISA extensions", isa, 40);
    top("categories", cat, 40);
    top("mnemonics", mnem, 400);
    std::printf("imports called directly: %zu\n", called_imports.size());
    std::map<std::string, int> per_dll;
    for (auto& i : pe.imports()) per_dll[i.dll]++;
    for (auto& [d, c] : per_dll) std::printf("  %s: %d\n", d.c_str(), c);
    return 0;
}
