// PocketKiln runtime - host fibers for games with their own stack-switching task systems.
//
// Some games (e.g. Sonic Adventure DX) run cooperative "tasks" on separate guest stacks and switch
// between them by loading a different esp and returning into another task's frame. In recompiled
// code every guest call is a host C call, so each guest task also needs its own host stack. The
// game's switch routines are replaced (via the game config's "hle" list) with the functions below,
// which keep the guest-side frames exactly as the game wrote them and switch host stacks alongside.
//
// SPDX-License-Identifier: MIT
#include "rt_host.h"

#include <sys/mman.h>

#include <cstdlib>
#include <unordered_map>
#include <vector>

// ------------------------------------------------------------------ context switch
// void kiln_ctx_switch(void** save_sp, void* new_sp): saves callee-saved registers on the current
// stack, stores the stack pointer to *save_sp, then switches to new_sp and restores from there.
#if defined(__x86_64__)
asm(R"(
.text
.globl kiln_ctx_switch
.type kiln_ctx_switch,@function
kiln_ctx_switch:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $8, %rsp
    stmxcsr (%rsp)
    fnstcw 4(%rsp)
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    ldmxcsr (%rsp)
    fldcw 4(%rsp)
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
.size kiln_ctx_switch,.-kiln_ctx_switch
)");
#elif defined(__aarch64__)
asm(R"(
.text
.globl kiln_ctx_switch
.type kiln_ctx_switch,%function
kiln_ctx_switch:
    sub sp, sp, #176
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x2, sp
    str x2, [x0]
    mov sp, x1
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #176
    ret
.size kiln_ctx_switch,.-kiln_ctx_switch
)");
#else
#error "kiln_ctx_switch not implemented for this architecture"
#endif

extern "C" void kiln_ctx_switch(void** save_sp, void* new_sp);

