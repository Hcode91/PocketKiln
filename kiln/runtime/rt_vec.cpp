// PocketKiln runtime - MMX / SSE / SSE2 instructions not inlined by the recompiler.
// SPDX-License-Identifier: MIT
#include "rt_host.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace krt;

namespace {

uint32_t* gpr(KCpu* c, int idx) {
    uint32_t* regs[] = {&c->eax, &c->ecx, &c->edx, &c->ebx, &c->esp, &c->ebp, &c->esi, &c->edi};
    return regs[idx - 100];
}

int16_t sat16(int32_t v) { return (int16_t)std::clamp(v, -32768, 32767); }
uint8_t satu8(int32_t v) { return (uint8_t)std::clamp(v, 0, 255); }
uint16_t satu16(int32_t v) { return (uint16_t)std::clamp(v, 0, 65535); }

bool cmp_pred(double a, double b, uint32_t p) {
    bool un = a != a || b != b;
    switch (p & 7) {
    case 0: return !un && a == b;
    case 1: return !un && a < b;
    case 2: return !un && a <= b;
    case 3: return un;
    case 4: return un || a != b;
    case 5: return un || !(a < b);
    case 6: return un || !(a <= b);
    default: return !un;
    }
}

int32_t cvt_round(KCpu* c, double v, bool trunc_) {
    double r;
    if (trunc_) r = std::trunc(v);
    else {
        switch ((c->mxcsr >> 13) & 3) {
        case 0: r = std::nearbyint(v); break;
        case 1: r = std::floor(v); break;
        case 2: r = std::ceil(v); break;
        default: r = std::trunc(v); break;
        }
    }
    if (!(r >= -2147483648.0 && r <= 2147483647.0)) return (int32_t)0x80000000;
    return (int32_t)r;
}

// Packed integer ops shared by MMX (n=8) and SSE2 (n=16). Returns false if not handled.
bool packed_int(int m, KXmm& d, const KXmm& s, int n, uint32_t imm, bool imm_shift) {
    int w = n / 2, dw = n / 4, q = n / 8;
    switch (m) {
    case ZYDIS_MNEMONIC_PAND: for (int i = 0; i < q; ++i) d.q[i] &= s.q[i]; return true;
    case ZYDIS_MNEMONIC_POR: for (int i = 0; i < q; ++i) d.q[i] |= s.q[i]; return true;
    case ZYDIS_MNEMONIC_PXOR: for (int i = 0; i < q; ++i) d.q[i] ^= s.q[i]; return true;
    case ZYDIS_MNEMONIC_PADDW: for (int i = 0; i < w; ++i) d.w[i] += s.w[i]; return true;
    case ZYDIS_MNEMONIC_PADDD: for (int i = 0; i < dw; ++i) d.d[i] += s.d[i]; return true;
    case ZYDIS_MNEMONIC_PADDQ: for (int i = 0; i < q; ++i) d.q[i] += s.q[i]; return true;
    case ZYDIS_MNEMONIC_PADDSW: for (int i = 0; i < w; ++i) d.sw[i] = sat16(d.sw[i] + s.sw[i]); return true;
    case ZYDIS_MNEMONIC_PADDUSB: for (int i = 0; i < n; ++i) d.b[i] = satu8(d.b[i] + s.b[i]); return true;
    case ZYDIS_MNEMONIC_PADDUSW: for (int i = 0; i < w; ++i) d.w[i] = satu16(d.w[i] + s.w[i]); return true;
    case ZYDIS_MNEMONIC_PSUBB: for (int i = 0; i < n; ++i) d.b[i] -= s.b[i]; return true;
    case ZYDIS_MNEMONIC_PSUBD: for (int i = 0; i < dw; ++i) d.d[i] -= s.d[i]; return true;
    case ZYDIS_MNEMONIC_PSUBQ: for (int i = 0; i < q; ++i) d.q[i] -= s.q[i]; return true;
    case ZYDIS_MNEMONIC_PSUBSW: for (int i = 0; i < w; ++i) d.sw[i] = sat16(d.sw[i] - s.sw[i]); return true;
    case ZYDIS_MNEMONIC_PAVGB: for (int i = 0; i < n; ++i) d.b[i] = (uint8_t)((d.b[i] + s.b[i] + 1) >> 1); return true;
    case ZYDIS_MNEMONIC_PAVGW: for (int i = 0; i < w; ++i) d.w[i] = (uint16_t)((d.w[i] + s.w[i] + 1) >> 1); return true;
    case ZYDIS_MNEMONIC_PCMPEQD: for (int i = 0; i < dw; ++i) d.d[i] = d.d[i] == s.d[i] ? 0xFFFFFFFFu : 0; return true;
    case ZYDIS_MNEMONIC_PMAXSW: for (int i = 0; i < w; ++i) d.sw[i] = std::max(d.sw[i], s.sw[i]); return true;
    case ZYDIS_MNEMONIC_PMULLW: for (int i = 0; i < w; ++i) d.w[i] = (uint16_t)(d.sw[i] * s.sw[i]); return true;
    case ZYDIS_MNEMONIC_PMULHW: for (int i = 0; i < w; ++i) d.sw[i] = (int16_t)((d.sw[i] * s.sw[i]) >> 16); return true;
    case ZYDIS_MNEMONIC_PMADDWD: {
        KXmm r{};
        for (int i = 0; i < dw; ++i) r.sd[i] = d.sw[2 * i] * s.sw[2 * i] + d.sw[2 * i + 1] * s.sw[2 * i + 1];
        memcpy(&d, &r, n);
        return true;
    }
    case ZYDIS_MNEMONIC_PACKSSDW: {
        KXmm r{};
        for (int i = 0; i < dw; ++i) { r.sw[i] = sat16(d.sd[i]); r.sw[dw + i] = sat16(s.sd[i]); }
        memcpy(&d, &r, n);
        return true;
    }
    case ZYDIS_MNEMONIC_PACKUSWB: {
        KXmm r{};
        for (int i = 0; i < w; ++i) { r.b[i] = satu8(d.sw[i]); r.b[w + i] = satu8(s.sw[i]); }
        memcpy(&d, &r, n);
        return true;
    }
    case ZYDIS_MNEMONIC_PUNPCKLBW: {
        KXmm r{};
        for (int i = 0; i < n / 2; ++i) { r.b[2 * i] = d.b[i]; r.b[2 * i + 1] = s.b[i]; }
        memcpy(&d, &r, n);
        return true;
    }
    case ZYDIS_MNEMONIC_PUNPCKHBW: {
        KXmm r{};
        for (int i = 0; i < n / 2; ++i) { r.b[2 * i] = d.b[n / 2 + i]; r.b[2 * i + 1] = s.b[n / 2 + i]; }
        memcpy(&d, &r, n);
        return true;
    }
    case ZYDIS_MNEMONIC_PANDN: for (int i = 0; i < q; ++i) d.q[i] = ~d.q[i] & s.q[i]; return true;
    case ZYDIS_MNEMONIC_PADDB: for (int i = 0; i < n; ++i) d.b[i] += s.b[i]; return true;
    case ZYDIS_MNEMONIC_PADDSB: for (int i = 0; i < n; ++i) d.sb[i] = (int8_t)std::clamp(d.sb[i] + s.sb[i], -128, 127); return true;
    case ZYDIS_MNEMONIC_PSUBW: for (int i = 0; i < w; ++i) d.w[i] -= s.w[i]; return true;
    case ZYDIS_MNEMONIC_PSUBSB: for (int i = 0; i < n; ++i) d.sb[i] = (int8_t)std::clamp(d.sb[i] - s.sb[i], -128, 127); return true;
    case ZYDIS_MNEMONIC_PSUBUSB: for (int i = 0; i < n; ++i) d.b[i] = satu8(d.b[i] - s.b[i]); return true;
    case ZYDIS_MNEMONIC_PSUBUSW: for (int i = 0; i < w; ++i) d.w[i] = satu16(d.w[i] - s.w[i]); return true;
    case ZYDIS_MNEMONIC_PCMPEQB: for (int i = 0; i < n; ++i) d.b[i] = d.b[i] == s.b[i] ? 0xFF : 0; return true;
    case ZYDIS_MNEMONIC_PCMPEQW: for (int i = 0; i < w; ++i) d.w[i] = d.w[i] == s.w[i] ? 0xFFFF : 0; return true;
    case ZYDIS_MNEMONIC_PCMPGTB: for (int i = 0; i < n; ++i) d.b[i] = d.sb[i] > s.sb[i] ? 0xFF : 0; return true;
    case ZYDIS_MNEMONIC_PCMPGTW: for (int i = 0; i < w; ++i) d.w[i] = d.sw[i] > s.sw[i] ? 0xFFFF : 0; return true;
    case ZYDIS_MNEMONIC_PCMPGTD: for (int i = 0; i < dw; ++i) d.d[i] = d.sd[i] > s.sd[i] ? 0xFFFFFFFFu : 0; return true;
    case ZYDIS_MNEMONIC_PMINSW: for (int i = 0; i < w; ++i) d.sw[i] = std::min(d.sw[i], s.sw[i]); return true;
    case ZYDIS_MNEMONIC_PMAXUB: for (int i = 0; i < n; ++i) d.b[i] = std::max(d.b[i], s.b[i]); return true;
    case ZYDIS_MNEMONIC_PMINUB: for (int i = 0; i < n; ++i) d.b[i] = std::min(d.b[i], s.b[i]); return true;
    case ZYDIS_MNEMONIC_PMULHUW: for (int i = 0; i < w; ++i) d.w[i] = (uint16_t)(((uint32_t)d.w[i] * s.w[i]) >> 16); return true;
    case ZYDIS_MNEMONIC_PMULUDQ: for (int i = 0; i < q; ++i) d.q[i] = (uint64_t)d.d[2 * i] * s.d[2 * i]; return true;
    case ZYDIS_MNEMONIC_PSADBW: {
        for (int i = 0; i < q; ++i) { uint32_t sum = 0; for (int k = 0; k < 8; ++k) sum += (uint32_t)std::abs(d.b[8 * i + k] - s.b[8 * i + k]); d.q[i] = sum; }
        return true;
    }
    case ZYDIS_MNEMONIC_PACKSSWB: {
        KXmm r{};
        for (int i = 0; i < w; ++i) { r.sb[i] = (int8_t)std::clamp((int)d.sw[i], -128, 127); r.sb[w + i] = (int8_t)std::clamp((int)s.sw[i], -128, 127); }
        memcpy(&d, &r, n);
        return true;
    }
    case ZYDIS_MNEMONIC_PUNPCKLWD: case ZYDIS_MNEMONIC_PUNPCKHWD: {
        KXmm r{};
        int off = m == ZYDIS_MNEMONIC_PUNPCKHWD ? w / 2 : 0;
        for (int i = 0; i < w / 2; ++i) { r.w[2 * i] = d.w[off + i]; r.w[2 * i + 1] = s.w[off + i]; }
        memcpy(&d, &r, n);
        return true;
    }
    case ZYDIS_MNEMONIC_PUNPCKLDQ: case ZYDIS_MNEMONIC_PUNPCKHDQ: {
        KXmm r{};
        int off = m == ZYDIS_MNEMONIC_PUNPCKHDQ ? dw / 2 : 0;
        for (int i = 0; i < dw / 2; ++i) { r.d[2 * i] = d.d[off + i]; r.d[2 * i + 1] = s.d[off + i]; }
        memcpy(&d, &r, n);
        return true;
    }
    case ZYDIS_MNEMONIC_PUNPCKLQDQ: d.q[1] = s.q[0]; return true;
    case ZYDIS_MNEMONIC_PUNPCKHQDQ: d.q[0] = d.q[1]; d.q[1] = s.q[1]; return true;
    case ZYDIS_MNEMONIC_PSLLW: case ZYDIS_MNEMONIC_PSLLD: case ZYDIS_MNEMONIC_PSRLD: {
        uint64_t cnt = imm_shift ? imm : s.q[0];
        if (m == ZYDIS_MNEMONIC_PSLLW) for (int i = 0; i < w; ++i) d.w[i] = cnt > 15 ? 0 : (uint16_t)(d.w[i] << cnt);
        if (m == ZYDIS_MNEMONIC_PSLLD) for (int i = 0; i < dw; ++i) d.d[i] = cnt > 31 ? 0 : d.d[i] << cnt;
        if (m == ZYDIS_MNEMONIC_PSRLD) for (int i = 0; i < dw; ++i) d.d[i] = cnt > 31 ? 0 : d.d[i] >> cnt;
        return true;
    }
    case ZYDIS_MNEMONIC_PSLLQ: case ZYDIS_MNEMONIC_PSRLQ: case ZYDIS_MNEMONIC_PSRLW:
    case ZYDIS_MNEMONIC_PSRAW: case ZYDIS_MNEMONIC_PSRAD: {
        uint64_t cnt = imm_shift ? imm : s.q[0];
        for (int i = 0; i < q && (m == ZYDIS_MNEMONIC_PSLLQ || m == ZYDIS_MNEMONIC_PSRLQ); ++i)
            d.q[i] = cnt > 63 ? 0 : (m == ZYDIS_MNEMONIC_PSLLQ ? d.q[i] << cnt : d.q[i] >> cnt);
        if (m == ZYDIS_MNEMONIC_PSRLW) for (int i = 0; i < w; ++i) d.w[i] = cnt > 15 ? 0 : (uint16_t)(d.w[i] >> cnt);
        if (m == ZYDIS_MNEMONIC_PSRAW) for (int i = 0; i < w; ++i) d.sw[i] = (int16_t)(d.sw[i] >> (cnt > 15 ? 15 : cnt));
        if (m == ZYDIS_MNEMONIC_PSRAD) for (int i = 0; i < dw; ++i) d.sd[i] = d.sd[i] >> (cnt > 31 ? 31 : cnt);
        return true;
    }
    default: return false;
    }
}

} // namespace

