// PocketKiln - Cheat Engine tables in a ported game: the table's value entries resolved against where PocketKiln
// loaded the game's exe and DLLs (module+offset, absolute addresses in a moved DLL, pointer chains, entries relative
// to their group, the table's own symbols), read and written by type, and held ("frozen") every frame.
// Script entries (Auto Assembler) patch code, so they're applied when the game is recompiled, not here.
// SPDX-License-Identifier: MIT
#include "rt_host.h"
#include "kiln/cheattable.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <sstream>

namespace krt {

namespace {

std::mutex g_mu;
kiln::CheatTable g_table;
bool g_loaded = false;
struct Held { std::vector<uint8_t> bytes; };
std::map<int, Held> g_held;   // entry index -> the value held every frame

std::string lower(std::string s) { for (char& c : s) c = (char)tolower((unsigned char)c); return s; }
bool readable(uint32_t a, uint32_t n) { return a >= 0x10000 && (uint64_t)a + n <= 0xFFFFFFFFull; }

// ---- addresses
struct Eval {
    const std::string& s;
    size_t i = 0;
    bool ok = true;
    int depth = 0;
    std::string why;
    explicit Eval(const std::string& str) : s(str) {}
    void ws() { while (i < s.size() && isspace((unsigned char)s[i])) ++i; }
    uint32_t term();
    uint32_t expr() {
        ws();
        uint32_t v = 0;
        bool neg = false;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) { neg = s[i] == '-'; ++i; }
        v = term();
        if (neg) v = (uint32_t)-v;
        for (;;) {
            ws();
            if (i >= s.size() || (s[i] != '+' && s[i] != '-')) break;
            char op = s[i++];
            uint32_t t = term();
            v = op == '+' ? v + t : v - t;
        }
        return v;
    }
};

uint32_t resolve_name(const std::string& name, bool& ok, std::string& why, int depth);

uint32_t Eval::term() {
    ws();
    if (i >= s.size()) { ok = false; why = "an empty address"; return 0; }
    if (s[i] == '[') {
        ++i;
        uint32_t a = expr();
        ws();
        if (i < s.size() && s[i] == ']') ++i;
        if (!readable(a, 4)) { ok = false; why = "a null pointer"; return 0; }
        return rd32(a);
    }
    if (s[i] == '(') { ++i; uint32_t a = expr(); ws(); if (i < s.size() && s[i] == ')') ++i; return a; }
    std::string tok;
    if (s[i] == '"') {
        size_t e = s.find('"', i + 1);
        tok = s.substr(i + 1, e == std::string::npos ? std::string::npos : e - i - 1);
        i = e == std::string::npos ? s.size() : e + 1;
        return resolve_name(tok, ok, why, depth + 1);
    }
    while (i < s.size() && s[i] != '+' && s[i] != '-' && s[i] != ']' && s[i] != ')' && !isspace((unsigned char)s[i])) tok += s[i++];
    // a number: hex (Cheat Engine's default), "0x..", or "#decimal"
    if (!tok.empty() && tok[0] == '#') return (uint32_t)strtoul(tok.c_str() + 1, nullptr, 10);
    std::string t = tok;
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) t = t.substr(2);
    bool hex = !t.empty();
    for (char c : t) if (!isxdigit((unsigned char)c)) { hex = false; break; }
    if (hex && t.size() <= 8) {
        uint32_t v = (uint32_t)strtoul(t.c_str(), nullptr, 16);
        // an absolute address inside a DLL PocketKiln loaded somewhere else: moved with it
        for (const auto& m : game_modules())
            if (m.original_base != m.base && v >= m.original_base && v - m.original_base < m.size) return v - m.original_base + m.base;
        return v;
    }
    return resolve_name(tok, ok, why, depth + 1);
}

