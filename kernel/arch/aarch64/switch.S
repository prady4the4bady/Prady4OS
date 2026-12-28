/* kernel/arch/aarch64/switch.S: thread switch, program start, floating point and the copy between
 * the kernel and a program (DDR-1260 P4, 6.2). */
    .arch_extension fp
    .arch_extension simd

    .text

    /* void context_switch(uint64_t *save_sp, uint64_t load_sp). arch_thread.h builds the first frame. */
    .globl  context_switch
context_switch:
    sub     sp, sp, #112
    stp     x19, x20, [sp]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    mrs     x2, daif
    stp     x2, xzr, [sp, #96]
    mov     x2, sp
    str     x2, [x0]
    mov     sp, x1
    ldp     x19, x20, [sp]
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    ldr     x2, [sp, #96]
    add     sp, sp, #112
    msr     daif, x2
    ret

    /* void enter_user_mode(uint64_t pc, uint64_t sp, uint64_t arg) */
    .globl  enter_user_mode
enter_user_mode:
    msr     daifset, #15
    mrs     x3, tpidr_el1
    ldr     x3, [x3, #16]                /* percpu->kstack_top */
    mov     sp, x3
    msr     elr_el1, x0
    msr     sp_el0, x1
    msr     spsr_el1, xzr                /* EL0, interrupts on */
    mov     x0, x2
    .irp    n, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30
    mov     x\n, #0
    .endr
    eret

    /* void arch_fp_save(void *area), void arch_fp_load(const void *area) */
    .globl  arch_fp_save
arch_fp_save:
    stp     q0, q1, [x0]
    stp     q2, q3, [x0, #32]
    stp     q4, q5, [x0, #64]
    stp     q6, q7, [x0, #96]
    stp     q8, q9, [x0, #128]
    stp     q10, q11, [x0, #160]
    stp     q12, q13, [x0, #192]
    stp     q14, q15, [x0, #224]
    stp     q16, q17, [x0, #256]
    stp     q18, q19, [x0, #288]
    stp     q20, q21, [x0, #320]
    stp     q22, q23, [x0, #352]
    stp     q24, q25, [x0, #384]
    stp     q26, q27, [x0, #416]
    stp     q28, q29, [x0, #448]
    stp     q30, q31, [x0, #480]
    mrs     x1, fpcr
    mrs     x2, fpsr
    str     x1, [x0, #512]
    str     x2, [x0, #520]
    ret

    .globl  arch_fp_load
arch_fp_load:
    ldp     q0, q1, [x0]
    ldp     q2, q3, [x0, #32]
    ldp     q4, q5, [x0, #64]
    ldp     q6, q7, [x0, #96]
    ldp     q8, q9, [x0, #128]
    ldp     q10, q11, [x0, #160]
    ldp     q12, q13, [x0, #192]
    ldp     q14, q15, [x0, #224]
    ldp     q16, q17, [x0, #256]
    ldp     q18, q19, [x0, #288]
    ldp     q20, q21, [x0, #320]
    ldp     q22, q23, [x0, #352]
    ldp     q24, q25, [x0, #384]
    ldp     q26, q27, [x0, #416]
    ldp     q28, q29, [x0, #448]
    ldp     q30, q31, [x0, #480]
    ldr     x1, [x0, #512]
    ldr     x2, [x0, #520]
    msr     fpcr, x1
    msr     fpsr, x2
    ret

    /* long uaccess_copy(void *dst, const void *src, uint64_t n): 0 or -EFAULT.
     *
     * Exactly one side is a program's address (512 GiB to 128 TiB; the kernel's memory is far
     * below). That side is read or written with the instructions that have the program's rights, so
     * a wrong address there cannot reach the kernel's memory. */
    .globl  uaccess_copy
    .globl  uaccess_copy_insn
    .globl  uaccess_copy_insn_end
    .globl  uaccess_copy_fault
uaccess_copy:
    mov     x5, #0x8000000000
    sub     x3, x0, x5                   /* below 0x7F8000000000: the destination is a program's */
    sub     x4, x1, x5
    mov     x5, #0x7F8000000000
    cmp     x3, x5
    cset    w3, lo
    cmp     x4, x5
    cset    w4, lo
    cmp     w3, w4
    b.eq    uaccess_copy_fault           /* both or none */
    orr     x5, x0, x1
    cbnz    w3, .Lto_byte_or_word
uaccess_copy_insn:
    tst     x5, #7
    b.ne    .Lfrom_bytes
.Lfrom_words:
    cmp     x2, #8
    b.lo    .Lfrom_bytes
    ldtr    x6, [x1]
    str     x6, [x0], #8
    add     x1, x1, #8
    sub     x2, x2, #8
    b       .Lfrom_words
.Lfrom_bytes:
    cbz     x2, .Ldone
    ldtrb   w6, [x1]
    strb    w6, [x0], #1
    add     x1, x1, #1
    sub     x2, x2, #1
    b       .Lfrom_bytes
.Lto_byte_or_word:
    tst     x5, #7
    b.ne    .Lto_bytes
.Lto_words:
    cmp     x2, #8
    b.lo    .Lto_bytes
    ldr     x6, [x1], #8
    sttr    x6, [x0]
    add     x0, x0, #8
    sub     x2, x2, #8
    b       .Lto_words
.Lto_bytes:
    cbz     x2, .Ldone
    ldrb    w6, [x1], #1
    sttrb   w6, [x0]
    add     x0, x0, #1
    sub     x2, x2, #1
    b       .Lto_bytes
uaccess_copy_insn_end:
.Ldone:
    mov     x0, #0
    ret
uaccess_copy_fault:
    mov     x0, #-14                     /* -EFAULT */
    ret
