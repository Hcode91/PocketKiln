// PocketKiln iPhone runtime - Apple Lossless (ALAC) packets to 16-bit PCM, with Apple's decoder (third_party/alac)
// SPDX-License-Identifier: MIT
#include "../../third_party/alac/ALACDecoder.h"
#include "../../third_party/alac/ALACBitUtilities.h"
#include <cstdint>
#include <cstdlib>
#include <cstring>

struct AlacDec { ALACDecoder d; uint32_t frames = 4096, ch = 2, bits = 16, rate = 44100; uint8_t* tmp = nullptr; };

// the magic cookie: ALACSpecificConfig, alone or inside 'frma' / 'alac' atoms (ALACDecoder::Init skips them)
extern "C" void* alac_open(const uint8_t* cookie, int len, int* rate, int* channels) {
    AlacDec* a = new AlacDec();
    if (a->d.Init((void*)cookie, (uint32_t)len) != 0) { delete a; return nullptr; }
    a->frames = a->d.mConfig.frameLength ? a->d.mConfig.frameLength : 4096;
    a->ch = a->d.mConfig.numChannels ? a->d.mConfig.numChannels : 2;
    a->bits = a->d.mConfig.bitDepth ? a->d.mConfig.bitDepth : 16;
    a->rate = a->d.mConfig.sampleRate ? a->d.mConfig.sampleRate : 44100;
    a->tmp = (uint8_t*)malloc((size_t)a->frames * a->ch * 4);
    if (rate) *rate = (int)a->rate;
    if (channels) *channels = (int)a->ch;
    return a;
}
// one packet; returns the samples written (frames x channels, interleaved)
extern "C" int alac_decode(void* p, const uint8_t* pkt, int len, int16_t* out, int max_samples) {
    AlacDec* a = (AlacDec*)p;
    BitBuffer bits;
    BitBufferInit(&bits, (uint8_t*)pkt, (uint32_t)len);
    uint32_t got = 0;
    if (a->d.Decode(&bits, a->tmp, a->frames, a->ch, &got) != 0) return 0;
    uint32_t n = got * a->ch;
    if ((int)n > max_samples) n = (uint32_t)max_samples;
    if (a->bits == 16) memcpy(out, a->tmp, (size_t)n * 2);
    else if (a->bits == 20 || a->bits == 24) for (uint32_t i = 0; i < n; i++) out[i] = (int16_t)(a->tmp[3 * i + 1] | (a->tmp[3 * i + 2] << 8));
    else if (a->bits == 32) for (uint32_t i = 0; i < n; i++) { int32_t v; memcpy(&v, a->tmp + 4 * i, 4); out[i] = (int16_t)(v >> 16); }
    return (int)n;
}
extern "C" void alac_close(void* p) {
    AlacDec* a = (AlacDec*)p;
    free(a->tmp);
    delete a;
}
