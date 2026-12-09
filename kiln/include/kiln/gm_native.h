// PocketKiln - GameMaker bytecode (data.win) to C, run by the recompiled GameMaker runner
// SPDX-License-Identifier: MIT
//
// The 64-bit GameMaker runner interprets data.win's bytecode: a loop calls one handler per instruction,
// handler(instruction word, stack pointer, operand pointer, VM state) -> new stack pointer. gm_find_vm
// recognises that loop in the runner's code. gm_native then writes one C function per bytecode blob: the
// instructions in order, branches as gotos, no decoding or dispatch, each instruction calling the runner's
// own handler so behaviour is unchanged. A hook at the loop's top (a recompiler hook) runs the native
// function for the code being executed and hands back to the interpreter for anything unusual.
#pragma once

#include "kiln/gm.h"
#include "kiln/pe64.h"

#include <cstdint>
#include <map>
#include <string>

namespace kiln::gm {

// What gm_find_vm learns about the runner's interpreter loop. Registers are x86 encoding numbers
// (0 rax ... 15 r15); offsets are into the VM state structure unless noted.
struct GmVm {
    uint64_t loop_top = 0;      // top of the interpreter loop (the hook goes here)
    uint64_t exc_check = 0;     // after a handler: where the loop checks the exception flag
    uint64_t ret_addr = 0;      // return address of the handler call
    uint64_t exc_flag = 0;      // byte: an exception was thrown
    uint64_t size_table = 0;    // int[16]: operand bytes by operand type, for instructions with bit 30 set
    uint64_t handler_table = 0; // handler by (opcode & 0x1f)
    int vm_reg = -1, sp_reg = -1, h_reg = -1, size_reg = -1;
    int32_t sp_spill = 0, h_spill = 0;   // [rsp + n] copies of the stack pointer and the next handler
    int32_t pc_off = 0, end_off = 0, cur_off = 0, code_off = 0, stack_off = 0, idx_off = 0, handlers_off = 0;
    int32_t margin = 0;          // the loop grows the stack when sp < stack + margin
    uint32_t sizes[16] = {};
    uint64_t handlers[32] = {};
};

bool gm_find_vm(const Pe64Image& pe, GmVm& vm, std::string& why);

struct GmNativeStats { uint64_t blobs = 0, unique = 0, instructions = 0, files = 0, skipped = 0; };

// Writes gm_native_NNN.c and gm_native_table.c into out_dir (next to the runner's recompiled C, whose
// k64_decls.h they include). Returns false with err if the bytecode can't be translated.
bool gm_native(const DataWin& dw, const GmVm& vm, const std::string& out_dir, GmNativeStats& st, std::string& err);

// The recompiler hooks that connect the interpreter loop to the native code, and their declarations.
std::map<uint64_t, std::string> gm_hooks(const GmVm& vm);
std::string gm_hook_decls();

} // namespace kiln::gm
