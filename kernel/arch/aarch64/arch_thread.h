/* kernel/arch/aarch64/arch_thread.h: see kernel/arch/x86_64/arch_thread.h (DDR-1260 P4). */
#pragma once
#include "arch_regs.h"

#define ARCH_ELF_MACHINE   183                   /* EM_AARCH64 */

/* A trap from a program starts at the top of its kernel stack: SP_EL1 is left there on the way
 * out (switch.S), so there is nothing to tell the processor in advance. */
#define arch_set_kstack(top)   ((void)(top))
#define arch_set_tls(v)        __asm__ volatile("msr tpidr_el0, %0" :: "r"((uint64_t)(v)))

#define arch_switch_tls(v)     arch_set_tls(v)

void arch_fp_save(void *area);                   /* switch.S: q0 to q31, FPCR, FPSR; 528 bytes */
void arch_fp_load(const void *area);
void arch_cpu_name(char vendor[16], char brand[64]);

#define ARCH_SNAP_TAKE(t) \
        ((t)->fork_snap.r = ((const struct regs *)(uintptr_t)this_cpu()->kstack_top)[-1])
#define ARCH_SNAP_PC(s)        ((s)->r.pc)
#define ARCH_SNAP_SP(s)        ((s)->r.sp)
#define ARCH_FORK_FRAME(fr, snap)  (*(fr) = (snap)->r, (fr)->x[0] = 0)

/* The frame context_switch loads: x19 to x30, then DAIF with everything masked. */
#define ARCH_FIRST_FRAME(at, start) do { \
        *--(at) = 0; \
        *--(at) = 0x3C0; \
        *--(at) = (uint64_t)(uintptr_t)(start);           /* x30 */ \
        for (int i_ = 0; i_ < 11; i_++) \
            *--(at) = 0; \
    } while (0)
#define ARCH_FRAME_ALIGN       15u
#define ARCH_FRAME_BYTES       112u
#define ARCH_FRAME_FLAGS       96u
#define ARCH_FRAME_BAD(fl)     ((fl) & ~0x3C0ull)
#define ARCH_FRAME_REG         0u                /* x19 */
#define ARCH_FRAME_RET         88u
