// PocketKiln - PE32 image loader
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kiln {

struct PeSection {
    std::string name;
    uint32_t va = 0;        // RVA
    uint32_t vsize = 0;
    uint32_t raw_off = 0;
    uint32_t raw_size = 0;
    uint32_t chars = 0;
    bool executable() const { return chars & 0x20000000u; }
    bool writable() const { return chars & 0x80000000u; }
};

struct PeImport {
    std::string dll;
    std::string name;      // empty if by ordinal
    uint16_t ordinal = 0;
    uint32_t iat_va = 0;   // absolute VA of the IAT slot
};

struct PeExport {
    std::string name;      // empty if exported by ordinal only
    uint16_t ordinal = 0;  // (biased by the export directory's base, as callers use it)
    uint32_t rva = 0;      // 0 for a forwarder
    std::string forward;   // "DLL.Name" for a forwarder
};

class PeImage {
public:
    // Loads and maps a PE32 (i386) image. Returns false and sets error on failure.
    bool load(const std::string& path);
    bool load_from_memory(const uint8_t* data, size_t size);

    const std::string& error() const { return error_; }

    uint32_t image_base() const { return base_; }
    uint32_t entry_va() const { return base_ + entry_rva_; }
    uint32_t size_of_image() const { return size_of_image_; }
    uint32_t timestamp() const { return timestamp_; }
    bool has_relocs() const { return has_relocs_; }
    bool is_dll() const { return (characteristics_ & 0x2000) != 0; }

    // Moves the image to [new_base], applying its base relocations (only possible when it has them).
    bool rebase(uint32_t new_base);
    uint32_t original_base() const { return original_base_; }   // the base the file asks for (before any rebase)
    // RVAs of the 32-bit absolute addresses the relocation table fixes up
    const std::vector<uint32_t>& reloc_rvas() const { return relocs_; }
    const std::vector<PeExport>& exports() const { return exports_; }
    // An export's absolute address by name ("#n" for ordinal n), 0 if absent or forwarded
    uint32_t export_va(const std::string& name) const;

    const std::vector<PeSection>& sections() const { return sections_; }
    const std::vector<PeImport>& imports() const { return imports_; }

    // Mapped image (index = RVA)
    const uint8_t* mapped() const { return image_.data(); }
    bool contains_va(uint32_t va) const { return va >= base_ && va - base_ < image_.size(); }
    const uint8_t* ptr_va(uint32_t va) const { return contains_va(va) ? image_.data() + (va - base_) : nullptr; }
    bool read_u32(uint32_t va, uint32_t& out) const;

    const PeSection* section_for_va(uint32_t va) const;
    bool is_code_va(uint32_t va) const;
    const PeImport* import_for_iat(uint32_t va) const;

private:
    std::string error_;
    std::vector<uint8_t> image_;
    std::vector<PeSection> sections_;
    std::vector<PeImport> imports_;
    std::vector<PeExport> exports_;
    std::vector<uint32_t> relocs_;
    uint32_t base_ = 0, entry_rva_ = 0, size_of_image_ = 0, timestamp_ = 0;
    uint32_t original_base_ = 0;
    uint16_t characteristics_ = 0;
    bool has_relocs_ = false;
};

// Delphi and C++Builder programs: their linker names the code sections CODE or .text + .itext, and puts type
// information, strings and constants between the routines.
inline bool image_is_delphi(const PeImage& pe) {
    for (const auto& s : pe.sections())
        if (s.name == ".itext" || s.name == "CODE") return true;
    return false;
}
} // namespace kiln
