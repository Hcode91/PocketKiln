// PocketKiln runtime - XAudio2 2.7 (the DirectX June 2010 version games create with CoCreateInstance): source
// voices mixed in software into the platform audio output, alongside DirectSound's buffers (rt_dsound.cpp).
// Submix and mastering voices are volumes on the way out. Voice callbacks (buffer start / end, stream end, loop end)
// run on a thread of their own, as XAudio2's do.
// SPDX-License-Identifier: MIT
#include "rt_host.h"
#include "rt_d3d9.h"  // com_addref_obj

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace krt {

#define A(n) arg(c, n)

void audio_add_source(void (*fn)(float* lr, int frames));   // rt_dsound.cpp
void bind_main_thread(KCpu* c);                               // rt_core.cpp

static constexpr int OUT_RATE = 44100;

struct XBuf { uint32_t flags, bytes, data, begin, length, loop_begin, loop_length, loop_count, context; };
struct XVoice {
    uint32_t obj = 0;
    int kind = 0;             // 0 source, 1 submix, 2 mastering
    int channels = 2, rate = 44100, bits = 16, tag = 1, block = 4;
    float volume = 1, ratio = 1;
    float matrix[2][8] = {};  // output gains: [out L/R][input channel]
    bool has_matrix = false;
    uint32_t out = 0;         // the voice it sends to (0: the mastering voice)
    uint32_t callback = 0;    // IXAudio2VoiceCallback
    bool running = false, alive = true;
    std::deque<XBuf> queue;
    double pos = 0;           // frames into the front buffer
    uint32_t loops_done = 0;
    uint64_t played = 0;
    bool started_front = false;
};

static std::mutex g_mu;
static std::vector<XVoice*> g_voices;
static bool g_engine_on = true;
static ComClass g_x2{"IXAudio2", {}}, g_src{"IXAudio2SourceVoice", {}}, g_sub{"IXAudio2SubmixVoice", {}},
    g_master{"IXAudio2MasteringVoice", {}};

// ---------- callbacks: queued by the mixer, run on the callback thread ----------
struct XEvent { uint32_t cb; int slot; uint32_t arg; };   // slot in IXAudio2VoiceCallback's vtable
static std::mutex g_ev_mu;
static std::condition_variable g_ev_cv;
static std::deque<XEvent> g_events;
static void callback_thread() {
    KCpu* c = cpu_new(1u << 20);
    bind_main_thread(c);   // (binds this thread's CPU)
    while (true) {
        XEvent e;
        {
            std::unique_lock<std::mutex> lk(g_ev_mu);
            g_ev_cv.wait(lk, [] { return !g_events.empty(); });
            e = g_events.front();
            g_events.pop_front();
        }
        uint32_t vt = rd32(e.cb), fn = rd32(vt + 4u * (uint32_t)e.slot);
        if (!fn) continue;
        if (e.slot <= 1) call_guest(c, fn, {e.cb, e.arg});   // OnVoiceProcessingPassStart(bytes) / ...PassEnd()
        else if (e.slot == 2) call_guest(c, fn, {e.cb});     // OnStreamEnd()
        else call_guest(c, fn, {e.cb, e.arg});               // OnBufferStart / OnBufferEnd / OnLoopEnd (context)
    }
}
static void post(uint32_t cb, int slot, uint32_t a) {
    if (!cb) return;
    std::lock_guard<std::mutex> lk(g_ev_mu);
    g_events.push_back({cb, slot, a});
    g_ev_cv.notify_one();
}
enum { CB_PASS_START = 0, CB_PASS_END = 1, CB_STREAM_END = 2, CB_BUFFER_START = 3, CB_BUFFER_END = 4, CB_LOOP_END = 5 };

static float sample(const XVoice* v, uint32_t data, uint32_t frame, int ch) {
    if (v->tag == 3) { float f; uint32_t u = rd32(data + (frame * v->channels + ch) * 4); memcpy(&f, &u, 4); return f; }
    if (v->bits == 8) return ((int)rd8(data + frame * v->channels + ch) - 128) / 128.0f;
    return (int16_t)rd16(data + (frame * v->channels + ch) * 2) / 32768.0f;
}
// the volume on the way out: the voice's own and every submix / mastering voice it goes through
static float chain_gain(const XVoice* v) {
    float g = v->volume;
    uint32_t o = v->out;
    for (int depth = 0; o && depth < 8; ++depth) {
        XVoice* w = nullptr;
        for (XVoice* x : g_voices) if (x->obj == o) { w = x; break; }
        if (!w) break;
        g *= w->volume;
        o = w->out;
    }
    for (XVoice* x : g_voices) if (x->kind == 2 && x->alive) { g *= x->volume; break; }
    return g;
}

static void mix(float* lr, int frames) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_engine_on) return;
    for (XVoice* v : g_voices) {
        if (v->kind != 0 || !v->running || !v->alive || v->queue.empty()) continue;
        float gain = chain_gain(v);
        double step = (double)v->rate * v->ratio / OUT_RATE;
        for (int k = 0; k < frames && !v->queue.empty(); ++k) {
            XBuf& b = v->queue.front();
            uint32_t total = v->block ? b.bytes / (uint32_t)v->block : 0;
            uint32_t first = b.begin, end = b.length ? std::min(total, b.begin + b.length) : total;
            if (!v->started_front) { v->started_front = true; post(v->callback, CB_BUFFER_START, b.context); if (v->pos < first) v->pos = first; }
            uint32_t fi = (uint32_t)v->pos;
            uint32_t loop_end = b.loop_length ? b.loop_begin + b.loop_length : end;
            if (b.loop_count && fi >= loop_end && (b.loop_count == 255 || v->loops_done < b.loop_count)) {
                v->pos -= (double)(loop_end - b.loop_begin);
                v->loops_done++;
                post(v->callback, CB_LOOP_END, b.context);
                fi = (uint32_t)v->pos;
            }
            if (fi >= end) {
                uint32_t ctx = b.context;
                bool eos = (b.flags & 0x40) != 0;   // XAUDIO2_END_OF_STREAM
                v->queue.pop_front();
                v->pos = 0; v->loops_done = 0; v->started_front = false;
                post(v->callback, CB_BUFFER_END, ctx);
                if (eos) post(v->callback, CB_STREAM_END, 0);
                --k;
                continue;
            }
            float l, r;
            if (v->has_matrix) {
                l = r = 0;
                for (int ch = 0; ch < v->channels && ch < 8; ++ch) {
                    float s = sample(v, b.data, fi, ch);
                    l += s * v->matrix[0][ch];
                    r += s * v->matrix[1][ch];
                }
            } else if (v->channels == 1) {
                l = r = sample(v, b.data, fi, 0);
            } else {
                l = sample(v, b.data, fi, 0);
                r = sample(v, b.data, fi, 1);
            }
            lr[2 * k] += l * gain;
            lr[2 * k + 1] += r * gain;
            v->pos += step;
            v->played++;
        }
    }
}

