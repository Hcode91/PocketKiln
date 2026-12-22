// PocketKiln - x86 (i386) function discovery
// SPDX-License-Identifier: MIT
//
// Recursive-descent disassembly of a PE32 image:
//   1. start at the entry point (plus any config-listed entries)
//   2. follow branches inside each function, queue every direct call target
//   3. resolve MSVC-style switch jump tables (incl. two-level byte tables)
//   4. scan data sections for pointers into undiscovered code (vtables, callbacks)
//   5. scan remaining code gaps for functions that start after alignment padding
// Repeat 4-5 until nothing new turns up.
#include "kiln/debug_switches.h"
#include "kiln/analyse.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <set>
#include <sstream>
#include <unordered_set>
#include <cstdlib>

namespace kiln {

namespace {

struct Dec {
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    uint32_t va;
};

ZydisDecoder make_decoder() {
    ZydisDecoder d;
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    return d;
}

bool is_noreturn_import(const std::string& name) {
    static const char* names[] = {"ExitProcess", "ExitThread", "_exit", "exit", "abort",
                                  "_CxxThrowException", "FatalAppExitA", "FatalAppExitW", "_invalid_parameter_noinfo_noreturn"};
    for (auto* n : names)
        if (name == n) return true;
    return false;
}

ZydisRegister big(ZydisRegister r) {
    if (r == ZYDIS_REGISTER_NONE) return r;
    return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, r);
}

bool is_cond_branch(ZydisMnemonic m) {
    switch (m) {
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_JCXZ: case ZYDIS_MNEMONIC_JECXZ:
    case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_JNBE:
    case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_JNP:
    case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_JP:
    case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_LOOP: case ZYDIS_MNEMONIC_LOOPE:
    case ZYDIS_MNEMONIC_LOOPNE:
        return true;
    default:
        return false;
    }
}

const char* origin_name(FuncOrigin o) {
    switch (o) {
    case FuncOrigin::Entry: return "entry";
    case FuncOrigin::Call: return "call";
    case FuncOrigin::DataPtr: return "dataptr";
    case FuncOrigin::Gap: return "gap";
    case FuncOrigin::Config: return "config";
    }
    return "?";
}

} // namespace

// Does the code at va read as the start of a routine? Follows it (both ways at a conditional jump) for up to 96
// instructions without marking anything. Text and tables read as code give themselves away quickly: port I/O and string I/O, segment
// register pushes and pops, BCD arithmetic, far transfers, odd segment prefixes, or a branch that lands outside the
// code or in the middle of an instruction that is already known.
bool Analyser::plausible_code(uint32_t start) const {
    static thread_local ZydisDecoder dec = make_decoder();
    auto target_ok = [&](uint32_t t) {
        if (!in_code(t)) return false;
        uint8_t m = mark_at(t);
        return m != B_BODY && m != B_TABLE;
    };
    std::vector<uint32_t> work{start};
    std::unordered_set<uint32_t> seen;
    int n = 0;
    while (!work.empty() && n < 96) {
        uint32_t va = work.back();
        work.pop_back();
        for (bool first = va == start; n < 96; first = false) {
            if (!in_code(va)) return false;
            uint8_t m = mark_at(va);
            if (m == B_BODY || m == B_TABLE) return false;
            if (m == B_INSN && !first) break;   // ran into known code at an instruction start
            if (!seen.insert(va).second) break;
            ++n;
            ZydisDecodedInstruction in;
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
            const uint8_t* q = pe_.ptr_va(va);
            size_t avail = std::min<size_t>(15, code_hi_ - va);
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, q, avail, &in, ops))) return false;
            // an explicit segment prefix other than fs: compilers don't write these in 32-bit Windows code (a branch
            // hint is the same byte as cs:/ds:, on a conditional jump only)
            if ((in.attributes & (ZYDIS_ATTRIB_HAS_SEGMENT_GS | ZYDIS_ATTRIB_HAS_SEGMENT_ES | ZYDIS_ATTRIB_HAS_SEGMENT_SS |
                                  ZYDIS_ATTRIB_HAS_SEGMENT_DS | ZYDIS_ATTRIB_HAS_SEGMENT_CS)) &&
                in.meta.category != ZYDIS_CATEGORY_COND_BR) return false;
            if (in.attributes & ZYDIS_ATTRIB_IS_PRIVILEGED) return false;
            // "add r/m8, r8" (opcode 00) is what zero bytes, small numbers and string lengths read as
            if (q[0] == 0x00) return false;
            switch (in.mnemonic) {
            case ZYDIS_MNEMONIC_IN: case ZYDIS_MNEMONIC_OUT:
            case ZYDIS_MNEMONIC_INSB: case ZYDIS_MNEMONIC_INSW: case ZYDIS_MNEMONIC_INSD:
            case ZYDIS_MNEMONIC_OUTSB: case ZYDIS_MNEMONIC_OUTSW: case ZYDIS_MNEMONIC_OUTSD:
            case ZYDIS_MNEMONIC_AAA: case ZYDIS_MNEMONIC_AAS: case ZYDIS_MNEMONIC_DAA: case ZYDIS_MNEMONIC_DAS:
            case ZYDIS_MNEMONIC_AAM: case ZYDIS_MNEMONIC_AAD: case ZYDIS_MNEMONIC_SALC:
            case ZYDIS_MNEMONIC_INTO: case ZYDIS_MNEMONIC_BOUND: case ZYDIS_MNEMONIC_ARPL:
            case ZYDIS_MNEMONIC_LES: case ZYDIS_MNEMONIC_LDS: case ZYDIS_MNEMONIC_IRETD: case ZYDIS_MNEMONIC_IRET:
            case ZYDIS_MNEMONIC_INT1: case ZYDIS_MNEMONIC_HLT: case ZYDIS_MNEMONIC_CLI: case ZYDIS_MNEMONIC_STI:
            case ZYDIS_MNEMONIC_ENTER: case ZYDIS_MNEMONIC_XLAT: case ZYDIS_MNEMONIC_INT:
            case ZYDIS_MNEMONIC_SLDT: case ZYDIS_MNEMONIC_SGDT: case ZYDIS_MNEMONIC_SIDT: case ZYDIS_MNEMONIC_STR:
                return false;
            case ZYDIS_MNEMONIC_PUSH: case ZYDIS_MNEMONIC_POP:
                if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    ZydisRegisterGetClass(ops[0].reg.value) == ZYDIS_REGCLASS_SEGMENT) return false;
                break;
            default: break;
            }
            if (in.meta.category == ZYDIS_CATEGORY_RET) {
                if (in.mnemonic != ZYDIS_MNEMONIC_RET || in.opcode == 0xCB || in.opcode == 0xCA) return false;
                break;
            }
            if (in.mnemonic == ZYDIS_MNEMONIC_INT3) { if (first) return false; break; }
            bool jump = in.meta.category == ZYDIS_CATEGORY_COND_BR || in.meta.category == ZYDIS_CATEGORY_UNCOND_BR;
            if (jump || in.meta.category == ZYDIS_CATEGORY_CALL) {
                if (ops[0].type == ZYDIS_OPERAND_TYPE_POINTER) return false;   // far jmp/call
                if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    ZyanU64 t64;
                    if (!ops[0].imm.is_relative || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&in, &ops[0], va, &t64)) ||
                        !target_ok((uint32_t)t64)) return false;
                    if (jump) work.push_back((uint32_t)t64);
                }
                if (in.meta.category == ZYDIS_CATEGORY_UNCOND_BR) break;
            }
            va += in.length;
        }
    }
    return true;
}

