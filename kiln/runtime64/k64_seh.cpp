// PocketKiln 64-bit runtime - Windows exceptions (SEH) for recompiled code: C++ throw/catch and __try/__except.
//
// The guest stack and registers are the real thing (the recompiled code keeps x86-64 registers in K64 and pushes
// return addresses on the guest stack), so exceptions are dispatched as ntdll does: each frame is unwound with its
// module's unwind information (.pdata), and the language handlers the game's own C runtime provides
// (__CxxFrameHandler4, __C_specific_handler...) are called as they would be on Windows. They decide where execution
// carries on and ask for it with RtlUnwindEx.
//
// Carrying on in a frame means getting back into the recompiled function that owns it: the recompiler gives each
// function with an exception handler a resume point (k64_eh_enter + _setjmp, see recomp64.cpp), and the code to carry
// on at (after a catch, or an __except block) is a function of its own, run from there.
//
// Games in one exe (GameMaker) aren't built with resume points: for them an exception still ends the game, as before.
// SPDX-License-Identifier: MIT
#include "k64_host.h"

#include <cstdlib>
#include <setjmp.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace k64 {

#define A(n) arg(c, n)
#define A32(n) ((uint64_t)(uint32_t)arg(c, n))
#define FN(name) static void name(K64* c)

static constexpr uint64_t RET_MAGIC = 0xFEEDFACEDEADBEEFull;   // the return address of host -> guest calls (k64_core)
static constexpr uint32_t STATUS_UNWIND = 0xC0000027u, STATUS_UNWIND_CONSOLIDATE = 0x80000029u;
static constexpr uint32_t EXCEPTION_NONCONTINUABLE = 1, EXCEPTION_UNWINDING = 2, EXCEPTION_EXIT_UNWIND = 4,
                          EXCEPTION_TARGET_UNWIND = 0x20;

// ---------------------------------------------------------------- resume points (called by recompiled code)
struct K64EhFrame { alignas(16) unsigned char jb[512]; uint64_t rsp, resume; K64EhFrame* prev; };
static thread_local K64EhFrame* t_top;

// a catch block being run on the stack below the frame it belongs to: unwinding out of it (a rethrow) carries on
// in that frame, as Windows' RcConsolidateFrames arranges
struct Ctx { uint64_t r[16]; uint64_t rip; KX x[16]; uint32_t mxcsr; };
struct Link { uint64_t slot; Ctx ctx; };
static thread_local std::vector<Link>* t_links;
static std::vector<Link>& links() { if (!t_links) t_links = new std::vector<Link>; return *t_links; }

extern "C" void k64_eh_enter(K64* c, K64EhFrame* e) { e->rsp = c->r[4]; e->resume = 0; e->prev = t_top; t_top = e; }
extern "C" void k64_eh_leave(K64*, K64EhFrame* e) { t_top = e->prev; }
extern "C" void k64_eh_resume(K64* c, K64EhFrame* e) {
    t_top = e;
    // catch blocks that were running deeper than this frame are over
    auto& l = links();
    while (!l.empty() && l.back().slot < e->rsp) l.pop_back();
    k64_jump(c, e->resume);
}

static bool g_on = false;
static int g_trace = -1;     // KILN_SEH_TRACE=1: log each frame as exceptions are dispatched and unwound
static bool tracing() { if (g_trace < 0) g_trace = std::getenv("KILN_SEH_TRACE") ? 1 : 0; return g_trace; }
void seh_enable(bool on) { g_on = on; }

