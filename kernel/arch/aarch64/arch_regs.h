/* kernel/arch/aarch64/arch_regs.h: the registers at a trap (DDR-1260 P4, 6.1). vectors.S stores
 * them in this order; a trap from a program always leaves them at the top of its kernel stack. */
#pragma once
#include <stdint.h>

struct regs {
    uint64_t x[31];
    uint64_t sp;                 /* off 248 */
    uint64_t pc;                 /* 256 */
    uint64_t pstate;             /* 264 */
    uint64_t vector;             /* 272: the number of a system call */
    uint64_t err_code;           /* 1: a system call */
    uint64_t arg0;               /* x0 before the result replaced it */
    uint64_t pad;
};
_Static_assert(sizeof(struct regs) == 304, "vectors.S has this size");

/* What fork keeps of its caller: everything. */
struct usnap { struct regs r; };

#define REG_RET(r)        ((r)->x[0])
#define REG_PC(r)         ((r)->pc)
#define REG_SP(r)         ((r)->sp)
#define REG_ARG0(r)       ((r)->x[0])
#define REG_ARG1(r)       ((r)->x[1])
#define REG_ARG2(r)       ((r)->x[2])

/* SA_RESTART: run the call instruction again. The number is still in x8. */
#define ARCH_RESTART(r)   ((r)->x[0] = (r)->arg0, (r)->pc -= 4)
#define ARCH_RED_ZONE     0
#define ARCH_SIG_SP(sp)   (sp)
#define ARCH_SIG_ENTRY(r) ((r)->x[29] = 0, (r)->x[30] = 0)   /* a handler ends with SYS_SIGRETURN */