void Analyser::queue(uint32_t va, FuncOrigin o) {
    if (!in_code(va) || funcs_.count(va)) return;
    if (o != FuncOrigin::Entry && mark_at(va) == B_TABLE) return;   // a table (a PE directory, a jump table) isn't code
    if (data_in_code_ && (o == FuncOrigin::DataPtr || o == FuncOrigin::Gap) && !plausible_code(va)) return;
    Function f;
    f.start = va;
    f.end = va;
    f.origin = o;
    funcs_.emplace(va, f);
    pending_.push_back(va);
}

void Analyser::run(const AnalysisOptions& opt) {
    opt_ = opt;
    code_lo_ = 0xFFFFFFFFu;
    code_hi_ = 0;
    for (const auto& s : pe_.sections()) {
        if (!s.executable()) continue;
        uint32_t lo = pe_.image_base() + s.va;
        uint32_t hi = lo + std::max(s.vsize, s.raw_size);
        code_lo_ = std::min(code_lo_, lo);
        code_hi_ = std::max(code_hi_, hi);
    }
    if (code_hi_ <= code_lo_) return;
    map_.assign(code_hi_ - code_lo_, B_NONE);
    // The tables a linker may put in the code section (Microsoft's DLLs keep their export, import, debug and load
    // config directories in .text) are data: never walked as code, nor found as functions in the gaps between them
    // (msvcp110.dll's 118 KB of export names came out as a few 4 MB "functions")
    if (const uint8_t* img = pe_.mapped()) {
        uint32_t lfanew;
        std::memcpy(&lfanew, img + 0x3C, 4);
        if (lfanew + 24 + 96 + 16 * 8 <= pe_.size_of_image()) {
            const uint8_t* dirs = img + lfanew + 24 + 96;
            for (int k : {0, 1, 6, 10, 11, 12, 13}) {
                uint32_t rva, size;
                std::memcpy(&rva, dirs + 8 * k, 4);
                std::memcpy(&size, dirs + 8 * k + 4, 4);
                if (!rva || !size || k == 11) continue;   // (bound imports: an offset in the headers, not an RVA)
                for (uint32_t i = 0; i < size; ++i) {
                    uint32_t va = pe_.image_base() + rva + i;
                    if (va >= code_lo_ && va < code_hi_) mark(va) = B_TABLE;
                }
            }
        }
    }

    data_in_code_ = image_is_delphi(pe_);
    queue(pe_.entry_va(), FuncOrigin::Entry);
    for (uint32_t va : opt.extra_entries) queue(va, FuncOrigin::Config);
    drain();

    for (int round = 0; round < 8; ++round) {
        size_t added = 0;
        if (opt.scan_data_pointers) { added += scan_data_pointers(); drain(); }
        if (opt.scan_gaps) { added += scan_gaps(); drain(); }
        if (opt.progress) opt.progress("rounds", round + 1, 8);
        if (!added) break;
    }
    // last: the held jump-table cases still outside every function (their switch wasn't resolved) are taken as
    // functions after all, and the rounds go on from there
    if (hold_cases_) {
        hold_cases_ = false;
        size_t added = 0;
        for (uint32_t v : held_cases_) {
            if (!funcs_.count(v) && mark_at(v) == B_NONE) { queue(v, FuncOrigin::DataPtr); ++added; }
        }
        held_cases_.clear();
        drain();
        for (int round = 0; added && round < 8; ++round) {
            added = 0;
            if (opt.scan_data_pointers) { added += scan_data_pointers(); drain(); }
            if (opt.scan_gaps) { added += scan_gaps(); drain(); }
        }
    }
    compute_stats();
}

void Analyser::drain() {
    uint64_t done = 0;
    while (!pending_.empty()) {
        uint32_t va = pending_.back();
        pending_.pop_back();
        auto it = funcs_.find(va);
        if (it == funcs_.end()) continue;
        analyse_function(it->second);
        if (opt_.progress && (++done % 2048) == 0) opt_.progress("functions", funcs_.size() - pending_.size(), funcs_.size());
    }
}

