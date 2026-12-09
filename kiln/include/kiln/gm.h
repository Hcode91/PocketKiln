// PocketKiln - GameMaker data.win reader and bytecode decoder (GameMaker Studio 2, bytecode 15-17)
// SPDX-License-Identifier: MIT
//
// A GameMaker game is the standard GameMaker runner (the .exe) plus data.win, which holds the game's
// own code as bytecode. This reads the code side of data.win: strings, code entries, variables and
// functions (whose references are chained through the bytecode), and decodes the instructions.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kiln::gm {

enum class Op : uint8_t {
    Conv = 0x07, Mul = 0x08, Div = 0x09, Rem = 0x0A, Mod = 0x0B, Add = 0x0C, Sub = 0x0D, And = 0x0E, Or = 0x0F,
    Xor = 0x10, Neg = 0x11, Not = 0x12, Shl = 0x13, Shr = 0x14, Cmp = 0x15, Pop = 0x45, Dup = 0x86, Ret = 0x9C,
    Exit = 0x9D, Popz = 0x9E, B = 0xB6, Bt = 0xB7, Bf = 0xB8, PushEnv = 0xBA, PopEnv = 0xBB, Push = 0xC0,
    PushLoc = 0xC1, PushGlb = 0xC2, PushBltn = 0xC3, PushI = 0x84, Call = 0xD9, CallV = 0x99, Break = 0xFF,
};

enum class Type : uint8_t { Double = 0, Float = 1, Int32 = 2, Int64 = 3, Bool = 4, Variable = 5, String = 6, Instance = 7, Int16 = 15 };

// How a variable operand is addressed (top 5 bits of its reference word)
enum class VarKind : uint8_t { Normal = 0x00, Array = 0x80, StackTop = 0xA0, Instance = 0xE0, ArrayPushAF = 0x10, ArrayPopAF = 0x90 };

struct Insn {
    uint32_t addr = 0;          // byte offset inside the code entry's bytecode
    Op op{};
    Type t1{}, t2{};
    uint8_t cmp = 0;            // Cmp: 1 lt, 2 le, 3 eq, 4 ne, 5 ge, 6 gt
    int16_t value16 = 0;        // low 16 bits: Int16 pushes, instance type, argument count, Break code, Dup size
    uint32_t raw = 0;           // the instruction word
    int32_t branch = 0;         // branches and env ops: byte offset from this instruction
    // operand
    int64_t ival = 0;           // Int32/Int64/Bool/Int16 constants, string index
    double dval = 0;            // Double/Float constants
    int32_t var = -1;           // variable index (VARI) for variable operands
    VarKind var_kind = VarKind::Normal;
    int32_t func = -1;          // function index (FUNC) for Call and Break pushref
    uint32_t length = 4;        // in bytes
};

struct CodeEntry {
    std::string name;
    uint32_t length = 0;        // bytes of bytecode in the blob
    uint16_t locals = 0, args = 0;
    bool weird_local_flag = false;
    uint32_t blob = 0;          // file offset of the bytecode blob (shared by a script and its functions)
    uint32_t offset = 0;        // where this entry starts inside the blob
};

struct Variable { std::string name; int32_t instance_type = 0; int32_t id = 0; uint32_t occurrences = 0; };
struct Function { std::string name; uint32_t occurrences = 0; };

class DataWin {
public:
    bool load(const std::string& path);
    const std::string& error() const { return error_; }
    int bytecode_version() const { return bc_; }
    const std::string& game_name() const { return name_; }

    const std::vector<std::string>& strings() const { return strings_; }
    const std::vector<CodeEntry>& code() const { return code_; }
    const std::vector<Variable>& variables() const { return vars_; }
    const std::vector<Function>& functions() const { return funcs_; }

    // Decodes the bytecode of a code entry (its whole blob from its offset to the blob's end). Returns
    // false with [err] for an instruction it doesn't know.
    bool decode(const CodeEntry& e, std::vector<Insn>& out, std::string& err) const;

    // Chunk name -> (file offset of contents, size)
    const std::map<std::string, std::pair<uint32_t, uint32_t>>& chunks() const { return chunks_; }

private:
    std::string error_, name_;
    std::vector<uint8_t> d_;
    int bc_ = 0;
    std::map<std::string, std::pair<uint32_t, uint32_t>> chunks_;
    std::vector<std::string> strings_;
    std::map<uint32_t, uint32_t> string_at_;     // file offset of a string's characters -> index
    std::vector<CodeEntry> code_;
    std::vector<Variable> vars_;
    std::vector<Function> funcs_;
    std::map<uint32_t, int32_t> var_ref_, func_ref_;   // file offset of a reference word -> index

    std::string cstr(uint32_t off) const;
    uint32_t u32(uint32_t off) const;
};

// A sprite frame's place on its texture page (TPAG), for recognising sprites in draw calls: the frame's rectangle on
// the page and the page's size.
struct SpriteFrame { std::string sprite; uint16_t frame = 0; uint32_t page_w = 0, page_h = 0; uint16_t x = 0, y = 0, w = 0, h = 0; };

// Reads every sprite's frames from data.win (just the SPRT, TPAG and TXTR entries and the names, not the whole file).
bool sprite_frames(const std::string& path, std::vector<SpriteFrame>& out, std::string& err);

const char* op_name(Op op);
const char* type_name(Type t);

} // namespace kiln::gm
