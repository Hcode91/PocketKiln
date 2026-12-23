// PocketKiln PS2 runtime - the IOP, high-level: the SIF command protocol and the RPC servers games call (module
// loading, IOP memory, the disc, files, pads, memory cards, sound). Nothing runs on an IOP: the EE's SifSetDma
// system call delivers its command packets here, and replies are written into the EE's receive buffer with the
// SIF0 DMA interrupt the EE's command library waits for.
// SPDX-License-Identifier: MIT
#include "ee_internal.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

namespace ps2 {

uint8_t* IOP_RAM;

namespace {

constexpr uint32_t IOP_CMDBUF = 0x0001F000;   // where the EE sends commands
constexpr uint32_t SRV_BUFS = 0x001C0000;     // each server's receive buffer: 16 KB apart (16 of them)
constexpr uint32_t HEAP_START = 0x00080000, HEAP_END = 0x001C0000;   // IOP memory the EE allocates
constexpr uint32_t CMD_CHANGE_SADDR = 0x80000000, CMD_SET_SREG = 0x80000001, CMD_INIT_CMD = 0x80000002, CMD_RESET = 0x80000003,
                   CMD_RPC_END = 0x80000008, CMD_RPC_BIND = 0x80000009, CMD_RPC_CALL = 0x8000000A;

std::map<uint32_t, uint32_t> g_sregs;   // SIF registers (1-4 and the system ones 0x8000000x)
uint32_t g_ee_buf = 0;                  // the EE's receive buffer (CHANGE_SADDR)
std::deque<std::vector<uint8_t>> g_out;   // replies waiting for the EE
std::map<uint32_t, uint32_t> g_server_buf;
// CRI's DTX channels: the EE sends a buffer (its last 64 bytes a status block, sequence number in the last word) to
// the IOP buffer, then waits for the IOP to send one back with a higher number
struct Dtx { uint32_t id, ee, size; };
std::map<uint32_t, Dtx> g_dtx;   // by IOP buffer
// CRI's sound output (RNA) on the IOP side: the EE sends decoded PCM chunks into IOP memory through stream slots (DTX 0)
// and gets each back once it has been played. They are held and given back at the playback rate while the output
// they feed is playing (DTX 1 command 2): ADXT starts playing only once enough is waiting.
struct DtxSlot {
    uint32_t ee = 0, iop_sj = 0;                    // the slot's EE address; the IOP stream it feeds
    std::deque<std::array<uint8_t, 16>> held;       // chunks not played yet (as the EE sent them)
    double budget = 0;                              // bytes that may be given back
    size_t drop = 0;                                // the first of them that go back unplayed: their output was closed
};
std::map<uint32_t, DtxSlot> g_dtx_slot;   // by id (function 0x400 gave it)
struct Rna {
    std::vector<uint32_t> sjs; bool on = false; uint32_t rate = 48000;
    std::deque<int16_t> pcm[2];   // what has been "played": waiting for the mixer (audio_mix), one lane a channel
    bool flowing = false;         // the mixer is taking it (it waits for a little to gather first, and again after running dry)
    double pos = 0;               // the mixer's place between two samples
    float gain = 1;               // (command 5: tenths of a decibel, 0 the loudest)
};
std::mutex g_rna_m;   // the outputs and their sound, between the EE's thread and the host's sound thread
std::map<uint32_t, Rna> g_rna;   // the outputs (function 0x408 {channels, -, IOP streams...}) by id
uint64_t g_rna_t = 0;            // when held chunks were last looked at (microseconds)
uint32_t g_pad_area[2];   // the EE's pad areas (two 128-byte frames each), as opened
uint32_t g_pad_frame = 0;
std::vector<std::pair<uint32_t, std::vector<uint8_t>>> g_after_reply;   // commands that follow the RPC's end   // sid -> IOP buffer
std::map<uint32_t, uint32_t> g_heap_used;   // IOP heap blocks: address -> size

uint64_t host_micros() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint32_t heap_alloc(uint32_t size) {
    size = (size + 255) & ~255u;
    uint32_t at = HEAP_START;
    for (auto& [a, n] : g_heap_used) {
        if (a - at >= size) break;
        at = std::max(at, a + n);
    }
    if (at + size > HEAP_END) return 0;
    g_heap_used[at] = size;
    return at;
}

uint32_t iop32(uint32_t a) { uint32_t v; std::memcpy(&v, IOP_RAM + (a & 0x1FFFFF), 4); return v; }
uint32_t rd32(const std::vector<uint8_t>& p, size_t o) { uint32_t v = 0; if (o + 4 <= p.size()) std::memcpy(&v, p.data() + o, 4); return v; }
void put32(std::vector<uint8_t>& p, size_t o, uint32_t v) { if (p.size() < o + 4) p.resize(o + 4); std::memcpy(p.data() + o, &v, 4); }

void send(uint32_t cid, std::vector<uint8_t> pkt) {
    pkt.resize((pkt.size() + 15) & ~15u);
    put32(pkt, 0, (uint32_t)pkt.size() & 0xFF);   // psize, no extra data
    put32(pkt, 4, 0);
    put32(pkt, 8, cid);
    g_out.push_back(std::move(pkt));
}

std::string iop_str(uint32_t a, size_t max = 256) {
    std::string s;
    for (size_t i = 0; i < max; ++i) {
        char ch = (char)IOP_RAM[(a + i) & 0x1FFFFF];
        if (!ch) break;
        s += ch;
    }
    return s;
}

void to_ee(uint32_t ee_addr, const void* p, size_t n) {
    if (!ee_addr || !n) return;
    if ((ee_addr & 0x1FFFFFFF) >= 0x02000000) { log("IOP reply to %08X: outside RAM", ee_addr); return; }
    std::memcpy(EE_RAM + (ee_addr & 0x1FFFFFF), p, n);
}

std::string hexdump(const uint8_t* p, size_t n) {
    std::string s;
    char b[8];
    for (size_t i = 0; i < n; ++i) { std::snprintf(b, sizeof b, "%02X%s", p[i], (i & 3) == 3 ? " " : ""); s += b; }
    return s;
}

// ---- the RPC servers ----

// returns the bytes the server sends back (to the caller's receive buffer)
std::vector<uint8_t> rpc_call(uint32_t sid, uint32_t fn, const uint8_t* in, uint32_t in_size, uint32_t out_size, uint32_t ee_recv) {
    std::vector<uint8_t> out(out_size, 0);
    auto in32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= in_size) std::memcpy(&v, in + o, 4); return v; };
    auto ret32 = [&](size_t o, uint32_t v) { if (o + 4 <= out.size()) std::memcpy(out.data() + o, &v, 4); };
    switch (sid) {
    case 0x80000006: {   // LOADFILE: module loads
        if (fn == 255) {   // its version, which the EE's library checks
            std::memcpy(out.data(), "3000", std::min<size_t>(4, out.size()));
            return out;
        }
        std::string path((const char*)in + 8, strnlen((const char*)in + 8, std::min<uint32_t>(252, in_size > 8 ? in_size - 8 : 0)));
        if (fn == 6) {   // from IOP memory: the module's name from its IOPMOD header
            path = "?";
            for (int k = 0; k < 3; ++k) {
                uint32_t a = in32(4 * (size_t)k) & 0x1FFFFF;
                if (a + 0x100 > 0x200000 || std::memcmp(IOP_RAM + a, "\x7F" "ELF", 4) != 0) continue;
                uint32_t phoff = iop32(a + 28), phn = IOP_RAM[a + 44] | IOP_RAM[a + 45] << 8;
                for (uint32_t i = 0; i < phn && i < 8; ++i) {
                    uint32_t ph = a + phoff + 32 * i;
                    if (iop32(ph) == 0x70000080) { path = iop_str(a + iop32(ph + 4) + 0x1A, 64); break; }
                }
                break;
            }
        }
        log("IOP: load module %s (function %u)", path.c_str(), fn);
        ret32(0, 2);   // a module id
        ret32(4, 0);   // its start result
        return out;
    }
    case 0x80000003: {   // IOP heap
        if (fn == 1) {   // alloc(size)
            uint32_t a = heap_alloc(in32(0));
            if (!a) log("IOP heap: no room for %u bytes", in32(0));
            ret32(0, a);
        } else if (fn == 2) {   // free(address)
            g_heap_used.erase(in32(0));
            ret32(0, 0);
        } else {
            log("IOP heap: function %u (%08X)", fn, in32(0));
            ret32(0, 0);
        }
        return out;
    }
    case 0x80000592:   // CDVD: init
        ret32(0, 1);
        return out;
    case 0x80000593:   // CDVD: S-commands
        switch (fn) {
        case 0x01: {   // ReadClock: result, then the clock in BCD (stat, s, m, h, pad, day, month, year)
            ret32(0, 1);
            uint8_t clk[8] = {0, 0x00, 0x00, 0x12, 0, 0x01, 0x01, 0x07};
            if (out.size() >= 12) std::memcpy(out.data() + 4, clk, 8);
            return out;
        }
        case 0x03: ret32(0, 0x14); return out;   // GetDiskType: a PS2 DVD
        case 0x04: ret32(0, 0); return out;      // GetError: none
        case 0x1C: ret32(0, 0x0A); return out;   // Status: paused (ready)
        default: ret32(0, 1); return out;        // the rest: done (media mode, tray, spindle, ...)
        }
    case 0x80000595: {   // CDVD: N-commands
        if (fn == 1 || fn == 3) {   // Read / DVD read: lsn, sectors, EE buffer
            uint32_t lsn = in32(0), n = in32(4), buf = in32(8);
            std::vector<uint8_t> data((size_t)n * 2048);
            bool ok = g_disc && g_disc->read(lsn, n, data.data());
            if (g_trace >= 1 || !ok) log("CD read: sector %u x %u -> %08X%s", lsn, n, buf, ok ? "" : " (failed)");
            to_ee(buf, data.data(), data.size());
            ret32(0, ok ? 1 : 0);
            // the read's end, as the IOP's CDVD server tells it: its callback command (sceCdCallback)
            std::vector<uint8_t> cb(24);
            put32(cb, 16, fn);
            put32(cb, 20, ok ? 0 : 0x30);
            g_after_reply.push_back({0x80000012, cb});
            return out;
        }
        ret32(0, 1);   // seek, standby, stop, pause, ...
        return out;
    }
    case 0x80000597: {   // CDVD: search file. In: file entry (36 bytes), path (256), the EE's entry to fill
        std::string path((const char*)in + 36, strnlen((const char*)in + 36, 256));
        uint32_t dest = in32(292);
        uint32_t lba = 0, size = 0;
        bool ok = g_disc && g_disc->find(path, lba, size);
        if (g_trace >= 1 || !ok) log("CD search %s: %s (lba %u, %u bytes) -> %08X", path.c_str(), ok ? "found" : "not found", lba, size, dest);
        if (ok) {
            uint8_t ent[36] = {};
            std::memcpy(ent, &lba, 4);
            std::memcpy(ent + 4, &size, 4);
            std::string base = path.substr(path.find_last_of('\\') + 1);
            std::memcpy(ent + 8, base.c_str(), std::min<size_t>(15, base.size()));
            to_ee(dest, ent, sizeof ent);
        }
        ret32(0, ok ? 1 : 0);
        return out;
    }
    case 0x90000200:   // CRI's DTX (EE <-> IOP transfer channels for the ADX driver): create gives a channel id
        // (the ADX driver's other functions: create calls give handles too)
        {
            static uint32_t next = 1;
            if (g_trace >= 1) {
                std::string h;
                for (size_t o = 0; o < std::min<size_t>(in_size, 32); o += 4) { char b[12]; snprintf(b, sizeof b, "%08X ", in32(o)); h += b; }
                log("CRI ADX/DTX: function %u in %u [%s] out %u", fn, in_size, h.c_str(), out_size);
            }
            if (fn == 2 && in_size >= 16) {   // DTX create {id, EE buffer, IOP buffer, size}
                g_dtx[in32(8) & 0x1FFFFF] = Dtx{in32(0), in32(4) & 0x1FFFFFFF, in32(12)};
            }
            uint32_t id = next++;
            // a stream slot opened {EE stream, IOP stream, lane, the slot's EE address}: DTX 0's replies name the slot
            if (fn == 0x400 && in_size >= 16) { DtxSlot& sl = g_dtx_slot[id]; sl = DtxSlot{}; sl.ee = in32(12); sl.iop_sj = in32(4); }
            if (fn == 0x401 && in_size >= 4) g_dtx_slot.erase(in32(0));   // closed
            std::lock_guard<std::mutex> rna_lock(g_rna_m);
            if (fn == 0x409 && in_size >= 4) {   // an output closed: what it hadn't played goes back to the EE. (Left here it
                // took up room in the EE's buffer, and the next movie's sound, so the movie, never started)
                if (auto it = g_rna.find(in32(0)); it != g_rna.end()) {
                    for (auto& [sid, sl] : g_dtx_slot)
                        for (uint32_t sj : it->second.sjs) if (sj == sl.iop_sj) sl.drop = sl.held.size();
                    g_rna.erase(it);
                }
            }
            if (fn == 0x408 && in_size >= 8) {   // an output {channels, -, the IOP stream of each channel}
                Rna& r = g_rna[id];
                r = Rna{};
                for (uint32_t c = 0; c < std::min<uint32_t>(in32(0), 2) && 8 + 4 * c + 4 <= in_size; ++c) r.sjs.push_back(in32(8 + 4 * c));
                if (g_trace >= 1) log("RNA %X created", id);
            }
            ret32(0, id);
            return out;
        }
    case 0x80000100: case 0x80000101: {   // padman: the command is the first word, results in the fourth
        uint32_t cmd = in32(0);
        if (out.size() >= in_size) std::memcpy(out.data(), in, std::min<size_t>(in_size, out.size()));
        uint32_t r = 1;
        switch (cmd) {
        case 0x01: {   // open(port, slot, pad area)
            uint32_t port = in32(4), slot = in32(8), area = in32(16);
            if (g_trace >= 1) log("pad: port %u slot %u at %08X", port, slot, area);
            if (port < 2 && slot == 0) g_pad_area[port] = area;
            break;
        }
        case 0x0C: r = 2; break;        // ports
        case 0x0D: r = 1; break;        // slots
        case 0x12: r = 0x0400; break;   // the module's version (4.0)
        case 0x0E: if (in32(4) < 2) g_pad_area[in32(4)] = 0; break;   // close
        }
        ret32(12, r);
        return out;
    }
    case 0x00123456: {   // SCREAM / 989snd (scream.cpp): one command (the function), or function 50, a batch {count, then
        // for each: command and size (16 bits each), arguments}. The reply: -1, a word for each command, -1 (the EE's
        // library takes the -1s as "answered")
        std::vector<uint32_t> results;
        if (fn == 50) {
            uint32_t n = in32(0), o = 4;
            for (uint32_t i = 0; i < n && o + 4 <= in_size; ++i) {
                uint16_t cmd, sz;
                std::memcpy(&cmd, in + o, 2);
                std::memcpy(&sz, in + o + 2, 2);
                if (o + 4 + sz > in_size) break;
                results.push_back(scream_command(cmd, in + o + 4, sz));
                o += 4 + sz;
            }
        } else results.push_back(scream_command(fn, in, in_size));
        for (size_t o = 0; o + 4 <= out.size(); o += 4) ret32(o, 0);
        ret32(0, 0xFFFFFFFF);
        for (size_t i = 0; i < results.size(); ++i) ret32(4 + 4 * i, results[i]);
        if (out.size() >= 8) ret32(out.size() - 4, 0xFFFFFFFF);
        return out;
    }
    case 0x00123457: {   // its loader channel: anything but -1 means answered. 59 loads a bank from the EE's memory
        for (size_t o = 0; o + 4 <= out.size(); o += 4) ret32(o, 0);
        if (fn == 59 && in_size >= 4) ret32(0, scream_load_bank(in32(0)));
        return out;
    }
    case 0x80000400:   // mcserv: memory cards (mcserv.cpp)
        mc_rpc(fn, in, in_size, out);
        return out;
    case 0x80000900: {   // mtapman (multitap): none connected
        if (out.size() >= in_size) std::memcpy(out.data(), in, std::min<size_t>(in_size, out.size()));
        uint32_t cmd = fn;
        uint32_t r = cmd == 5 ? 0x0310 : cmd == 3 ? 0 : 1;   // version 3.16; connected: no
        ret32(4, r);
        ret32(12, r);
        return out;
    }
    case 0x8000059C:   // CDVD: disk ready
        ret32(0, 2);
        return out;
    default:
        break;
    }
    static std::map<uint64_t, int> seen;
    if (seen[((uint64_t)sid << 32) | fn]++ < 2)
    log("IOP: RPC %08X function %u not done yet: in %u bytes [%s] out %u to %08X", sid, fn, in_size,
        hexdump(in, std::min<uint32_t>(in_size, 48)).c_str(), out_size, ee_recv);
    return out;
}