// ---------------------------------------------------------------- contexts
static Ctx from_cpu(const K64* c) {
    Ctx x{};
    std::memcpy(x.r, c->r, sizeof x.r);
    std::memcpy(x.x, c->x, sizeof x.x);
    x.mxcsr = c->mxcsr;
    return x;
}
// CONTEXT (x64): ContextFlags 0x30, MxCsr 0x34, EFlags 0x44, Rax..R15 0x78.., Rip 0xF8, XMM0.. 0x1A0
static constexpr uint64_t CONTEXT_SIZE = 0x4D0;
static void to_guest(const Ctx& x, uint64_t p) {
    std::memset((void*)(uintptr_t)p, 0, CONTEXT_SIZE);
    w32(p + 0x30, 0x10001F);          // CONTEXT_ALL (AMD64)
    w32(p + 0x34, x.mxcsr);
    w32(p + 0x44, 0x202);
    w16(p + 0x38, 0x33);              // SegCs
    w16(p + 0x42, 0x2B);              // SegSs
    for (int k = 0; k < 16; ++k) w64(p + 0x78 + 8 * k, x.r[k]);
    w64(p + 0xF8, x.rip);
    w32(p + 0x100 + 0x18, x.mxcsr);   // FltSave.MxCsr
    for (int k = 0; k < 16; ++k) std::memcpy((void*)(uintptr_t)(p + 0x1A0 + 16 * k), &x.x[k], 16);
}
static Ctx from_guest(uint64_t p) {
    Ctx x{};
    for (int k = 0; k < 16; ++k) x.r[k] = m64(p + 0x78 + 8 * k);
    x.rip = m64(p + 0xF8);
    x.mxcsr = m32(p + 0x34);
    for (int k = 0; k < 16; ++k) std::memcpy(&x.x[k], (void*)(uintptr_t)(p + 0x1A0 + 16 * k), 16);
    return x;
}

// for k64_interp.cpp: the resume points' list (an unwind Mono does itself drops those of the functions it leaves), and
// CONTEXTs for exceptions raised by code made at run time
void* seh_top_get() { return t_top; }
void seh_top_set(void* top) { t_top = (K64EhFrame*)top; }
void seh_context_make(const K64* c, uint64_t rip, uint64_t at) { Ctx x = from_cpu(c); x.rip = rip; to_guest(x, at); }
uint64_t seh_context_take(K64* c, uint64_t at) {
    Ctx x = from_guest(at);
    std::memcpy(c->r, x.r, sizeof c->r);
    std::memcpy(c->x, x.x, sizeof c->x);
    return x.rip;
}

