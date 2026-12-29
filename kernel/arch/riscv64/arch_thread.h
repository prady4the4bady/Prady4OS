/* kernel/arch/riscv64/arch_thread.h: see kernel/arch/x86_64/arch_thread.h (DDR-1260 P6). */
#pragma once
#include "arch_regs.h"

#define ARCH_ELF_MACHINE   243                   /* EM_RISCV */

/* A trap from a program takes its stack from percpu->kstack_top. */
#define arch_set_kstack(top)   ((void)(top))
/* The thread pointer is an ordinary register: the running program's is in its trap frame. It may
 * change it without a system call, so a thread switch leaves it alone. */
#define arch_set_tls(v) \
        (((struct regs *)(uintptr_t)this_cpu()->kstack_top)[-1].x[4] = (uint64_t)(v))
#define arch_switch_tls(v)     ((void)(v))

void arch_fp_save(void *area);                   /* switch.S: f0 to f31, fcsr; 264 bytes */
void arch_fp_load(const void *area);
void arch_cpu_name(char vendor[16], char brand[64]);

#define ARCH_SNAP_TAKE(t) \
        ((t)->fork_snap.r = ((const struct regs *)(uintptr_t)this_cpu()->kstack_top)[-1])
#define ARCH_SNAP_PC(s)        ((s)->r.pc)
#define ARCH_SNAP_SP(s)        ((s)->r.x[2])
#define ARCH_FORK_FRAME(fr, snap)  (*(fr) = (snap)->r, (fr)->x[10] = 0)

/* The frame context_switch loads: s0 to s11, ra, then sstatus.SIE: off. */
#define ARCH_FIRST_FRAME(at, start) do { \
        *--(at) = 0; \
        *--(at) = (uint64_t)(uintptr_t)(start); \
        for (int i_ = 0; i_ < 12; i_++) \
            *--(at) = 0; \
    } while (0)
#define ARCH_FRAME_ALIGN       15u
#define ARCH_FRAME_BYTES       112u
#define ARCH_FRAME_FLAGS       104u
#define ARCH_FRAME_BAD(fl)     ((fl) & ~2ull)
#define ARCH_FRAME_REG         0u                /* s0 */
#define ARCH_FRAME_RET         96u