static XVoice* voice(uint32_t obj) { return (XVoice*)com_host(obj); }
static XVoice* new_voice(int kind, ComClass& cls) {
    XVoice* v = new XVoice();
    v->kind = kind;
    v->obj = com_new(cls, v);
    std::lock_guard<std::mutex> lk(g_mu);
    g_voices.push_back(v);
    return v;
}
static uint32_t first_send(uint32_t sends) {   // XAUDIO2_VOICE_SENDS { count, XAUDIO2_SEND_DESCRIPTOR* { flags, voice } }
    if (!sends || !rd32(sends) || !rd32(sends + 4)) return 0;
    return rd32(rd32(sends + 4) + 4);
}

// ---------- IXAudio2 ----------
static void X2_QueryInterface(KCpu* c) {
    com_addref_obj(A(0));
    wr32(A(2), A(0));
    ret(c, 3, 0);
}
static void X2_GetDeviceCount(KCpu* c) { wr32(A(1), 1); ret(c, 2, 0); }
static void X2_GetDeviceDetails(KCpu* c) {   // XAUDIO2_DEVICE_DETAILS: DeviceID[256], DisplayName[256], Role, WAVEFORMATEXTENSIBLE
    uint32_t d = A(2);
    memset(KMEM + d, 0, 1024 + 4 + 40);
    const char* name = "Speakers";
    for (int i = 0; name[i]; ++i) { wr16(d + 2u * i, (uint8_t)name[i]); wr16(d + 512 + 2u * i, (uint8_t)name[i]); }
    wr32(d + 1024, 0xF);   // GlobalDefaultDevice
    uint32_t f = d + 1028;
    wr16(f, 0xFFFE); wr16(f + 2, 2); wr32(f + 4, OUT_RATE); wr32(f + 8, OUT_RATE * 4); wr16(f + 12, 4); wr16(f + 14, 16);
    wr16(f + 16, 22); wr16(f + 18, 16); wr32(f + 20, 3);   // valid bits, front left | front right
    // KSDATAFORMAT_SUBTYPE_PCM
    static const uint8_t pcm[16] = {1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71};
    memcpy(KMEM + f + 24, pcm, 16);
    ret(c, 3, 0);
}
static void X2_CreateSourceVoice(KCpu* c) {
    uint32_t pp = A(1), wfx = A(2);
    XVoice* v = new_voice(0, g_src);
    v->tag = rd16(wfx);
    v->channels = rd16(wfx + 2);
    v->rate = (int)rd32(wfx + 4);
    v->block = rd16(wfx + 12);
    v->bits = rd16(wfx + 14);
    if (v->tag == 0xFFFE) v->tag = rd16(wfx + 24) == 3 ? 3 : 1;   // WAVEFORMATEXTENSIBLE: its subformat's tag
    if (!v->block) v->block = v->channels * v->bits / 8;
    v->callback = A(5);
    v->out = first_send(A(6));
    static int told;
    if (told++ < 6) log("xaudio2: source voice %u ch %u Hz %u bits (tag %u)%s", v->channels, v->rate, v->bits, v->tag, v->callback ? ", with callbacks" : "");
    if (v->tag != 1 && v->tag != 3) log("xaudio2: format %u isn't played", v->tag);
    if (v->callback) {
        static std::once_flag once;
        std::call_once(once, [] { std::thread(callback_thread).detach(); });
    }
    wr32(pp, v->obj);
    ret(c, 8, 0);
}
static void X2_CreateSubmixVoice(KCpu* c) {
    XVoice* v = new_voice(1, g_sub);
    v->channels = (int)A(2);
    v->rate = (int)A(3);
    v->out = first_send(A(6));
    wr32(A(1), v->obj);
    ret(c, 8, 0);
}
static void X2_CreateMasteringVoice(KCpu* c) {
    XVoice* v = new_voice(2, g_master);
    v->channels = 2;
    v->rate = OUT_RATE;
    wr32(A(1), v->obj);
    static bool on;
    if (!on) { on = true; audio_add_source(mix); log("xaudio2: mastering voice, mixing into the audio output"); }
    ret(c, 7, 0);
}
static void X2_StartEngine(KCpu* c) { { std::lock_guard<std::mutex> lk(g_mu); g_engine_on = true; } ret(c, 1, 0); }
static void X2_StopEngine(KCpu* c) { { std::lock_guard<std::mutex> lk(g_mu); g_engine_on = false; } ret(c, 1, 0); }
static void X2_GetPerformanceData(KCpu* c) { memset(KMEM + A(1), 0, 64); ret(c, 2, 0); }

