/* PocketKiln - runs one x86-64 instruction on the real CPU with a given register state (kiln-fuzz64).
 * State layout: r[16] at 0, rflags at 128, xmm[16] at 136, mxcsr at 392.
 * void k64n_run(State* s, void* code): code is the instruction followed by a jump to k64n_back. */
    .intel_syntax noprefix
    .text
    .globl k64n_run
    .globl k64n_back
k64n_run:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov [rip + g_state], rdi
    mov [rip + g_code], rsi
    mov [rip + g_host_rsp], rsp
    movdqu xmm0, [rdi + 136]
    movdqu xmm1, [rdi + 152]
    movdqu xmm2, [rdi + 168]
    movdqu xmm3, [rdi + 184]
    movdqu xmm4, [rdi + 200]
    movdqu xmm5, [rdi + 216]
    movdqu xmm6, [rdi + 232]
    movdqu xmm7, [rdi + 248]
    movdqu xmm8, [rdi + 264]
    movdqu xmm9, [rdi + 280]
    movdqu xmm10, [rdi + 296]
    movdqu xmm11, [rdi + 312]
    movdqu xmm12, [rdi + 328]
    movdqu xmm13, [rdi + 344]
    movdqu xmm14, [rdi + 360]
    movdqu xmm15, [rdi + 376]
    ldmxcsr [rdi + 392]
    push qword ptr [rdi + 128]
    popfq
    mov rax, [rdi + 0]
    mov rcx, [rdi + 8]
    mov rdx, [rdi + 16]
    mov rbx, [rdi + 24]
    mov rbp, [rdi + 40]
    mov rsi, [rdi + 48]
    mov r8, [rdi + 64]
    mov r9, [rdi + 72]
    mov r10, [rdi + 80]
    mov r11, [rdi + 88]
    mov r12, [rdi + 96]
    mov r13, [rdi + 104]
    mov r14, [rdi + 112]
    mov r15, [rdi + 120]
    mov rsp, [rdi + 32]
    mov rdi, [rdi + 56]
    jmp qword ptr [rip + g_code]

k64n_back:
    mov [rip + g_tmp], rax
    mov rax, [rip + g_state]
    mov [rax + 8], rcx
    mov [rax + 16], rdx
    mov [rax + 24], rbx
    mov [rax + 32], rsp
    mov [rax + 40], rbp
    mov [rax + 48], rsi
    mov [rax + 56], rdi
    mov [rax + 64], r8
    mov [rax + 72], r9
    mov [rax + 80], r10
    mov [rax + 88], r11
    mov [rax + 96], r12
    mov [rax + 104], r13
    mov [rax + 112], r14
    mov [rax + 120], r15
    mov rcx, [rip + g_tmp]
    mov [rax + 0], rcx
    mov rsp, [rip + g_host_rsp]
    pushfq
    pop rcx
    mov [rax + 128], rcx
    movdqu [rax + 136], xmm0
    movdqu [rax + 152], xmm1
    movdqu [rax + 168], xmm2
    movdqu [rax + 184], xmm3
    movdqu [rax + 200], xmm4
    movdqu [rax + 216], xmm5
    movdqu [rax + 232], xmm6
    movdqu [rax + 248], xmm7
    movdqu [rax + 264], xmm8
    movdqu [rax + 280], xmm9
    movdqu [rax + 296], xmm10
    movdqu [rax + 312], xmm11
    movdqu [rax + 328], xmm12
    movdqu [rax + 344], xmm13
    movdqu [rax + 360], xmm14
    movdqu [rax + 376], xmm15
    stmxcsr [rax + 392]
    mov eax, 0x1F80
    mov [rip + g_tmp], rax
    ldmxcsr [rip + g_tmp]
    cld
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret

    .data
    .balign 8
g_state: .quad 0
g_code: .quad 0
g_host_rsp: .quad 0
g_tmp: .quad 0
    .section .note.GNU-stack,"",@progbits
