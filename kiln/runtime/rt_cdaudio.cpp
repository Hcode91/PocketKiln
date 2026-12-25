// PocketKiln runtime - CD audio through MCI ("cdaudio" devices): games of the 1990s played their music from the CD's
// audio tracks. The tracks are read from the disc image the game was added from, listed in cdda.toc in the game folder:
//     image disc.img
//     disc <where on the disc the image starts, in sectors>
//     track <number> <audio|data> <first sector in the image> <sectors>
// (the data track isn't in the image: its first sector is below 0. Without a "disc" line, the disc starts at the image)
// (raw 2352-byte sectors: 44.1 kHz 16-bit stereo for audio). Playing mixes the PCM into the sound output; MCI_NOTIFY is
// answered with MM_MCINOTIFY when a play reaches its end.
// SPDX-License-Identifier: MIT
#include "rt_host.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unistd.h>
#include <vector>

namespace krt {

namespace {

struct Track { int n = 0; bool audio = false; int32_t start = 0; uint32_t len = 0; };
std::vector<Track> g_tracks;
int g_fd = -1;
uint32_t g_base = 0;                 // the disc's sectors before the image
uint32_t g_dev = 0;                  // the open device's id (0: none)
uint32_t g_format = 0;               // MCI time format: 0 ms, 2 MSF, 10 TMSF
std::mutex g_mu;
uint32_t g_pos = 0, g_end = 0;       // playing: sectors from the image's start, and the end
bool g_playing = false;
uint32_t g_notify_hwnd = 0;          // MCI_NOTIFY's window for the current play
std::atomic<bool> g_finished{false};
float g_volume = 1.0f;

bool load_toc() {
    if (!g_tracks.empty()) return true;
    std::ifstream f(g_proc.game_dir + "/cdda.toc");
    if (!f) return false;
    std::string line, image;
    while (std::getline(f, line)) {
        std::istringstream ss(line);
        std::string k;
        ss >> k;
        if (k == "image") ss >> image;
        else if (k == "disc") ss >> g_base;
        else if (k == "track") {
            Track t;
            std::string kind;
            ss >> t.n >> kind >> t.start >> t.len;
            t.audio = kind == "audio";
            g_tracks.push_back(t);
        }
    }
    if (image.empty() || g_tracks.empty()) return false;
    g_fd = ::open((g_proc.game_dir + "/" + image).c_str(), O_RDONLY);
    if (g_fd < 0) { log("cdaudio: can't open %s", image.c_str()); g_tracks.clear(); return false; }
    log("cdaudio: %zu tracks from %s", g_tracks.size(), image.c_str());
    return true;
}
const Track* track(int n) {
    for (auto& t : g_tracks) if (t.n == n) return &t;
    return nullptr;
}

// positions <-> the image's sectors (75 a second), in the current time format
uint32_t to_sectors(uint32_t v) {
    auto in_image = [](uint32_t s) { return s > g_base ? s - g_base : 0; };
    if (g_format == 10) {   // TMSF: track, minutes, seconds, frames from the track's start
        const Track* t = track((int)(v & 0xFF));
        uint32_t off = ((v >> 8) & 0xFF) * 60 * 75 + ((v >> 16) & 0xFF) * 75 + ((v >> 24) & 0xFF);
        return (uint32_t)std::max<int64_t>(0, (int64_t)(t ? t->start : 0) + off);
    }
    if (g_format == 2) return in_image((v & 0xFF) * 60 * 75 + ((v >> 8) & 0xFF) * 75 + ((v >> 16) & 0xFF));   // MSF, from the disc start
    return in_image((uint32_t)((uint64_t)v * 75 / 1000));   // milliseconds
}
uint32_t msf(uint32_t s) { return (s / 4500) | ((s / 75 % 60) << 8) | ((s % 75) << 16); }
uint32_t from_sectors(int32_t s, bool is_length) {
    if (g_format == 10) {
        if (is_length) return msf(s);   // lengths are MSF in TMSF mode
        const Track* cur = nullptr;
        for (auto& t : g_tracks) if (s >= t.start) cur = &t;
        uint32_t off = (uint32_t)(cur ? s - cur->start : s);
        return (uint32_t)(cur ? cur->n : 1) | (msf(off) << 8);
    }
    if (!is_length) s += (int32_t)g_base;
    if (g_format == 2) return msf(s);
    return (uint32_t)((uint64_t)s * 1000 / 75);
}

void mix(float* lr, int frames) {   // 44.1 kHz stereo, as CD audio is
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_playing || g_fd < 0) return;
    static std::vector<int16_t> buf;
    uint64_t at = (uint64_t)g_pos * 2352;
    static uint32_t sub = 0;   // frames already played of the current sector
    int need = frames;
    buf.resize((size_t)frames * 2 + 588 * 2);
    // read whole sectors from the current one
    uint32_t sectors = (uint32_t)((sub + frames + 587) / 588);
    if (g_pos + sectors > g_end) sectors = g_end > g_pos ? g_end - g_pos : 0;
    ssize_t got = sectors ? ::pread(g_fd, buf.data(), (size_t)sectors * 2352, (off_t)at) : 0;
    int avail = got > 0 ? (int)(got / 4) - (int)sub : 0;
    int n = std::min(need, std::max(avail, 0));
    for (int k = 0; k < n; ++k) {
        lr[2 * k] += buf[(sub + k) * 2] / 32768.0f * g_volume;
        lr[2 * k + 1] += buf[(sub + k) * 2 + 1] / 32768.0f * g_volume;
    }
    uint32_t done = sub + (uint32_t)n;
    g_pos += done / 588;
    sub = done % 588;
    if (g_pos >= g_end || n < need) {
        g_playing = false;
        sub = 0;
        g_finished = true;
    }
}

}  // namespace

