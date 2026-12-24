// PocketKiln - minimal JSON reader for game configs
// SPDX-License-Identifier: MIT
#include "kiln/config.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace kiln {
namespace {

struct J {
    enum T { NUL, BOOL, NUM, STR, ARR, OBJ } t = NUL;
    double n = 0;
    bool b = false;
    std::string s;
    std::vector<J> a;
    std::vector<std::pair<std::string, J>> o;
    const J* get(const std::string& k) const {
        for (auto& [key, v] : o) if (key == k) return &v;
        return nullptr;
    }
};

struct P {
    const std::string& t;
    size_t i = 0;
    std::string err;
    explicit P(const std::string& s) : t(s) {}
    void ws() { while (i < t.size() && isspace((unsigned char)t[i])) ++i; }
    bool str(std::string& out) {
        if (t[i] != '"') return false;
        ++i;
        while (i < t.size() && t[i] != '"') {
            if (t[i] == '\\' && i + 1 < t.size()) { ++i; out += t[i] == 'n' ? '\n' : t[i]; }
            else out += t[i];
            ++i;
        }
        ++i;
        return true;
    }
    bool val(J& v) {
        ws();
        if (i >= t.size()) { err = "unexpected end"; return false; }
        char ch = t[i];
        if (ch == '{') {
            v.t = J::OBJ; ++i; ws();
            if (t[i] == '}') { ++i; return true; }
            while (true) {
                ws();
                std::string k;
                if (!str(k)) { err = "expected key"; return false; }
                ws();
                if (t[i++] != ':') { err = "expected ':'"; return false; }
                J x;
                if (!val(x)) return false;
                v.o.emplace_back(k, std::move(x));
                ws();
                if (t[i] == ',') { ++i; continue; }
                if (t[i] == '}') { ++i; return true; }
                err = "expected ',' or '}'";
                return false;
            }
        }
        if (ch == '[') {
            v.t = J::ARR; ++i; ws();
            if (t[i] == ']') { ++i; return true; }
            while (true) {
                J x;
                if (!val(x)) return false;
                v.a.push_back(std::move(x));
                ws();
                if (t[i] == ',') { ++i; continue; }
                if (t[i] == ']') { ++i; return true; }
                err = "expected ',' or ']'";
                return false;
            }
        }
        if (ch == '"') { v.t = J::STR; return str(v.s); }
        if (t.compare(i, 4, "true") == 0) { v.t = J::BOOL; v.b = true; i += 4; return true; }
        if (t.compare(i, 5, "false") == 0) { v.t = J::BOOL; i += 5; return true; }
        if (t.compare(i, 4, "null") == 0) { i += 4; return true; }
        char* end;
        v.n = strtod(t.c_str() + i, &end);
        if (end == t.c_str() + i) { err = "bad value"; return false; }
        v.t = J::NUM;
        i = end - t.c_str();
        return true;
    }
};

uint32_t num(const J& v) {
    if (v.t == J::STR) return (uint32_t)strtoul(v.s.c_str(), nullptr, 0);
    return (uint32_t)v.n;
}

} // namespace

