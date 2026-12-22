// PocketKiln PS2 runtime - VU1 micro programs as ARM64 code. Part of vu.cpp (included in its anonymous namespace, after
// the interpreter, whose behaviour this follows exactly).
//
// Games swap pieces of micro code in and out, move them and call between them through registers, so programs are
// translated here, when they first run, instead of with the game. A block goes from one place to the next branch; as in
// the interpreter, what an operation sees of the flags, Q and P depends on what is still on its way, which is known when
// translating: it's part of what a block is found by (Key), with the place.
//
// Registers: x19 the VU's registers, x20 its memory, x21 the JitState; VI1-15 in w4-w15 and w22-w24; v8-v31 hold VF
// registers and the accumulator within a block; v0 the upper result, v1-v5 and w0-w3, w16, w17 scratch; v6, v7 the
// largest numbers' bits; w25 a branch's condition, w26 blocks left, w27 where a jump through a register goes.
// SPDX-License-Identifier: MIT

struct Key {
    uint32_t pc = 0;
    uint8_t q = 0, p = 0;              // cycles until the division / EFU result (0: none)
    uint8_t nmac = 0, nclip = 0;       // flags on their way, oldest first: cycles until each
    uint8_t mac[8] = {}, clip[8] = {};
    uint32_t ovi = 0;                  // the integer register whose old value a branch right here sees
    uint32_t zero = 0;
    uint64_t busy[3][3] = {};          // registers being written (Vu::Bits)
};
static_assert(sizeof(Key) == 104, "compared as bytes: nothing between its members");

struct alignas(16) JitState {
    uint32_t pend_mac[8], pend_clip[8], tmp[16];
    uint32_t ring[16];
    uint32_t field[16][4], mac_z[16][4], mac_n[16][4];
    uint32_t clip_hi[4], clip_lo[4];
    uint8_t yzx[16], zxy[16];
    uint32_t keep0[4], keep1[4];
    uint32_t old, ind;
    float qn, pn;
    void* regs;
    void* mem;
    uint32_t left;
};

struct Exit { const void* to; Key key; uint8_t kind; };   // kind: 0 a known place, 1 through w27, 2 not translated
struct Block { const void* code; Key key; std::vector<std::unique_ptr<Exit>> exits; };

struct Jit {
    static constexpr size_t SIZE = 16 << 20;
    uint32_t* buf = nullptr;
    uint32_t* at = nullptr;
    uint32_t* first = nullptr;         // after the common code
    const Exit* (*enter)(const void* code, JitState* s) = nullptr;
    uint32_t *leave = nullptr, *finish = nullptr, *call = nullptr;
    bool failed = false;
    JitState st;

    struct Image {   // one content of the micro memory
        std::vector<uint8_t> code;
        uint64_t hash = 0;
        bool simple = true;            // nothing in it reads the status flags
        bool mac_read = false;
        std::unordered_map<uint64_t, std::vector<std::unique_ptr<Block>>> blocks;
        std::unordered_map<uint32_t, bool> need;
    };
    std::vector<std::unique_ptr<Image>> images;
    Image* im = nullptr;

    // ---------------------------------------------------------------- code
    void w(uint32_t x) { *at++ = x; }
    void rrr(uint32_t op, int d, int n, int m) { w(op | (uint32_t)m << 16 | (uint32_t)n << 5 | (uint32_t)d); }
    void rr(uint32_t op, int d, int n) { w(op | (uint32_t)n << 5 | (uint32_t)d); }
    void movi(int d, uint32_t v) { w(0x52800000 | (v & 0xFFFF) << 5 | (uint32_t)d); if (v >> 16) w(0x72A00000 | (v >> 16) << 5 | (uint32_t)d); }
    void movp(int d, const void* p) {
        uint64_t v = (uint64_t)(uintptr_t)p;
        w(0xD2800000 | (uint32_t)(v & 0xFFFF) << 5 | (uint32_t)d);
        for (uint32_t k = 1; k < 4; ++k) if (uint32_t h = (uint32_t)(v >> (16 * k)) & 0xFFFF) w(0xF2800000 | k << 21 | h << 5 | (uint32_t)d);
    }
    void ldrq(int d, int n, size_t off) { rr(0x3DC00000 | (uint32_t)(off / 16) << 10, d, n); }
    void strq(int d, int n, size_t off) { rr(0x3D800000 | (uint32_t)(off / 16) << 10, d, n); }
    void ldrs(int d, int n, size_t off) { rr(0xBD400000 | (uint32_t)(off / 4) << 10, d, n); }
    void strs(int d, int n, size_t off) { rr(0xBD000000 | (uint32_t)(off / 4) << 10, d, n); }
    void ldrw(int d, int n, size_t off) { rr(0xB9400000 | (uint32_t)(off / 4) << 10, d, n); }
    void strw(int d, int n, size_t off) { rr(0xB9000000 | (uint32_t)(off / 4) << 10, d, n); }
    void ldrx(int d, int n, size_t off) { rr(0xF9400000 | (uint32_t)(off / 8) << 10, d, n); }
    void movv(int d, int n) { if (d != n) rrr(0x4EA01C00, d, n, n); }
    void dup(int d, int n, int e) { rr(0x4E000400 | (uint32_t)(e << 3 | 4) << 16, d, n); }
    void elem(int d, int n, int e) { rr(0x5E000400 | (uint32_t)(e << 3 | 4) << 16, d, n); }
    void ins(int d, int n, int e) { rr(0x6E000400 | (uint32_t)(e << 3 | 4) << 16 | (uint32_t)(e << 2) << 11, d, n); }
    void jump(const uint32_t* to) { w(0x14000000 | ((uint32_t)(to - at) & 0x3FFFFFF)); }
    void link(const uint32_t* to) { w(0x94000000 | ((uint32_t)(to - at) & 0x3FFFFFF)); }
    static int vir(int i) { return i <= 0 ? 31 : i <= 12 ? 3 + i : 9 + i; }   // w4-w15, w22-w24
    void vis(bool store) { for (int i = 1; i < 16; ++i) (store ? strw(vir(i), 19, offsetof(VuRegs, vi) + 4 * (size_t)i) : ldrw(vir(i), 19, offsetof(VuRegs, vi) + 4 * (size_t)i)); }
    void limits() { movi(0, 0x7F7FFFFF); rr(0x4E040C00, 6, 0); movi(0, 0xFF7FFFFF); rr(0x4E040C00, 7, 0); }

