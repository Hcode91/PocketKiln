// PocketKiln - PC-98 floppy disk images and their FAT file systems.
// SPDX-License-Identifier: MIT
#include "kiln/pc98disk.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <map>
#include <tuple>

namespace kiln {

namespace {
uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
}

bool pc98_disk_flatten(const std::vector<uint8_t>& img, std::vector<uint8_t>& raw, std::string& err) {
    raw.clear();
    const size_t n = img.size();
    // Virtual98 .fdd: "VFD1.00", a table of 160 tracks x 26 sectors (12 bytes each: C, H, R, N, fill byte, ...,
    // file offset, or 0xFFFFFFFF for a sector of fill bytes only) from 0xDC
    if (n > 0xDC && memcmp(img.data(), "VFD1.", 5) == 0) {
        std::map<std::tuple<int, int, int>, std::vector<uint8_t>> secs;
        for (int i = 0; i < 160 * 26; ++i) {
            size_t e = 0xDC + 12 * (size_t)i;
            if (e + 12 > n) break;
            const uint8_t* t = &img[e];
            if (t[0] == 0xFF) continue;
            size_t size = (size_t)128 << (t[3] & 7);
            uint32_t off = u32(t + 8);
            std::vector<uint8_t> s(size, t[4]);
            if (off != 0xFFFFFFFFu) {
                if (off + size > n) { err = "the .fdd image is cut short"; return false; }
                memcpy(s.data(), &img[off], size);
            }
            secs[{t[0], t[1], t[2]}] = std::move(s);
        }
        for (auto& kv : secs) raw.insert(raw.end(), kv.second.begin(), kv.second.end());
        return !raw.empty() || (err = "the .fdd image has no sectors", false);
    }
    // D88: a 0x2B0-byte header (name, write protect, media type, size, 164 track offsets), then per sector a
    // 16-byte header (C, H, R, N, sectors in the track, density, deleted, status, 5 reserved, data size) and its data
    if (n > 0x2B0 && u32(&img[0x1C]) == n) {
        std::map<std::tuple<int, int, int>, std::vector<uint8_t>> secs;
        for (int t = 0; t < 164; ++t) {
            uint32_t off = u32(&img[0x20 + 4 * t]);
            if (!off) continue;
            uint32_t p = off;
            int count = -1;
            for (int s = 0; p + 16 <= n && (count < 0 || s < count); ++s) {
                const uint8_t* h = &img[p];
                if (count < 0) count = u16(h + 4);
                uint16_t size = u16(h + 14);
                if (p + 16 + size > n) { err = "the .d88 image is cut short"; return false; }
                secs[{h[0], h[1], h[2]}] = std::vector<uint8_t>(&img[p + 16], &img[p + 16 + size]);
                p += 16 + size;
            }
        }
        for (auto& kv : secs) raw.insert(raw.end(), kv.second.begin(), kv.second.end());
        return !raw.empty() || (err = "the .d88 image has no sectors", false);
    }
    // Anex86 .fdi: a 4096-byte header (header size at 8, data size at 0x10) before the sectors
    if (n > 0x1000 && u32(&img[0]) == 0 && u32(&img[8]) == 0x1000 && u32(&img[8]) + u32(&img[0x10]) == n) {
        raw.assign(img.begin() + 0x1000, img.end());
        return true;
    }
    // a raw image (.hdm and the like): 1.2 MB (1,024-byte sectors) or 1.44 MB / 720 KB
    if (n == 1261568 || n == 1474560 || n == 737280 || n == 655360) { raw = img; return true; }
    err = "not a disk image PocketKiln knows (.fdd, .d88, .fdi, .hdm)";
    return false;
}

bool fat_read_files(const std::vector<uint8_t>& raw, std::vector<DiskFile>& files, std::string& err) {
    if (raw.size() < 64) { err = "the disk is empty"; return false; }
    const uint8_t* b = raw.data();
    uint32_t bps = u16(b + 11), spc = b[13], res = u16(b + 14), nf = b[16], root = u16(b + 17), fatsz = u16(b + 22);
    uint32_t total = u16(b + 19) ? u16(b + 19) : u32(b + 32);
    if (!(bps == 256 || bps == 512 || bps == 1024 || bps == 2048) || !spc || !nf || !root || !fatsz) {
        err = "the disk has no FAT file system (a game disk the game reads itself?)";
        return false;
    }
    const size_t fat_at = (size_t)res * bps, root_at = (size_t)(res + nf * fatsz) * bps;
    const size_t data_at = root_at + (((size_t)root * 32 + bps - 1) / bps) * bps;
    const size_t cluster = (size_t)bps * spc;
    if (data_at > raw.size()) { err = "the disk's FAT is damaged"; return false; }
    const uint32_t clusters = total > (data_at / bps) ? (uint32_t)((total - data_at / bps) / spc) : 0;
    const bool fat16 = clusters >= 4085;
    auto next = [&](uint32_t c) -> uint32_t {
        if (fat16) { size_t o = fat_at + 2 * (size_t)c; return o + 2 <= raw.size() ? u16(&raw[o]) : 0xFFFF; }
        size_t o = fat_at + c * 3 / 2;
        if (o + 2 > raw.size()) return 0xFFF;
        uint16_t v = u16(&raw[o]);
        return (c & 1) ? v >> 4 : v & 0xFFF;
    };
    const uint32_t end = fat16 ? 0xFFF8 : 0xFF8;
    auto chain = [&](uint32_t c, size_t limit, std::vector<uint8_t>& out) {
        int guard = 0;
        while (c >= 2 && c < end && out.size() < limit && ++guard < 70000) {
            size_t o = data_at + (size_t)(c - 2) * cluster;
            if (o + cluster > raw.size()) break;
            out.insert(out.end(), raw.begin() + (long)o, raw.begin() + (long)(o + cluster));
            c = next(c);
        }
    };
    std::function<void(const uint8_t*, size_t, const std::string&, int)> dir = [&](const uint8_t* d, size_t entries, const std::string& prefix, int depth) {
        for (size_t i = 0; i < entries; ++i) {
            const uint8_t* e = d + 32 * i;
            if (e[0] == 0) break;
            if (e[0] == 0xE5 || e[0] == '.' || (e[11] & 0x08) || e[11] == 0x0F) continue;   // deleted, ./.., label, LFN
            std::string base((const char*)e, 8), ext((const char*)e + 8, 3);
            while (!base.empty() && base.back() == ' ') base.pop_back();
            while (!ext.empty() && ext.back() == ' ') ext.pop_back();
            if (!base.empty() && (uint8_t)base[0] == 0x05) base[0] = (char)0xE5;
            std::string name = prefix + base + (ext.empty() ? "" : "." + ext);
            uint32_t c = u16(e + 26), size = u32(e + 28);
            if (e[11] & 0x10) {
                if (depth > 16) continue;
                std::vector<uint8_t> sub;
                chain(c, 1 << 20, sub);
                dir(sub.data(), sub.size() / 32, name + "/", depth + 1);
            } else {
                DiskFile f;
                f.path = name;
                chain(c, size, f.data);
                if (f.data.size() < size) { err = name + ": its clusters are cut short"; continue; }
                f.data.resize(size);
                files.push_back(std::move(f));
            }
        }
    };
    if (root_at + (size_t)root * 32 > raw.size()) { err = "the disk's root folder is damaged"; return false; }
    dir(&raw[root_at], root, "", 0);
    return true;
}

} // namespace kiln
