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
    uint32_t base_ = 0, entry_rva_ = 0, size_of_image_ = 0, timestamp_ = 0;
    bool has_relocs_ = false;
};

} // namespace kiln