void handle_cmd(const uint8_t* p, uint32_t psize) {
    std::vector<uint8_t> pkt(p, p + psize);
    uint32_t cid = rd32(pkt, 8);
    if (g_trace >= 1) log("SIF command %08X (%u bytes)", cid, psize);
    switch (cid) {
    case CMD_CHANGE_SADDR:
        g_ee_buf = rd32(pkt, 16);
        if (g_trace >= 1) log("  the EE receives at %08X", g_ee_buf);
        return;
    case CMD_SET_SREG:
        return;
    case CMD_INIT_CMD: {
        // opt 0: the EE's receive buffer (as CHANGE_SADDR); opt 1: the RPC layer starting, answered with
        // SET_SREG 0 = 1
        if (g_trace >= 1) log("  init: opt %u, %08X", rd32(pkt, 12), rd32(pkt, 16));
        if (rd32(pkt, 12) == 0) {
            if (psize >= 20) g_ee_buf = rd32(pkt, 16);
            return;
        }
        std::vector<uint8_t> r(24);
        put32(r, 16, 0);
        put32(r, 20, 1);
        send(CMD_SET_SREG, r);
        return;
    }
    case CMD_RESET: {
        std::string img((const char*)pkt.data() + 24, strnlen((const char*)pkt.data() + 24, psize > 24 ? psize - 24 : 0));
        log("IOP reset: %s", img.c_str());
        for (auto it = g_sregs.begin(); it != g_sregs.end();) it = it->first & 0x80000000u ? g_sregs.erase(it) : std::next(it);
        g_ee_buf = 0;
        g_out.clear();
        return;
    }
    case CMD_RPC_BIND: {
        uint32_t sid = rd32(pkt, 32);
        if (!g_server_buf.count(sid)) g_server_buf[sid] = SRV_BUFS + 0x4000 * (uint32_t)(g_server_buf.size() % 16);
        if (g_trace >= 1) log("  bind %08X", sid);
        std::vector<uint8_t> r(48);
        put32(r, 16, rd32(pkt, 16));   // rec_id
        put32(r, 20, rd32(pkt, 20));   // pkt_addr
        put32(r, 24, rd32(pkt, 24));   // rpc_id
        put32(r, 28, rd32(pkt, 28));   // client
        put32(r, 32, CMD_RPC_BIND);
        put32(r, 36, 0x00010000 | (sid & 0xFFFF));   // "server": any non-zero value the EE hands back
        put32(r, 40, g_server_buf[sid]);              // buff
        put32(r, 44, g_server_buf[sid] + 0x2000);     // cbuf
        send(CMD_RPC_END, r);
        return;
    }
    case CMD_RPC_CALL: {
        uint32_t fn = rd32(pkt, 32), send_size = rd32(pkt, 36), recv = rd32(pkt, 40), recv_size = rd32(pkt, 44);
        uint32_t server = rd32(pkt, 52);
        uint32_t sid = 0;
        for (auto& [s, b] : g_server_buf) if ((0x00010000 | (s & 0xFFFF)) == server) sid = s;
        uint32_t buf = g_server_buf.count(sid) ? g_server_buf[sid] : 0;
        if (g_trace >= 1) log("  call %08X function %u (%u -> %u bytes)", sid, fn, send_size, recv_size);
        std::vector<uint8_t> res = rpc_call(sid, fn, IOP_RAM + (buf & 0x1FFFFF), send_size, recv_size, recv);
        if (recv && !res.empty()) to_ee(recv, res.data(), std::min<size_t>(res.size(), recv_size));
        std::vector<uint8_t> r(48);
        put32(r, 16, rd32(pkt, 16));
        put32(r, 20, rd32(pkt, 20));
        put32(r, 24, rd32(pkt, 24));
        put32(r, 28, rd32(pkt, 28));
        put32(r, 32, CMD_RPC_CALL);
        put32(r, 36, server);
        put32(r, 40, buf);
        put32(r, 44, buf + 0x2000);
        send(CMD_RPC_END, r);
        for (auto& [cid, p] : g_after_reply) send(cid, p);
        g_after_reply.clear();
        return;
    }
    default:
        log("SIF command %08X not done yet", cid);
        return;
    }
}

} // namespace

