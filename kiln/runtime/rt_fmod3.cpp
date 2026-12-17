// PocketKiln runtime - FMOD 3 (fmod.dll, the FSOUND API) done here, for games that use it (The Guild 2).
// The game's own fmod.dll is a packed (UPX) 2005 build whose hand-written MMX mixer is slow recompiled; this keeps its
// interface and plays through PocketKiln's mixer instead. Samples are decoded when loaded (WAV: PCM, IMA ADPCM and
// MP3 inside WAV; Ogg Vorbis; MP3) and streams as they play (Ogg Vorbis, MP3, WAV). 3D channels get a volume from
// their distance (inverse rolloff between the sample's min and max distance) and a pan from the listener's
// orientation. WMA isn't decoded: opening one fails, as FMOD does for a format it can't read.
// SPDX-License-Identifier: MIT
#include "rt_host.h"
#include "kiln/debug_switches.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <sys/stat.h>

#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_STDIO
#include "../../third_party/stb/stb_vorbis.c"
#undef R
#undef L
#undef C
#define MINIMP3_IMPLEMENTATION
#include "../../third_party/minimp3/minimp3.h"

namespace krt {

#define A(n) arg(c, n)

namespace {

constexpr int OUT_RATE = 44100;
std::mutex g_fm;

// ------------------------------------------------------------------ decoding
struct Pcm { std::vector<int16_t> s; int ch = 1, rate = 22050; };

bool read_file(const std::string& name, std::vector<uint8_t>& out) {
    std::string hp = host_path(name);
    struct stat stb;
    if (stat(hp.c_str(), &stb) != 0 || !S_ISREG(stb.st_mode) || stb.st_size > (1 << 30)) return false;   // (a folder: The Guild 2 opens "msx\" with no file name)
    FILE* f = fopen(hp.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? (size_t)n : 0);
    size_t got = n > 0 ? fread(out.data(), 1, (size_t)n, f) : 0;
    fclose(f);
    return got == out.size();
}
uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// IMA ADPCM (WAVE_FORMAT_IMA_ADPCM, 0x11): blocks of a header per channel then nibbles, 8 per channel per 4 bytes
void ima_decode(const uint8_t* d, size_t n, int ch, int block, std::vector<int16_t>& out) {
    static const int steps[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60,
        66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598,
        658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026,
        4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
        22385, 24623, 27086, 29794, 32767};
    static const int idx_adj[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
    if (ch < 1 || ch > 2 || block < 4 * ch) return;
    for (size_t off = 0; off + (size_t)(4 * ch) <= n; off += (size_t)block) {
        const uint8_t* b = d + off;
        size_t len = std::min((size_t)block, n - off);
        int pred[2], idx[2];
        for (int k = 0; k < ch; ++k) {
            pred[k] = (int16_t)le16(b + 4 * k);
            idx[k] = std::clamp((int)b[4 * k + 2], 0, 88);
        }
        size_t start = out.size();
        for (int k = 0; k < ch; ++k) out.push_back((int16_t)pred[k]);
        size_t p = (size_t)(4 * ch);
        // per channel 4 bytes (8 samples) at a time, interleaved by channel
        while (p + (size_t)(4 * ch) <= len) {
            int16_t tmp[2][8];
            for (int k = 0; k < ch; ++k)
                for (int j = 0; j < 8; ++j) {
                    int nib = (b[p + 4 * k + j / 2] >> ((j & 1) * 4)) & 15;
                    int step = steps[idx[k]];
                    int diff = step >> 3;
                    if (nib & 1) diff += step >> 2;
                    if (nib & 2) diff += step >> 1;
                    if (nib & 4) diff += step;
                    if (nib & 8) diff = -diff;
                    pred[k] = std::clamp(pred[k] + diff, -32768, 32767);
                    idx[k] = std::clamp(idx[k] + idx_adj[nib], 0, 88);
                    tmp[k][j] = (int16_t)pred[k];
                }
            for (int j = 0; j < 8; ++j)
                for (int k = 0; k < ch; ++k) out.push_back(tmp[k][j]);
            p += (size_t)(4 * ch);
        }
        (void)start;
    }
}
bool mp3_decode(const uint8_t* d, size_t n, Pcm& out) {
    mp3dec_t dec;
    mp3dec_init(&dec);
    mp3dec_frame_info_t fi;
    short buf[MINIMP3_MAX_SAMPLES_PER_FRAME];
    size_t pos = 0;
    bool any = false;
    while (pos < n) {
        int s = mp3dec_decode_frame(&dec, d + pos, (int)std::min<size_t>(n - pos, 1 << 20), buf, &fi);
        if (!fi.frame_bytes) break;
        pos += (size_t)fi.frame_bytes;
        if (s > 0) {
            if (!any) { out.ch = fi.channels; out.rate = fi.hz; any = true; }
            out.s.insert(out.s.end(), buf, buf + s * fi.channels);
        }
    }
    return any;
}
bool vorbis_decode(const uint8_t* d, size_t n, Pcm& out) {
    int ch = 0, rate = 0;
    short* p = nullptr;
    int frames = stb_vorbis_decode_memory(d, (int)n, &ch, &rate, &p);
    if (frames <= 0 || !p) return false;
    out.ch = ch; out.rate = rate;
    out.s.assign(p, p + (size_t)frames * ch);
    free(p);
    return true;
}
bool wav_decode(const uint8_t* d, size_t n, Pcm& out) {
    if (n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return false;
    int fmt = 0, ch = 1, rate = 22050, bits = 16, block = 0;
    const uint8_t* data = nullptr;
    size_t data_n = 0;
    for (size_t p = 12; p + 8 <= n;) {
        uint32_t sz = le32(d + p + 4);
        const uint8_t* q = d + p + 8;
        size_t avail = std::min<size_t>(sz, n - p - 8);
        if (!memcmp(d + p, "fmt ", 4) && avail >= 16) {
            fmt = le16(q); ch = le16(q + 2); rate = (int)le32(q + 4); block = le16(q + 12); bits = le16(q + 14);
        } else if (!memcmp(d + p, "data", 4)) { data = q; data_n = avail; }
        p += 8 + sz + (sz & 1);
    }
    if (!data || ch < 1 || ch > 2) return false;
    out.ch = ch; out.rate = rate;
    if (fmt == 1 && bits == 16) { out.s.resize(data_n / 2); memcpy(out.s.data(), data, out.s.size() * 2); return true; }
    if (fmt == 1 && bits == 8) { out.s.resize(data_n); for (size_t i = 0; i < data_n; ++i) out.s[i] = (int16_t)((data[i] - 128) << 8); return true; }
    if (fmt == 0x11) { ima_decode(data, data_n, ch, block, out.s); return !out.s.empty(); }
    if (fmt == 0x55) { Pcm m; if (!mp3_decode(data, data_n, m)) return false; out = std::move(m); return true; }
    if (fmt == 3 && bits == 32) {
        out.s.resize(data_n / 4);
        for (size_t i = 0; i < out.s.size(); ++i) { float f; memcpy(&f, data + 4 * i, 4); out.s[i] = (int16_t)std::lround(std::clamp(f, -1.0f, 1.0f) * 32767.0f); }
        return true;
    }
    log("fmod: WAV format %d (%d bits) isn't decoded", fmt, bits);
    return false;
}
bool decode_any(const uint8_t* d, size_t n, Pcm& out) {
    if (n >= 4 && !memcmp(d, "RIFF", 4)) return wav_decode(d, n, out);
    if (n >= 4 && !memcmp(d, "OggS", 4)) return vorbis_decode(d, n, out);
    if (n >= 3 && (!memcmp(d, "ID3", 3) || (d[0] == 0xFF && (d[1] & 0xE0) == 0xE0))) return mp3_decode(d, n, out);
    return false;
}

// ------------------------------------------------------------------ streams: decoded as they play
struct Stream {
    std::vector<uint8_t> file;
    stb_vorbis* vorbis = nullptr;
    bool mp3 = false;
    mp3dec_t mp3d;
    size_t mp3_pos = 0;
    Pcm whole;                  // WAV streams: decoded at once
    size_t whole_pos = 0;       // in frames
    std::vector<int16_t> pend;  // decoded, not yet mixed
    size_t pend_pos = 0;
    int ch = 2, rate = 44100;
    uint64_t frames = 0;        // length (0: unknown)
    uint64_t played = 0;        // frames handed to the mixer
    int mode = 0;
    int loops = -1;             // loop count left (-1: for ever, when the mode loops)
    bool ended = false;
    uint32_t handle = 0;
    ~Stream() { if (vorbis) stb_vorbis_close(vorbis); }
    void rewind() {
        if (vorbis) stb_vorbis_seek_start(vorbis);
        if (mp3) { mp3dec_init(&mp3d); mp3_pos = 0; }
        whole_pos = 0;
        pend.clear(); pend_pos = 0;
        played = 0;
    }
    void seek(uint64_t frame) {
        rewind();
        if (vorbis) { stb_vorbis_seek(vorbis, (unsigned)frame); played = frame; return; }
        if (!whole.s.empty()) { whole_pos = std::min<uint64_t>(frame, whole.s.size() / whole.ch); played = whole_pos; return; }
        // MP3: decode and drop up to there
        int16_t tmp[4096];
        while (played < frame) { int k = pull(tmp, (int)std::min<uint64_t>(2048 / ch, frame - played)); if (!k) break; }
    }
    // up to `want` frames into out (interleaved, ch channels); 0 at the end
    int pull(int16_t* out, int want) {
        int got = 0;
        while (got < want) {
            if (pend_pos < pend.size()) {
                int k = (int)std::min<size_t>((size_t)(want - got), (pend.size() - pend_pos) / ch);
                memcpy(out + got * ch, pend.data() + pend_pos, (size_t)k * ch * 2);
                pend_pos += (size_t)k * ch; got += k;
                continue;
            }
            pend.clear(); pend_pos = 0;
            if (vorbis) {
                short buf[4096];
                int k = stb_vorbis_get_samples_short_interleaved(vorbis, ch, buf, 4096);
                if (k <= 0) break;
                pend.assign(buf, buf + k * ch);
            } else if (mp3) {
                mp3dec_frame_info_t fi;
                short buf[MINIMP3_MAX_SAMPLES_PER_FRAME];
                if (mp3_pos >= file.size()) break;
                int s = mp3dec_decode_frame(&mp3d, file.data() + mp3_pos, (int)std::min<size_t>(file.size() - mp3_pos, 1 << 16), buf, &fi);
                if (!fi.frame_bytes) break;
                mp3_pos += (size_t)fi.frame_bytes;
                if (s > 0) {
                    if (fi.channels == ch) pend.assign(buf, buf + s * ch);
                    else for (int i = 0; i < s; ++i) for (int k2 = 0; k2 < ch; ++k2) pend.push_back(buf[i * fi.channels + std::min(k2, fi.channels - 1)]);
                }
            } else {
                size_t total = whole.s.size() / std::max(1, whole.ch);
                if (whole_pos >= total) break;
                int k = (int)std::min<size_t>((size_t)(want - got), total - whole_pos);
                memcpy(out + got * ch, whole.s.data() + whole_pos * ch, (size_t)k * ch * 2);
                whole_pos += (size_t)k; got += k;
            }
        }
        played += (uint64_t)got;
        return got;
    }
};

bool stream_open(Stream& st) {
    const uint8_t* d = st.file.data();
    size_t n = st.file.size();
    if (n >= 4 && !memcmp(d, "OggS", 4)) {
        int err = 0;
        st.vorbis = stb_vorbis_open_memory(d, (int)n, &err, nullptr);
        if (!st.vorbis) return false;
        stb_vorbis_info vi = stb_vorbis_get_info(st.vorbis);
        st.ch = vi.channels; st.rate = (int)vi.sample_rate;
        st.frames = stb_vorbis_stream_length_in_samples(st.vorbis);
        return st.ch >= 1 && st.ch <= 2;
    }
    if (n >= 4 && !memcmp(d, "RIFF", 4)) {
        if (!wav_decode(d, n, st.whole)) return false;
        st.ch = st.whole.ch; st.rate = st.whole.rate;
        st.frames = st.whole.s.size() / std::max(1, st.ch);
        st.file.clear(); st.file.shrink_to_fit();
        return true;
    }
    if (n >= 3 && (!memcmp(d, "ID3", 3) || (d[0] == 0xFF && (d[1] & 0xE0) == 0xE0))) {
        st.mp3 = true;
        mp3dec_init(&st.mp3d);
        // the format and length from a quick pass over the frame headers
        mp3dec_t probe;
        mp3dec_init(&probe);
        mp3dec_frame_info_t fi;
        size_t pos = 0;
        uint64_t frames = 0;
        int rate = 0, ch = 0;
        while (pos < n) {
            int s = mp3dec_decode_frame(&probe, d + pos, (int)std::min<size_t>(n - pos, 1 << 16), nullptr, &fi);
            if (!fi.frame_bytes) break;
            pos += (size_t)fi.frame_bytes;
            if (s > 0) { frames += (uint64_t)s; if (!rate) { rate = fi.hz; ch = fi.channels; } }
        }
        if (!rate) return false;
        st.rate = rate; st.ch = std::min(ch, 2); st.frames = frames;
        return true;
    }
    return false;
}

// ------------------------------------------------------------------ samples and channels
struct Sample {
    Pcm pcm;
    int mode = 0;
    int deffreq = 0, defvol = 255, defpan = 128, defpri = 128;
    float mind = 1.0f, maxd = 1000000000.0f;
    uint32_t handle = 0;
};
struct Channel {
    Sample* s = nullptr;
    Stream* st = nullptr;
    bool active = false, paused = false, reserved = false;
    double pos = 0;   // frames (samples only)
    int vol = 255, pan = 128, freq = 0, loopmode = 0;
    float p3[3] = {0, 0, 0};
    bool has3d = false;
    uint32_t serial = 0;
};

enum : int {
    LOOP_OFF = 1, LOOP_NORMAL = 2, LOOP_BIDI = 4, HW3D = 0x1000, MODE_2D = 0x2000, LOADMEMORY = 0x8000,
    FREE = -1, ALL = -3, STEREOPAN = -1,
};

std::vector<Channel> g_ch;
std::map<uint32_t, std::unique_ptr<Sample>> g_samples;   // guest handle -> sample
std::map<uint32_t, std::unique_ptr<Stream>> g_streams;
std::map<int, uint32_t> g_sample_slots;                   // FSOUND_Sample_Load's index -> handle
int g_mixrate = 44100, g_sfx_master = 255;
float g_lpos[3] = {0, 0, 0}, g_lvel[3] = {0, 0, 0}, g_lfwd[3] = {0, 0, 1}, g_ltop[3] = {0, 1, 0};
float g_distance_factor = 1.0f, g_rolloff = 1.0f;
uint32_t g_serial = 1;

uint32_t new_handle() { return galloc(16, true); }
bool fmlog() { static int on = -1; if (on < 0) on = kiln_switch("KILN_FMODLOG") ? 1 : 0; return on == 1; }
Channel* channel(uint32_t id) {
    int i = (int)(id & 0xFFF);
    if (id == 0xFFFFFFFFu || i < 0 || i >= (int)g_ch.size()) return nullptr;
    return &g_ch[(size_t)i];
}
template <typename F> void for_channels(uint32_t id, F f) {
    if ((int32_t)id == ALL) { for (auto& ch : g_ch) if (ch.active) f(ch); return; }
    if (Channel* ch = channel(id)) f(*ch);
}
int free_channel(int want) {
    if (want >= 0 && want < (int)g_ch.size()) return want;
    for (size_t i = 0; i < g_ch.size(); ++i) if (!g_ch[i].active && !g_ch[i].reserved) return (int)i;
    // all busy: the quietest sample channel makes way
    int best = -1;
    for (size_t i = 0; i < g_ch.size(); ++i)
        if (!g_ch[i].reserved && !g_ch[i].st && (best < 0 || g_ch[i].vol < g_ch[(size_t)best].vol)) best = (int)i;
    return best;
}
uint32_t channel_id(int i) { return (uint32_t)i | (g_ch[(size_t)i].serial << 12); }

// the gains of a channel: volume, pan and (3D) distance and direction
void gains(const Channel& ch, float& gl, float& gr) {
    float v = ch.vol / 255.0f;
    if (!ch.st) v *= g_sfx_master / 255.0f;
    float pan = ch.pan == STEREOPAN ? 0.5f : ch.pan / 255.0f;
    if (ch.has3d && ch.s && !(ch.s->mode & MODE_2D)) {
        float dx = ch.p3[0] - g_lpos[0], dy = ch.p3[1] - g_lpos[1], dz = ch.p3[2] - g_lpos[2];
        float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        float mind = std::max(ch.s->mind, 0.0001f), maxd = std::max(ch.s->maxd, mind);
        float d = std::min(std::max(dist, mind), maxd);
        v *= mind / (mind + g_rolloff * (d - mind));
        if (dist > 0.0001f) {
            // right = top x forward (FMOD's default left-handed coordinates)
            float rx = g_ltop[1] * g_lfwd[2] - g_ltop[2] * g_lfwd[1];
            float ry = g_ltop[2] * g_lfwd[0] - g_ltop[0] * g_lfwd[2];
            float rz = g_ltop[0] * g_lfwd[1] - g_ltop[1] * g_lfwd[0];
            float rl = std::sqrt(rx * rx + ry * ry + rz * rz);
            if (rl > 0.0001f) pan = 0.5f + 0.5f * (dx * rx + dy * ry + dz * rz) / (dist * rl) * 0.8f;
        }
    }
    gl = v * std::min(1.0f, 2.0f * (1.0f - pan));
    gr = v * std::min(1.0f, 2.0f * pan);
}

void mix(float* lr, int frames) {
    std::lock_guard<std::mutex> lk(g_fm);
    std::vector<int16_t> buf;
    for (auto& ch : g_ch) {
        if (!ch.active || ch.paused) continue;
        float gl, gr;
        gains(ch, gl, gr);
        if (ch.s) {
            const Pcm& p = ch.s->pcm;
            size_t total = p.s.size() / std::max(1, p.ch);
            if (!total) { ch.active = false; continue; }
            double step = (double)(ch.freq ? ch.freq : p.rate) / OUT_RATE;
            bool loop = ch.loopmode & (LOOP_NORMAL | LOOP_BIDI);
            for (int k = 0; k < frames; ++k) {
                size_t fi = (size_t)ch.pos;
                if (fi >= total) {
                    if (loop) { ch.pos -= (double)total; fi = (size_t)ch.pos; if (fi >= total) { ch.pos = 0; fi = 0; } }
                    else { ch.active = false; break; }
                }
                float l = p.s[fi * p.ch] / 32768.0f, r = p.ch == 2 ? p.s[fi * 2 + 1] / 32768.0f : l;
                lr[2 * k] += l * gl;
                lr[2 * k + 1] += r * gr;
                ch.pos += step;
            }
        } else if (ch.st) {
            Stream& st = *ch.st;
            double step = (double)(ch.freq ? ch.freq : st.rate) / OUT_RATE;
            int need = (int)std::ceil(frames * step) + 2;
            buf.resize((size_t)need * st.ch);
            int got = st.pull(buf.data(), need);
            while (got < need) {   // the end: loop or stop
                bool loop = (st.mode & (LOOP_NORMAL | LOOP_BIDI)) && st.loops != 0;
                if (!loop) break;
                if (st.loops > 0) st.loops--;
                st.rewind();
                int k = st.pull(buf.data() + (size_t)got * st.ch, need - got);
                if (!k) break;
                got += k;
            }
            double pos = ch.pos - std::floor(ch.pos);
            int k = 0;
            for (; k < frames; ++k) {
                int fi = (int)pos;
                if (fi >= got) break;
                float l = buf[(size_t)fi * st.ch] / 32768.0f, r = st.ch == 2 ? buf[(size_t)fi * 2 + 1] / 32768.0f : l;
                lr[2 * k] += l * gl;
                lr[2 * k + 1] += r * gr;
                pos += step;
            }
            // hand back what wasn't used (resampling reads a little ahead)
            int used = std::min(got, (int)pos);
            if (used < got) {
                std::vector<int16_t> rest(buf.begin() + (ptrdiff_t)used * st.ch, buf.begin() + (ptrdiff_t)got * st.ch);
                rest.insert(rest.end(), st.pend.begin() + (ptrdiff_t)st.pend_pos, st.pend.end());
                st.pend = std::move(rest);
                st.pend_pos = 0;
                st.played -= (uint64_t)(got - used);
            }
            ch.pos = pos - used;
            if (got == 0 || (k < frames && used >= got)) { st.ended = true; ch.active = false; }
        }
    }
}

Sample* sample(uint32_t h) { auto it = g_samples.find(h); return it == g_samples.end() ? nullptr : it->second.get(); }
Stream* stream(uint32_t h) { auto it = g_streams.find(h); return it == g_streams.end() ? nullptr : it->second.get(); }

} // namespace

// ------------------------------------------------------------------ the FSOUND functions
static void FSOUND_SetOutput(KCpu* c) { ret(c, 1, 1); }
static void FSOUND_SetHWND(KCpu* c) { ret(c, 1, 1); }
static void FSOUND_GetDriver(KCpu* c) { ret(c, 0, 0); }
static void FSOUND_GetDriverName(KCpu* c) {
    static uint32_t name = 0;
    if (!name) { name = galloc(32, true); gputs(name, "Primary Sound Driver"); }
    ret(c, 1, name);
}
static void FSOUND_Init(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    g_mixrate = (int)A(0) > 0 ? (int)A(0) : 44100;
    int n = std::clamp((int)A(1), 8, 256);
    g_ch.assign((size_t)n, Channel{});
    static bool added = false;
    if (!added) { added = true; audio_add_source(mix); }
    log("fmod: FSOUND_Init(%d Hz, %d channels) - played through PocketKiln's mixer", g_mixrate, n);
    ret(c, 3, 1);
}
static void FSOUND_Close(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    for (auto& ch : g_ch) ch.active = false;
    ret(c, 0, 0);
}
static void FSOUND_GetError(KCpu* c) { ret(c, 0, 0); }
static void FSOUND_GetOutputRate(KCpu* c) { ret(c, 0, (uint32_t)g_mixrate); }
static void FSOUND_GetNumHWChannels(KCpu* c) {
    for (int k = 0; k < 3; ++k) if (A(k)) wr32(A(k), 0);
    ret(c, 3, 1);
}
static void FSOUND_Update(KCpu* c) { ret(c, 0, 0); }
static void FSOUND_SetSFXMasterVolume(KCpu* c) { g_sfx_master = std::clamp((int)A(0), 0, 255); ret(c, 1, 0); }
static void FSOUND_GetSFXMasterVolume(KCpu* c) { ret(c, 0, (uint32_t)g_sfx_master); }

// FSOUND_Sample_Load(index, name or data, mode, offset, length)
static void FSOUND_Sample_Load(KCpu* c) {
    int index = (int)A(0);
    uint32_t src = A(1);
    int mode = (int)A(2);
    uint32_t offset = A(3), length = A(4);
    std::vector<uint8_t> data;
    std::string what;
    if (mode & LOADMEMORY) {
        if (!src || !length) { ret(c, 5, 0); return; }
        data.assign(KMEM + src + offset, KMEM + src + offset + length);
        what = "(memory)";
    } else {
        what = gstr(src);
        if (!read_file(what, data)) { log("fmod: can't open %s", what.c_str()); ret(c, 5, 0); return; }
        if (offset || length) {
            size_t o = std::min<size_t>(offset, data.size()), l = length ? std::min<size_t>(length, data.size() - o) : data.size() - o;
            data = std::vector<uint8_t>(data.begin() + (ptrdiff_t)o, data.begin() + (ptrdiff_t)(o + l));
        }
    }
    auto s = std::make_unique<Sample>();
    if (!decode_any(data.data(), data.size(), s->pcm)) {
        log("fmod: can't decode %s", what.c_str());
        ret(c, 5, 0);
        return;
    }
    s->mode = mode;
    s->deffreq = s->pcm.rate;
    if (fmlog()) log("fmod: sample %s: %d Hz, %d ch, %zu frames, mode %X", what.c_str(), s->pcm.rate, s->pcm.ch, s->pcm.s.size() / s->pcm.ch, mode);
    std::lock_guard<std::mutex> lk(g_fm);
    if (index >= 0) {   // a numbered slot: replaces what was there
        auto old = g_sample_slots.find(index);
        if (old != g_sample_slots.end()) {
            for (auto& ch : g_ch) if (ch.s && ch.s->handle == old->second) { ch.active = false; ch.s = nullptr; }
            g_samples.erase(old->second);
        }
    }
    s->handle = new_handle();
    uint32_t h = s->handle;
    if (index >= 0) g_sample_slots[index] = h;
    g_samples[h] = std::move(s);
    ret(c, 5, h);
}
static void FSOUND_Sample_Free(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    uint32_t h = A(0);
    for (auto& ch : g_ch) if (ch.s && ch.s->handle == h) { ch.active = false; ch.s = nullptr; }
    for (auto it = g_sample_slots.begin(); it != g_sample_slots.end();) it = it->second == h ? g_sample_slots.erase(it) : std::next(it);
    if (g_samples.erase(h)) gfree(h);
    ret(c, 1, 0);
}
static void FSOUND_Sample_GetLength(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Sample* s = sample(A(0));
    ret(c, 1, s ? (uint32_t)(s->pcm.s.size() / std::max(1, s->pcm.ch)) : 0);
}
static void FSOUND_Sample_GetDefaults(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Sample* s = sample(A(0));
    if (!s) { ret(c, 5, 0); return; }
    if (A(1)) wr32(A(1), (uint32_t)s->deffreq);
    if (A(2)) wr32(A(2), (uint32_t)s->defvol);
    if (A(3)) wr32(A(3), (uint32_t)s->defpan);
    if (A(4)) wr32(A(4), (uint32_t)s->defpri);
    ret(c, 5, 1);
}
static void FSOUND_Sample_SetDefaults(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Sample* s = sample(A(0));
    if (!s) { ret(c, 5, 0); return; }
    if ((int)A(1) >= 0) s->deffreq = (int)A(1);
    if ((int)A(2) >= 0) s->defvol = (int)A(2);
    if ((int)A(3) >= 0 || (int)A(3) == STEREOPAN) s->defpan = (int)A(3);
    if ((int)A(4) >= 0) s->defpri = (int)A(4);
    ret(c, 5, 1);
}
static void FSOUND_Sample_SetMinMaxDistance(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    if (Sample* s = sample(A(0))) { s->mind = argf(c, 1); s->maxd = argf(c, 2); }
    ret(c, 3, 1);
}

// FSOUND_PlaySoundEx(channel, sample, dsp, startpaused): the channel's handle, or -1
static void FSOUND_PlaySoundEx(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Sample* s = sample(A(1));
    int i = s ? free_channel((int)A(0)) : -1;
    if (i < 0) { ret(c, 4, 0xFFFFFFFFu); return; }
    Channel& ch = g_ch[(size_t)i];
    bool reserved = ch.reserved;
    ch = Channel{};
    ch.reserved = reserved;
    ch.s = s;
    ch.active = true;
    ch.paused = (A(3) & 0xFF) != 0;   // (a signed char: the rest of the word is junk)
    ch.vol = s->defvol; ch.pan = s->defpan; ch.freq = s->deffreq;
    ch.loopmode = s->mode & (LOOP_OFF | LOOP_NORMAL | LOOP_BIDI);
    ch.has3d = !(s->mode & MODE_2D);
    ch.p3[0] = g_lpos[0]; ch.p3[1] = g_lpos[1]; ch.p3[2] = g_lpos[2];
    ch.serial = (g_serial++) & 0xFFFFF;
    ret(c, 4, channel_id(i));
}
static void FSOUND_StopSound(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    for_channels(A(0), [](Channel& ch) { ch.active = false; });
    ret(c, 1, 1);
}
static void FSOUND_IsPlaying(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Channel* ch = channel(A(0));
    if (fmlog() && ch && ch->st) { static int n = 0; if (n++ < 5) log("fmod: IsPlaying(%08X) stream -> %d", A(0), ch->active); }
    ret(c, 1, ch && ch->active ? 1 : 0);
}
static void FSOUND_SetPaused(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    bool p = (A(1) & 0xFF) != 0;   // (signed char)
    if (fmlog()) log("fmod: SetPaused(%08X, %d)", A(0), (int)p);
    for_channels(A(0), [p](Channel& ch) { ch.paused = p; });
    ret(c, 2, 1);
}
static void FSOUND_GetPaused(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Channel* ch = channel(A(0));
    if (fmlog() && ch && ch->st) { static int n = 0; if (n++ < 5) log("fmod: GetPaused(%08X) stream -> %d", A(0), ch->paused); }
    ret(c, 1, ch && ch->paused ? 1 : 0);
}
static void FSOUND_SetVolume(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    int v = std::clamp((int)A(1), 0, 255);
    if (fmlog()) { Channel* ch = channel(A(0)); if (ch && ch->st) log("fmod: stream channel volume %d", v); }
    for_channels(A(0), [v](Channel& ch) { ch.vol = v; });
    ret(c, 2, 1);
}
static void FSOUND_SetPan(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    int p = (int)A(1) == STEREOPAN ? STEREOPAN : std::clamp((int)A(1), 0, 255);
    for_channels(A(0), [p](Channel& ch) { ch.pan = p; });
    ret(c, 2, 1);
}
static void FSOUND_SetFrequency(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    int f = std::clamp((int)A(1), 100, 705600);
    for_channels(A(0), [f](Channel& ch) { ch.freq = f; });
    ret(c, 2, 1);
}
static void FSOUND_GetFrequency(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Channel* ch = channel(A(0));
    ret(c, 1, ch ? (uint32_t)ch->freq : 0);
}
static void FSOUND_SetLoopMode(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    int m = (int)A(1);
    for_channels(A(0), [m](Channel& ch) { ch.loopmode = m; });
    ret(c, 2, 1);
}
static void FSOUND_SetCurrentPosition(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    double pos = (double)A(1);
    for_channels(A(0), [pos](Channel& ch) { if (ch.s) ch.pos = pos; });
    ret(c, 2, 1);
}
static void FSOUND_SetReserved(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    bool r = (A(1) & 0xFF) != 0;   // (signed char)
    for_channels(A(0), [r](Channel& ch) { ch.reserved = r; });
    if (Channel* ch = channel(A(0))) ch->reserved = r;
    ret(c, 2, 1);
}
static void FSOUND_GetReserved(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Channel* ch = channel(A(0));
    ret(c, 1, ch && ch->reserved ? 1 : 0);
}
// FSOUND_3D_SetAttributes(channel, float* pos, float* vel)
static void FSOUND_3D_SetAttributes(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    uint32_t p = A(1);
    if (p) for_channels(A(0), [p](Channel& ch) { ch.p3[0] = rdf32(p); ch.p3[1] = rdf32(p + 4); ch.p3[2] = rdf32(p + 8); ch.has3d = true; });
    ret(c, 3, 1);
}
// FSOUND_3D_Listener_SetAttributes(float* pos, float* vel, fx, fy, fz, tx, ty, tz)
static void FSOUND_3D_Listener_SetAttributes(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    if (A(0)) for (int k = 0; k < 3; ++k) g_lpos[k] = rdf32(A(0) + 4 * k);
    if (A(1)) for (int k = 0; k < 3; ++k) g_lvel[k] = rdf32(A(1) + 4 * k);
    for (int k = 0; k < 3; ++k) { g_lfwd[k] = argf(c, 2 + k); g_ltop[k] = argf(c, 5 + k); }
    ret(c, 8, 0);
}
// FSOUND_3D_Listener_GetAttributes(float* pos, float* vel, float* fx, fy, fz, tx, ty, tz)
static void FSOUND_3D_Listener_GetAttributes(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    auto putf = [](uint32_t a, float v) { if (a) { uint32_t u; memcpy(&u, &v, 4); wr32(a, u); } };
    for (int k = 0; k < 3; ++k) { if (A(0)) putf(A(0) + 4 * k, g_lpos[k]); if (A(1)) putf(A(1) + 4 * k, g_lvel[k]); }
    for (int k = 0; k < 3; ++k) { putf(A(2 + k), g_lfwd[k]); putf(A(5 + k), g_ltop[k]); }
    ret(c, 8, 0);
}
static void FSOUND_3D_SetDistanceFactor(KCpu* c) { g_distance_factor = argf(c, 0); ret(c, 1, 0); }
static void FSOUND_3D_SetRolloffFactor(KCpu* c) { g_rolloff = std::max(0.0f, argf(c, 0)); ret(c, 1, 0); }

// streams
static void FSOUND_Stream_SetBufferSize(KCpu* c) { ret(c, 1, 1); }
// FSOUND_Stream_Open(name or data, mode, offset, length)
static void FSOUND_Stream_Open(KCpu* c) {
    uint32_t src = A(0);
    int mode = (int)A(1);
    uint32_t offset = A(2), length = A(3);
    auto st = std::make_unique<Stream>();
    std::string what;
    if (mode & LOADMEMORY) {
        if (!src || !length) { ret(c, 4, 0); return; }
        st->file.assign(KMEM + src + offset, KMEM + src + offset + length);
        what = "(memory)";
    } else {
        what = gstr(src);
        if (!read_file(what, st->file)) { log("fmod: can't open stream %s", what.c_str()); ret(c, 4, 0); return; }
    }
    if (!stream_open(*st)) { log("fmod: can't play stream %s (format not decoded)", what.c_str()); ret(c, 4, 0); return; }
    st->mode = mode;
    if (fmlog()) log("fmod: stream %s: %d Hz, %d ch, %llu frames, mode %X", what.c_str(), st->rate, st->ch, (unsigned long long)st->frames, mode);
    std::lock_guard<std::mutex> lk(g_fm);
    st->handle = new_handle();
    uint32_t h = st->handle;
    g_streams[h] = std::move(st);
    ret(c, 4, h);
}
static void FSOUND_Stream_Close(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    uint32_t h = A(0);
    for (auto& ch : g_ch) if (ch.st && ch.st->handle == h) { ch.active = false; ch.st = nullptr; }
    if (g_streams.erase(h)) gfree(h);
    ret(c, 1, 1);
}
// FSOUND_Stream_PlayEx(channel, stream, dsp, startpaused)
static void FSOUND_Stream_PlayEx(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Stream* st = stream(A(1));
    if (!st) { ret(c, 4, 0xFFFFFFFFu); return; }
    for (auto& ch : g_ch) if (ch.st == st) ch.active = false;   // a stream plays on one channel
    int i = free_channel((int)A(0));
    if (i < 0) { ret(c, 4, 0xFFFFFFFFu); return; }
    Channel& ch = g_ch[(size_t)i];
    bool reserved = ch.reserved;
    ch = Channel{};
    ch.reserved = reserved;
    ch.st = st;
    ch.active = true;
    ch.paused = (A(3) & 0xFF) != 0;   // (a signed char: the rest of the word is junk)
    ch.freq = st->rate;
    st->ended = false;
    if (st->played >= st->frames && st->frames) st->rewind();
    ch.serial = (g_serial++) & 0xFFFFF;
    if (fmlog()) log("fmod: stream plays on channel %d%s", i, ch.paused ? " (paused)" : "");
    ret(c, 4, channel_id(i));
}
static void FSOUND_Stream_GetLength(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Stream* st = stream(A(0));
    ret(c, 1, st ? (uint32_t)(st->frames * (uint64_t)st->ch * 2) : 0);
}
static void FSOUND_Stream_GetLengthMs(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Stream* st = stream(A(0));
    ret(c, 1, st && st->rate ? (uint32_t)(st->frames * 1000 / (uint64_t)st->rate) : 0);
}
static void FSOUND_Stream_GetTime(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Stream* st = stream(A(0));
    ret(c, 1, st && st->rate ? (uint32_t)(st->played * 1000 / (uint64_t)st->rate) : 0);
}
static void FSOUND_Stream_SetTime(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Stream* st = stream(A(0));
    if (st) st->seek((uint64_t)A(1) * (uint64_t)st->rate / 1000);
    ret(c, 2, st ? 1 : 0);
}
static void FSOUND_Stream_SetPosition(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    Stream* st = stream(A(0));
    if (st) st->seek(A(1));
    ret(c, 2, st ? 1 : 0);
}
static void FSOUND_Stream_SetLoopCount(KCpu* c) {
    std::lock_guard<std::mutex> lk(g_fm);
    if (Stream* st = stream(A(0))) st->loops = (int)A(1);
    ret(c, 2, 1);
}

void register_fmod3() {
    struct { const char* n; HostFn f; } fns[] = {
#define F(name, bytes) {"_" #name "@" #bytes, name}
        F(FSOUND_3D_Listener_GetAttributes, 32), F(FSOUND_3D_Listener_SetAttributes, 32), F(FSOUND_3D_SetAttributes, 12),
        F(FSOUND_3D_SetDistanceFactor, 4), F(FSOUND_3D_SetRolloffFactor, 4), F(FSOUND_Close, 0), F(FSOUND_GetDriver, 0),
        F(FSOUND_GetDriverName, 4), F(FSOUND_GetError, 0), F(FSOUND_GetFrequency, 4), F(FSOUND_GetNumHWChannels, 12),
        F(FSOUND_GetOutputRate, 0), F(FSOUND_GetPaused, 4), F(FSOUND_GetReserved, 4), F(FSOUND_GetSFXMasterVolume, 0),
        F(FSOUND_Init, 12), F(FSOUND_IsPlaying, 4), F(FSOUND_PlaySoundEx, 16), F(FSOUND_Sample_Free, 4),
        F(FSOUND_Sample_GetDefaults, 20), F(FSOUND_Sample_GetLength, 4), F(FSOUND_Sample_Load, 20),
        F(FSOUND_Sample_SetDefaults, 20), F(FSOUND_Sample_SetMinMaxDistance, 12), F(FSOUND_SetCurrentPosition, 8),
        F(FSOUND_SetFrequency, 8), F(FSOUND_SetHWND, 4), F(FSOUND_SetLoopMode, 8), F(FSOUND_SetOutput, 4),
        F(FSOUND_SetPan, 8), F(FSOUND_SetPaused, 8), F(FSOUND_SetReserved, 8), F(FSOUND_SetSFXMasterVolume, 4),
        F(FSOUND_SetVolume, 8), F(FSOUND_StopSound, 4), F(FSOUND_Stream_Close, 4), F(FSOUND_Stream_GetLength, 4),
        F(FSOUND_Stream_GetLengthMs, 4), F(FSOUND_Stream_GetTime, 4), F(FSOUND_Stream_Open, 16), F(FSOUND_Stream_PlayEx, 16),
        F(FSOUND_Stream_SetBufferSize, 4), F(FSOUND_Stream_SetLoopCount, 8), F(FSOUND_Stream_SetPosition, 8),
        F(FSOUND_Stream_SetTime, 8), F(FSOUND_Update, 0),
#undef F
    };
    for (auto& f : fns) reg_import("fmod.dll", f.n, f.f);
}

} // namespace krt
