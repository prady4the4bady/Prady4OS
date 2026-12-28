/* kernel/arch/riscv64/arch_regs.h: see kernel/arch/aarch64/arch_regs.h. The entry code that fills
 * it comes with P6 (DDR-1260). */
#pragma once
#include <stdint.h>

struct regs {
    uint64_t x[32];              /* x[0] is always zero */
    uint64_t pc, status;
    uint64_t vector, err_code;   /* the number of a system call; 1: a system call */
    uint64_t arg0, pad;          /* a0 before the result replaced it */
};
struct usnap { struct regs r; };

#define REG_RET(r)        ((r)->x[10])
#define REG_PC(r)         ((r)->pc)
#define REG_SP(r)         ((r)->x[2])
#define REG_ARG0(r)       ((r)->x[10])
#define REG_ARG1(r)       ((r)->x[11])
#define REG_ARG2(r)       ((r)->x[12])
#define ARCH_RESTART(r)   ((r)->x[10] = (r)->arg0, (r)->pc -= 4)
#define ARCH_RED_ZONE     0
#define ARCH_SIG_SP(sp)   (sp)
#define ARCH_SIG_ENTRY(r) ((r)->x[1] = 0)