void sif_init() {
    g_sregs[2] = IOP_CMDBUF;                   // SUBADDR: the IOP's command buffer
    g_sregs[4] = 0x10000 | 0x20000 | 0x40000;  // SMFLAG: SIF ready, commands ready, IOP booted
}

uint32_t sif_get_reg(uint32_t r) {
    if (r == 4) return 0x10000 | 0x20000 | 0x40000;
    auto it = g_sregs.find(r);
    return it == g_sregs.end() ? 0 : it->second;
}

void sif_set_reg(uint32_t r, uint32_t v) {
    if (r == 4 || r == 3) return;   // flag registers: writes clear / set bits that this IOP keeps on
    g_sregs[r] = v;
}

// The game's sound, 48 kHz stereo, for the host's sound output (which asks for it as it plays): the CRI outputs' PCM
// brought to 48 kHz, and the SCREAM driver's sounds
void audio_mix(int16_t* out, int frames) {
    std::vector<float> acc((size_t)frames * 2, 0.f);
    {
        std::lock_guard<std::mutex> rna_lock(g_rna_m);
        for (auto& [id, r] : g_rna) {
            size_t ch = std::min<size_t>(r.sjs.size(), 2);
            if (!ch) continue;
            double step = r.rate / 48000.0;
            for (int i = 0; i < frames; ++i) {
                size_t have = r.pcm[0].size();
                for (size_t c = 1; c < ch; ++c) have = std::min(have, r.pcm[c].size());
                if (have < 2) { r.flowing = false; break; }
                if (!r.flowing) {   // (80 ms in hand: the chunks arrive in bursts)
                    if (have < r.rate * 2 / 25) break;
                    r.flowing = true;
                }
                float v[2];
                for (size_t c = 0; c < ch; ++c) v[c] = r.pcm[c][0] + (r.pcm[c][1] - r.pcm[c][0]) * (float)r.pos;
                if (ch == 1) v[1] = v[0];
                acc[2 * i] += v[0] * r.gain;
                acc[2 * i + 1] += v[1] * r.gain;
                r.pos += step;
                while (r.pos >= 1 && have >= 2) {
                    r.pos -= 1;
                    for (size_t c = 0; c < ch; ++c) r.pcm[c].pop_front();
                    --have;
                }
            }
        }
    }
    for (int i = 0; i < frames * 2; ++i) out[i] = (int16_t)std::clamp(acc[i], -32768.f, 32767.f);
    scream_mix(out, frames);
}

