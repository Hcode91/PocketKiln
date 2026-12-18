// PocketKiln - Inno Setup installer reader. See kiln/inno.h.
// The layouts below are those of Unicode installers from Inno Setup 5.5.0 to 6.3.x, as innoextract
// (Daniel Scharrer, zlib licence) reads them; only the parts needed to find and unpack the files are kept.
// SPDX-License-Identifier: MIT
#include "kiln/inno.h"
#include "kiln/sha1.h"

extern "C" {
#include "LzmaDec.h"
#include "Lzma2Dec.h"
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <sys/stat.h>
#include <vector>
#include <zlib.h>

namespace kiln {
namespace {

// ------------------------------------------------------------------ small helpers
constexpr uint32_t ver(int a, int b, int c, int d = 0) { return (uint32_t)a << 24 | (uint32_t)b << 16 | (uint32_t)c << 8 | (uint32_t)d; }

void* lz_alloc(ISzAllocPtr, size_t n) { return malloc(n); }
void lz_free(ISzAllocPtr, void* p) { free(p); }
const ISzAlloc g_alloc = {lz_alloc, lz_free};

uint32_t crc32_of(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}


std::string utf16_to_utf8(const std::string& s) {
    std::string out;
    for (size_t i = 0; i + 1 < s.size(); i += 2) {
        uint32_t c = (uint8_t)s[i] | (uint32_t)(uint8_t)s[i + 1] << 8;
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < s.size()) {
            uint32_t c2 = (uint8_t)s[i + 2] | (uint32_t)(uint8_t)s[i + 3] << 8;
            if (c2 >= 0xDC00 && c2 < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (c2 - 0xDC00); i += 2; }
        }
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xC0 | c >> 6); out += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out += (char)(0xE0 | c >> 12); out += (char)(0x80 | ((c >> 6) & 63)); out += (char)(0x80 | (c & 63)); }
        else { out += (char)(0xF0 | c >> 18); out += (char)(0x80 | ((c >> 12) & 63)); out += (char)(0x80 | ((c >> 6) & 63)); out += (char)(0x80 | (c & 63)); }
    }
    return out;
}

struct File {
    FILE* f = nullptr;
    ~File() { if (f) fclose(f); }
    bool open(const std::string& p) { f = fopen(p.c_str(), "rb"); return f != nullptr; }
    bool seek(uint64_t pos) { return fseeko(f, (off_t)pos, SEEK_SET) == 0; }
    uint64_t size() { off_t cur = ftello(f); fseeko(f, 0, SEEK_END); off_t s = ftello(f); fseeko(f, cur, SEEK_SET); return (uint64_t)s; }
    bool read(void* p, size_t n) { return fread(p, 1, n, f) == n; }
};

// bounds-checked little-endian reader over a decoded header block
struct Cursor {
    const std::vector<uint8_t>& d;
    size_t p = 0;
    bool bad = false;
    explicit Cursor(const std::vector<uint8_t>& v) : d(v) {}
    bool need(size_t n) { if (bad || p + n > d.size()) { bad = true; return false; } return true; }
    uint64_t uint(int bytes) {
        if (!need((size_t)bytes)) return 0;
        uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) v |= (uint64_t)d[p + i] << (8 * i);
        p += (size_t)bytes;
        return v;
    }
    uint8_t u8() { return (uint8_t)uint(1); }
    uint32_t u32() { return (uint32_t)uint(4); }
    uint64_t u64() { return uint(8); }
    std::string str() {
        uint32_t n = u32();
        if (!need(n)) return "";
        std::string s((const char*)d.data() + p, n);
        p += n;
        return s;
    }
    void skip(size_t n) { if (need(n)) p += n; }
    void strs(int n) { for (int i = 0; i < n; ++i) str(); }
    // stored flag sets take ceil(n/8) bytes, but a 3-byte set is padded to 4
    void flags(int n) { size_t b = ((size_t)n + 7) / 8; if (b == 3) b = 4; skip(b); }
    uint64_t flag_bits(int n) {
        size_t b = ((size_t)n + 7) / 8;
        uint64_t v = uint((int)b);
        if (b == 3) skip(1);
        return v;
    }
};

// ------------------------------------------------------------------ installer layout
struct DataEntry {
    uint32_t first_slice = 0, last_slice = 0, chunk_offset = 0;
    uint64_t file_offset = 0, file_size = 0, chunk_size = 0;
    uint8_t sha1[20] = {};
    bool call_filter = false, compressed = false, encrypted = false;
};
struct FileEntry { std::string dest; uint32_t location = 0; std::string languages, check, after, before; };

struct Installer {
    std::string path, dir, stem;
    uint32_t version = 0;
    std::string version_text;
    uint32_t header_offset = 0, data_offset = 0;
    std::string app_name, base_filename;
    int compression = 0;   // 0 stored, 1 zlib, 2 bzip2, 3 lzma1, 4 lzma2
    uint32_t slices_per_disk = 1;
    bool encryption_used = false;
    std::vector<FileEntry> files;
    std::vector<DataEntry> data;
};