uint32_t resolve_name(const std::string& name, bool& ok, std::string& why, int depth) {
    if (depth > 16) { ok = false; why = "symbols that refer to each other"; return 0; }
    std::string n = lower(name);
    if (const GameModuleInfo* m = game_module_named(n)) return m->base;
    if (n.size() > 4 && n.compare(n.size() - 4, 4, ".exe") == 0 && !game_has_modules()) return g_proc.image_base;
    for (const auto& [sym, expr] : g_table.symbols)
        if (lower(sym) == n) {
            Eval e(expr);
            e.depth = depth;
            uint32_t v = e.expr();
            if (!e.ok) { ok = false; why = e.why; }
            return v;
        }
    ok = false;
    why = "\"" + name + "\" isn't known (a symbol a script makes?)";
    return 0;
}

// an entry's address: its expression (relative to its group's for "+x"), then its pointer offsets (the table lists
// the last one applied first)
bool address_of(int idx, uint32_t& out, std::string& why, int depth = 0) {
    if (idx < 0 || idx >= (int)g_table.entries.size() || depth > 32) { why = "no address"; return false; }
    const kiln::CtEntry& e = g_table.entries[idx];
    if (e.address.empty()) { why = "no address"; return false; }
    uint32_t base = 0;
    std::string a = e.address;
    if (a[0] == '+' || a[0] == '-') {
        int p = e.parent;
        while (p >= 0 && g_table.entries[p].address.empty()) p = g_table.entries[p].parent;
        if (p < 0 || !address_of(p, base, why, depth + 1)) { why = "its group has no address"; return false; }
    }
    Eval ev(a);
    uint32_t v = base + ev.expr();
    if (!ev.ok) { why = ev.why; return false; }
    if (!e.offsets.empty()) {
        for (size_t k = e.offsets.size(); k-- > 0;) {
            if (!readable(v, 4)) { why = "a null pointer"; return false; }
            v = rd32(v);
            Eval o(e.offsets[k]);
            uint32_t off = o.expr();
            if (!o.ok) { why = o.why; return false; }
            v += off;
        }
    }
    out = v;
    return true;
}

int size_of(const kiln::CtEntry& e) {
    switch (e.type) {
    case kiln::CtType::Byte: return 1;
    case kiln::CtType::Word: return 2;
    case kiln::CtType::Dword: case kiln::CtType::Float: return 4;
    case kiln::CtType::Qword: case kiln::CtType::Double: return 8;
    case kiln::CtType::String: return std::max(1, e.length) * (e.unicode ? 2 : 1);
    case kiln::CtType::Bytes: return std::max(1, e.length);
    case kiln::CtType::Binary: return (e.bit_start + e.bit_length + 7) / 8;
    default: return 0;
    }
}

std::string format(const kiln::CtEntry& e, const uint8_t* b) {
    char t[64];
    uint64_t u = 0;
    memcpy(&u, b, std::min(8, std::max(0, size_of(e))));
    switch (e.type) {
    case kiln::CtType::Byte: case kiln::CtType::Word: case kiln::CtType::Dword: case kiln::CtType::Qword: {
        int bits = size_of(e) * 8;
        if (bits < 64) u &= (1ull << bits) - 1;
        if (e.hex) snprintf(t, sizeof t, "%llX", (unsigned long long)u);
        else if (e.is_signed) { int64_t s = bits < 64 && (u >> (bits - 1)) ? (int64_t)(u | ~((1ull << bits) - 1)) : (int64_t)u; snprintf(t, sizeof t, "%lld", (long long)s); }
        else snprintf(t, sizeof t, "%llu", (unsigned long long)u);
        return t;
    }
    case kiln::CtType::Float: { float f; memcpy(&f, b, 4); snprintf(t, sizeof t, "%.6g", f); return t; }
    case kiln::CtType::Double: { double d; memcpy(&d, b, 8); snprintf(t, sizeof t, "%.10g", d); return t; }
    case kiln::CtType::Binary: snprintf(t, sizeof t, "%llu", (unsigned long long)((u >> e.bit_start) & ((1ull << e.bit_length) - 1))); return t;
    case kiln::CtType::String: {
        std::string s;
        int n = std::max(1, e.length);
        for (int k = 0; k < n; ++k) {
            uint32_t ch = e.unicode ? (uint32_t)(b[2 * k] | b[2 * k + 1] << 8) : b[k];
            if (!ch) break;
            if (ch < 0x80) s += (char)ch;
            else if (ch < 0x800) { s += (char)(0xC0 | (ch >> 6)); s += (char)(0x80 | (ch & 0x3F)); }
            else { s += (char)(0xE0 | (ch >> 12)); s += (char)(0x80 | ((ch >> 6) & 0x3F)); s += (char)(0x80 | (ch & 0x3F)); }
        }
        return s;
    }
    case kiln::CtType::Bytes: {
        std::string s;
        for (int k = 0; k < size_of(e); ++k) { snprintf(t, sizeof t, k ? " %02X" : "%02X", b[k]); s += t; }
        return s;
    }
    default: return "";
    }
}

