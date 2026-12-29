// PocketKiln - Wii U executables: a decrypted RPX/RPL (32-bit big-endian PowerPC ELF for Cafe OS, sections zlib-packed)
// as the Espresso recompiler and the runtime need it: sections at their link addresses, relocations and imports.
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kiln {

struct RplSection {
    std::string name;
    uint32_t type = 0, flags = 0, va = 0, size = 0;
    std::vector<uint8_t> data;   // unpacked; empty for .bss
};
struct RplImport {
    std::string module, name;    // "gx2", "GX2DrawEx"
    uint32_t va = 0;             // where the file places it (0xC0......): used as its guest address
    bool data = false;           // a variable (.dimport_), not a function
};
struct RplReloc { uint32_t va = 0; uint8_t type = 0; uint32_t target = 0; };   // target: symbol + addend

struct Rpl {
    std::vector<RplSection> secs;
    std::vector<RplImport> imports;
    std::vector<RplReloc> relocs;
    std::map<std::string, uint32_t> exports;
    uint32_t entry = 0, text_start = 0, text_end = 0, sda = 0, sda2 = 0;

    bool load(const std::vector<uint8_t>& file, std::string& err);
    bool load(const std::string& path, std::string& err);
    const uint8_t* ptr(uint32_t va, uint32_t len = 1) const;
    uint32_t u32(uint32_t va) const;
    bool is_code(uint32_t va) const { return va >= text_start && va < text_end; }
};

} // namespace kiln