// the IOP's side of a DTX exchange: stream data sent to the IOP is taken at once (its
// chunks go back to the EE stream's free lane); commands are taken and nothing is reported back
void dtx_received(const Dtx& d, uint32_t iop) {
    uint8_t* b = IOP_RAM + iop;
    uint32_t seq;
    std::memcpy(&seq, b + d.size - 4, 4);
    std::vector<uint8_t> reply(d.size, 0);
    std::lock_guard<std::mutex> rna_lock(g_rna_m);
    if (d.id == 0) {   // stream data: {count, -, -, -, entries of 16 bytes: kind, lane, -, -, slot id, chunk (address, size)}
        uint32_t n;
        std::memcpy(&n, b, 4);
        n = std::min<uint32_t>(n, (d.size - 0x50) / 16);
        for (uint32_t i = 0; i < n; ++i) {
            std::array<uint8_t, 16> e;
            std::memcpy(e.data(), b + 0x10 + 16 * i, 16);
            uint32_t sid;
            std::memcpy(&sid, e.data() + 4, 4);
            auto it = g_dtx_slot.find(sid);
            if (it != g_dtx_slot.end()) it->second.held.push_back(e);
        }
        // time passes for the outputs that are on; what they have played goes back (to the free lane, the slot named by
        // its EE address)
        uint64_t now = host_micros();
        double dt = g_rna_t ? (double)(now - g_rna_t) / 1e6 : 0;
        g_rna_t = now;
        if (dt > 0.25) dt = 0.25;
        uint32_t m = 0, cap = (d.size - 0x50) / 16;
        for (auto& [sid, sl] : g_dtx_slot) {
            Rna* r = nullptr;
            for (auto& [rid, rr] : g_rna)
                for (uint32_t sj : rr.sjs) if (sj == sl.iop_sj) r = &rr;
            bool playing = r ? r->on : true;   // a slot feeding no known output: played at once
            if (!playing) sl.budget = 0;
            else sl.budget += r ? dt * r->rate * 2 : 1e12;
            while (!sl.held.empty() && m < cap) {
                std::array<uint8_t, 16> e = sl.held.front();
                uint32_t size;
                std::memcpy(&size, e.data() + 12, 4);
                if (sl.drop) sl.drop--;
                else if (!playing || sl.budget < size) break;
                else {
                    sl.budget -= size;
                    if (r) {   // its samples (16 bits, one channel) are heard now
                        uint32_t addr;
                        std::memcpy(&addr, e.data() + 8, 4);
                        addr &= 0x1FFFFF;
                        size_t c = 0;
                        while (c + 1 < r->sjs.size() && r->sjs[c] != sl.iop_sj) ++c;
                        if (c < 2 && addr + size <= 0x200000) {
                            std::deque<int16_t>& q = r->pcm[c];
                            for (uint32_t o = 0; o + 2 <= size; o += 2) { int16_t v; std::memcpy(&v, IOP_RAM + addr + o, 2); q.push_back(v); }
                            while (q.size() > r->rate) q.pop_front();   // (nobody listening: a second is kept)
                        }
                    }
                }
                sl.held.pop_front();
                e[0] = 0;
                e[1] = 0;
                std::memcpy(e.data() + 4, &sl.ee, 4);
                std::memcpy(reply.data() + 0x10 + 16 * m++, e.data(), 16);
            }
            if (sl.held.empty() && sl.budget > 65536) sl.budget = 65536;   // nothing waiting: no credit piles up
        }
        std::memcpy(reply.data(), &m, 4);
    }
    if (d.id == 1) {   // output commands {command, output, value, -}: 2 is the play switch, 4 sets the sample rate
        uint32_t n;
        std::memcpy(&n, b, 4);
        n = std::min<uint32_t>(n, (d.size - 0x50) / 16);
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t e[4];
            std::memcpy(e, b + 0x10 + 16 * i, 16);
            auto it = g_rna.find(e[1]);
            if (it == g_rna.end()) continue;
            if ((e[0] & 0xFFFF) == 2) { it->second.on = e[2] != 0; if (g_trace >= 1) log("RNA %X: %s", e[1], e[2] ? "on" : "off"); }
            if ((e[0] & 0xFFFF) == 4 && e[2] >= 8000 && e[2] <= 96000) it->second.rate = e[2];
            if ((e[0] & 0xFFFF) == 5) it->second.gain = (int32_t)e[2] >= 0 ? 1.f : std::pow(10.f, std::max((int32_t)e[2], -960) / 200.f);
        }
    }
    if (g_trace >= 1) {
        uint32_t n0; std::memcpy(&n0, b, 4);
        if (n0 && n0 < 128) {
            std::string h;
            for (uint32_t i = 0; i < std::min<uint32_t>(n0, 6); ++i) {
                uint32_t e[4]; std::memcpy(e, b + 0x10 + 16 * i, 16);
                char t[48]; snprintf(t, sizeof t, " [%08X %08X %08X %08X]", e[0], e[1], e[2], e[3]); h += t;
            }
            log("DTX %u: sequence %u, %u entries%s", d.id, seq, n0, h.c_str());
        }
    }
    uint32_t ack = seq + 1;
    std::memcpy(reply.data() + d.size - 4, &ack, 4);
    to_ee(d.ee, reply.data(), reply.size());
}

