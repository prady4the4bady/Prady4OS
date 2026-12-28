/* kernel/proc/rgroup.c -- resource groups: CPU and disk rates (DDR-1225 §12),
 * and a limit on memory (§13). */
#include "rgroup.h"
#include "percpu.h"
#include "sched.h"
#include "signal.h"
#include "cred.h"
#include "syscall.h"
#include "kheap.h"
#include "string.h"
#include "spinlock.h"
#include "errno.h"
#include "vdso_page.h"          /* ktime_mono_ns */
#include "pmm.h"                /* PAGE_SIZE */

#define NS_PER_SEC   1000000000ull
#define NS_PER_TICK  10000000ull                /* 100 Hz */
#define RG_SAVED_NS  100000000ull               /* an idle group saves up 100 ms */
#define RG_CPU_MAX   64000L                     /* 64 CPUs */
#define RG_IO_MIN    4096L
#define RG_IO_MAX    (1L << 40)
#define RG_IO_ONCE   (1ull << 33)               /* bytes * NS_PER_SEC fits 64 bits */
#define RG_MEM_MAX   (1L << 40)

/* Static, as every timed wait's lock is: the tick's sweep may take it at any
 * time (DDR-1200 Amendment 2 point 4). */
static spinlock_t g_rg_lk = SPINLOCK_INIT;

struct rgroup *rg_inherit(void) {
    struct rgroup *g = rg_of(current_thread);
    if (g)
        __atomic_add_fetch(&g->refs, 1, __ATOMIC_RELAXED);
    return g;                                   /* J4: 0; J3: a copy */
}

