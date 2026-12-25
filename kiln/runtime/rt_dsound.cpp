// PocketKiln runtime - DirectSound 8 replacement: software mixer feeding the platform audio output.
// SPDX-License-Identifier: MIT
#include "rt_host.h"
#include "kiln/debug_switches.h"
#include "platform.h"
#include "rt_d3d9.h"  // com_addref_obj

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

struct DSBuf {
    uint32_t obj = 0;
    uint32_t data = 0, size = 0;
    int channels = 2, bits = 16, rate = 44100;
    uint32_t freq = 0;
    int32_t volume = 0, pan = 0;
    bool primary = false, playing = false, looping = false;
    double pos = 0; // bytes
};

static std::mutex g_mu;
static std::vector<DSBuf*> g_bufs;
static std::atomic<bool> g_mixer_on{false};
static constexpr int OUT_RATE = 44100;

static ComClass g_ds{"IDirectSound8", {}};
static ComClass g_dsb{"IDirectSoundBuffer8", {}};

static DSBuf* buf(uint32_t obj) { return (DSBuf*)com_host(obj); }

// other sound sources mixed in with the DirectSound buffers (rt_fmod3.cpp's channels): each adds its frames
static std::vector<void (*)(float*, int)> g_sources;
static void mixer_thread();
void audio_start();
void audio_add_source(void (*fn)(float* lr, int frames)) {
    { std::lock_guard<std::mutex> lk(g_mu); g_sources.push_back(fn); }
    audio_start();
}
void audio_start() {
    if (!g_mixer_on.exchange(true)) {
        log("audio: starting the mixer");
        kplat::audio_init(OUT_RATE);
        std::thread(mixer_thread).detach();
    }
}

static void mixer_thread() {
    std::vector<float> mix;
    std::vector<int16_t> out;
    const int chunk = 512;
    while (true) {
        if (kplat::audio_queued_frames() > chunk * 4) { std::this_thread::sleep_for(std::chrono::milliseconds(3)); continue; }
        mix.assign(chunk * 2, 0.0f);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            for (DSBuf* b : g_bufs) {
                if (!b->playing || b->primary || !b->size) continue;
                double step = (double)(b->freq ? b->freq : b->rate) / OUT_RATE;
                int bpf = b->channels * b->bits / 8;
                double gain = b->volume <= -10000 ? 0.0 : pow(10.0, b->volume / 2000.0);
                double gl = gain * (b->pan > 0 ? pow(10.0, -b->pan / 2000.0) : 1.0);
                double gr = gain * (b->pan < 0 ? pow(10.0, b->pan / 2000.0) : 1.0);
                double frame = b->pos / bpf;
                uint32_t frames = b->size / bpf;
                for (int k = 0; k < chunk; ++k) {
                    uint32_t fi = (uint32_t)frame;
                    if (fi >= frames) {
                        if (b->looping) { frame -= frames; fi = (uint32_t)frame; }
                        else { b->playing = false; frame = 0; break; }
                    }
                    uint32_t a = b->data + fi * bpf;
                    float l, r;
                    if (b->bits == 16) {
                        l = (int16_t)rd16(a) / 32768.0f;
                        r = b->channels == 2 ? (int16_t)rd16(a + 2) / 32768.0f : l;
                    } else {
                        l = (rd8(a) - 128) / 128.0f;
                        r = b->channels == 2 ? (rd8(a + 1) - 128) / 128.0f : l;
                    }
                    mix[2 * k] += (float)(l * gl);
                    mix[2 * k + 1] += (float)(r * gr);
                    frame += step;
                }
                b->pos = frame * bpf;
            }
        }
        std::vector<void (*)(float*, int)> sources;
        { std::lock_guard<std::mutex> lk(g_mu); sources = g_sources; }
        for (auto fn : sources) fn(mix.data(), chunk);
        out.resize(chunk * 2);
        static int peak = 0, chunks = 0;
        for (int k = 0; k < chunk * 2; ++k) {
            out[k] = (int16_t)std::lround(std::clamp(mix[k], -1.0f, 1.0f) * 32767.0f);
            peak = std::max(peak, std::abs((int)out[k]));
        }
        if (++chunks == OUT_RATE * 5 / chunk) {  // every ~5 s: is anything actually playing?
            int n = 0, playing = 0;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                for (DSBuf* b : g_bufs) { n++; if (b->playing && !b->primary) playing++; }
            }
            log("audio: %d buffers, %d playing, peak %d", n, playing, peak);
            peak = 0;
            chunks = 0;
        }
        kplat::audio_write(out.data(), chunk);
    }
}

