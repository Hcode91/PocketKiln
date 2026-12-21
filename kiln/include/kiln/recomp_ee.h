// PocketKiln - the PS2 Emotion Engine recompiler: a PS2 game's MIPS R5900 code into C (one C function per guest
// function), for the PS2 runtime (kiln/runtimeps2).
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace kiln {

// A PS2 executable (ELF32 little-endian MIPS): what the recompiler and the runtime's loader need.
struct Ps2Elf {
    struct Seg { uint32_t va = 0, filesz = 0, memsz = 0; std::vector<uint8_t> data; };
    struct Sec { std::string name; uint32_t va = 0, size = 0, off = 0, type = 0, flags = 0; };
    std::vector<Seg> segs;
    std::vector<Sec> secs;
    uint32_t entry = 0;
    uint32_t text_start = 0, text_end = 0;   // the code (.text, or the executable segment)

    bool load(const std::vector<uint8_t>& file, std::string& err);
    bool load(const std::string& path, std::string& err);
    const uint8_t* ptr(uint32_t va, uint32_t len = 1) const;
    uint32_t u32(uint32_t va) const;
    bool is_code(uint32_t va) const { return va >= text_start && va < text_end && (va & 3) == 0; }
};

// Code that isn't in the executable: an overlay the game loads at run time (already relocated to where it goes).
struct EeCodeImage {
    std::string name;           // used in the C names ("MENU")
    uint32_t va = 0;            // where it runs
    std::vector<uint8_t> code;  // the code as it is in memory there
    std::vector<uint32_t> entries;
};

struct RecompEeOptions {
    std::vector<uint32_t> extra_entries;   // more function entries (learned from runs)
    uint32_t funcs_per_file = 500;
    std::string prefix = "ee";             // C names: <prefix>_<address>; table: <prefix>_table
};

struct RecompEeStats {
    size_t functions = 0, instructions = 0, files = 0;
    std::map<std::string, size_t> unimplemented;
    std::map<std::string, size_t> via_runtime;   // done by a runtime call (VU0 macro instructions)
};

// Writes <prefix>_funcs_NNN.c and <prefix>_table.c into out_dir. The code is [text_start, text_end) of the
// image; data is scanned (all of the image's memory) for pointers to code.
bool recomp_ee(const Ps2Elf& elf, const RecompEeOptions& opt, const std::string& out_dir, RecompEeStats& st, std::string& err);
bool recomp_ee_image(const EeCodeImage& img, const RecompEeOptions& opt, const std::string& out_dir, RecompEeStats& st,
                     std::string& err);

} // namespace kiln