// the bytes a value written as text becomes (the old bytes, for a Binary entry's other bits)
bool parse_value(const kiln::CtEntry& e, const std::string& v, const uint8_t* old, std::vector<uint8_t>& out) {
    int n = size_of(e);
    out.assign(old, old + n);
    std::string s = v;
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    for (auto& [val, label] : e.dropdown) if (label == s) { s = val; break; }   // a drop-down label
    char* end = nullptr;
    switch (e.type) {
    case kiln::CtType::Byte: case kiln::CtType::Word: case kiln::CtType::Dword: case kiln::CtType::Qword: {
        uint64_t u = e.hex ? strtoull(s.c_str(), &end, 16) : (s[0] == '-' ? (uint64_t)strtoll(s.c_str(), &end, 10) : strtoull(s.c_str(), &end, 10));
        if (end == s.c_str()) return false;
        memcpy(out.data(), &u, n);
        return true;
    }
    case kiln::CtType::Float: { float f = strtof(s.c_str(), &end); if (end == s.c_str()) return false; memcpy(out.data(), &f, 4); return true; }
    case kiln::CtType::Double: { double d = strtod(s.c_str(), &end); if (end == s.c_str()) return false; memcpy(out.data(), &d, 8); return true; }
    case kiln::CtType::Binary: {
        uint64_t u = 0, x = strtoull(s.c_str(), &end, 10);
        if (end == s.c_str()) return false;
        memcpy(&u, old, std::min(8, n));
        uint64_t mask = ((1ull << e.bit_length) - 1) << e.bit_start;
        u = (u & ~mask) | ((x << e.bit_start) & mask);
        memcpy(out.data(), &u, std::min(8, n));
        return true;
    }
    case kiln::CtType::String: {
        std::fill(out.begin(), out.end(), 0);
        for (size_t k = 0; k < s.size() && (int)(e.unicode ? 2 * k + 1 : k) < n; ++k) {
            if (e.unicode) out[2 * k] = (uint8_t)s[k]; else out[k] = (uint8_t)s[k];
        }
        return true;
    }
    case kiln::CtType::Bytes: {
        std::istringstream is(s);
        std::string h;
        for (int k = 0; k < n && (is >> h); ++k) out[k] = (uint8_t)strtoul(h.c_str(), nullptr, 16);
        return true;
    }
    default: return false;
    }
}

std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) { char t[8]; snprintf(t, sizeof t, "\\u%04x", c); o += t; }
        else o += (char)c;
    }
    return o + "\"";
}

}  // namespace

bool cheat_table_load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { log("cheat table %s: can't read it", path.c_str()); return false; }
    std::string x((std::istreambuf_iterator<char>(f)), {});
    std::lock_guard<std::mutex> l(g_mu);
    std::string err;
    if (!kiln::cheat_table_read(x, g_table, err)) { log("cheat table %s: %s", path.c_str(), err.c_str()); return false; }
    g_loaded = true;
    g_held.clear();
    size_t values = 0, scripts = 0;
    for (auto& e : g_table.entries) { if (e.type == kiln::CtType::Script) ++scripts; else if (size_of(e)) ++values; }
    log("cheat table: %zu values, %zu scripts%s", values, scripts, g_table.has_lua ? " (its Lua script isn't run)" : "");
    return true;
}

