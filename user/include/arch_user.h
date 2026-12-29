/* user/include/arch_user.h: the few instructions that user/porttest.c needs (DDR-1260 P4, 6.4).
 * x86-64 has these checks in its own gates. */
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

#elif defined(__riscv)

static inline long sys6(long n, long a, long b, long c, long d, long e, long f) {
    register long a7 __asm__("a7") = n;
    register long a0 __asm__("a0") = a;
    register long a1 __asm__("a1") = b;
    register long a2 __asm__("a2") = c;
    register long a3 __asm__("a3") = d;
    register long a4 __asm__("a4") = e;
    register long a5 __asm__("a5") = f;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7), "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5) : "memory");
    return a0;
}

static inline unsigned long counter(void) {
    unsigned long v;
    __asm__ volatile("fence; rdtime %0" : "=r"(v));
    return v;
}
/* No instruction tells it; this is the counter of QEMU's `virt` machine, and arm S9 compares it
 * with the kernel's clock. */
static inline unsigned long counter_rate(void) { return 10000000; }
static inline unsigned long thread_pointer(void) {
    unsigned long v;
    __asm__ volatile("mv %0, tp" : "=r"(v));
    return v;
}
static inline void privileged(void) {                     /* may only run in the kernel */
    unsigned long v;
    __asm__ volatile("csrr %0, satp" : "=r"(v));
}
#define KERNEL_TEXT 0x80200000ul                          /* kernel/arch/riscv64/kernel.ld */

long regs_call(long n, long *result);                     /* these three: see above */
long regs_wait(volatile int *flag);
long fp_hold(unsigned long seed, unsigned long until);

/* Every register but zero, sp, tp, and the two the checks need themselves. */
#define ALL_REGS "1,3,5,6,7,8,9,11,12,13,14,15,16,18,19,20,21,22,23,24,25,26,27,28,29,30,31"
#define FP_REGS "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31"
__asm__(
"    .macro keep\n"
"    addi    sp, sp, -144\n"
"    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11\n"
"    sd      s\\n, 8*\\n(sp)\n"
"    .endr\n"
"    sd      ra, 96(sp)\n"
"    sd      gp, 104(sp)\n"
"    sd      a1, 112(sp)\n"
"    .endm\n"
"    .macro give\n"
"    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11\n"
"    ld      s\\n, 8*\\n(sp)\n"
"    .endr\n"
"    ld      ra, 96(sp)\n"
"    ld      gp, 104(sp)\n"
"    addi    sp, sp, 144\n"
"    ret\n"
"    .endm\n"
"    .text\n"
"    .globl  _start\n"
"_start:\n"
"    li      s0, 0\n"
"    li      ra, 0\n"
"    mv      a0, sp\n"                                   /* the arguments */
"    j       program\n"
"    .globl  regs_call\n"
"regs_call:\n"
"    keep\n"
"    mv      a7, a0\n"
"    sd      a7, 128(sp)\n"
"    .irp n, " ALL_REGS "\n"
"    li      x\\n, 0x5100 + \\n\n"
"    .endr\n"
"    ecall\n"
"    sd      a0, 120(sp)\n"
"    .irp n, " ALL_REGS "\n"
"    li      a0, 0x5100 + \\n\n"
"    bne     x\\n, a0, 1f\n"
"    .endr\n"
"    ld      a0, 128(sp)\n"                              /* and the number of the call */
"    bne     a7, a0, 1f\n"
"    ld      a1, 112(sp)\n"
"    ld      a2, 120(sp)\n"
"    sd      a2, 0(a1)\n"
"    li      a0, 1\n"
"    give\n"
"1:  li      a0, 0\n"
"    give\n"
"    .globl  regs_wait\n"
"regs_wait:\n"
"    keep\n"
"    sd      a0, 120(sp)\n"
"    .irp n, " ALL_REGS "\n"
"    li      x\\n, 0x6200 + \\n\n"
"    .endr\n"
"    li      a7, 1\n"
"    sw      a7, 12(a0)\n"                               /* flag[3]: now the signal may come */
"2:  lw      a7, 0(a0)\n"
"    beqz    a7, 2b\n"
"    ld      a7, 120(sp)\n"
"    bne     a0, a7, 1f\n"
"    .irp n, " ALL_REGS "\n"
"    li      a7, 0x6200 + \\n\n"
"    bne     x\\n, a7, 1f\n"
"    .endr\n"
"    li      a0, 1\n"
"    give\n"
"1:  li      a0, 0\n"
"    give\n"
"    .globl  fp_hold\n"
"fp_hold:\n"
"    addi    sp, sp, -96\n"                               /* fs0 to fs11 are the caller's */
"    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11\n"
"    fsd     fs\\n, 8*\\n(sp)\n"
"    .endr\n"
"    frcsr   a7\n"
"    .irp n, " FP_REGS "\n"
"    addi    a2, a0, \\n\n"
"    fmv.d.x f\\n, a2\n"
"    .endr\n"
"    srli    a3, a0, 22\n"                                /* the rounding mode, from the seed */
"    andi    a3, a3, 3\n"
"    slli    a3, a3, 5\n"
"    andi    a4, a0, 0x1F\n"                              /* the exceptions seen so far */
"    or      a3, a3, a4\n"
"    fscsr   a3\n"
"3:  rdtime  a2\n"
"    bltu    a2, a1, 3b\n"
"    li      a5, 0\n"
"    .irp n, " FP_REGS "\n"
"    addi    a2, a0, \\n\n"
"    fmv.x.d a6, f\\n\n"
"    xor     a6, a6, a2\n"
"    or      a5, a5, a6\n"
"    .endr\n"
"    frcsr   a6\n"
"    xor     a6, a6, a3\n"
"    or      a5, a5, a6\n"
"    fscsr   a7\n"
"    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11\n"
"    fld     fs\\n, 8*\\n(sp)\n"
"    .endr\n"
"    addi    sp, sp, 96\n"
"    seqz    a0, a5\n"
"    ret\n");

#else
#error "user/porttest.c does not know this processor"
#endif

#endif