int sif_set_dma(uint32_t list, int n) {
    for (int i = 0; i < n; ++i) {
        uint32_t src = r32(list + 16 * i), dst = r32(list + 16 * i + 4), size = r32(list + 16 * i + 8);
        size = (size + 3) & ~3u;
        dst &= 0x1FFFFF;
        if (dst + size > 0x200000) { log("SIF DMA past the IOP's memory: %08X +%X", dst, size); continue; }
        for (uint32_t k = 0; k < size; k += 4) {
            uint32_t v = LW(src + k);
            std::memcpy(IOP_RAM + dst + k, &v, 4);
        }
        if (dst != IOP_CMDBUF && g_trace >= 1) {
            static int shown = 0;
            if (shown++ < 400) {
                std::string h;
                for (uint32_t k = 0; k < std::min<uint32_t>(size, 48); k += 4) { char b[12]; snprintf(b, sizeof b, "%08X ", LW(src + k)); h += b; }
                log("SIF DMA %08X -> IOP %06X +%X [%s]", src, dst, size, h.c_str());
            }
        }
        if (auto it = g_dtx.find(dst); it != g_dtx.end() && size >= 0x40) dtx_received(it->second, dst);
        if (dst == IOP_CMDBUF) {
            uint32_t psize = IOP_RAM[dst];
            handle_cmd(IOP_RAM + dst, psize ? psize : size);
        }
    }
    return 1;
}

