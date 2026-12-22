// PocketKiln runtime - what a Delphi (VCL) program asks Windows for on top of what C and C++ games do. First needed
// by GameMaker 8.1's runner (Power Star Frenzy: Star Archives), which is a Delphi program whose window is a VCL form:
//  - wide-string helpers (lstrcpynW, CharNextW, the CharUpper/Lower buffers, GetStringTypeEx), LoadStringW for
//    Delphi's resourcestrings, and OLE strings and variants (SysAllocStringLen..., VariantClear...), which the
//    Delphi run-time library uses for WideString and Variant
//  - rectangles (PtInRect, InflateRect)
//  - stand-ins for the parts of the VCL the runner links but a game doesn't need on a phone: printing, metafiles,
//    image lists, scroll bars, menus, the clipboard, the registry's management calls
// SPDX-License-Identifier: MIT
#include "rt_host.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <string>
#include <utility>
#include <vector>

namespace krt {

uint32_t resource_find(uint32_t module, uint32_t name, uint32_t type);   // rt_kernel32.cpp: HRSRC (0 if missing)
uint32_t resource_data(uint32_t module, uint32_t hrsrc, uint32_t* size);

#define A(n) arg(c, n)

namespace {

// ------------------------------------------------------------------ strings
char16_t up16(char16_t ch) {
    if (ch >= u'a' && ch <= u'z') return ch - 32;
    if ((ch >= 0xE0 && ch <= 0xFE && ch != 0xF7) || (ch >= 0x430 && ch <= 0x44F)) return ch - 32;
    if (ch >= 0x450 && ch <= 0x45F) return ch - 80;
    return ch;
}
char16_t low16(char16_t ch) {
    if (ch >= u'A' && ch <= u'Z') return ch + 32;
    if ((ch >= 0xC0 && ch <= 0xDE && ch != 0xD7) || (ch >= 0x410 && ch <= 0x42F)) return ch + 32;
    if (ch >= 0x400 && ch <= 0x40F) return ch + 80;
    return ch;
}
bool alpha16(char16_t ch) {
    return (ch >= u'a' && ch <= u'z') || (ch >= u'A' && ch <= u'Z') || (ch >= 0xC0 && ch != 0xD7 && ch != 0xF7 && ch < 0x2000) ||
           ch == 0xAA || ch == 0xB5 || ch == 0xBA || (ch >= 0x3040 && ch < 0xD800) || (ch >= 0xF900 && ch < 0xFB00);
}
bool digit16(char16_t ch) { return ch >= u'0' && ch <= u'9'; }

// (dst, src, max): at most max-1 characters and always a terminator
void lstrcpynW(KCpu* c) {
    uint32_t dst = A(0), src = A(1), max = A(2);
    if (!dst || !src || !max) { ret(c, 3, 0); return; }
    uint32_t i = 0;
    for (; i + 1 < max; ++i) {
        uint16_t ch = rd16(src + 2 * i);
        if (!ch) break;
        wr16(dst + 2 * i, ch);
    }
    wr16(dst + 2 * i, 0);
    ret(c, 3, dst);
}
void lstrcatW(KCpu* c) {
    if (!A(0) || !A(1)) { ret(c, 2, 0); return; }
    uint32_t end = A(0);
    while (rd16(end)) end += 2;
    gputws(end, gwstr(A(1), 1u << 20));
    ret(c, 2, A(0));
}
void CharNextW(KCpu* c) { ret(c, 1, A(0) && rd16(A(0)) ? A(0) + 2 : A(0)); }
void CharUpperBuffW(KCpu* c) {
    for (uint32_t i = 0; i < A(1); ++i) wr16(A(0) + 2 * i, up16(rd16(A(0) + 2 * i)));
    ret(c, 2, A(1));
}
void CharLowerBuffW(KCpu* c) {
    for (uint32_t i = 0; i < A(1); ++i) wr16(A(0) + 2 * i, low16(rd16(A(0) + 2 * i)));
    ret(c, 2, A(1));
}
void CharUpperBuffA(KCpu* c) {
    for (uint32_t i = 0; i < A(1); ++i) {
        uint8_t ch = rd8(A(0) + i);
        if ((ch >= 'a' && ch <= 'z') || (ch >= 0xE0 && ch != 0xF7 && ch != 0xFF)) wr8(A(0) + i, ch - 32);
    }
    ret(c, 2, A(1));
}
// a string, or one character in the low word when the high word is zero
void CharLowerW(KCpu* c) {
    uint32_t p = A(0);
    if (!(p >> 16)) { ret(c, 1, low16((char16_t)p)); return; }
    for (uint32_t q = p; rd16(q); q += 2) wr16(q, low16(rd16(q)));
    ret(c, 1, p);
}
void IsCharAlphaW(KCpu* c) { ret(c, 1, alpha16((char16_t)A(0))); }
void IsCharAlphaNumericW(KCpu* c) { ret(c, 1, alpha16((char16_t)A(0)) || digit16((char16_t)A(0))); }

// CT_CTYPE1 bits for a character
uint16_t ctype1(char16_t ch) {
    enum { UPPER = 1, LOWER = 2, DIGIT = 4, SPACE = 8, PUNCT = 16, CNTRL = 32, BLANK = 64, XDIGIT = 128, ALPHA = 256, DEFINED = 512 };
    uint16_t t = DEFINED;
    if (ch < 32 || ch == 127) t |= CNTRL;
    if (ch == ' ' || (ch >= 9 && ch <= 13) || ch == 0xA0) t |= SPACE;
    if (ch == ' ' || ch == 9) t |= BLANK;
    if (digit16(ch)) t |= DIGIT | XDIGIT;
    if ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')) t |= XDIGIT;
    if (alpha16(ch)) {
        t |= ALPHA;
        if (up16(ch) != ch) t |= LOWER;
        else if (low16(ch) != ch) t |= UPPER;
    } else if (ch > 32 && ch < 127 && !digit16(ch)) t |= PUNCT;
    return t;
}
// (locale, info type, string, count, out words): only CT_CTYPE1 is filled with more than zeros
void GetStringTypeExW(KCpu* c) {
    int n = (int)A(3);
    if (n < 0) n = (int)gwstr(A(2), 1u << 20).size() + 1;
    for (int i = 0; i < n; ++i) wr16(A(4) + 2 * i, A(1) == 1 ? ctype1(rd16(A(2) + 2 * i)) : 0);
    ret(c, 5, 1);
}
void GetStringTypeExA(KCpu* c) {
    int n = (int)A(3);
    if (n < 0) n = (int)gstr(A(2), 1u << 20).size() + 1;
    for (int i = 0; i < n; ++i) wr16(A(4) + 2 * i, A(1) == 1 ? ctype1(rd8(A(2) + i)) : 0);
    ret(c, 5, 1);
}

// (instance, id, buffer, max): a string from the program's string tables. With max 0 the buffer receives a pointer
// to the string in the resource itself, and the length is returned.
void LoadStringW(KCpu* c) {
    uint32_t inst = A(0), id = A(1), buf = A(2), max = A(3);
    uint32_t size = 0;
    uint32_t r = resource_find(inst, (id >> 4) + 1, 6);
    uint32_t p = r ? resource_data(inst, r, &size) : 0;
    uint32_t at = 0, len = 0;
    if (p) {
        uint32_t o = p;
        for (uint32_t i = 0; i < 16 && o + 2 <= p + size; ++i) {
            uint16_t l = rd16(o);
            o += 2;
            if (i == (id & 15)) { at = o; len = l; break; }
            o += 2u * l;
        }
    }
    if (!buf) { ret(c, 4, 0); return; }
    if (!max) { wr32(buf, at); ret(c, 4, len); return; }
    if (len > max - 1) len = max - 1;
    for (uint32_t i = 0; i < len; ++i) wr16(buf + 2 * i, rd16(at + 2 * i));
    wr16(buf + 2 * len, 0);
    ret(c, 4, len);
}

void GetWindowTextW(KCpu* c) {
    if (A(1) && A(2)) wr16(A(1), 0);
    ret(c, 3, 0);
}
void GetKeyboardLayoutNameW(KCpu* c) {
    if (A(0)) gputws(A(0), u"00000409");
    ret(c, 1, 1);
}
void GetLastActivePopup(KCpu* c) { ret(c, 1, A(0)); }
void GlobalHandle(KCpu* c) { ret(c, 1, A(0)); }

// The user interface languages (Windows Vista and later), which the Delphi run-time library asks for, without checking
// that the functions exist, to choose a translated resource library: US English only
void GetThreadUILanguage(KCpu* c) { ret(c, 0, 0x409); }
// (flags, count*, buffer, size*): a list of names, each with its terminator, and one more at the end
void GetThreadPreferredUILanguages(KCpu* c) {
    static const char16_t list[] = u"en-US\0";   // 7 characters with both terminators
    uint32_t have = A(3) ? rd32(A(3)) : 0;
    if (A(1)) wr32(A(1), 1);
    if (A(3)) wr32(A(3), 7);
    if (A(2)) {
        if (have < 7) { set_last_error(122 /* ERROR_INSUFFICIENT_BUFFER */); ret(c, 4, 0); return; }
        memcpy(KMEM + A(2), list, 14);
    }
    ret(c, 4, 1);
}

// (file, security, protection, size high, size low, name): the name isn't used, there is one process
void CreateFileMappingW(KCpu* c) {
    static uint32_t fn = resolve_import("kernel32.dll", "CreateFileMappingA");
    uint32_t a0 = A(0), a1 = A(1), a2 = A(2), a3 = A(3), a4 = A(4);
    uint32_t h = call_guest(c, fn, {a0, a1, a2, a3, a4, 0});
    set_last_error(0);
    ret(c, 6, h);
}
// (count, handles, wait for all, milliseconds, alertable)
void WaitForMultipleObjectsEx(KCpu* c) {
    static uint32_t fn = resolve_import("kernel32.dll", "WaitForMultipleObjects");
    uint32_t a0 = A(0), a1 = A(1), a2 = A(2), a3 = A(3);
    ret(c, 5, call_guest(c, fn, {a0, a1, a2, a3}));
}

// (address, MEMORY_BASIC_INFORMATION*, size): inside the program or one of its libraries the allocation base is the
// module's address, which is how the Delphi run-time library finds the module a class belongs to (its resources)
uint32_t g_virtual_query = 0;
void VirtualQuery(KCpu* c) {
    uint32_t a0 = A(0), a1 = A(1), a2 = A(2);
    uint32_t r = call_guest(c, g_virtual_query, {a0, a1, a2});
    if (r)
        for (const GameModuleInfo& m : game_modules())
            if (a0 >= m.base && a0 < m.base + m.size) { wr32(a1 + 4, m.base); wr32(a1 + 24, 0x1000000 /* MEM_IMAGE */); }
    ret(c, 3, r);
}

// ------------------------------------------------------------------ rectangles
// (rect, x, y): the point is passed by value
void PtInRect(KCpu* c) {
    int32_t l = (int32_t)rd32(A(0)), t = (int32_t)rd32(A(0) + 4), r = (int32_t)rd32(A(0) + 8), b = (int32_t)rd32(A(0) + 12);
    int32_t x = (int32_t)A(1), y = (int32_t)A(2);
    ret(c, 3, x >= l && x < r && y >= t && y < b);
}
void InflateRect(KCpu* c) {
    uint32_t p = A(0);
    int32_t dx = (int32_t)A(1), dy = (int32_t)A(2);
    wr32(p, rd32(p) - dx); wr32(p + 4, rd32(p + 4) - dy);
    wr32(p + 8, rd32(p + 8) + dx); wr32(p + 12, rd32(p + 12) + dy);
    ret(c, 3, 1);
}

// ------------------------------------------------------------------ GDI answers that fill something in
void zero_point(KCpu* c) {   // (hdc, POINT*)
    if (A(1)) { wr32(A(1), 0); wr32(A(1) + 4, 0); }
    ret(c, 2, 1);
}
void GetRgnBox(KCpu* c) {
    if (A(1)) for (int i = 0; i < 4; ++i) wr32(A(1) + 4 * i, 0);
    ret(c, 2, 1);   // NULLREGION
}
// A plain 8x16 fixed cell: nothing drawn through GDI reaches the screen here, but the VCL measures its fonts
void GetTextMetricsW(KCpu* c) {
    uint32_t p = A(1);
    if (!p) { ret(c, 2, 0); return; }
    memset(KMEM + p, 0, 60);
    wr32(p, 16);        // tmHeight
    wr32(p + 4, 13);    // tmAscent
    wr32(p + 8, 3);     // tmDescent
    wr32(p + 20, 7);    // tmAveCharWidth
    wr32(p + 24, 14);   // tmMaxCharWidth
    wr32(p + 28, 400);  // tmWeight
    wr32(p + 36, 96);   // tmDigitizedAspectX
    wr32(p + 40, 96);   // tmDigitizedAspectY
    wr16(p + 44, 32);   // tmFirstChar
    wr16(p + 46, 0xFFFD);   // tmLastChar
    wr16(p + 48, '?');  // tmDefaultChar
    wr16(p + 50, 32);   // tmBreakChar
    wr8(p + 55, 0x27);  // tmPitchAndFamily: variable pitch, TrueType, vector, swiss
    ret(c, 2, 1);
}
void GetTextExtentPointW(KCpu* c) {   // (hdc, string, count, SIZE*)
    if (A(3)) { wr32(A(3), 7 * A(2)); wr32(A(3) + 4, 16); }
    ret(c, 4, 1);
}

// ------------------------------------------------------------------ OLE strings and variants
// A BSTR: the byte length in the four bytes before the characters, a terminator after them
uint32_t bstr_new(uint32_t src, uint32_t chars) {
    uint32_t p = galloc(4 + 2 * chars + 2, true);
    if (!p) return 0;
    wr32(p, 2 * chars);
    if (src) memcpy(KMEM + p + 4, KMEM + src, 2 * chars);
    return p + 4;
}
void SysAllocStringLen(KCpu* c) { ret(c, 2, bstr_new(A(0), A(1))); }
void SysFreeString(KCpu* c) {
    if (A(0)) gfree(A(0) - 4);
    ret(c, 1, 0);
}
// (BSTR*, source, chars): the old string may be the source
void SysReAllocStringLen(KCpu* c) {
    uint32_t old = rd32(A(0));
    uint32_t p = bstr_new(A(1), A(2));
    if (!p) { ret(c, 3, 0); return; }
    wr32(A(0), p);
    if (old) gfree(old - 4);
    ret(c, 3, 1);
}
void VariantInit(KCpu* c) {
    if (A(0)) wr16(A(0), 0);
    ret(c, 1, 0);
}
void VariantClear(KCpu* c) {
    uint32_t v = A(0);
    if (v) {
        if (rd16(v) == 8 && rd32(v + 8)) gfree(rd32(v + 8) - 4);   // VT_BSTR
        memset(KMEM + v, 0, 16);
    }
    ret(c, 1, 0);
}
// (dest, source): a string is copied; objects and arrays aren't handled (the runner doesn't pass them)
void VariantCopy(KCpu* c) {
    uint32_t d = A(0), s = A(1);
    if (d == s) { ret(c, 2, 0); return; }
    if (rd16(d) == 8 && rd32(d + 8)) gfree(rd32(d + 8) - 4);
    memcpy(KMEM + d, KMEM + s, 16);
    if (rd16(s) == 8 && rd32(s + 8)) wr32(d + 8, bstr_new(rd32(s + 8), rd32(rd32(s + 8) - 4) / 2));
    ret(c, 2, 0);
}
void IsEqualGUID(KCpu* c) { ret(c, 2, memcmp(KMEM + A(0), KMEM + A(1), 16) == 0); }

// ------------------------------------------------------------------ timers
// SetTimer's timers, which the VCL's TTimer is made of (GameMaker's runner starts and steps the game from one): a
// WM_TIMER message is posted to the timer's window each time its interval has passed, when the program looks for
// messages.
struct WinTimer { uint32_t hwnd, id, ms, proc; double due; };
std::vector<WinTimer> g_timers;
std::mutex g_timers_mu;
uint32_t g_next_timer_id = 0x7000;
void SetTimer(KCpu* c) {   // (window, id, milliseconds, procedure)
    uint32_t hwnd = A(0), id = A(1), ms = A(2) < 10 ? 10 : A(2), proc = A(3);
    std::lock_guard<std::mutex> lk(g_timers_mu);
    if (!hwnd) id = g_next_timer_id++;
    bool found = false;
    for (WinTimer& t : g_timers)
        if (t.hwnd == hwnd && t.id == id) { t.ms = ms; t.proc = proc; t.due = now_seconds() + ms / 1000.0; found = true; }
    if (!found) g_timers.push_back({hwnd, id, ms, proc, now_seconds() + ms / 1000.0});
    ret(c, 4, id ? id : 1);
}
void KillTimer(KCpu* c) {   // (window, id)
    std::lock_guard<std::mutex> lk(g_timers_mu);
    bool found = false;
    for (size_t k = 0; k < g_timers.size(); ++k)
        if (g_timers[k].hwnd == A(0) && g_timers[k].id == A(1)) { g_timers.erase(g_timers.begin() + (long)k); found = true; break; }
    ret(c, 2, found);
}
void post_due_timers() {
    std::vector<WinTimer> due;
    {
        std::lock_guard<std::mutex> lk(g_timers_mu);
        double now = now_seconds();
        for (WinTimer& t : g_timers)
            if (now >= t.due) { due.push_back(t); t.due = now + t.ms / 1000.0; }
    }
    for (const WinTimer& t : due) post_window_message(t.hwnd, 0x0113 /* WM_TIMER */, t.id, t.proc);
}
uint32_t g_peek_w = 0, g_peek_a = 0, g_get_w = 0, g_get_a = 0;
void peek(KCpu* c, uint32_t fn) {   // (MSG*, window, first, last, remove)
    post_due_timers();
    uint32_t a0 = A(0), a1 = A(1), a2 = A(2), a3 = A(3), a4 = A(4);
    ret(c, 5, call_guest(c, fn, {a0, a1, a2, a3, a4}));
}
void PeekMessageW(KCpu* c) { peek(c, g_peek_w); }
void PeekMessageA(KCpu* c) { peek(c, g_peek_a); }
void get(KCpu* c, uint32_t peek_fn) {   // (MSG*, window, first, last): waits for a message, timers included
    uint32_t a0 = A(0), a1 = A(1), a2 = A(2), a3 = A(3);
    for (;;) {
        post_due_timers();
        if (call_guest(c, peek_fn, {a0, a1, a2, a3, 1 /* PM_REMOVE */})) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ret(c, 4, rd32(a0 + 4) != 0x0012 /* WM_QUIT */);
}
void GetMessageW(KCpu* c) { get(c, g_peek_w); }
void GetMessageA(KCpu* c) { get(c, g_peek_a); }
// nothing to do until a message comes: a short sleep (the next look for messages posts the timers that are due)
void WaitMessage(KCpu* c) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ret(c, 0, 1);
}

// ------------------------------------------------------------------ text the program shows
// The VCL's forms aren't drawn here, so what the program writes on them (an error message before it gives up, most
// usefully) goes to the log: each different text once.
uint32_t g_draw_text_w = 0, g_measure_w = 0;
void log_text(const char* how, uint32_t str, int count) {
    if (!str) return;
    std::string t = gwstr_utf8(str, count >= 0 ? (size_t)count : 2000);
    if (t.size() < 2) return;
    static std::vector<std::string> seen;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (seen.size() >= 200 || std::find(seen.begin(), seen.end(), t) != seen.end()) return;
    seen.push_back(t);
    log("%s: \"%s\"", how, t.c_str());
}
void DrawTextW(KCpu* c) {   // (dc, text, count, rect, format)
    uint32_t a0 = A(0), a1 = A(1), a2 = A(2), a3 = A(3), a4 = A(4);
    log_text("text on a form", a1, (int)a2);
    ret(c, 5, call_guest(c, g_draw_text_w, {a0, a1, a2, a3, a4}));
}
void SetWindowTextW(KCpu* c) {
    log_text("window text", A(1), -1);
    ret(c, 2, 1);
}

// ------------------------------------------------------------------ forms
// A form is stored in the program's resources as a tree of objects with their properties (the binary DFM format).
// One that holds an Internet Explorer control (TWebBrowser: GameMaker's runner has one on its splash form, for web
// pages as splash screens) can't be made here, where there is no Internet Explorer to create, and the VCL gives up on
// the whole form. So such controls are taken out of the forms before the program reads them.
struct Dfm {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    std::vector<std::pair<uint32_t, uint32_t>> cut;   // [from, to) offsets of the objects to leave out
    const uint8_t* base;
    bool need(size_t n) { if ((size_t)(end - p) < n) ok = false; return ok; }
    std::string str8() {
        if (!need(1) || !need(1u + p[0])) return "";
        std::string r((const char*)p + 1, p[0]);
        p += 1 + p[0];
        return r;
    }
    void skip(size_t n) { if (need(n)) p += n; }
    void len32(size_t unit) {
        if (!need(4)) return;
        uint32_t n;
        memcpy(&n, p, 4);
        p += 4;
        if (n > (1u << 28)) { ok = false; return; }
        skip((size_t)n * unit);
    }
    void props() {   // name, value pairs up to an empty name
        while (ok) {
            if (str8().empty()) return;
            value();
        }
    }
    void value() {
        if (!need(1)) return;
        uint8_t t = *p++;
        switch (t) {
        case 0: case 8: case 9: case 13: break;                     // null, false, true, nil
        case 1: while (ok && need(1) && *p != 0) value(); skip(1); break;   // a list
        case 2: skip(1); break;
        case 3: skip(2); break;
        case 4: case 15: skip(4); break;
        case 5: skip(10); break;
        case 6: case 7: str8(); break;                              // a string, an identifier
        case 10: case 12: case 20: len32(1); break;                 // binary, long string, UTF-8 string
        case 11: while (ok && !str8().empty()) {} break;            // a set
        case 14:                                                    // a collection
            while (ok && need(1) && *p != 0) {
                if (*p >= 2 && *p <= 4) value();                    // an item's order
                if (!need(1) || *p++ != 1) { ok = false; break; }
                props();
            }
            skip(1);
            break;
        case 16: case 17: case 19: case 21: skip(8); break;
        case 18: len32(2); break;                                   // a wide string
        default: ok = false; break;
        }
    }
    void object() {
        const uint8_t* start = p;
        if (!need(1)) return;
        if ((*p & 0xF0) == 0xF0) {   // flags: inherited, a position among the children, inline
            uint8_t f = *p++;
            if (f & 2) value();
        }
        std::string cls = str8();
        str8();   // its name
        props();
        while (ok && need(1) && *p != 0) object();
        skip(1);
        if (ok && cls == "TWebBrowser") cut.emplace_back((uint32_t)(start - base), (uint32_t)(p - base));
    }
};
void forms_without_web_browsers() {
    for (const GameModuleInfo& m : game_modules()) {
        uint32_t base = m.base;
        if (rd16(base) != 0x5A4D) continue;
        uint32_t pe = base + rd32(base + 0x3C);
        uint32_t rva = rd32(pe + 24 + 96 + 2 * 8);
        if (!rva) continue;
        uint32_t root = base + rva;
        uint32_t ntypes = rd16(root + 12) + rd16(root + 14);
        for (uint32_t t = 0; t < ntypes; ++t) {
            uint32_t te = root + 16 + 8 * t;
            if (rd32(te) != 10 || !(rd32(te + 4) & 0x80000000u)) continue;   // RT_RCDATA
            uint32_t names = root + (rd32(te + 4) & 0x7FFFFFFFu);
            uint32_t n = rd16(names + 12) + rd16(names + 14);
            for (uint32_t k = 0; k < n; ++k) {
                uint32_t ne = names + 16 + 8 * k;
                if (!(rd32(ne + 4) & 0x80000000u)) continue;
                uint32_t langs = root + (rd32(ne + 4) & 0x7FFFFFFFu);
                if (rd16(langs + 12) + rd16(langs + 14) == 0 || (rd32(langs + 16 + 4) & 0x80000000u)) continue;
                uint32_t de = root + rd32(langs + 16 + 4);
                uint32_t data = base + rd32(de), size = rd32(de + 4);
                if (size < 8 || memcmp(KMEM + data, "TPF0", 4) != 0) continue;
                Dfm d{KMEM + data + 4, KMEM + data + size};
                d.base = KMEM + data;
                d.object();
                if (!d.ok || d.cut.empty()) continue;
                // the innermost first in the list; cut from the last to the first so the offsets stay right
                std::sort(d.cut.begin(), d.cut.end());
                for (size_t i = d.cut.size(); i-- > 0;) {
                    auto [from, to] = d.cut[i];
                    memmove(KMEM + data + from, KMEM + data + to, size - to);
                    size -= to - from;
                }
                wr32(de + 4, size);
                log("form resource: %zu Internet Explorer control(s) left out", d.cut.size());
            }
        }
    }
}

} // namespace

void register_vcl() {
    forms_without_web_browsers();
    g_draw_text_w = resolve_import("user32.dll", "DrawTextW");
    reg_import("user32.dll", "DrawTextW", DrawTextW);
    reg_import("user32.dll", "SetWindowTextW", SetWindowTextW);
    g_peek_w = resolve_import("user32.dll", "PeekMessageW");
    g_peek_a = resolve_import("user32.dll", "PeekMessageA");
    reg_import("user32.dll", "PeekMessageW", PeekMessageW);
    reg_import("user32.dll", "PeekMessageA", PeekMessageA);
    reg_import("user32.dll", "GetMessageW", GetMessageW);
    reg_import("user32.dll", "GetMessageA", GetMessageA);
    reg_import("user32.dll", "SetTimer", SetTimer);
    reg_import("user32.dll", "KillTimer", KillTimer);
    reg_import("user32.dll", "WaitMessage", WaitMessage);

    reg_import("kernel32.dll", "lstrcpynW", lstrcpynW);
    reg_import("kernel32.dll", "lstrcatW", lstrcatW);
    reg_import("kernel32.dll", "GetStringTypeExW", GetStringTypeExW);
    reg_import("kernel32.dll", "GetStringTypeExA", GetStringTypeExA);
    g_virtual_query = resolve_import("kernel32.dll", "VirtualQuery");
    reg_import("kernel32.dll", "VirtualQuery", VirtualQuery);
    reg_import("kernel32.dll", "GlobalHandle", GlobalHandle);
    reg_import("kernel32.dll", "CreateFileMappingW", CreateFileMappingW);
    reg_import("kernel32.dll", "WaitForMultipleObjectsEx", WaitForMultipleObjectsEx);
    reg_import("kernel32.dll", "GetThreadUILanguage", GetThreadUILanguage);
    reg_import("kernel32.dll", "GetThreadPreferredUILanguages", GetThreadPreferredUILanguages);
    reg_import("kernel32.dll", "GetUserPreferredUILanguages", GetThreadPreferredUILanguages);
    reg_import("kernel32.dll", "GetSystemPreferredUILanguages", GetThreadPreferredUILanguages);
    reg_import("user32.dll", "CharNextW", CharNextW);
    reg_import("user32.dll", "CharUpperBuffW", CharUpperBuffW);
    reg_import("user32.dll", "CharLowerBuffW", CharLowerBuffW);
    reg_import("user32.dll", "CharUpperBuffA", CharUpperBuffA);
    reg_import("user32.dll", "CharLowerW", CharLowerW);
    reg_import("user32.dll", "IsCharAlphaW", IsCharAlphaW);
    reg_import("user32.dll", "IsCharAlphaNumericW", IsCharAlphaNumericW);
    reg_import("user32.dll", "LoadStringW", LoadStringW);
    reg_import("user32.dll", "GetWindowTextW", GetWindowTextW);
    reg_import("user32.dll", "GetKeyboardLayoutNameW", GetKeyboardLayoutNameW);
    reg_import("user32.dll", "GetLastActivePopup", GetLastActivePopup);
    reg_import("user32.dll", "PtInRect", PtInRect);
    reg_import("user32.dll", "InflateRect", InflateRect);
    reg_import("gdi32.dll", "GetWindowOrgEx", zero_point);
    reg_import("gdi32.dll", "GetDCOrgEx", zero_point);
    reg_import("gdi32.dll", "GetCurrentPositionEx", zero_point);
    reg_import("gdi32.dll", "GetBrushOrgEx", zero_point);
    reg_import("gdi32.dll", "GetRgnBox", GetRgnBox);
    reg_import("gdi32.dll", "GetTextMetricsW", GetTextMetricsW);
    reg_import("gdi32.dll", "GetTextExtentPointW", GetTextExtentPointW);
    reg_import("oleaut32.dll", "SysAllocStringLen", SysAllocStringLen);
    reg_import("oleaut32.dll", "SysFreeString", SysFreeString);
    reg_import("oleaut32.dll", "SysReAllocStringLen", SysReAllocStringLen);
    reg_import("oleaut32.dll", "VariantInit", VariantInit);
    reg_import("oleaut32.dll", "VariantClear", VariantClear);
    reg_import("oleaut32.dll", "VariantCopy", VariantCopy);
    reg_import("ole32.dll", "IsEqualGUID", IsEqualGUID);

    // What the VCL links for forms, printing, image lists and the rest, none of it used to show a game: each answers
    // the way Windows does when there is nothing there (no printer, no clipboard data, an empty list)
    static const struct { const char* d; const char* n; int a; uint32_t v; } stubs[] = {
        {"user32.dll", "UnhookWindowsHookEx", 1, 1}, {"user32.dll", "TranslateMDISysAccel", 2, 0},
        {"user32.dll", "ShowScrollBar", 3, 1}, {"user32.dll", "ShowOwnedPopups", 2, 1}, {"user32.dll", "SetWindowsHookExW", 4, 0x60001},
        {"user32.dll", "SetWindowPlacement", 2, 1}, {"user32.dll", "SetScrollRange", 5, 1}, {"user32.dll", "SetScrollPos", 4, 0},
        {"user32.dll", "SetScrollInfo", 4, 0}, {"user32.dll", "SetClassLongW", 3, 0}, {"user32.dll", "SetCaretPos", 2, 1},
        {"user32.dll", "ScrollWindowEx", 8, 1}, {"user32.dll", "ScrollWindow", 5, 1}, {"user32.dll", "RemoveMenu", 3, 1},
        {"user32.dll", "RegisterClipboardFormatW", 1, 0xC001}, {"user32.dll", "LoadBitmapW", 2, 0}, {"user32.dll", "IsWindowUnicode", 1, 1},
        {"user32.dll", "IsChild", 2, 0}, {"user32.dll", "InsertMenuItemW", 4, 1}, {"user32.dll", "InsertMenuW", 5, 1},
        {"user32.dll", "GetWindowPlacement", 2, 0}, {"user32.dll", "GetWindowDC", 1, 0x40001}, {"user32.dll", "GetScrollRange", 4, 0},
        {"user32.dll", "GetScrollPos", 2, 0}, {"user32.dll", "GetMessagePos", 0, 0}, {"user32.dll", "GetMenuStringW", 5, 0},
        {"user32.dll", "GetMenuItemID", 2, 0xFFFFFFFFu}, {"user32.dll", "GetKeyboardLayoutList", 2, 0}, {"user32.dll", "GetDCEx", 3, 0x40001},
        {"user32.dll", "GetClassLongW", 2, 0}, {"user32.dll", "GetClassInfoW", 3, 0}, {"user32.dll", "GetCaretPos", 1, 0},
        {"user32.dll", "EnumThreadWindows", 3, 1}, {"user32.dll", "EnumClipboardFormats", 1, 0}, {"user32.dll", "EnableScrollBar", 3, 1},
        {"user32.dll", "DrawMenuBar", 1, 1}, {"user32.dll", "DrawIconEx", 9, 1}, {"user32.dll", "DrawIcon", 4, 1},
        {"user32.dll", "DrawFrameControl", 4, 1}, {"user32.dll", "DestroyIcon", 1, 1}, {"user32.dll", "DestroyCaret", 0, 1},
        {"user32.dll", "DefFrameProcW", 5, 0}, {"user32.dll", "CreateMenu", 0, 0x70001}, {"user32.dll", "CreateIcon", 7, 0x20005},
        {"user32.dll", "CreateCaret", 4, 1}, {"user32.dll", "CreateAcceleratorTableW", 2, 0x80001}, {"user32.dll", "CountClipboardFormats", 0, 0},
        {"user32.dll", "CopyIcon", 1, 0x20005},
        {"msimg32.dll", "AlphaBlend", 11, 1},
        {"gdi32.dll", "UnrealizeObject", 1, 1}, {"gdi32.dll", "StretchDIBits", 13, 0}, {"gdi32.dll", "StartPage", 1, 0},
        {"gdi32.dll", "StartDocW", 2, 0}, {"gdi32.dll", "SetWinMetaFileBits", 4, 0}, {"gdi32.dll", "SetEnhMetaFileBits", 2, 0},
        {"gdi32.dll", "SetDIBits", 7, 0}, {"gdi32.dll", "SetDIBColorTable", 4, 0}, {"gdi32.dll", "SetBrushOrgEx", 4, 1},
        {"gdi32.dll", "SetAbortProc", 2, 0}, {"gdi32.dll", "SaveDC", 1, 1}, {"gdi32.dll", "RoundRect", 7, 1},
        {"gdi32.dll", "RestoreDC", 2, 1}, {"gdi32.dll", "ResizePalette", 2, 1}, {"gdi32.dll", "RectVisible", 2, 1},
        {"gdi32.dll", "PolyPolyline", 4, 1}, {"gdi32.dll", "PolyBezierTo", 3, 1}, {"gdi32.dll", "PolyBezier", 3, 1},
        {"gdi32.dll", "PlayEnhMetaFile", 3, 0}, {"gdi32.dll", "Pie", 9, 1}, {"gdi32.dll", "MaskBlt", 12, 1},
        {"gdi32.dll", "LPtoDP", 3, 1}, {"gdi32.dll", "IntersectClipRect", 5, 2}, {"gdi32.dll", "GetWinMetaFileBits", 5, 0},
        {"gdi32.dll", "GetObjectType", 1, 0}, {"gdi32.dll", "GetNearestPaletteIndex", 2, 0}, {"gdi32.dll", "GetGlyphOutlineW", 7, 0xFFFFFFFFu},
        {"gdi32.dll", "GetEnhMetaFilePaletteEntries", 3, 0}, {"gdi32.dll", "GetEnhMetaFileHeader", 3, 0},
        {"gdi32.dll", "GetEnhMetaFileDescriptionW", 3, 0}, {"gdi32.dll", "GetEnhMetaFileBits", 3, 0}, {"gdi32.dll", "GetDIBColorTable", 4, 0},
        {"gdi32.dll", "GetBitmapBits", 3, 0}, {"gdi32.dll", "FrameRgn", 5, 1}, {"gdi32.dll", "ExtTextOutW", 8, 1},
        {"gdi32.dll", "ExtFloodFill", 5, 1}, {"gdi32.dll", "ExtCreatePen", 5, 0x50021}, {"gdi32.dll", "ExcludeClipRect", 5, 2},
        {"gdi32.dll", "EnumFontsW", 4, 1}, {"gdi32.dll", "EnumFontFamiliesExW", 5, 1}, {"gdi32.dll", "EndPage", 1, 0},
        {"gdi32.dll", "EndDoc", 1, 0}, {"gdi32.dll", "Ellipse", 5, 1}, {"gdi32.dll", "DeleteEnhMetaFile", 1, 1},
        {"gdi32.dll", "CreatePenIndirect", 1, 0x50022}, {"gdi32.dll", "CreateICW", 4, 0x40001}, {"gdi32.dll", "CreateHalftonePalette", 1, 0x50023},
        {"gdi32.dll", "CreateFontIndirectW", 1, 0x50013}, {"gdi32.dll", "CreateEnhMetaFileW", 4, 0}, {"gdi32.dll", "CreateDCW", 4, 0x40001},
        {"gdi32.dll", "CreateBrushIndirect", 1, 0x50024}, {"gdi32.dll", "CopyEnhMetaFileW", 2, 0}, {"gdi32.dll", "CombineRgn", 4, 1},
        {"gdi32.dll", "CloseEnhMetaFile", 1, 0}, {"gdi32.dll", "Chord", 9, 1}, {"gdi32.dll", "Arc", 9, 1}, {"gdi32.dll", "AbortDoc", 1, 0},
        {"mpr.dll", "WNetGetConnectionW", 3, 2250 /* ERROR_NOT_CONNECTED */},
        {"kernel32.dll", "SetThreadPreferredUILanguages", 3, 1},
        {"kernel32.dll", "GetSystemDefaultUILanguage", 0, 0x409}, {"kernel32.dll", "VerLanguageNameW", 3, 0},
        {"kernel32.dll", "SetThreadLocale", 1, 1}, {"kernel32.dll", "SearchPathW", 6, 0}, {"kernel32.dll", "OpenMutexW", 3, 0},
        {"kernel32.dll", "OpenFileMappingW", 3, 0}, {"kernel32.dll", "GlobalFindAtomW", 1, 0}, {"kernel32.dll", "GetVolumeInformationW", 8, 0},
        {"kernel32.dll", "GetThreadLocale", 0, 0x409}, {"kernel32.dll", "FlushInstructionCache", 3, 1}, {"kernel32.dll", "EnumCalendarInfoW", 4, 1},
        {"advapi32.dll", "RegUnLoadKeyW", 2, 2}, {"advapi32.dll", "RegSaveKeyW", 3, 2}, {"advapi32.dll", "RegRestoreKeyW", 3, 2},
        {"advapi32.dll", "RegReplaceKeyW", 4, 2}, {"advapi32.dll", "RegQueryInfoKeyW", 12, 2}, {"advapi32.dll", "RegLoadKeyW", 3, 2},
        {"advapi32.dll", "RegFlushKey", 1, 0}, {"advapi32.dll", "RegEnumValueW", 8, 259 /* ERROR_NO_MORE_ITEMS */},
        {"advapi32.dll", "RegEnumKeyExW", 8, 259}, {"advapi32.dll", "RegDeleteValueW", 2, 2}, {"advapi32.dll", "RegDeleteKeyW", 2, 2},
        {"advapi32.dll", "RegConnectRegistryW", 3, 2},
        {"oleaut32.dll", "GetErrorInfo", 2, 1 /* S_FALSE */}, {"oleaut32.dll", "GetActiveObject", 3, 0x800401E3u},
        {"oleaut32.dll", "SafeArrayPtrOfIndex", 3, 0x80004005u}, {"oleaut32.dll", "SafeArrayGetUBound", 3, 0x80004005u},
        {"oleaut32.dll", "SafeArrayGetLBound", 3, 0x80004005u}, {"oleaut32.dll", "SafeArrayCreate", 3, 0},
        {"oleaut32.dll", "VariantChangeType", 4, 0x80020005u /* DISP_E_TYPEMISMATCH */},
        {"ole32.dll", "CreateStreamOnHGlobal", 3, 0x80004005u}, {"ole32.dll", "OleRegEnumVerbs", 2, 0x80004005u},
        {"ole32.dll", "IsAccelerator", 4, 0}, {"ole32.dll", "OleDraw", 4, 0}, {"ole32.dll", "OleSetMenuDescriptor", 5, 0},
        {"ole32.dll", "OleUninitialize", 0, 0}, {"ole32.dll", "OleInitialize", 1, 0}, {"ole32.dll", "CoGetClassObject", 5, 0x80040154u},
        {"comctl32.dll", "InitializeFlatSB", 1, 1}, {"comctl32.dll", "FlatSB_SetScrollProp", 4, 1}, {"comctl32.dll", "FlatSB_SetScrollPos", 4, 0},
        {"comctl32.dll", "FlatSB_SetScrollInfo", 4, 0}, {"comctl32.dll", "FlatSB_GetScrollPos", 2, 0}, {"comctl32.dll", "FlatSB_GetScrollInfo", 3, 0},
        {"comctl32.dll", "ImageList_GetImageInfo", 3, 0}, {"comctl32.dll", "ImageList_SetIconSize", 3, 1},
        {"comctl32.dll", "ImageList_GetIconSize", 3, 0}, {"comctl32.dll", "ImageList_Write", 2, 0}, {"comctl32.dll", "ImageList_Read", 1, 0x90002 /* a list: the VCL raises an error for none */},
        {"comctl32.dll", "ImageList_GetDragImage", 2, 0}, {"comctl32.dll", "ImageList_DragShowNolock", 1, 1},
        {"comctl32.dll", "ImageList_DragMove", 2, 1}, {"comctl32.dll", "ImageList_DragLeave", 1, 1}, {"comctl32.dll", "ImageList_DragEnter", 3, 1},
        {"comctl32.dll", "ImageList_EndDrag", 0, 1}, {"comctl32.dll", "ImageList_BeginDrag", 4, 1}, {"comctl32.dll", "ImageList_Copy", 5, 1},
        {"comctl32.dll", "ImageList_LoadImageW", 7, 0}, {"comctl32.dll", "ImageList_GetIcon", 3, 0}, {"comctl32.dll", "ImageList_Remove", 2, 1},
        {"comctl32.dll", "ImageList_DrawEx", 10, 1}, {"comctl32.dll", "ImageList_Replace", 4, 1}, {"comctl32.dll", "ImageList_Draw", 6, 1},
        {"comctl32.dll", "ImageList_SetOverlayImage", 3, 1}, {"comctl32.dll", "ImageList_GetBkColor", 1, 0xFFFFFFFFu},
        {"comctl32.dll", "ImageList_SetBkColor", 2, 0xFFFFFFFFu}, {"comctl32.dll", "ImageList_ReplaceIcon", 3, 0},
        {"comctl32.dll", "ImageList_Add", 3, 0}, {"comctl32.dll", "ImageList_SetImageCount", 2, 1},
        {"comctl32.dll", "ImageList_GetImageCount", 1, 0}, {"comctl32.dll", "ImageList_Destroy", 1, 1},
        {"comctl32.dll", "ImageList_Create", 5, 0x90001}, {"comctl32.dll", "InitCommonControls", 0, 0},
        {"shell32.dll", "SHGetPathFromIDListW", 2, 0}, {"shell32.dll", "SHGetDesktopFolder", 1, 0x80004005u},
        {"shell32.dll", "SHBrowseForFolderW", 1, 0},
        {"comdlg32.dll", "PrintDlgW", 1, 0}, {"comdlg32.dll", "ChooseColorW", 1, 0},
        {"winspool.drv", "ClosePrinter", 1, 1}, {"winspool.drv", "DocumentPropertiesW", 6, 0xFFFFFFFFu},
        {"winspool.drv", "EnumPrintersW", 7, 0}, {"winspool.drv", "GetDefaultPrinterW", 2, 0}, {"winspool.drv", "OpenPrinterW", 3, 0},
        {"winmm.dll", "joyGetDevCapsW", 3, 165 /* JOYERR_PARMS */}, {"winmm.dll", "mciGetErrorStringW", 3, 0},
        {"winmm.dll", "mciSendCommandW", 4, 1}, {"winmm.dll", "mciSendStringW", 4, 1},
    };
    for (auto& s : stubs) reg_import_stub(s.d, s.n, s.a, s.v);
}

} // namespace krt