void rg_put(struct rgroup *g) {
    if (g && __atomic_sub_fetch(&g->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(g);
}

/* mem never changes once the group is in use, so a group that counts nothing
 * is never charged and never given anything back. */
int rg_mem_charge(struct rgroup *g, uint64_t pages) {
    if (!g || !g->mem)
        return 0;
    uint64_t used = __atomic_load_n(&g->mem_used, __ATOMIC_RELAXED);
    do {
        if (pages > g->mem - used)              /* used is at most mem */
            return -ENOMEM;
    } while (!__atomic_compare_exchange_n(&g->mem_used, &used, used + pages, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    return 0;
}

void rg_mem_uncharge(struct rgroup *g, uint64_t pages) {
    if (g && g->mem)
        __atomic_sub_fetch(&g->mem_used, pages, __ATOMIC_ACQ_REL);
}

int rg_mem_take(struct rgroup **at, uint64_t pages) {
    struct rgroup *g = rg_of(current_thread);
    *at = 0;
    if (rg_mem_charge(g, pages) < 0)
        return -ENOMEM;
    *at = rg_inherit();
    return 0;
}

void rg_mem_give(struct rgroup **at, uint64_t pages) {
    struct rgroup *g = *at;
    *at = 0;
    rg_mem_uncharge(g, pages);
    rg_put(g);
}

/* What a write of so many bytes takes from the disk (DDR-1254 5.4). */
static uint64_t disk_use(uint64_t bytes) {
    return ((bytes + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1)) + RG_WRITE_BYTES;   /* BX14: bytes */
}

int rg_disk_take(uint64_t bytes) {
    struct rgroup *g = rg_of(current_thread);
    if (!g || !g->total)                        /* BX10: 1 || */
        return 0;
    if (bytes > g->total)                       /* so that disk_use cannot wrap */
        return -ENOSPC;
    uint64_t was = __atomic_load_n(&g->wrote, __ATOMIC_RELAXED), use = disk_use(bytes);
    do {
        if (use > g->total - was)               /* was is at most total */
            return -ENOSPC;
    } while (!__atomic_compare_exchange_n(&g->wrote, &was, was + use, 0,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return 0;
}

void rg_disk_back(uint64_t bytes) {
    struct rgroup *g = rg_of(current_thread);
    if (g && g->total)
        __atomic_sub_fetch(&g->wrote, disk_use(bytes), __ATOMIC_RELAXED);
}

/* `ns` is what was used, as time at the group's rate. */
static void charge(uint64_t *due, uint64_t now, uint64_t ns) {
    uint64_t from = now > RG_SAVED_NS ? now - RG_SAVED_NS : 0;
    uint64_t was = __atomic_load_n(due, __ATOMIC_RELAXED);
    uint64_t to;
    do {
        to = (was > from ? was : from) + ns;
    } while (!__atomic_compare_exchange_n(due, &was, to, 0,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void rg_cpu_from(struct percpu *pc) {
    pc->rg_in = ktime_mono_ns();
}

void rg_cpu_used(struct rgroup *g, struct percpu *pc) {
    uint64_t now = ktime_mono_ns();
    if (g->cpu && now > pc->rg_in)              /* J1: 0 && */
        charge(&g->cpu_due, now, (now - pc->rg_in) * 1000 / g->cpu);
    pc->rg_in = now;
}

void rg_io_used(struct rgroup *g, uint64_t bytes) {
    if (!g->io)
        return;
    if (bytes > RG_IO_ONCE)
        bytes = RG_IO_ONCE;
    charge(&g->io_due, ktime_mono_ns(), bytes * NS_PER_SEC / g->io);
}

/* The same wait as nanosleep's: a signal wakes it through t->fx_lock, and both
 * the check and the block are under the lock, so no signal is missed. */
void rg_sleep(struct tcb *t, struct rgroup *g) {
    uint64_t due = __atomic_load_n(&g->cpu_due, __ATOMIC_RELAXED);
    uint64_t io = __atomic_load_n(&g->io_due, __ATOMIC_RELAXED);
    if (io > due)
        due = io;
    if (due <= ktime_mono_ns())
        return;
    uint64_t fl = spin_lock_irqsave(&g_rg_lk);
    __atomic_store_n(&t->fx_lock, &g_rg_lk, __ATOMIC_SEQ_CST);
    while (!signal_kill_pending(t) &&           /* J7: 1 */
           !signal_fatal_pending(t)) {          /* J8: 1 */
        uint64_t now = ktime_mono_ns();
        if (now >= due)
            break;
        volatile int done = 0;
        sched_block_timeout(&g_rg_lk, &done, (due - now) / NS_PER_TICK + 1);
    }
    __atomic_store_n(&t->fx_lock, (spinlock_t *)0, __ATOMIC_SEQ_CST);
    spin_unlock_irqrestore(&g_rg_lk, fl);
}

/* A group for t's process, charged for what that already has (§13.2). NULL: no
 * memory, or more than `mem`. */
static struct rgroup *rg_make(struct tcb *t, uint32_t cpu, uint64_t mem, uint64_t io, uint64_t total) {
    struct rgroup *g = (struct rgroup *)kmalloc(sizeof *g);
    if (!g)
        return 0;
    memset(g, 0, sizeof *g);
    g->refs = 2;                                /* the process and its thread */
    g->cpu = cpu;
    g->io = io;
    g->mem = mem / PAGE_SIZE;
    g->total = total;
    if (rg_mem_charge(g, t->mm->pages + RG_THREAD_PAGES) < 0) {  /* B20: 0 && */
        kfree(g);
        return 0;
    }
    return g;
}

int rg_box(struct tcb *t, uint32_t cpu, uint64_t mem, uint64_t io, uint64_t total) {
    struct rgroup *g = rg_make(t, cpu, mem, io, total);          /* BX9: mem 0 */
    if (!g)
        return -ENOMEM;
    t->mem_grp = g;
    __atomic_store_n(&t->mm->grp, g, __ATOMIC_RELEASE);
    return 0;
}

static long sys_rgroup(long cpu, long mem, long io, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    struct mm *mm = t->mm;
    if (cpu < 0 || cpu > RG_CPU_MAX ||
        (mem != 0 && (mem < (long)PAGE_SIZE || mem > RG_MEM_MAX)) ||
        (io != 0 && (io < RG_IO_MIN || io > RG_IO_MAX)) || (cpu | mem | io) == 0)
        return -EINVAL;
    if (!cred_is_root() || !mm || mm->grp)      /* J15: no uid test; J14: no grp test */
        return -EPERM;
    /* Alone, the caller cannot be forking in another thread meanwhile, and
     * nobody but itself can start one. */
    if (__atomic_load_n(&mm->live, __ATOMIC_ACQUIRE) > 1)        /* J16: 0 && */
        return -EBUSY;
    /* Alone, nobody else can change what the caller has meanwhile. */
    struct rgroup *g = rg_make(t, (uint32_t)cpu, (uint64_t)mem, (uint64_t)io, 0);
    if (!g)
        return -ENOMEM;
    t->mem_grp = g;
    uint64_t fl = spin_lock_irqsave(&g_rg_lk);  /* no switch between the two */
    struct percpu *pc = this_cpu();
    if (pc)
        rg_cpu_from(pc);
    __atomic_store_n(&mm->grp, g, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&g_rg_lk, fl);
    return 0;
}

void rgroup_register(void) {
    syscall_register(SYS_RGROUP, sys_rgroup);
}