    bool init() {
        if (failed || buf) return !failed;
        void* p = mmap(nullptr, SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) { failed = true; log("VU1: no memory for code; its programs are interpreted"); return false; }
        buf = at = (uint32_t*)p;
        std::memset(&st, 0, sizeof st);
        for (uint32_t d = 0; d < 16; ++d)
            for (uint32_t i = 0; i < 4; ++i)
                if (uint32_t b = d & (8u >> i)) { st.field[d][i] = ~0u; st.mac_z[d][i] = b; st.mac_n[d][i] = b << 4; }
        for (uint32_t i = 0; i < 3; ++i) { st.clip_hi[i] = 1u << (2 * i); st.clip_lo[i] = 2u << (2 * i); }
        const int a[4] = {1, 2, 0, -1}, b[4] = {2, 0, 1, -1};
        for (int i = 0; i < 16; ++i) {
            st.yzx[i] = (uint8_t)(a[i / 4] < 0 ? 255 : a[i / 4] * 4 + i % 4);
            st.zxy[i] = (uint8_t)(b[i / 4] < 0 ? 255 : b[i / 4] * 4 + i % 4);
        }
        // in: x0 the block, x1 the state
        enter = (const Exit* (*)(const void*, JitState*))(void*)at;
        w(0xD10003FF | 176u << 10);   // sub sp, sp, #176
        for (uint32_t k = 0; k < 6; ++k) w(0xA9000000 | (2 * k) << 15 | (20 + 2 * k) << 10 | 31u << 5 | (19 + 2 * k));   // x19-x30
        for (uint32_t k = 0; k < 4; ++k) w(0x6D000000 | (12 + 2 * k) << 15 | (9 + 2 * k) << 10 | 31u << 5 | (8 + 2 * k));   // d8-d15
        rrr(0xAA0003E0, 21, 0, 1); at[-1] = 0xAA0103F5;   // mov x21, x1
        ldrx(19, 21, offsetof(JitState, regs));
        ldrx(20, 21, offsetof(JitState, mem));
        ldrw(26, 21, offsetof(JitState, left));
        w(0xAA0003F0);   // mov x16, x0
        limits();
        vis(false);
        w(0xD61F0000 | 16u << 5);   // br x16
        finish = at;
        w(0xD2800000);   // mov x0, #0
        leave = at;      // x0: the Exit
        vis(true);
        strw(27, 21, offsetof(JitState, ind));
        strw(26, 21, offsetof(JitState, left));
        for (uint32_t k = 0; k < 6; ++k) w(0xA9400000 | (2 * k) << 15 | (20 + 2 * k) << 10 | 31u << 5 | (19 + 2 * k));
        for (uint32_t k = 0; k < 4; ++k) w(0x6D400000 | (12 + 2 * k) << 15 | (9 + 2 * k) << 10 | 31u << 5 | (8 + 2 * k));
        w(0x910003FF | 176u << 10);
        w(0xD65F03C0);
        call = at;       // the function in x16, with w0 and w1
        w(0xAA1E03FC);   // mov x28, x30
        vis(true);
        w(0xD63F0000 | 16u << 5);
        limits();
        vis(false);
        w(0xD61F0000 | 28u << 5);
        first = at;
        __builtin___clear_cache((char*)buf, (char*)at);
        return true;
    }

    // ---------------------------------------------------------------- the micro code
    void fetch(uint32_t pc, uint32_t& l, uint32_t& u) const {
        std::memcpy(&l, im->code.data() + (pc & 0x7FF) * 8, 4);
        std::memcpy(&u, im->code.data() + (pc & 0x7FF) * 8 + 4, 4);
    }
    static bool is_branch(uint32_t l, uint32_t u) {
        uint32_t op = l >> 25;
        return !(u >> 31) && (op == 0x20 || op == 0x21 || op == 0x24 || op == 0x25 || op == 0x28 || op == 0x29 || (op >= 0x2C && op <= 0x2F));
    }
    static bool sets_mac(uint32_t u) {
        uint32_t op = u & 63;
        if (op < 0x3C) return op < 0x30 && !(op >= 0x10 && op < 0x18) && op != 0x1D && op != 0x1F && op != 0x2B && op != 0x2F;
        uint32_t sp = ((u >> 6) & 0x1F) << 2 | (u & 3);
        return sp < 0x2F && !(sp >= 0x10 && sp < 0x18) && sp != 0x1D && sp != 0x1F && sp != 0x2B;
    }
    bool reads_old(uint32_t pc, int i) const {   // the pair at pc is a branch on VI i
        uint32_t l, u;
        fetch(pc, l, u);
        if (u >> 31) return false;
        uint32_t op = l >> 25;
        int it = (l >> 16) & 15, is = (l >> 11) & 15;
        return ((op == 0x28 || op == 0x29) && (it == i || is == i)) || (op >= 0x2C && op <= 0x2F && is == i);
    }
    // can the MAC flags of the operation at pc (going on to [next], a set of places) be read?
    bool mac_seen(uint32_t pc, int target, bool falls, bool unknown) {
        if (!im->mac_read) return false;
        if (unknown) return true;
        uint32_t id = pc | (uint32_t)(target + 1) << 11 | (uint32_t)falls << 23;
        if (auto it = im->need.find(id); it != im->need.end()) return it->second;
        struct N { uint32_t pc; int k, tgt; bool falls, unk, end; };   // k: pairs still seeing them (-1: nothing newer yet); tgt...: this pair is a delay slot
        std::vector<N> todo;
        std::set<std::tuple<uint32_t, int, int, bool, bool, bool>> seen;
        auto add = [&](N n) { n.pc &= 0x7FF; if (n.k != 0 && seen.insert({n.pc, n.k, n.tgt, n.falls, n.unk, n.end}).second) todo.push_back(n); };
        // the operation's own branch, if it has one, takes effect after the next pair
        uint32_t l, u;
        bool r = false;
        auto go = [&](uint32_t at_pc, int k, int tgt, bool fl, bool unk, bool end) {   // on from the pair at at_pc
            if (end) return;
            fetch(at_pc, l, u);
            bool e = (u >> 30) & 1;
            if (tgt >= 0 || unk) {   // it was a delay slot
                if (unk) { if (k != 0) r = true; return; }
                add({(uint32_t)tgt, k, -1, false, false, e});
                if (fl) add({at_pc + 1, k, -1, false, false, e});
                return;
            }
            N n{at_pc + 1, k, -1, false, false, e};
            if (is_branch(l, u)) {
                uint32_t op = l >> 25;
                if (op == 0x24 || op == 0x25) n.unk = true;
                else { n.tgt = (int)((at_pc + 1 + (uint32_t)(((int32_t)(l << 21)) >> 21)) & 0x7FF); n.falls = op >= 0x28; }
            }
            add(n);
        };
        go(pc, -1, target, falls, false, false);
        while (!todo.empty() && !r) {
            N n = todo.back();
            todo.pop_back();
            fetch(n.pc, l, u);
            uint32_t op = l >> 25;
            if (!(u >> 31) && (op == 0x18 || op == 0x1A || op == 0x1B)) { r = true; break; }
            int k = n.k > 0 ? n.k - 1 : n.k;
            if (k < 0 && sets_mac(u)) k = 3;
            go(n.pc, k, n.tgt, n.falls, n.unk, n.end);
        }
        return im->need[id] = r;
    }

