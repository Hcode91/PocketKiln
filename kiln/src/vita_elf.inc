// PocketKiln - PS Vita executables (decrypted SCE ELF, eboot.elf) for the ARMv7 recompiler.
// SPDX-License-Identifier: MIT
//
// Included by ios_recomp.cpp inside its namespace. It builds the same view of the program the
// recompiler gets from a Mach-O:
//  - segments at their link addresses (a Vita eboot is linked at 0x81000000 and is loaded there, so
//    its relocations never need applying);
//  - every function start, from the ARM exception index (.ARM.exidx, listed in the module info), with
//    the Thumb bit taken from Thumb pointers into the code found in the data;
//  - imports: each imported function's 16-byte stub becomes an import named "<Library>_<NID>",
//    e.g. "SceGxm_0xB0F1E4EC", which the Vita runtime binds by that name;
//  - imported variables: the MOVW/MOVT pairs that load their addresses are patched here, before
//    decoding, to fixed addresses (VITA_VAR_BASE + 0x1000 * k) where the runtime puts the variables.

static constexpr uint32_t VITA_VAR_BASE = 0xE0000000u;

static uint16_t le16(const std::string& d, size_t o) { uint16_t v; memcpy(&v, d.data() + o, 2); return v; }

MachO::MachO(VitaTag, std::string elf) {
    data = std::move(elf);
    if (data.size() < 0x34 || rd32(data, 0) != 0x464c457fu || data[4] != 1 || le16(data, 0x12) != 40)
        throw std::runtime_error("not a 32-bit ARM ELF");
    uint16_t type = le16(data, 0x10);
    if (type != 0xfe00 && type != 0xfe04 && type != 2) throw std::runtime_error("not a Vita executable (ELF type " + hx(type) + ")");
    vita = true;
    cpusubtype = 9;                          // ARMv7
    uint32_t entry = rd32(data, 0x18), phoff = rd32(data, 0x1c);
    uint16_t phnum = le16(data, 0x2c);
    struct Ph { uint32_t type, off, va, fs, ms, flags; };
    std::vector<Ph> ph;
    for (uint16_t k = 0; k < phnum; ++k) {
        size_t o = phoff + 32 * (size_t)k;
        ph.push_back({rd32(data, o), rd32(data, o + 4), rd32(data, o + 8), rd32(data, o + 16), rd32(data, o + 20), rd32(data, o + 24)});
    }
    int text_k = -1;
    for (size_t k = 0; k < ph.size(); ++k) {
        if (ph[k].type != 1) continue;
        bool x = ph[k].flags & 1;
        if (x && text_k < 0) text_k = (int)k;
        segments.push_back({x ? "__TEXT" : "__DATA", ph[k].va, ph[k].ms, ph[k].off, ph[k].fs});
        Section sec{x ? "__TEXT" : "__DATA", x ? "__text" : "__data", ph[k].va, ph[k].fs, ph[k].off, 0, 0, 0};
        all_sections.push_back(sec);
        if (!sections.count(sec.name)) { sections[sec.name] = sec; section_order.push_back(sec.name); }
    }
    if (text_k < 0) throw std::runtime_error("no code segment");
    const uint32_t base = ph[text_k].va;

    // sce_module_info: e_entry is its offset in the code segment (the top two bits, the segment, are 0)
    size_t mi = ph[text_k].off + (entry & 0x3fffffffu);
    if (mi + 0x5c > data.size()) throw std::runtime_error("module info outside the file");
    vita_module_name = data.substr(mi + 4, 27);
    vita_module_name.resize(strnlen(vita_module_name.c_str(), 27));
    auto mi32 = [&](int k) { return rd32(data, mi + 32 + 4 * (size_t)k); };
    uint32_t export_top = mi32(1), export_end = mi32(2), import_top = mi32(3), import_end = mi32(4);
    uint32_t mod_start = mi32(9), exidx_top = mi32(11), exidx_end = mi32(12);
    vita_tls = {mi32(6), mi32(7), mi32(8)};

    auto need = [&](int64_t va, size_t n) {
        auto off = file_offset(va);
        if (!off || *off + n > data.size()) throw std::runtime_error("bad address " + hx(va) + " in the module info");
        return *off;
    };
    auto cstr = [&](uint32_t va) {
        size_t o = need(va, 1), e = data.find('\0', o);
        return data.substr(o, e == std::string::npos ? std::string::npos : e - o);
    };

    // exports: module_start (NID 0x935CD196) is where the program starts; the rest are noted for the runtime
    std::optional<uint32_t> start;
    if (mod_start != 0xffffffffu) start = base + mod_start;
    for (uint32_t o = base + export_top; o < base + export_end;) {
        size_t f = need(o, 0x20);
        uint16_t size = le16(data, f), nf = le16(data, f + 6);
        uint32_t nv = rd32(data, f + 8), nidt = rd32(data, f + 24), entt = rd32(data, f + 28);
        for (uint32_t k = 0; k < nf + nv; ++k) {
            uint32_t nid = rd32(data, need(nidt + 4 * k, 4)), val = rd32(data, need(entt + 4 * k, 4));
            vita_exports.push_back({nid, val, k < nf});
            if (k < nf && nid == 0x935CD196u) start = val;
        }
        if (!size) break;
        o += size;
    }
    if (!start) throw std::runtime_error("no module_start");
    lc_main = *start;

    // imports
    uint32_t var_k = 0;
    for (uint32_t o = base + import_top; o < base + import_end;) {
        size_t f = need(o, 0x24);
        uint16_t size = le16(data, f), nf = le16(data, f + 6), nv = le16(data, f + 8);
        uint32_t name_va, fnt, fet, vnt, vet;
        if (size == 0x34) { need(o, 0x34); name_va = rd32(data, f + 20); fnt = rd32(data, f + 28); fet = rd32(data, f + 32); vnt = rd32(data, f + 36); vet = rd32(data, f + 40); }
        else if (size == 0x24) { name_va = rd32(data, f + 16); fnt = rd32(data, f + 20); fet = rd32(data, f + 24); vnt = rd32(data, f + 28); vet = rd32(data, f + 32); }
        else throw std::runtime_error("import table entry of size " + hx(size));
        std::string lib = cstr(name_va);
        for (uint32_t k = 0; k < nf; ++k) {
            uint32_t nid = rd32(data, need(fnt + 4 * k, 4)), stub = rd32(data, need(fet + 4 * k, 4));
            char nm[96];
            snprintf(nm, sizeof nm, "%s_0x%08X", lib.c_str(), nid);
            vita_imports[stub] = {true, nm};
        }
        for (uint32_t k = 0; k < nv; ++k, ++var_k) {
            uint32_t nid = rd32(data, need(vnt + 4 * k, 4)), refs = rd32(data, need(vet + 4 * k, 4));
            uint32_t addr = VITA_VAR_BASE + 0x1000u * var_k;
            char nm[96];
            snprintf(nm, sizeof nm, "%s_0x%08X", lib.c_str(), nid);
            vita_vars.push_back({nm, addr});
            patch_var_refs(refs, addr, base, need);
        }
        o += size;
    }

    // functions: the exception index lists every function with unwind information (almost all of them)
    std::set<uint32_t> starts;
    for (uint32_t a = base + exidx_top; a + 8 <= base + exidx_end; a += 8) {
        uint32_t w = rd32(data, need(a, 4));
        int32_t off = (int32_t)(w << 1) >> 1;    // prel31
        uint32_t fn = a + (uint32_t)off;
        starts.insert(fn);
    }
    starts.insert(*start);
    for (auto& e : vita_exports) if (e.func) starts.insert(e.value);
    // Thumb function pointers in the data (vtables, callbacks) mark the rest
    for (auto& sg : segments) {
        if (sg.name != "__DATA") continue;
        for (uint32_t off = 0; off + 4 <= sg.fs; off += 4) {
            uint32_t v = rd32(data, sg.fo + off);
            if ((v & 1) && v >= base + 0x10 && v < base + ph[text_k].fs && !vita_imports.count(v & ~1u))
                vita_pointer_starts.insert(v);
        }
    }
    for (uint32_t s : starts) {
        uint32_t a = s & ~1u;
        bool th = (s & 1) || vita_pointer_starts.count(a | 1);
        // an exidx entry without the Thumb bit: Thumb unless it's an ARM import stub or an ARM-mode entry
        if (!(s & 1) && !vita_imports.count(a) && !th) th = looks_thumb(a);
        function_starts.push_back(th ? (a | 1) : a);
    }
    for (uint32_t v : vita_pointer_starts)
        if (!starts.count(v & ~1u) && !starts.count(v)) function_starts.push_back(v);
}

