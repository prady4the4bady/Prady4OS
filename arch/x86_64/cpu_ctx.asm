; arch/x86_64/cpu_ctx.asm -- DDR-1243: save a CPU's state before a suspend, load
; it when the trampoline (ap_boot.asm) has brought the CPU back to long mode.
; The offsets are struct cpu_ctx's (kernel/power/cpu_ctx.h).

BITS 64

CTX_SIZE equ 304

extern g_cpu_ctx

section .text
global cpu_ctx_save
global cpu_wake

; int cpu_ctx_save(struct cpu_ctx *c)
cpu_ctx_save:
    mov [rdi + 0],  rbx
    mov [rdi + 8],  rbp
    mov [rdi + 16], r12
    mov [rdi + 24], r13
    mov [rdi + 32], r14
    mov [rdi + 40], r15
    lea rax, [rsp + 8]              ; as after the return
    mov [rdi + 48], rax
    mov rax, [rsp]
    mov [rdi + 56], rax
    mov rax, cr0
    mov [rdi + 64], rax
    mov rax, cr3
    mov [rdi + 72], rax
    sgdt [rdi + 96]
    sidt [rdi + 112]
    xor eax, eax
    str ax
    mov [rdi + 128], rax
    mov qword [rdi + 88], 0
    mov rax, cr4
    mov [rdi + 80], rax
    bt  eax, 18                     ; CR4.OSXSAVE
    jnc .out
    xor ecx, ecx
    xgetbv
    mov [rdi + 88], eax
    mov [rdi + 92], edx
.out:
    xor eax, eax
    ret

; Interrupts are off, the page tables are the kernel's, and the stack is one that
; nobody else uses now. EDI: the CPU's index.
cpu_wake:
    imul rdi, rdi, CTX_SIZE
    lea rax, [rel g_cpu_ctx]
    add rdi, rax

    lgdt [rdi + 96]
    lidt [rdi + 112]
    mov eax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    push qword 0x08
    lea rax, [rel .cs]
    push rax
    o64 retf
.cs:
    lea rsi, [rdi + 144]            ; after fs and gs: their bases are among them
    mov r8, [rdi + 136]
.msr:
    test r8, r8
    jz  .regs
    mov ecx, [rsi]
    mov eax, [rsi + 8]
    mov edx, [rsi + 12]
    wrmsr
    add rsi, 16
    dec r8
    jmp .msr
.regs:
    mov rax, [rdi + 72]
    mov cr3, rax
    mov rax, [rdi + 80]
    mov cr4, rax
    mov rax, [rdi + 64]
    mov cr0, rax
    mov eax, [rdi + 88]
    mov edx, [rdi + 92]
    test eax, eax
    jz  .tr
    xor ecx, ecx
    xsetbv
.tr:
    mov rcx, [rdi + 128]
    mov rax, [rdi + 98]             ; the GDT's address
    and byte [rax + rcx + 5], 0xFD  ; it still says "busy"
    ltr cx

    mov rbx, [rdi + 0]
    mov rbp, [rdi + 8]
    mov r12, [rdi + 16]
    mov r13, [rdi + 24]
    mov r14, [rdi + 32]
    mov r15, [rdi + 40]
    mov rsp, [rdi + 48]
    mov eax, 1
    jmp [rdi + 56]
