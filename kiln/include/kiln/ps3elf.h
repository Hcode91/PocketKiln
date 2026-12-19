// PocketKiln - PS3 executables: a decrypted EBOOT/ELF (64-bit big-endian PowerPC, CellOS LV2) as the PPU
// recompiler needs it: loadable segments, function descriptors (.opd), the imported functions (module, NID,
// the slot the loader fills) and the process parameters.
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kiln {

struct Ps3Segment {
    uint32_t va = 0, filesz = 0, memsz = 0, flags = 0;   // flags: 1 x, 2 w, 4 r
    std::vector<uint8_t> data;                           // filesz bytes
};

struct Ps3Import {
    std::string module;      // "cellSysutil"
    uint32_t nid = 0;
    std::string name;        // from the NID, when known ("cellSysutilCheckCallback"), else ""
    uint32_t slot = 0;       // the word the loader fills with the function's descriptor address
    bool variable = false;   // an imported variable, not a function
};

struct Ps3Elf {
    std::vector<Ps3Segment> segs;
    uint32_t entry_opd = 0;                 // the entry point's descriptor
    uint32_t entry = 0, toc = 0;            // from it
    uint32_t opd_start = 0, opd_end = 0;    // the descriptor table (the section the entry descriptor is in)
    std::vector<std::pair<uint32_t, uint32_t>> opds;   // every descriptor: code address, TOC
    std::vector<Ps3Import> imports;
    uint32_t stub_text_start = 0, stub_text_end = 0;   // the import stubs' code (the section with the most stubs)
    uint32_t text_start = 0, text_end = 0;             // the code segment's executable range
    uint32_t tls_va = 0, tls_filesz = 0, tls_memsz = 0;
    // process parameters (PT 0x60000001): sdk version, primary thread priority and stack, malloc page size
    uint32_t sdk_version = 0, primary_prio = 0, primary_stack = 0, malloc_pagesize = 0;
    uint32_t bss_end = 0;                   // the highest address any segment reaches

    bool load(const std::string& path, std::string& err);
    bool load(const std::vector<uint8_t>& file, std::string& err);
    // memory access by guest address (big-endian values); nullptr / 0 outside the file-backed segments
    const uint8_t* ptr(uint32_t va, uint32_t len = 1) const;
    uint32_t u32(uint32_t va) const;
    uint16_t u16(uint32_t va) const;
    std::string cstr(uint32_t va) const;
    bool is_code(uint32_t va) const { return va >= text_start && va < text_end; }
};

// A PS3 function's NID: the first 4 bytes (little-endian) of SHA-1(name + Sony's fixed suffix).
uint32_t ps3_nid(const std::string& name);
// Names the HLE modules know, looked up by NID (filled from the runtime's own name list).
const std::map<uint32_t, std::string>& ps3_known_nids();

} // namespace kiln