// A Vita variable import's reference list: a header word (0x40 | count << 8), then records of
// (byte 1, byte relocation type, u16 0, u32 offset in the code segment). Type 0x2f is MOVW, 0x30 MOVT
// (Thumb-2), 2 a plain 32-bit word.
template <class Need>
void MachO::patch_var_refs(uint32_t refs, uint32_t addr, uint32_t base, Need& need) {
    size_t h = need(refs, 4);
    uint32_t head = rd32(data, h);
    if ((head & 0xff) != 0x40) throw std::runtime_error("unknown variable import list at " + hx(refs));
    uint32_t count = head >> 8;
    size_t p = h + 4;
    // a count of pairs: read until the records stop looking like records, at most 2 * count + 1
    for (uint32_t r = 0; r < 2 * count + 2; ++r, p += 8) {
        if (p + 8 > data.size()) break;
        uint8_t b0 = (uint8_t)data[p], ty = (uint8_t)data[p + 1];
        if (b0 != 1 || le16(data, p + 2) != 0) break;
        uint32_t at = base + rd32(data, p + 4);
        auto off = file_offset(at);
        if (!off || *off + 4 > data.size()) throw std::runtime_error("variable reference outside the image at " + hx(at));
        if (ty == 0x2f || ty == 0x30) {                // Thumb-2 MOVW / MOVT: imm4:i:imm3:imm8
            uint16_t v = ty == 0x2f ? (uint16_t)addr : (uint16_t)(addr >> 16);
            uint16_t h1 = le16(data, *off), h2 = le16(data, *off + 2);
            h1 = (uint16_t)((h1 & 0xfbf0) | ((v >> 12) & 0xf) | (((v >> 11) & 1) << 10));
            h2 = (uint16_t)((h2 & 0x8f00) | (((v >> 8) & 7) << 12) | (v & 0xff));
            memcpy(&data[*off], &h1, 2);
            memcpy(&data[*off + 2], &h2, 2);
        } else if (ty == 2) {
            uint32_t w = rd32(data, *off) + addr;
            memcpy(&data[*off], &w, 4);
        } else {
            throw std::runtime_error("variable reference of relocation type " + hx(ty));
        }
        vita_var_refs++;
    }
}

// a guess for an exidx entry with no Thumb bit and no Thumb pointer: ARM code's top nibble is almost
// always the "always" condition (0xE)
bool MachO::looks_thumb(uint32_t a) const {
    auto w = u32(a);
    if (!w) return true;
    return (*w >> 28) != 0xe;
}
