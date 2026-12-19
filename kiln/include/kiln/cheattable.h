// PocketKiln - Cheat Engine tables (.CT): their entries, for cheats in ported PC games
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kiln {

enum class CtType { Byte, Word, Dword, Qword, Float, Double, String, Bytes, Binary, Script, Group, Unknown };

struct CtEntry {
    int id = -1;
    int parent = -1;                  // index of the group it's in, -1 at the top
    int depth = 0;
    std::string description;
    CtType type = CtType::Unknown;
    std::string type_name;            // as the table writes it
    std::string address;              // "game.exe+12AB", "[game.exe+10]+4", a symbol...
    std::vector<std::string> offsets; // as the table lists them: the last one is applied first
    bool hex = false, is_signed = false, unicode = false;
    int length = 0;                   // String: characters; Bytes: bytes
    int bit_start = 0, bit_length = 1;
    std::vector<std::pair<std::string, std::string>> dropdown;   // value -> label
    std::string script;               // Auto Assembler, for Script entries
    std::string last_value;           // the value when the table was saved
};

struct CheatTable {
    std::vector<CtEntry> entries;                 // in table order, groups before their children
    std::map<std::string, std::string> symbols;   // user-defined symbols: name -> address expression
    bool has_lua = false;
};

// Reads a .CT (XML). False with err if it isn't one.
bool cheat_table_read(const std::string& xml, CheatTable& out, std::string& err);

} // namespace kiln
