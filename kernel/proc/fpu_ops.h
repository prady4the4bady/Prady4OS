/* kernel/proc/fpu_ops.h — the four instructions that save and load the FPU state (DDR-1250 Amendment 2).
 *
 * The 64-bit forms: the others cut the x87 instruction and data pointers to 32 bits. In a header of their own so
 * that tools/ci/fpuptr.c can run exactly these on a real processor; QEMU does not have the pointers. */
#ifndef FPU_OPS_H
#define FPU_OPS_H

static inline void fpu_op_fxsave(void *area) {
    __asm__ volatile("fxsave64 (%0)" :: "r"(area) : "memory");
}
static inline void fpu_op_fxrstor(const void *area) {
    __asm__ volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
}
/* EDX:EAX is the requested-feature bitmap; -1 means "everything XCR0 enables".
 * XSAVE writes XSTATE_BV so XRSTOR knows what is present. */
static inline void fpu_op_xsave(void *area) {
    __asm__ volatile("xsave64 (%0)" :: "r"(area), "a"(0xFFFFFFFFu), "d"(0xFFFFFFFFu) : "memory");
}
static inline void fpu_op_xrstor(const void *area) {
    __asm__ volatile("xrstor64 (%0)" :: "r"(area), "a"(0xFFFFFFFFu), "d"(0xFFFFFFFFu) : "memory");
}

#endif