// every entry, for the in-game menu: [{"i","depth","name","type","value","held","note","dropdown":[[v,label]..]}]
std::string cheat_table_json() {
    std::lock_guard<std::mutex> l(g_mu);
    std::string o = "[";
    for (size_t k = 0; k < g_table.entries.size(); ++k) {
        const kiln::CtEntry& e = g_table.entries[k];
        std::string value, note;
        int n = size_of(e);
        if (e.type == kiln::CtType::Script) note = "script: applied when the game is built";
        else if (e.type == kiln::CtType::Group) note = "";
        else if (!n) note = "a type PocketKiln can't show (" + e.type_name + ")";
        else {
            uint32_t a = 0;
            std::string why;
            if (address_of((int)k, a, why) && readable(a, (uint32_t)n)) {
                std::vector<uint8_t> b(n);
                memcpy(b.data(), KMEM + a, n);
                value = format(e, b.data());
            } else { value = "??"; note = why; }
        }
        char head[96];
        snprintf(head, sizeof head, "%s{\"i\":%zu,\"depth\":%d,\"type\":", k ? "," : "", k, e.depth);
        o += head + json_str(e.type == kiln::CtType::Group ? "group" : e.type == kiln::CtType::Script ? "script" : e.type_name);
        o += ",\"name\":" + json_str(e.description) + ",\"value\":" + json_str(value) + ",\"note\":" + json_str(note);
        o += std::string(",\"held\":") + (g_held.count((int)k) ? "true" : "false") + ",\"dropdown\":[";
        for (size_t d = 0; d < e.dropdown.size(); ++d) o += (d ? ",[" : "[") + json_str(e.dropdown[d].first) + "," + json_str(e.dropdown[d].second) + "]";
        o += "]}";
    }
    return o + "]";
}

// sets an entry's value (empty: keep it) and holds it every frame or not (hold -1: leave as it is). "" or why not.
std::string cheat_table_set(int idx, const std::string& value, int hold) {
    std::lock_guard<std::mutex> l(g_mu);
    if (idx < 0 || idx >= (int)g_table.entries.size()) return "no such entry";
    const kiln::CtEntry& e = g_table.entries[idx];
    int n = size_of(e);
    if (!n) return "this entry has no value to set";
    uint32_t a = 0;
    std::string why;
    if (!address_of(idx, a, why) || !readable(a, (uint32_t)n)) return why.empty() ? "its address isn't readable" : why;
    std::vector<uint8_t> cur(n), nb;
    memcpy(cur.data(), KMEM + a, n);
    if (!value.empty()) {
        if (!parse_value(e, value, cur.data(), nb)) return "\"" + value + "\" isn't a value for " + e.type_name;
        memcpy(KMEM + a, nb.data(), n);
    } else nb = cur;
    if (hold == 1) g_held[idx] = {nb};
    else if (hold == 0) g_held.erase(idx);
    else if (g_held.count(idx)) g_held[idx] = {nb};
    log("cheat \"%s\" = %s%s", e.description.c_str(), format(e, nb.data()).c_str(), g_held.count(idx) ? " (held)" : "");
    return "";
}

// each frame: the held values written again (their addresses worked out again: pointers change)
void cheat_table_apply() {
    // testing on a computer: KILN_CHEAT_TEST="index=value[!],..." is set at frame 60 (! holds it), and the table logged
    static int frames = 0;
    if (g_loaded && ++frames == 60)
        if (const char* t = getenv("KILN_CHEAT_TEST")) {
            std::stringstream ss(t);
            std::string item;
            while (std::getline(ss, item, ',')) {
                size_t eq = item.find('=');
                if (eq == std::string::npos) continue;
                std::string v = item.substr(eq + 1);
                bool hold = !v.empty() && v.back() == '!';
                if (hold) v.pop_back();
                std::string r = cheat_table_set(atoi(item.c_str()), v, hold ? 1 : -1);
                if (!r.empty()) log("cheat test %s: %s", item.c_str(), r.c_str());
            }
            log("cheat table now: %s", cheat_table_json().c_str());
        }
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_loaded || g_held.empty()) return;
    for (auto& [idx, h] : g_held) {
        uint32_t a = 0;
        std::string why;
        if (address_of(idx, a, why) && readable(a, (uint32_t)h.bytes.size())) memcpy(KMEM + a, h.bytes.data(), h.bytes.size());
    }
}

} // namespace krt