static void DirectSoundCreate8(KCpu* c) {
    wr32(A(1), com_new(g_ds, nullptr));
    audio_start();
    ret(c, 3, 0);
}

static void DS_CreateSoundBuffer(KCpu* c) {
    uint32_t desc = A(1), pp = A(2);
    uint32_t flags = rd32(desc + 4), bytes = rd32(desc + 8), wfx = rd32(desc + 16);
    static const bool dslog = kiln_switch("KILN_DSLOG") != nullptr;
    if (dslog) log("dsound: CreateSoundBuffer(size %u, flags %X, %u bytes, format %X: %u ch %u Hz %u bits)", rd32(desc), flags, bytes, wfx,
                   wfx ? rd16(wfx + 2) : 0, wfx ? rd32(wfx + 4) : 0, wfx ? rd16(wfx + 14) : 0);
    DSBuf* b = new DSBuf();
    b->primary = (flags & 1) != 0;
    if (wfx) {
        b->channels = rd16(wfx + 2);
        b->rate = (int)rd32(wfx + 4);
        b->bits = rd16(wfx + 14);
    }
    // the primary buffer: a block games can lock and write (Avernum 3 does, at the start), never played
    if (b->primary && !bytes) bytes = 0x8000;
    b->size = bytes;
    if (bytes) b->data = galloc(bytes, true);
    b->obj = com_new(g_dsb, b);
    { std::lock_guard<std::mutex> lk(g_mu); g_bufs.push_back(b); }
    wr32(pp, b->obj);
    ret(c, 4, 0);
}
static void DS_DuplicateSoundBuffer(KCpu* c) {
    DSBuf* o = buf(A(1));
    DSBuf* b = new DSBuf(*o);
    b->playing = false;
    b->pos = 0;
    b->obj = com_new(g_dsb, b);
    { std::lock_guard<std::mutex> lk(g_mu); g_bufs.push_back(b); }
    wr32(A(2), b->obj);
    ret(c, 3, 0);
}
// The device object is both IDirectSound8 {C50A7E93-...} and IDirectSound {279AFA83-...}; games
// created through DirectSoundCreate8 still ask for IDirectSound8 and give up on sound if refused.
static void DS_QueryInterface(KCpu* c) {
    uint32_t g = A(1), d1 = rd32(g);
    if (d1 == 0xC50A7E93u || d1 == 0x279AFA83u) {
        com_addref_obj(A(0));
        wr32(A(2), A(0));
        ret(c, 3, 0);
        return;
    }
    log("IDirectSound8::QueryInterface unsupported IID %08X", d1);
    wr32(A(2), 0);
    ret(c, 3, 0x80004002u);
}
static void DS_GetCaps(KCpu* c) { memset(KMEM + A(1), 0, 96); wr32(A(1), 96); ret(c, 2, 0); }
static void DS_GetSpeakerConfig(KCpu* c) { wr32(A(1), 4); ret(c, 2, 0); }

