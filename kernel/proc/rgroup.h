/* kernel/proc/rgroup.h -- resource groups: CPU and disk rates (DDR-1225 §12),
 * and a limit on memory (§13).
 *
 * What a group has used of a limit is one number: the CLOCK_MONOTONIC time by
 * which it has paid for all of it. A charge moves that time forward, with no
 * lock and from any context. A thread of a group in debt sleeps until then, in
 * rg_pay only: at the start of a system call and on the way back to ring 3.
 * There it holds no kernel lock, so it never holds up anybody else in here.
 *
 * Memory is a count of pages. A page is charged before it is taken and given
 * back after it is freed, so the count is never below what the group holds.
 * Over the limit the charge is refused and the call that asked is -ENOMEM. */
#pragma once
#include <stdint.h>
#include "mm.h"

struct percpu;

struct rgroup {
    uint32_t refs;                      /* one per struct mm in it, and one per
                                         * thing it pays for that outlives one
                                         * (atomic)                            */
    uint32_t cpu;                       /* thousandths of one CPU; 0 = no limit */
    uint64_t io;                        /* disk bytes a second; 0 = no limit   */
    uint64_t cpu_due;                   /* CPU time paid for by then (atomic)  */
    uint64_t io_due;                    /* disk bytes, the same (atomic)       */
    uint64_t mem;                       /* pages; 0 = no limit, and no count   */
    uint64_t mem_used;                  /* pages charged, at most mem (atomic) */
    uint64_t total;                     /* DDR-1254 P4: bytes it may write, ever; 0 = no limit */
    uint64_t wrote;                     /* of total (atomic)                   */
};

/* §13.3: what things cost, in pages. */
#define RG_PROC_PAGES    13u            /* a process: its first tables, its records */
#define RG_THREAD_PAGES  10u            /* a thread: tcb, kernel stack, open files  */
#define RG_WIN_PAGES     3u             /* a window's page tables, beside its buffer */

/* The page tables n neighbouring pages can need, at most. */
static inline uint64_t rg_table_pages(uint64_t n) { return n / 256 + 4; }     /* B2: 0 */
static inline uint64_t rg_area_pages(uint64_t n)  { return n + rg_table_pages(n); }

/* t's group, or NULL: for a kernel thread, and for a process in none. Set
 * once in a process's life, by itself, and alive as long as its mm. */
static inline struct rgroup *rg_of(const struct tcb *t) {
    return t && t->mm ? __atomic_load_n(&t->mm->grp, __ATOMIC_ACQUIRE) : 0;
}

struct rgroup *rg_inherit(void);        /* the caller's group with a reference taken, or NULL */
void rg_put(struct rgroup *g);          /* the last one frees it; NULL is a no-op */

/* 0, or -ENOMEM and nothing charged. A group with no memory limit counts
 * nothing. NULL is a no-op, in both. */
int  rg_mem_charge(struct rgroup *g, uint64_t pages);
void rg_mem_uncharge(struct rgroup *g, uint64_t pages);

/* For what can outlive the process that made it: the caller's group pays, and
 * *at keeps it with a reference (NULL: no group). Refused: -ENOMEM, *at NULL.
 * rg_mem_give gives the pages and the reference back, and clears *at. */
int  rg_mem_take(struct rgroup **at, uint64_t pages);
void rg_mem_give(struct rgroup **at, uint64_t pages);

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

/* DDR-1254 5.4: the caller is about to write this many bytes, in one call. 0, or
 * -ENOSPC and nothing counted. What counts is the disk it takes: whole pages, and
 * RG_WRITE_BYTES for the tree and inode blocks that SFS writes anew each time and
 * does not use again. A changed name or mode is a write of RG_NAME_BYTES.
 * rg_disk_back, with the same number: nothing was written after all. */
#define RG_NAME_BYTES  4096u
#define RG_WRITE_BYTES (6u * 4096u)
int  rg_disk_take(uint64_t bytes);
void rg_disk_back(uint64_t bytes);

/* A new group for t, which is alone in its process, in none, and has not run
 * yet. 0 or -ENOMEM. */
int  rg_box(struct tcb *t, uint32_t cpu, uint64_t mem, uint64_t io, uint64_t total);

void rgroup_register(void);             /* SYS_RGROUP */
