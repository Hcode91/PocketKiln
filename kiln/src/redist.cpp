// PocketKiln - DLLs from a redistributable installer that came with the game (see kiln/redist.h).
// SPDX-License-Identifier: MIT
#include "kiln/redist.h"
#include "kiln/sha1.h"

extern "C" {
#include "mspack.h"
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

namespace kiln {
namespace {

using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------- libmspack on memory buffers
// "Files" are named buffers in a table, so nothing is written to disk until a wanted DLL is found.
struct MemSys {
    mspack_system sys;   // first, so the mspack_system* libmspack passes back is this
    std::map<std::string, Bytes> files;
};
struct MemFile { Bytes* data; size_t pos; };

static mspack_file* m_open(mspack_system* s, const char* name, int mode) {
    MemSys* ms = (MemSys*)s;
    Bytes* b;
    if (mode == MSPACK_SYS_OPEN_READ) {
        auto it = ms->files.find(name);
        if (it == ms->files.end()) return nullptr;
        b = &it->second;
    } else {
        b = &ms->files[name];
        if (mode == MSPACK_SYS_OPEN_WRITE) b->clear();
    }
    return (mspack_file*)new MemFile{b, mode == MSPACK_SYS_OPEN_APPEND ? b->size() : 0};
}
static void m_close(mspack_file* f) { delete (MemFile*)f; }
static int m_read(mspack_file* f, void* buf, int n) {
    MemFile* m = (MemFile*)f;
    if (n < 0) return -1;
    size_t k = std::min((size_t)n, m->data->size() - std::min(m->pos, m->data->size()));
    memcpy(buf, m->data->data() + m->pos, k);
    m->pos += k;
    return (int)k;
}
static int m_write(mspack_file* f, void* buf, int n) {
    MemFile* m = (MemFile*)f;
    if (n < 0) return -1;
    if (m->pos + n > m->data->size()) m->data->resize(m->pos + n);
    memcpy(m->data->data() + m->pos, buf, n);
    m->pos += n;
    return n;
}
static int m_seek(mspack_file* f, off_t off, int mode) {
    MemFile* m = (MemFile*)f;
    int64_t base = mode == MSPACK_SYS_SEEK_START ? 0 : mode == MSPACK_SYS_SEEK_CUR ? (int64_t)m->pos : (int64_t)m->data->size();
    int64_t p = base + off;
    if (p < 0 || p > (int64_t)m->data->size()) return -1;
    m->pos = (size_t)p;
    return 0;
}
static off_t m_tell(mspack_file* f) { return (off_t)((MemFile*)f)->pos; }
static void m_message(mspack_file*, const char*, ...) {}
static void* m_alloc(mspack_system*, size_t n) { return malloc(n); }
static void m_free(void* p) { free(p); }
static void m_copy(void* src, void* dst, size_t n) { memmove(dst, src, n); }

// ---------------------------------------------------------------- OLE compound files (.msi)
static uint32_t u32(const Bytes& b, size_t at) { return at + 4 <= b.size() ? (uint32_t)b[at] | b[at + 1] << 8 | b[at + 2] << 16 | (uint32_t)b[at + 3] << 24 : 0xFFFFFFFFu; }
static uint16_t u16(const Bytes& b, size_t at) { return at + 2 <= b.size() ? (uint16_t)(b[at] | b[at + 1] << 8) : 0; }

// Every stream of a compound file (an .msi's tables and its embedded cabinets)
static std::vector<Bytes> cfb_streams(const Bytes& f) {
    std::vector<Bytes> out;
    static const uint8_t sig[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
    if (f.size() < 512 || memcmp(f.data(), sig, 8)) return out;
    uint32_t ss = 1u << u16(f, 0x1E), mss = 1u << u16(f, 0x20);
    if (ss < 512 || ss > 4096 || mss > ss) return out;
    uint32_t cutoff = u32(f, 0x38);
    auto sector = [&](uint32_t s) { return (size_t)(s + 1) * ss; };
    // the FAT, from the header's DIFAT entries and any DIFAT sectors
    std::vector<uint32_t> fat_sectors;
    for (int i = 0; i < 109; ++i) { uint32_t s = u32(f, 0x4C + 4 * i); if (s < 0xFFFFFFFAu) fat_sectors.push_back(s); }
    for (uint32_t d = u32(f, 0x44), n = 0; d < 0xFFFFFFFAu && n < 10000; ++n) {
        for (uint32_t i = 0; i + 1 < ss / 4; ++i) { uint32_t s = u32(f, sector(d) + 4 * i); if (s < 0xFFFFFFFAu) fat_sectors.push_back(s); }
        d = u32(f, sector(d) + ss - 4);
    }
    std::vector<uint32_t> fat;
    for (uint32_t s : fat_sectors) for (uint32_t i = 0; i < ss / 4; ++i) fat.push_back(u32(f, sector(s) + 4 * i));
    auto chain = [&](uint32_t s, uint64_t size) {
        Bytes b;
        for (uint32_t n = 0; s < 0xFFFFFFFAu && s < fat.size() && n < fat.size() && b.size() < size; ++n) {
            size_t at = sector(s);
            if (at + ss > f.size()) break;
            b.insert(b.end(), f.begin() + at, f.begin() + at + ss);
            s = fat[s];
        }
        if (b.size() > size) b.resize(size);
        return b;
    };
    Bytes dir = chain(u32(f, 0x30), (uint64_t)fat.size() * ss);
    if (dir.size() < 128) return out;
    // the mini stream (in the root entry) and the mini FAT, for streams under the cut-off
    Bytes mini = chain(u32(dir, 0x74), u32(dir, 0x78));
    Bytes minifat_b = chain(u32(f, 0x3C), (uint64_t)u32(f, 0x40) * ss);
    for (size_t e = 0; e + 128 <= dir.size(); e += 128) {
        if (dir[e + 0x42] != 2) continue;   // streams only
        uint32_t start = u32(dir, e + 0x74), size = u32(dir, e + 0x78);
        if (size < cutoff) {
            Bytes b;
            for (uint32_t s = start, n = 0; s < 0xFFFFFFFAu && (size_t)(s + 1) * mss <= mini.size() && b.size() < size && n < 1000000; ++n) {
                b.insert(b.end(), mini.begin() + (size_t)s * mss, mini.begin() + (size_t)(s + 1) * mss);
                s = u32(minifat_b, 4 * (size_t)s);
            }
            if (b.size() > size) b.resize(size);
            out.push_back(std::move(b));
        } else out.push_back(chain(start, size));
    }
    return out;
}

// ---------------------------------------------------------------- the search
struct Search {
    MemSys ms{};
    const std::map<std::string, std::string>* want = nullptr;
    std::string out_dir;
    std::set<std::string> written;
    uint64_t budget = 512ull << 20;   // bytes unpacked in all, so a strange file can't run away
    std::string err;

    static std::string hex(const uint8_t h[20]) {
        static const char* d = "0123456789abcdef";
        std::string s;
        for (int i = 0; i < 20; ++i) { s += d[h[i] >> 4]; s += d[h[i] & 15]; }
        return s;
    }

    void look(const Bytes& data, int depth) {
        Sha1 sh;
        sh.update(data.data(), data.size());
        uint8_t h[20];
        sh.final(h);
        auto w = want->find(hex(h));
        if (w != want->end() && !written.count(w->second)) {
            std::string path = out_dir + "/" + w->second;
            if (FILE* o = fopen(path.c_str(), "wb")) {
                bool ok = fwrite(data.data(), 1, data.size(), o) == data.size();
                fclose(o);
                if (ok) written.insert(w->second); else { remove(path.c_str()); err = "Couldn't write " + path; }
            } else err = "Couldn't write " + path;
            return;
        }
        if (depth >= 5 || written.size() == want->size()) return;
        for (Bytes& s : cfb_streams(data)) look(s, depth + 1);
        cabinets(data, depth);
    }

    // every Microsoft cabinet in the data (a self-extracting installer keeps one in its resources)
    void cabinets(const Bytes& data, int depth) {
        for (size_t at = 0; at + 36 <= data.size() && written.size() < want->size(); ++at) {
            if (data[at] != 'M' || memcmp(&data[at], "MSCF\0\0\0\0", 8)) continue;
            uint32_t size = u32(data, at + 8);
            if (size < 36 || at + size > data.size() || data[at + 24] != 3 || data[at + 25] != 1) continue;   // version 1.3
            std::string name = "cab" + std::to_string(depth) + "_" + std::to_string(at);
            ms.files[name].assign(data.begin() + at, data.begin() + at + size);
            mscab_decompressor* cd = mspack_create_cab_decompressor(&ms.sys);
            if (!cd) { ms.files.erase(name); return; }
            if (mscabd_cabinet* cab = cd->open(cd, (char*)name.c_str())) {
                for (mscabd_file* f = cab->files; f && written.size() < want->size(); f = f->next) {
                    if (f->length > budget) continue;
                    std::string out = name + "/" + std::to_string((uintptr_t)f);
                    if (cd->extract(cd, f, (char*)out.c_str()) == MSPACK_ERR_OK) {
                        Bytes b = std::move(ms.files[out]);
                        ms.files.erase(out);
                        budget -= std::min<uint64_t>(budget, b.size());
                        look(b, depth + 1);
                    } else ms.files.erase(out);
                }
                cd->close(cd, cab);
            }
            mspack_destroy_cab_decompressor(cd);
            ms.files.erase(name);
            at += size - 1;
        }
    }
};

} // namespace

int redist_extract(const std::string& installer, const std::string& out_dir, const std::map<std::string, std::string>& want,
                   std::string& err) {
    Bytes data;
    if (FILE* f = fopen(installer.c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0 && n < (512l << 20)) { data.resize((size_t)n); if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear(); }
        fclose(f);
    }
    if (data.empty()) { err = "Couldn't read " + installer; return 0; }
    auto s = std::make_unique<Search>();
    s->ms.sys = mspack_system{m_open, m_close, m_read, m_write, m_seek, m_tell, m_message, m_alloc, m_free, m_copy, nullptr};
    s->want = &want;
    s->out_dir = out_dir;
    s->look(data, 0);
    if (s->written.empty()) err = s->err.empty() ? "None of the files were found in " + installer : s->err;
    return (int)s->written.size();
}

} // namespace kiln