static void DSB_QueryInterface(KCpu* c) {
    // Only IDirectSoundBuffer8 {6825A449-...} / IDirectSoundBuffer {279AFA85-...} share this object
    uint32_t d1 = rd32(A(1));
    if (d1 == 0x6825A449u || d1 == 0x279AFA85u) {
        com_addref_obj(A(0));  // QueryInterface hands out a new reference; games then Release the old one
        wr32(A(2), A(0));
        ret(c, 3, 0);
    } else {
        log("IDirectSoundBuffer::QueryInterface unsupported IID %08X", d1);
        wr32(A(2), 0);
        ret(c, 3, 0x80004002u);
    }
}
// DSBCAPS: the buffer's size (FMOD sizes its mixing buffer from it; left unset, its mixer wrote past that buffer)
static void DSB_GetCaps(KCpu* c) {
    DSBuf* b = buf(A(0));
    uint32_t p = A(1);
    if (p) {
        wr32(p + 4, (b->primary ? 0x1u : 0u) | 0x8u);   // DSBCAPS_PRIMARYBUFFER, DSBCAPS_LOCSOFTWARE
        wr32(p + 8, b->size ? b->size : 0x8000u);   // (a primary buffer has no memory here; Windows reports one)
        wr32(p + 12, 0);
        wr32(p + 16, 0);
    }
    ret(c, 2, 0);
}
static void DSB_GetCurrentPosition(KCpu* c) {
    DSBuf* b = buf(A(0));
    std::lock_guard<std::mutex> lk(g_mu);
    uint32_t play = b->size ? (uint32_t)b->pos % b->size : 0;
    if (A(1)) wr32(A(1), play);
    if (A(2)) wr32(A(2), b->size ? (play + 4096) % b->size : 0);
    ret(c, 3, 0);
}
static void DSB_GetFormat(KCpu* c) {
    DSBuf* b = buf(A(0));
    uint32_t w = A(1);
    if (w) {
        wr16(w, 1); wr16(w + 2, (uint16_t)b->channels); wr32(w + 4, (uint32_t)b->rate);
        wr32(w + 8, (uint32_t)(b->rate * b->channels * b->bits / 8)); wr16(w + 12, (uint16_t)(b->channels * b->bits / 8));
        wr16(w + 14, (uint16_t)b->bits); wr16(w + 16, 0);
    }
    if (A(3)) wr32(A(3), 18);
    ret(c, 4, 0);
}
static void DSB_GetVolume(KCpu* c) { wr32(A(1), (uint32_t)buf(A(0))->volume); ret(c, 2, 0); }
static void DSB_GetPan(KCpu* c) { wr32(A(1), (uint32_t)buf(A(0))->pan); ret(c, 2, 0); }
static void DSB_GetFrequency(KCpu* c) { DSBuf* b = buf(A(0)); wr32(A(1), b->freq ? b->freq : (uint32_t)b->rate); ret(c, 2, 0); }
static void DSB_GetStatus(KCpu* c) {
    DSBuf* b = buf(A(0));
    std::lock_guard<std::mutex> lk(g_mu);
    wr32(A(1), (b->playing ? 1u : 0u) | (b->playing && b->looping ? 4u : 0u));
    ret(c, 2, 0);
}
static void DSB_Lock(KCpu* c) {
    DSBuf* b = buf(A(0));
    uint32_t off = A(1), bytes = A(2), flags = A(7);
    static const bool dslog = kiln_switch("KILN_DSLOG") != nullptr;
    if (dslog) log("dsound: Lock(%s buffer of %u bytes, at %u, %u bytes, flags %X)", b->primary ? "primary" : "a", b->size, off, bytes, flags);
    if (!b->size) {
        // report an empty lock as well as the error, so callers that ignore the HRESULT stay harmless
        if (A(3)) wr32(A(3), 0);
        if (A(4)) wr32(A(4), 0);
        if (A(5)) wr32(A(5), 0);
        if (A(6)) wr32(A(6), 0);
        ret(c, 8, 0x88780096u);
        return;
    }
    if (flags & 2) { off = 0; bytes = b->size; }
    if (flags & 1) { std::lock_guard<std::mutex> lk(g_mu); off = ((uint32_t)b->pos + 4096) % b->size; }
    off %= b->size;
    if (bytes > b->size) bytes = b->size;
    uint32_t n1 = std::min(bytes, b->size - off);
    wr32(A(3), b->data + off);
    wr32(A(4), n1);
    if (A(5)) wr32(A(5), n1 < bytes ? b->data : 0);
    if (A(6)) wr32(A(6), bytes - n1);
    ret(c, 8, 0);
}
static void DSB_Play(KCpu* c) {
    DSBuf* b = buf(A(0));
    std::lock_guard<std::mutex> lk(g_mu);
    b->playing = true;
    b->looping = (A(3) & 1) != 0;
    ret(c, 4, 0);
}
static void DSB_SetCurrentPosition(KCpu* c) { DSBuf* b = buf(A(0)); std::lock_guard<std::mutex> lk(g_mu); b->pos = A(1); ret(c, 2, 0); }
static void DSB_SetFormat(KCpu* c) {
    DSBuf* b = buf(A(0));
    uint32_t w = A(1);
    b->channels = rd16(w + 2); b->rate = (int)rd32(w + 4); b->bits = rd16(w + 14);
    ret(c, 2, 0);
}
static void DSB_SetVolume(KCpu* c) { buf(A(0))->volume = (int32_t)A(1); ret(c, 2, 0); }
static void DSB_SetPan(KCpu* c) { buf(A(0))->pan = (int32_t)A(1); ret(c, 2, 0); }
static void DSB_SetFrequency(KCpu* c) { buf(A(0))->freq = A(1); ret(c, 2, 0); }
static void DSB_Stop(KCpu* c) { DSBuf* b = buf(A(0)); std::lock_guard<std::mutex> lk(g_mu); b->playing = false; ret(c, 1, 0); }
static void DSB_Release(KCpu* c) {
    uint32_t obj = A(0);
    com_release(c); // sets eax / pops
    if (c->eax == 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        DSBuf* b = buf(obj);
        if (b) { b->playing = false; b->size = 0; }
    }
}

