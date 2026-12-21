// PocketKiln PS2 runtime - the VIFs: the command streams DMA feeds VU0 and VU1 with (unpacking vertex data into
// VU memory, loading micro programs, starting them, and passing data to the GS through PATH2).
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <cstring>
#include <vector>

namespace ps2 {

extern uint32_t g_vif1_top, g_vif1_itop, g_vif0_itop;

namespace {

struct Vif {
    int unit = 0;
    std::vector<uint32_t> q;   // words not used yet (a command whose data hasn't all arrived)
    size_t pos = 0;
    uint32_t cl = 1, wl = 1, mode = 0, mask = 0, row[4] = {}, col[4] = {};
    uint32_t base = 0, ofst = 0, tops = 0, itops = 0, top = 0, itop = 0, dbf = 0, mark = 0;
};
Vif g_vif[2];

void run_vu(Vif& v, uint32_t addr) {
    if (v.unit == 1) {
        v.top = v.tops;
        v.itop = v.itops;
        v.dbf ^= 1;
        v.tops = v.base + (v.dbf ? v.ofst : 0);
        g_vif1_top = v.top;
        g_vif1_itop = v.itop;
    } else {
        v.itop = v.itops;
        g_vif0_itop = v.itop;
    }
    vu_run(v.unit, addr);
}

// how many words an UNPACK's data takes
uint32_t unpack_words(uint32_t cmd, uint32_t num, uint32_t cl, uint32_t wl) {
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3;
    uint32_t bits_per = vl == 3 ? 16 : (32 >> vl) * (vn + 1);
    if (vl == 3) bits_per = 16;
    // vectors that take data: with filling writes (WL > CL) only CL of each WL
    uint32_t n = num;
    if (wl > cl) n = (num / wl) * cl + std::min(num % wl, cl);
    return (n * bits_per + 31) / 32;
}

void unpack(Vif& v, uint32_t code, const uint32_t* data) {
    uint32_t cmd = (code >> 24) & 0x7F, num = (code >> 16) & 0xFF, imm = code & 0xFFFF;
    if (!num) num = 256;
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3;
    bool masked = cmd & 0x10;
    bool usn = imm & 0x4000, flg = imm & 0x8000;
    uint32_t addr = imm & 0x3FF;
    if (v.unit == 1 && flg) addr += v.tops;
    uint32_t memq = v.unit ? 0x400 : 0x100;
    uint8_t* mem = VU_MEM[v.unit];
    uint32_t cl = v.cl ? v.cl : 1, wl = v.wl ? v.wl : 1;
    const uint8_t* src = (const uint8_t*)data;
    size_t bitpos = 0;
    auto take = [&](int nbits) -> uint32_t {
        uint32_t val = 0;
        if (nbits == 32) std::memcpy(&val, src + bitpos / 8, 4);
        else if (nbits == 16) { uint16_t h; std::memcpy(&h, src + bitpos / 8, 2); val = h; }
        else val = src[bitpos / 8];
        bitpos += (size_t)nbits;
        return val;
    };
    int eb = vl == 3 ? 16 : 32 >> vl;
    for (uint32_t i = 0; i < num; ++i) {
        uint32_t qa;
        bool has_data;
        if (cl >= wl) { qa = addr + (i / wl) * cl + (i % wl); has_data = true; }
        else { qa = addr + i; has_data = (i % wl) < cl; }
        uint32_t* dst = (uint32_t*)(mem + 16 * (qa % memq));
        uint32_t in[4] = {0, 0, 0, 0};
        if (has_data) {
            if (vl == 3) {   // V4-5: RGBA 5551
                uint32_t c = take(16);
                in[0] = (c & 0x1F) << 3;
                in[1] = ((c >> 5) & 0x1F) << 3;
                in[2] = ((c >> 10) & 0x1F) << 3;
                in[3] = ((c >> 15) & 1) << 7;
            } else {
                int n = (int)vn + 1;
                for (int k = 0; k < n; ++k) {
                    uint32_t x = take(eb);
                    if (eb == 16 && !usn) x = (uint32_t)(int32_t)(int16_t)x;
                    if (eb == 8 && !usn) x = (uint32_t)(int32_t)(int8_t)x;
                    in[k] = x;
                }
                if (vn == 0) in[1] = in[2] = in[3] = in[0];
                else if (vn == 1) { in[2] = in[0]; in[3] = in[1]; }
            }
        }
        uint32_t cyc = std::min<uint32_t>(i % wl, 3);
        for (int f = 0; f < 4; ++f) {
            uint32_t m = masked ? (v.mask >> ((cyc * 4 + (uint32_t)f) * 2)) & 3 : 0;
            if (!has_data && m == 0) m = 1;   // filled vectors without data: the row values
            if (vn == 2 && vl != 3 && f == 3 && m == 0 && has_data) continue;   // V3: w isn't written
            uint32_t out;
            switch (m) {
            case 0:
                out = in[f];
                if (v.mode == 1) out += v.row[f];
                else if (v.mode == 2) { out += v.row[f]; v.row[f] = out; }
                break;
            case 1: out = v.row[f]; break;
            case 2: out = v.col[cyc]; break;
            default: continue;
            }
            dst[f] = out;
        }
    }
}

void process(Vif& v) {
    std::vector<uint32_t>& q = v.q;
    while (v.pos < q.size()) {
        uint32_t code = q[v.pos];
        uint32_t cmd = (code >> 24) & 0x7F, num = (code >> 16) & 0xFF, imm = code & 0xFFFF;
        size_t avail = q.size() - v.pos - 1;
        auto need = [&](size_t n) { return avail >= n; };
        switch (cmd) {
        case 0x00: break;   // NOP
        case 0x01: v.cl = imm & 0xFF; v.wl = (imm >> 8) & 0xFF; break;
        case 0x02: v.ofst = imm & 0x3FF; v.dbf = 0; v.tops = v.base; break;
        case 0x03: v.base = imm & 0x3FF; break;
        case 0x04: v.itops = imm & 0x3FF; break;
        case 0x05: v.mode = imm & 3; break;
        case 0x06: break;   // MSKPATH3
        case 0x07: v.mark = imm; break;
        case 0x10: case 0x11: case 0x13: break;   // FLUSHE / FLUSH / FLUSHA: everything finishes at once here
        case 0x14: case 0x15: run_vu(v, imm * 8); break;               // MSCAL / MSCALF
        case 0x17: run_vu(v, g_vu[v.unit].tpc * 8); break;            // MSCNT
        case 0x20:
            if (!need(1)) return;
            v.mask = q[v.pos + 1];
            v.pos += 1;
            break;
        case 0x30: case 0x31:
            if (!need(4)) return;
            std::memcpy(cmd == 0x30 ? v.row : v.col, &q[v.pos + 1], 16);
            v.pos += 4;
            break;
        case 0x4A: {   // MPG: micro code
            uint32_t n = (num ? num : 256) * 2;
            if (!need(n)) return;
            uint32_t mask = v.unit ? 0x3FFF : 0xFFF;
            for (uint32_t k = 0; k < n; ++k) std::memcpy(VU_CODE[v.unit] + ((imm * 8 + k * 4) & mask), &q[v.pos + 1 + k], 4);
            vu_code_changed(v.unit);
            v.pos += n;
            break;
        }
        case 0x50: case 0x51: {   // DIRECT / DIRECTHL: to the GS through PATH2
            uint32_t qwc = imm ? imm : 65536;
            if (!need(qwc * 4)) return;
            gif_transfer((const uint8_t*)&q[v.pos + 1], qwc, 2);
            v.pos += qwc * 4;
            break;
        }
        default:
            if (cmd >= 0x60) {
                uint32_t nw = unpack_words(cmd, num ? num : 256, v.cl ? v.cl : 1, v.wl ? v.wl : 1);
                if (!need(nw)) return;
                unpack(v, code, &q[v.pos + 1]);
                v.pos += nw;
                break;
            }
            log("VIF%d: command %02X not done yet (%08X)", v.unit, cmd, code);
            break;
        }
        v.pos += 1;
    }
    q.clear();
    v.pos = 0;
}

} // namespace

// VU1's side for GS recordings (gs.cpp): everything in it, saved or restored
void vu1_state(std::vector<uint8_t>& b, bool save) {
    Vif& v = g_vif[1];
    size_t at = 0;
    auto f = [&](void* p, size_t n) {
        if (save) b.insert(b.end(), (uint8_t*)p, (uint8_t*)p + n);
        else if (at + n <= b.size()) std::memcpy(p, b.data() + at, n);
        at += n;
    };
    uint32_t left = (uint32_t)(v.q.size() - v.pos);
    if (save && v.pos) { v.q.erase(v.q.begin(), v.q.begin() + (long)v.pos); v.pos = 0; }
    f(&left, 4);
    if (!save) { v.q.assign(left, 0); v.pos = 0; }
    f(v.q.data(), left * 4u);
    for (uint32_t* x : {&v.cl, &v.wl, &v.mode, &v.mask, &v.base, &v.ofst, &v.tops, &v.itops, &v.top, &v.itop, &v.dbf, &v.mark}) f(x, 4);
    f(v.row, 16);
    f(v.col, 16);
    f(&g_vu[1], sizeof g_vu[1]);
    f(VU_MEM[1], 16384);
    f(VU_CODE[1], 16384);
    vu_code_changed(1);
}

struct Recorded {   // what this makes the VU send to the GS isn't recorded: this is
    bool on;
    Recorded(int unit, const void* p, size_t n) : on(unit == 1) { if (on) gs_record_vif1(p, n); }
    ~Recorded() { if (on) gs_record_vif1(nullptr, 0); }
};

void vif_transfer(int unit, const uint8_t* qw, size_t nqw) {
    Recorded rec(unit, qw, nqw * 16);
    Vif& v = g_vif[unit & 1];
    v.unit = unit & 1;
    if (v.pos > 0 && v.pos == v.q.size()) { v.q.clear(); v.pos = 0; }
    size_t at = v.q.size();
    v.q.resize(at + nqw * 4);
    std::memcpy(&v.q[at], qw, nqw * 16);
    process(v);
    if (v.pos > 4096 && v.pos < v.q.size()) { v.q.erase(v.q.begin(), v.q.begin() + (long)v.pos); v.pos = 0; }
}

void vif_words(int unit, const uint32_t* w, size_t n) {
    Recorded rec(unit, w, n * 4);
    Vif& v = g_vif[unit & 1];
    v.unit = unit & 1;
    v.q.insert(v.q.end(), w, w + n);
    process(v);
}

} // namespace ps2