// ---------------------------------------------------------------- virtual unwinding (RtlVirtualUnwind)
static int slots(uint8_t op, uint8_t info) {
    switch (op) {
    case 1: return info == 0 ? 2 : 3;   // UWOP_ALLOC_LARGE
    case 4: return 2;                   // UWOP_SAVE_NONVOL
    case 5: return 3;                   // UWOP_SAVE_NONVOL_FAR
    case 6: return 2;                   // UWOP_EPILOG (version 2) / UWOP_SAVE_XMM (version 1)
    case 7: return 3;                   // UWOP_SPARE_CODE / UWOP_SAVE_XMM_FAR (version 1)
    case 8: return 2;                   // UWOP_SAVE_XMM128
    case 9: return 3;                   // UWOP_SAVE_XMM128_FAR
    default: return 1;                  // PUSH_NONVOL, ALLOC_SMALL, SET_FPREG, PUSH_MACHFRAME
    }
}
// applies one unwind info's codes (and its chained parents') to x; true if a machine frame gave the return address
static bool apply_codes(uint64_t base, uint64_t ui, uint32_t off, bool in_prolog_check, Ctx& x) {
    uint8_t vf = m8(ui), flags = vf >> 3, cnt = m8(ui + 2), fr = m8(ui + 3);
    int freg = fr & 15;
    uint64_t foff = (uint64_t)(fr >> 4) * 16;
    bool machframe = false;
    for (int i = 0; i < cnt;) {
        uint8_t co = m8(ui + 4 + 2 * i), info = m8(ui + 5 + 2 * i), op = info & 15, oi = info >> 4;
        int n = slots(op, oi);
        if (in_prolog_check && co > off) { i += n; continue; }   // not done yet at this point of the prolog
        auto u16 = [&](int k) { return (uint64_t)m16(ui + 4 + 2 * (i + k)); };
        auto u32 = [&](int k) { return (uint64_t)m16(ui + 4 + 2 * (i + k)) | ((uint64_t)m16(ui + 4 + 2 * (i + k + 1)) << 16); };
        switch (op) {
        case 0: x.r[oi] = m64(x.r[4]); x.r[4] += 8; break;
        case 1: x.r[4] += oi == 0 ? u16(1) * 8 : u32(1); break;
        case 2: x.r[4] += oi * 8 + 8; break;
        case 3: x.r[4] = x.r[freg] - foff; break;
        case 4: x.r[oi] = m64(x.r[4] + u16(1) * 8); break;
        case 5: x.r[oi] = m64(x.r[4] + u32(1)); break;
        case 8: std::memcpy(&x.x[oi], (void*)(uintptr_t)(x.r[4] + u16(1) * 16), 16); break;
        case 9: std::memcpy(&x.x[oi], (void*)(uintptr_t)(x.r[4] + u32(1)), 16); break;
        case 10:
            if (oi) x.r[4] += 8;   // an error code was pushed
            x.rip = m64(x.r[4]);
            x.r[4] = m64(x.r[4] + 24);
            machframe = true;
            break;
        default: break;
        }
        i += n;
    }
    if (flags & 4) {   // UNW_FLAG_CHAININFO: the parent function's codes follow
        uint64_t rf = ui + 4 + ((cnt + 1u) & ~1u) * 2;
        if (apply_codes(base, base + (m32(rf + 8) & ~1u), 0, false, x)) machframe = true;
    }
    return machframe;
}
// Unwinds one frame: x (the frame's registers at pc) becomes its caller's. Returns the language handler of the
// requested kind (1 exception, 2 termination), with its data and the frame's establisher.
static uint64_t vunwind(uint32_t type, uint64_t base, uint64_t pc, uint64_t rf, Ctx& x, uint64_t* hdata, uint64_t* est) {
    uint64_t fbegin = base + m32(rf);
    uint64_t ui = base + (m32(rf + 8) & ~1u);
    uint32_t off = (uint32_t)(pc - fbegin);
    uint8_t vf = m8(ui), flags = vf >> 3, plen = m8(ui + 1), cnt = m8(ui + 2), fr = m8(ui + 3);
    int freg = fr & 15;
    uint64_t foff = (uint64_t)(fr >> 4) * 16;
    if (!freg) *est = x.r[4];
    else if (off >= plen || (flags & 4)) *est = x.r[freg] - foff;
    else {
        bool set = false;
        for (int i = 0; i < cnt;) {
            uint8_t co = m8(ui + 4 + 2 * i), info = m8(ui + 5 + 2 * i);
            if ((info & 15) == 3 && co <= off) set = true;
            i += slots(info & 15, info >> 4);
        }
        *est = set ? x.r[freg] - foff : x.r[4];
    }
    bool mf = apply_codes(base, ui, off, off < plen && !(flags & 4), x);
    if (!mf) { x.rip = m64(x.r[4]); x.r[4] += 8; }
    if ((flags & type) && !(flags & 4)) {
        uint64_t hp = ui + 4 + ((cnt + 1u) & ~1u) * 2;
        *hdata = hp + 4;
        return base + m32(hp);
    }
    *hdata = 0;
    return 0;
}

// one step of a walk up the stack: unwinds x past one frame. False at the end of the game's frames.
// For a frame with a handler of [type], *handler etc. are set; *before gets the frame's own registers.
static bool step(uint32_t type, Ctx& x, Ctx* before, uint64_t* handler, uint64_t* hdata, uint64_t* est, uint64_t* base_out,
                 uint64_t* rf_out) {
    *handler = 0;
    if (x.rip == RET_MAGIC) {
        // the end of a host -> guest call; or a catch block's call, which carries on in the frame it belongs to
        uint64_t slot = x.r[4] - 8;
        for (auto it = links().rbegin(); it != links().rend(); ++it)
            if (it->slot == slot) { x = it->ctx; return step(type, x, before, handler, hdata, est, base_out, rf_out); }
        return false;
    }
    if (!x.rip) return false;
    uint64_t base;
    uint64_t rf = lookup_function_entry(x.rip, &base);
    *before = x;
    *base_out = base;
    *rf_out = rf;
    if (!rf) {
        if (!base) return false;           // not the game's code
        x.rip = m64(x.r[4]);               // a leaf function: just the return address
        x.r[4] += 8;
        *est = x.r[4];
        return true;
    }
    *handler = vunwind(type, base, before->rip, rf, x, hdata, est);
    return true;
}

