// PocketKiln - reading Cheat Engine tables (.CT, XML): a small XML reader and the table's entries.
// SPDX-License-Identifier: MIT
#include "kiln/cheattable.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <memory>

namespace kiln {

namespace {

struct Node {
    std::string name, text;
    std::map<std::string, std::string> attrs;
    std::vector<std::unique_ptr<Node>> kids;
    const Node* child(const char* n) const { for (auto& k : kids) if (k->name == n) return k.get(); return nullptr; }
    std::string get(const char* n) const { const Node* c = child(n); return c ? c->text : ""; }
};

std::string unescape(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { o += s[i]; continue; }
        size_t e = s.find(';', i);
        if (e == std::string::npos || e - i > 10) { o += s[i]; continue; }
        std::string ent = s.substr(i + 1, e - i - 1);
        if (ent == "lt") o += '<';
        else if (ent == "gt") o += '>';
        else if (ent == "amp") o += '&';
        else if (ent == "quot") o += '"';
        else if (ent == "apos") o += '\'';
        else if (!ent.empty() && ent[0] == '#') {
            unsigned long cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X') ? strtoul(ent.c_str() + 2, nullptr, 16) : strtoul(ent.c_str() + 1, nullptr, 10);
            if (cp < 0x80) o += (char)cp;
            else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 0x3F)); }
            else { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
        } else { o += s.substr(i, e - i + 1); }
        i = e;
    }
    return o;
}