// padman's side: the pad's state written into the EE's pad area (a DualShock 2 in analog mode), alternating frames
void pad_vsync() {
    g_pad_frame++;
    for (int port = 0; port < 2; ++port) {
        uint32_t area = g_pad_area[port];
        if (!area || (area & 0x1FFFFFFF) + 256 > 0x02000000) continue;
        uint8_t f[128] = {};
        bool on = port == 0;
        f[0] = 0;
        f[1] = 0x73;
        uint16_t b = on ? g_pad_buttons : 0xFFFF;
        f[2] = (uint8_t)b;
        f[3] = (uint8_t)(b >> 8);
        for (int i = 0; i < 4; ++i) f[4 + i] = on ? g_pad_axes[i] : 0x80;
        for (int i = 8; i < 20; ++i) f[i] = 0;   // pressures
        // the pad area as SCE's libpad 4.0 reads it (offsets checked against its padInfoMode / padGetState)
        uint16_t modes[4] = {0x41, 0x73, 0x79, 0};
        std::memcpy(f + 0x50, modes, 8);
        std::memcpy(f + 0x58, &g_pad_frame, 4);
        uint32_t len = 32;
        std::memcpy(f + 0x60, &len, 4);
        f[0x64] = 0;             // has mode info (1: none)
        f[0x65] = 0x73;          // current mode: analog
        f[0x66] = 3;             // model: DualShock 2
        f[0x67] = 1;             // button data ready
        f[0x68] = 3;             // modes
        f[0x69] = 1;             // current mode's place in the table
        f[0x6A] = 2;             // actuators
        f[0x70] = on ? 6 : 0;    // state: stable / disconnected
        f[0x71] = 0;             // request state: done
        f[0x72] = on ? 1 : 0;    // connected
        for (int i = 0; i < 12; ++i) {   // button pressures: right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2
            static const int bit[12] = {5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9};
            f[8 + i] = on && !(b >> bit[i] & 1) ? 0xFF : 0;
        }
        to_ee(area + 128 * (g_pad_frame & 1), f, sizeof f);
    }
}

void iop_poll() {
    if (g_out.empty() || !g_ee_buf) return;
    if (g_pend_dmac & (1u << 5)) return;   // the last packet is still in the buffer, not read yet
    std::vector<uint8_t> p = std::move(g_out.front());
    g_out.pop_front();
    to_ee(g_ee_buf, p.data(), p.size());
    raise_dmac(5);
}

} // namespace ps2
