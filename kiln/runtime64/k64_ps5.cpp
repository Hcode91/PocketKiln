// PocketKiln 64-bit runtime - PS5 system functions (libkernel, libc internals, libScePad, ...), written for PocketKiln.
// Games call them by NID: the first 8 bytes of SHA-1(name + a fixed suffix), little-endian, in a base64 alphabet.
// Each function is registered by its name here and its NID worked out at start-up. Arguments come in the SysV order:
// rdi, rsi, rdx, rcx, r8, r9 (pa() below).
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace k64 {

void reg_ps5(const char* lib, const char* nid, HostFn fn);   // k64_core.cpp
uint64_t ps5_proc_param();

namespace {

// ---- NIDs
std::string sha1_nid(const std::string& name) {
    static const uint8_t suffix[16] = {0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1, 0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30};
    std::string msg = name + std::string((const char*)suffix, 16);
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint64_t bits = (uint64_t)msg.size() * 8;
    msg += (char)0x80;
    while (msg.size() % 64 != 56) msg += (char)0;
    for (int i = 7; i >= 0; --i) msg += (char)(bits >> (8 * i));
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t blk = 0; blk < msg.size(); blk += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t)(uint8_t)msg[blk + 4 * i] << 24 | (uint32_t)(uint8_t)msg[blk + 4 * i + 1] << 16 |
                   (uint32_t)(uint8_t)msg[blk + 4 * i + 2] << 8 | (uint8_t)msg[blk + 4 * i + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    // the digest's first 8 bytes as a little-endian number, written most significant 6 bits first
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    std::string out;
    for (int i = 0; i < 10; ++i) out += b64[(v >> (58 - 6 * i)) & 63];
    out += b64[(v << 2) & 63];
    return out;
}

void reg(const char* lib, const char* name, HostFn fn) { reg_ps5(lib, sha1_nid(name).c_str(), fn); }

inline uint64_t pa(K64* c, int n) {   // SysV argument n
    static const int r[6] = {7, 6, 2, 1, 8, 9};
    return n < 6 ? c->r[r[n]] : m64(c->r[4] + 8 + 8 * (n - 6));
}

constexpr int32_t SCE_OK = 0;

// ---- libkernel: process, time
void sceKernelGetProcParam(K64* c) { ret(c, ps5_proc_param()); }
void sceKernelUsleep(K64* c) { usleep((useconds_t)pa(c, 0)); ret(c, SCE_OK); }
void sceKernelGetProcessTime(K64* c) {   // microseconds
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ret(c, (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000);
}
void sceKernelReadTsc(K64* c) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ret(c, (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec);
}
void sceKernelGetTscFrequency(K64* c) { ret(c, 1000000000ull); }   // sceKernelReadTsc counts nanoseconds
void sceKernelGetProcessTimeCounter(K64* c) { sceKernelReadTsc(c); }
void sceKernelGetProcessTimeCounterFrequency(K64* c) { ret(c, 1000000000ull); }

}  // namespace

void register_ps5() {
    // NIDs worked out here must match the games': a known one checks the hash
    if (sha1_nid("printf") != "hcuQgD53UxM") fatal("PS5 NID computation is wrong (%s)", sha1_nid("printf").c_str());
    reg("libkernel", "sceKernelGetProcParam", sceKernelGetProcParam);
    reg("libkernel", "sceKernelUsleep", sceKernelUsleep);
    reg("libkernel", "sceKernelGetProcessTime", sceKernelGetProcessTime);
    reg("libkernel", "sceKernelReadTsc", sceKernelReadTsc);
    reg("libkernel", "sceKernelGetTscFrequency", sceKernelGetTscFrequency);
    reg("libkernel", "sceKernelGetProcessTimeCounter", sceKernelGetProcessTimeCounter);
    reg("libkernel", "sceKernelGetProcessTimeCounterFrequency", sceKernelGetProcessTimeCounterFrequency);
}

}  // namespace k64
