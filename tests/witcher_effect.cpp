// SPDX-License-Identifier: MIT
// Linux host test. Build with -std=c++17 -O2 -ffunction-sections -fdata-sections
// -Wl,--gc-sections -Ikiln/include -Ikiln/runtime
#include <cassert>
#include <sys/mman.h>
#include "rt_d3dx9_effect.cpp"

static KCpu cpu{};
static uint32_t object, method, nargs, calls;
static uint32_t args[3];

namespace krt {
KCpu* cpu_current() { return &cpu; }
uint32_t galloc(uint32_t, bool) { return 0x4000; }
void log(const char*, ...) {}
uint32_t call_guest(KCpu*, uint32_t, std::initializer_list<uint32_t>, bool) {
    assert(false); // Fast effect calls must not use the allocating path.
    return 0;
}
}

extern "C" void kiln_call(KCpu* c, uint32_t fn) {
    assert(fn == method && rd32(c->esp) == KRET_MAGIC && rd32(c->esp + 4) == object);
    for (uint32_t i = 0; i < nargs; ++i) assert(rd32(c->esp + 8 + 4*i) == args[i]);
    ++calls;
    ++args[0];
    c->eax = 42;
    // Leave esp untouched to exercise recovery from a callee that didn't pop its arguments.
}

int main() {
    using namespace krt;
    void* mem = mmap(KMEM, 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mem == KMEM);
    cpu.esp = 0x1fff0;
    Effect e;
    e.device = 0x1000;
    assert(!g_fast_effects);
    Root packed{std::make_shared<std::vector<uint8_t>>(64)};
    Param param;
    param.type = PT_FLOAT;
    param.root = &packed;
    param.bytes = 64;
    for (int i = 0; i < 16; ++i) {
        float v = i - 3.5f;
        memcpy(param.data() + 4*i, &v, 4);
    }
    for (auto cls : {PC_VECTOR, PC_MATRIX_ROWS, PC_MATRIX_COLUMNS})
        for (auto cols : {3u, 4u}) for (auto end : {3u, 6u}) {
            param.cols = cols;
            param.rows = cls == PC_VECTOR ? 1 : 4;
            CType t{cls, PT_FLOAT, param.rows, cols, 0, {}};
            Regs expected, actual;
            uint32_t a = 2, b = 2;
            g_fast_effects = false;
            put_value(expected, T_OCONST, t, param, a, end);
            g_fast_effects = true;
            put_value(actual, T_OCONST, t, param, b, end);
            assert(a == b && expected.f[T_OCONST] == actual.f[T_OCONST]);
        }
    for (auto manager : {0u, 0x1800u}) {
        e.manager = manager;
        object = manager ? manager : e.device;
        wr32(object, 0x2000);
        for (uint32_t i = 0; i < 120; ++i) wr32(0x2000 + 4*i, i);
        method = manager ? 3 + D_VS : 92;
        nargs = 1; args[0] = 7;
        assert(dev_call(e, D_VS, {7}) == 42);
        method = manager ? 3 + D_RENDERSTATE : 57;
        nargs = 2; args[1] = 9;
        assert(dev_call(e, D_RENDERSTATE, {8, 9}) == 42);
        method = manager ? 3 + D_VSF : 94;
        nargs = 3; args[1] = 0x4000; args[2] = 1;
        Root root{std::make_shared<std::vector<uint8_t>>(16)};
        Param shader, value;
        value.root = &root;
        shader.eval = std::make_unique<Eval>();
        g_param_stamp[root.buf.get()] = 2;
        e.only_changed = true;
        e.commit_stamp = 1;
        for (uint32_t n : {0u, 1u, 16u, 17u, 64u}) {
            shader.eval->shader_in.clear();
            for (uint32_t i = 0; i < n; ++i)
                shader.eval->shader_in.push_back({{"", 2, i, 1, {}}, &value});
            calls = args[0] = 0;
            set_shader_constants(e, shader, true);
            assert(calls == n && cpu.esp == 0x1fff0);
        }
        e.commit_stamp = 2;
        calls = 0;
        set_shader_constants(e, shader, true);
        assert(!calls);
    }
    munmap(mem, 0x20000);
}
