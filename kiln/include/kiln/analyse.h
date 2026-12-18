// PocketKiln - x86 (i386) function discovery
// SPDX-License-Identifier: MIT
#pragma once

#include "kiln/pe.h"

#include <cstdint>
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
    // 16-byte aligned addresses that padding leads up to (gap functions may start there)
    std::unordered_set<uint32_t> pad_start_;
    AnalysisStats stats_;
    AnalysisOptions opt_;
};

} // namespace kiln