    void pick_image() {   // the micro memory changed
        const uint8_t* c = VU_CODE[1];
        uint64_t h = 0x9E3779B97F4A7C15ull;
        for (size_t i = 0; i < 16384; i += 8) { uint64_t x; std::memcpy(&x, c + i, 8); h = (h ^ x) * 0xFF51AFD7ED558CCDull; h ^= h >> 32; }
        for (auto& i : images) if (i->hash == h && !std::memcmp(i->code.data(), c, 16384)) { im = i.get(); return; }
        if (images.size() >= 64) reset();
        images.push_back(std::make_unique<Image>());
        im = images.back().get();
        im->hash = h;
        im->code.assign(c, c + 16384);
        for (uint32_t pc = 0; pc < 0x800; ++pc) {
            uint32_t l, u;
            fetch(pc, l, u);
            if (u >> 31) continue;
            uint32_t op = l >> 25;
            if (op >= 0x14 && op <= 0x17) im->simple = false;
            if (op == 0x18 || op == 0x1A || op == 0x1B) im->mac_read = true;
        }
    }
    void reset() { images.clear(); im = nullptr; at = first; }

    // ---------------------------------------------------------------- a block
    struct Tr {   // what's known while translating
        int reg_of[33], slot_of[32];
        bool dirty[32];
        uint32_t used[32], clock = 0;
        uint32_t now = 1000, q_at = 0, p_at = 0;
        std::vector<std::pair<uint32_t, uint32_t>> mac, clip;   // on their way: when, and where in the JitState
        Vu::Bits busy[3];
        uint32_t ring = 0;
        int ovi = 0, ovi_now = 0;
        Tr() { std::fill(reg_of, reg_of + 33, -1); std::fill(slot_of, slot_of + 32, -1); std::fill(dirty, dirty + 32, false); std::fill(used, used + 32, 0u); }
    };
    Tr t;
    static size_t vf_off(int slot) { return slot == 32 ? offsetof(VuRegs, acc) : 16 * (size_t)slot; }
    int reg(int slot, bool load) {   // the register holding a VF (32: the accumulator)
        int r = t.reg_of[slot];
        if (r < 0) {
            r = 8;
            for (int k = 8; k < 32; ++k) { if (t.slot_of[k] < 0) { r = k; break; } if (t.used[k] < t.used[r]) r = k; }
            if (t.slot_of[r] >= 0) { if (t.dirty[r]) strq(r, 19, vf_off(t.slot_of[r])); t.reg_of[t.slot_of[r]] = -1; }
            t.slot_of[r] = slot;
            t.reg_of[slot] = r;
            t.dirty[r] = false;
            if (load) ldrq(r, 19, vf_off(slot));
        }
        t.used[r] = ++t.clock;
        return r;
    }
    void put_back(bool forget) {
        for (int k = 8; k < 32; ++k) {
            if (t.slot_of[k] < 0) continue;
            if (t.dirty[k]) strq(k, 19, vf_off(t.slot_of[k]));
            t.dirty[k] = false;
            if (forget) { t.reg_of[t.slot_of[k]] = -1; t.slot_of[k] = -1; }
        }
    }
    void write(int slot, int dest, int src) {   // dest's fields of a VF, from register src (whose others are anything)
        if (!slot || !dest) return;
        int d = reg(slot, dest != 15);
        t.dirty[d] = true;
        if (dest == 15) movv(d, src);
        else if (!(dest & (dest - 1))) ins(d, src, Vu::field(dest));
        else { ldrq(3, 21, offsetof(JitState, field) + 16 * (size_t)dest); rrr(0x6EA01C00, d, src, 3); }
    }
    void clamp(int v) { rrr(0x4EA06C00, v, v, 6); rrr(0x6EA06C00, v, v, 7); }
    void arrive() {
        while (!t.mac.empty() && t.mac[0].first <= t.now) { ldrw(0, 21, t.mac[0].second); strw(0, 19, offsetof(VuRegs, mac)); t.mac.erase(t.mac.begin()); }
        while (!t.clip.empty() && t.clip[0].first <= t.now) { ldrw(0, 21, t.clip[0].second); strw(0, 19, offsetof(VuRegs, clip)); t.clip.erase(t.clip.begin()); }
        if (t.q_at && t.q_at <= t.now) { ldrw(0, 21, offsetof(JitState, qn)); strw(0, 19, offsetof(VuRegs, q)); t.q_at = 0; }
        if (t.p_at && t.p_at <= t.now) { ldrw(0, 21, offsetof(JitState, pn)); strw(0, 19, offsetof(VuRegs, p)); t.p_at = 0; }
    }
    uint32_t cell() { return (uint32_t)(offsetof(JitState, ring) + 4 * (t.ring++ & 15)); }