// MCI_OPEN of a cdaudio device: its id, or 0 if this isn't one (or there are no CD tracks)
uint32_t cdaudio_open(uint32_t flags, uint32_t p, uint32_t id) {
    if (!(flags & 0x2000) || !p) return 0;   // MCI_OPEN_TYPE
    bool cd;
    if (flags & 0x1000) cd = (rd32(p + 8) & 0xFFFF) == 0x204;   // MCI_OPEN_TYPE_ID: MCI_DEVTYPE_CD_AUDIO
    else {
        std::string t = gstr(rd32(p + 8));
        for (auto& ch : t) ch = (char)tolower((unsigned char)ch);
        cd = t == "cdaudio";
    }
    if (!cd || !load_toc()) return 0;
    static bool added = false;
    if (!added) { added = true; audio_add_source(mix); }
    g_dev = id;
    g_format = 0;
    log("cdaudio: opened as device %u", id);
    return id;
}
bool cdaudio_is(uint32_t dev) { return dev && dev == g_dev; }

// a command to the cdaudio device: returns the MCI error (0)
uint32_t cdaudio_command(uint32_t m, uint32_t flags, uint32_t p) {
    std::lock_guard<std::mutex> lk(g_mu);
    uint32_t cb = (flags & 1) && p ? rd32(p) : 0;   // MCI_NOTIFY's window
    switch (m) {
    case 0x080D:   // MCI_SET: MCI_SET_PARMS { callback, time format, audio }
        if ((flags & 0x400) && p) g_format = rd32(p + 4);
        break;
    case 0x0806: {   // MCI_PLAY: MCI_PLAY_PARMS { callback, from, to }
        uint32_t from = (flags & 4) && p ? to_sectors(rd32(p + 4)) : g_pos;
        uint32_t to = 0;
        if ((flags & 8) && p) to = to_sectors(rd32(p + 8));
        else {   // to the end of the disc's audio
            for (auto& t : g_tracks) if (t.audio) to = std::max(to, (uint32_t)t.start + t.len);
        }
        // TMSF "to" a track's start means up to (not into) that track
        g_pos = from;
        g_end = to;
        g_playing = to > from;
        g_notify_hwnd = cb;
        g_finished = false;
        log("cdaudio: play sectors %u-%u", from, to);
        return 0;
    }
    case 0x0808: case 0x0809:   // MCI_STOP, MCI_PAUSE
        g_playing = false;
        break;
    case 0x0855:   // MCI_RESUME
        if (g_pos < g_end) g_playing = true;
        break;
    case 0x0807:   // MCI_SEEK: MCI_SEEK_PARMS { callback, to }
        g_playing = false;
        if (flags & 0x100) g_pos = g_tracks.empty() ? 0 : (uint32_t)std::max(0, g_tracks.front().start);   // MCI_SEEK_TO_START
        else if ((flags & 8) && p) g_pos = to_sectors(rd32(p + 4));
        break;
    case 0x0804:   // MCI_CLOSE
        g_playing = false;
        g_dev = 0;
        break;
    case 0x0814: {   // MCI_STATUS: MCI_STATUS_PARMS { callback, return, item, track }
        if (!p) break;
        uint32_t item = rd32(p + 8), v = 0;
        const Track* t = (flags & 0x10) ? track((int)rd32(p + 12)) : nullptr;   // MCI_TRACK
        switch (item) {
        case 1:   // MCI_STATUS_LENGTH: a track's, or the disc's
            if (t) v = from_sectors(t->len, true);
            else { int64_t end = 0; for (auto& k : g_tracks) end = std::max(end, (int64_t)k.start + k.len); v = from_sectors((int32_t)(end + g_base), true); }
            break;
        case 2: v = t ? from_sectors(t->start, false) : from_sectors((int32_t)g_pos, false); break;   // MCI_STATUS_POSITION
        case 3: v = (uint32_t)g_tracks.size(); break;   // MCI_STATUS_NUMBER_OF_TRACKS
        case 4: v = g_playing ? 526 : 525; break;       // MCI_STATUS_MODE: playing / stopped
        case 5: case 7: v = 1; break;                   // MEDIA_PRESENT, READY
        case 6: v = g_format; break;                    // TIME_FORMAT
        case 8: {                                       // MCI_STATUS_CURRENT_TRACK
            for (auto& k : g_tracks) if ((int32_t)g_pos >= k.start) v = (uint32_t)k.n;
            break;
        }
        case 0x4001: v = t && t->audio ? 0x440 : 0x441; break;   // MCI_CDA_STATUS_TYPE_TRACK: audio / other
        default: break;
        }
        wr32(p + 4, v);
        break;
    }
    default:
        break;
    }
    if (cb && m != 0x0804) gui_post_message(cb, 0x03B9, 1, g_dev);   // MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL
    return 0;
}

// on the game's thread (the GUI's frame tick): a play that reached its end tells its window
void cdaudio_poll() {
    if (!g_finished.exchange(false)) return;
    uint32_t h = g_notify_hwnd;
    g_notify_hwnd = 0;
    if (h) gui_post_message(h, 0x03B9, 1, g_dev);
}

}  // namespace krt
