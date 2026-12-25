// PocketKiln - CD images: CloneCD (.ccd + .img), BIN/CUE (one .bin), and plain .iso
// SPDX-License-Identifier: MIT
#include "kiln/disc.h"
#include "kiln/is5.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <regex>
#include <sstream>
#include <sys/stat.h>
#include <vector>

namespace kiln {

namespace {

struct Track { int n = 0; bool audio = false; int data_off = 16; uint32_t start = 0, len = 0; };

std::string dir_of(const std::string& p) { size_t s = p.find_last_of('/'); return s == std::string::npos ? "." : p.substr(0, s); }
std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
std::string ext_of(const std::string& p) { size_t d = p.find_last_of('.'); return d == std::string::npos ? "" : lower(p.substr(d + 1)); }
std::string stem_of(const std::string& p) { size_t s = p.find_last_of('/'), d = p.find_last_of('.'); s = s == std::string::npos ? 0 : s + 1; return p.substr(s, d == std::string::npos || d < s ? std::string::npos : d - s); }
bool exists(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0; }
uint64_t size_of(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 ? (uint64_t)st.st_size : 0; }
// a file beside [near] with this name, matched without regard to case
std::string beside(const std::string& near, const std::string& name) {
    std::string d = dir_of(near), want = lower(name);
    std::string direct = d + "/" + name;
    if (exists(direct)) return direct;
    std::string found;
    if (auto* dp = opendir(d.c_str())) {
        while (auto* e = readdir(dp)) if (lower(e->d_name) == want) { found = d + "/" + e->d_name; break; }
        closedir(dp);
    }
    return found;
}
std::string slurp(const std::string& p) { std::ifstream f(p, std::ios::binary); std::stringstream ss; ss << f.rdbuf(); return ss.str(); }

bool mkdirs(const std::string& p) {
    for (size_t k = 1; k <= p.size(); ++k)
        if (k == p.size() || p[k] == '/') { std::string s = p.substr(0, k); if (!s.empty()) ::mkdir(s.c_str(), 0755); }
    return exists(p);
}

}  // namespace

std::string disc_extract(const std::string& path, const std::string& out_dir, const std::function<void(uint64_t, uint64_t)>& progress) {
    std::string ext = ext_of(path), image;
    std::vector<Track> tracks;
    int sector = 2352;
    if (ext == "ccd") {
        image = beside(path, stem_of(path) + ".img");
        if (image.empty()) return "the .img file isn't beside the .ccd (" + stem_of(path) + ".img)";
        std::string t = slurp(path);
        t.erase(std::remove(t.begin(), t.end(), '\r'), t.end());
        std::regex tr(R"(\[TRACK (\d+)\]\s*MODE=(\d)\s*((?:INDEX \d+=\d+\s*)+))");
        for (std::sregex_iterator it(t.begin(), t.end(), tr), end; it != end; ++it) {
            Track k;
            k.n = std::stoi((*it)[1]);
            int mode = std::stoi((*it)[2]);
            k.audio = mode == 0;
            k.data_off = mode == 2 ? 24 : 16;
            std::string idx = (*it)[3];
            std::regex ir(R"(INDEX (\d+)=(\d+))");
            uint32_t i0 = 0, i1 = 0;
            bool has0 = false;
            for (std::sregex_iterator jt(idx.begin(), idx.end(), ir), e2; jt != e2; ++jt) {
                int which = std::stoi((*jt)[1]);
                uint32_t v = (uint32_t)std::stoul((*jt)[2]);
                if (which == 0) { i0 = v; has0 = true; } else if (which == 1) i1 = v;
            }
            k.start = i1;
            k.len = has0 ? i0 : i1;   // (temporarily: where this track's area begins, for the previous one's end)
            tracks.push_back(k);
        }
    } else if (ext == "cue") {
        std::string t = slurp(path);
        t.erase(std::remove(t.begin(), t.end(), '\r'), t.end());
        std::istringstream ss(t);
        std::string line;
        int files = 0;
        while (std::getline(ss, line)) {
            std::istringstream ls(line);
            std::string k;
            ls >> k;
            k = lower(k);
            if (k == "file") {
                size_t q1 = line.find('"'), q2 = line.rfind('"');
                std::string name = q1 != std::string::npos && q2 > q1 ? line.substr(q1 + 1, q2 - q1 - 1) : (ls >> name, name);
                if (++files > 1) return "this .cue has a file for each track: PocketKiln takes images in one file (.ccd/.img, or a .cue with one .bin)";
                image = beside(path, name);
                if (image.empty()) return "the .cue's image (" + name + ") isn't beside it";
            } else if (k == "track") {
                Track tk;
                std::string mode;
                ls >> tk.n >> mode;
                mode = lower(mode);
                tk.audio = mode == "audio";
                tk.data_off = mode.rfind("mode2", 0) == 0 ? 24 : 16;
                if (mode == "mode1/2048") { sector = 2048; tk.data_off = 0; }
                tracks.push_back(tk);
            } else if (k == "index" && !tracks.empty()) {
                int which;
                std::string msf;
                ls >> which >> msf;
                int m = 0, s = 0, f = 0;
                std::sscanf(msf.c_str(), "%d:%d:%d", &m, &s, &f);
                uint32_t v = (uint32_t)((m * 60 + s) * 75 + f);
                if (which == 1) tracks.back().start = v;
                if (which == 0) tracks.back().len = v;
                else if (which == 1 && !tracks.back().len) tracks.back().len = v;
            }
        }
    } else if (ext == "iso") {
        image = path;
        sector = 2048;
        Track k;
        k.n = 1;
        k.data_off = 0;
        tracks.push_back(k);
    } else {
        return "pick the CD image's .ccd, .cue or .iso file";
    }
    if (tracks.empty()) return "no tracks found in " + path.substr(path.find_last_of('/') + 1);
    uint64_t total_sectors = size_of(image) / (uint64_t)sector;
    for (size_t k = 0; k < tracks.size(); ++k) {
        uint32_t end = k + 1 < tracks.size() ? tracks[k + 1].len : (uint32_t)total_sectors;   // the next one's area start
        tracks[k].len = end > tracks[k].start ? end - tracks[k].start : 0;
    }
    const Track* data = nullptr;
    for (auto& t : tracks) if (!t.audio) { data = &t; break; }
    if (!data) return "the disc has no data track";
    if (!mkdirs(out_dir)) return "can't make " + out_dir;

    FILE* img = std::fopen(image.c_str(), "rb");
    if (!img) return "can't open " + image;
    auto read_sector = [&](uint32_t lba, uint8_t* out) -> bool {   // 2048 bytes of the data track
        uint64_t at = (uint64_t)(data->start + lba) * sector + (sector == 2048 ? 0 : data->data_off);
        if (fseeko(img, (off_t)at, SEEK_SET) != 0) return false;
        return std::fread(out, 1, 2048, img) == 2048;
    };
    uint8_t pvd[2048];
    if (!read_sector(16, pvd) || pvd[0] != 1 || std::memcmp(pvd + 1, "CD001", 5) != 0) { std::fclose(img); return "the data track isn't an ISO 9660 filesystem"; }
    uint64_t audio_bytes = 0;
    for (auto& t : tracks) if (t.audio) audio_bytes += (uint64_t)t.len * sector;
    uint64_t total = (uint64_t)data->len * 2048 + audio_bytes, done = 0;

    // the files: walk the directories from the root record (in the volume descriptor at 156)
    std::string err;
    std::vector<uint8_t> sec(2048);
    std::function<void(uint32_t, uint32_t, const std::string&, int)> walk = [&](uint32_t lba, uint32_t size, const std::string& rel, int depth) {
        if (depth > 16 || !err.empty()) return;
        std::vector<uint8_t> dir((size + 2047) / 2048 * 2048);
        for (uint32_t k = 0; k * 2048 < size; ++k)
            if (!read_sector(lba + k, dir.data() + k * 2048)) { err = "can't read a directory"; return; }
        for (uint32_t o = 0; o < size;) {
            uint8_t len = dir[o];
            if (!len) { o = (o / 2048 + 1) * 2048; continue; }   // records don't cross sectors
            uint32_t elba, esize;
            std::memcpy(&elba, &dir[o + 2], 4);
            std::memcpy(&esize, &dir[o + 10], 4);
            uint8_t flags = dir[o + 25], nlen = dir[o + 32];
            std::string name((const char*)&dir[o + 33], nlen);
            o += len;
            if (nlen == 1 && (name[0] == 0 || name[0] == 1)) continue;   // . and ..
            size_t semi = name.find(';');
            if (semi != std::string::npos) name = name.substr(0, semi);
            if (!name.empty() && name.back() == '.') name.pop_back();
            std::string r = rel.empty() ? name : rel + "/" + name;
            if (flags & 2) {
                mkdirs(out_dir + "/" + r);
                walk(elba, esize, r, depth + 1);
                continue;
            }
            FILE* f = std::fopen((out_dir + "/" + r).c_str(), "wb");
            if (!f) { err = "can't write " + r; return; }
            for (uint32_t k = 0; k * 2048 < esize; ++k) {
                if (!read_sector(elba + k, sec.data())) { err = "can't read " + r; break; }
                std::fwrite(sec.data(), 1, std::min<uint32_t>(2048, esize - k * 2048), f);
                done += 2048;
                if (progress && (k & 255) == 0) progress(done, total);
            }
            std::fclose(f);
        }
    };
    uint32_t root_lba, root_size;
    std::memcpy(&root_lba, pvd + 156 + 2, 4);
    std::memcpy(&root_size, pvd + 156 + 10, 4);
    walk(root_lba, root_size, "", 0);
    if (!err.empty()) { std::fclose(img); return err; }

    // the audio tracks: the image from the first one on, and their places in it
    uint32_t first_audio = 0;
    bool any_audio = false;
    for (auto& t : tracks) if (t.audio) { if (!any_audio || t.start < first_audio) first_audio = t.start; any_audio = true; }
    if (any_audio && sector == 2352) {
        // from the first audio track's pregap (its area start), so the image's sectors are whole
        uint32_t from = first_audio;
        FILE* out = std::fopen((out_dir + "/cdda.bin").c_str(), "wb");
        if (!out) { std::fclose(img); return "can't write cdda.bin"; }
        fseeko(img, (off_t)((uint64_t)from * 2352), SEEK_SET);
        std::vector<uint8_t> buf(2352 * 256);
        size_t n;
        while ((n = std::fread(buf.data(), 1, buf.size(), img)) > 0) {
            if (std::fwrite(buf.data(), 1, n, out) != n) { std::fclose(out); std::fclose(img); return "not enough space for the music (cdda.bin)"; }
            done += n;
            if (progress) progress(done, total);
        }
        std::fclose(out);
        FILE* toc = std::fopen((out_dir + "/cdda.toc").c_str(), "w");
        if (toc) {
            std::fprintf(toc, "# PocketKiln CD audio: the disc image (2352-byte sectors) and its tracks: number, kind, first sector, sectors\n");
            std::fprintf(toc, "image cdda.bin\ndisc %u\n", from);
            for (auto& t : tracks)
                if (t.audio) std::fprintf(toc, "track %d audio %u %u\n", t.n, t.start - from, t.len);
                else std::fprintf(toc, "track %d data %lld %u\n", t.n, (long long)t.start - from, t.len);
            std::fclose(toc);
        }
    }
    std::fclose(img);
    // a game that is still in its installer on the disc: put where the installer would, over the disc's own files
    // (which stand in for the CD it asks for)
    std::string cab = beside(out_dir + "/x", "data1.cab");
    if (!cab.empty() && is5_is(cab)) {
        err = is5_extract(cab, out_dir, [&](uint64_t d, uint64_t t) { if (progress) progress(d, t); });
        if (!err.empty()) return err;
        std::remove(cab.c_str());   // (this copy of it has done its job: no need for the game twice)
    }
    if (progress) progress(total, total);
    return "";
}

}  // namespace kiln
