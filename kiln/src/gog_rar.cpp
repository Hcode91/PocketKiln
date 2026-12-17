// PocketKiln - older GOG installers (2013-2016 style): the setup .exe is an Inno Setup front end whose own file list is
// almost empty, and the game itself is a RAR archive in the .bin parts beside it (setup_x-1.bin, -2.bin, ... as one
// multi-volume archive), which the installer unpacks with unrar.dll. The game's files are under "game\" in it, with a
// few more under "support\app\" (default config files); the other folders (__unpacker, DirectXpackage, dotNet4 ...)
// are for the installer. Read with libarchive (BSD licence).
// SPDX-License-Identifier: MIT
#include "kiln/inno.h"

#include <archive.h>
#include <archive_entry.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <vector>

namespace kiln {

namespace {

bool starts_with(const std::string& s, const char* p) { return s.compare(0, strlen(p), p) == 0; }

// the .bin parts next to the installer, if the first one is a RAR archive
std::vector<std::string> rar_parts(const std::string& setup_exe) {
    std::vector<std::string> parts;
    std::string base = setup_exe;
    size_t dot = base.find_last_of('.'), slash = base.find_last_of('/');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) base.resize(dot);
    for (int n = 1; n < 100; ++n) {
        std::string p = base + "-" + std::to_string(n) + ".bin";
        FILE* f = fopen(p.c_str(), "rb");
        if (!f) break;
        unsigned char sig[7] = {0};
        size_t got = fread(sig, 1, 7, f);
        fclose(f);
        if (n == 1 && (got < 7 || memcmp(sig, "Rar!\x1a\x07", 6))) break;   // RAR 4 (…\x00) or RAR 5 (…\x01)
        parts.push_back(p);
    }
    return parts;
}

struct Reader {
    archive* a = nullptr;
    std::vector<const char*> names;
    ~Reader() { if (a) archive_read_free(a); }
    bool open(const std::vector<std::string>& parts, std::string& err) {
        a = archive_read_new();
        archive_read_support_format_rar(a);
        for (auto& p : parts) names.push_back(p.c_str());
        names.push_back(nullptr);
        if (archive_read_open_filenames(a, names.data(), 1 << 20) != ARCHIVE_OK) {
            err = std::string("Can't read the installer's .bin: ") + (archive_error_string(a) ? archive_error_string(a) : "unknown error");
            return false;
        }
        return true;
    }
    // the next entry's path with '/' separators; 0 at the end, -1 on error
    int next(std::string& path, archive_entry*& e, std::string& err) {
        int r = archive_read_next_header(a, &e);
        if (r == ARCHIVE_EOF) return 0;
        if (r < ARCHIVE_WARN) { err = std::string("The installer's .bin is damaged: ") + (archive_error_string(a) ? archive_error_string(a) : ""); return -1; }
        const char* p = archive_entry_pathname_utf8(e);
        if (!p) p = archive_entry_pathname(e);
        path = p ? p : "";
        for (char& ch : path) if (ch == '\\') ch = '/';
        return 1;
    }
};

// where an entry goes in the game folder ("" for none)
std::string target(const std::string& path, bool has_game) {
    if (path.empty() || path.find("../") != std::string::npos || path[0] == '/') return "";
    if (has_game) {
        if (starts_with(path, "game/")) return path.substr(5);
        if (starts_with(path, "support/app/")) return path.substr(12);   // GOG's extra files for the game folder (config.ini ...)
        return "";
    }
    return starts_with(path, "__") ? "" : path;
}

bool make_dirs(const std::string& dir) {
    if (dir.empty()) return true;
    std::string cur;
    size_t i = 0;
    while (i <= dir.size()) {
        size_t j = dir.find('/', i);
        if (j == std::string::npos) j = dir.size();
        cur = dir.substr(0, j);
        if (!cur.empty() && mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        i = j + 1;
    }
    return true;
}

// one pass over the headers: whether there's a game folder, and what goes into the game folder
bool scan(const std::vector<std::string>& parts, bool& has_game, uint64_t& bytes, uint32_t& files, std::string& err) {
    Reader r;
    if (!r.open(parts, err)) return false;
    std::vector<std::pair<std::string, uint64_t>> all;
    std::string path;
    archive_entry* e;
    int k;
    while ((k = r.next(path, e, err)) > 0) {
        if (archive_entry_filetype(e) == AE_IFREG) all.emplace_back(path, (uint64_t)archive_entry_size(e));
        archive_read_data_skip(r.a);
    }
    if (k < 0) return false;
    has_game = false;
    for (auto& [p, n] : all) if (starts_with(p, "game/")) { has_game = true; break; }
    bytes = 0; files = 0;
    for (auto& [p, n] : all) if (!target(p, has_game).empty()) { bytes += n; files++; }
    return true;
}

} // namespace

bool gog_rar_present(const std::string& setup_exe) { return !rar_parts(setup_exe).empty(); }

bool gog_rar_info(const std::string& setup_exe, uint64_t& bytes, uint32_t& files, std::string& err) {
    auto parts = rar_parts(setup_exe);
    bool has_game;
    return !parts.empty() && scan(parts, has_game, bytes, files, err);
}

bool gog_rar_extract(const std::string& setup_exe, const std::string& out_dir, std::string& err, uint64_t done, uint64_t total,
                     const std::function<bool(uint64_t, uint64_t, const std::string&)>& progress) {
    auto parts = rar_parts(setup_exe);
    bool has_game;
    uint64_t bytes;
    uint32_t files;
    if (!scan(parts, has_game, bytes, files, err)) return false;
    Reader r;
    if (!r.open(parts, err)) return false;
    std::vector<char> buf(1 << 20);
    std::string path;
    archive_entry* e;
    int k;
    while ((k = r.next(path, e, err)) > 0) {
        std::string rel = target(path, has_game);
        int type = archive_entry_filetype(e);
        if (rel.empty() || (type != AE_IFREG && type != AE_IFDIR)) { archive_read_data_skip(r.a); continue; }
        std::string full = out_dir + "/" + rel;
        if (type == AE_IFDIR) {
            if (!make_dirs(full)) { err = "Can't create the folder " + rel + ": " + strerror(errno); return false; }
            continue;
        }
        if (!make_dirs(full.substr(0, full.find_last_of('/')))) { err = "Can't create the folder for " + rel + ": " + strerror(errno); return false; }
        FILE* fo = fopen(full.c_str(), "wb");
        if (!fo) { err = "Can't write " + rel + ": " + strerror(errno); return false; }
        for (;;) {
            la_ssize_t n = archive_read_data(r.a, buf.data(), buf.size());
            if (n == 0) break;
            if (n < 0) {   // includes a checksum mismatch
                fclose(fo);
                err = "Can't unpack " + rel + " (the .bin may be damaged): " + (archive_error_string(r.a) ? archive_error_string(r.a) : "");
                return false;
            }
            if (fwrite(buf.data(), 1, (size_t)n, fo) != (size_t)n) { fclose(fo); err = "Can't write " + rel + ": " + strerror(errno); return false; }
            done += (uint64_t)n;
            if (progress && !progress(done, total, rel)) { fclose(fo); err = "Cancelled."; return false; }
        }
        fclose(fo);
    }
    return k == 0;
}

} // namespace kiln
