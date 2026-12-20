// PocketKiln - SPU programs inside a PS3 EBOOT, recompiled to C (see src/recomp_spu.cpp).
// SPDX-License-Identifier: MIT
#pragma once
#include "kiln/ps3elf.h"

#include <string>
#include <vector>

namespace kiln {

struct SpuImageRange { uint32_t va = 0, size = 0; };   // an SPU ELF in the EBOOT (size: bytes to the end of its segment)
std::vector<SpuImageRange> find_spu_programs(const Ps3Elf& elf);

struct RecompSpuStats { size_t programs = 0, jobs = 0, extra = 0, sections = 0, instructions = 0; };

// SPU code the scan of the EBOOT doesn't find on its own (a game's "spu_images", learned from runs: the log's
// "SPU code to recompile" lines): code at `ea` in the EBOOT, `size` bytes, run from local store address `ls`
struct SpuImage { uint32_t ea = 0, size = 0, ls = 0; };
// "ea:size:ls" in hex, comma-separated; bad entries are skipped
std::vector<SpuImage> parse_spu_images(const std::string& s);

// One section's C (spu_s<id>(SpuState*)): for tests.
std::string recomp_spu_section(uint32_t lo, const std::vector<uint8_t>& code, int id);

// Writes spu_sNNN.c and spu_table.c (spu_sections[], spu_sections_n) into out_dir: the SPU ELFs in the EBOOT, its
// SPURS job binaries (found by their header), and `extra`.
bool recomp_spu(const Ps3Elf& elf, const std::string& out_dir, RecompSpuStats& st, std::string& err,
                const std::vector<SpuImage>& extra = {});

} // namespace kiln
