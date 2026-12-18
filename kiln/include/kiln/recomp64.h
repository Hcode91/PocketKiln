// PocketKiln - x86-64 (Windows PE32+) to C recompiler
// SPDX-License-Identifier: MIT
#pragma once

#include "kiln/pe64.h"

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>

namespace kiln {

struct Recomp64Options {
    std::string out_dir;
    // splits output files at about this many instructions, so each file compiles in modest memory
    uint64_t insns_per_file = 24000;
    std::function<void(const char* phase, uint64_t done, uint64_t total)> progress;
    // C statements run before the instruction at an address (it gets a label; the code may goto other labels of
    // the same function, written L_<hex address>), and declarations added to k64_decls.h for them
    std::map<uint64_t, std::string> hooks;
    std::string extra_decls;
    // A game split over an exe and DLLs: each DLL is written as k64_<module>_*.c with its table k64_funcs_<module>,
    // and its imports numbered from import_base (the modules' import tables follow one another in the runtime)
    std::string module;
    uint32_t import_base = 0;
    // Windows exceptions (C++ throw/catch, __try/__except): functions with an exception handler can be resumed in
    // (each sets a resume point when entered), and the places execution carries on after a catch become functions
    bool eh = false;
    // Selected functions only (a huge program, built in steps): when set, only these functions and those they call
    // directly (to only_depth calls deep) get their bodies; every other function is a stub that reports it isn't built
    // (k64_not_built). The bodies are spread over `buckets` files by address, and a file is only rewritten when its
    // text changes, so a step recompiles only the files whose functions changed.
    bool selective = false;
    std::set<uint64_t> only;
    int only_depth = 1;
    bool siblings = false;   // also each chosen function's neighbours in tables of function pointers
    uint32_t buckets = 256;
};

struct Recomp64Stats {
    uint64_t eh_frames = 0, eh_continuations = 0;
    uint64_t built = 0;   // selective: functions given bodies
    uint64_t functions = 0, instructions = 0, files = 0, jump_tables = 0, unresolved_jumps = 0, bad_decodes = 0;
    std::map<std::string, uint64_t> unimplemented;   // mnemonic -> count (translated to a runtime trap)
    std::map<std::string, uint64_t> via_runtime;     // vector mnemonics handed to k64_vec
};

// Recompiles the whole executable into C files in opt.out_dir: k64_decls.h, k64_funcs_NNN.c and k64_table.c.
bool recompile64(const Pe64Image& pe, const Recomp64Options& opt, Recomp64Stats& st, std::string& err);

// One instruction as a C function `void <name>(K64* c)` that runs it and leaves the flags in c->lf*
// (for the differential tester). Returns "" if the instruction isn't something it can test.
std::string recompile64_insn(const uint8_t* code, size_t len, uint64_t va, const std::string& name);

} // namespace kiln
