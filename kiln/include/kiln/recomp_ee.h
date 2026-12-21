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
    // instructions the game's run-time linker patches (SN Systems' SNR2 relocations against symbols of code loaded
    // later): their immediate field or jump target is read from memory when they run
    std::set<uint32_t> dynamic_sites;
    // code that runs wherever it is loaded (an overlay): addresses are <prefix>_base + offset
    bool relative = false;
    // functions the player may do itself (by name; a game's "hle" list): each begins by offering the call to it
    std::map<uint32_t, std::string> hle;
};

struct RecompEeStats {
    size_t functions = 0, instructions = 0, files = 0;
    std::map<std::string, size_t> unimplemented;
    std::map<std::string, size_t> via_runtime;   // done by a runtime call (VU0 macro instructions)
};

// Writes <prefix>_funcs_NNN.c and <prefix>_table.c into out_dir. The code is [text_start, text_end) of the
// image; data is scanned (all of the image's memory) for pointers to code.
// "ADDR=name,ADDR=name" (hex addresses): a game's list of functions the player may do itself (RecompEeOptions::hle)
std::map<uint32_t, std::string> parse_ee_hle(const std::string& list);

bool recomp_ee(const Ps2Elf& elf, const RecompEeOptions& opt, const std::string& out_dir, RecompEeStats& st, std::string& err);
bool recomp_ee_image(const EeCodeImage& img, const RecompEeOptions& opt, const std::string& out_dir, RecompEeStats& st,
                     std::string& err);

// SN Systems' SNR2 linking information: a program's own (in its .sndata) or an overlay's (the whole file).
struct Snr2 {
    struct Rel { uint32_t off, type, sym, add; };   // type: 2 word, 4 jump (26 bits), 5 HI16, 6 LO16
    struct Sym { uint32_t name, value, hash; };     // value 0: defined elsewhere
    uint32_t head[16] = {};
    std::vector<Rel> rels;
    std::vector<Sym> syms;
};
// [img] holds the SNR2 block; [absolute]: its pointers are addresses (a program's) with the block at [va], else
// offsets into the block (an overlay's)
bool snr2_parse(const uint8_t* img, size_t size, uint32_t va, bool absolute, Snr2& out, std::string& err);
// Yuke's BIN.PAC: a DPAC whose OVRM table lists the code overlays, each BPE-compressed (name, decompressed file)
bool yukes_overlays(const std::vector<uint8_t>& pac, std::vector<std::pair<std::string, std::vector<uint8_t>>>& out, std::string& err);
// Recompiles an SNR2 overlay (as yukes_overlays gives it) into <prefix>_* files; [main] is the program's SNR2
bool recomp_ee_overlay(const std::string& name, const std::vector<uint8_t>& file, const std::string& out_dir, RecompEeStats& st,
                       std::string& err);


// A file from a PS2 disc image by its path ("SYSTEM.CNF", "BIN\\BIN.PAC", "cdrom0:\\SLES_544.89;1"), and the
// executable SYSTEM.CNF boots ("cdrom0:\\SLES_544.89;1", or "" with [err])
bool ps2_iso_file(const std::string& iso, const std::string& path, std::vector<uint8_t>& out, std::string& err);
std::string ps2_iso_boot(const std::string& iso, std::string& err);

} // namespace kiln