void Analyser::analyse_function(Function& f) {
    static thread_local ZydisDecoder dec = make_decoder();
    std::unordered_set<uint32_t> seen;
    std::deque<uint32_t> blocks{f.start};
    std::set<uint32_t> block_starts;

    while (!blocks.empty()) {
        uint32_t va = blocks.front();
        blocks.pop_front();
        if (seen.count(va)) continue;
        block_starts.insert(va);
        std::vector<Dec> hist;

        for (;;) {
            if (!in_code(va) || seen.count(va)) break;
            if (mark_at(va) == B_TABLE) break;
            const uint8_t* p = pe_.ptr_va(va);
            size_t avail = std::min<size_t>(15, code_hi_ - va);
            Dec d;
            d.va = va;
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, p, avail, &d.insn, d.ops))) {
                stats_.invalid_decodes++;
                break;
            }
            seen.insert(va);
            bool fresh = mark_at(va) == B_NONE;
            mark(va) = B_INSN;
            for (uint32_t i = 1; i < d.insn.length && va + i < code_hi_; ++i)
                if (mark_at(va + i) == B_NONE) mark(va + i) = B_BODY;
            if (fresh) {
                stats_.insns++;
                switch (d.insn.meta.isa_ext) {
                case ZYDIS_ISA_EXT_X87: stats_.x87++; break;
                case ZYDIS_ISA_EXT_MMX: stats_.mmx++; break;
                case ZYDIS_ISA_EXT_SSE: stats_.sse++; break;
                case ZYDIS_ISA_EXT_SSE2: stats_.sse2++; break;
                case ZYDIS_ISA_EXT_SSE3: case ZYDIS_ISA_EXT_SSSE3: case ZYDIS_ISA_EXT_SSE4:
                    stats_.sse3plus++; break;
                default: break;
                }
            }
            f.insn_count++;
            f.end = std::max<uint32_t>(f.end, va + d.insn.length);
            // immediates that point at a function prologue are callbacks / vtable stores
            for (int k = 0; k < d.insn.operand_count_visible; ++k) {
                const auto& op = d.ops[k];
                if (op.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || op.size != 32 || op.imm.is_relative) continue;
                uint32_t v = (uint32_t)op.imm.value.u;
                // Delphi's exception frames: the handler is a routine (the system calls it), a try/finally's jump to its
                // finally code is one too, and except blocks are part of this routine
                if (data_in_code_ && d.insn.mnemonic == ZYDIS_MNEMONIC_PUSH && in_code(v)) {
                    DelphiHandler dh = delphi_handler(pe_, va, v);
                    if (dh.kind) {
                        ZydisDecodedInstruction ji;
                        ZydisDecodedOperand jo[ZYDIS_MAX_OPERAND_COUNT];
                        ZyanU64 jt = 0;
                        if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, pe_.ptr_va(v), 15, &ji, jo)) &&
                            ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&ji, &jo[0], v, &jt)))
                            queue((uint32_t)jt, FuncOrigin::Call);   // @HandleFinally, @HandleAnyException, @HandleOnException
                        queue(v, FuncOrigin::Call);
                        if (dh.kind == 1) queue(v + 5, FuncOrigin::Call);
                        for (uint32_t b : dh.blocks) blocks.push_back(b);
                        for (uint32_t i = 0; i < dh.table_bytes; ++i)
                            if (in_code(v + 5 + i) && mark_at(v + 5 + i) == B_NONE) mark(v + 5 + i) = B_TABLE;
                        continue;
                    }
                }
                if (!in_code(v) || funcs_.count(v) || v == va) continue;
                // Delphi's run-time library swaps a frame's handler for one of its own while an except block runs
                // ("mov [frame + 4], offset handler"): that handler, a jump, and the code after it are routines too
                if (data_in_code_ && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                    d.ops[0].mem.disp.value == 4 && d.ops[0].mem.base != ZYDIS_REGISTER_NONE && d.ops[0].mem.index == ZYDIS_REGISTER_NONE &&
                    big(d.ops[0].mem.base) != ZYDIS_REGISTER_EBP && big(d.ops[0].mem.base) != ZYDIS_REGISTER_ESP && in_code(v + 5)) {
                    queue(v, FuncOrigin::Call);
                    if (*pe_.ptr_va(v) == 0xE9) queue(v + 5, FuncOrigin::Call);
                    continue;
                }
                // Delphi's try/finally: the address its "ret" jumps to is part of this routine
                if (data_in_code_ && d.insn.mnemonic == ZYDIS_MNEMONIC_PUSH && delphi_resume_label(pe_, va, v)) {
                    blocks.push_back(v);
                    continue;
                }
                const uint8_t* q = pe_.ptr_va(v);
                bool prologue = (q[0] == 0x55 && q[1] == 0x8B && q[2] == 0xEC) || (q[0] == 0x8B && q[1] == 0xFF && q[2] == 0x55) ||
                                (q[0] == 0x6A && q[1] == 0xFF && q[2] == 0x68) || (q[0] == 0x83 && q[1] == 0xEC) ||
                                (q[0] == 0x81 && q[1] == 0xEC) || (q[0] == 0x64 && q[1] == 0xA1);
                // or code right after the end of another routine (a return, a tail jump or padding): a leaf callback such as
                // MSVC's "mov eax, ecx; ..." constructors, pushed as an argument
                if (!prologue && pe_.contains_va(v - 1)) {
                    uint8_t b1 = q[-1];
                    prologue = b1 == 0xC3 || b1 == 0xCC || (pe_.contains_va(v - 3) && q[-3] == 0xC2 && q[-1] == 0x00) ||
                               (pe_.contains_va(v - 5) && q[-5] == 0xE9) || (pe_.contains_va(v - 2) && q[-2] == 0xEB);   // a tail jump
                }
                if (prologue) queue(v, FuncOrigin::DataPtr);
            }
            hist.push_back(d);
            if (hist.size() > 24) hist.erase(hist.begin());

            const uint32_t next = va + d.insn.length;
            const auto m = d.insn.mnemonic;
            const auto& op0 = d.ops[0];

            if (m == ZYDIS_MNEMONIC_RET || m == ZYDIS_MNEMONIC_INT3 || m == ZYDIS_MNEMONIC_HLT ||
                m == ZYDIS_MNEMONIC_UD2 || m == ZYDIS_MNEMONIC_IRETD) {
                break;
            }

            if (is_cond_branch(m)) {
                ZyanU64 tgt;
                if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op0, va, &tgt)) && in_code((uint32_t)tgt))
                    blocks.push_back((uint32_t)tgt);
                va = next;
                continue;
            }

            if (m == ZYDIS_MNEMONIC_CALL) {
                if (op0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    ZyanU64 tgt;
                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op0, va, &tgt))) {
                        if ((uint32_t)tgt == next) { va = next; continue; } // call $+5 (get EIP)
                        queue((uint32_t)tgt, FuncOrigin::Call);
                    }
                } else if (op0.type == ZYDIS_OPERAND_TYPE_MEMORY && op0.mem.base == ZYDIS_REGISTER_NONE &&
                           op0.mem.index == ZYDIS_REGISTER_NONE) {
                    const PeImport* im = pe_.import_for_iat((uint32_t)op0.mem.disp.value);
                    if (im) {
                        stats_.import_calls++;
                        std::string key = im->dll + "!" + (im->name.empty() ? "#" + std::to_string(im->ordinal) : im->name);
                        stats_.imports_used[key]++;
                        if (is_noreturn_import(im->name)) break;
                    } else {
                        f.indirect_calls.push_back(va);
                        stats_.indirect_calls++;
                    }
                } else {
                    f.indirect_calls.push_back(va);
                    stats_.indirect_calls++;
                }
                va = next;
                continue;
            }

            if (m == ZYDIS_MNEMONIC_JMP) {
                if (op0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    ZyanU64 t64;
                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op0, va, &t64))) {
                        uint32_t tgt = (uint32_t)t64;
                        if (tgt != f.start && funcs_.count(tgt)) {
                            // tail call into a known function
                        } else if (in_code(tgt)) {
                            blocks.push_back(tgt);
                        }
                    }
                    break;
                }

                // --- indirect jump: try to resolve a switch table ---
                uint32_t table = 0;
                ZydisRegister idx = ZYDIS_REGISTER_NONE;
                if (op0.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                    if (op0.mem.base == ZYDIS_REGISTER_NONE && op0.mem.index == ZYDIS_REGISTER_NONE) {
                        const PeImport* im = pe_.import_for_iat((uint32_t)op0.mem.disp.value);
                        if (im) { stats_.import_calls++; break; } // import tail call / thunk
                    }
                    if (op0.mem.base == ZYDIS_REGISTER_NONE && op0.mem.index != ZYDIS_REGISTER_NONE && op0.mem.scale == 4) {
                        table = (uint32_t)op0.mem.disp.value;
                        idx = big(op0.mem.index);
                    }
                } else if (op0.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    // mov reg, [idx*4 + table] ; jmp reg
                    ZydisRegister r = big(op0.reg.value);
                    for (int k = (int)hist.size() - 2; k >= 0 && k >= (int)hist.size() - 6; --k) {
                        const Dec& h = hist[k];
                        if (h.insn.mnemonic == ZYDIS_MNEMONIC_MOV && h.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            big(h.ops[0].reg.value) == r && h.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                            h.ops[1].mem.base == ZYDIS_REGISTER_NONE && h.ops[1].mem.scale == 4) {
                            table = (uint32_t)h.ops[1].mem.disp.value;
                            idx = big(h.ops[1].mem.index);
                            break;
                        }
                    }
                }

                std::vector<uint32_t> targets;
                if (table && pe_.contains_va(table)) {
                    // bound: cmp idx, imm  (possibly through a movzx byte index table)
                    int64_t bound = -1;
                    bool and_bound = false;
                    uint32_t byte_table = 0;
                    ZydisRegister cmp_reg = idx;
                    // unoptimised code keeps the index in a local: "cmp [ebp-x], imm / ja / mov idx, [ebp-x] / jmp":
                    // once idx is loaded from memory, only a compare of that same memory bounds it (an earlier
                    // compare or "and" of the register is about another value)
                    bool from_mem = false;
                    ZydisRegister mem_base = ZYDIS_REGISTER_NONE;
                    int64_t mem_disp = 0;
                    for (int k = (int)hist.size() - 2; k >= 0; --k) {
                        const Dec& h = hist[k];
                        if (from_mem) {
                            if (h.insn.mnemonic == ZYDIS_MNEMONIC_CMP && h.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                                h.ops[0].mem.base == mem_base && h.ops[0].mem.index == ZYDIS_REGISTER_NONE &&
                                h.ops[0].mem.disp.value == mem_disp && h.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                                bound = (int64_t)(h.ops[1].imm.value.u & 0xFFFFFFFFu) + 1;
                                break;
                            }
                            // the local written again before the compare: stop looking
                            if (h.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && h.ops[0].mem.base == mem_base &&
                                h.ops[0].mem.disp.value == mem_disp && h.insn.mnemonic != ZYDIS_MNEMONIC_CMP) break;
                            continue;
                        }
                        if (!byte_table && h.insn.mnemonic == ZYDIS_MNEMONIC_MOV && h.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            big(h.ops[0].reg.value) == cmp_reg && h.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                            h.ops[1].mem.index == ZYDIS_REGISTER_NONE &&
                            (big(h.ops[1].mem.base) == ZYDIS_REGISTER_EBP || big(h.ops[1].mem.base) == ZYDIS_REGISTER_ESP)) {
                            from_mem = true;
                            mem_base = h.ops[1].mem.base;
                            mem_disp = h.ops[1].mem.disp.value;
                            continue;
                        }
                        if (!byte_table && h.insn.mnemonic == ZYDIS_MNEMONIC_MOVZX &&
                            h.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && big(h.ops[0].reg.value) == idx &&
                            h.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY && h.ops[1].size == 8 &&
                            h.ops[1].mem.index == ZYDIS_REGISTER_NONE && h.ops[1].mem.base != ZYDIS_REGISTER_NONE) {
                            byte_table = (uint32_t)h.ops[1].mem.disp.value;
                            cmp_reg = big(h.ops[1].mem.base);
                            continue;
                        }
                        // "and idx, imm" bounds the index directly
                        if (h.insn.mnemonic == ZYDIS_MNEMONIC_AND && h.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            big(h.ops[0].reg.value) == cmp_reg && h.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                            bound = (int64_t)(h.ops[1].imm.value.u & 0xFFFFFFFFu) + 1;
                            and_bound = true;
                            break;
                        }
                        if (h.insn.mnemonic == ZYDIS_MNEMONIC_CMP && h.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            big(h.ops[0].reg.value) == cmp_reg && h.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                            bound = (int64_t)h.ops[1].imm.value.u + 1;
                            break;
                        }
                    }
                    uint32_t scanned = 0;
                    // entries that look like this function's code; up to the bound when there is one (a big switch
                    // can have more than 256 cases: The Guild 2's message handler has 297)
                    uint32_t scan_max = !byte_table && bound > 256 && bound <= 4096 ? (uint32_t)bound : 256;
                    for (uint32_t i = 0; i < scan_max; ++i) {
                        uint32_t e;
                        if (!pe_.read_u32(table + i * 4, e) || !in_code(e)) break;
                        if (e > va + 0x10000 || e + 0x10000 < va) break;
                        scanned = i + 1;
                    }
                    uint32_t count = 0;
                    if (byte_table && bound > 0 && bound <= 4096) {
                        uint8_t mx = 0;
                        for (int64_t i = 0; i < bound; ++i) {
                            const uint8_t* bp = pe_.ptr_va(byte_table + (uint32_t)i);
                            if (!bp) break;
                            // a byte that indexes past the valid dword entries means the bound overran the byte table
                            // (bound taken from an unrelated compare); stop there so code after it isn't hidden
                            if (scanned && *bp >= scanned) { bound = i; break; }
                            mx = std::max(mx, *bp);
                        }
                        count = mx + 1u;
                        if (in_code(byte_table))
                            for (int64_t i = 0; i < bound; ++i) mark(byte_table + (uint32_t)i) = B_TABLE;
                    } else if (and_bound) {
                        // small masks are exact; big ones (e.g. 0xFF) are clipped by the scan
                        count = bound <= 64 ? (uint32_t)bound : (uint32_t)std::min<int64_t>(bound, scanned);
                    } else if (bound > 0 && bound <= 4096) {
                        count = scanned ? (uint32_t)std::min<int64_t>(bound, scanned) : (uint32_t)bound;
                    } else {
                        count = scanned;
                    }
                    for (uint32_t i = 0; i < count; ++i) {
                        uint32_t e;
                        if (pe_.read_u32(table + i * 4, e) && in_code(e)) targets.push_back(e);
                    }
                    if (targets.empty() && !byte_table) {
                        // negative index into the end of a table (MSVC memcpy: jmp [ecx*4 + TableEnd], ecx < 0)
                        for (uint32_t k = 1; k <= 64; ++k) {
                            uint32_t e;
                            if (!pe_.read_u32(table - 4 * k, e) || !in_code(e) || e > va + 0x10000 || e + 0x10000 < va) break;
                            targets.push_back(e);
                        }
                    }
                    // Delphi's Move: "sub idx, n; jg ...; jmp [idx*4 + table]" indexes backwards from the table's
                    // address: n + 1 entries ending with the one at that address
                    uint32_t neg_first = 0;
                    if (data_in_code_ && !byte_table && hist.size() >= 3) {
                        const Dec& jg = hist[hist.size() - 2];
                        const Dec& sub = hist[hist.size() - 3];
                        if (jg.insn.mnemonic == ZYDIS_MNEMONIC_JNLE && sub.insn.mnemonic == ZYDIS_MNEMONIC_SUB &&
                            sub.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && big(sub.ops[0].reg.value) == idx &&
                            sub.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && sub.ops[1].imm.value.u <= 64) {
                            uint32_t n = (uint32_t)sub.ops[1].imm.value.u;
                            std::vector<uint32_t> back;
                            for (uint32_t k = 0; k <= n; ++k) {
                                uint32_t e;
                                if (!pe_.read_u32(table - 4 * k, e) || !in_code(e)) { back.clear(); break; }
                                back.push_back(e);
                            }
                            if (!back.empty()) { targets = back; neg_first = table - 4 * n; count = n + 1; }
                        }
                    }
                    if (const char* dbg = kiln_switch("KILN_DBG_TBL")) {
                        uint32_t a = (uint32_t)strtoul(dbg, nullptr, 16);
                        if ((a >= table && a < table + count * 4) || (byte_table && a >= byte_table && a < byte_table + (uint32_t)bound))
                            fprintf(stderr, "table covering %08X: jmp at %08X table %08X count %u byte_table %08X bound %lld\n", a, va, table,
                                    count, byte_table, (long long)bound);
                    }
                    if (const char* dump = kiln_switch("KILN_DUMP_TABLES")) {   // every table, for checking a game's switches
                        static FILE* df = fopen(dump, "w");
                        if (df) fprintf(df, "%08X %08X %u %08X %lld\n", va, table, count, byte_table, (long long)bound);
                    }
                    if (!targets.empty()) {
                        JumpTable jt{va, table, count, byte_table, {}};
                        jt.targets = targets;
                        tables_.push_back(jt);
                        uint32_t first = neg_first ? neg_first : table;
                        if (in_code(first))
                            for (uint32_t i = 0; i < count * 4; ++i)
                                if (in_code(first + i)) mark(first + i) = B_TABLE;
                    }
                }
                // Delphi's FillChar: "lea r, [r*2 + end]; jmp r" jumps into a run of stores four bytes apart that ends at "end"
                if (targets.empty() && data_in_code_ && op0.type == ZYDIS_OPERAND_TYPE_REGISTER && hist.size() >= 2) {
                    const Dec& lea = hist[hist.size() - 2];
                    if (lea.insn.mnemonic == ZYDIS_MNEMONIC_LEA && big(lea.ops[0].reg.value) == big(op0.reg.value) &&
                        lea.ops[1].mem.base == ZYDIS_REGISTER_NONE && big(lea.ops[1].mem.index) == big(op0.reg.value) &&
                        lea.ops[1].mem.scale == 2 && in_code((uint32_t)lea.ops[1].mem.disp.value)) {
                        uint32_t end = (uint32_t)lea.ops[1].mem.disp.value;
                        targets.push_back(end);
                        for (uint32_t a = end - 4; a > va && end - a <= 256; a -= 4) {
                            ZydisDecodedInstruction in2;
                            ZydisDecodedOperand ops2[ZYDIS_MAX_OPERAND_COUNT];
                            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, pe_.ptr_va(a), 15, &in2, ops2)) || in2.length > 4 ||
                                in2.mnemonic != ZYDIS_MNEMONIC_MOV) break;
                            targets.push_back(a);
                        }
                        JumpTable jt{va, 0, 0, 0, {}};
                        jt.targets = targets;
                        tables_.push_back(jt);
                    }
                }
                if (targets.empty()) {
                    f.unresolved_jumps.push_back(va);
                } else {
                    for (uint32_t t : targets) blocks.push_back(t);
                }
                break;
            }

            va = next;
        }
    }
    f.block_count = (uint32_t)block_starts.size();
}

