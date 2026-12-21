// PocketKiln PS2 runtime - the game's disc: an ISO image (ISO 9660, 2048-byte sectors), or loose files for tests.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <fstream>
#include <map>
#include <mutex>

namespace ps2 {

Disc* g_disc = nullptr;

namespace {

std::string norm(std::string p) {
    // "cdrom0:\DIR\FILE.EXT;1" / "\DIR\FILE.EXT;1" -> "DIR/FILE.EXT"
    if (auto c = p.find(':'); c != std::string::npos && c < 8) p = p.substr(c + 1);
    std::replace(p.begin(), p.end(), '\\', '/');
    if (auto s = p.find(';'); s != std::string::npos) p = p.substr(0, s);
    while (!p.empty() && p[0] == '/') p.erase(0, 1);
    for (auto& ch : p) ch = (char)std::toupper((unsigned char)ch);
    return p;
}

struct Iso : Disc {
    std::ifstream f;
    std::mutex mu;
    std::map<std::string, std::pair<uint32_t, uint32_t>> files;   // path -> lba, size

    bool read(uint32_t lba, uint32_t count, uint8_t* out) override {
        std::lock_guard<std::mutex> lk(mu);
        f.clear();
        f.seekg((std::streamoff)lba * 2048);
        f.read((char*)out, (std::streamsize)count * 2048);
        return (bool)f;
    }
    bool find(const std::string& path, uint32_t& lba, uint32_t& size) override {
        auto it = files.find(norm(path));
        if (it == files.end()) return false;
        lba = it->second.first;
        size = it->second.second;
        return true;
    }
    void scan(uint32_t lba, uint32_t size, const std::string& prefix, int depth) {
        if (depth > 8) return;
        std::vector<uint8_t> d(((size + 2047) / 2048) * 2048);
        if (d.empty() || !read(lba, (uint32_t)d.size() / 2048, d.data())) return;
        for (size_t o = 0; o < d.size();) {
            uint8_t len = d[o];
            if (!len) { o = (o / 2048 + 1) * 2048; continue; }
            uint32_t elba, esize;
            std::memcpy(&elba, &d[o + 2], 4);
            std::memcpy(&esize, &d[o + 10], 4);
            uint8_t flags = d[o + 25], nlen = d[o + 32];
            std::string name((const char*)&d[o + 33], nlen);
            if (nlen == 1 && (name[0] == 0 || name[0] == 1)) { o += len; continue; }
            if (auto s = name.find(';'); s != std::string::npos) name = name.substr(0, s);
            for (auto& ch : name) ch = (char)std::toupper((unsigned char)ch);
            std::string full = prefix.empty() ? name : prefix + "/" + name;
            if (flags & 2) scan(elba, esize, full, depth + 1);
            else files[full] = {elba, esize};
            o += len;
        }
    }
};

struct Dir : Disc {
    std::map<std::string, std::pair<uint32_t, uint32_t>> files;   // path -> lba, size
    std::map<uint32_t, std::pair<std::string, uint32_t>> by_lba;  // lba -> host path, size
    bool read(uint32_t lba, uint32_t count, uint8_t* out) override {
        std::memset(out, 0, (size_t)count * 2048);
        auto it = by_lba.upper_bound(lba);
        if (it == by_lba.begin()) return false;
        --it;
        uint64_t off = (uint64_t)(lba - it->first) * 2048;
        if (off >= it->second.second) { log("disc: read at %u is outside every file", lba); return false; }
        std::ifstream f(it->second.first, std::ios::binary);
        f.seekg((std::streamoff)off);
        f.read((char*)out, (std::streamsize)count * 2048);
        return true;
    }
    bool find(const std::string& path, uint32_t& lba, uint32_t& size) override {
        auto it = files.find(norm(path));
        if (it == files.end()) { log("disc: %s isn't here", norm(path).c_str()); return false; }
        lba = it->second.first;
        size = it->second.second;
        return true;
    }
};

void walk(Dir* d, const std::string& host, const std::string& rel, uint32_t& lba) {
    DIR* dir = opendir(host.c_str());
    if (!dir) return;
    std::vector<std::string> names;
    while (dirent* e = readdir(dir)) if (e->d_name[0] != '.') names.push_back(e->d_name);
    closedir(dir);
    std::sort(names.begin(), names.end());
    for (auto& n : names) {
        std::string hp = host + "/" + n, r = rel.empty() ? n : rel + "/" + n;
        struct stat st;
        if (stat(hp.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { walk(d, hp, r, lba); continue; }
        uint32_t size = (uint32_t)st.st_size;
        std::string key = norm(r);
        d->files[key] = {lba, size};
        d->by_lba[lba] = {hp, size};
        lba += (size + 2047) / 2048 + 16;
    }
}

} // namespace

Disc* open_iso(const std::string& path) {
    Iso* d = new Iso;
    d->f.open(path, std::ios::binary);
    std::vector<uint8_t> pvd(2048);
    if (!d->f || !d->read(16, 1, pvd.data()) || std::memcmp(&pvd[1], "CD001", 5) != 0) { delete d; return nullptr; }
    uint32_t root_lba, root_size;
    std::memcpy(&root_lba, &pvd[156 + 2], 4);
    std::memcpy(&root_size, &pvd[156 + 10], 4);
    d->scan(root_lba, root_size, "", 0);
    log("disc: %zu files", d->files.size());
    return d;
}

Disc* open_dir(const std::string& dir) {
    Dir* d = new Dir;
    uint32_t lba = 1000;
    walk(d, dir, "", lba);
    log("disc (loose files): %zu files", d->files.size());
    return d;
}

} // namespace ps2