// DISPATCHER_CONTEXT: ControlPc, ImageBase, FunctionEntry, EstablisherFrame, TargetIp, ContextRecord, LanguageHandler,
// HandlerData, HistoryTable, ScopeIndex
static void fill_dc(uint64_t dc, const Ctx& before, uint64_t base, uint64_t rf, uint64_t est, uint64_t target_ip,
                    uint64_t ctx_rec, uint64_t handler, uint64_t hdata) {
    std::memset((void*)(uintptr_t)dc, 0, 0x50);
    w64(dc, before.rip); w64(dc + 8, base); w64(dc + 0x10, rf); w64(dc + 0x18, est); w64(dc + 0x20, target_ip);
    w64(dc + 0x28, ctx_rec); w64(dc + 0x30, handler); w64(dc + 0x38, hdata);
}

// calls guest code at fn with the registers as they are in c, at the current guest stack pointer
static uint64_t call_here(K64* c, uint64_t fn, std::initializer_list<uint64_t> args) {
    static const int regs[4] = {1, 2, 8, 9};
    uint64_t saved = c->r[4];
    uint64_t sp = (c->r[4] - 0x40) & ~15ull;
    size_t k = 0;
    for (uint64_t a : args) { if (k < 4) c->r[regs[k]] = a; w64(sp + 8 * k, a); ++k; }
    c->r[4] = sp - 8;
    w64(c->r[4], RET_MAGIC);
    k64_call(c, fn);
    c->r[4] = saved;
    return c->r[0];
}

[[noreturn]] static void unhandled(uint64_t rec) {
    uint32_t code = m32(rec);
    log("unhandled exception %#x at %#llx", code, (unsigned long long)m64(rec + 0x10));
    if (code == 0xE06D7363u && m32(rec + 0x18) >= 3) {
        // a C++ exception: its type's name, through ThrowInfo -> CatchableTypeArray -> first CatchableType -> TypeDescriptor
        uint64_t base = m64(rec + 0x38), ti = m64(rec + 0x30);
        if (base && ti) {
            uint64_t cta = base + m32(ti + 12);
            if (m32(cta) > 0) {
                uint64_t ct = base + m32(cta + 4);
                uint64_t td = base + m32(ct + 4);
                log("  (a C++ exception: %s)", gstr(td + 16, 200).c_str());
            }
        }
    }
    fatal("unhandled exception");
}

// ---------------------------------------------------------------- RaiseException
std::atomic<uint64_t> g_exceptions_raised{0};   // for the log's "running:" line