extern "C" void kiln_mmx_op(KCpu* c, uint32_t va, int m, int dst, int src, uint32_t ea, int src_mem, uint32_t imm) {
    KXmm d{}, s{};
    if (dst >= 0 && dst < 8) d.q[0] = c->mm[dst];
    if (src_mem) s.q[0] = rd64(ea);
    else if (src >= 0 && src < 8) s.q[0] = c->mm[src];
    bool imm_shift = src < 0 && !src_mem;
    switch (m) {
    case ZYDIS_MNEMONIC_PSHUFW:
        for (int i = 0; i < 4; ++i) d.w[i] = s.w[(imm >> (2 * i)) & 3];
        break;
    case ZYDIS_MNEMONIC_PEXTRW:
        *gpr(c, dst) = c->mm[src] >> (16 * (imm & 3)) & 0xFFFF;
        return;
    case ZYDIS_MNEMONIC_PMOVMSKB: {
        uint32_t v = 0;
        for (int i = 0; i < 8; ++i) v |= (uint32_t)((c->mm[src] >> (8 * i + 7)) & 1) << i;
        *gpr(c, dst) = v;
        return;
    }
    case ZYDIS_MNEMONIC_PINSRW: {
        uint16_t v = src_mem ? rd16(ea) : (uint16_t)*gpr(c, src);
        d.w[imm & 3] = v;
        break;
    }
    case ZYDIS_MNEMONIC_CVTPS2PI: case ZYDIS_MNEMONIC_CVTTPS2PI: {
        KXmm x{};
        if (src_mem) x.q[0] = rd64(ea); else x = c->xmm[src];
        bool t = m == ZYDIS_MNEMONIC_CVTTPS2PI;
        d.sd[0] = cvt_round(c, x.f[0], t);
        d.sd[1] = cvt_round(c, x.f[1], t);
        break;
    }
    default:
        if (!packed_int(m, d, s, 8, imm, imm_shift))
            kiln_unimpl(c, va, ZydisMnemonicGetString((ZydisMnemonic)m));
    }
    c->mm[dst] = d.q[0];
}