// a tolerant XML reader: elements, attributes, text, CDATA; comments and declarations skipped
bool parse(const std::string& x, Node& root, std::string& err) {
    std::vector<Node*> stack{&root};
    size_t i = 0;
    while (i < x.size()) {
        if (x[i] != '<') {
            size_t e = x.find('<', i);
            if (e == std::string::npos) e = x.size();
            stack.back()->text += unescape(x.substr(i, e - i));
            i = e;
            continue;
        }
        if (x.compare(i, 4, "<!--") == 0) { size_t e = x.find("-->", i); i = e == std::string::npos ? x.size() : e + 3; continue; }
        if (x.compare(i, 9, "<![CDATA[") == 0) {
            size_t e = x.find("]]>", i);
            if (e == std::string::npos) { err = "an unfinished CDATA section"; return false; }
            stack.back()->text += x.substr(i + 9, e - i - 9);
            i = e + 3;
            continue;
        }
        if (x.compare(i, 2, "<?") == 0 || x.compare(i, 2, "<!") == 0) { size_t e = x.find('>', i); i = e == std::string::npos ? x.size() : e + 1; continue; }
        size_t e = i + 1;
        char q = 0;
        while (e < x.size() && (q || x[e] != '>')) { if (q && x[e] == q) q = 0; else if (!q && (x[e] == '"' || x[e] == '\'')) q = x[e]; ++e; }
        if (e >= x.size()) { err = "an unfinished tag"; return false; }
        std::string tag = x.substr(i + 1, e - i - 1);
        i = e + 1;
        if (!tag.empty() && tag[0] == '/') {
            if (stack.size() > 1) stack.pop_back();
            continue;
        }
        bool self = !tag.empty() && tag.back() == '/';
        if (self) tag.pop_back();
        auto n = std::make_unique<Node>();
        size_t p = 0;
        while (p < tag.size() && !isspace((unsigned char)tag[p])) ++p;
        n->name = tag.substr(0, p);
        while (p < tag.size()) {
            while (p < tag.size() && isspace((unsigned char)tag[p])) ++p;
            size_t eq = tag.find('=', p);
            if (eq == std::string::npos) break;
            std::string an = tag.substr(p, eq - p);
            while (!an.empty() && isspace((unsigned char)an.back())) an.pop_back();
            size_t v = eq + 1;
            while (v < tag.size() && isspace((unsigned char)tag[v])) ++v;
            if (v >= tag.size()) break;
            char qq = tag[v];
            size_t ve;
            std::string val;
            if (qq == '"' || qq == '\'') { ve = tag.find(qq, v + 1); if (ve == std::string::npos) ve = tag.size(); val = tag.substr(v + 1, ve - v - 1); p = ve + 1; }
            else { ve = v; while (ve < tag.size() && !isspace((unsigned char)tag[ve])) ++ve; val = tag.substr(v, ve - v); p = ve; }
            n->attrs[an] = unescape(val);
        }
        Node* raw = n.get();
        stack.back()->kids.push_back(std::move(n));
        if (!self) stack.push_back(raw);
    }
    return true;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) ++a;
    while (b > a && isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

CtType type_of(const std::string& t) {
    if (t == "Byte") return CtType::Byte;
    if (t == "2 Bytes") return CtType::Word;
    if (t == "4 Bytes") return CtType::Dword;
    if (t == "8 Bytes") return CtType::Qword;
    if (t == "Float") return CtType::Float;
    if (t == "Double") return CtType::Double;
    if (t == "String") return CtType::String;
    if (t == "Array of byte") return CtType::Bytes;
    if (t == "Binary") return CtType::Binary;
    if (t == "Auto Assembler Script") return CtType::Script;
    return CtType::Unknown;
}

void entries(const Node& list, CheatTable& t, int parent, int depth) {
    for (auto& k : list.kids) {
        if (k->name != "CheatEntry") continue;
        CtEntry e;
        e.id = atoi(k->get("ID").c_str());
        e.parent = parent;
        e.depth = depth;
        e.description = trim(k->get("Description"));
        if (e.description.size() >= 2 && e.description.front() == '"' && e.description.back() == '"')
            e.description = e.description.substr(1, e.description.size() - 2);
        e.type_name = trim(k->get("VariableType"));
        e.type = type_of(e.type_name);
        e.address = trim(k->get("Address"));
        if (const Node* o = k->child("Offsets"))
            for (auto& off : o->kids) if (off->name == "Offset") e.offsets.push_back(trim(off->text));
        e.hex = trim(k->get("ShowAsHex")) == "1";
        e.is_signed = trim(k->get("ShowAsSigned")) == "1";
        e.unicode = trim(k->get("Unicode")) == "1";
        e.length = atoi(k->get(e.type == CtType::Bytes ? "ByteLength" : "Length").c_str());
        e.bit_start = atoi(k->get("BitStart").c_str());
        e.bit_length = std::max(1, atoi(k->get("BitLength").c_str()));
        if (const Node* d = k->child("DropDownList")) {
            std::string all = d->text;
            size_t a = 0;
            while (a < all.size()) {
                size_t b = all.find('\n', a);
                if (b == std::string::npos) b = all.size();
                std::string line = trim(all.substr(a, b - a));
                size_t c = line.find(':');
                if (c != std::string::npos) e.dropdown.push_back({trim(line.substr(0, c)), trim(line.substr(c + 1))});
                a = b + 1;
            }
        }
        if (const Node* s = k->child("AssemblerScript")) { e.script = s->text; e.type = CtType::Script; }
        if (const Node* l = k->child("LastState")) { auto it = l->attrs.find("Value"); if (it != l->attrs.end()) e.last_value = it->second; }
        bool group = trim(k->get("GroupHeader")) == "1" || (e.type == CtType::Unknown && e.address.empty() && e.script.empty());
        if (group) e.type = CtType::Group;
        int me = (int)t.entries.size();
        t.entries.push_back(e);
        if (const Node* kids = k->child("CheatEntries")) entries(*kids, t, me, depth + 1);
    }
}

}  // namespace

bool cheat_table_read(const std::string& xml, CheatTable& out, std::string& err) {
    Node root;
    if (!parse(xml, root, err)) return false;
    const Node* ct = root.child("CheatTable");
    if (!ct) { err = "not a Cheat Engine table (no <CheatTable>)"; return false; }
    out = CheatTable();
    if (const Node* list = ct->child("CheatEntries")) entries(*list, out, -1, 0);
    if (const Node* syms = ct->child("UserdefinedSymbols"))
        for (auto& s : syms->kids)
            if (s->name == "SymbolEntry") out.symbols[trim(s->get("Name"))] = trim(s->get("Address"));
    out.has_lua = !trim(ct->get("LuaScript")).empty();
    return true;
}

} // namespace kiln
