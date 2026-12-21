// PocketKiln PS2 runtime - functions the player does itself, named in a game's config ("ps2": {"hle": {ADDR: name}}).
//
// CRI Sofdec movies played natively: when the game starts a movie (mwPlyStartFname / mwPlyStartAfs) the file is read
// from the disc and decoded here (pl_mpeg: Sofdec's .SFD is an MPEG program stream with MPEG-1 video), its frames shown
// in place of the GS's picture at their own times. The game's calls about that movie are answered here (playing, then
// ended; its time; no frame for it to draw), so its movie loop has nothing to wait for. Stop and destroy still run
// CRI's own code for the handle (it was created by CRI's code and never started). Sound isn't played yet.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#define PL_MPEG_IMPLEMENTATION
#define PLM_NO_STDIO
#include "pl_mpeg.h"

namespace ps2 {
namespace {

std::mutex g_m;
std::map<uint32_t, std::string> g_partitions;   // CRI ADXF partitions as loaded: id -> the file

struct Movie {
    bool active = false, ended = false, paused = true, in_end = false, v_end = false;
    uint32_t handle = 0;
    uint32_t lba = 0;
    uint64_t size = 0, pos = 0;
    plm_buffer_t* db = nullptr;   // the program stream as read
    plm_demux_t* dm = nullptr;
    plm_buffer_t* vb = nullptr;   // its video packets
    plm_video_t* vd = nullptr;
    plm_frame_t* pend = nullptr;  // decoded, waiting for its time
    double t0 = -1, clock = 0;
    uint64_t last_us = 0;
    int shown = 0;
    std::vector<uint32_t> px;     // the frame on screen (RGBA)
    int w = 0, h = 0;
} g_mv;

uint64_t now_us() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string ee_str(uint32_t a) {
    a &= 0x1FFFFFFF;
    if (a == 0 || a >= 0x2000000) return "";
    const char* s = (const char*)ram(a);
    return std::string(s, strnlen(s, 256));
}

// a file on the disc by the name the game gave ("cdrom0:\MOVIE\X.SFD;1", "\MOVIE\X.SFD", "MOVIE/X.SFD", ...)
bool disc_find(const std::string& name, uint32_t& lba, uint32_t& size) {
    if (!g_disc) return false;
    std::string n = name;
    if (auto c = n.find(':'); c != std::string::npos) n = n.substr(c + 1);
    if (auto s = n.find(';'); s != std::string::npos) n = n.substr(0, s);
    for (auto& ch : n) { if (ch == '/') ch = '\\'; ch = (char)std::toupper((unsigned char)ch); }
    while (!n.empty() && n[0] == '\\') n.erase(0, 1);
    for (const std::string& t : {"\\" + n + ";1", "\\" + n, n})
        if (g_disc->find(t, lba, size)) return true;
    return false;
}

void close_movie() {
    Movie& m = g_mv;
    if (m.vd) plm_video_destroy(m.vd);
    if (m.dm) plm_demux_destroy(m.dm);   // (its buffer too)
    else if (m.db) plm_buffer_destroy(m.db);
    m = Movie{};
}

bool feed(Movie& m) {
    if (m.pos >= m.size) {
        if (!m.in_end) { plm_buffer_signal_end(m.db); m.in_end = true; }
        return false;
    }
    uint64_t n = std::min<uint64_t>(64 * 1024, m.size - m.pos);
    uint32_t s0 = (uint32_t)(m.pos / 2048), s1 = (uint32_t)((m.pos + n + 2047) / 2048);
    std::vector<uint8_t> d((size_t)(s1 - s0) * 2048);
    if (!g_disc->read(m.lba + s0, s1 - s0, d.data())) { m.pos = m.size; return feed(m); }
    plm_buffer_write(m.db, d.data() + (m.pos - (uint64_t)s0 * 2048), (size_t)n);
    m.pos += n;
    return true;
}

// the next picture, or null at the end
plm_frame_t* next_frame(Movie& m) {
    for (;;) {
        if (plm_frame_t* f = plm_video_decode(m.vd)) return f;
        if (m.v_end) return nullptr;
        if (plm_packet_t* p = plm_demux_decode(m.dm)) {
            if (p->type == PLM_DEMUX_PACKET_VIDEO_1) plm_buffer_write(m.vb, p->data, p->length);
            continue;
        }
        if (!feed(m) && m.in_end) { plm_buffer_signal_end(m.vb); m.v_end = true; }
    }
}

bool start(uint32_t handle, uint32_t lba, uint64_t size, const std::string& what) {
    close_movie();
    Movie& m = g_mv;
    m.handle = handle;
    m.lba = lba;
    m.size = size;
    m.db = plm_buffer_create_with_capacity(256 * 1024);
    m.dm = plm_demux_create(m.db, 1);
    m.vb = plm_buffer_create_with_capacity(512 * 1024);
    m.vd = plm_video_create_with_buffer(m.vb, 1);
    m.pend = next_frame(m);
    if (!m.pend) { log("movie %s: no pictures; CRI's player plays it", what.c_str()); close_movie(); return false; }
    m.active = true;
    m.t0 = m.pend->time;
    m.last_us = now_us();
    log("movie %s: played natively (%dx%d)", what.c_str(), plm_video_get_width(m.vd), plm_video_get_height(m.vd));
    return true;
}

uint32_t A(Ee* c, int i) { return c->r[4 + i].w[0]; }
void done(Ee* c, uint32_t v0) {
    c->r[2].d[0] = (uint64_t)(int64_t)(int32_t)v0;
    c->ret = c->r[31].w[0];
}
void ee_put32(uint32_t a, uint32_t v) { a &= 0x1FFFFFFF; if (a && a + 4 <= 0x2000000) std::memcpy(ram(a), &v, 4); }

} // namespace

// the movie's picture instead of the GS's, while one plays: true if it gave one
bool movie_present() {
    std::lock_guard<std::mutex> lk(g_m);
    Movie& m = g_mv;
    if (!m.active) return false;
    uint64_t t = now_us();
    double dt = (double)(t - m.last_us) / 1e6;
    m.last_us = t;
    if (!m.paused && !m.ended) m.clock += std::min(dt, 0.25);
    while (m.pend && m.pend->time - m.t0 <= m.clock) {
        m.w = (int)m.pend->width;
        m.h = (int)m.pend->height;
        m.px.resize((size_t)m.w * m.h);
        plm_frame_to_rgba(m.pend, (uint8_t*)m.px.data(), m.w * 4);
        for (auto& p : m.px) p |= 0xFF000000u;
        m.shown++;
        m.pend = next_frame(m);
    }
    if (!m.pend && !m.ended) { m.ended = true; log("movie: ended after %d pictures", m.shown); }
    if (m.px.empty()) return false;
    gs_show_image(m.px.data(), m.w, m.h);
    return true;
}

bool hle_call(Ee* c, const char* name) {
    std::string n = name;
    std::lock_guard<std::mutex> lk(g_m);
    Movie& m = g_mv;
    bool ours = m.active && A(c, 0) == m.handle;
    if (n == "adxf_LoadPartition") {   // (id, -, -, file name): noted, then CRI's code loads it
        g_partitions[A(c, 0)] = ee_str(A(c, 3));
        return false;
    }
    if (n == "mwPlyStartFname") {   // (handle, file name)
        std::string f = ee_str(A(c, 1));
        uint32_t lba, size;
        if (!disc_find(f, lba, size)) { log("movie %s: not found on the disc; CRI's player plays it", f.c_str()); return false; }
        if (!start(A(c, 0), lba, size, f)) return false;
        done(c, 0);
        return true;
    }
    if (n == "mwPlyStartAfs") {   // (handle, partition, file number): an AFS archive's entry
        auto it = g_partitions.find(A(c, 1));
        uint32_t lba, size;
        if (it == g_partitions.end() || !disc_find(it->second, lba, size)) {
            log("movie: partition %u not known; CRI's player plays it", A(c, 1));
            return false;
        }
        uint8_t h[2048];
        uint32_t fid = A(c, 2), cnt = 0;
        if (!g_disc->read(lba, 1, h) || std::memcmp(h, "AFS", 3) != 0) return false;
        std::memcpy(&cnt, h + 4, 4);
        if (fid >= cnt || 8 + 8 * (fid + 1) > sizeof h) return false;
        uint32_t off, len;
        std::memcpy(&off, h + 8 + 8 * fid, 4);
        std::memcpy(&len, h + 12 + 8 * fid, 4);
        if (off % 2048 || (uint64_t)off + len > size) return false;
        if (!start(A(c, 0), lba + off / 2048, len, it->second + " #" + std::to_string(fid))) return false;
        done(c, 0);
        return true;
    }
    if (!ours) return false;
    if (n == "mwPlyGetStat") { done(c, m.ended ? 3u : 2); return true; }   // playing / ended
    if (n == "mwPlyGetTime") {   // (handle, count*, scale*)
        ee_put32(A(c, 1), (uint32_t)(m.clock * 1000));
        ee_put32(A(c, 2), 1000);
        done(c, 0);
        return true;
    }
    if (n == "mwPlyPause") { m.paused = A(c, 1) != 0; m.last_us = now_us(); done(c, 0); return true; }
    if (n == "mwPlyGetCurFrm") {   // (handle, frame info*): none - the picture is shown here
        uint32_t f = A(c, 1) & 0x1FFFFFFF;
        if (f && f + 0x90 <= 0x2000000) std::memset(ram(f), 0, 0x90);
        done(c, 0);
        return true;
    }
    if (n == "mwPlyGetFrmNo") { done(c, (uint32_t)m.shown); return true; }
    if (n == "mwPlyRelCurFrm" || n == "mwPlySetOutVol") { done(c, 0); return true; }
    if (n == "mwPlyStop" || n == "mwPlyDestroy") {   // the native movie ends; CRI's code still sees to its handle
        log("movie: stopped after %d pictures", m.shown);
        close_movie();
        return false;
    }
    return false;
}

} // namespace ps2
