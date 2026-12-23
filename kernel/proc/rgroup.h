/* kernel/proc/rgroup.h -- resource groups: CPU and disk rates (DDR-1225 §12).
 *
 * What a group has used of a limit is one number: the CLOCK_MONOTONIC time by
 * which it has paid for all of it. A charge moves that time forward, with no
 * lock and from any context. A thread of a group in debt sleeps until then, in
 * rg_pay only: at the start of a system call and on the way back to ring 3.
 * There it holds no kernel lock, so it never holds up anybody else in here. */
#pragma once
#include <stdint.h>
#include "mm.h"

struct percpu;

struct rgroup {
    uint32_t refs;                      /* one per struct mm in it (atomic)    */
    uint32_t cpu;                       /* thousandths of one CPU; 0 = no limit */
    uint64_t io;                        /* disk bytes a second; 0 = no limit   */
    uint64_t cpu_due;                   /* CPU time paid for by then (atomic)  */
    uint64_t io_due;                    /* disk bytes, the same (atomic)       */
};

/* t's group, or NULL: for a kernel thread, and for a process in none. Set
 * once in a process's life, by itself, and alive as long as its mm. */
static inline struct rgroup *rg_of(const struct tcb *t) {
    return t && t->mm ? __atomic_load_n(&t->mm->grp, __ATOMIC_ACQUIRE) : 0;
}

struct rgroup *rg_inherit(void);        /* the caller's group with a reference taken, or NULL */
void rg_put(struct rgroup *g);          /* the last one frees it; NULL is a no-op */

void rg_cpu_used(struct rgroup *g, struct percpu *pc);
void rg_cpu_from(struct percpu *pc);
void rg_io_used(struct rgroup *g, uint64_t bytes);
void rg_sleep(struct tcb *t, struct rgroup *g);

/* t, which runs on this CPU, used it since the last of these two. Interrupts
 * are off. */
static inline void rg_cpu_charge(const struct tcb *t, struct percpu *pc) {
    struct rgroup *g = rg_of(t);
    if (g && pc)
        rg_cpu_used(g, pc);
}
static inline void rg_cpu_start(const struct tcb *t, struct percpu *pc) {
    if (rg_of(t) && pc)
        rg_cpu_from(pc);
}

/* The caller made the disk read, or wrote, this many bytes. */
static inline void rg_io_charge(uint64_t bytes) {
    struct rgroup *g = rg_of(current_thread);
    if (g)
        rg_io_used(g, bytes);
}

/* Sleeps until the caller's group has paid for what it has used so far. The
 * caller holds no lock. */
static inline void rg_pay(void) {
    struct rgroup *g = rg_of(current_thread);
    if (g)
        rg_sleep(current_thread, g);
}

void rgroup_register(void);             /* SYS_RGROUP */