namespace krt {

struct Fiber {
    void* sp = nullptr;
    uint8_t* stack = nullptr;
    size_t size = 0;
    uint32_t task = 0;
    uint32_t guest_sp = 0;   // guest esp this fiber was suspended with (to detect re-created tasks)
};

struct TaskConfig {
    uint32_t current_task_ptr = 0; // guest address of "current task" global
    uint32_t sp_offset = 0x10;     // offset of the saved esp in a task
    uint32_t scheduler = 0;        // guest function choosing the next task
    uint32_t exit_handler = 0;     // where a task's entry function returns to
};

static TaskConfig g_tc;
static Fiber g_root;
static Fiber* g_cur = &g_root;
static std::unordered_map<uint32_t, Fiber*> g_by_task;
static std::vector<Fiber*> g_dead;
static KCpu* g_cpu = nullptr;
static constexpr size_t kFiberStack = 4u << 20;

static void reap() {
    for (auto it = g_dead.begin(); it != g_dead.end();) {
        if (*it != g_cur) { munmap((*it)->stack, (*it)->size); delete *it; it = g_dead.erase(it); }
        else ++it;
    }
}

[[noreturn]] static void fiber_main() {
    KCpu* c = g_cpu;
    // guest frame written by the game's task-create routine: pushad, pushfd, entry, exit handler, arg
    c->edi = kpop(c); c->esi = kpop(c); c->ebp = kpop(c); kpop(c);
    c->ebx = kpop(c); c->edx = kpop(c); c->ecx = kpop(c); c->eax = kpop(c);
    kpop(c);                         // eflags
    uint32_t entry = kpop(c);        // "ret" into the entry point; [esp] = exit handler
    kiln_jump(c, entry);
    // entry returned: its ret popped the exit-handler address, so continue there
    kiln_jump(c, g_tc.exit_handler);
    fatal("guest task %08X exit handler returned", g_cur->task);
}

static Fiber* new_fiber(uint32_t task) {
    Fiber* f = new Fiber();
    f->task = task;
    f->size = kFiberStack;
    f->stack = (uint8_t*)mmap(nullptr, f->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (f->stack == MAP_FAILED) fatal("cannot allocate fiber stack");
    uintptr_t top = ((uintptr_t)(f->stack + f->size)) & ~(uintptr_t)15;
#if defined(__x86_64__)
    // layout popped by kiln_ctx_switch: [mxcsr|fcw][r15][r14][r13][r12][rbx][rbp][ret]
    uint64_t* s = (uint64_t*)top;
    *--s = 0;                          // keeps fiber_main's stack 16-byte aligned on entry
    *--s = (uint64_t)&fiber_main;      // ret
    for (int k = 0; k < 6; ++k) *--s = 0;
    *--s = (uint64_t)0x037F00001F80ull; // mxcsr (low) + fcw (high dword)
    f->sp = s;
#else
    uint64_t* s = (uint64_t*)(top - 176);
    memset(s, 0, 176);
    s[11] = (uint64_t)&fiber_main;     // x30 (lr)
    f->sp = s;
#endif
    return f;
}

// Switch the host to the fiber of `task`; the guest esp has already been set to the task's frame.
static void switch_to(KCpu* c, uint32_t task, bool keep_current) {
    Fiber* target = nullptr;
    auto it = g_by_task.find(task);
    if (it != g_by_task.end() && it->second != g_cur && it->second->guest_sp == c->esp) target = it->second;
    if (!target) {
        // first run, or the task was re-created: start a new host stack at the guest frame
        if (it != g_by_task.end() && it->second != g_cur) g_dead.push_back(it->second);
        target = new_fiber(task);
        g_by_task[task] = target;
    }
    Fiber* me = g_cur;
    if (!keep_current && me != &g_root) {
        g_dead.push_back(me);
        for (auto jt = g_by_task.begin(); jt != g_by_task.end();)
            if (jt->second == me) jt = g_by_task.erase(jt); else ++jt;
    }
    g_cur = target;
    static void* discard;
    kiln_ctx_switch(keep_current ? &me->sp : &discard, target->sp);
    // resumed: g_cur is us again
    reap();
}

// --- HLE entry points (named in the game config) ---

// yield: pushfd; pushad; cur->sp = esp; schedule(); esp = cur->sp; popad; popfd; ret
extern "C" void kiln_hle_task_yield(KCpu* c) {
    uint32_t cur = rd32(g_tc.current_task_ptr);
    if (!cur) { c->esp += 4; return; }
    uint32_t esp0 = c->esp;
    kpush(c, 0x202);
    kpush(c, c->eax); kpush(c, c->ecx); kpush(c, c->edx); kpush(c, c->ebx);
    kpush(c, esp0 - 4); kpush(c, c->ebp); kpush(c, c->esi); kpush(c, c->edi);
    wr32(cur + g_tc.sp_offset, c->esp);
    g_by_task[cur] = g_cur;
    g_cur->task = cur;
    g_cur->guest_sp = c->esp;
    kpush(c, KRET_MAGIC);
    kiln_call(c, g_tc.scheduler);
    uint32_t next = rd32(g_tc.current_task_ptr);
    c->esp = rd32(next + g_tc.sp_offset);
    if (next != cur) {
        switch_to(c, next, true);
        // back in our task: whoever switched here loaded our guest esp
    }
    c->edi = kpop(c); c->esi = kpop(c); c->ebp = kpop(c); kpop(c);
    c->ebx = kpop(c); c->edx = kpop(c); c->ecx = kpop(c); c->eax = kpop(c);
    kpop(c); // eflags
    c->esp += 4; // ret
}

// resume current task without saving the caller: esp = cur->sp; popad; popfd; ret
extern "C" void kiln_hle_task_resume(KCpu* c) {
    uint32_t cur = rd32(g_tc.current_task_ptr);
    c->esp = rd32(cur + g_tc.sp_offset);
    if (g_by_task.count(cur) && g_by_task[cur] == g_cur && g_cur->guest_sp == c->esp) {
        // resuming ourselves at our own saved frame: behave like the tail of yield
        c->edi = kpop(c); c->esi = kpop(c); c->ebp = kpop(c); kpop(c);
        c->ebx = kpop(c); c->edx = kpop(c); c->ecx = kpop(c); c->eax = kpop(c);
        kpop(c);
        c->esp += 4;
        return;
    }
    switch_to(c, cur, false);
    fatal("resumed an abandoned task context");
}

void tasks_configure(uint32_t current_ptr, uint32_t sp_offset, uint32_t scheduler, uint32_t exit_handler, KCpu* cpu) {
    g_tc.current_task_ptr = current_ptr;
    g_tc.sp_offset = sp_offset;
    g_tc.scheduler = scheduler;
    g_tc.exit_handler = exit_handler;
    g_cpu = cpu;
}

} // namespace krt
