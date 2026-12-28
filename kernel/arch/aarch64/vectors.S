/* kernel/arch/aarch64/vectors.S: the sixteen ways into the kernel (DDR-1260 P3 5.3, P4 6.2). */

#define FRAME 304                                /* struct regs, arch_regs.h */

    .macro entry kind, to
    .balign 128
    sub     sp, sp, #FRAME
    stp     x0, x1, [sp]
    mov     x1, #\kind
    b       \to
    .endm

    .section .text.vectors, "ax"
    .balign 2048
    .globl  arm_vectors
arm_vectors:
    entry 0, from_kernel
    entry 1, from_kernel
    entry 2, from_kernel
    entry 3, from_kernel
    entry 4, from_kernel
    entry 5, from_kernel
    entry 6, from_kernel
    entry 7, from_kernel
    entry 8, from_program
    entry 9, from_program
    entry 10, from_program
    entry 11, from_program
    entry 12, from_program
    entry 13, from_program
    entry 14, from_program
    entry 15, from_program

    .macro store
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    .endm

    .macro load from
    ldp     x2, x3, [\from, #16]
    ldp     x4, x5, [\from, #32]
    ldp     x6, x7, [\from, #48]
    ldp     x8, x9, [\from, #64]
    ldp     x10, x11, [\from, #80]
    ldp     x12, x13, [\from, #96]
    ldp     x14, x15, [\from, #112]
    ldp     x16, x17, [\from, #128]
    ldp     x18, x19, [\from, #144]
    ldp     x20, x21, [\from, #160]
    ldp     x22, x23, [\from, #176]
    ldp     x24, x25, [\from, #192]
    ldp     x26, x27, [\from, #208]
    ldp     x28, x29, [\from, #224]
    ldr     x30, [\from, #240]
    .endm

    .balign 4
from_kernel:
    store
    add     x2, sp, #FRAME               /* the stack before the trap */
    stp     x30, x2, [sp, #240]
    mrs     x2, elr_el1
    mrs     x3, spsr_el1
    stp     x2, x3, [sp, #256]
    mov     x0, sp
    bl      arm_trap
    ldp     x2, x3, [sp, #256]
    msr     elr_el1, x2
    msr     spsr_el1, x3
    load    sp
    ldp     x0, x1, [sp]
    add     sp, sp, #FRAME
    eret

    /* SP_EL0 has the program's stack: it goes into the frame, the current thread takes its place.
     * Interrupts stay off until the C code allows them. */
from_program:
    store
    mrs     x2, sp_el0
    stp     x30, x2, [sp, #240]
    mrs     x2, elr_el1
    mrs     x3, spsr_el1
    stp     x2, x3, [sp, #256]
    mrs     x2, tpidr_el1
    ldr     x2, [x2, #8]                 /* percpu->current */
    msr     sp_el0, x2
    mov     x29, #0                      /* a backtrace ends here */
    mov     x30, #0
    mov     x0, sp
    bl      arm_user_trap
    mov     x0, sp

    /* void signal_sigreturn(struct regs *): on with the program from these registers. The kernel
     * stack is left empty, whatever was on it. */
    .globl  signal_sigreturn
signal_sigreturn:
    msr     daifset, #15
    mrs     x1, tpidr_el1
    ldr     x1, [x1, #16]                /* percpu->kstack_top */
    ldp     x2, x3, [x0, #248]           /* sp, pc */
    msr     sp_el0, x2
    msr     elr_el1, x3
    ldr     x2, [x0, #264]
    and     x2, x2, #0xF0000000          /* N, Z, C, V are the program's; the rest is EL0, interrupts on */
    msr     spsr_el1, x2
    mov     sp, x1
    load    x0
    ldp     x0, x1, [x0]
    eret