// ---------- IXAudio2Voice (no IUnknown: the vtable starts with GetVoiceDetails) ----------
static void V_GetVoiceDetails(KCpu* c) {   // XAUDIO2_VOICE_DETAILS { CreationFlags, InputChannels, InputSampleRate }
    XVoice* v = voice(A(0));
    wr32(A(1), 0); wr32(A(1) + 4, (uint32_t)v->channels); wr32(A(1) + 8, (uint32_t)v->rate);
    ret(c, 2, 0);
}
static void V_SetOutputVoices(KCpu* c) { std::lock_guard<std::mutex> lk(g_mu); voice(A(0))->out = first_send(A(1)); ret(c, 2, 0); }
static void V_SetVolume(KCpu* c) { std::lock_guard<std::mutex> lk(g_mu); voice(A(0))->volume = argf(c, 1); ret(c, 3, 0); }
static void V_GetVolume(KCpu* c) { float f = voice(A(0))->volume; uint32_t u; memcpy(&u, &f, 4); wr32(A(1), u); ret(c, 2, 0); }
static void V_SetChannelVolumes(KCpu* c) {   // (channels, float*): kept as the output matrix's diagonal
    XVoice* v = voice(A(0));
    uint32_t n = A(1), p = A(2);
    std::lock_guard<std::mutex> lk(g_mu);
    if (v->kind == 0 && n >= 1) {
        for (int o = 0; o < 2; ++o) for (int i = 0; i < 8; ++i) v->matrix[o][i] = 0;
        for (uint32_t i = 0; i < n && i < 2; ++i) { float f; uint32_t u = rd32(p + 4 * i); memcpy(&f, &u, 4); v->matrix[i][i] = f; }
        if (n == 1) v->matrix[1][0] = v->matrix[0][0];
        v->has_matrix = true;
    }
    ret(c, 4, 0);
}
static void V_GetChannelVolumes(KCpu* c) {
    for (uint32_t i = 0; i < A(1); ++i) wr32(A(2) + 4 * i, 0x3F800000u);
    ret(c, 3, 0);
}
static void V_SetOutputMatrix(KCpu* c) {   // (destination, source channels, destination channels, float* [dst][src])
    XVoice* v = voice(A(0));
    uint32_t src = A(2), dst = A(3), m = A(4);
    std::lock_guard<std::mutex> lk(g_mu);
    if (v->kind == 0 && m && src <= 8) {
        for (int o = 0; o < 2; ++o)
            for (uint32_t i = 0; i < src; ++i) {
                float f = 0;
                if ((uint32_t)o < dst) { uint32_t u = rd32(m + 4 * ((uint32_t)o * src + i)); memcpy(&f, &u, 4); }
                if (dst == 1 && o == 1) { uint32_t u = rd32(m + 4 * i); memcpy(&f, &u, 4); }
                v->matrix[o][i] = f;
            }
        v->has_matrix = true;
    }
    ret(c, 6, 0);
}
static void V_GetOutputMatrix(KCpu* c) {
    uint32_t src = A(2), dst = A(3), m = A(4);
    for (uint32_t i = 0; i < src * dst; ++i) wr32(m + 4 * i, i % (src + 1) == 0 ? 0x3F800000u : 0);
    ret(c, 5, 0);
}
static void V_DestroyVoice(KCpu* c) {
    XVoice* v = voice(A(0));
    std::lock_guard<std::mutex> lk(g_mu);
    if (v) { v->alive = false; v->running = false; v->queue.clear(); v->callback = 0; }
    ret(c, 1, 0);
}