// What a C++ throw (code 0xE06D7363) throws, for the log: its type from the MSVC throw info (x64: RVAs from the image
// base in the fourth parameter), and for IL2CPP's managed exceptions (Il2CppExceptionWrapper) the C# exception's class
// and message. Each distinct one is logged the first few times, then counted, so a game that throws and catches the
// same exception every frame (a loading screen that never ends) says what it is.
static std::string guest_utf16(uint64_t p, uint32_t len) {
    std::u16string s;
    for (uint32_t k = 0; k < len && k < 300; ++k) s.push_back((char16_t)m16(p + 2 * k));
    return utf16_to_utf8(s);
}
static std::string describe_cpp_throw(uint64_t obj, uint64_t info, uint64_t base) {
    if (!info || !base) return "";
    uint32_t cta = m32(info + 12);
    if (!cta) return "";
    uint32_t n = m32(base + cta);
    if (!n) return "";
    uint32_t ct = m32(base + cta + 4);   // the most derived type first
    uint32_t td = ct ? m32(base + ct + 4) : 0;
    std::string type = td ? gstr(base + td + 16, 200) : "?";
    if (type.find("Il2CppExceptionWrapper") != std::string::npos && obj) {
        uint64_t ex = m64(obj);   // the wrapper holds the managed exception
        uint64_t klass = ex ? m64(ex) : 0;
        if (klass) {
            std::string ns = m64(klass + 0x18) ? gstr(m64(klass + 0x18), 200) : "";
            std::string cls = m64(klass + 0x10) ? gstr(m64(klass + 0x10), 200) : "?";
            std::string msg;
            if (uint64_t str = m64(ex + 0x18)) {   // System.Exception._message (after _className)
                uint32_t len = m32(str + 0x10);
                if (len < 100000) msg = guest_utf16(str + 0x14, len);
            }
            return "C# " + (ns.empty() ? "" : ns + ".") + cls + (msg.empty() ? "" : ": " + msg);
        }
    }
    return "C++ " + type;
}
static void note_throw(uint32_t code, uint32_t n, uint64_t params) {
    static std::mutex mu;
    static std::map<std::string, uint64_t> seen;
    std::string what;
    if (code == 0xE06D7363 && n >= 4) {
        try { what = describe_cpp_throw(m64(params + 8), m64(params + 16), m64(params + 24)); } catch (...) {}
    }
    if (what.empty()) { char b[32]; std::snprintf(b, sizeof b, "exception %#x", code); what = b; }
    uint64_t k;
    {
        std::lock_guard<std::mutex> lk(mu);
        k = ++seen[what];
    }
    if (k <= 3 || k == 10 || k == 100 || k == 1000 || k % 10000 == 0)
        log("exception raised on thread %#x (%llu so far): %s", current_tid(), (unsigned long long)k, what.c_str());
}

FN(RaiseException) {
    g_exceptions_raised.fetch_add(1, std::memory_order_relaxed);
    uint32_t code = (uint32_t)A(0), flags = (uint32_t)A(1), n = (uint32_t)std::min<uint64_t>(A32(2), 15);
    uint64_t params = A(3);
    // MS_VC_EXCEPTION: naming a thread for the debugger; the game's own handler around it only skips past the raise
    // (its THREADNAME_INFO names the thread for Kiln's thread reports too: type 0x1000, the name, the thread id or -1)
    if (code == 0x406D1388u) {
        if (params && n >= 3 && m32(params) == 0x1000 && m64(params + 8)) {
            uint32_t tid = (uint32_t)m64(params + 16);
            set_thread_name(tid == 0xFFFFFFFFu ? current_tid() : tid, gstr(m64(params + 8)));
        }
        ret(c, 0);
        return;
    }
    if (!g_on) {
        log("RaiseException(code %#x, flags %#x, %u args) from %#llx: exceptions aren't supported in this game", code, flags, n,
            (unsigned long long)m64(c->r[4]));
        if (n >= 2 && code == 0xE06D7363) log("  (a C++ throw: object %#llx, type info %#llx)", (unsigned long long)m64(params + 8),
                                              (unsigned long long)m64(params + 16));
        fatal("unhandled exception");
    }
    uint64_t rsp0 = c->r[4];
    if (tracing()) log("RaiseException(%#x) from %#llx", code, (unsigned long long)m64(rsp0));
    if (params) note_throw(code, n, params);
    // the record and contexts live on the guest stack, below the raiser (where the game's collector still sees them)
    uint64_t area = (rsp0 - 0x1000) & ~15ull;
    uint64_t rec = area, ctx = area + 0x100, dc = area + 0x600, dctx = area + 0x680;
    std::memset((void*)(uintptr_t)rec, 0, 0x98);
    w32(rec, code);
    w32(rec + 4, flags & EXCEPTION_NONCONTINUABLE);
    w64(rec + 0x10, m64(rsp0));
    w32(rec + 0x18, n);
    for (uint32_t k = 0; k < n; ++k) w64(rec + 0x20 + 8 * k, m64(params + 8 * k));
    Ctx x = from_cpu(c);
    x.rip = m64(rsp0);
    x.r[4] = rsp0 + 8;
    to_guest(x, ctx);
    const Ctx raised = x;
    c->r[4] = area;
    for (int depth = 0; depth < 100000; ++depth) {
        Ctx before;
        uint64_t handler, hdata, est, base, rf;
        if (!step(1, x, &before, &handler, &hdata, &est, &base, &rf)) break;
        if (tracing()) log("  dispatch %#x: frame at %#llx, establisher %#llx, handler %#llx", code, (unsigned long long)before.rip,
                           (unsigned long long)est, (unsigned long long)handler);
        if (!handler) continue;
        to_guest(x, dctx);
        fill_dc(dc, before, base, rf, est, 0, dctx, handler, hdata);
        // a handler that unwinds (to run a catch) unwinds from where the exception was raised, as through ntdll's frames
        uint64_t slot = ((c->r[4] - 0x40) & ~15ull) - 8;
        links().push_back({slot, raised});
        uint64_t r = call_here(c, handler, {rec, est, ctx, dc}) & 0xFFFFFFFF;
        if (!links().empty()) links().pop_back();
        if (r == 0) {             // ExceptionContinueExecution
            if (flags & EXCEPTION_NONCONTINUABLE) fatal("a handler tried to continue after a noncontinuable exception");
            c->r[4] = rsp0;
            ret(c, 0);
            return;
        }
        if (r != 1) log("exception handler at %#llx returned %llu", (unsigned long long)handler, (unsigned long long)r);
    }
    unhandled(rec);
}