bool find_offsets(File& f, Installer& in, std::string& err) {
    static const uint8_t magic_a[12] = {'r', 'D', 'l', 'P', 't', 'S', 0xcd, 0xe6, 0xd7, '{', 0x0b, '*'};
    static const uint8_t magic_b[12] = {'n', 'S', '5', 'W', '7', 'd', 'T', 0x83, 0xaa, 0x1b, 0x0f, 'j'};
    uint64_t size = f.size();
    uint64_t limit = std::min<uint64_t>(size, 64ull << 20);   // the setup loader and its resources come first
    std::vector<uint8_t> buf(1 << 20);
    for (uint64_t at = 0; at < limit; at += buf.size() - 64) {
        size_t n = (size_t)std::min<uint64_t>(buf.size(), size - at);
        if (!f.seek(at) || !f.read(buf.data(), n)) break;
        for (size_t i = 0; i + 64 <= n; ++i) {
            if (buf[i] != 'r' && buf[i] != 'n') continue;
            if (memcmp(&buf[i], magic_a, 12) && memcmp(&buf[i], magic_b, 12)) continue;
            const uint8_t* t = &buf[i];
            auto rd = [&](size_t o) { return (uint32_t)t[o] | (uint32_t)t[o + 1] << 8 | (uint32_t)t[o + 2] << 16 | (uint32_t)t[o + 3] << 24; };
            // magic, revision, (unused), exe offset, exe size, exe crc, header offset, data offset, crc of all before
            uint32_t crc = rd(40);
            if (crc32_of(t, 40) != crc) continue;
            in.header_offset = rd(32);
            in.data_offset = rd(36);
            return true;
        }
        if (n < buf.size()) break;
    }
    err = "This isn't an Inno Setup installer PocketKiln can read (no setup data found).";
    return false;
}