// ---------- IXAudio2SourceVoice ----------
static void S_Start(KCpu* c) { std::lock_guard<std::mutex> lk(g_mu); voice(A(0))->running = true; ret(c, 3, 0); }
static void S_Stop(KCpu* c) { std::lock_guard<std::mutex> lk(g_mu); voice(A(0))->running = false; ret(c, 3, 0); }
static void S_SubmitSourceBuffer(KCpu* c) {
    XVoice* v = voice(A(0));
    uint32_t p = A(1);
    XBuf b{rd32(p), rd32(p + 4), rd32(p + 8), rd32(p + 12), rd32(p + 16), rd32(p + 20), rd32(p + 24), rd32(p + 28), rd32(p + 32)};
    std::lock_guard<std::mutex> lk(g_mu);
    if (v->queue.size() >= 64) { ret(c, 3, 0x88960001u); return; }   // XAUDIO2_E_INVALID_CALL: the queue is full
    v->queue.push_back(b);
    ret(c, 3, 0);
}
static void S_FlushSourceBuffers(KCpu* c) {
    XVoice* v = voice(A(0));
    std::lock_guard<std::mutex> lk(g_mu);
    while (!v->queue.empty()) {
        if (v->running && v->started_front) { /* the playing buffer stays, as XAudio2 keeps it */ }
        post(v->callback, CB_BUFFER_END, v->queue.front().context);
        v->queue.pop_front();
    }
    v->pos = 0; v->started_front = false;
    ret(c, 1, 0);
}
static void S_ExitLoop(KCpu* c) { std::lock_guard<std::mutex> lk(g_mu); XVoice* v = voice(A(0)); if (!v->queue.empty()) v->queue.front().loop_count = 0; ret(c, 2, 0); }
static void S_GetState(KCpu* c) {   // XAUDIO2_VOICE_STATE (2.7) { pCurrentBufferContext, BuffersQueued, SamplesPlayed (64-bit) }
    XVoice* v = voice(A(0));
    uint32_t s = A(1);
    std::lock_guard<std::mutex> lk(g_mu);
    wr32(s, v->queue.empty() ? 0 : v->queue.front().context);
    wr32(s + 4, (uint32_t)v->queue.size());
    wr32(s + 8, (uint32_t)v->played);
    wr32(s + 12, (uint32_t)(v->played >> 32));
    ret(c, 2, 0);
}
static void S_SetFrequencyRatio(KCpu* c) { std::lock_guard<std::mutex> lk(g_mu); voice(A(0))->ratio = std::clamp(argf(c, 1), 0.0005f, 1024.0f); ret(c, 3, 0); }
static void S_GetFrequencyRatio(KCpu* c) { float f = voice(A(0))->ratio; uint32_t u; memcpy(&u, &f, 4); wr32(A(1), u); ret(c, 2, 0); }
static void S_SetSourceSampleRate(KCpu* c) { std::lock_guard<std::mutex> lk(g_mu); voice(A(0))->rate = (int)A(1); ret(c, 2, 0); }