// Exception-handling tables kept in the code section (Microsoft's DLLs): a C++ FuncInfo (its magic number) or an
// SEH4 / SEH3 scope table (-2 or -1 first). The code that sets up a frame's handler holds their address, but they
// aren't code; walked as code, they lead on into strings and other tables (msvcp110.dll: thousands of "functions").
static bool eh_table_at(const PeImage& pe, uint32_t va) {
    uint32_t w;
    if (!pe.read_u32(va, w)) return false;
    return w == 0x19930520u || w == 0x19930521u || w == 0x19930522u || w == 0xFFFFFFFEu || w == 0xFFFFFFFFu;
}

// Text kept in the code section (msvcp110.dll's error messages, pointed to from tables there): a run of at least
// eight printable characters, half of them letters, ending in a NUL, or four or more as UTF-16. Code doesn't look
// like that; a short run can (push 0x00402530 is "h0%@" and a NUL: an exception-unwinding funclet's first line).
static bool text_at(const PeImage& pe, uint32_t va) {
    const uint8_t* p = pe.ptr_va(va);
    if (!p || !pe.ptr_va(va + 255)) return false;
    auto printable = [](uint8_t b) { return (b >= 0x20 && b < 0x7F) || b == '\t' || b == '\n' || b == '\r'; };
    int n = 0;
    while (n < 256 && printable(p[n])) ++n;
    if (n >= 8 && n < 256 && p[n] == 0) {
        int letters = 0;
        for (int i = 0; i < n; ++i) letters += (p[i] | 0x20) >= 'a' && (p[i] | 0x20) <= 'z';
        if (2 * letters >= n) return true;
    }
    int w = 0;
    while (2 * w + 1 < 256 && printable(p[2 * w]) && p[2 * w + 1] == 0) ++w;
    return w >= 4 && 2 * w + 1 < 256 && p[2 * w] == 0 && p[2 * w + 1] == 0;
}

