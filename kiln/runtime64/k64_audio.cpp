// PocketKiln 64-bit runtime - WASAPI (the Windows audio session API) on the platform's audio output: one render
// device, 44.1 kHz stereo, shared mode, the game's samples converted to 16-bit as they're released.
// SPDX-License-Identifier: MIT
#include "k64_host.h"
#include "platform.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>

namespace k64 {

void event_set(uint64_t handle);

#define A(n) arg(c, n)
#define A32(n) ((uint64_t)(uint32_t)arg(c, n))
#define FN(name) static void name(K64* c)

static constexpr uint64_t S_OK = 0, S_FALSE = 1, E_NOINTERFACE = 0x80004002u, E_NOTIMPL = 0x80004001u;
static constexpr uint32_t RATE = 44100;

struct AudioClient {
    uint32_t channels = 2, bits = 32, frames = 0;   // buffer size in frames
    bool is_float = true;
    bool started = false, inited = false;
    uint64_t event = 0;
    std::vector<uint8_t> scratch;
    std::thread ticker;
    std::atomic<bool> run{false};
};
static AudioClient g_client;
static uint64_t g_enum = 0, g_device = 0, g_client_com = 0, g_render = 0, vt_enum, vt_dev, vt_client, vt_render;

static void addref(uint64_t o) { ++((ComObj*)(uintptr_t)o)->refs; }
static void Rel(K64* c) { ret(c, com_release(A(0))); }   // these objects live for the whole game

// a WAVEFORMATEXTENSIBLE describing float stereo at RATE
static uint64_t mix_format() {
    uint64_t f = vmalloc(40);
    w16(f, 0xFFFE); w16(f + 2, 2); w32(f + 4, RATE); w32(f + 8, RATE * 8); w16(f + 12, 8); w16(f + 14, 32); w16(f + 16, 22);
    w16(f + 18, 32); w32(f + 20, 3);
    static const uint8_t ieee_float[16] = {3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
    std::memcpy((void*)(uintptr_t)(f + 24), ieee_float, 16);
    return f;
}
static void parse_format(uint64_t f, AudioClient& a) {
    a.channels = m16(f + 2);
    a.bits = m16(f + 14);
    uint16_t tag = m16(f);
    a.is_float = tag == 3 || (tag == 0xFFFE && m16(f + 16) >= 22 && m8(f + 24) == 3);
}

// ---------------------------------------------------------------- IMMDeviceEnumerator / IMMDevice
static void qi_generic(K64* c, std::initializer_list<uint32_t> ok) {
    uint32_t d1 = m32(A(1));
    for (uint32_t k : ok)
        if (d1 == k || d1 == 0) { addref(A(0)); w64(A(2), A(0)); ret(c, S_OK); return; }
    w64(A(2), 0);
    ret(c, E_NOINTERFACE);
}
FN(Enum_QI) { qi_generic(c, {0xA95664D2}); }
FN(Enum_GetDefaultAudioEndpoint) {
    if (A32(1) != 0) { w64(A(3), 0); ret(c, 0x80070490u); return; }   // capture: no microphone (E_NOTFOUND)
    addref(g_device);
    w64(A(3), g_device);
    ret(c, S_OK);
}
FN(Enum_EnumAudioEndpoints) { w64(A(3), 0); ret(c, E_NOTIMPL); }
FN(Enum_Register) { ret(c, S_OK); }
FN(Dev_QI) { qi_generic(c, {0xD666063F}); }
FN(Dev_Activate) {
    uint32_t d1 = m32(A(1));
    if (d1 != 0x1CB9AD4C && d1 != 0x726778CD && d1 != 0x7ED4EE07) {   // IAudioClient, 2, 3
        log("IMMDevice::Activate for an interface that isn't supported: {%08x-...}", d1);
        w64(A(4), 0);
        ret(c, E_NOINTERFACE);
        return;
    }
    addref(g_client_com);
    w64(A(4), g_client_com);
    ret(c, S_OK);
}
FN(Dev_GetId) { uint64_t s = vmalloc(64); put_wstr(s, 32, u"{0.0.0.00000000}.{pocketkiln}"); w64(A(1), s); ret(c, S_OK); }
FN(Dev_GetState) { w32(A(1), 1); ret(c, S_OK); }

// ---------------------------------------------------------------- IAudioClient
FN(Cl_QI) { qi_generic(c, {0x1CB9AD4C, 0x726778CD, 0x7ED4EE07}); }
FN(Cl_Initialize) {
    AudioClient& a = g_client;
    int64_t dur = (int64_t)A(3);   // 100 ns units
    parse_format(A(5), a);
    if (dur <= 0) dur = 400000;   // 40 ms
    a.frames = (uint32_t)std::max<int64_t>(RATE / 50, dur * RATE / 10000000);
    a.scratch.assign((size_t)a.frames * a.channels * (a.bits / 8), 0);
    a.inited = true;
    kplat::audio_init(RATE);
    log("audio: %u Hz, %u channels, %u-bit %s, %u frame buffer", RATE, a.channels, a.bits, a.is_float ? "float" : "int", a.frames);
    ret(c, S_OK);
}
FN(Cl_GetBufferSize) { w32(A(1), g_client.frames); ret(c, S_OK); }
FN(Cl_GetStreamLatency) { w64(A(1), 100000); ret(c, S_OK); }
FN(Cl_GetCurrentPadding) {
    int q = kplat::audio_queued_frames();
    w32(A(1), (uint32_t)std::clamp(q, 0, (int)g_client.frames));
    ret(c, S_OK);
}
FN(Cl_IsFormatSupported) {
    uint64_t f = A(2);
    bool ok = m32(f + 4) == RATE && m16(f + 2) == 2 && (m16(f + 14) == 32 || m16(f + 14) == 16);
    if (A(3)) w64(A(3), ok ? 0 : mix_format());
    ret(c, ok ? S_OK : S_FALSE);
}
FN(Cl_GetMixFormat) { w64(A(1), mix_format()); ret(c, S_OK); }
FN(Cl_GetDevicePeriod) { if (A(1)) w64(A(1), 100000); if (A(2)) w64(A(2), 30000); ret(c, S_OK); }
FN(Cl_Start) {
    AudioClient& a = g_client;
    if (a.started) { ret(c, S_OK); return; }
    a.started = true;
    a.run = true;
    // event-driven clients wait for this each period
    a.ticker = std::thread([] {
        while (g_client.run) {
            if (g_client.event) event_set(g_client.event);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    ret(c, S_OK);
}
FN(Cl_Stop) {
    AudioClient& a = g_client;
    a.run = false;
    if (a.ticker.joinable()) a.ticker.join();
    a.started = false;
    ret(c, S_OK);
}
FN(Cl_Reset) { ret(c, S_OK); }
FN(Cl_SetEventHandle) { g_client.event = A(1); ret(c, S_OK); }
FN(Cl_GetService) {
    uint32_t d1 = m32(A(1));
    if (d1 == 0xF294ACFC) { addref(g_render); w64(A(2), g_render); ret(c, S_OK); return; }   // IAudioRenderClient
    log("IAudioClient::GetService for an interface that isn't supported: {%08x-...}", d1);
    w64(A(2), 0);
    ret(c, E_NOINTERFACE);
}
FN(Cl_IsOffloadCapable) { if (A(2)) w32(A(2), 0); ret(c, S_OK); }

// ---------------------------------------------------------------- IAudioRenderClient
FN(Rc_QI) { qi_generic(c, {0xF294ACFC}); }
FN(Rc_GetBuffer) {
    uint32_t n = (uint32_t)A(1);
    AudioClient& a = g_client;
    size_t need = (size_t)n * a.channels * (a.bits / 8);
    if (need > a.scratch.size()) a.scratch.resize(need);
    w64(A(2), (uint64_t)(uintptr_t)a.scratch.data());
    ret(c, S_OK);
}
FN(Rc_ReleaseBuffer) {
    uint32_t n = (uint32_t)A(1), flags = (uint32_t)A(2);
    AudioClient& a = g_client;
    static std::vector<int16_t> out;
    out.assign((size_t)n * 2, 0);
    if (!(flags & 2)) {   // AUDCLNT_BUFFERFLAGS_SILENT
        for (uint32_t f = 0; f < n; ++f)
            for (uint32_t ch = 0; ch < 2; ++ch) {
                uint32_t sc = std::min(ch, a.channels - 1);
                size_t i = (size_t)f * a.channels + sc;
                int v;
                if (a.is_float && a.bits == 32) {
                    float s = ((const float*)a.scratch.data())[i];
                    v = (int)std::lrint(std::clamp(s, -1.0f, 1.0f) * 32767.0f);
                } else if (a.bits == 16) v = ((const int16_t*)a.scratch.data())[i];
                else v = ((const int32_t*)a.scratch.data())[i] >> 16;
                out[(size_t)f * 2 + ch] = (int16_t)v;
            }
    }
    kplat::audio_write(out.data(), (int)n);
    ret(c, S_OK);
}

static void setup() {
    if (g_enum) return;
    auto vt = [](const char* iface, std::initializer_list<std::pair<const char*, HostFn>> m) { return com_vtable(iface, m); };
    vt_enum = vt("IMMDeviceEnumerator", {{"QueryInterface", Enum_QI}, {"AddRef", com_addref}, {"Release", Rel},
        {"EnumAudioEndpoints", Enum_EnumAudioEndpoints}, {"GetDefaultAudioEndpoint", Enum_GetDefaultAudioEndpoint},
        {"GetDevice", nullptr}, {"RegisterEndpointNotificationCallback", Enum_Register},
        {"UnregisterEndpointNotificationCallback", Enum_Register}});
    vt_dev = vt("IMMDevice", {{"QueryInterface", Dev_QI}, {"AddRef", com_addref}, {"Release", Rel}, {"Activate", Dev_Activate},
        {"OpenPropertyStore", nullptr}, {"GetId", Dev_GetId}, {"GetState", Dev_GetState}});
    vt_client = vt("IAudioClient", {{"QueryInterface", Cl_QI}, {"AddRef", com_addref}, {"Release", Rel},
        {"Initialize", Cl_Initialize}, {"GetBufferSize", Cl_GetBufferSize}, {"GetStreamLatency", Cl_GetStreamLatency},
        {"GetCurrentPadding", Cl_GetCurrentPadding}, {"IsFormatSupported", Cl_IsFormatSupported}, {"GetMixFormat", Cl_GetMixFormat},
        {"GetDevicePeriod", Cl_GetDevicePeriod}, {"Start", Cl_Start}, {"Stop", Cl_Stop}, {"Reset", Cl_Reset},
        {"SetEventHandle", Cl_SetEventHandle}, {"GetService", Cl_GetService}, {"IsOffloadCapable", Cl_IsOffloadCapable},
        {"SetClientProperties", [](K64* c) { ret(c, S_OK); }}, {"GetBufferSizeLimits", nullptr},
        {"GetSharedModeEnginePeriod", nullptr}, {"GetCurrentSharedModeEnginePeriod", nullptr},
        {"InitializeSharedAudioStream", nullptr}});
    vt_render = vt("IAudioRenderClient", {{"QueryInterface", Rc_QI}, {"AddRef", com_addref}, {"Release", Rel},
        {"GetBuffer", Rc_GetBuffer}, {"ReleaseBuffer", Rc_ReleaseBuffer}});
    g_enum = com_new(vt_enum, nullptr);
    g_device = com_new(vt_dev, nullptr);
    g_client_com = com_new(vt_client, nullptr);
    g_render = com_new(vt_render, nullptr);
}

// CoCreateInstance(CLSID_MMDeviceEnumerator) lands here
uint64_t audio_device_enumerator() {
    setup();
    addref(g_enum);
    return g_enum;
}

} // namespace k64