// CoCreateInstance(CLSID_XAudio2 2.7 {5a508685-...}, ...): the engine object
bool xaudio2_create(uint32_t clsid, uint32_t out) {
    if (rd32(clsid) != 0x5a508685u && rd32(clsid) != 0xdb05ea35u) return false;
    wr32(out, com_new(g_x2, nullptr));
    log("xaudio2: the XAudio2 2.7 engine");
    return true;
}

#undef A

void register_xaudio2() {
    g_x2.methods = {{"QueryInterface", 3, X2_QueryInterface}, {"AddRef", 1, com_addref}, {"Release", 1, com_release},
                    {"GetDeviceCount", 2, X2_GetDeviceCount}, {"GetDeviceDetails", 3, X2_GetDeviceDetails},
                    {"Initialize", 3, nullptr}, {"RegisterForCallbacks", 2, nullptr}, {"UnregisterForCallbacks", 2, nullptr},
                    {"CreateSourceVoice", 8, X2_CreateSourceVoice}, {"CreateSubmixVoice", 8, X2_CreateSubmixVoice},
                    {"CreateMasteringVoice", 7, X2_CreateMasteringVoice}, {"StartEngine", 1, X2_StartEngine},
                    {"StopEngine", 1, X2_StopEngine}, {"CommitChanges", 2, nullptr},
                    {"GetPerformanceData", 2, X2_GetPerformanceData}, {"SetDebugConfiguration", 3, nullptr}};
    std::vector<ComMethod> voice_methods = {
        {"GetVoiceDetails", 2, V_GetVoiceDetails}, {"SetOutputVoices", 2, V_SetOutputVoices}, {"SetEffectChain", 2, nullptr},
        {"EnableEffect", 3, nullptr}, {"DisableEffect", 3, nullptr}, {"GetEffectState", 3, nullptr},
        {"SetEffectParameters", 5, nullptr}, {"GetEffectParameters", 4, nullptr}, {"SetFilterParameters", 3, nullptr},
        {"GetFilterParameters", 2, nullptr}, {"SetOutputFilterParameters", 4, nullptr}, {"GetOutputFilterParameters", 3, nullptr},
        {"SetVolume", 3, V_SetVolume}, {"GetVolume", 2, V_GetVolume}, {"SetChannelVolumes", 4, V_SetChannelVolumes},
        {"GetChannelVolumes", 3, V_GetChannelVolumes}, {"SetOutputMatrix", 6, V_SetOutputMatrix},
        {"GetOutputMatrix", 5, V_GetOutputMatrix}, {"DestroyVoice", 1, V_DestroyVoice}};
    g_sub.methods = voice_methods;
    g_master.methods = voice_methods;
    g_src.methods = voice_methods;
    for (ComMethod m : std::vector<ComMethod>{{"Start", 3, S_Start}, {"Stop", 3, S_Stop}, {"SubmitSourceBuffer", 3, S_SubmitSourceBuffer},
                                              {"FlushSourceBuffers", 1, S_FlushSourceBuffers}, {"Discontinuity", 1, nullptr},
                                              {"ExitLoop", 2, S_ExitLoop}, {"GetState", 2, S_GetState},
                                              {"SetFrequencyRatio", 3, S_SetFrequencyRatio}, {"GetFrequencyRatio", 2, S_GetFrequencyRatio},
                                              {"SetSourceSampleRate", 2, S_SetSourceSampleRate}})
        g_src.methods.push_back(m);
}

} // namespace krt