size_t Analyser::scan_data_pointers() {
    size_t added = 0;
    // An image with relocations lists every place holding an absolute address: one that points at code nothing has
    // reached yet is a function (C++ static constructors, callbacks, thread entries pushed as constants). Addresses
    // inside known functions (jump tables, exception handlers' labels) are left to the rules below.
    // In three steps, with the functions found walked in between: addresses held in data (vtables, callbacks), then
    // ones in instructions (pushed or moved constants), then the rest of the code sections, which is mostly switch
    // jump tables. A switch's cases are reached by walking its function; taking them as functions of their own
    // first gives each a copy of the rest of that function (Cube World: one 90 KB function with 87 cases).
    // With relocations, every real pointer in data has one, so a value without one that only looks like a code
    // address (a number or float that happens to fall there: Cube World has dozens) isn't taken as a function
    std::unordered_set<uint32_t> reloc_slots;
    if (pe_.has_relocs())
        for (uint32_t rva : pe_.reloc_rvas()) reloc_slots.insert(pe_.image_base() + rva);
    // An address that holds a relocated pointer itself is a table (a vtable kept in .text), never an instruction's
    // start: an instruction's address operand comes after its opcode
    auto table_at = [&](uint32_t v) { return reloc_slots.count(v) != 0; };
    auto reloc_pass = [&](int step) {
        for (uint32_t rva : pe_.reloc_rvas()) {
            uint32_t slot = pe_.image_base() + rva;
            bool in_code_sec = in_code(slot);
            int m = in_code_sec ? mark_at(slot) : B_NONE;
            int want = !in_code_sec ? 0 : (m == B_INSN || m == B_BODY) ? 1 : 2;
            if (want != step) continue;
            if (m == B_TABLE) continue;   // a switch's jump table: its cases are walked with its function
            uint32_t v;
            if (!pe_.read_u32(slot, v) || !in_code(v) || funcs_.count(v)) continue;
            // a switch's jump table whose function hasn't been found yet (it's found later, in a gap): three or more
            // relocated addresses in a row, each a little before the table. Taken now, every case would become a
            // function with its own copy of the rest of the switch (Alan Wake's physics: 35 copies of a 10,000
            // instruction function, 77 MB of C). Held until the rounds are done; walking the function reaches them.
            // Delphi puts a switch's table straight after its "jmp [reg*4 + table]", with the cases after the table
            if (step == 2 && hold_cases_ && m == B_NONE && data_in_code_) {
                bool held = false;
                for (uint32_t s = slot, k = 0; k < 4096 && in_code(s - 7) && reloc_slots.count(s); s -= 4, ++k) {
                    const uint8_t* q = pe_.ptr_va(s - 7);
                    uint32_t t;
                    if (q[0] == 0xFF && q[1] == 0x24 && (q[2] & 0xC7) == 0x85 && pe_.read_u32(s - 4, t) && t == s) { held = true; break; }
                }
                if (held) { held_cases_.push_back(v); continue; }
            }
            if (step == 2 && hold_cases_ && m == B_NONE) {
                auto case_like = [&](uint32_t s) {
                    uint32_t t;
                    return reloc_slots.count(s) && pe_.read_u32(s, t) && in_code(t) && t < s && s - t < 0x40000;
                };
                int run = 1;
                for (uint32_t s = slot - 4; run < 3 && case_like(s); s -= 4) ++run;
                for (uint32_t s = slot + 4; run < 3 && case_like(s); s += 4) ++run;
                if (run >= 3 && case_like(slot)) { held_cases_.push_back(v); continue; }
            }
            const uint8_t* p = pe_.ptr_va(v);
            if (mark_at(v) == B_INSN) {
                // already walked as part of something else (a vtable kept in .text, msvcr110.dll): a function of its
                // own if it starts like one, as for pointers in data below
                bool prologue = (p[0] == 0x8B && p[1] == 0xFF) || p[0] == 0x55 || (p[0] == 0x83 && p[1] == 0xEC) ||
                                (p[0] == 0x81 && p[1] == 0xEC) || p[0] == 0x56 || p[0] == 0x53 || p[0] == 0x57 || p[0] == 0x6A || p[0] == 0x68;
                uint8_t prev = *pe_.ptr_va(v - 1);
                if (!(prologue || prev == 0xC3 || prev == 0xCC || prev == 0x90)) continue;
            } else if (mark_at(v) != B_NONE) continue;
            if (*p == 0xCC || *p == 0x00 || eh_table_at(pe_, v) || text_at(pe_, v) || table_at(v)) continue;
            queue(v, FuncOrigin::DataPtr);
            ++added;
        }
    };
    for (int step = 0; step < 3; ++step) {
        reloc_pass(step);
        drain();
    }
    for (const auto& s : pe_.sections()) {
        if (s.executable()) continue;
        uint32_t lo = pe_.image_base() + s.va;
        uint32_t len = std::min(s.vsize ? s.vsize : s.raw_size, s.raw_size); // only initialised data
        for (uint32_t off = 0; off + 4 <= len; off += 4) {
            uint32_t v;
            if (!pe_.read_u32(lo + off, v) || !in_code(v)) continue;
            if (funcs_.count(v) || eh_table_at(pe_, v) || text_at(pe_, v) || table_at(v)) continue;
            if (!reloc_slots.empty() && !reloc_slots.count(lo + off)) continue;
            bool readonly = !s.writable();
            if (kiln_switch("KILN_DBG_PTR") && v == (uint32_t)strtoul(kiln_switch("KILN_DBG_PTR"), nullptr, 16))
                fprintf(stderr, "dbg ptr at %08X -> %08X mark %d readonly %d sec %s\n", lo + off, v, mark_at(v), readonly, s.name.c_str());
            if (readonly && mark_at(v) != B_TABLE) {
                // vtables: runs of code pointers in read-only data
                uint32_t pv = 0, nv = 0;
                bool neighbour = (off >= 4 && pe_.read_u32(lo + off - 4, pv) && in_code(pv)) ||
                                 (pe_.read_u32(lo + off + 4, nv) && in_code(nv));
                const uint8_t* q = pe_.ptr_va(v);
                bool prologue = (q[0] == 0x8B && q[1] == 0xFF) || (q[0] == 0x55 && q[1] == 0x8B) || (q[0] == 0x83 && q[1] == 0xEC) ||
                                (q[0] == 0x81 && q[1] == 0xEC);
                if (neighbour || prologue) { queue(v, FuncOrigin::DataPtr); ++added; continue; }
                if (mark_at(v) != B_NONE) continue;
            }
            if (mark_at(v) == B_INSN) {
                // a pointer in data to an instruction start inside another function's body:
                // the code is shared (fall-through into a separately callable function)
                const uint8_t* q = pe_.ptr_va(v);
                bool prologue = (q[0] == 0x8B && q[1] == 0xFF) || q[0] == 0x55 || (q[0] == 0x83 && q[1] == 0xEC) ||
                                (q[0] == 0x81 && q[1] == 0xEC) || q[0] == 0x56 || q[0] == 0x53 || q[0] == 0x57 || q[0] == 0x6A || q[0] == 0x68;
                uint8_t prev = *pe_.ptr_va(v - 1);
                if (prologue || prev == 0xC3 || prev == 0xCC || prev == 0x90) { queue(v, FuncOrigin::DataPtr); ++added; }
                continue;
            }
            if (mark_at(v) != B_NONE) continue;
            // must not start in padding
            const uint8_t* p = pe_.ptr_va(v);
            if (*p == 0xCC || *p == 0x00) continue;
            // previous byte should be padding or end of something already known
            if (v > code_lo_) {
                uint8_t prev = *pe_.ptr_va(v - 1);
                uint8_t pm = mark_at(v - 1);
                bool prologue = (p[0] == 0x8B && p[1] == 0xFF) || (p[0] == 0x55 && p[1] == 0x8B && p[2] == 0xEC) ||
                                (p[0] == 0x83 && p[1] == 0xEC) || (p[0] == 0x81 && p[1] == 0xEC);
                if (!(prev == 0xCC || prev == 0x90 || prev == 0xC3 || pm == B_INSN || pm == B_BODY || pm == B_TABLE || prologue)) continue;
            }
            queue(v, FuncOrigin::DataPtr);
            ++added;
        }
    }
    return added;
}

