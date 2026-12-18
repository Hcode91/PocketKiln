/* PocketKiln - runs one x86-64 instruction on the real CPU with a given register state (kiln-fuzz64).
 * State layout: r[16] at 0, rflags at 128, xmm[16] at 136, mxcsr at 392, upper ymm halves[16] at 400.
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
    vinserti128 ymm0, ymm0, [rdi + 400], 1
    movdqu xmm1, [rdi + 152]
    vinserti128 ymm1, ymm1, [rdi + 416], 1
    movdqu xmm2, [rdi + 168]
    vinserti128 ymm2, ymm2, [rdi + 432], 1
    movdqu xmm3, [rdi + 184]
    vinserti128 ymm3, ymm3, [rdi + 448], 1
    movdqu xmm4, [rdi + 200]
    vinserti128 ymm4, ymm4, [rdi + 464], 1
    movdqu xmm5, [rdi + 216]
    vinserti128 ymm5, ymm5, [rdi + 480], 1
    movdqu xmm6, [rdi + 232]
    vinserti128 ymm6, ymm6, [rdi + 496], 1
    movdqu xmm7, [rdi + 248]
    vinserti128 ymm7, ymm7, [rdi + 512], 1
    movdqu xmm8, [rdi + 264]
    vinserti128 ymm8, ymm8, [rdi + 528], 1
    movdqu xmm9, [rdi + 280]
    vinserti128 ymm9, ymm9, [rdi + 544], 1
    movdqu xmm10, [rdi + 296]
    vinserti128 ymm10, ymm10, [rdi + 560], 1
    movdqu xmm11, [rdi + 312]
    vinserti128 ymm11, ymm11, [rdi + 576], 1
    movdqu xmm12, [rdi + 328]
    vinserti128 ymm12, ymm12, [rdi + 592], 1
    movdqu xmm13, [rdi + 344]
    vinserti128 ymm13, ymm13, [rdi + 608], 1
    movdqu xmm14, [rdi + 360]
    vinserti128 ymm14, ymm14, [rdi + 624], 1
    movdqu xmm15, [rdi + 376]
    vinserti128 ymm15, ymm15, [rdi + 640], 1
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
    vextracti128 [rax + 400], ymm0, 1
    movdqu [rax + 152], xmm1
    vextracti128 [rax + 416], ymm1, 1
    movdqu [rax + 168], xmm2
    vextracti128 [rax + 432], ymm2, 1
    movdqu [rax + 184], xmm3
    vextracti128 [rax + 448], ymm3, 1
    movdqu [rax + 200], xmm4
    vextracti128 [rax + 464], ymm4, 1
    movdqu [rax + 216], xmm5
    vextracti128 [rax + 480], ymm5, 1
    movdqu [rax + 232], xmm6
    vextracti128 [rax + 496], ymm6, 1
    movdqu [rax + 248], xmm7
    vextracti128 [rax + 512], ymm7, 1
    movdqu [rax + 264], xmm8
    vextracti128 [rax + 528], ymm8, 1
    movdqu [rax + 280], xmm9
    vextracti128 [rax + 544], ymm9, 1
    movdqu [rax + 296], xmm10
    vextracti128 [rax + 560], ymm10, 1
    movdqu [rax + 312], xmm11
    vextracti128 [rax + 576], ymm11, 1
    movdqu [rax + 328], xmm12
    vextracti128 [rax + 592], ymm12, 1
    movdqu [rax + 344], xmm13
    vextracti128 [rax + 608], ymm13, 1
    movdqu [rax + 360], xmm14
    vextracti128 [rax + 624], ymm14, 1
    movdqu [rax + 376], xmm15
    vextracti128 [rax + 640], ymm15, 1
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