extern "C" void kiln_sse_op(KCpu* c, uint32_t va, int m, int dst, int src, uint32_t ea, int src_mem, uint32_t imm) {
    // operations whose destination is a general register
    if (dst >= 100) {
        uint32_t* r = gpr(c, dst);
        switch (m) {
        case ZYDIS_MNEMONIC_CVTSD2SI: case ZYDIS_MNEMONIC_CVTTSD2SI: {
            double v = src_mem ? rdf64(ea) : c->xmm[src].fd[0];
            *r = (uint32_t)cvt_round(c, v, m == ZYDIS_MNEMONIC_CVTTSD2SI);
            return;
        }
        case ZYDIS_MNEMONIC_CVTSS2SI: case ZYDIS_MNEMONIC_CVTTSS2SI: {
            double v = src_mem ? rdf32(ea) : c->xmm[src].f[0];
            *r = (uint32_t)cvt_round(c, v, m == ZYDIS_MNEMONIC_CVTTSS2SI);
            return;
        }
        case ZYDIS_MNEMONIC_PEXTRW: *r = c->xmm[src].w[imm & 7]; return;
        case ZYDIS_MNEMONIC_MOVMSKPS: {   // sign bits of the four floats
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i) v |= (c->xmm[src].d[i] >> 31) << i;
            *r = v;
            return;
        }
        case ZYDIS_MNEMONIC_MOVMSKPD:
            *r = (uint32_t)(c->xmm[src].q[0] >> 63) | (uint32_t)(c->xmm[src].q[1] >> 63) << 1;
            return;
        case ZYDIS_MNEMONIC_PMOVMSKB: {
            uint32_t v = 0;
            for (int i = 0; i < 16; ++i) v |= (uint32_t)(c->xmm[src].b[i] >> 7) << i;
            *r = v;
            return;
        }
        default: kiln_unimpl(c, va, ZydisMnemonicGetString((ZydisMnemonic)m)); return;
        }
    }
    KXmm& d = c->xmm[dst & 7];
    KXmm s{};
    if (src_mem) rd128(ea, &s);
    else if (src >= 0 && src < 8) s = c->xmm[src];
    bool imm_shift = src < 0 && !src_mem;

    switch (m) {
    case ZYDIS_MNEMONIC_ADDPS: for (int i = 0; i < 4; ++i) d.f[i] += s.f[i]; return;
    case ZYDIS_MNEMONIC_SUBPS: for (int i = 0; i < 4; ++i) d.f[i] -= s.f[i]; return;
    case ZYDIS_MNEMONIC_MULPS: for (int i = 0; i < 4; ++i) d.f[i] *= s.f[i]; return;
    case ZYDIS_MNEMONIC_DIVPS: for (int i = 0; i < 4; ++i) d.f[i] /= s.f[i]; return;
    case ZYDIS_MNEMONIC_ADDSS: d.f[0] += s.f[0]; return;
    case ZYDIS_MNEMONIC_SUBSS: d.f[0] -= s.f[0]; return;
    case ZYDIS_MNEMONIC_MULSS: d.f[0] *= s.f[0]; return;
    case ZYDIS_MNEMONIC_DIVSS: d.f[0] /= s.f[0]; return;
    case ZYDIS_MNEMONIC_SQRTSS: d.f[0] = std::sqrt(s.f[0]); return;
    case ZYDIS_MNEMONIC_SQRTPS: for (int i = 0; i < 4; ++i) d.f[i] = std::sqrt(s.f[i]); return;
    // reciprocal estimates: the CPU's are approximate (about 12 bits); exact values are within that
    case ZYDIS_MNEMONIC_RSQRTSS: d.f[0] = 1.0f / std::sqrt(s.f[0]); return;
    case ZYDIS_MNEMONIC_RSQRTPS: for (int i = 0; i < 4; ++i) d.f[i] = 1.0f / std::sqrt(s.f[i]); return;
    case ZYDIS_MNEMONIC_RCPSS: d.f[0] = 1.0f / s.f[0]; return;
    case ZYDIS_MNEMONIC_RCPPS: for (int i = 0; i < 4; ++i) d.f[i] = 1.0f / s.f[i]; return;
    case ZYDIS_MNEMONIC_ADDPD: for (int i = 0; i < 2; ++i) d.fd[i] += s.fd[i]; return;
    case ZYDIS_MNEMONIC_SUBPD: for (int i = 0; i < 2; ++i) d.fd[i] -= s.fd[i]; return;
    case ZYDIS_MNEMONIC_MULPD: for (int i = 0; i < 2; ++i) d.fd[i] *= s.fd[i]; return;
    case ZYDIS_MNEMONIC_DIVPD: for (int i = 0; i < 2; ++i) d.fd[i] /= s.fd[i]; return;
    case ZYDIS_MNEMONIC_ADDSD: d.fd[0] += s.fd[0]; return;
    case ZYDIS_MNEMONIC_SUBSD: d.fd[0] -= s.fd[0]; return;
    case ZYDIS_MNEMONIC_MULSD: d.fd[0] *= s.fd[0]; return;
    case ZYDIS_MNEMONIC_DIVSD: d.fd[0] /= s.fd[0]; return;
    case ZYDIS_MNEMONIC_SQRTSD: d.fd[0] = std::sqrt(s.fd[0]); return;
    case ZYDIS_MNEMONIC_ANDPD: case ZYDIS_MNEMONIC_ANDPS: d.q[0] &= s.q[0]; d.q[1] &= s.q[1]; return;
    case ZYDIS_MNEMONIC_ANDNPD: case ZYDIS_MNEMONIC_ANDNPS: d.q[0] = ~d.q[0] & s.q[0]; d.q[1] = ~d.q[1] & s.q[1]; return;
    case ZYDIS_MNEMONIC_ORPD: case ZYDIS_MNEMONIC_ORPS: d.q[0] |= s.q[0]; d.q[1] |= s.q[1]; return;
    case ZYDIS_MNEMONIC_XORPD: case ZYDIS_MNEMONIC_XORPS: d.q[0] ^= s.q[0]; d.q[1] ^= s.q[1]; return;
    case ZYDIS_MNEMONIC_CMPSD: d.q[0] = cmp_pred(d.fd[0], s.fd[0], imm) ? ~0ull : 0; return;
    case ZYDIS_MNEMONIC_CMPPD: for (int i = 0; i < 2; ++i) d.q[i] = cmp_pred(d.fd[i], s.fd[i], imm) ? ~0ull : 0; return;
    case ZYDIS_MNEMONIC_CMPSS: d.d[0] = cmp_pred(d.f[0], s.f[0], imm) ? ~0u : 0; return;
    case ZYDIS_MNEMONIC_CMPPS: for (int i = 0; i < 4; ++i) d.d[i] = cmp_pred(d.f[i], s.f[i], imm) ? ~0u : 0; return;
    case ZYDIS_MNEMONIC_CVTDQ2PS: for (int i = 0; i < 4; ++i) d.f[i] = (float)s.sd[i]; return;
    case ZYDIS_MNEMONIC_CVTDQ2PD: { int32_t a = s.sd[0], b = s.sd[1]; d.fd[0] = a; d.fd[1] = b; return; }
    case ZYDIS_MNEMONIC_CVTSI2SD: d.fd[0] = (double)(int32_t)(src_mem ? rd32(ea) : *gpr(c, src)); return;
    case ZYDIS_MNEMONIC_CVTSI2SS: d.f[0] = (float)(int32_t)(src_mem ? rd32(ea) : *gpr(c, src)); return;
    case ZYDIS_MNEMONIC_CVTSS2SD: d.fd[0] = src_mem ? rdf32(ea) : s.f[0]; return;
    case ZYDIS_MNEMONIC_CVTSD2SS: d.f[0] = (float)(src_mem ? rdf64(ea) : s.fd[0]); return;
    case ZYDIS_MNEMONIC_MOVLPD: case ZYDIS_MNEMONIC_MOVLPS:
        if (src_mem) d.q[0] = rd64(ea);
        else kiln_unimpl(c, va, "movlpd store via helper");
        return;
    case ZYDIS_MNEMONIC_SHUFPS: {
        KXmm r;
        r.f[0] = d.f[imm & 3]; r.f[1] = d.f[(imm >> 2) & 3];
        r.f[2] = s.f[(imm >> 4) & 3]; r.f[3] = s.f[(imm >> 6) & 3];
        d = r;
        return;
    }
    case ZYDIS_MNEMONIC_SHUFPD: { KXmm r; r.fd[0] = d.fd[imm & 1]; r.fd[1] = s.fd[(imm >> 1) & 1]; d = r; return; }
    case ZYDIS_MNEMONIC_UNPCKLPD: d.q[1] = s.q[0]; return;
    case ZYDIS_MNEMONIC_UNPCKLPS: { KXmm r; r.d[0] = d.d[0]; r.d[1] = s.d[0]; r.d[2] = d.d[1]; r.d[3] = s.d[1]; d = r; return; }
    case ZYDIS_MNEMONIC_UNPCKHPS: { KXmm r; r.d[0] = d.d[2]; r.d[1] = s.d[2]; r.d[2] = d.d[3]; r.d[3] = s.d[3]; d = r; return; }
    case ZYDIS_MNEMONIC_MOVHLPS: d.q[0] = s.q[1]; return;
    case ZYDIS_MNEMONIC_MOVLHPS: d.q[1] = s.q[0]; return;
    case ZYDIS_MNEMONIC_UNPCKHPD: d.q[0] = d.q[1]; d.q[1] = s.q[1]; return;
    case ZYDIS_MNEMONIC_PSHUFD: { KXmm r; for (int i = 0; i < 4; ++i) r.d[i] = s.d[(imm >> (2 * i)) & 3]; d = r; return; }
    case ZYDIS_MNEMONIC_PSHUFLW: { KXmm r = s; for (int i = 0; i < 4; ++i) r.w[i] = s.w[(imm >> (2 * i)) & 3]; d = r; return; }
    case ZYDIS_MNEMONIC_PSHUFHW: { KXmm r = s; for (int i = 0; i < 4; ++i) r.w[4 + i] = s.w[4 + ((imm >> (2 * i)) & 3)]; d = r; return; }
    case ZYDIS_MNEMONIC_PINSRW: d.w[imm & 7] = src_mem ? rd16(ea) : (uint16_t)*gpr(c, src); return;
    // packed and scalar conversions between float and double, and to int32 (the 'T' forms truncate)
    case ZYDIS_MNEMONIC_CVTPD2PS: { double a = s.fd[0], b = s.fd[1]; d.f[0] = (float)a; d.f[1] = (float)b; d.q[1] = 0; return; }
    case ZYDIS_MNEMONIC_CVTPS2PD: { float a = s.f[0], b = s.f[1]; d.fd[0] = a; d.fd[1] = b; return; }
    case ZYDIS_MNEMONIC_CVTPS2DQ: case ZYDIS_MNEMONIC_CVTTPS2DQ:
        for (int i = 0; i < 4; ++i) d.sd[i] = cvt_round(c, s.f[i], m == ZYDIS_MNEMONIC_CVTTPS2DQ);
        return;
    case ZYDIS_MNEMONIC_CVTPD2DQ: case ZYDIS_MNEMONIC_CVTTPD2DQ: {
        bool t = m == ZYDIS_MNEMONIC_CVTTPD2DQ;
        int32_t a = cvt_round(c, s.fd[0], t), b = cvt_round(c, s.fd[1], t);
        d.sd[0] = a; d.sd[1] = b; d.q[1] = 0;
        return;
    }
    // MIN/MAX return the second operand when either is NaN or both are zero, as x86 does
    case ZYDIS_MNEMONIC_MINPS: for (int i = 0; i < 4; ++i) d.f[i] = d.f[i] < s.f[i] ? d.f[i] : s.f[i]; return;
    case ZYDIS_MNEMONIC_MAXPS: for (int i = 0; i < 4; ++i) d.f[i] = d.f[i] > s.f[i] ? d.f[i] : s.f[i]; return;
    case ZYDIS_MNEMONIC_MINSS: d.f[0] = d.f[0] < s.f[0] ? d.f[0] : s.f[0]; return;
    case ZYDIS_MNEMONIC_MAXSS: d.f[0] = d.f[0] > s.f[0] ? d.f[0] : s.f[0]; return;
    case ZYDIS_MNEMONIC_MINPD: for (int i = 0; i < 2; ++i) d.fd[i] = d.fd[i] < s.fd[i] ? d.fd[i] : s.fd[i]; return;
    case ZYDIS_MNEMONIC_MAXPD: for (int i = 0; i < 2; ++i) d.fd[i] = d.fd[i] > s.fd[i] ? d.fd[i] : s.fd[i]; return;
    case ZYDIS_MNEMONIC_MINSD: d.fd[0] = d.fd[0] < s.fd[0] ? d.fd[0] : s.fd[0]; return;
    case ZYDIS_MNEMONIC_MAXSD: d.fd[0] = d.fd[0] > s.fd[0] ? d.fd[0] : s.fd[0]; return;
    case ZYDIS_MNEMONIC_SQRTPD: for (int i = 0; i < 2; ++i) d.fd[i] = std::sqrt(s.fd[i]); return;
    // whole-register byte shifts by an immediate
    case ZYDIS_MNEMONIC_PSLLDQ: case ZYDIS_MNEMONIC_PSRLDQ: {
        unsigned n = imm > 16 ? 16 : imm;
        KXmm r{};
        for (int i = 0; i < 16; ++i) {
            int from = m == ZYDIS_MNEMONIC_PSLLDQ ? i - (int)n : i + (int)n;
            r.b[i] = from >= 0 && from < 16 ? d.b[from] : 0;
        }
        d = r;
        return;
    }
    default:
        if (packed_int(m, d, s, 16, imm, imm_shift)) return;
        kiln_unimpl(c, va, ZydisMnemonicGetString((ZydisMnemonic)m));
    }
}
