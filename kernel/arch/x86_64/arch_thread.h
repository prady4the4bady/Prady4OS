/* kernel/arch/x86_64/arch_thread.h: what the shared scheduler needs of the processor (DDR-1260 P4).
 * Included by sched.c, sys_exec.c, sys_proc.c and elf.c. */
#pragma once
#include "cpu_mitigations.h"   /* cpu_wrmsr + MSR_IA32_FS_BASE (PROC-D) */
#include "tss.h"

#define ARCH_ELF_MACHINE   62                    /* EM_X86_64 */

#define USER_CS_SEL 0x23u    /* (0x20 | 3): user code64, RPL 3 — matches usermode.asm */
#define USER_SS_SEL 0x1Bu    /* (0x18 | 3): user data,   RPL 3 */

#define arch_set_kstack(top)   tss_set_rsp0(top)
#define arch_set_tls(v)        cpu_wrmsr(MSR_IA32_FS_BASE, v)
#define arch_switch_tls(v)     arch_set_tls(v)       /* the same, for the next thread */

/* DDR-1212: from this CPU's slots, which syscall_entry.asm has just written. */
#define ARCH_SNAP_TAKE(t) do { \
        struct percpu *pc = this_cpu(); \
        (t)->fork_snap.rsp = pc->u_rsp;  (t)->fork_snap.rip = pc->u_rip; \
        (t)->fork_snap.rflags = pc->u_rflags; \
        (t)->fork_snap.rbx = pc->u_rbx;  (t)->fork_snap.rbp = pc->u_rbp; \
        (t)->fork_snap.r12 = pc->u_r12;  (t)->fork_snap.r13 = pc->u_r13; \
        (t)->fork_snap.r14 = pc->u_r14;  (t)->fork_snap.r15 = pc->u_r15; \
    } while (0)
#define ARCH_SNAP_PC(s)        ((s)->rip)
#define ARCH_SNAP_SP(s)        ((s)->rsp)

/* The frame context_switch loads: sp is a uint64_t * at the end of the stack. */
#define ARCH_FIRST_FRAME(sp, start) \
    *--(sp) = (uint64_t)(uintptr_t)(start);  /* return address */ \
    *--(sp) = 0;            /* rbx */ \
    *--(sp) = 0;            /* rbp */ \
    *--(sp) = 0;            /* r12 */ \
    *--(sp) = 0;            /* r13 */ \
    *--(sp) = 0;            /* r14 */ \
    *--(sp) = 0;            /* r15 */ \
    *--(sp) = 0x002         /* rflags: IF clear, reserved bit 1 */

/* The check of a frame before the switch, DDR-1105 and DDR-1115: see sched.c. */
#define ARCH_FRAME_ALIGN       7u
#define ARCH_FRAME_BYTES       64u
#define ARCH_FRAME_FLAGS       0
#define ARCH_FRAME_BAD(fl)     (((fl) & 0x3500u) || !((fl) & 0x2u) || ((fl) >> 22))
#define ARCH_FRAME_REG         0x08u             /* r15, the second witness */
#define ARCH_FRAME_RET         0x38u

/* The child's registers: its parent's snapshot and rax = 0. fr is zeroed. */
#define ARCH_FORK_FRAME(fr, snap) \
        fr->rbx = snap->rbx;  fr->rbp = snap->rbp; \
        fr->r12 = snap->r12;  fr->r13 = snap->r13; \
        fr->r14 = snap->r14;  fr->r15 = snap->r15; \
        fr->rax = 0;                              /* fork returns 0 in the child */ \
        fr->rip = snap->rip;                      /* the parent's return point   */ \
        fr->rsp = snap->rsp; \
        fr->rflags = snap->rflags;                /* parent's flags (IF set)     */ \
        fr->cs = USER_CS_SEL;  fr->ss = USER_SS_SEL