    void set_mac(int dest) {   // from v0
        rr(0x4EA0D800, 1, 0);
        rr(0x4EA0A800, 2, 0);
        ldrq(3, 21, offsetof(JitState, mac_z) + 16 * (size_t)dest);
        rrr(0x4E201C00, 1, 1, 3);
        ldrq(3, 21, offsetof(JitState, mac_n) + 16 * (size_t)dest);
        rrr(0x4E201C00, 2, 2, 3);
        rrr(0x4EA01C00, 1, 1, 2);
        rr(0x4EB1B800, 1, 1);
        uint32_t c = cell();
        strs(1, 21, c);
        t.mac.push_back({t.now + 4, c});
    }
    void minmax(int a, int b, bool max) {   // v0 = the larger / smaller of the two, by their bits
        rrr(0x4F210400, 1, a, 0);            // sshr #31
        rrr(0x6F3F0400, 1, 1, 0);            // ushr #1
        rrr(0x6E201C00, 1, 1, a);
        rrr(0x4F210400, 3, b, 0);
        rrr(0x6F3F0400, 3, 3, 0);
        rrr(0x6E201C00, 3, 3, b);
        rrr(max ? 0x4EA06400 : 0x4EA06C00, 0, 1, 3);
        rrr(0x4F210400, 1, 0, 0);
        rrr(0x6F3F0400, 1, 1, 0);
        rrr(0x6E201C00, 0, 0, 1);
    }
    // the upper operation: its result in v0; false if there's none to write
    bool upper(uint32_t u, int& target, int& dest, bool mac) {
        dest = (u >> 21) & 15;
        int ft = (u >> 16) & 31, fs = (u >> 11) & 31, fd = (u >> 6) & 31, op = u & 63;
        int o = op;
        target = fd;
        if (op >= 0x3C) {
            int sp = ((u >> 6) & 0x1F) << 2 | (u & 3);
            target = 32;
            if (sp >= 0x10 && sp < 0x18) {   // ITOF / FTOI
                static const uint32_t bits[4] = {0, 4, 12, 15};
                uint32_t n = bits[sp & 3];
                target = ft;
                if (!ft) return false;
                int s = reg(fs, true);
                if (sp < 0x14) rr(n ? 0x4F00E400 | (64 - n) << 16 : 0x4E21D800, 0, s);
                else rr(n ? 0x4F00FC00 | (64 - n) << 16 : 0x4EA1B800, 0, s);
                return true;
            }
            if (sp == 0x1D) { target = ft; if (!ft) return false; rr(0x4EA0F800, 0, reg(fs, true)); return true; }   // ABS
            if (sp == 0x1F) {   // CLIP
                int s = reg(fs, true), w4 = reg(ft, true);
                dup(1, w4, 3);
                rr(0x4EA0F800, 1, 1);
                rr(0x6EA0F800, 2, 1);
                rrr(0x6EA0E400, 1, s, 1);
                rrr(0x6EA0E400, 2, 2, s);
                ldrq(3, 21, offsetof(JitState, clip_hi));
                rrr(0x4E201C00, 1, 1, 3);
                ldrq(3, 21, offsetof(JitState, clip_lo));
                rrr(0x4E201C00, 2, 2, 3);
                rrr(0x4EA01C00, 1, 1, 2);
                rr(0x4EB1B800, 1, 1);
                rr(0x1E260000, 0, 1);   // fmov w0, s1
                if (t.clip.empty()) ldrw(1, 19, offsetof(VuRegs, clip)); else ldrw(1, 21, t.clip.back().second);
                rrr(0x2A000000 | 6u << 10, 0, 0, 1);   // orr w0, w0, w1, lsl #6
                rr(0x12005C00, 0, 0);
                uint32_t c = cell();
                strw(0, 21, c);
                t.clip.push_back({t.now + 4, c});
                return false;
            }
            if (sp >= 0x2F || sp == 0x2B) return false;
            o = sp;                                   // the accumulator forms: laid out like the others from here
            if (sp >= 0x18 && sp < 0x1C) o = 0x18 + (sp & 3);
            if (sp == 0x2E) o = 0x100;
        } else if (op >= 0x30) return false;
        if (!sets_mac(u)) mac = false;
        if (target == 0 && !mac) return false;        // nothing comes of it
        int s = reg(fs, true);
        enum { ADD, SUB, MADD, MSUB, MUL, MAX, MIN } k;
        int src;                                      // 0-3: a field of ft; 4: ft; 5: Q; 6: I
        if (o < 0x1C) { src = o & 3; static const uint8_t m[7] = {ADD, SUB, MADD, MSUB, MAX, MIN, MUL}; k = (decltype(k))m[o >> 2]; }
        else switch (o) {
        case 0x1C: k = MUL; src = 5; break;
        case 0x1D: k = MAX; src = 6; break;
        case 0x1E: k = MUL; src = 6; break;
        case 0x1F: k = MIN; src = 6; break;
        case 0x20: k = ADD; src = 5; break;
        case 0x21: k = MADD; src = 5; break;
        case 0x22: k = ADD; src = 6; break;
        case 0x23: k = MADD; src = 6; break;
        case 0x24: k = SUB; src = 5; break;
        case 0x25: k = MSUB; src = 5; break;
        case 0x26: k = SUB; src = 6; break;
        case 0x27: k = MSUB; src = 6; break;
        case 0x28: k = ADD; src = 4; break;
        case 0x29: k = MADD; src = 4; break;
        case 0x2A: k = MUL; src = 4; break;
        case 0x2B: k = MAX; src = 4; break;
        case 0x2C: k = SUB; src = 4; break;
        case 0x2D: k = MSUB; src = 4; break;
        case 0x2F: k = MIN; src = 4; break;
        default: {   // OPMSUB (0x2E) and OPMULA (0x100)
            int b = reg(ft, true);
            ldrq(3, 21, offsetof(JitState, yzx));
            rrr(0x4E000000, 1, s, 3);
            ldrq(3, 21, offsetof(JitState, zxy));
            rrr(0x4E000000, 2, b, 3);
            if (o == 0x2E) { movv(0, reg(32, true)); rrr(0x4EA0CC00, 0, 1, 2); }
            else rrr(0x6E20DC00, 0, 1, 2);
            clamp(0);
            if (mac) set_mac(dest);
            return target != 0;
        }
        }
        int b = 2, e = 0;                             // the other operand: register b, field e (or all of it)
        if (src < 4) { b = reg(ft, true); e = src; }
        else if (src == 4) b = reg(ft, true);
        else ldrs(2, 19, src == 5 ? offsetof(VuRegs, q) : offsetof(VuRegs, i));
        bool by = src != 4;
        uint32_t el = (uint32_t)(e & 1) << 21 | (uint32_t)(e >> 1) << 11;
        if (by && (k == ADD || k == SUB || k == MAX || k == MIN)) { dup(2, b, e); b = 2; }
        switch (k) {
        case ADD: rrr(0x4E20D400, 0, s, b); break;
        case SUB: rrr(0x4EA0D400, 0, s, b); break;
        case MUL: if (by) rrr(0x4F809000 | el, 0, s, b); else rrr(0x6E20DC00, 0, s, b); break;
        case MADD: movv(0, reg(32, true)); if (by) rrr(0x4F801000 | el, 0, s, b); else rrr(0x4E20CC00, 0, s, b); break;
        case MSUB: movv(0, reg(32, true)); if (by) rrr(0x4F805000 | el, 0, s, b); else rrr(0x4EA0CC00, 0, s, b); break;
        case MAX: case MIN: minmax(s, b, k == MAX); return target != 0;
        }
        clamp(0);
        if (mac) set_mac(dest);
        return target != 0;
    }