// The length of a padding instruction at va (int3, nop of any length, xchg / lea of a register to itself), 0 if
// it's something else
uint32_t Analyser::pad_len(uint32_t va) const {
    static thread_local ZydisDecoder dec = make_decoder();
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    const uint8_t* q = pe_.ptr_va(va);
    if (!q) return 0;
    if (*q == 0xCC || *q == 0x90) return 1;
    size_t avail = std::min<size_t>(15, code_hi_ - va);
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, q, avail, &in, ops))) return 0;
    switch (in.mnemonic) {
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_INT3: return in.length;
    case ZYDIS_MNEMONIC_XCHG:   // (not "mov edi,edi": that's a hot-patchable function's first instruction)
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[0].reg.value == ops[1].reg.value)
            return in.length;
        return 0;
    case ZYDIS_MNEMONIC_LEA:
        // lea esi,[esi+0] and GCC's lea esi,[esi*1+0] / [esi+eiz*1+0]
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[1].mem.disp.value == 0 &&
            ((ops[1].mem.base == ops[0].reg.value && ops[1].mem.index == ZYDIS_REGISTER_NONE) ||
             (ops[1].mem.base == ZYDIS_REGISTER_NONE && ops[1].mem.index == ops[0].reg.value && ops[1].mem.scale <= 1)))
            return in.length;
        return 0;
    default: return 0;
    }
}

