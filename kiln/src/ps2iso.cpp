// PocketKiln - files from a PS2 disc image (ISO 9660, 2048-byte sectors): what the recompiler needs before the game
// runs (SYSTEM.CNF, the executable it boots, the code overlays). The runtime reads the disc on its own.
// SPDX-License-Identifier: MIT
#include "kiln/recomp_ee.h"

#include <cctype>
#include <cstring>
#include <fstream>

namespace kiln {

namespace {
bool sectors(std::ifstream& f, uint32_t lba, uint32_t bytes, std::vector<uint8_t>& out) {
    out.assign(bytes, 0);
    f.clear();
    f.seekg((std::streamoff)lba * 2048);
    f.read((char*)out.data(), (std::streamsize)bytes);
    return (size_t)f.gcount() == bytes;
}
uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
std::string upper(std::string s) { for (auto& c : s) c = (char)std::toupper((unsigned char)c); return s; }
} // namespace

bool ps2_iso_file(const std::string& iso, const std::string& path, std::vector<uint8_t>& out, std::string& err) {
    std::ifstream f(iso, std::ios::binary);
    std::vector<uint8_t> pvd;
    if (!f || !sectors(f, 16, 2048, pvd) || std::memcmp(&pvd[1], "CD001", 5) != 0) { err = "not a disc image (ISO 9660)"; return false; }
    uint32_t lba = le32(&pvd[156 + 2]), size = le32(&pvd[156 + 10]);
    // "cdrom0:\DIR\FILE.EXT;1" -> parts
    std::string p = path;
    if (auto c = p.find(':'); c != std::string::npos && c < 8) p = p.substr(c + 1);
    if (auto s = p.find(';'); s != std::string::npos) p = p.substr(0, s);
    std::vector<std::string> parts;
    std::string cur;
    for (char ch : p) {
        if (ch == '\\' || ch == '/') { if (!cur.empty()) parts.push_back(upper(cur)); cur.clear(); }
        else cur += ch;
    }
    if (!cur.empty()) parts.push_back(upper(cur));
    for (size_t i = 0; i < parts.size(); ++i) {
        std::vector<uint8_t> d;
        if (!sectors(f, lba, (size + 2047) / 2048 * 2048, d)) { err = "the disc image is cut short"; return false; }
        bool found = false;
        for (size_t o = 0; o < d.size();) {
            uint8_t len = d[o];
            if (!len) { o = (o / 2048 + 1) * 2048; continue; }
            std::string name((const char*)&d[o + 33], d[o + 32]);
            if (auto s = name.find(';'); s != std::string::npos) name = name.substr(0, s);
            if (upper(name) == parts[i]) {
                lba = le32(&d[o + 2]);
                size = le32(&d[o + 10]);
                found = true;
                break;
            }
            o += len;
        }
        if (!found) { err = path + " isn't on the disc"; return false; }
    }
    if (!sectors(f, lba, size, out)) { err = "the disc image is cut short"; return false; }
    return true;
}

std::string ps2_iso_boot(const std::string& iso, std::string& err) {
    std::vector<uint8_t> cnf;
    if (!ps2_iso_file(iso, "SYSTEM.CNF", cnf, err)) return "";
    std::string t(cnf.begin(), cnf.end());
    auto b = t.find("BOOT2");
    if (b == std::string::npos) { err = "SYSTEM.CNF has no BOOT2 (not a PS2 game?)"; return ""; }
    auto e = t.find_first_of("\r\n", b);
    std::string line = t.substr(b, e == std::string::npos ? std::string::npos : e - b);
    auto eq = line.find('=');
    std::string v = eq == std::string::npos ? "" : line.substr(eq + 1);
    while (!v.empty() && (v[0] == ' ' || v[0] == '\t')) v.erase(0, 1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    return v;   // "cdrom0:\SLES_544.89;1"
}

} // namespace kiln