// ---------------------------------------------------------------- RtlUnwindEx
// Unwinds to target_frame, running each frame's termination handler on the way, then carries on at target_ip (or,
// for a C++ catch, where the catch block says) in that frame. Never returns.
FN(RtlUnwindEx) {
    uint64_t target_frame = A(0), target_ip = A(1), rec_in = A(2), retval = A(3);
    if (tracing()) log("RtlUnwindEx(frame %#llx, ip %#llx, code %#x) from %#llx", (unsigned long long)target_frame,
                       (unsigned long long)target_ip, rec_in ? m32(rec_in) : 0, (unsigned long long)m64(c->r[4]));
    uint64_t rsp0 = c->r[4];
    uint64_t area = (rsp0 - 0x1000) & ~15ull;
    uint64_t rec = area, ctx = area + 0x100, dc = area + 0x600, dctx = area + 0x680;
    if (rec_in) std::memcpy((void*)(uintptr_t)rec, (void*)(uintptr_t)rec_in, 0x98);
    else {
        std::memset((void*)(uintptr_t)rec, 0, 0x98);
        w32(rec, STATUS_UNWIND);
        w64(rec + 0x10, m64(rsp0));
    }
    uint32_t flags = m32(rec + 4) | EXCEPTION_UNWINDING | (target_frame ? 0 : EXCEPTION_EXIT_UNWIND);
    w32(rec + 4, flags);
    Ctx x = from_cpu(c);
    x.rip = m64(rsp0);
    x.r[4] = rsp0 + 8;
    c->r[4] = area;
    Ctx target{};
    bool found = false;
    for (int depth = 0; depth < 100000; ++depth) {
        Ctx before;
        uint64_t handler, hdata, est, base, rf;
        if (!step(2, x, &before, &handler, &hdata, &est, &base, &rf)) break;
        if (tracing()) log("  unwind to %#llx: frame at %#llx, establisher %#llx, handler %#llx", (unsigned long long)target_frame,
                           (unsigned long long)before.rip, (unsigned long long)est, (unsigned long long)handler);
        bool is_target = est == target_frame;
        if (is_target) w32(rec + 4, flags | EXCEPTION_TARGET_UNWIND);
        if (handler) {
            to_guest(before, ctx);
            to_guest(x, dctx);
            fill_dc(dc, before, base, rf, est, target_ip, dctx, handler, hdata);
            uint64_t r = call_here(c, handler, {rec, est, ctx, dc}) & 0xFFFFFFFF;
            if (r != 1) log("termination handler at %#llx returned %llu", (unsigned long long)handler, (unsigned long long)r);
        }
        if (is_target) { target = before; found = true; break; }
        if (target_frame && est > target_frame) break;   // past it: the stack grows down
    }
    if (!found) fatal("RtlUnwindEx: frame %#llx wasn't found on the stack", (unsigned long long)target_frame);
    uint64_t ip = target_ip;
    uint64_t entry_rsp = x.r[4] - 8;      // x is the target frame's caller: the target was entered with rsp here
    if (m32(rec) == STATUS_UNWIND_CONSOLIDATE) {
        // a catch block: it runs here, on the stack below the target frame (the exception object is still there),
        // with the target frame's registers, and returns where to carry on
        static const int nonvol[] = {3, 5, 6, 7, 12, 13, 14, 15};
        for (int r : nonvol) c->r[r] = target.r[r];
        for (int k = 6; k < 16; ++k) c->x[k] = target.x[k];
        uint64_t cb = m64(rec + 0x20);
        uint64_t slot = ((c->r[4] - 0x40) & ~15ull) - 8;     // where call_here puts its return address
        links().push_back({slot, target});
        ip = call_here(c, cb, {rec});
        if (!links().empty()) links().pop_back();
    }
    // the target frame's registers, and back into its function
    std::memcpy(c->r, target.r, sizeof c->r);
    std::memcpy(c->x, target.x, sizeof c->x);
    c->r[0] = retval;
    K64EhFrame* e = t_top;
    while (e && e->rsp != entry_rsp) e = e->prev;
    if (!e) fatal("can't carry on at %#llx: the function whose frame is %#llx has no resume point", (unsigned long long)ip,
                  (unsigned long long)target_frame);
    e->resume = ip;
    k64_import_jumped_out();
    _longjmp(*(jmp_buf*)e->jb, 1);
}
FN(RtlUnwind) { RtlUnwindEx(c); }    // the same, without a context and history table (the first four arguments match)