// An instruction's length at va (1 where it doesn't decode), whether it ends a routine, and a direct jmp's target
uint32_t Analyser::insn_len(uint32_t va, bool* ends, uint32_t* target) const {
    static thread_local ZydisDecoder dec = make_decoder();
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    const uint8_t* q = pe_.ptr_va(va);
    *ends = false;
    *target = 0;
    if (!q) return 1;
    size_t avail = std::min<size_t>(15, code_hi_ - va);
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, q, avail, &in, ops))) return 1;
    if (in.mnemonic == ZYDIS_MNEMONIC_JMP && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        *target = va + in.length + (uint32_t)ops[0].imm.value.s;
    *ends = in.mnemonic == ZYDIS_MNEMONIC_RET || in.mnemonic == ZYDIS_MNEMONIC_JMP || in.mnemonic == ZYDIS_MNEMONIC_UD2 ||
            in.mnemonic == ZYDIS_MNEMONIC_HLT;
    return in.length;
}

size_t Analyser::scan_gaps() {
    size_t added = 0;
    for (uint32_t va = code_lo_; va < code_hi_; ++va) {
        if (mark_at(va) != B_NONE || !pe_.is_code_va(va)) continue;
        uint8_t b = *pe_.ptr_va(va);
        if (b == 0xCC || b == 0x90 || b == 0x00) continue;
        // start of an undiscovered run: accept if preceded by padding / known code and 16-byte aligned
        bool prev_ok = va == code_lo_;
        if (!prev_ok) {
            uint8_t pb = *pe_.ptr_va(va - 1);
            uint8_t pm = mark_at(va - 1);
            prev_ok = pb == 0xCC || pb == 0x90 || pm != B_NONE || pad_start_.count(va);
        }
        const uint8_t* q = pe_.ptr_va(va);
        bool hotpatch = va + 2 < code_hi_ && q[0] == 0x8B && q[1] == 0xFF;           // MSVC "mov edi,edi" entry
        bool after_ret = va > code_lo_ && (*pe_.ptr_va(va - 1) == 0xC3 || (va > code_lo_ + 2 && *pe_.ptr_va(va - 3) == 0xC2));
        if ((prev_ok && (va & 0xF) == 0) || hotpatch || pad_start_.count(va) || (after_ret && q[0] == 0x55 && q[1] == 0x8B && q[2] == 0xEC)) {
            queue(va, FuncOrigin::Gap);
            ++added;
        }
        // skip to the end of this run, an instruction at a time. Padding (int3, nops, "lea esi,[esi+0]", "mov edi,edi")
        // that fills up to a 16-byte boundary ends it, and a function may start there; 0xCC or 0x90 bytes inside an
        // instruction (a displacement, an immediate) don't (Alan Wake's physics interpreter came out as dozens of
        // "functions" that way, each a copy of the rest of it)
        uint32_t p = va;
        bool ended = false;   // the last instruction ended a routine (ret, jmp, int3...)
        uint32_t jmp_to = 0;  // where it jumped to (a direct jmp)
        while (p < code_hi_ && mark_at(p) == B_NONE) {
            uint32_t len = pad_len(p);
            if (len) {
                // padding between functions: int3 only (MSVC), or after the end of a routine (GCC's nops); a
                // compiler's alignment of a loop inside a function ("lea ebx,[ebx+0]", nops) follows other code
                uint32_t e = p;
                bool all_int3 = true;
                while (e < code_hi_ && mark_at(e) == B_NONE && (len = pad_len(e)) != 0) {
                    for (uint32_t k = 0; k < len; ++k) all_int3 = all_int3 && *pe_.ptr_va(e + k) == 0xCC;
                    e += len;
                }
                // what follows looks like a function's start ("mov edi,edi", "push ebp / mov ebp,esp")
                const uint8_t* f = e + 3 <= code_hi_ ? pe_.ptr_va(e) : nullptr;
                bool starts = f && ((f[0] == 0x8B && f[1] == 0xFF) || (f[0] == 0x55 && f[1] == 0x8B && f[2] == 0xEC));
                // (a jump just past the padding is the same function going on: MSVC enters an aligned loop that way)
                // (16 bytes or more is never a loop's alignment)
                bool between = all_int3 || e - p >= 16 || (ended && !(jmp_to >= e && jmp_to < e + 0x1000));
                if (e >= code_hi_ || mark_at(e) != B_NONE || (between && ((e & 0xF) == 0 || starts))) {
                    if (e < code_hi_ && mark_at(e) == B_NONE) pad_start_.insert(e);
                    p = e;
                    break;
                }
                p = e;
                ended = false;
                continue;
            }
            p += insn_len(p, &ended, &jmp_to);
        }
        va = p - 1;
    }
    return added;
}