    void addr(int vi, int32_t imm) {   // w16: the place in the VU memory of quadword vi + imm
        imm &= 0x3FF;
        if (!vi) { movi(16, (uint32_t)imm * 16); return; }
        int r = vir(vi);
        if (imm) { rr(0x11000000 | (uint32_t)imm << 10, 16, r); r = 16; }
        rr(0x531C2400, 16, r);
    }
    void load(int d) { rrr(0x3CE06800, d, 20, 16); }    // ldr qd, [x20, x16]
    void store(int s, int dest) {                        // dest's fields to [x20 + x16]
        if (dest == 15) { rrr(0x3CA06800, s, 20, 16); return; }
        if (!dest) return;
        load(4);
        if (!(dest & (dest - 1))) ins(4, s, Vu::field(dest));
        else { ldrq(3, 21, offsetof(JitState, field) + 16 * (size_t)dest); rrr(0x6EA01C00, 4, s, 3); }
        rrr(0x3CA06800, 4, 20, 16);
    }
    void load_vf(int ft, int dest) {
        if (!ft || !dest) return;
        if (dest == 15) { int d = reg(ft, false); load(d); t.dirty[d] = true; }
        else { load(4); write(ft, dest, 4); }
    }
    void change_vi(int i, uint32_t pc, bool delay) {     // the integer unit is about to write VI i
        if (!i) return;
        t.ovi_now = i;
        if (delay || reads_old(pc + 1, i)) strw(vir(i), 21, offsetof(JitState, old));
    }
    void add_vi(int d, int s, int32_t imm) {
        if (!d) return;
        imm = (int16_t)imm;
        if (!s) { movi(vir(d), (uint32_t)imm & 0xFFFF); return; }
        uint32_t a = (uint32_t)(imm < 0 ? -imm : imm);
        if (!a) { if (d != s) rrr(0x2A0003E0, vir(d), 31, vir(s)); return; }
        if (a < 4096) rr((imm < 0 ? 0x51000000 : 0x11000000) | a << 10, vir(d), vir(s));
        else { movi(16, (uint32_t)imm & 0xFFFF); rrr(0x0B000000, vir(d), vir(s), 16); }
        rr(0x12003C00, vir(d), vir(d));
    }
    int old_or_now(int i, int scratch) {
        if (i && i == t.ovi) { ldrw(scratch, 21, offsetof(JitState, old)); return scratch; }
        return vir(i);
    }
    void to_c(const void* fn) {   // calls fn(w0, w1); v0 is kept
        strq(0, 21, offsetof(JitState, keep0));
        put_back(true);
        movp(16, fn);
        link(call);
        ldrq(0, 21, offsetof(JitState, keep0));
    }
    static void c_kick(uint32_t vi) { gif_transfer(VU_MEM[1] + 16 * (vi & 0x3FF), 0x400 - (vi & 0x3FF), 1); }
    static void c_lower(uint32_t l, uint32_t pc) { Vu v(1); v.lower(l, pc); }
    static Jit* self;
    static void c_efu(uint32_t l, uint32_t pc) {   // its result is on its way
        Vu v(1);
        float now = v.r.p;
        v.lower(l, pc);
        self->st.pn = v.r.p;
        v.r.p = now;
    }

