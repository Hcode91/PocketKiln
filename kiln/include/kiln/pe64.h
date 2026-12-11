// PocketKiln - PE32+ (x86-64 Windows) image loader
// SPDX-License-Identifier: MIT
//
// 64-bit games run identity-mapped: the image sits at its own preferred address in the host process,
// so guest pointers are host pointers. Functions come from the exception directory (.pdata), which
// x64 Windows requires for every non-leaf function, so discovery needs far less guessing than on x86.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kiln {

struct Pe64Section {
    std::string name;
    uint32_t rva = 0, vsize = 0, raw_off = 0, raw_size = 0, chars = 0;
    bool executable() const { return chars & 0x20000000u; }
    bool writable() const { return chars & 0x80000000u; }
};

struct Pe64Import {
    std::string dll, name;     // name empty if imported by ordinal
    uint16_t ordinal = 0;
    uint64_t iat_va = 0;       // absolute address of the IAT slot
};

struct Pe64Export {
    std::string name;          // empty if exported by ordinal only
    uint16_t ordinal = 0;      // biased by the export directory's base, as callers use it
    uint32_t rva = 0;          // 0 for a forwarder
    std::string forward;       // "DLL.Name" for a forwarder
};

// One RUNTIME_FUNCTION: a function (or a chunk of one) and its unwind information.
struct Pe64Function {
    uint32_t begin = 0, end = 0, unwind = 0;   // RVAs
    uint32_t parent = 0;                       // RVA of the primary function if this is a chained chunk, else 0
};

class Pe64Image {
public:
    bool load(const std::string& path);
    bool load_from_memory(const uint8_t* data, size_t size);
    const std::string& error() const { return error_; }

    uint64_t image_base() const { return base_; }
    uint64_t entry_va() const { return base_ + entry_rva_; }
    bool has_entry() const { return entry_rva_ != 0; }
    uint32_t size_of_image() const { return size_of_image_; }
    bool has_relocs() const { return reloc_size_ != 0; }
    uint32_t tls_rva() const { return tls_rva_; }
    // the exception directory (.pdata): RUNTIME_FUNCTIONs sorted by address
    uint32_t pdata_rva() const { return pdata_rva_; }
    uint32_t pdata_size() const { return pdata_size_; }

    const std::vector<Pe64Section>& sections() const { return sections_; }
    const std::vector<Pe64Import>& imports() const { return imports_; }
    const std::vector<Pe64Function>& functions() const { return functions_; }
    const std::vector<Pe64Export>& exports() const { return exports_; }
    // An export's absolute address by name ("#n" for ordinal n), 0 if absent or forwarded
    uint64_t export_va(const std::string& name) const;
    // Moves the image to [new_base], applying its base relocations (false if it has none)
    bool rebase(uint64_t new_base);

    // The image as it is mapped (index = RVA)
    const uint8_t* mapped() const { return image_.data(); }
    bool contains_va(uint64_t va) const { return va >= base_ && va - base_ < image_.size(); }
    const uint8_t* ptr_va(uint64_t va) const { return contains_va(va) ? image_.data() + (va - base_) : nullptr; }
    const Pe64Section* section_for_rva(uint32_t rva) const;
    bool is_code_va(uint64_t va) const;
    const Pe64Import* import_for_iat(uint64_t va) const;

private:
    std::string error_;
    std::vector<uint8_t> image_;
    std::vector<Pe64Section> sections_;
    std::vector<Pe64Import> imports_;
    std::vector<Pe64Function> functions_;
    std::vector<Pe64Export> exports_;
    std::vector<std::pair<uint32_t, uint8_t>> relocs_;   // RVA and type (10 = 64-bit, 3 = 32-bit)
    uint64_t base_ = 0;
    uint32_t entry_rva_ = 0, size_of_image_ = 0, reloc_size_ = 0, tls_rva_ = 0, pdata_rva_ = 0, pdata_size_ = 0;
};

} // namespace kiln
