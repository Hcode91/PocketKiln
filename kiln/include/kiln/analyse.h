// PocketKiln - x86 (i386) function discovery
// SPDX-License-Identifier: MIT
#pragma once

#include "kiln/pe.h"

#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

namespace kiln {

enum class FuncOrigin : uint8_t {
    Entry,      // image entry point
    Call,       // target of a direct call
    DataPtr,    // address found in a data section (vtables, callbacks)
    Gap,        // found by scanning undiscovered code after padding
    Config,     // listed in the game's config file
};

struct JumpTable {
    uint32_t jump_va = 0;   // address of the indirect jmp
    uint32_t table_va = 0;
    uint32_t count = 0;
    uint32_t index_table_va = 0; // two-level (byte index) tables, 0 if none
    std::vector<uint32_t> targets;
};

struct Function {
    uint32_t start = 0;
    uint32_t end = 0;           // one past the highest instruction byte
    uint32_t insn_count = 0;
    uint32_t block_count = 0;
    FuncOrigin origin = FuncOrigin::Call;
    std::vector<uint32_t> unresolved_jumps;   // indirect jmps we could not resolve
    std::vector<uint32_t> indirect_calls;     // call reg / call [mem] (not imports)
};

struct AnalysisStats {
    uint64_t code_bytes = 0;
    uint64_t covered_bytes = 0;
    uint64_t padding_bytes = 0;
    uint64_t jump_table_bytes = 0;
    uint64_t insns = 0;
    uint64_t x87 = 0, mmx = 0, sse = 0, sse2 = 0, sse3plus = 0;
    uint64_t invalid_decodes = 0;
    uint64_t indirect_calls = 0;
    uint64_t import_calls = 0;
    uint64_t unresolved_jumps = 0;
    std::map<std::string, uint64_t> imports_used;   // "dll!name" -> call sites
};

struct AnalysisOptions {
    bool scan_data_pointers = true;
    bool scan_gaps = true;
    std::vector<uint32_t> extra_entries;   // from game config
    // Progress callback: (phase, done, total). May be empty.
    std::function<void(const char*, uint64_t, uint64_t)> progress;
};

// Delphi's try/finally leaves its protected block with "mov fs:[eax], edx; push offset after; <the finally code>;
// ret": the ret is a jump to "after", further on in the same routine. True for such a pushed address.
inline bool delphi_resume_label(const PeImage& pe, uint32_t push_va, uint32_t target) {
    if (target <= push_va || target - push_va > 0x10000 || !pe.is_code_va(target) || !pe.is_code_va(push_va - 3)) return false;
    const uint8_t* p = pe.ptr_va(push_va);
    return p[-3] == 0x64 && p[-2] == 0x89 && p[-1] == 0x10;
}

// Delphi's exception frames: "push ebp; push offset handler; push fs:[eax]; mov fs:[eax], esp" in a routine, where
// the handler, later in the same routine, is a jump into the run-time library followed by
//  - try/finally: "jmp <the finally code>". That jump is called as a routine of its own (by @TryFinallyExit when
//    the block is left with Exit, and when an exception unwinds through it).
//  - try/except: the except block itself, which the run-time library jumps to in the routine's own frame;
//  - try/except with "on" clauses: a table (count, then a class and a block address per clause), jumped to likewise.
struct DelphiHandler {
    int kind = 0;                  // 0: not one, 1: finally, 2: except, 3: except with "on" clauses
    std::vector<uint32_t> blocks;  // the except blocks (kinds 2 and 3)
    uint32_t table_bytes = 0;      // kind 3: the table's size, after the handler's jump
};
inline DelphiHandler delphi_handler(const PeImage& pe, uint32_t push_va, uint32_t h) {
    DelphiHandler r;
    if (h <= push_va || h - push_va > 0x10000 || !pe.is_code_va(h) || !pe.is_code_va(h + 16) || !pe.is_code_va(push_va - 1)) return r;
    const uint8_t* p = pe.ptr_va(push_va);
    if (p[-1] != 0x55 || p[5] != 0x64 || p[6] != 0xFF || (p[7] & 0xF8) != 0x30) return r;
    const uint8_t* q = pe.ptr_va(h);
    if (q[0] != 0xE9) return r;
    int32_t rel = 0;
    if (q[5] == 0xEB) rel = (int8_t)q[6] + 2;
    else if (q[5] == 0xE9) { std::memcpy(&rel, q + 6, 4); rel += 5; }
    if (rel < 0 && h + 5 + (uint32_t)rel > push_va) { r.kind = 1; return r; }
    uint32_t n, first;
    std::memcpy(&n, q + 5, 4);
    std::memcpy(&first, q + 13, 4);
    if (n >= 1 && n <= 64 && first > h && first - h < 0x10000 && pe.is_code_va(h + 5 + 4 + 8 * n)) {
        bool ok = true;
        std::vector<uint32_t> bl;
        for (uint32_t k = 0; k < n && ok; ++k) {
            uint32_t a;
            std::memcpy(&a, q + 5 + 4 + 8 * k + 4, 4);
            ok = a > h && a - h < 0x10000 && pe.is_code_va(a);
            bl.push_back(a);
        }
        if (ok) { r.kind = 3; r.blocks = bl; r.table_bytes = 4 + 8 * n; return r; }
    }
    r.kind = 2;
    r.blocks.push_back(h + 5);
    return r;
}

class Analyser {
public:
    explicit Analyser(const PeImage& pe) : pe_(pe) {}
    void run(const AnalysisOptions& opt);

    const std::map<uint32_t, Function>& functions() const { return funcs_; }
    const std::vector<JumpTable>& jump_tables() const { return tables_; }
    const AnalysisStats& stats() const { return stats_; }

    std::string report_json() const;

private:
    enum : uint8_t { B_NONE = 0, B_INSN = 1, B_BODY = 2, B_TABLE = 3 };

    bool in_code(uint32_t va) const { return va >= code_lo_ && va < code_hi_ && pe_.is_code_va(va); }
    uint8_t& mark(uint32_t va) { return map_[va - code_lo_]; }
    uint8_t mark_at(uint32_t va) const { return map_[va - code_lo_]; }

    void queue(uint32_t va, FuncOrigin o);
    bool plausible_code(uint32_t va) const;
    void analyse_function(Function& f);
    void drain();
    size_t scan_data_pointers();
    size_t scan_gaps();
    uint32_t pad_len(uint32_t va) const;
    uint32_t insn_len(uint32_t va, bool* ends, uint32_t* target) const;
    void compute_stats();

    const PeImage& pe_;
    uint32_t code_lo_ = 0, code_hi_ = 0;
    std::vector<uint8_t> map_;
    std::map<uint32_t, Function> funcs_;
    std::vector<uint32_t> pending_;
    std::vector<JumpTable> tables_;
    // case addresses of jump tables in the code section whose function wasn't found yet (see scan_data_pointers)
    std::vector<uint32_t> held_cases_;
    bool hold_cases_ = true;
    // the code section also holds data (Delphi: type information, strings and constants between the routines), so an
    // address found by scanning has to read as code before it is taken as a function
    bool data_in_code_ = false;
    // 16-byte aligned addresses that padding leads up to (gap functions may start there)
    std::unordered_set<uint32_t> pad_start_;
    AnalysisStats stats_;
    AnalysisOptions opt_;
};

} // namespace kiln
