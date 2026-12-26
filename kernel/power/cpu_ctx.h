/* kernel/power/cpu_ctx.h -- DDR-1243: what a CPU loses in a suspend.
 * arch/x86_64/cpu_ctx.asm uses the offsets. */
#pragma once
#include <stdint.h>
#include "percpu.h"

#define CTX_MSRS 10

struct cpu_ctx {
    uint64_t regs[8];           /* 0: rbx rbp r12-r15 rsp rip */
    uint64_t cr0, cr3, cr4;     /* 64 */
    uint64_t xcr0;              /* 88: 0 without XSAVE */
    uint8_t  gdtr[16];          /* 96 */
    uint8_t  idtr[16];          /* 112 */
    uint64_t tr;                /* 128 */
    uint64_t nmsr;              /* 136 */
    struct { uint64_t num, val; } msr[CTX_MSRS];    /* 144 */
};
_Static_assert(sizeof(struct cpu_ctx) == 304, "arch/x86_64/cpu_ctx.asm");
_Static_assert(__builtin_offsetof(struct cpu_ctx, msr) == 144, "arch/x86_64/cpu_ctx.asm");

extern struct cpu_ctx g_cpu_ctx[PERCPU_MAX];

/* Like setjmp: 0, and 1 when the CPU comes back through cpu_wake. The caller
 * must not return in between. The MSRs are the caller's work. */
__attribute__((returns_twice)) int cpu_ctx_save(struct cpu_ctx *c);

/* The trampoline's entry (never called): load g_cpu_ctx[idx] and return from its
 * cpu_ctx_save. */
void cpu_wake(uint32_t idx);