void Analyser::compute_stats() {
    stats_.code_bytes = stats_.covered_bytes = stats_.padding_bytes = stats_.jump_table_bytes = 0;
    for (uint32_t va = code_lo_; va < code_hi_; ++va) {
        if (!pe_.is_code_va(va)) continue;
        const PeSection* s = pe_.section_for_va(va);
        if (va - pe_.image_base() - s->va >= s->raw_size) continue; // uninitialised tail
        stats_.code_bytes++;
        uint8_t m = mark_at(va);
        if (m == B_INSN || m == B_BODY) stats_.covered_bytes++;
        else if (m == B_TABLE) stats_.jump_table_bytes++;
        else {
            uint8_t b = *pe_.ptr_va(va);
            if (b == 0xCC || b == 0x90 || b == 0x00) stats_.padding_bytes++;
        }
    }
    stats_.unresolved_jumps = 0;
    for (const auto& [a, f] : funcs_) stats_.unresolved_jumps += f.unresolved_jumps.size();
}

std::string Analyser::report_json() const {
    std::ostringstream o;
    char hex[16];
    auto H = [&](uint32_t v) { std::snprintf(hex, sizeof hex, "\"0x%08X\"", v); return std::string(hex); };
    const auto& s = stats_;
    uint64_t unknown = s.code_bytes - s.covered_bytes - s.padding_bytes - s.jump_table_bytes;
    std::map<FuncOrigin, size_t> by_origin;
    for (const auto& [a, f] : funcs_) by_origin[f.origin]++;

    o << "{\n";
    o << "  \"image_base\": " << H(pe_.image_base()) << ",\n";
    o << "  \"entry\": " << H(pe_.entry_va()) << ",\n";
    o << "  \"timestamp\": " << pe_.timestamp() << ",\n";
    o << "  \"has_relocs\": " << (pe_.has_relocs() ? "true" : "false") << ",\n";
    o << "  \"functions\": " << funcs_.size() << ",\n";
    o << "  \"functions_by_origin\": {";
    bool first = true;
    for (auto& [k, v] : by_origin) { o << (first ? "" : ", ") << "\"" << origin_name(k) << "\": " << v; first = false; }
    o << "},\n";
    o << "  \"jump_tables\": " << tables_.size() << ",\n";
    o << "  \"code_bytes\": " << s.code_bytes << ",\n";
    o << "  \"covered_bytes\": " << s.covered_bytes << ",\n";
    o << "  \"padding_bytes\": " << s.padding_bytes << ",\n";
    o << "  \"jump_table_bytes\": " << s.jump_table_bytes << ",\n";
    o << "  \"unknown_bytes\": " << unknown << ",\n";
    char pct[32];
    std::snprintf(pct, sizeof pct, "%.2f", s.code_bytes ? 100.0 * (s.code_bytes - unknown) / s.code_bytes : 0.0);
    o << "  \"coverage_percent\": " << pct << ",\n";
    o << "  \"instructions\": " << s.insns << ",\n";
    o << "  \"isa\": {\"x87\": " << s.x87 << ", \"mmx\": " << s.mmx << ", \"sse\": " << s.sse << ", \"sse2\": " << s.sse2
      << ", \"sse3plus\": " << s.sse3plus << "},\n";
    o << "  \"invalid_decodes\": " << s.invalid_decodes << ",\n";
    o << "  \"indirect_calls\": " << s.indirect_calls << ",\n";
    o << "  \"import_calls\": " << s.import_calls << ",\n";
    o << "  \"unresolved_jumps\": " << s.unresolved_jumps << ",\n";
    o << "  \"unresolved_jump_sites\": [";
    first = true;
    size_t shown = 0;
    for (const auto& [a, f] : funcs_)
        for (uint32_t j : f.unresolved_jumps) {
            if (shown++ >= 64) break;
            o << (first ? "" : ", ") << H(j);
            first = false;
        }
    o << "],\n";
    o << "  \"imports_used\": {";
    first = true;
    for (const auto& [k, v] : s.imports_used) { o << (first ? "\n    " : ",\n    ") << "\"" << k << "\": " << v; first = false; }
    o << "\n  }\n}\n";
    return o.str();
}

} // namespace kiln