// Recording (a microphone, for voice chat): there's none. Create says so (DSERR_NODRIVER), enumerating lists nothing.
static void DirectSoundCaptureCreate(KCpu* c) { if (A(1)) wr32(A(1), 0); ret(c, 3, 0x88780078u); }
static void DirectSoundCaptureEnumerate(KCpu* c) { ret(c, 2, 0); }
// DirectSoundEnumerateA (callback, context): the one output, as Windows lists it: first as the primary driver (no
// GUID), then as a device with a GUID of its own; callback(guid, description, module, context), which says whether to
// go on. Miles (The Witcher) lists them before it opens one; OpenAL Soft (inside GameMaker's runner) only takes the
// ones with a GUID, and plays nothing if there are none.
static void DirectSoundEnumerateA(KCpu* c) {
    if (A(0)) {
        static const uint8_t k_guid[16] = {0x4B, 0x49, 0x4C, 0x4E, 0x53, 0x4E, 0x44, 0x31, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        uint32_t desc = galloc(32), mod = galloc(16), guid = galloc(16);
        gputs(desc, "Primary Sound Driver");
        gputs(mod, "");
        uint32_t go = call_guest(c, A(0), {0, desc, mod, A(1)});
        if (go) {
            memcpy(KMEM + guid, k_guid, 16);
            gputs(desc, "Speakers");
            gputs(mod, "kiln.drv");
            call_guest(c, A(0), {guid, desc, mod, A(1)});
        }
        gfree(desc); gfree(mod); gfree(guid);
    }
    ret(c, 2, 0);
}
// The same with wide strings (FMOD inside Unity asks this way, and gives up on DirectSound when it's missing).
static void DirectSoundEnumerateW(KCpu* c) {
    if (A(0)) {
        static const uint8_t k_guid[16] = {0x4B, 0x49, 0x4C, 0x4E, 0x53, 0x4E, 0x44, 0x31, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        uint32_t desc = galloc(64), mod = galloc(32), guid = galloc(16);
        gputws(desc, u"Primary Sound Driver");
        gputws(mod, u"");
        uint32_t go = call_guest(c, A(0), {0, desc, mod, A(1)});
        if (go) {
            memcpy(KMEM + guid, k_guid, 16);
            gputws(desc, u"Speakers");
            gputws(mod, u"kiln.drv");
            call_guest(c, A(0), {guid, desc, mod, A(1)});
        }
        gfree(desc); gfree(mod); gfree(guid);
    }
    ret(c, 2, 0);
}

#undef A

void register_audio_input() {
    reg_import("dsound.dll", "#11", DirectSoundCreate8);
    reg_import("dsound.dll", "DirectSoundCreate8", DirectSoundCreate8);
    // DirectSoundCreate takes the same arguments; IDirectSound is IDirectSound8 without its last method
    reg_import("dsound.dll", "#1", DirectSoundCreate8);
    reg_import("dsound.dll", "DirectSoundCreate", DirectSoundCreate8);
    reg_import("dsound.dll", "#2", DirectSoundEnumerateA);
    reg_import("dsound.dll", "DirectSoundEnumerateA", DirectSoundEnumerateA);
    reg_import("dsound.dll", "#3", DirectSoundEnumerateW);
    reg_import("dsound.dll", "DirectSoundEnumerateW", DirectSoundEnumerateW);
    for (const char* n : {"#6", "DirectSoundCaptureCreate", "#12", "DirectSoundCaptureCreate8"}) reg_import("dsound.dll", n, DirectSoundCaptureCreate);
    for (const char* n : {"#7", "DirectSoundCaptureEnumerateA", "#8", "DirectSoundCaptureEnumerateW"}) reg_import("dsound.dll", n, DirectSoundCaptureEnumerate);
    g_ds.methods = {{"QueryInterface", 3, DS_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                    {"CreateSoundBuffer", 4, DS_CreateSoundBuffer}, {"GetCaps", 2, DS_GetCaps},
                    {"DuplicateSoundBuffer", 3, DS_DuplicateSoundBuffer}, {"SetCooperativeLevel", 3, nullptr},
                    {"Compact", 1, nullptr}, {"GetSpeakerConfig", 2, DS_GetSpeakerConfig}, {"SetSpeakerConfig", 2, nullptr},
                    {"Initialize", 2, nullptr}, {"VerifyCertification", 2, nullptr}};
    g_dsb.methods = {{"QueryInterface", 3, DSB_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, DSB_Release},
                     {"GetCaps", 2, DSB_GetCaps}, {"GetCurrentPosition", 3, DSB_GetCurrentPosition},
                     {"GetFormat", 4, DSB_GetFormat}, {"GetVolume", 2, DSB_GetVolume}, {"GetPan", 2, DSB_GetPan},
                     {"GetFrequency", 2, DSB_GetFrequency}, {"GetStatus", 2, DSB_GetStatus}, {"Initialize", 3, nullptr},
                     {"Lock", 8, DSB_Lock}, {"Play", 4, DSB_Play}, {"SetCurrentPosition", 2, DSB_SetCurrentPosition},
                     {"SetFormat", 2, DSB_SetFormat}, {"SetVolume", 2, DSB_SetVolume}, {"SetPan", 2, DSB_SetPan},
                     {"SetFrequency", 2, DSB_SetFrequency}, {"Stop", 1, DSB_Stop}, {"Unlock", 5, nullptr},
                     {"Restore", 1, nullptr}, {"SetFX", 4, nullptr}, {"AcquireResources", 4, nullptr},
                     {"GetObjectInPath", 5, nullptr, 0x80004002u},
                     // IDirectSound3DBuffer methods share the object: harmless stubs beyond this point
    };
}

} // namespace krt