// ---------------------------------------------------------------- what C runtimes call directly
FN(RtlCaptureContext) {
    Ctx x = from_cpu(c);
    x.rip = m64(c->r[4]);
    x.r[4] = c->r[4] + 8;
    to_guest(x, A(0));
    ret(c, 0);
}
FN(RtlLookupFunctionEntry) {
    uint64_t base = 0;
    uint64_t rf = lookup_function_entry(A(0), &base);
    if (A(1)) w64(A(1), base);
    ret(c, rf);
}
// RtlVirtualUnwind(type, base, pc, function entry, CONTEXT*, handler data**, establisher*, context pointers)
FN(RtlVirtualUnwind) {
    uint64_t type = A32(0), base = A(1), pc = A(2), rf = A(3), ctx = A(4), hd = A(5), estp = A(6);
    Ctx x = from_guest(ctx);
    x.rip = pc;
    uint64_t hdata = 0, est = 0;
    uint64_t h = rf ? vunwind((uint32_t)type, base, pc, rf, x, &hdata, &est) : 0;
    if (!rf) { x.rip = m64(x.r[4]); x.r[4] += 8; est = x.r[4]; }
    for (int k = 0; k < 16; ++k) w64(ctx + 0x78 + 8 * k, x.r[k]);
    w64(ctx + 0xF8, x.rip);
    for (int k = 0; k < 16; ++k) std::memcpy((void*)(uintptr_t)(ctx + 0x1A0 + 16 * k), &x.x[k], 16);
    if (hd) w64(hd, hdata);
    if (estp) w64(estp, est);
    ret(c, h);
}

void register_seh() {
#define R(name) reg_import("kernel32.dll", #name, name)
    R(RaiseException); R(RtlUnwindEx); R(RtlUnwind); R(RtlCaptureContext); R(RtlLookupFunctionEntry); R(RtlVirtualUnwind);
#undef R
}

} // namespace k64
