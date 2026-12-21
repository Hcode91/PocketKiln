// PocketKiln PS2 runtime - the IPU: the EE's MPEG-1/2 macroblock decoder (BDEC, VDEC, FDEC, SETIQ, SETVQ, CSC, PACK,
// SETTH, BCLR), fed by DMA channel 4 (to the IPU) and emptied by channel 3 (from the IPU). Movies (Sofdec .SFD) use it.
// Written from the MPEG-2 standard's tables (ISO/IEC 13818-2 annex B) and the IPU's register layout.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

namespace ps2 {

uint64_t g_ns_ipu = 0;

// DMA glue (ee_hw.cpp)
bool dma_ipu_pull(uint8_t* qw);          // one quadword from channel 4, if it has one
bool dma_ipu_push(const uint8_t* qw);    // one quadword to channel 3, if it's running

namespace {

// ---- variable-length codes ----
struct Vlc { const char* code; int v; };
struct VlcTable {
    // looked up by the next 16 bits: codes that start with five zeros (up to 16 bits long) in one table by all of
    // them, the rest (up to 10 bits) in another by the first 10
    struct Hit { int16_t len = 0; int16_t v = 0; };
    Hit low[2048], high[1024];
    VlcTable(std::initializer_list<Vlc> l) {
        for (auto& x : l) {
            uint32_t b = 0;
            int n = 0;
            for (const char* p = x.code; *p; ++p) if (*p == '0' || *p == '1') { b = b << 1 | (uint32_t)(*p - '0'); ++n; }
            uint32_t from = b << (16 - n), to = from + (1u << (16 - n));
            for (uint32_t w = from; w < to; ++w) {
                if (w < 2048) low[w] = {(int16_t)n, (int16_t)x.v};
                else high[w >> 6] = {(int16_t)n, (int16_t)x.v};
            }
        }
    }
    Hit find(uint32_t w) const { return w < 2048 ? low[w] : high[w >> 6]; }
};

// B-1 macroblock_address_increment (34: stuffing, 35: escape)
const VlcTable T_MBAI = {
    {"1", 1}, {"011", 2}, {"010", 3}, {"0011", 4}, {"0010", 5}, {"00011", 6}, {"00010", 7}, {"0000111", 8}, {"0000110", 9},
    {"00001011", 10}, {"00001010", 11}, {"00001001", 12}, {"00001000", 13}, {"00000111", 14}, {"00000110", 15},
    {"0000010111", 16}, {"0000010110", 17}, {"0000010101", 18}, {"0000010100", 19}, {"0000010011", 20}, {"0000010010", 21},
    {"00000100011", 22}, {"00000100010", 23}, {"00000100001", 24}, {"00000100000", 25}, {"00000011111", 26},
    {"00000011110", 27}, {"00000011101", 28}, {"00000011100", 29}, {"00000011011", 30}, {"00000011010", 31},
    {"00000011001", 32}, {"00000011000", 33}, {"00000001111", 34}, {"00000001000", 35}};
// B-2/B-3/B-4 macroblock_type: 16 quant, 8 forward, 4 backward, 2 pattern, 1 intra
const VlcTable T_MBT_I = {{"1", 0x01}, {"01", 0x11}};
const VlcTable T_MBT_P = {{"1", 0x0A}, {"01", 0x02}, {"001", 0x08}, {"00011", 0x01}, {"00010", 0x1A}, {"00001", 0x12}, {"000001", 0x11}};
const VlcTable T_MBT_B = {{"10", 0x0C}, {"11", 0x0E}, {"010", 0x04}, {"011", 0x06}, {"0010", 0x08}, {"0011", 0x0A},
                          {"00011", 0x01}, {"00010", 0x1E}, {"000011", 0x1A}, {"000010", 0x16}, {"000001", 0x11}};
const VlcTable T_MBT_D = {{"1", 0x01}};
// B-9 coded_block_pattern
const VlcTable T_CBP = {
    {"111", 60}, {"1101", 4}, {"1100", 8}, {"1011", 16}, {"1010", 32}, {"10011", 12}, {"10010", 48}, {"10001", 20}, {"10000", 40},
    {"01111", 28}, {"01110", 44}, {"01101", 52}, {"01100", 56}, {"01011", 1}, {"01010", 61}, {"01001", 2}, {"01000", 62},
    {"001111", 24}, {"001110", 36}, {"001101", 3}, {"001100", 63}, {"0010111", 5}, {"0010110", 9}, {"0010101", 17},
    {"0010100", 33}, {"0010011", 6}, {"0010010", 10}, {"0010001", 18}, {"0010000", 34}, {"00011111", 7}, {"00011110", 11},
    {"00011101", 19}, {"00011100", 35}, {"00011011", 13}, {"00011010", 49}, {"00011001", 21}, {"00011000", 41},
    {"00010111", 14}, {"00010110", 50}, {"00010101", 22}, {"00010100", 42}, {"00010011", 15}, {"00010010", 51},
    {"00010001", 23}, {"00010000", 43}, {"00001111", 25}, {"00001110", 37}, {"00001101", 26}, {"00001100", 38},
    {"00001011", 29}, {"00001010", 45}, {"00001001", 53}, {"00001000", 57}, {"00000111", 30}, {"00000110", 46},
    {"00000101", 54}, {"00000100", 58}, {"000000111", 31}, {"000000110", 47}, {"000000101", 55}, {"000000100", 59},
    {"000000011", 27}, {"000000010", 39}, {"000000001", 0}};
// B-10 motion_code (magnitude; a sign bit follows all but 0)
const VlcTable T_MC = {
    {"1", 0}, {"01", 1}, {"001", 2}, {"0001", 3}, {"000011", 4}, {"0000101", 5}, {"0000100", 6}, {"0000011", 7},
    {"000001011", 8}, {"000001010", 9}, {"000001001", 10}, {"0000010001", 11}, {"0000010000", 12}, {"0000001111", 13},
    {"0000001110", 14}, {"0000001101", 15}, {"0000001100", 16}};
// B-11 dmvector
const VlcTable T_DMV = {{"0", 0}, {"10", 1}, {"11", -1}};
// B-12/B-13 dct_dc_size
const VlcTable T_DCL = {{"100", 0}, {"00", 1}, {"01", 2}, {"101", 3}, {"110", 4}, {"1110", 5}, {"11110", 6}, {"111110", 7},
                        {"1111110", 8}, {"11111110", 9}, {"111111110", 10}, {"111111111", 11}};
const VlcTable T_DCC = {{"00", 0}, {"01", 1}, {"10", 2}, {"110", 3}, {"1110", 4}, {"11110", 5}, {"111110", 6}, {"1111110", 7},
                        {"11111110", 8}, {"111111110", 9}, {"1111111110", 10}, {"1111111111", 11}};

// B-14/B-15 dct coefficients: run << 8 | level (sign bit follows); EOB -1, escape -2
#define RL(r, l) ((r) << 8 | (l))
#define B14_COMMON                                                                                                         \
    {"000001", -2}, {"0000001110", RL(14, 1)}, {"0000001101", RL(15, 1)}, {"0000001000", RL(16, 1)},                      \
    {"000000011110", RL(6, 2)}, {"000000010101", RL(7, 2)}, {"000000010001", RL(8, 2)}, {"000000011111", RL(17, 1)},       \
    {"000000011010", RL(18, 1)}, {"000000011001", RL(19, 1)}, {"000000010111", RL(20, 1)}, {"000000010110", RL(21, 1)},   \
    {"000000011100", RL(3, 3)}, {"000000010010", RL(4, 3)},                                                               \
    {"0000000010110", RL(1, 6)}, {"0000000010101", RL(1, 7)}, {"0000000010100", RL(2, 5)}, {"0000000010011", RL(3, 4)},   \
    {"0000000010010", RL(5, 3)}, {"0000000010001", RL(9, 2)}, {"0000000010000", RL(10, 2)}, {"0000000011111", RL(22, 1)}, \
    {"0000000011110", RL(23, 1)}, {"0000000011101", RL(24, 1)}, {"0000000011100", RL(25, 1)}, {"0000000011011", RL(26, 1)}, \
    {"00000000011111", RL(0, 16)}, {"00000000011110", RL(0, 17)}, {"00000000011101", RL(0, 18)}, {"00000000011100", RL(0, 19)}, \
    {"00000000011011", RL(0, 20)}, {"00000000011010", RL(0, 21)}, {"00000000011001", RL(0, 22)}, {"00000000011000", RL(0, 23)}, \
    {"00000000010111", RL(0, 24)}, {"00000000010110", RL(0, 25)}, {"00000000010101", RL(0, 26)}, {"00000000010100", RL(0, 27)}, \
    {"00000000010011", RL(0, 28)}, {"00000000010010", RL(0, 29)}, {"00000000010001", RL(0, 30)}, {"00000000010000", RL(0, 31)}, \
    {"000000000011000", RL(0, 32)}, {"000000000010111", RL(0, 33)}, {"000000000010110", RL(0, 34)}, {"000000000010101", RL(0, 35)}, \
    {"000000000010100", RL(0, 36)}, {"000000000010011", RL(0, 37)}, {"000000000010010", RL(0, 38)}, {"000000000010001", RL(0, 39)}, \
    {"000000000010000", RL(0, 40)}, {"000000000011111", RL(1, 8)}, {"000000000011110", RL(1, 9)}, {"000000000011101", RL(1, 10)}, \
    {"000000000011100", RL(1, 11)}, {"000000000011011", RL(1, 12)}, {"000000000011010", RL(1, 13)}, {"000000000011001", RL(1, 14)}, \
    {"0000000000010011", RL(1, 15)}, {"0000000000010010", RL(1, 16)}, {"0000000000010001", RL(1, 17)}, {"0000000000010000", RL(1, 18)}, \
    {"0000000000010100", RL(6, 3)}, {"0000000000011010", RL(11, 2)}, {"0000000000011001", RL(12, 2)}, {"0000000000011000", RL(13, 2)}, \
    {"0000000000010111", RL(14, 2)}, {"0000000000010110", RL(15, 2)}, {"0000000000010101", RL(16, 2)}, {"0000000000011111", RL(27, 1)}, \
    {"0000000000011110", RL(28, 1)}, {"0000000000011101", RL(29, 1)}, {"0000000000011100", RL(30, 1)}, {"0000000000011011", RL(31, 1)}

// table zero, for coefficients after the first (the first: "1" is 0/1)
const VlcTable T_B14 = {
    {"10", -1}, {"11", RL(0, 1)}, {"011", RL(1, 1)}, {"0100", RL(0, 2)}, {"0101", RL(2, 1)}, {"00101", RL(0, 3)},
    {"00111", RL(3, 1)}, {"00110", RL(4, 1)}, {"000110", RL(1, 2)}, {"000111", RL(5, 1)}, {"000101", RL(6, 1)},
    {"000100", RL(7, 1)}, {"0000110", RL(0, 4)}, {"0000100", RL(2, 2)}, {"0000111", RL(8, 1)}, {"0000101", RL(9, 1)},
    {"00100110", RL(0, 5)}, {"00100001", RL(0, 6)}, {"00100101", RL(1, 3)}, {"00100100", RL(3, 2)}, {"00100111", RL(10, 1)},
    {"00100011", RL(11, 1)}, {"00100010", RL(12, 1)}, {"00100000", RL(13, 1)}, {"0000001010", RL(0, 7)},
    {"0000001100", RL(1, 4)}, {"0000001011", RL(2, 3)}, {"0000001111", RL(4, 2)}, {"0000001001", RL(5, 2)},
    {"000000011101", RL(0, 8)}, {"000000011000", RL(0, 9)}, {"000000010011", RL(0, 10)}, {"000000010000", RL(0, 11)},
    {"000000011011", RL(1, 5)}, {"000000010100", RL(2, 4)},
    {"0000000011010", RL(0, 12)}, {"0000000011001", RL(0, 13)}, {"0000000011000", RL(0, 14)}, {"0000000010111", RL(0, 15)},
    B14_COMMON};
const VlcTable T_B14_FIRST = {
    {"1", RL(0, 1)}, {"011", RL(1, 1)}, {"0100", RL(0, 2)}, {"0101", RL(2, 1)}, {"00101", RL(0, 3)},
    {"00111", RL(3, 1)}, {"00110", RL(4, 1)}, {"000110", RL(1, 2)}, {"000111", RL(5, 1)}, {"000101", RL(6, 1)},
    {"000100", RL(7, 1)}, {"0000110", RL(0, 4)}, {"0000100", RL(2, 2)}, {"0000111", RL(8, 1)}, {"0000101", RL(9, 1)},
    {"00100110", RL(0, 5)}, {"00100001", RL(0, 6)}, {"00100101", RL(1, 3)}, {"00100100", RL(3, 2)}, {"00100111", RL(10, 1)},
    {"00100011", RL(11, 1)}, {"00100010", RL(12, 1)}, {"00100000", RL(13, 1)}, {"0000001010", RL(0, 7)},
    {"0000001100", RL(1, 4)}, {"0000001011", RL(2, 3)}, {"0000001111", RL(4, 2)}, {"0000001001", RL(5, 2)},
    {"000000011101", RL(0, 8)}, {"000000011000", RL(0, 9)}, {"000000010011", RL(0, 10)}, {"000000010000", RL(0, 11)},
    {"000000011011", RL(1, 5)}, {"000000010100", RL(2, 4)},
    {"0000000011010", RL(0, 12)}, {"0000000011001", RL(0, 13)}, {"0000000011000", RL(0, 14)}, {"0000000010111", RL(0, 15)},
    B14_COMMON};
// table one (intra blocks with intra_vlc_format)
const VlcTable T_B15 = {
    {"0110", -1}, {"10", RL(0, 1)}, {"010", RL(1, 1)}, {"110", RL(0, 2)}, {"00101", RL(2, 1)}, {"0111", RL(0, 3)},
    {"00111", RL(3, 1)}, {"000110", RL(4, 1)}, {"00110", RL(1, 2)}, {"000111", RL(5, 1)}, {"0000110", RL(6, 1)},
    {"0000100", RL(7, 1)}, {"11100", RL(0, 4)}, {"0000111", RL(2, 2)}, {"0000101", RL(8, 1)}, {"1111000", RL(9, 1)},
    {"11101", RL(0, 5)}, {"000101", RL(0, 6)}, {"1111001", RL(1, 3)}, {"00100110", RL(3, 2)}, {"1111010", RL(10, 1)},
    {"00100001", RL(11, 1)}, {"00100101", RL(12, 1)}, {"00100100", RL(13, 1)}, {"000100", RL(0, 7)}, {"00100111", RL(1, 4)},
    {"11111100", RL(2, 3)}, {"11111101", RL(4, 2)}, {"000000100", RL(5, 2)}, {"000000101", RL(14, 1)},
    {"000000111", RL(15, 1)}, {"0000001101", RL(16, 1)}, {"1111011", RL(0, 8)}, {"1111100", RL(0, 9)}, {"00100011", RL(0, 10)},
    {"00100010", RL(0, 11)}, {"00100000", RL(1, 5)}, {"0000001100", RL(2, 4)}, {"11111010", RL(0, 12)}, {"11111011", RL(0, 13)},
    {"11111110", RL(0, 14)}, {"11111111", RL(0, 15)},
    {"000001", -2}, {"000000011110", RL(6, 2)}, {"000000010101", RL(7, 2)}, {"000000010001", RL(8, 2)},
    {"000000011111", RL(17, 1)}, {"000000011010", RL(18, 1)}, {"000000011001", RL(19, 1)}, {"000000010111", RL(20, 1)},
    {"000000010110", RL(21, 1)}, {"000000011100", RL(3, 3)}, {"000000010010", RL(4, 3)},
    {"0000000010110", RL(1, 6)}, {"0000000010101", RL(1, 7)}, {"0000000010100", RL(2, 5)}, {"0000000010011", RL(3, 4)},
    {"0000000010010", RL(5, 3)}, {"0000000010001", RL(9, 2)}, {"0000000010000", RL(10, 2)}, {"0000000011111", RL(22, 1)},
    {"0000000011110", RL(23, 1)}, {"0000000011101", RL(24, 1)}, {"0000000011100", RL(25, 1)}, {"0000000011011", RL(26, 1)},
    {"00000000011111", RL(0, 16)}, {"00000000011110", RL(0, 17)}, {"00000000011101", RL(0, 18)}, {"00000000011100", RL(0, 19)},
    {"00000000011011", RL(0, 20)}, {"00000000011010", RL(0, 21)}, {"00000000011001", RL(0, 22)}, {"00000000011000", RL(0, 23)},
    {"00000000010111", RL(0, 24)}, {"00000000010110", RL(0, 25)}, {"00000000010101", RL(0, 26)}, {"00000000010100", RL(0, 27)},
    {"00000000010011", RL(0, 28)}, {"00000000010010", RL(0, 29)}, {"00000000010001", RL(0, 30)}, {"00000000010000", RL(0, 31)},
    {"000000000011000", RL(0, 32)}, {"000000000010111", RL(0, 33)}, {"000000000010110", RL(0, 34)}, {"000000000010101", RL(0, 35)},
    {"000000000010100", RL(0, 36)}, {"000000000010011", RL(0, 37)}, {"000000000010010", RL(0, 38)}, {"000000000010001", RL(0, 39)},
    {"000000000010000", RL(0, 40)}, {"000000000011111", RL(1, 8)}, {"000000000011110", RL(1, 9)}, {"000000000011101", RL(1, 10)},
    {"000000000011100", RL(1, 11)}, {"000000000011011", RL(1, 12)}, {"000000000011010", RL(1, 13)}, {"000000000011001", RL(1, 14)},
    {"0000000000010011", RL(1, 15)}, {"0000000000010010", RL(1, 16)}, {"0000000000010001", RL(1, 17)}, {"0000000000010000", RL(1, 18)},
    {"0000000000010100", RL(6, 3)}, {"0000000000011010", RL(11, 2)}, {"0000000000011001", RL(12, 2)}, {"0000000000011000", RL(13, 2)},
    {"0000000000010111", RL(14, 2)}, {"0000000000010110", RL(15, 2)}, {"0000000000010101", RL(16, 2)}, {"0000000000011111", RL(27, 1)},
    {"0000000000011110", RL(28, 1)}, {"0000000000011101", RL(29, 1)}, {"0000000000011100", RL(30, 1)}, {"0000000000011011", RL(31, 1)}};

const uint8_t ZIGZAG[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,
                            7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31,
                            39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
const uint8_t ALTSCAN[64] = {0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11, 4, 12, 19, 27, 34,
                             42, 50, 58, 35, 43, 51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7,
                             15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63};
const uint8_t NONLINEAR_Q[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72,
                                 80, 88, 96, 104, 112};

// ---- state ----
struct NeedData {};   // a command ran out of input: it's tried again when more comes

// the input FIFO: whole quadwords; [rd] bytes and then g_bp bits of the first are used up. What a command reads stays
// until the next one starts, so one that ran out can go back.
struct In {
    std::vector<uint8_t> b = std::vector<uint8_t>(1 << 16);
    size_t rd = 0, wr = 0;
    size_t size() const { return wr - rd; }
    void clear() { rd = wr = 0; }
    void add(const uint8_t* q) {
        if (wr + 32 > b.size()) b.resize(b.size() * 2);   // (8 bytes beyond the end can always be read)
        std::memcpy(&b[wr], q, 16);
        wr += 16;
    }
    void tidy() { if (rd == wr) rd = wr = 0; else if (rd > 32768) { std::memmove(&b[0], &b[rd], wr - rd); wr -= rd; rd = 0; } }
} g_in;
uint32_t g_bp = 0;             // bits used of g_in's first quadword
struct Out {                   // the output FIFO
    std::vector<uint8_t> b;
    size_t rd = 0;
    size_t size() const { return b.size() - rd; }
    void clear() { b.clear(); rd = 0; }
} g_out;
uint32_t g_ctrl = 0;           // IPU_CTRL (the settable bits)
uint32_t g_cmd_data = 0;
uint32_t g_cmd = 0;
bool g_busy = false;
uint8_t g_iq[2][64];           // intra, non-intra matrices, natural order
uint16_t g_vqclut[16];
uint32_t g_th0 = 0, g_th1 = 0;
int g_dc_pred[3] = {128, 128, 128};

bool fill_one() {
    uint8_t q[16];
    if (!dma_ipu_pull(q)) return false;
    g_in.add(q);
    return true;
}
size_t avail_bits() { return g_in.size() * 8 - g_bp; }
void need(size_t n) {
    while (avail_bits() < n)
        if (!fill_one()) throw NeedData{};
}
inline uint32_t look(int n) {   // up to 32 bits, that are there
    const uint8_t* p = &g_in.b[g_in.rd + (g_bp >> 3)];
    uint64_t v;
    std::memcpy(&v, p, 8);
    v = __builtin_bswap64(v) << (g_bp & 7);
    return (uint32_t)(v >> (64 - n));
}
uint32_t peek(int n) {
    if (n == 0) return 0;
    need((size_t)n);
    return look(n);
}
void skip(int n) {
    need((size_t)n);
    g_bp += (uint32_t)n;
    g_in.rd += (g_bp >> 7) * 16;
    g_bp &= 127;
}
uint32_t get(int n) { uint32_t v = peek(n); skip(n); return v; }
int vlc(const VlcTable& t, int* len = nullptr) {   // codes are at most 16 bits
    size_t have = avail_bits();
    while (have < 16 && fill_one()) have = avail_bits();
    uint32_t w = have >= 16 ? look(16) : have ? look((int)have) << (16 - have) : 0;
    const VlcTable::Hit h = t.find(w);
    if (!h.len || h.len > have) throw NeedData{};   // (a broken stream stalls rather than crashes)
    skip(h.len);
    if (len) *len = h.len;
    return h.v;
}

void out_bytes(const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    g_out.b.insert(g_out.b.end(), b, b + n);
}
void drain() {
    while (g_out.size() >= 16) {
        if (!dma_ipu_push(&g_out.b[g_out.rd])) break;
        g_out.rd += 16;
    }
    if (g_out.rd == g_out.b.size()) g_out.clear();
    else if (g_out.rd > 65536) { g_out.b.erase(g_out.b.begin(), g_out.b.begin() + (long)g_out.rd); g_out.rd = 0; }
}

// ---- blocks ----
float g_cos[8][8];
void idct(const int* in, int* out) {   // the reference 8x8 inverse DCT (separable, rounded)
    static bool init = false;
    if (!init) {
        for (int x = 0; x < 8; ++x)
            for (int u = 0; u < 8; ++u) g_cos[x][u] = (u ? 1.0f : 0.70710678f) * std::cos((2 * x + 1) * u * 3.14159265f / 16) / 2;
        init = true;
    }
    // rows, then columns; coefficients that are 0 (most are) add nothing
    float tmp[8][8];
    int rows = 0;
    for (int y = 0; y < 8; ++y) {
        float t[8] = {};
        for (int u = 0; u < 8; ++u) {
            int k = in[y * 8 + u];
            if (!k) continue;
            rows |= 1 << y;
            float f = (float)k;
            for (int x = 0; x < 8; ++x) t[x] += g_cos[x][u] * f;
        }
        std::memcpy(tmp[y], t, sizeof t);
    }
    static float cosv[8][8];
    static bool init2 = false;
    if (!init2) { for (int y = 0; y < 8; ++y) for (int v = 0; v < 8; ++v) cosv[v][y] = g_cos[y][v]; init2 = true; }
    float o[8][8] = {};
    for (int v = 0; v < 8; ++v) {
        if (!(rows >> v & 1)) continue;
        for (int y = 0; y < 8; ++y) {
            float c = cosv[v][y];
            for (int x = 0; x < 8; ++x) o[y][x] += c * tmp[v][x];
        }
    }
    for (int i = 0; i < 64; ++i) { float f = (&o[0][0])[i]; out[i] = (int)(f + (f < 0 ? -0.5f : 0.5f)); }
}

bool mpeg1() { return (g_ctrl >> 23) & 1; }
int qscale(int code) { return ((g_ctrl >> 22) & 1) ? NONLINEAR_Q[code & 31] : 2 * (code & 31); }

// one block's coefficients, dequantized, in natural order
void decode_block(int* blk, bool intra, int cc, int qs) {
    std::memset(blk, 0, 64 * sizeof(int));
    const uint8_t* scan = ((g_ctrl >> 20) & 1) ? ALTSCAN : ZIGZAG;
    const uint8_t* w = g_iq[intra ? 0 : 1];
    int i = 0;
    long sum = 0;
    const VlcTable* tab;
    if (intra) {
        int size = vlc(cc == 0 ? T_DCL : T_DCC);
        int diff = 0;
        if (size) {
            uint32_t b = get(size);
            diff = (b >> (size - 1)) ? (int)b : (int)b - (1 << size) + 1;
        }
        g_dc_pred[cc] += diff;
        blk[0] = g_dc_pred[cc] << (3 - ((g_ctrl >> 16) & 3));
        sum += blk[0];
        i = 1;
        tab = ((g_ctrl >> 21) & 1) ? &T_B15 : &T_B14;
    } else {
        tab = &T_B14_FIRST;
    }
    for (;;) {
        int v = vlc(*tab);
        if (!intra) tab = &T_B14;
        if (v == -1) break;
        int run, level;
        if (v == -2) {
            run = (int)get(6);
            if (mpeg1()) {
                level = (int)get(8);
                if (level == 0) level = (int)get(8);
                else if (level == 128) level = (int)get(8) - 256;
                else if (level > 128) level -= 256;
            } else {
                level = (int)get(12);
                if (level & 0x800) level -= 4096;
            }
        } else {
            run = v >> 8;
            level = v & 0xFF;
            if (get(1)) level = -level;
        }
        i += run;
        if (i > 63) break;   // a broken block
        int n = scan[i++];
        int val;
        if (intra) val = (2 * level * qs * w[n]) / 32;
        else val = ((2 * level + (level > 0 ? 1 : -1)) * qs * w[n]) / 32;
        if (mpeg1() && val && !(val & 1)) val -= val > 0 ? 1 : -1;   // MPEG-1: odd values only
        val = std::clamp(val, -2048, 2047);
        blk[n] = val;
        sum += val;
    }
    if (!mpeg1() && !(sum & 1)) blk[63] ^= 1;   // MPEG-2 mismatch control
}

// ---- commands ----
uint32_t g_cbp_out = 0;

void bdec(uint32_t cmd) {
    skip((int)(cmd & 63));
    int qs = qscale((int)((cmd >> 16) & 31));
    bool intra = (cmd >> 27) & 1;
    if ((cmd >> 26) & 1) g_dc_pred[0] = g_dc_pred[1] = g_dc_pred[2] = 128 << ((g_ctrl >> 16) & 3);
    bool field = (cmd >> 25) & 1;
    int cbp = intra ? 63 : vlc(T_CBP);
    g_cbp_out = (uint32_t)cbp;
    int16_t mb[384] = {};
    int blk[64], pix[64];
    for (int b = 0; b < 6; ++b) {
        if (!(cbp & (32 >> b))) continue;
        decode_block(blk, intra, b < 4 ? 0 : b - 3, qs);
        idct(blk, pix);
        for (int k = 0; k < 64; ++k) pix[k] = intra ? std::clamp(pix[k], 0, 255) : std::clamp(pix[k], -256, 255);
        if (b < 4) {
            int bx = (b & 1) * 8;
            for (int y = 0; y < 8; ++y) {
                int row = field ? (b >> 1) + 2 * y : (b >> 1) * 8 + y;
                for (int x = 0; x < 8; ++x) mb[row * 16 + bx + x] = (int16_t)pix[y * 8 + x];
            }
        } else {
            for (int k = 0; k < 64; ++k) mb[256 + (b - 4) * 64 + k] = (int16_t)pix[k];
        }
    }
    out_bytes(mb, sizeof mb);
    (void)field;
}

void vdec(uint32_t cmd) {
    skip((int)(cmd & 63));
    int tbl = (int)((cmd >> 26) & 3);
    int len = 0, v = 0;
    switch (tbl) {
    case 0:   // macroblock_address_increment: stuffing (0x22) and escape (0x23) come back as they are, the game adds them
        v = vlc(T_MBAI, &len);
        break;
    case 1: {
        int pct = (int)((g_ctrl >> 24) & 7);
        v = vlc(pct == 1 ? T_MBT_I : pct == 2 ? T_MBT_P : pct == 3 ? T_MBT_B : T_MBT_D, &len);
        break;
    }
    case 2:
        v = vlc(T_MC, &len);
        if (v) { if (get(1)) v = -v; len++; }
        break;
    case 3: v = vlc(T_DMV, &len); break;
    }
    g_cmd_data = (uint32_t)(uint16_t)v | (uint32_t)len << 16;
}

void csc(uint32_t cmd) {
    int n = (int)(cmd & 0x7FF);
    bool rgb16 = (cmd >> 27) & 1, dither = (cmd >> 26) & 1;
    static const int DITH[4][4] = {{-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};
    for (int m = 0; m < n; ++m) {
        uint8_t in[384];
        need(384 * 8);
        if (g_bp & 7) for (int i = 0; i < 384; ++i) in[i] = (uint8_t)get(8);
        else { std::memcpy(in, &g_in.b[g_in.rd + (g_bp >> 3)], 384); skip(384 * 8); }
        uint32_t px[256];
        for (int y = 0; y < 16; ++y) {
            // the row's colours (16-bit lanes would do; floats keep the hardware's formula readable)
            int R[16], G[16], B[16];
            float cbv[16], crv[16];
            const uint8_t *cbp = in + 256 + (y / 2) * 8, *crp = in + 320 + (y / 2) * 8, *yp = in + y * 16;
            for (int x = 0; x < 16; ++x) { cbv[x] = (float)(cbp[x >> 1] - 128); crv[x] = (float)(crp[x >> 1] - 128); }
            for (int x = 0; x < 16; ++x) {
                float c = 1.164f * (float)(yp[x] - 16) + 0.5f;
                float r = c + 1.596f * crv[x], g = c - 0.391f * cbv[x] - 0.813f * crv[x], b = c + 2.018f * cbv[x];
                R[x] = (int)std::min(std::max(r, 0.0f), 255.0f);
                G[x] = (int)std::min(std::max(g, 0.0f), 255.0f);
                B[x] = (int)std::min(std::max(b, 0.0f), 255.0f);
            }
            const int t0 = (int)g_th0, t1 = (int)g_th1;
            for (int x = 0; x < 16; ++x) {
                int r = R[x], g = G[x], b = B[x], m0 = std::max(r, std::max(g, b));
                uint32_t a = m0 < t0 ? 0 : m0 < t1 ? 0x40 : 0x80;
                if (rgb16 && dither) {
                    int d = DITH[y & 3][x & 3];
                    r = std::clamp(r + d, 0, 255); g = std::clamp(g + d, 0, 255); b = std::clamp(b + d, 0, 255);
                }
                px[y * 16 + x] = (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | a << 24;
            }
        }
        if (rgb16) {
            uint16_t o[256];
            for (int i = 0; i < 256; ++i) {
                uint32_t p = px[i];
                o[i] = (uint16_t)(((p >> 3) & 31) | ((p >> 11) & 31) << 5 | ((p >> 19) & 31) << 10 | ((p >> 24) ? 0x8000 : 0));
            }
            out_bytes(o, sizeof o);
        } else {
            out_bytes(px, sizeof px);
        }
    }
}

void pack(uint32_t cmd) {
    int n = (int)(cmd & 0x7FF);
    bool rgb16 = (cmd >> 27) & 1;
    for (int m = 0; m < n; ++m) {
        uint32_t px[256];
        for (int i = 0; i < 256; ++i) {
            uint32_t b0 = get(8), b1 = get(8), b2 = get(8), b3 = get(8);
            px[i] = b0 | b1 << 8 | b2 << 16 | b3 << 24;
        }
        if (rgb16) {
            uint16_t o[256];
            for (int i = 0; i < 256; ++i) {
                uint32_t p = px[i];
                o[i] = (uint16_t)(((p >> 3) & 31) | ((p >> 11) & 31) << 5 | ((p >> 19) & 31) << 10 | ((p >> 31) ? 0x8000 : 0));
            }
            out_bytes(o, sizeof o);
        } else {   // INDX4: the nearest colour in the VQ table
            uint8_t o[128] = {};
            for (int i = 0; i < 256; ++i) {
                uint32_t p = px[i];
                int r = (int)(p & 255) >> 3, g = (int)(p >> 8 & 255) >> 3, b = (int)(p >> 16 & 255) >> 3, best = 0, bd = 1 << 30;
                for (int k = 0; k < 16; ++k) {
                    int vr = g_vqclut[k] & 31, vg = (g_vqclut[k] >> 5) & 31, vb = (g_vqclut[k] >> 10) & 31;
                    int dd = (r - vr) * (r - vr) + (g - vg) * (g - vg) + (b - vb) * (b - vb);
                    if (dd < bd) { bd = dd; best = k; }
                }
                o[i >> 1] |= (uint8_t)(best << ((i & 1) * 4));
            }
            out_bytes(o, sizeof o);
        }
    }
}

void run_cmd() {
    struct Timed {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~Timed() { g_ns_ipu += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(); }
    } timed;
    uint32_t cmd = g_cmd;
    // a command that runs out of input starts again from where it began when more comes
    g_in.tidy();
    size_t rd0 = g_in.rd;
    uint32_t bp0 = g_bp;
    size_t out0 = g_out.b.size();
    int dc0[3] = {g_dc_pred[0], g_dc_pred[1], g_dc_pred[2]};
    try {
        switch (cmd >> 28) {
        case 0:   // BCLR
            g_in.clear();
            g_bp = cmd & 127;
            break;
        case 1:
            log("IPU: IDEC not done yet");
            break;
        case 2: bdec(cmd); break;
        case 3: vdec(cmd); break;
        case 4:   // FDEC: the next 32 bits, left in place
            skip((int)(cmd & 63));
            g_cmd_data = peek(32);
            break;
        case 5: {   // SETIQ
            skip((int)(cmd & 63));
            int m = (cmd >> 27) & 1;
            for (int i = 0; i < 64; ++i) g_iq[m][ZIGZAG[i]] = (uint8_t)get(8);
            break;
        }
        case 6:   // SETVQ
            for (int i = 0; i < 16; ++i) { uint32_t lo = get(8), hi = get(8); g_vqclut[i] = (uint16_t)(lo | hi << 8); }
            break;
        case 7: csc(cmd); break;
        case 8: pack(cmd); break;
        case 9: g_th0 = cmd & 0x1FF; g_th1 = (cmd >> 16) & 0x1FF; break;
        default: log("IPU: command %X not known", cmd >> 28); break;
        }
        g_busy = false;
        // a start code next (00 00 01 on a byte boundary)
        g_ctrl &= ~(1u << 15);
        try { if (((g_bp & 7) == 0) && peek(24) == 1) g_ctrl |= 1u << 15; } catch (NeedData&) {}
    } catch (NeedData&) {
        g_in.rd = rd0;   // what came from the DMA meanwhile stays
        g_bp = bp0;
        g_out.b.resize(out0);
        std::memcpy(g_dc_pred, dc0, sizeof dc0);
        g_busy = true;
    }
    drain();
}

void topup() {   // the FIFO keeps up to 8 quadwords from channel 4
    while (g_in.size() < 128 && fill_one()) {}
}

} // namespace

void ipu_dma_kick() {   // channel 3 or 4 started: data moves, a waiting command tries again
    drain();
    if (g_busy) run_cmd();
    topup();
    drain();
}

uint64_t ipu_read(uint32_t a) {
    switch (a & 0xF0) {
    case 0x00: return g_cmd_data | (uint64_t)g_busy << 63;                               // IPU_CMD
    case 0x10: {                                                                          // IPU_CTRL
        uint32_t ifc = (uint32_t)std::min<size_t>(8, g_in.size() / 16), ofc = (uint32_t)std::min<size_t>(8, g_out.size() / 16);
        return ifc | ofc << 4 | g_cbp_out << 8 | (g_ctrl & 0x07F3C000u) | (uint32_t)g_busy << 31;
    }
    case 0x20: return g_bp | (uint32_t)std::min<size_t>(8, g_in.size() / 16) << 8;   // IPU_BP
    case 0x30: {                                                                          // IPU_TOP
        uint32_t v = 0;
        bool ok = true;
        try { v = peek(32); } catch (NeedData&) { ok = false; }
        return v | (uint64_t)(!ok) << 63;
    }
    }
    return 0;
}

void ipu_write(uint32_t a, uint32_t v) {
    switch (a & 0xF0) {
    case 0x00:
        g_cmd = v;
        g_cmd_data = 0;
        topup();
        run_cmd();
        break;
    case 0x10:
        if (v >> 30 & 1) {   // RST
            g_in.clear(); g_out.clear(); g_bp = 0; g_busy = false; g_cbp_out = 0;
            g_dc_pred[0] = g_dc_pred[1] = g_dc_pred[2] = 128;
        }
        g_ctrl = v & 0x07F30000u;
        break;
    }
}

void ipu_fifo_write(const uint8_t* qw) {
    g_in.add(qw);
    if (g_busy) run_cmd();
}

void ipu_fifo_read(uint8_t* qw) {
    if (g_out.size() < 16) { std::memset(qw, 0, 16); return; }
    std::memcpy(qw, &g_out.b[g_out.rd], 16);
    g_out.rd += 16;
}

} // namespace ps2