// One compressed header block: crc, size, compressed flag, then 4 KB pieces each with its own crc.
bool read_block(File& f, uint64_t pos, std::vector<uint8_t>& out, uint64_t& next, std::string& err) {
    uint8_t h[9];
    if (!f.seek(pos) || !f.read(h, 9)) { err = "The installer is cut short."; return false; }
    uint32_t want = (uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24;
    if (crc32_of(h + 4, 5) != want) { err = "The installer's header is damaged."; return false; }
    uint32_t stored = (uint32_t)h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
    bool compressed = h[8] != 0;
    std::vector<uint8_t> raw(stored);
    if (!f.read(raw.data(), stored)) { err = "The installer is cut short."; return false; }
    next = pos + 9 + stored;
    std::vector<uint8_t> payload;
    payload.reserve(stored);
    for (size_t p = 0; p < raw.size();) {
        if (p + 4 > raw.size()) { err = "The installer's header is damaged."; return false; }
        uint32_t c = (uint32_t)raw[p] | (uint32_t)raw[p + 1] << 8 | (uint32_t)raw[p + 2] << 16 | (uint32_t)raw[p + 3] << 24;
        size_t n = std::min<size_t>(4096, raw.size() - p - 4);
        if (crc32_of(&raw[p + 4], n) != c) { err = "The installer's header is damaged (checksum)."; return false; }
        payload.insert(payload.end(), raw.begin() + (long)p + 4, raw.begin() + (long)(p + 4 + n));
        p += 4 + n;
    }
    if (!compressed) { out.swap(payload); return true; }
    if (payload.size() < 5) { err = "The installer's header is damaged."; return false; }
    CLzmaDec dec;
    LzmaDec_Construct(&dec);
    if (LzmaDec_Allocate(&dec, payload.data(), 5, &g_alloc) != SZ_OK) { err = "The installer's header can't be decompressed."; return false; }
    LzmaDec_Init(&dec);
    out.clear();
    size_t in_pos = 5;
    uint8_t tmp[1 << 16];
    for (;;) {
        SizeT dl = sizeof tmp, sl = payload.size() - in_pos;
        ELzmaStatus st;
        SRes r = LzmaDec_DecodeToBuf(&dec, tmp, &dl, payload.data() + in_pos, &sl, LZMA_FINISH_ANY, &st);
        in_pos += sl;
        out.insert(out.end(), tmp, tmp + dl);
        if (r != SZ_OK) { LzmaDec_Free(&dec, &g_alloc); err = "The installer's header can't be decompressed."; return false; }
        if (st == LZMA_STATUS_FINISHED_WITH_MARK || (dl == 0 && sl == 0)) break;
    }
    LzmaDec_Free(&dec, &g_alloc);
    return true;
}

bool parse_version(const char* s, Installer& in, std::string& err) {
    std::string v(s, strnlen(s, 64));
    in.version_text = v;
    size_t a = v.find('(');
    int x = 0, y = 0, z = 0, w = 0;
    if (a == std::string::npos || sscanf(v.c_str() + a, "(%d.%d.%d.%d)", &x, &y, &z, &w) < 3) {
        err = "Unknown installer version: " + v;
        return false;
    }
    in.version = ver(x, y, z, w);
    bool unicode = v.find("(u)") != std::string::npos || v.find("(U)") != std::string::npos || in.version >= ver(6, 3, 0);
    if (!unicode || in.version < ver(5, 5, 0) || in.version >= ver(6, 4, 0)) {
        err = "This installer was made with a version of Inno Setup PocketKiln can't read yet (" + v + ").";
        return false;
    }
    if (w) { err = "This installer was made with a modified Inno Setup PocketKiln can't read (" + v + ")."; return false; }
    return true;
}

int header_flag_count(uint32_t v) {
    int n = 13;   // DisableStartupPrompt .. DisableFinishedPage, for these versions
    if (v < ver(5, 6, 1)) n += 2;   // ChangesAssociations, ChangesEnvironment
    n += 28;      // UsePreviousAppDir .. EncryptionUsed .. DisableWelcomePage
    n += 3;       // CloseApplications, RestartApplications, AllowNetworkDrive
    if (v >= ver(5, 5, 7)) n += 1;
    if (v >= ver(6, 0, 0)) n += 3;
    if (v >= ver(6, 3, 0)) n += 1;
    return n;
}
// bit number of EncryptionUsed in the header flags
int header_encryption_bit(uint32_t v) { return v < ver(5, 6, 1) ? 37 : 36; }

bool parse_headers(File& f, Installer& in, std::string& err) {
    char vs[64];
    if (!f.seek(in.header_offset) || !f.read(vs, 64)) { err = "The installer is cut short."; return false; }
    if (!parse_version(vs, in, err)) return false;
    uint32_t v = in.version;
    std::vector<uint8_t> b1, b2;
    uint64_t next = 0, next2 = 0;
    if (!read_block(f, in.header_offset + 64, b1, next, err)) return false;
    if (!read_block(f, next, b2, next2, err)) return false;

    Cursor c(b1);
    // setup header strings
    in.app_name = utf16_to_utf8(c.str());
    c.strs(10);                     // versioned name, id, copyright, publisher, URL, support phone, support URL, updates URL, version, default dir
    c.str();                        // default group
    in.base_filename = utf16_to_utf8(c.str());
    c.strs(7);                      // uninstall files dir, uninstall name, icon, mutex, user name, organisation, serial
    c.strs(4);                      // readme, contact, comments, modify path
    c.strs(2);                      // create uninstall registry key, uninstallable
    c.str();                        // close applications filter (5.5.0)
    if (v >= ver(5, 5, 6)) c.str(); // setup mutex
    if (v >= ver(5, 6, 1)) c.strs(2);
    if (v >= ver(6, 3, 0)) c.strs(2);
    c.strs(3);                      // license, info before, info after
    c.str();                        // compiled code
    uint32_t n_lang = c.u32(), n_msg = c.u32(), n_perm = c.u32(), n_type = c.u32(), n_comp = c.u32(), n_task = c.u32();
    uint32_t n_dir = c.u32(), n_file = c.u32(), n_data = c.u32();
    c.skip(7 * 4);                  // icons, ini, registry, delete, uninstall delete, run, uninstall run
    c.skip(20);                     // windows version range
    c.skip(4 + 4);                  // back colours
    if (v < ver(5, 5, 7)) c.skip(4);
    if (v >= ver(6, 0, 0)) c.skip(1 + 4 + 4);   // wizard style, resize percentages
    if (v >= ver(5, 5, 7)) c.skip(1);           // image alpha format
    c.skip(20 + 8);                 // password SHA-1, salt
    c.skip(8);                      // extra disk space
    in.slices_per_disk = c.u32();
    c.skip(1 + 1 + 1);              // uninstall log mode, dir exists warning, privileges required
    if (v >= ver(6, 0, 0)) c.flags(2);
    c.skip(2);                      // language dialog, language detection
    in.compression = c.u8();        // stored, zlib, bzip2, lzma1, lzma2
    if (v < ver(6, 3, 0)) c.skip(2); // allowed architectures, 64-bit mode architectures
    c.skip(2);                      // dir page, program group page
    c.skip(8);                      // uninstall display size
    uint64_t hf = c.flag_bits(header_flag_count(v));
    in.encryption_used = (hf >> header_encryption_bit(v)) & 1;

    for (uint32_t i = 0; i < n_lang && !c.bad; ++i) { c.strs(10); c.skip(4 + 16 + 1); }
    for (uint32_t i = 0; i < n_msg && !c.bad; ++i) { c.strs(2); c.skip(4); }
    for (uint32_t i = 0; i < n_perm && !c.bad; ++i) c.str();
    for (uint32_t i = 0; i < n_type && !c.bad; ++i) { c.strs(4); c.skip(20); c.flags(1); c.skip(1 + 8); }
    for (uint32_t i = 0; i < n_comp && !c.bad; ++i) { c.strs(5); c.skip(8 + 4 + 1 + 20); c.flags(5); c.skip(8); }
    for (uint32_t i = 0; i < n_task && !c.bad; ++i) { c.strs(6); c.skip(4 + 1 + 20); c.flags(5); }
    for (uint32_t i = 0; i < n_dir && !c.bad; ++i) { c.strs(7); c.skip(4 + 20 + 2); c.flags(5); }
    for (uint32_t i = 0; i < n_file && !c.bad; ++i) {
        FileEntry fe;
        c.str();                                // source
        fe.dest = utf16_to_utf8(c.str());
        c.strs(2);                              // font name, strong assembly name
        c.strs(2);                              // components, tasks
        fe.languages = utf16_to_utf8(c.str());
        fe.check = utf16_to_utf8(c.str());
        fe.after = utf16_to_utf8(c.str());
        fe.before = utf16_to_utf8(c.str());
        c.skip(20);
        fe.location = c.u32();
        c.skip(4 + 8 + 2);                      // attributes, external size, permission
        c.flags(32);
        c.skip(1);                              // file type
        in.files.push_back(fe);
    }
    if (c.bad) { err = "The installer's file list couldn't be read (Inno Setup " + in.version_text + ")."; return false; }

    Cursor d(b2);
    int dflags = 9 + (v >= ver(5, 5, 7) && v < ver(6, 3, 0) ? 2 : 0);
    for (uint32_t i = 0; i < n_data && !d.bad; ++i) {
        DataEntry de;
        de.first_slice = d.u32();
        de.last_slice = d.u32();
        de.chunk_offset = d.u32();
        de.file_offset = d.u64();
        de.file_size = d.u64();
        de.chunk_size = d.u64();
        if (d.need(20)) { memcpy(de.sha1, &b2[d.p], 20); d.p += 20; }
        d.skip(8 + 4 + 4);                      // timestamp, file version
        uint64_t fl = d.flag_bits(dflags);
        de.call_filter = (fl >> 4) & 1;
        de.encrypted = (fl >> 6) & 1;
        de.compressed = (fl >> 7) & 1;
        if (v >= ver(6, 3, 0)) d.skip(1);       // sign mode
        in.data.push_back(de);
    }
    if (d.bad || d.p != b2.size()) { err = "The installer's data list couldn't be read (Inno Setup " + in.version_text + ")."; return false; }
    return true;
}

bool open_installer(const std::string& path, Installer& in, File& f, std::string& err) {
    in.path = path;
    size_t sl = path.find_last_of('/');
    in.dir = sl == std::string::npos ? "." : path.substr(0, sl);
    std::string name = sl == std::string::npos ? path : path.substr(sl + 1);
    size_t dot = name.find_last_of('.');
    in.stem = dot == std::string::npos ? name : name.substr(0, dot);
    if (!f.open(path)) { err = "Can't open the installer: " + std::string(strerror(errno)); return false; }
    return find_offsets(f, in, err) && parse_headers(f, in, err);
}

// A relative path inside the application folder for an installer destination ("{app}\x\y" or, in GOG Galaxy
// scripts, "x\y"), or "" for anything that goes elsewhere ({tmp}, {sys}, ...) or could leave the folder; a Visual C++
// runtime installer in {tmp} is kept, under __redist.
std::string app_path(const std::string& dest, bool bare_ok = false) {
    std::string d = dest;
    for (auto& ch : d) if (ch == '\\') ch = '/';
    std::string lower = d;
    for (auto& ch : lower) ch = (char)tolower((unsigned char)ch);
    std::string rel;
    if (lower.rfind("{app}/", 0) == 0) rel = d.substr(6);
    // the Visual C++ runtime installer the setup runs from its temporary folder: kept as __redist/<name>, so the
    // game's build can take the runtime DLLs it was made with out of it (a game config's "redist")
    else if (lower.rfind("{tmp}/vcredist", 0) == 0 && lower.find('/', 6) == std::string::npos && lower.size() > 4 &&
             lower.compare(lower.size() - 4, 4, ".exe") == 0)
        rel = "__redist/" + d.substr(6);
    else if (bare_ok && !d.empty() && d[0] != '{' && d[0] != '/') rel = d;
    else return "";
    if (rel.empty() || rel[0] == '/' || rel.find(':') != std::string::npos) return "";
    std::string seg;
    for (size_t i = 0; i <= rel.size(); ++i) {
        if (i == rel.size() || rel[i] == '/') { if (seg == ".." || seg == ".") return ""; seg.clear(); }
        else seg += rel[i];
    }
    return rel;
}

// 2 = for every language, 1 = includes English, 0 = other languages only
int language_score(const std::string& langs) {
    if (langs.empty()) return 2;
    std::string l = langs;
    for (auto& ch : l) ch = (char)tolower((unsigned char)ch);
    size_t p = 0;
    while ((p = l.find("en", p)) != std::string::npos) {
        bool start = p == 0 || !isalpha((unsigned char)l[p - 1]);
        bool neg = p > 0 && l[p - 1] == '!';
        if (start && !neg) return 1;
        p += 2;
    }
    return 0;
}

// The arguments of a script call like  before_install('md5', 'path', 2)  ("" entries for missing ones)
std::vector<std::string> script_call(const std::string& code, const char* name) {
    std::vector<std::string> args;
    size_t s0 = code.find_first_not_of(" \t\r\n");
    size_t nl = strlen(name);
    if (s0 == std::string::npos || code.compare(s0, nl, name) != 0) return args;
    size_t p = code.find_first_not_of(" \t", s0 + nl);
    if (p == std::string::npos || code[p] != '(') return args;
    ++p;
    for (;;) {
        p = code.find_first_not_of(" \t\r\n", p);
        if (p == std::string::npos) return {};
        std::string a;
        if (code[p] == '\'') {
            ++p;
            for (;;) {
                size_t e = code.find('\'', p);
                if (e == std::string::npos) return {};
                a += code.substr(p, e - p);
                p = e + 1;
                if (p < code.size() && code[p] == '\'') { a += '\''; ++p; } else break;
            }
        } else {
            size_t e = code.find_first_of(" \t\r\n,)", p);
            if (e == std::string::npos) return {};
            a = code.substr(p, e - p);
            p = e;
        }
        args.push_back(a);
        p = code.find_first_not_of(" \t\r\n", p);
        if (p == std::string::npos) return {};
        if (code[p] == ')') break;
        if (code[p] != ',') return {};
        ++p;
    }
    return args;
}

// Where each data entry's bytes go: a file and the position in it; GOG Galaxy installers split files into
// zlib-compressed parts kept under {tmp} and named by their script, which inflate into consecutive ranges.
struct Target { std::string path; uint64_t at; bool inflate; };
struct Plan {
    std::map<uint32_t, std::vector<Target>> by_data;
    std::vector<std::string> paths;
    uint64_t total = 0;      // bytes of stored data to read
    uint64_t out_bytes = 0;  // bytes of files written
};

void make_plan(const Installer& in, Plan& plan, const std::string& only = "") {
    struct Pick { int score; std::vector<std::pair<uint32_t, uint64_t>> parts; bool galaxy; };   // (data entry, size)
    std::map<std::string, Pick> chosen;
    auto offer = [&](const std::string& path, Pick&& pk) {
        if (!only.empty() && path.compare(0, only.size(), only) != 0) return;   // (only the files under that folder)
        auto it = chosen.find(path);
        if (it == chosen.end() || pk.score > it->second.score) chosen[path] = std::move(pk);
    };
    std::string cur_path;
    Pick cur{0, {}, true};
    size_t remaining = 0;
    auto flush = [&]() { if (!cur_path.empty() && !cur.parts.empty()) offer(cur_path, std::move(cur)); cur_path.clear(); cur = Pick{0, {}, true}; };
    for (auto& fe : in.files) {
        std::vector<std::string> start = script_call(fe.before, "before_install");
        if (start.empty()) start = script_call(fe.before, "before_install_dependency");
        if (!start.empty()) {
            flush();
            cur_path = start.size() >= 2 ? app_path(start[1], true) : "";
            remaining = start.size() >= 3 ? (size_t)strtoull(start[2].c_str(), nullptr, 10) : 1;
            if (!remaining) remaining = 1;
            std::vector<std::string> chk = script_call(fe.check, "check_if_install");
            cur.score = std::min(language_score(fe.languages), language_score(chk.empty() ? "" : chk[0]));
        }
        std::vector<std::string> part = script_call(fe.after, "after_install");
        if (part.empty()) part = script_call(fe.after, "after_install_dependency");
        if (!part.empty()) {
            if (remaining && part.size() >= 3 && fe.location < in.data.size()) {
                cur.parts.push_back({fe.location, strtoull(part[2].c_str(), nullptr, 10)});
                if (--remaining == 0) flush();
            }
            continue;
        }
        std::string p = app_path(fe.dest);
        if (getenv("KILN_INNO_LIST")) fprintf(stderr, "entry dest=%s loc=%u check=%s -> %s\n", fe.dest.c_str(), fe.location, fe.check.c_str(), p.c_str());
        if (!p.empty() && fe.location < in.data.size())
            offer(p, Pick{language_score(fe.languages), {{fe.location, in.data[fe.location].file_size}}, false});
    }
    flush();
    std::map<uint32_t, bool> counted;
    for (auto& [path, pk] : chosen) {
        plan.paths.push_back(path);
        uint64_t at = 0;
        for (auto& [di, size] : pk.parts) {
            plan.by_data[di].push_back({path, at, pk.galaxy});
            at += size;
            if (!counted[di]) { counted[di] = true; plan.total += in.data[di].file_size; }
        }
        plan.out_bytes += at;
    }
}

bool make_dirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            std::string p = path.substr(0, i);
            if (mkdir(p.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
}

// Reads a chunk's bytes from the installer or its .bin parts, moving to the next part as one ends.
struct SliceReader {
    Installer& in;
    File& setup;
    File part;
    uint32_t slice = 0xFFFFFFFFu;
    uint64_t slice_size = 0, pos = 0;
    bool embedded;
    SliceReader(Installer& i, File& s) : in(i), setup(s), embedded(i.data_offset != 0) {}
    std::string part_name(uint32_t n, const std::string& base) {
        char b[32];
        if (in.slices_per_disk <= 1) snprintf(b, sizeof b, "-%u.bin", n + 1);
        else snprintf(b, sizeof b, "-%u%c.bin", n / in.slices_per_disk + 1, (char)('a' + n % in.slices_per_disk));
        return in.dir + "/" + base + b;
    }
    bool open(uint32_t n, std::string& err) {
        if (embedded) { slice = 0; slice_size = setup.size(); return true; }
        if (part.f) { fclose(part.f); part.f = nullptr; }
        std::string a = part_name(n, in.stem), b = part_name(n, in.base_filename);
        if (!part.open(a) && !part.open(b)) { err = "Missing installer part " + a.substr(a.find_last_of('/') + 1) + " (put it next to the .exe)."; return false; }
        char magic[8];
        uint32_t sz = 0;
        if (!part.read(magic, 8) || memcmp(magic, "idska32\x1a", 8) || !part.read(&sz, 4)) { err = "Installer part " + a + " is damaged."; return false; }
        slice = n;
        slice_size = sz;
        pos = 12;
        return true;
    }
    bool seek(uint32_t n, uint32_t offset, std::string& err) {
        if (embedded) {
            if (n != 0) { err = "The installer refers to a missing part."; return false; }
            slice = 0; slice_size = setup.size();
            pos = (uint64_t)in.data_offset + offset;
            return setup.seek(pos);
        }
        if (n != slice && !open(n, err)) return false;
        pos = offset;
        return part.seek(pos);
    }
    bool read(uint8_t* p, size_t n, std::string& err) {
        while (n) {
            if (pos >= slice_size) {
                if (embedded || !open(slice + 1, err)) { if (err.empty()) err = "The installer is cut short."; return false; }
            }
            size_t k = (size_t)std::min<uint64_t>(n, slice_size - pos);
            if (!(embedded ? setup.read(p, k) : part.read(p, k))) { err = "The installer is cut short."; return false; }
            pos += k; p += k; n -= k;
        }
        return true;
    }
};

// Inno Setup's x86 CALL/JMP address filter (5.3.9 and later), undone per file
struct CallFilter {
    uint32_t offset = 0;
    int have = -1;   // -1: not inside an address; else bytes of the address read so far
    uint8_t a[4];
    void run(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
        for (size_t i = 0; i < n; ++i) {
            uint8_t b = in[i];
            offset++;
            if (have < 0) {
                out.push_back(b);
                if ((b == 0xE8 || b == 0xE9) && 0x10000 - ((offset - 1) % 0x10000) >= 5) have = 0;
                continue;
            }
            a[have++] = b;
            if (have < 4) continue;
            if (a[3] == 0x00 || a[3] == 0xFF) {
                uint32_t addr = offset & 0xFFFFFF;
                uint32_t rel = (a[0] | (uint32_t)a[1] << 8 | (uint32_t)a[2] << 16) - addr;
                a[0] = (uint8_t)rel; a[1] = (uint8_t)(rel >> 8); a[2] = (uint8_t)(rel >> 16);
                if (rel & 0x800000) a[3] = (uint8_t)~a[3];
            }
            out.insert(out.end(), a, a + 4);
            have = -1;
        }
    }
    void finish(std::vector<uint8_t>& out) { if (have > 0) out.insert(out.end(), a, a + have); have = -1; }
};

// a decompressor for one chunk
struct Decoder {
    int kind;   // 0 stored, 3 lzma1, 4 lzma2
    CLzmaDec l1;
    CLzma2Dec l2;
    bool ready = false;
    std::vector<uint8_t> props;
    explicit Decoder(int k) : kind(k) { LzmaDec_Construct(&l1); Lzma2Dec_CONSTRUCT(&l2); }
    ~Decoder() { if (ready) { if (kind == 3) LzmaDec_Free(&l1, &g_alloc); if (kind == 4) Lzma2Dec_Free(&l2, &g_alloc); } }
};

} // namespace

bool inno_read_info(const std::string& setup_exe, InnoInfo& info, std::string& err) {
    Installer in;
    File f;
    if (!open_installer(setup_exe, in, f, err)) return false;
    info.app_name = in.app_name;
    char b[32];
    snprintf(b, sizeof b, "%u.%u.%u", in.version >> 24, (in.version >> 16) & 255, (in.version >> 8) & 255);
    info.version = b;
    Plan plan;
    make_plan(in, plan);
    if (getenv("KILN_INNO_LIST")) for (auto& p : plan.paths) fprintf(stderr, "%s\n", p.c_str());
    info.app_bytes = plan.out_bytes;
    info.app_files = (uint32_t)plan.paths.size();
    if (gog_rar_present(setup_exe)) {   // the game itself is in the .bin parts' RAR archive
        uint64_t rb = 0;
        uint32_t rf = 0;
        if (!gog_rar_info(setup_exe, rb, rf, err)) return false;
        info.app_bytes += rb;
        info.app_files += rf;
    }
    return true;
}

static bool inno_extract_files(const std::string& setup_exe, const std::string& out_dir, std::string& err,
                               const std::function<bool(uint64_t, uint64_t, const std::string&)>& progress, bool rar,
                               const std::string& only = "");

bool inno_extract(const std::string& setup_exe, const std::string& out_dir, std::string& err,
                  const std::function<bool(uint64_t, uint64_t, const std::string&)>& progress) {
    // the installer's own files, then (older GOG installers) the game from the .bin parts' RAR archive
    bool rar = gog_rar_present(setup_exe);
    uint64_t rar_bytes = 0, inno_total = 0, inno_done = 0;
    uint32_t rar_files = 0;
    if (rar && !gog_rar_info(setup_exe, rar_bytes, rar_files, err)) return false;
    auto inno_progress = [&](uint64_t d, uint64_t t, const std::string& f) {
        inno_total = t; inno_done = d;
        return !progress || progress(d, t + rar_bytes, f);
    };
    if (!inno_extract_files(setup_exe, out_dir, err, inno_progress, rar)) return false;
    if (!rar) return true;
    if (!gog_rar_extract(setup_exe, out_dir, err, inno_done, inno_total + rar_bytes, progress)) return false;
    if (progress) progress(inno_total + rar_bytes, inno_total + rar_bytes, "");
    return true;
}

// Just the files under one folder of the game's (such as "__redist/", for an install made before that was kept)
bool inno_extract_folder(const std::string& setup_exe, const std::string& out_dir, const std::string& folder, std::string& err) {
    return inno_extract_files(setup_exe, out_dir, err, nullptr, false, folder);
}

static bool inno_extract_files(const std::string& setup_exe, const std::string& out_dir, std::string& err,
                               const std::function<bool(uint64_t, uint64_t, const std::string&)>& progress, bool rar,
                               const std::string& only) {
    Installer in;
    File setup;
    if (!open_installer(setup_exe, in, setup, err)) return false;
    if (in.encryption_used) { err = "This installer is password-protected; PocketKiln can't unpack it."; return false; }
    if (in.compression != 0 && in.compression != 3 && in.compression != 4) {
        err = "This installer uses a compression PocketKiln can't unpack yet.";
        return false;
    }
    Plan plan;
    make_plan(in, plan, only);
    if (plan.paths.empty()) {
        if (!only.empty()) { err = "The installer has no " + only + " files."; return false; }
        if (rar) { if (progress) progress(0, 0, ""); return true; }
        err = "This installer has no game files PocketKiln recognises.";
        return false;
    }
    // start every file empty (parts are written into place as they come)
    for (auto& p : plan.paths) {
        std::string full = out_dir + "/" + p;
        if (!make_dirs(full.substr(0, full.find_last_of('/')))) { err = "Can't create the folder for " + p + ": " + strerror(errno); return false; }
        FILE* fo = fopen(full.c_str(), "wb");
        if (!fo) { err = "Can't write " + p + ": " + strerror(errno); return false; }
        fclose(fo);
    }
    // chunks in the order they are stored
    struct ChunkKey { uint32_t slice, offset; bool operator<(const ChunkKey& o) const { return slice != o.slice ? slice < o.slice : offset < o.offset; } };
    std::map<ChunkKey, std::vector<uint32_t>> chunks;
    for (auto& [di, targets] : plan.by_data) {
        const DataEntry& de = in.data[di];
        if (de.encrypted) { err = "This installer's files are encrypted; PocketKiln can't unpack it."; return false; }
        chunks[{de.first_slice, de.chunk_offset}].push_back(di);
    }
    SliceReader sr(in, setup);
    uint64_t done = 0;
    std::vector<uint8_t> inbuf(1 << 20), outbuf(1 << 20), filtered, inflated(1 << 18);
    // one data entry being written: its targets, filter, checksum and (GOG parts) inflater
    struct Out {
        uint32_t di = 0;
        std::vector<FILE*> fs;
        std::vector<std::string> paths;
        bool inflate = false;
        z_stream z{};
        bool z_open = false;
        CallFilter cf;
        Sha1 sha;
        uint64_t written = 0;
        bool opened = false, finished = false;
        ~Out() { for (FILE* x : fs) fclose(x); if (z_open) inflateEnd(&z); }
    };
    for (auto& [key, entries] : chunks) {
        std::sort(entries.begin(), entries.end(), [&](uint32_t a, uint32_t b) { return in.data[a].file_offset < in.data[b].file_offset; });
        const DataEntry& first = in.data[entries[0]];
        if (!sr.seek(key.slice, key.offset, err)) return false;
        uint8_t magic[4];
        if (!sr.read(magic, 4, err)) return false;
        if (memcmp(magic, "zlb\x1a", 4)) { err = "The installer's data is damaged (bad chunk)."; return false; }
        uint64_t chunk_left = first.chunk_size;
        int kind = first.compressed ? in.compression : 0;
        Decoder dec(kind);
        if (kind == 3 || kind == 4) {
            size_t np = kind == 3 ? 5 : 1;
            uint8_t pr[5];
            if (chunk_left < np || !sr.read(pr, np, err)) { if (err.empty()) err = "The installer's data is damaged."; return false; }
            chunk_left -= np;
            SRes r = kind == 3 ? LzmaDec_Allocate(&dec.l1, pr, 5, &g_alloc) : Lzma2Dec_Allocate(&dec.l2, pr[0], &g_alloc);
            if (r != SZ_OK) { err = "The installer's data can't be decompressed (bad settings)."; return false; }
            dec.ready = true;
            if (kind == 3) LzmaDec_Init(&dec.l1); else Lzma2Dec_Init(&dec.l2);
        }
        std::vector<std::unique_ptr<Out>> outs;
        for (uint32_t di : entries) { auto o = std::make_unique<Out>(); o->di = di; outs.push_back(std::move(o)); }
        auto open_out = [&](Out& o) -> bool {
            for (auto& t : plan.by_data[o.di]) {
                std::string full = out_dir + "/" + t.path;
                FILE* fo = fopen(full.c_str(), "r+b");
                if (!fo || fseeko(fo, (off_t)t.at, SEEK_SET) != 0) { if (fo) fclose(fo); err = "Can't write " + t.path + ": " + strerror(errno); return false; }
                o.fs.push_back(fo);
                o.paths.push_back(t.path);
                o.inflate = t.inflate;
            }
            if (o.inflate) {
                if (inflateInit(&o.z) != Z_OK) { err = "Can't start unpacking " + o.paths[0]; return false; }
                o.z_open = true;
            }
            o.opened = true;
            return true;
        };
        auto put = [&](Out& o, const uint8_t* p, size_t n) -> bool {
            if (!o.inflate) {
                for (size_t k = 0; k < o.fs.size(); ++k)
                    if (n && fwrite(p, 1, n, o.fs[k]) != n) { err = "Can't write " + o.paths[k] + " (is the storage full?)"; return false; }
                return true;
            }
            o.z.next_in = const_cast<Bytef*>(p);
            o.z.avail_in = (uInt)n;
            while (o.z.avail_in) {
                o.z.next_out = inflated.data();
                o.z.avail_out = (uInt)inflated.size();
                int r = inflate(&o.z, Z_NO_FLUSH);
                if (r != Z_OK && r != Z_STREAM_END) { err = "A file in the installer is damaged: " + o.paths[0]; return false; }
                size_t got = inflated.size() - o.z.avail_out;
                for (size_t k = 0; k < o.fs.size(); ++k)
                    if (got && fwrite(inflated.data(), 1, got, o.fs[k]) != got) { err = "Can't write " + o.paths[k] + " (is the storage full?)"; return false; }
                if (r == Z_STREAM_END) break;
            }
            return true;
        };
        auto finish = [&](Out& o) -> bool {
            const DataEntry& de = in.data[o.di];
            if (de.call_filter) {
                filtered.clear(); o.cf.finish(filtered);
                if (!filtered.empty()) { o.sha.update(filtered.data(), filtered.size()); if (!put(o, filtered.data(), filtered.size())) return false; }
            }
            uint8_t h[20];
            o.sha.final(h);
            for (FILE* x : o.fs) fclose(x);
            o.fs.clear();
            if (o.z_open) { inflateEnd(&o.z); o.z_open = false; }
            o.finished = true;
            if (memcmp(h, de.sha1, 20)) { err = "Checksum mismatch for " + o.paths[0] + " (the installer may be damaged)."; return false; }
            if (progress && !progress(done, plan.total, o.paths[0])) { err = "Cancelled."; return false; }
            return true;
        };
        uint64_t need_end = 0;
        for (uint32_t di : entries) need_end = std::max(need_end, in.data[di].file_offset + in.data[di].file_size);
        uint64_t upos = 0;
        size_t in_have = 0, in_pos = 0, next_out = 0;
        auto emit = [&](const uint8_t* p, size_t n) -> bool {
            uint64_t a = upos, b = upos + n;
            for (size_t k = next_out; k < outs.size(); ++k) {
                Out& o = *outs[k];
                const DataEntry& de = in.data[o.di];
                if (de.file_offset > b || (de.file_offset == b && n)) break;
                if (o.finished) { if (k == next_out) next_out++; continue; }
                if (!o.opened && !open_out(o)) return false;
                uint64_t s0 = std::max(a, de.file_offset), e0 = std::min(b, de.file_offset + de.file_size);
                if (s0 < e0) {
                    const uint8_t* q = p + (s0 - a);
                    size_t len = (size_t)(e0 - s0);
                    const uint8_t* wp = q;
                    size_t wl = len;
                    if (de.call_filter) { filtered.clear(); o.cf.run(q, len, filtered); wp = filtered.data(); wl = filtered.size(); }
                    o.sha.update(wp, wl);
                    if (!put(o, wp, wl)) return false;
                    o.written += len;
                    done += len;
                }
                if (o.written >= de.file_size && !finish(o)) return false;
            }
            upos = b;
            return true;
        };
        if (!emit(nullptr, 0)) return false;   // empty files at the chunk's start
        while (upos < need_end) {
            if (in_pos == in_have) {
                size_t k = (size_t)std::min<uint64_t>(inbuf.size(), chunk_left);
                if (!k) { err = "The installer's data ended early."; return false; }
                if (!sr.read(inbuf.data(), k, err)) return false;
                chunk_left -= k;
                in_have = k; in_pos = 0;
            }
            SizeT dl = outbuf.size(), sl = in_have - in_pos;
            if (kind == 0) {
                dl = std::min<SizeT>(dl, sl);
                memcpy(outbuf.data(), inbuf.data() + in_pos, dl);
                sl = dl;
            } else {
                ELzmaStatus st;
                SRes r = kind == 3 ? LzmaDec_DecodeToBuf(&dec.l1, outbuf.data(), &dl, inbuf.data() + in_pos, &sl, LZMA_FINISH_ANY, &st)
                                   : Lzma2Dec_DecodeToBuf(&dec.l2, outbuf.data(), &dl, inbuf.data() + in_pos, &sl, LZMA_FINISH_ANY, &st);
                if (r != SZ_OK) { err = "The installer's data can't be decompressed."; return false; }
                if (dl == 0 && sl == 0) { err = "The installer's data ended early."; return false; }
            }
            in_pos += sl;
            size_t use = (size_t)std::min<uint64_t>(dl, need_end - upos);
            if (!emit(outbuf.data(), use)) return false;
        }
        for (auto& o : outs) if (!o->finished) { err = "The installer's data ended early (" + (o->paths.empty() ? std::string("?") : o->paths[0]) + ")."; return false; }
    }
    if (progress) progress(plan.total, plan.total, "");
    return true;
}

} // namespace kiln
