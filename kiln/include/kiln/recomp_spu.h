// PocketKiln - SPU programs inside a PS3 EBOOT, recompiled to C (see src/recomp_spu.cpp).
// SPDX-License-Identifier: MIT
#pragma once
#include "kiln/ps3elf.h"

#include <string>
#include <vector>

namespace kiln {

struct SpuImageRange { uint32_t va = 0, size = 0; };   // an SPU ELF in the EBOOT (size: bytes to the end of its segment)
std::vector<SpuImageRange> find_spu_programs(const Ps3Elf& elf);

struct RecompSpuStats { size_t programs = 0, sections = 0, instructions = 0; };

// One section's C (spu_s<id>(SpuState*)): for tests.
std::string recomp_spu_section(uint32_t lo, const std::vector<uint8_t>& code, int id);

// Writes spu_sNNN.c and spu_table.c (spu_sections[], spu_sections_n) into out_dir.
bool recomp_spu(const Ps3Elf& elf, const std::string& out_dir, RecompSpuStats& st, std::string& err);

} // namespace kiln