    enum { NONE, COND, GO, REG };
    // the lower operation; a branch: its kind, and where to
    int lower(uint32_t l, uint32_t pc, bool delay, int& to) {
        int op = (int)(l >> 25);
        int dest = (l >> 21) & 15, it = (l >> 16) & 15, is = (l >> 11) & 15, ft = (l >> 16) & 31, fs = (l >> 11) & 31;
        int32_t imm11 = ((int32_t)(l << 21)) >> 21;
        uint32_t imm15 = (l & 0x7FF) | ((l >> 10) & 0x7800), imm24 = l & 0xFFFFFF;
        const size_t CL = offsetof(VuRegs, clip), MA = offsetof(VuRegs, mac);
        auto cset = [&](int d, uint32_t op1) { if (d) w(op1 | (uint32_t)vir(d)); };
        auto compare = [&](uint32_t cond) {
            rr(0x13003C00, 0, old_or_now(is, 0));
            rr(0x7100001F & ~31u, 31, 0);
            w(cond | 25);
            to = (int)((pc + 1 + (uint32_t)imm11) & 0x7FF);
            return COND;
        };
        switch (op) {
        case 0x00: if (ft) { addr(is, imm11); load_vf(ft, dest); } return NONE;
        case 0x01: { int s = reg(fs, true); addr(it, imm11); store(s, dest); return NONE; }
        case 0x04:
            if (!it) return NONE;
            addr(is, imm11);
            rrr(0x8B000000, 16, 20, 16);
            rr(0x79400000 | (uint32_t)(Vu::field(dest) * 2) << 10, vir(it), 16);
            return NONE;
        case 0x05: addr(is, imm11); rrr(0x8B000000, 16, 20, 16); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) strw(vir(it), 16, 4 * (size_t)i); return NONE;
        case 0x08: change_vi(it, pc, delay); add_vi(it, is, (int32_t)imm15); return NONE;
        case 0x09: change_vi(it, pc, delay); add_vi(it, is, -(int32_t)imm15); return NONE;
        case 0x10: ldrw(0, 19, CL); rr(0x12005C00, 0, 0); movi(1, imm24); rrr(0x6B00001F & ~31u, 31, 0, 1); cset(1, 0x1A9F17E0); return NONE;
        case 0x11: { uint32_t c = cell(); movi(0, imm24); strw(0, 21, c); t.clip.push_back({t.now + 4, c}); return NONE; }
        case 0x12: ldrw(0, 19, CL); movi(1, imm24); rrr(0x6A00001F & ~31u, 31, 0, 1); cset(1, 0x1A9F07E0); return NONE;
        case 0x13: ldrw(0, 19, CL); movi(1, imm24); rrr(0x2A000000, 0, 0, 1); rr(0x12005C00, 0, 0); movi(1, 0xFFFFFF); rrr(0x6B00001F & ~31u, 31, 0, 1); cset(1, 0x1A9F17E0); return NONE;
        case 0x18: ldrw(0, 19, MA); rrr(0x6B00001F & ~31u, 31, 0, vir(is)); cset(it, 0x1A9F17E0); return NONE;
        case 0x1A: if (it) { ldrw(0, 19, MA); rrr(0x0A000000, vir(it), 0, vir(is)); } return NONE;
        case 0x1B: if (it) { ldrw(0, 19, MA); rrr(0x2A000000, vir(it), 0, vir(is)); } return NONE;
        case 0x1C: if (it) { ldrw(0, 19, CL); rr(0x12002C00, vir(it), 0); } return NONE;
        case 0x20: to = (int)((pc + 1 + (uint32_t)imm11) & 0x7FF); return GO;
        case 0x21: if (it) movi(vir(it), pc + 2); to = (int)((pc + 1 + (uint32_t)imm11) & 0x7FF); return GO;
        case 0x24: case 0x25:
            if (is) rr(0x12002800, 27, vir(is)); else movi(27, 0);
            if (op == 0x25 && it) movi(vir(it), pc + 2);
            return REG;
        case 0x28: case 0x29: {
            int a = old_or_now(it, 0), b = old_or_now(is, 1);
            rrr(0x6B00001F & ~31u, 31, a, b);
            w((op == 0x28 ? 0x1A9F17E0 : 0x1A9F07E0) | 25);
            to = (int)((pc + 1 + (uint32_t)imm11) & 0x7FF);
            return COND;
        }
        case 0x2C: return compare(0x1A9FA7E0);
        case 0x2D: return compare(0x1A9FD7E0);
        case 0x2E: return compare(0x1A9FC7E0);
        case 0x2F: return compare(0x1A9FB7E0);
        case 0x40: break;
        default: movi(0, l); movi(1, pc); to_c((const void*)c_lower); return NONE;   // (says it isn't known)
        }
        int fn = l & 63, id = (l >> 6) & 15;
        switch (fn) {
        case 0x30: case 0x31: change_vi(id, pc, delay); if (id) { rrr(fn == 0x30 ? 0x0B000000 : 0x4B000000, vir(id), vir(is), vir(it)); rr(0x12003C00, vir(id), vir(id)); } return NONE;
        case 0x32: change_vi(it, pc, delay); add_vi(it, is, ((int32_t)(l << 21)) >> 27); return NONE;
        case 0x34: case 0x35: change_vi(id, pc, delay); if (id) rrr(fn == 0x34 ? 0x0A000000 : 0x2A000000, vir(id), vir(is), vir(it)); return NONE;
        default: break;
        }
        int idx = (int)((l >> 6) & 0x1F) << 2 | (int)(l & 3), fsf = (l >> 21) & 3, ftf = (l >> 23) & 3;
        if (fn < 0x3C) idx = 0;
        auto sign_of = [&](int from) {   // v4's sign is v[from]'s
            movi(0, 0x80000000u);
            rr(0x4E040C00, 3, 0);
            rrr(0x6EA01C00, 4, from, 3);
        };
        switch (idx) {
        case 0x30: if (ft && dest) { int s = reg(fs, true); if (ft != fs) write(ft, dest, s); } return NONE;   // MOVE
        case 0x31: if (ft) { int s = reg(fs, true); rrr(0x6E002000, 4, s, s); write(ft, dest, 4); } return NONE;   // MR32
        case 0x34: addr(is, 0); load_vf(ft, dest); change_vi(is, pc, delay); add_vi(is, is, 1); return NONE;       // LQI
        case 0x35: { int s = reg(fs, true); addr(it, 0); store(s, dest); change_vi(it, pc, delay); add_vi(it, it, 1); return NONE; }   // SQI
        case 0x36: change_vi(is, pc, delay); add_vi(is, is, -1); addr(is, 0); load_vf(ft, dest); return NONE;      // LQD
        case 0x37: { int s = reg(fs, true); change_vi(it, pc, delay); add_vi(it, it, -1); addr(it, 0); store(s, dest); return NONE; }  // SQD
        case 0x38:   // DIV
            elem(4, reg(fs, true), fsf);
            elem(5, reg(ft, true), ftf);
            rrr(0x6E201C00, 2, 4, 5);
            rrr(0x1E201800, 4, 4, 5);
            clamp(4);
            sign_of(2);
            strs(4, 21, offsetof(JitState, qn));
            t.q_at = t.now + 7;
            return NONE;
        case 0x39:   // SQRT
            elem(4, reg(ft, true), ftf);
            rr(0x4EA0F800, 4, 4);
            rr(0x1E21C000, 4, 4);
            strs(4, 21, offsetof(JitState, qn));
            t.q_at = t.now + 7;
            return NONE;
        case 0x3A:   // RSQRT
            elem(2, reg(fs, true), fsf);
            elem(5, reg(ft, true), ftf);
            rr(0x4EA0F800, 5, 5);
            rr(0x1E21C000, 5, 5);
            rrr(0x1E201800, 4, 2, 5);
            clamp(4);
            sign_of(2);
            strs(4, 21, offsetof(JitState, qn));
            t.q_at = t.now + 13;
            return NONE;
        case 0x3B: case 0x6B: case 0x7B: return NONE;   // WAITQ, WAITP
        case 0x3C: if (it) rr(0x0E003C00 | (uint32_t)((fsf * 2) << 2 | 2) << 16, vir(it), reg(fs, true)); return NONE;   // MTIR
        case 0x3D: if (ft) { rr(0x13003C00, 0, vir(is)); rr(0x4E040C00, 4, 0); write(ft, dest, 4); } return NONE;    // MFIR
        case 0x3E: if (it) { addr(is, 0); rrr(0x8B000000, 16, 20, 16); rr(0x79400000 | (uint32_t)(Vu::field(dest) * 2) << 10, vir(it), 16); } return NONE;   // ILWR
        case 0x3F: addr(is, 0); rrr(0x8B000000, 16, 20, 16); for (int i = 0; i < 4; ++i) if (dest & (8 >> i)) strw(vir(it), 16, 4 * (size_t)i); return NONE;   // ISWR
        case 0x64: if (ft) { ldrs(4, 19, offsetof(VuRegs, p)); dup(4, 4, 0); write(ft, dest, 4); } return NONE;    // MFP
        case 0x68: case 0x69: if (it) { movp(16, idx == 0x68 ? &g_vif1_top : &g_vif1_itop); rr(0x79400000, vir(it), 16); } return NONE;   // XTOP, XITOP
        case 0x6C: rrr(0x2A0003E0, 0, 31, vir(is)); to_c((const void*)c_kick); return NONE;   // XGKICK
        default: break;
        }
        movi(0, l);
        movi(1, pc);
        static const uint8_t efu[16] = {11, 18, 18, 24, 54, 54, 12, 0, 12, 18, 12, 0, 29, 54, 44, 0};
        if (idx >= 0x70 && efu[idx & 15]) { to_c((const void*)c_efu); t.p_at = t.now + efu[idx & 15]; }
        else to_c((const void*)c_lower);
        return NONE;
    }

    void pass(uint32_t n) { for (; n; --n) { t.busy[0] = t.busy[1]; t.busy[1] = t.busy[2]; t.busy[2] = Vu::Bits{}; } }

    // the state as a Key (the values on their way are put where it says)
    Key settle() {
        Key k;
        put_back(false);
        k.q = (uint8_t)(t.q_at ? t.q_at - t.now : 0);
        k.p = (uint8_t)(t.p_at ? t.p_at - t.now : 0);
        auto lay = [&](std::vector<std::pair<uint32_t, uint32_t>>& v, uint8_t& n, uint8_t* c, size_t home) {
            n = (uint8_t)v.size();
            for (size_t i = 0; i < v.size(); ++i) c[i] = (uint8_t)(v[i].first - t.now);
            if (v.size() == 1) { if (v[0].second != home) { ldrw(0, 21, v[0].second); strw(0, 21, home); } return; }
            for (size_t i = 0; i < v.size(); ++i) { ldrw(0, 21, v[i].second); strw(0, 21, offsetof(JitState, tmp) + 4 * i); }
            for (size_t i = 0; i < v.size(); ++i) { ldrw(0, 21, offsetof(JitState, tmp) + 4 * i); strw(0, 21, home + 4 * i); }
        };
        lay(t.mac, k.nmac, k.mac, offsetof(JitState, pend_mac));
        lay(t.clip, k.nclip, k.clip, offsetof(JitState, pend_clip));
        k.ovi = (uint32_t)t.ovi_now;
        for (int i = 0; i < 3; ++i) { k.busy[i][0] = t.busy[i].a; k.busy[i][1] = t.busy[i].b; k.busy[i][2] = t.busy[i].i; }
        return k;
    }
    void leave_to(Block& b, Key k, uint32_t pc, uint8_t kind) {
        k.pc = pc & 0x7FF;
        if (kind == 0 && k.ovi && !reads_old(k.pc, (int)k.ovi)) k.ovi = 0;
        b.exits.push_back(std::make_unique<Exit>(Exit{leave, k, kind}));
        movp(0, b.exits.back().get());
        if (kind) { jump(leave); return; }
        ldrx(16, 0, offsetof(Exit, to));
        w(0xD61F0000 | 16u << 5);
    }

    Block* compile(const Key& key) {
        auto nb = std::make_unique<Block>();
        Block& b = *nb;
        b.key = key;
        b.code = at;
        uint32_t* start = at;
        t = Tr();
        t.q_at = key.q ? t.now + key.q : 0;
        t.p_at = key.p ? t.now + key.p : 0;
        for (uint32_t i = 0; i < key.nmac; ++i) t.mac.push_back({t.now + key.mac[i], (uint32_t)(offsetof(JitState, pend_mac) + 4 * i)});
        for (uint32_t i = 0; i < key.nclip; ++i) t.clip.push_back({t.now + key.clip[i], (uint32_t)(offsetof(JitState, pend_clip) + 4 * i)});
        for (int i = 0; i < 3; ++i) t.busy[i] = {key.busy[i][0], key.busy[i][1], (uint32_t)key.busy[i][2]};
        t.ovi_now = (int)key.ovi;
        // a program that never ends: out after a while
        w(0x71000400 | 26u << 5 | 26);   // subs w26, w26, #1
        w(0x54000000 | 2u << 5 | 5);     // b.pl +8
        jump(finish);
        uint32_t pc = key.pc;
        int branch = NONE, to = -1;      // of the pair before (this is its delay slot)
        bool last = false;               // the pair after the E bit
        for (int n = 0;; ++n) {
            uint32_t l, u, l2, u2;
            fetch(pc, l, u);
            fetch(pc + 1, l2, u2);
            bool e = (u >> 30) & 1;
            // left to the interpreter: a branch in a delay slot, the E bit in one
            if (!last && branch == NONE && is_branch(l, u) && !e && (is_branch(l2, u2) || ((u2 >> 30) & 1))) { leave_to(b, settle(), pc, 2); break; }
            if (n >= 96 && branch == NONE && !last) { leave_to(b, settle(), pc, 0); break; }
            Vu::Slot s = Vu::decode(l, u);
            uint32_t wait = t.busy[2].meets(s.rd) ? 3 : t.busy[1].meets(s.rd) ? 2 : t.busy[0].meets(s.rd) ? 1 : 0;
            uint32_t at_c = t.now + 1 + wait;
            if (s.q && t.q_at > at_c) at_c = t.q_at;
            if (s.p && t.p_at > at_c) at_c = t.p_at;
            pass(at_c - t.now);
            t.now = at_c;
            arrive();
            t.ovi = t.ovi_now;
            t.ovi_now = 0;
            int target = 0, dest = 0, nto = -1, nbranch = NONE;
            bool mac = false;
            if (sets_mac(u) && !last) mac = mac_seen(pc, branch == COND || branch == GO ? to : -1, branch == COND, branch == REG);
            bool has = !s.nop_up && upper(u, target, dest, mac);
            if (u >> 31) { movi(0, l); strw(0, 19, offsetof(VuRegs, i)); }
            else nbranch = lower(l, pc, branch != NONE, nto);
            if (has) write(target, dest, 0);
            t.busy[2] = s.wr;
            if (last) {   // the end: everything arrives
                t.now += 1000;
                arrive();
                put_back(false);
                movi(0, pc + 1);
                strw(0, 19, offsetof(VuRegs, tpc));
                jump(finish);
                break;
            }
            if (e) { last = true; branch = NONE; pc = (pc + 1) & 0x7FF; continue; }
            if (branch != NONE) {
                Key k = settle();
                if (branch == REG) leave_to(b, k, 0, 1);
                else {
                    if (branch == COND) {
                        uint32_t* skip = at++;
                        leave_to(b, k, (uint32_t)to, 0);
                        *skip = 0x34000000 | ((uint32_t)(at - skip) & 0x7FFFF) << 5 | 25;   // cbz w25
                        leave_to(b, k, pc + 1, 0);
                    } else leave_to(b, k, (uint32_t)to, 0);
                }
                break;
            }
            branch = nbranch;
            to = nto;
            pc = (pc + 1) & 0x7FF;
        }
        __builtin___clear_cache((char*)start, (char*)at);
        auto& v = im->blocks[key_hash(key)];
        v.push_back(std::move(nb));
        return v.back().get();
    }
    static uint64_t key_hash(const Key& k) {
        uint64_t h = 14695981039346656037ull, x;
        for (size_t i = 0; i + 8 <= sizeof(Key); i += 8) { std::memcpy(&x, (const char*)&k + i, 8); h = (h ^ x) * 0xFF51AFD7ED558CCDull; h ^= h >> 29; }
        return h;
    }
    Block* find(const Key& k, bool& flushed) {
        auto it = im->blocks.find(key_hash(k));
        if (it != im->blocks.end()) for (auto& b : it->second) if (!std::memcmp(&b->key, &k, sizeof k)) return b.get();
        if (at + 65536 > buf + SIZE / 4) { reset(); pick_image(); flushed = true; }
        return compile(k);
    }

    bool run(uint32_t start) {   // false: not for this
        if (!init()) return false;
        if (g_code_new_jit || !im) { pick_image(); g_code_new_jit = false; }
        if (!im->simple) return false;
        VuRegs& r = g_vu[1];
        r.vf[0].w[0] = 0; r.vf[0].w[1] = 0; r.vf[0].w[2] = 0; r.vf[0].f[3] = 1.0f;
        r.vi[0] = 0;
        self = this;
        st.regs = &r;
        st.mem = VU_MEM[1];
        st.left = 20000000;
        Key k;
        k.pc = (start / 8) & 0x7FF;
        bool flushed = false;
        Block* b = find(k, flushed);
        for (;;) {
            const Exit* e = enter(b->code, &st);
            if ((int32_t)st.left < 0) { log("VU1: a micro program ran too long"); return true; }
            if (!e) return true;
            k = e->key;
            if (e->kind == 2) { Vu v(1); v.resume(k, st); return true; }
            if (e->kind == 1) { k.pc = st.ind; if (k.ovi && !reads_old(k.pc, (int)k.ovi)) k.ovi = 0; }
            flushed = false;
            b = find(k, flushed);
            if (!flushed && !e->kind) const_cast<Exit*>(e)->to = b->code;
        }
    }
};
Jit* Jit::self = nullptr;
Jit g_jit;