bool parse_game_config(const std::string& text, GameConfig& out, std::string& err) {
    P p(text);
    J root;
    if (!p.val(root) || root.t != J::OBJ) { err = p.err.empty() ? "not an object" : p.err; return false; }
    auto s = [&](const char* k) { const J* v = root.get(k); return v && v->t == J::STR ? v->s : std::string(); };
    out.id = s("id"); out.title = s("title"); out.platform = s("platform"); out.exe = s("exe"); out.sha1 = s("sha1");
    if (const J* e = root.get("extra_entries")) for (auto& x : e->a) out.extra_entries.push_back(num(x));
    if (const J* m = root.get("modules")) for (auto& x : m->a) if (x.t == J::STR) out.modules.push_back(x.s);
    if (const J* m = root.get("module_aliases"))
        for (auto& [k, v] : m->o) if (v.t == J::STR) {
            std::string a = k, b = v.s;
            for (auto& ch : a) ch = (char)tolower((unsigned char)ch);
            for (auto& ch : b) ch = (char)tolower((unsigned char)ch);
            out.module_aliases[a] = b;
        }
    if (const J* o = root.get("online_play"))
        if (const J* l = o->get("original_files")) for (auto& x : l->a) if (x.t == J::STR) out.online_original_files.push_back(x.s);
    if (const J* o = root.get("online")) out.online = o->t == J::BOOL && o->b;
    if (const J* o = root.get("ws2_sockets")) out.ws2_sockets = o->t == J::BOOL && o->b;
    if (const J* o = root.get("user_folders_outside_game")) out.user_folders_outside_game = o->t == J::BOOL && o->b;
    if (const J* o = root.get("show_sends_size")) out.show_sends_size = o->t == J::BOOL && o->b;
    if (const J* o = root.get("no_dinput_pad")) out.no_dinput_pad = o->t == J::BOOL && o->b;
    if (const J* g = root.get("gui")) {
        out.gui = true;
        if (const J* sz = g->get("screen")) if (sz->a.size() == 2) { out.gui_w = (int)num(sz->a[0]); out.gui_h = (int)num(sz->a[1]); }
        if (const J* dd = g->get("ddraw")) out.ddraw = dd->b;
        if (const J* tm = g->get("tap_menus"))
            for (auto& m : tm->a) {
                GameConfig::TapMenu t;
                if (const J* it = m.get("items"))
                    for (auto& r : it->a) if (r.a.size() == 4) t.items.push_back({(int)num(r.a[0]), (int)num(r.a[1]), (int)num(r.a[2]), (int)num(r.a[3])});
                if (const J* it = m.get("marks"))
                    for (auto& r : it->a) if (r.a.size() == 4) t.marks.push_back({(int)num(r.a[0]), (int)num(r.a[1]), (int)num(r.a[2]), (int)num(r.a[3])});
                if (const J* h = m.get("highlight")) if (h->a.size() == 3) t.rgb = (uint32_t)num(h->a[0]) << 16 | (uint32_t)num(h->a[1]) << 8 | (uint32_t)num(h->a[2]);
                if (const J* v = m.get("tolerance")) t.tol = (int)num(*v);
                if (const J* v = m.get("min")) t.min = (int)num(*v);
                if (const J* v = m.get("prev")) t.prev = (int)num(*v);
                if (const J* v = m.get("next")) t.next = (int)num(*v);
                if (const J* v = m.get("ok")) t.ok = (int)num(*v);
                if (const J* o = m.get("oks")) for (auto& k : o->a) t.oks.push_back((int)num(k));
                if (const J* o = m.get("again")) t.again = o->t == J::BOOL && o->b;
                if (const J* o = m.get("others")) if (o->a.size() == 5) {   // [r, g, b, tolerance, pixels]
                    t.others_rgb = (uint32_t)num(o->a[0]) << 16 | (uint32_t)num(o->a[1]) << 8 | (uint32_t)num(o->a[2]);
                    t.others_tol = (int)num(o->a[3]);
                    t.others_min = (int)num(o->a[4]);
                }
                if (t.marks.size() != t.items.size()) t.marks = t.items;
                if (!t.items.empty()) out.tap_menus.push_back(t);
            }
        if (const J* ts = g->get("tap_skip")) {
            if (const J* k = ts->get("key")) out.tap_skip_key = (int)num(*k);
            if (const J* u = ts->get("unless"))
                for (auto& p : u->a) if (p.a.size() == 6)
                    out.tap_skip_unless.push_back({(int)num(p.a[0]), (int)num(p.a[1]), (int)num(p.a[2]), (int)num(p.a[3]), (int)num(p.a[4]), (int)num(p.a[5])});
        }
    }
    if (const J* o = root.get("steam_running")) out.steam_running = o->t == J::BOOL && o->b;
    if (const J* o = root.get("runtime_code")) out.runtime_code = o->t == J::BOOL && o->b;
    if (const J* o = root.get("stop_threads")) out.stop_threads = o->t == J::BOOL && o->b;
    if (const J* o = root.get("dll_thread_calls")) out.dll_thread_calls = o->t == J::BOOL && o->b;
    if (const J* o = root.get("create_sends_no_size")) out.create_sends_no_size = o->t == J::BOOL && o->b;
    if (const J* o = root.get("steam_app")) if (o->t == J::NUM) out.steam_app = (uint32_t)o->n;
    if (const J* o = root.get("cpu_count")) if (o->t == J::NUM && o->n >= 1 && o->n <= 32) out.cpu_count = (uint32_t)o->n;
    // "first_open_set": [ { "ext": ".plr", "if": { "key": "value" }, "set": { "key": "value" } } ]
    if (const J* l = root.get("first_open_set"))
        for (auto& x : l->a) {
            GameConfig::FirstOpenSet e;
            if (const J* v = x.get("ext"); v && v->t == J::STR) e.ext = v->s;
            for (auto& ch : e.ext) ch = (char)tolower((unsigned char)ch);
            if (const J* w = x.get("if")) for (auto& [k, v] : w->o) if (v.t == J::STR) e.when.emplace_back(k, v.s);
            if (const J* w = x.get("set")) for (auto& [k, v] : w->o) if (v.t == J::STR) e.set.emplace_back(k, v.s);
            if (const J* v = x.get("repeat"); v && v->t == J::BOOL) e.repeat = v->b;
            if (!e.ext.empty() && !e.set.empty()) out.first_open_set.push_back(e);
        }
    if (const J* r = root.get("registry")) for (auto& [k, v] : r->o) if (v.t == J::STR) out.registry[k] = v.s;
    // "host_aliases": { "name": "address or other name" } ("": the name isn't found, for a server that's gone)
    if (const J* h = root.get("host_aliases")) for (auto& [k, v] : h->o) if (v.t == J::STR) {
        std::string l = k;
        for (auto& ch : l) ch = (char)tolower((unsigned char)ch);
        out.host_aliases[l] = v.s;
    }
    // "ini_set": [ { "file": "...", "section": "...", "key": "...", "value": "...", "from": "<default file>" } ]
    if (const J* l = root.get("ini_set"))
        for (auto& x : l->a) {
            GameConfig::IniSet e;
            auto g = [&](const char* k) { const J* v = x.get(k); return v && v->t == J::STR ? v->s : std::string(); };
            e.file = g("file"); e.section = g("section"); e.key = g("key"); e.value = g("value"); e.from = g("from");
            if (const J* v = x.get("create")) e.create = v->t == J::BOOL && v->b;
            if (!e.file.empty() && !e.section.empty() && !e.key.empty()) out.ini_set.push_back(e);
        }
    // "ini_replace": [ { "file": "...", "from": "...", "to": "..." } ]
    if (const J* r = root.get("ini_replace"))
        for (auto& x : r->a) {
            GameConfig::IniReplace e;
            auto g = [&](const char* k) { const J* v = x.get(k); return v && v->t == J::STR ? v->s : std::string(); };
            e.file = g("file"); e.from = g("from"); e.to = g("to");
            if (!e.file.empty() && !e.from.empty()) out.ini_replace.push_back(e);
        }
    if (const J* w = root.get("work_dir")) if (w->t == J::STR) out.work_dir = w->s;
    if (const J* m = root.get("menus_by_recentring")) out.menus_by_recentring = m->t == J::BOOL && m->b;
    if (const J* m = root.get("render_thread")) out.render_thread = m->t == J::BOOL && m->b;
    if (const J* m = root.get("skip_files")) for (auto& x : m->a) if (x.t == J::STR) out.skip_files.push_back(x.s);
    // "fill_screen": { "height": 768, "ini": [ { "file": "...", "section": "...", "key": "...", "value": "{w}", "from": "<default file>" } ] }
    if (const J* f = root.get("fill_screen")) {
        if (const J* h = f->get("height")) out.fill_height = num(*h);
        if (const J* m = f->get("max_width")) out.fill_max_width = num(*m);
        if (const J* l = f->get("ini"))
            for (auto& x : l->a) {
                GameConfig::IniSet e;
                auto g = [&](const char* k) { const J* v = x.get(k); return v && v->t == J::STR ? v->s : std::string(); };
                e.file = g("file"); e.section = g("section"); e.key = g("key"); e.value = g("value"); e.from = g("from");
                if (const J* c = x.get("create")) e.create = c->t == J::BOOL && c->b;
                if (!e.file.empty() && !e.section.empty() && !e.key.empty()) out.fill_ini.push_back(e);
            }
    }
    if (const J* h = root.get("hle")) for (auto& [k, v] : h->o) out.hle[(uint32_t)strtoul(k.c_str(), nullptr, 0)] = v.s;
    if (const J* t = root.get("tasks")) for (auto& [k, v] : t->o) out.tasks[k] = num(v);
    // "touch": { "mode_addr": "0x...", "play_modes": [4, 5] }
    if (const J* t = root.get("touch")) {
        if (const J* a = t->get("mode_addr")) out.mode_addr = num(*a);
        if (const J* z = t->get("mode_size")) out.mode_size = num(*z);
        if (const J* m = t->get("play_modes")) for (auto& x : m->a) out.play_modes.push_back(num(x));
        if (const J* h = t->get("highlight_colors")) for (auto& x : h->a) out.highlight_cols.push_back(num(x));
        if (const J* p = t->get("pause_addr")) out.pause_addr = num(*p);
    }
    // "lock_alias": [["0x...", "0x..."], ...]: the first critical section is taken as the second
    if (const J* la = root.get("lock_alias"))
        for (auto& p : la->a) if (p.a.size() == 2) out.lock_alias.push_back({num(p.a[0]), num(p.a[1])});
    // "achievements": { "table": "0x...", "stride": 652, "list": [ { "name": "...", "desc": "..." }, ... ] }
    if (const J* a = root.get("achievements")) {
        if (const J* t = a->get("table")) out.ach_array = num(*t);
        if (const J* s2 = a->get("stride")) out.ach_stride = num(*s2);
        if (const J* l = a->get("list")) out.ach_count = (uint32_t)l->a.size();
    }
    // "cheats": { "id": { "name": "...", "writes": "addr:size:value,addr:size:value" } }
    if (const J* ch = root.get("cheats"))
        for (auto& [id, v] : ch->o) {
            GameConfig::Cheat c;
            if (const J* n = v.get("name")) c.name = n->s;
            if (const J* w = v.get("writes")) {
                std::string all = w->s;
                size_t i = 0;
                while (i < all.size()) {
                    size_t j = all.find(',', i);
                    if (j == std::string::npos) j = all.size();
                    std::string e = all.substr(i, j - i);
                    GameConfig::CheatWrite cw{};
                    char* q = nullptr;
                    cw.addr = (uint32_t)strtoul(e.c_str(), &q, 0);
                    if (q && *q == ':') cw.size = (uint32_t)strtoul(q + 1, &q, 0);
                    if (q && *q == ':') cw.value = (uint32_t)strtoul(q + 1, &q, 0);
                    if (cw.size == 1 || cw.size == 2 || cw.size == 4) c.writes.push_back(cw);
                    i = j + 1;
                }
            }
            out.cheats[id] = c;
        }
    return true;
}

bool load_game_config(const std::string& path, GameConfig& out, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { err = "cannot open " + path; return false; }
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    std::fclose(f);
    return parse_game_config(text, out, err);
}

} // namespace kiln
