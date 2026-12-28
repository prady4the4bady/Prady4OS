/* user/include/arch_user.h: the few instructions that user/porttest.c needs (DDR-1260 P4, 6.4).
 * x86-64 has these checks in its own gates; RISC-V comes with P6. */
#ifndef PRADYOS_ARCH_USER_H
#define PRADYOS_ARCH_USER_H

#if defined(__aarch64__)

static inline long sys6(long n, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
    return x0;
}

static inline unsigned long counter(void) {
    unsigned long v;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
    return v;
}
static inline unsigned long counter_rate(void) {
    unsigned long v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}
static inline unsigned long thread_pointer(void) {
    unsigned long v;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
    return v;
}
static inline void privileged(void) {                     /* may only run in the kernel */
    unsigned long v;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(v));
}
#define KERNEL_TEXT 0x40200000ul                          /* kernel/arch/aarch64/kernel.ld */

/* long regs_call(long n, long *result): 1 if every register is the same after system call n.
 * long regs_wait(volatile int *flag): 1 if every register is the same when a signal's handler,
 * which came in between, has set *flag. It sets flag[3] when the registers are loaded. */
long regs_call(long n, long *result);
long regs_wait(volatile int *flag);
/* long fp_hold(unsigned long seed, unsigned long until): fills the floating-point registers, waits
 * without a system call until the counter passes `until`, 1 if all have their value still. */
long fp_hold(unsigned long seed, unsigned long until);

#define ALL_REGS "9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30"
__asm__(
"    .arch_extension fp\n"
"    .arch_extension simd\n"
"    .macro keep\n"
"    sub     sp, sp, #112\n"
"    stp     x19, x20, [sp]\n"
"    stp     x21, x22, [sp, #16]\n"
"    stp     x23, x24, [sp, #32]\n"
"    stp     x25, x26, [sp, #48]\n"
"    stp     x27, x28, [sp, #64]\n"
"    stp     x29, x30, [sp, #80]\n"
"    str     x1, [sp, #96]\n"
"    .endm\n"
"    .macro give\n"
"    ldp     x19, x20, [sp]\n"
"    ldp     x21, x22, [sp, #16]\n"
"    ldp     x23, x24, [sp, #32]\n"
"    ldp     x25, x26, [sp, #48]\n"
"    ldp     x27, x28, [sp, #64]\n"
"    ldp     x29, x30, [sp, #80]\n"
"    add     sp, sp, #112\n"
"    ret\n"
"    .endm\n"
"    .text\n"
"    .globl  _start\n"
"_start:\n"
"    mov     x29, #0\n"
"    mov     x30, #0\n"
"    mov     x0, sp\n"                                   /* the arguments */
"    b       program\n"
"    .globl  regs_call\n"
"regs_call:\n"
"    keep\n"
"    mov     x8, x0\n"
"    .irp n, 1,2,3,4,5,6,7," ALL_REGS "\n"
"    mov     x\\n, #(0x5100 + \\n)\n"
"    .endr\n"
"    cmp     xzr, xzr\n"                                  /* Z and C set, N and V clear */
"    svc     #0\n"
"    b.ne    1f\n"
"    b.cc    1f\n"
"    b.mi    1f\n"
"    b.vs    1f\n"
"    str     x0, [sp, #104]\n"
"    .irp n, 1,2,3,4,5,6,7," ALL_REGS "\n"
"    mov     x0, #(0x5100 + \\n)\n"
"    cmp     x\\n, x0\n"
"    b.ne    1f\n"
"    .endr\n"
"    ldp     x1, x2, [sp, #96]\n"
"    str     x2, [x1]\n"
"    mov     x0, #1\n"
"    give\n"
"1:  mov     x0, #0\n"
"    give\n"
"    .globl  regs_wait\n"
"regs_wait:\n"
"    keep\n"
"    str     x0, [sp, #104]\n"
"    .irp n, 2,3,4,5,6,7,8," ALL_REGS "\n"
"    mov     x\\n, #(0x6200 + \\n)\n"
"    .endr\n"
"    cmp     xzr, xzr\n"
"    mov     w1, #1\n"
"    str     w1, [x0, #12]\n"                            /* flag[3]: now the signal may come */
"2:  ldr     w1, [x0]\n"
"    cbz     w1, 2b\n"
"    b.ne    1f\n"
"    b.cc    1f\n"
"    b.mi    1f\n"
"    b.vs    1f\n"
"    ldr     x1, [sp, #104]\n"
"    cmp     x0, x1\n"
"    b.ne    1f\n"
"    .irp n, 2,3,4,5,6,7,8," ALL_REGS "\n"
"    mov     x1, #(0x6200 + \\n)\n"
"    cmp     x\\n, x1\n"
"    b.ne    1f\n"
"    .endr\n"
"    mov     x0, #1\n"
"    give\n"
"1:  mov     x0, #0\n"
"    give\n"
"    .globl  fp_hold\n"
"fp_hold:\n"
"    sub     sp, sp, #64\n"                               /* q8 to q15: the lower half is the caller's */
"    stp     d8, d9, [sp]\n"
"    stp     d10, d11, [sp, #16]\n"
"    stp     d12, d13, [sp, #32]\n"
"    stp     d14, d15, [sp, #48]\n"
"    mrs     x7, fpcr\n"
"    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
"    add     x2, x0, #\\n\n"
"    dup     v\\n\\().2d, x2\n"
"    .endr\n"
"    and     x3, x0, #0xC00000\n"                         /* the rounding mode, from the seed */
"    msr     fpcr, x3\n"
"    and     x4, x0, #0x1F\n"                             /* the exceptions seen so far */
"    msr     fpsr, x4\n"
"3:  isb\n"
"    mrs     x2, cntvct_el0\n"
"    cmp     x2, x1\n"
"    b.lo    3b\n"
"    mov     x5, #0\n"
"    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
"    add     x2, x0, #\\n\n"
"    mov     x6, v\\n\\().d[0]\n"
"    eor     x6, x6, x2\n"
"    orr     x5, x5, x6\n"
"    mov     x6, v\\n\\().d[1]\n"
"    eor     x6, x6, x2\n"
"    orr     x5, x5, x6\n"
"    .endr\n"
"    mrs     x6, fpcr\n"
"    eor     x6, x6, x3\n"
"    orr     x5, x5, x6\n"
"    mrs     x6, fpsr\n"
"    eor     x6, x6, x4\n"
"    orr     x5, x5, x6\n"
"    msr     fpcr, x7\n"
"    ldp     d8, d9, [sp]\n"
"    ldp     d10, d11, [sp, #16]\n"
"    ldp     d12, d13, [sp, #32]\n"
"    ldp     d14, d15, [sp, #48]\n"
"    add     sp, sp, #64\n"
"    cmp     x5, #0\n"
"    cset    x0, eq\n"
"    ret\n");

#else
#error "user/porttest.c does not know this processor"
#endif

#endif
