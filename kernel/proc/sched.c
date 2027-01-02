/* kernel/sched.c — preemptive round-robin kernel scheduler (Phase 2c/2e). */
#include "san.h"
#include "arch_ops.h"
#include "fpu_ops.h"
#include "sched.h"
#include "../aether/tune.h"
#include "cred.h"            /* DDR-1222 P1a */
#include "mac.h"             /* DDR-1225 P6a: signals between profiles */
#include "mm.h"           /* DDR-1181: struct mm */
#include "rgroup.h"       /* DDR-1225 P5a: CPU time by group */
#include "shm.h"          /* DDR-1178 A2 */
#include "uaccess.h"      /* DDR-1181 P1c: CLEARTID */
#include "futex.h"        /* DDR-1181 A1.3: CLEARTID wake */
#include "errno.h"     /* DDR-955: ETIMEDOUT for sched_block_timeout */
#include "numa.h"      /* DDR-885: NUMA-affine steal order */
#include "kheap.h"
#include "console.h"
#include "syscall.h"
#include "vmm.h"
#include "pmm.h"               /* PAGE_SIZE */
#include "string.h"            /* memcpy for the per-thread FPU template (5d) */
#include "arch_thread.h"       /* frames, thread pointer (PROC-D), DDR-1260 P4 */
#include "smp.h"               /* rq-3: smp_resched_one (directed wake IPI) */
#include "irq.h"               /* ADR-032: g_ticks for the FS write-budget bucket */
#include "signal.h"            /* DDR-1090: SIGKILL, honoured at the yield choke point */
#include "aether.h"            /* DDR-1171: rollback log replay/free */
#include "rcu.h"               /* DDR-1200: rule-1 check in schedule() */
#include "lapic.h"             /* DDR-1188 A7: hrt_nohz_enter / exit */
#include "vdso_page.h"         /* DDR-1188 A7: ktime_mono_ns for dl_now */
#include "kreloc.h"            /* DDR-1179 A4.9: kaslr_unslide for the printed ret= */

/* DDR-1106: boot.asm's .bss BSP kernel stack, exported there for exactly one
 * reader -- init_idle, which records its base as idle0's kstack_base so
 * DDR-1105's next->rsp check stops skipping idle0. boot.asm's `KSTACK_SIZE equ
 * 16384` MUST equal STACK_SIZE below; a _Static_assert cannot see a NASM equ, so
 * the pairing is stated at both ends and checked by reading (DDR-1106 sec.2). */
extern uint8_t kernel_stack[];

#define STACK_SIZE   16384u
#define SLICE        tune(TUNE_SLICE)   /* ticks per slice (PIT @100Hz), DDR-1254 P5; TU3: 2u */

/* The state a new program starts with (5d, ADR-023 §D8; DDR-1250), written once
 * in sched_init and copied into every new thread's fpu_state. */
static uint8_t fpu_init_template[FPU_STATE_MAX] __attribute__((aligned(64)));

#ifdef __x86_64__
/* DDR-872 (item 18): 1 once XSAVE is enabled with the AVX/AVX-512 components.
 * Both are written on the BSP in sched_init. The APs run already, but read them
 * only after g_sched_ready, whose release and acquire order the two. */
static int g_xsave_on;
static uint64_t g_xcr0;           /* the parts it chose; sched_ap_enter repeats it */

/* Which state components XCR0 enables when XSAVE is available.
 * x87(0) | SSE(1) | AVX(2) | opmask(5) | ZMM_hi256(6) | Hi16_ZMM(7).
 * MPX and PKRU are deliberately excluded: nothing in this kernel or its
 * userspace uses them, and every enabled component enlarges the per-thread
 * save area and lengthens the switch. */
#define XCR0_X87        (1ull << 0)
#define XCR0_SSE        (1ull << 1)
#define XCR0_AVX        (1ull << 2)
#define XCR0_OPMASK     (1ull << 5)
#define XCR0_ZMM_HI256  (1ull << 6)
#define XCR0_HI16_ZMM   (1ull << 7)

static inline void fpu_save(void *area) {
    if (g_xsave_on) {
        fpu_op_xsave(area);
        san_written(area, PAGE_SIZE);
        return;
    }
    fpu_op_fxsave(area);
    san_written(area, 512);
}

static inline void fpu_restore(const void *area) {
    if (g_xsave_on)
        fpu_op_xrstor(area);
    else
        fpu_op_fxrstor(area);
}

/* CR4.OSXSAVE and XCR0 belong to one CPU (DDR-1250 D1). */
static void xsave_enable(uint64_t xcr0) {
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 18);                              /* CR4.OSXSAVE */
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");
    __asm__ volatile("xsetbv" :: "c"(0), "a"((uint32_t)xcr0), "d"((uint32_t)(xcr0 >> 32)));
}
#else                                                 /* one fixed format, see arch_thread.h */
static inline void fpu_save(void *area)          { arch_fp_save(area); }
static inline void fpu_restore(const void *area) { arch_fp_load(area); }
#endif

/* execve: a new program starts with the start state, not with the registers of
 * the one before it (DDR-1250 D4). */
void sched_fpu_reset(void) {
    fpu_restore(fpu_init_template);
}

_Static_assert(FPU_STATE_MAX <= PAGE_SIZE, "sig_fpu is one page");
void sched_fpu_store(void *page)      { fpu_save(page); }
void sched_fpu_load(const void *page) { fpu_restore(page); }

/* The registers of the running program, for its child or new thread. Its saved
 * area is as old as its last switch (DDR-1250 D3). */
static void fpu_copy(struct tcb *t, struct tcb *parent) {
    if (parent == current_thread && parent->is_user)
        fpu_save(parent->fpu_state);
    memcpy(t->fpu_state, parent->fpu_state, sizeof t->fpu_state);
}

extern void context_switch(uint64_t *save_rsp, uint64_t load_rsp);  /* context.asm */
extern void enter_user_mode(uint64_t rip, uint64_t rsp, uint64_t arg); /* usermode.asm */
extern void signal_sigreturn(struct regs *saved);  /* usermode.asm — full-frame iretq */


/* current_thread now lives in the percpu area, read via %gs (DDR-SMP-3b,
 * sched.h macro). NULL until sched_init (safe: sched_tick checks). */
#include "spinlock.h"
#include "shared.h"
static spinlock_t g_sched_lock = SPINLOCK_INIT;   /* DDR-SMP-3c-locks-1 */
/* cap-2b: one idle per CPU. The BSP idle is static (small, like the pre-cap-2b
 * single idle); AP idles are kmalloc'd in sched_ap_enter — a full struct tcb
 * (~KB) times PERCPU_MAX in BSS would blow the low-mem image cap (big tables
 * come from the heap/PMM pool, never BSS). g_idle[cpu] is the fallback target. */
static struct tcb idle0;
static struct tcb *g_idle[PERCPU_MAX];
/* cap-2b: APs are brought online (smp_start_aps) BEFORE sched_init runs, so an
 * AP must not touch the ring until the scheduler exists. Set (release) at the
 * end of sched_init; sched_ap_enter waits on it (acquire). */
static volatile int g_sched_ready;
/* cap-4 proof: set by schedule() when an AP claims a ring-3 thread; polled by
 * the boot proof (which prints — schedule() itself must not, under the lock). */
volatile int g_user_on_ap;

/* DDR-SMP-rq-1: per-CPU ready queues (FIFO, intrusive via tcb.rq_next). The
 * rq lock is a LEAF: never held while taking g_sched_lock or another rq lock
 * (steal releases its own first, then TRYlocks victims — no hold-and-wait). */
struct rq {
    spinlock_t  lock;
    struct tcb *head, *tail;
};
static struct rq g_rq[PERCPU_MAX];

/* Enqueue t on cpu's ready FIFO. Idempotent ACROSS queues (DDR-736): the rq_on
 * claim is an atomic exchange taken BEFORE any queue lock, because two
 * concurrent pushers use two DIFFERENT leaf locks — a waker's sched_unblock
 * (device-IRQ completion on CPU B) racing the blocker's own schedule() re-queue
 * (CPU A, which sees the waker's READY CAS in prev->state). Under the old
 * per-queue check both could read rq_on == 0 and link ONE tcb into TWO FIFOs
 * through its single rq_next pointer, breaking rq-2's exclusion premise ("a
 * thread sits in exactly one queue"): list corruption loses threads (hang) or
 * two CPUs pop and double-run one kernel stack (heap corruption/double free) —
 * both observed in CI. The loser simply no-ops: the winner's queue holds the
 * thread, findable by that CPU's pick or any steal. */
static uint64_t g_dbg_floor;
static uint64_t g_vr_per_tick;
static uint64_t g_vr_last_tick;

/* DDR-904 MEASUREMENT: does sched_place() ever actually run?
 *
 * Hypothesis 6: g_vr_per_tick is sampled as an instantaneous per-tick delta of
 * the floor. On a largely idle single-CPU system - which is what smoke-shell
 * becomes once boot finishes - that delta is frequently zero, so the rate may
 * never establish and the early return disables placement ENTIRELY. That would
 * explain why guards 1, 2 and the two-sided fix all measured zero effect: every
 * one of them lives behind this return.
 *
 * Counted, not fixed. Printed sparsely so it lands in the shell gate's own
 * serial log without evicting other markers (DDR-790). */
static uint64_t g_place_calls;
static uint64_t g_place_zero;     /* early return: NO placement happened      */
static uint64_t g_place_lift;
static uint64_t g_place_credit;

/* ---- DDR-1188 Amendment 4 (C1.5 P3): RT classes ----------------------------
 * S1: RT threads share the one per-CPU queue. g_rt_threads gates every new
 * path, so with no RT thread the pick and the tick are today's. g_prio_lk is
 * a leaf lock: it guards rt_prio / pi_prio writes and the count together, so
 * the count follows each thread's 0 <-> non-0 transition exactly once. */
volatile uint32_t g_rt_threads;
static spinlock_t g_prio_lk;
static uint64_t g_rt_win[PERCPU_MAX];     /* S4: window index (ticks / RT_WIN_TICKS) */
static uint32_t g_rt_used[PERCPU_MAX];    /* S4: RT ticks used in that window     */
static uint64_t g_dl_bw[PERCPU_MAX];      /* A5 D4: admitted bandwidth, g_prio_lk */

/* ---- DDR-1188 Amendment 6 (C1.5 P5): pressure stall information ----------
 * P2: a 100-tick sliding window per CPU (written only by that CPU's tick) and
 * one for I/O (written only by the BSP's tick, A8 M6.3). count = set bits = stalled ticks
 * in the last 100; a reader takes it with one relaxed load. */
struct psi_win { uint64_t bits[2]; uint32_t count; };
static struct psi_win g_psi_cpu[PERCPU_MAX];
static struct psi_win g_psi_io;
static struct psi_win g_psi_mem;          /* DDR-1188 A8 M2: the BSP's tick only (M6.3) */
static uint8_t g_psi_last[PERCPU_MAX];    /* P1: the last sample, for a busy queue lock */
volatile uint32_t g_psi_io_wait;          /* P1: threads waiting for a disk read (virtio-blk, NVMe) */
volatile uint32_t g_psi_mem_wait;         /* A8 M1: threads in reclaim or a swap-in */

/* DDR-1188 Amendment 7 (C1.5 P6). g_nohz: APs may stop their tick when idle,
 * set after the boot self-checks (T2 a). g_iso: the probe-only isolate op
 * (T6): an isolated CPU runs only threads pinned to it. */
volatile uint32_t g_nohz;
static volatile uint8_t g_iso[PERCPU_MAX];
/* A7 arm L data (op 7, a3 = 1..3): stops taken, stops refused by the timer,
 * idle-loop passes that found work. */
static volatile uint64_t g_nz_stop[PERCPU_MAX], g_nz_refuse[PERCPU_MAX], g_nz_ready[PERCPU_MAX];

/* The BSP's roster index, by identity (0 on QEMU; percpu_init_bsp says
 * correctness must not depend on that). CodeRabbit on #150. */
static int sched_bsp_idx(void) {
    for (int i = 0; i < PERCPU_MAX; i++) {
        struct percpu *p = percpu_get((unsigned)i);
        if (p && p->present && p->is_bsp)
            return i;
    }
    return 0;
}

static void psi_record(struct psi_win *w, uint64_t tick, int stalled) {
    uint32_t i = (uint32_t)(tick % 100);
    uint64_t m = 1ull << (i & 63);
    uint64_t *b = &w->bits[i >> 6];
    uint32_t n = w->count;
    if (*b & m) {
        *b &= ~m;                          /* P2: the tick 100 ago leaves the window */
        n--;
    }
    if (stalled) {
        *b |= m;
        n++;
    }
    __atomic_store_n(&w->count, n, __ATOMIC_RELAXED);
}

/* P1: sampled on each tick of `pc`'s CPU, interrupts off. A trylock, as the
 * steal path takes a remote queue: a tick that finds the lock busy repeats the
 * last sample, as the head pointer alone cannot apply the yield exclusion
 * (CodeRabbit on #145). */
static void psi_tick(struct percpu *pc) {
    unsigned cpu = pc->cpu_idx;
    uint64_t t = __atomic_load_n(&pc->ticks, __ATOMIC_RELAXED);
    struct rq *q = &g_rq[cpu];
    int st = 0;
#if LOCKDEP
    if (spin_trylock(&q->lock)) {          /* DDR-1209 D8: the checker sees it */
#else
    if (!__atomic_test_and_set(&q->lock.v, __ATOMIC_ACQUIRE)) {
#endif
        for (struct tcb *c = q->head; c; c = c->rq_next)
            if (th_state(c) == THREAD_READY && !c->is_idle && !c->psi_yld) {
                st = 1;                    /* arm K: runnable here, not running */
                break;                     /* (a yielder offered the CPU: not a stall) */
            }
        spin_unlock(&q->lock);
        g_psi_last[cpu] = (uint8_t)st;
    } else {
        st = g_psi_last[cpu];
    }
    psi_record(&g_psi_cpu[cpu], t, st);
    if (pc->is_bsp) {                  /* A8 M6.3: the BSP never stops its tick */
        psi_record(&g_psi_io, t, __atomic_load_n(&g_psi_io_wait, __ATOMIC_RELAXED) != 0);
        psi_record(&g_psi_mem, t, __atomic_load_n(&g_psi_mem_wait, __ATOMIC_RELAXED) != 0);
    }
}

/* DDR-1188 A7 T4: an AP that slept with its tick stopped records the ticks
 * it skipped as unstalled (an idle CPU is not stalled). Own CPU, interrupts
 * off: the same writer as psi_tick. */
static void psi_idle_catchup(struct percpu *pc, uint64_t from, uint64_t n) {
    unsigned cpu = pc->cpu_idx;
    if (n > 100)
        n = 100;
    for (uint64_t i = 0; i < n; i++)
        psi_record(&g_psi_cpu[cpu], from + i, 0);
    g_psi_last[cpu] = 0;
}

/* DDR-1188 A8 M6.2: a thread starts or ends a wait for memory. The thread's
 * own depth lets sched_exit_common release a wait it never ended (a SIGKILL
 * honoured in yield() inside reclaim, DDR-1090). Only the thread itself
 * writes its depth. */
void psi_mem_enter(void) {
    struct tcb *t = current_thread;
    if (t)
        t->psi_mem++;
    __atomic_add_fetch(&g_psi_mem_wait, 1, __ATOMIC_RELAXED);
}

void psi_mem_leave(void) {
    struct tcb *t = current_thread;
    if (t && t->psi_mem)
        t->psi_mem--;
    __atomic_sub_fetch(&g_psi_mem_wait, 1, __ATOMIC_RELAXED);
}

int psi_read(long res, long cpu) {
    if (res == 0) {
        if (cpu < 0 || cpu >= PERCPU_MAX)
            return -EINVAL;
        struct percpu *p = percpu_get((unsigned)cpu);
        if (!p || !p->present)
            return -EINVAL;
        return (int)__atomic_load_n(&g_psi_cpu[cpu].count, __ATOMIC_RELAXED);
    }
    if (res == 1)
        return (int)__atomic_load_n(&g_psi_io.count, __ATOMIC_RELAXED);
    if (res == 2)                          /* DDR-1188 A8 M3: memory */
        return (int)__atomic_load_n(&g_psi_mem.count, __ATOMIC_RELAXED);
    return -EINVAL;
}

/* DDR-1188 A5 D2: a deadline thread is pinned, so its time is its CPU's ticks. */
/* DDR-1188 A7 (CodeRabbit on #150): a CPU's tick clock as another CPU must
 * read it. A stopped CPU's counter is frozen, so while nohz is set the clock is
 * the value its exit will catch up to: the count before entry plus max(k, 1).
 * The exit moves ticks before it clears nohz, so the two readings agree. Entry
 * and exit both run inside an odd nohz_gen (CodeRabbit on #150, d83db5b), and
 * the generation is checked again after the time sample: a reader that raced
 * an exit retries instead of counting a tick the exit did not, so the clock
 * never reads one ahead and then steps back. */
static inline uint64_t cpu_now(struct percpu *pc) {
    for (;;) {
        uint32_t g = __atomic_load_n(&pc->nohz_gen, __ATOMIC_ACQUIRE);
        if (g & 1u) {
            arch_relax();
            continue;
        }
        uint64_t v;
        if (!__atomic_load_n(&pc->nohz, __ATOMIC_ACQUIRE)) {
            v = __atomic_load_n(&pc->ticks, __ATOMIC_RELAXED);
        } else {
            uint64_t base = __atomic_load_n(&pc->nohz_base, __ATOMIC_RELAXED);
            uint64_t t0   = __atomic_load_n(&pc->nohz_t0, __ATOMIC_RELAXED);
            uint64_t k = (ktime_mono_ns() - t0) / 10000000ull;
            v = base + (k ? k : 1);
        }
        /* The TSC read and the loads above complete before the check. */
        arch_no_speculation();
        if (__atomic_load_n(&pc->nohz_gen, __ATOMIC_RELAXED) == g)
            return v;
    }
}

static inline uint64_t dl_now(const struct tcb *t) {
    struct percpu *pc = percpu_get((unsigned)t->pin_cpu);
    return pc ? cpu_now(pc) : 0;
}

/* A5 D3: a CBS-throttled thread is eligible again at its deadline, with a new
 * deadline one period on and a full budget. Caller owns t's deadline fields
 * (its queue lock, or it is current on this CPU). 1 if eligible. */
static inline int dl_eligible(struct tcb *t) {
    if (t->dl_thr) {
        uint64_t now = dl_now(t);
        if (now < t->dl_deadline)
            return 0;
        t->dl_deadline = now + t->dl_period;
        t->dl_left = t->dl_runtime;
        t->dl_thr = 0;
    }
    return 1;
}

/* A5 D3: the CBS wake rule. Called from sched_unblock between the CAS to READY
 * and the push, when nothing else can touch these fields. */
static void dl_wake(struct tcb *t) {
    uint64_t now = dl_now(t);
    if (now >= t->dl_deadline ||
        (uint64_t)t->dl_left * t->dl_period > (t->dl_deadline - now) * t->dl_runtime) {
        t->dl_deadline = now + t->dl_period;
        t->dl_left = t->dl_runtime;
        t->dl_thr = 0;
    }
}

static void prio_count(uint32_t before, uint32_t after) {
    if (!before && after)
        __atomic_add_fetch(&g_rt_threads, 1, __ATOMIC_RELEASE);
    else if (before && !after)
        __atomic_sub_fetch(&g_rt_threads, 1, __ATOMIC_RELEASE);
}

/* S3: the threads of a process share one capability table, so a thread whose
 * own copy of the handle is missing (created while a grant was in flight, or
 * whose only sibling has since exited) finds the handle in that table
 * (CodeRabbit on #138: a sibling to copy from may no longer exist). A forked
 * child's copy was revoked, so it finds nothing. 1 if a handle was adopted. */
static int sched_cap_adopt(struct tcb *self) {
    cap_t h = cap_find(self->caps, RES_SCHED, SCHED_RES_ID, CAP_SCHED_RT);
    if (h == CAP_NULL)
        return 0;
    self->sched_cap = h;
    return 1;
}

int sched_setsched_self(uint32_t policy, uint32_t prio, uint64_t runtime, uint64_t period) {
    struct tcb *t = current_thread;
    uint64_t bw = 0;
    if (policy == SCHED_OTHER) {
        if (prio != 0)
            return -EINVAL;
    } else if (policy == SCHED_FIFO || policy == SCHED_RR || policy == SCHED_DEADLINE) {
        if (policy == SCHED_DEADLINE) {
            /* A5 D2: pinned, 10 ms <= runtime <= period, 20 ms <= period <= 10 s */
            if (prio != 0 || t->pin_cpu < 0 || runtime < DL_TICK_NS || runtime > period ||
                period < 2 * DL_TICK_NS || period > 1000 * DL_TICK_NS)
                return -EINVAL;
            /* Rounded UP, so shares that round down cannot sum to exactly
             * DL_BW_MAX while the requests exceed 0.90 (CodeRabbit on #140). */
            bw = ((runtime << DL_BW_SHIFT) + period - 1) / period;
        } else if (prio < 1 || prio > SCHED_RT_MAX) {
            return -EINVAL;
        }
        if (!cap_authorize(t->caps, t->sched_cap, RES_SCHED, SCHED_RES_ID, CAP_SCHED_RT) &&
            !sched_cap_adopt(t))
            return -EPERM;                                  /* K1 */
    } else {
        return -EINVAL;
    }
    uint64_t fl = spin_lock_irqsave(&g_prio_lk);
    if (policy == SCHED_DEADLINE) {
        uint64_t sum = g_dl_bw[t->pin_cpu] - t->dl_bw;   /* without its own old share */
        if (sum + bw > DL_BW_MAX) {
            spin_unlock_irqrestore(&g_prio_lk, fl);
            return -EBUSY;                                /* A5 D4, K4 */
        }
        g_dl_bw[t->pin_cpu] = sum + bw;
        t->dl_bw = bw;
        uint64_t now = dl_now(t);
        /* A deadline is counted in the ticks of the CPU it was set on. A thread
         * that left, re-pinned and rejoins carries the time left on that
         * CPU's clock over to this one (CodeRabbit on #140): CPUs start
         * ticking at different times, so their counts differ. */
        if (t->sched_policy != SCHED_DEADLINE && t->dl_cpu >= 0 && t->dl_cpu != t->pin_cpu) {
            struct percpu *op = percpu_get((unsigned)t->dl_cpu);
            uint64_t onow = op ? cpu_now(op) : ~0ull;    /* A7: a stopped CPU's clock moves */
            t->dl_deadline = onow < t->dl_deadline ? now + (t->dl_deadline - onow) : 0;
        }
        t->dl_cpu = t->pin_cpu;
        t->dl_runtime = (uint32_t)(runtime / DL_TICK_NS);
        t->dl_period = (uint32_t)((period + DL_TICK_NS - 1) / DL_TICK_NS);
        if (t->sched_policy == SCHED_DEADLINE) {
            /* A5 D3 (CodeRabbit on #140): a repeated or changed request keeps
             * the current deadline and never raises the budget left in it. */
            if (t->dl_left > t->dl_runtime)
                t->dl_left = t->dl_runtime;
        } else if (now < t->dl_deadline) {
            /* Rejoining inside the interval it left: no budget until that
             * interval's deadline, so leave-and-rejoin is not a refill. */
            t->dl_left = 0;
            t->dl_thr = 1;
        } else {
            t->dl_left = t->dl_runtime;
            t->dl_thr = 0;
            t->dl_deadline = now + t->dl_period;
        }
        prio = SCHED_DL_PRIO;
    } else if (t->sched_policy == SCHED_DEADLINE) {
        g_dl_bw[t->pin_cpu] -= t->dl_bw;                  /* A5 D4: share released */
        t->dl_bw = 0;
    }
    uint32_t before = sched_eff_prio(t);
    t->sched_policy = policy;
    __atomic_store_n(&t->rt_prio, prio, __ATOMIC_RELAXED);
    t->rr_left = RR_SLICE;
    prio_count(before, sched_eff_prio(t));
    spin_unlock_irqrestore(&g_prio_lk, fl);
    return 0;
}

int sched_grant(struct tcb *t, uint32_t rights) {
    if (!t || !t->caps)
        return -EINVAL;
    if (sched_agent_limits(t))
        return -EPERM;              /* K1: an agent at RT could starve the supervisor */
    /* A repeated grant reuses the handle it made before, so a caller holding
     * CAP_SCHED_GRANT cannot fill the target's table (CodeRabbit on #138). */
    if (t->sched_cap != CAP_NULL &&
        cap_authorize(t->caps, t->sched_cap, RES_SCHED, SCHED_RES_ID, rights))
        return 0;
    cap_t h = cap_create(t->caps, RES_SCHED, SCHED_RES_ID, rights);
    if (h == CAP_NULL)
        return -EINVAL;
    t->sched_cap = h;
    return 0;
}

void sched_pi_raise(struct tcb *t, uint32_t p) {
    uint64_t fl = spin_lock_irqsave(&g_prio_lk);
    uint32_t before = sched_eff_prio(t);
    if (p > t->pi_prio)
        __atomic_store_n(&t->pi_prio, p, __ATOMIC_RELAXED);
    prio_count(before, sched_eff_prio(t));
    spin_unlock_irqrestore(&g_prio_lk, fl);
}

void sched_pi_clear(struct tcb *t) {
    uint64_t fl = spin_lock_irqsave(&g_prio_lk);
    uint32_t before = sched_eff_prio(t);
    __atomic_store_n(&t->pi_prio, 0, __ATOMIC_RELAXED);
    prio_count(before, sched_eff_prio(t));
    spin_unlock_irqrestore(&g_prio_lk, fl);
}

/* S4: is this CPU's RT budget for the current window spent? */
static inline int rt_throttled(int cpu) {
    return g_rt_used[cpu] >= RT_WIN_TICKS - 1;
}

/* S1: the READY entry with the highest effective priority, earliest in list
 * order among equals. A5 D1: an eligible deadline entry first, the earliest
 * deadline winning. Caller holds q->lock. NULL if no RT entry is READY. */
static struct tcb *rt_candidate(struct rq *q) {
    struct tcb *best = 0, *dl = 0;
    uint32_t bp = 0;
    for (struct tcb *c = q->head; c; c = c->rq_next) {
        if (th_state(c) != THREAD_READY)
            continue;
        if (c->sched_policy == SCHED_DEADLINE) {
            if (!dl_eligible(c))
                continue;                /* A5 D3: CBS-throttled */
            if (!dl || c->dl_deadline < dl->dl_deadline)
                dl = c;                  /* A5 D1: EDF */
            continue;
        }
        uint32_t p = sched_eff_prio(c);
        if (p > bp) {
            bp = p;
            best = c;
        }
    }
    return dl ? dl : best;
}

static void sched_place(struct tcb *t) {
    /* No printing here: this runs under the runqueue lock with IRQs off, and
     * serial output at that point perturbs exactly the timing under test. The
     * instrumented build passed 5/5 purely because of it — a Heisenbug, not a
     * fix. Counters only. */
    uint64_t lag = SH_GET(g_vr_per_tick);
    SH_ADD(g_place_calls, 1);
    if (!lag) {
        SH_ADD(g_place_zero, 1);
        return;
    }
    /* DDR-1262: a woken thread may still be charging its last slice on its old CPU. If it does
     * so just now, its value has moved and is left alone. */
    uint64_t vr = SH_GET(t->dbg_vruntime), floor = SH_GET(g_dbg_floor);
    if (vr + lag < floor) {
        __atomic_compare_exchange_n(&t->dbg_vruntime, &vr, floor - lag, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        SH_ADD(g_place_lift, 1);
    } else if (t->sched_woke && vr > floor) {
        __atomic_compare_exchange_n(&t->dbg_vruntime, &vr, floor, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        SH_ADD(g_place_credit, 1);
    }
    t->sched_woke = 0;
}

/* DDR-936: the two silent gates on the unblock->enqueue path. A thread that
 * fails either one is created with a valid pid, sits in no runqueue, and is
 * never picked again — schedule() has no global-list fallback to rescue it.
 * Neither gate logged anything, which is why three CI failures could not
 * distinguish "never enqueued" from "enqueued but never picked". */
static volatile uint32_t g_ub_cas_fail;   /* sched_unblock: state was not BLOCKED */
static volatile uint32_t g_ub_rqon_skip;  /* rq_push: rq_on was already set */
/* DDR-996 §5: how many TCBs reached sched_free_tcb STILL LINKED on a runqueue.
 * Not a health counter — it is the gate's proof that the dangerous state really
 * arises. A gate asserting only "no panic" would be green with or without the
 * fix (DDR-988 §9), so smoke-rqfree asserts this is NON-ZERO under a spawn/exit
 * storm. In steady state on a fixed kernel it simply counts caught corpses. */
/* DDR-994 §8: stalls reported that have NOT yet resolved. */
volatile uint32_t g_yieldstall_open;
/* DDR-989 §8.4: first absurd vruntime charge — latched, printed by the heartbeat. */
volatile uint64_t g_vrjump_d, g_vrjump_vtin, g_vrjump_now;
volatile uint32_t g_vrjump_pid, g_vrjump_stampcp, g_vrjump_chargcp, g_vrjump_n;
volatile uint32_t g_rqfree_caught;
/* DDR-996 §5 arm B: freed TCBs still referenced by a runqueue. MUST be 0. */
volatile uint32_t g_rqfree_leaked;
static volatile uint32_t g_ub_last_state; /* the state actually observed by a failed CAS */

void sched_take_unblock_stats(uint32_t *cas_out, uint32_t *rqon_out, uint32_t *state_out) {
    if (cas_out)   *cas_out   = __atomic_exchange_n(&g_ub_cas_fail,  0, __ATOMIC_RELAXED);
    if (rqon_out)  *rqon_out  = __atomic_exchange_n(&g_ub_rqon_skip, 0, __ATOMIC_RELAXED);
    if (state_out) *state_out = __atomic_load_n(&g_ub_last_state, __ATOMIC_RELAXED);
}

#if RCU_TORTURE
#include "percpu.h"
/* DDR-1200 §7 (P5b arms RD, RE (f), RF): counters the sweep and the free path
 * keep in the `make smoke-rcu` build only. Declared in rcu.h. */
struct rcu_sweep_stats g_rcu_sw;
const char g_rcu_rf_name[] = "rcurf";
volatile uint32_t g_rcu_rf_on;
struct tcb *volatile g_rcu_rf_victim;
struct tcb *volatile g_rcu_rf_vunlinked;
struct tcb *volatile g_rcu_rf_acked;
uint64_t g_rcu_rf_pause_tsc;
static volatile uint8_t g_rcu_in_tick[PERCPU_MAX];   /* RD: a sweep is running here */
static volatile uint8_t g_rcu_in_act[PERCPU_MAX];    /* RE (f): an act's push is   */
static inline uint32_t rcu_t_cpu(void) {
    struct percpu *pc = this_cpu();
    return pc ? pc->cpu_idx : 0;
}
static inline uint64_t rcu_t_tsc(void) {
    uint32_t lo, hi;
    arch_cycles(lo, hi);
    return ((uint64_t)hi << 32) | lo;
}
static inline void rcu_t_max(uint64_t *p, uint64_t v) {
    uint64_t cur = __atomic_load_n(p, __ATOMIC_RELAXED);
    while (v > cur &&
           !__atomic_compare_exchange_n(p, &cur, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}
#endif

/* The CPU whose queue gets t when it is pushed from `cpu`. DDR-1186: a pinned
 * thread is queued only on its CPU. DDR-1188 A7 T6: an isolated CPU takes
 * pinned threads only. */
static int rq_home(const struct tcb *t, int cpu) {
    if (t->pin_cpu >= 0)
        return t->pin_cpu;
    if (cpu >= 0 && cpu < PERCPU_MAX && g_iso[cpu])
        return sched_bsp_idx();
    return cpu;
}

static void rq_push(int cpu, struct tcb *t) {
    if (__atomic_exchange_n(&t->rq_on, 1, __ATOMIC_ACQ_REL)) {
        __atomic_add_fetch(&g_ub_rqon_skip, 1, __ATOMIC_RELAXED);   /* DDR-936 */
        return;                        /* already queued somewhere — one queue only */
    }
    sched_place(t);
    /* Every path that makes a thread runnable comes through here, so this is
     * the one site that places it. */
    cpu = rq_home(t, cpu);
    struct rq *q = &g_rq[cpu];
#if RCU_TORTURE
    /* RE (f): a push made by the sweep's act step tries the lock first and
     * counts a miss, then takes it as usual. Every other push is unchanged. */
    uint64_t fl;
    if (g_rcu_in_act[rcu_t_cpu()]) {
        arch_irq_save(fl);
        if (!spin_trylock(&q->lock)) {
            __atomic_add_fetch(&g_rcu_sw.rq_contended, 1, __ATOMIC_RELAXED);
            spin_lock(&q->lock);
        }
    } else {
        fl = spin_lock_irqsave(&q->lock);
    }
#else
    uint64_t fl = spin_lock_irqsave(&q->lock);
#endif
    if (t->rt_head) {
        /* DDR-1188 A4 S2: an RT thread preempted by a higher priority or by
         * the throttle goes back FIRST, as POSIX puts it at the head of its
         * priority list. */
        t->rt_head = 0;
        t->rq_next = q->head;
        q->head = t;
        if (!q->tail) q->tail = t;
    } else {
        t->rq_next = 0;
        if (q->tail) q->tail->rq_next = t; else q->head = t;
        q->tail = t;
    }
    spin_unlock_irqrestore(&q->lock, fl);
}

/* Pop the first pickable thread from cpu's own FIFO (skips became-unpickable
 * entries, e.g. a thread that blocked after being enqueued). NULL if empty. */
/* Dequeue helper: pops entries until a READY one is found; non-READY entries
 * are stale and drop. Caller holds q->lock.
 * rq-2: on_cpu is NO LONGER part of the filter. Exclusion is the DEQUEUE (a
 * thread sits in exactly one queue, so exactly one CPU pops it); on_cpu now
 * only means "still executing / rsp not yet saved", and the picker
 * switch_wait_offcpu()s on it before loading that rsp. This also retires
 * rq-1's transient re-append: a READY-but-still-on-CPU thread (an unblock
 * racing its owner's switch-away) is now legitimately takeable. */
/* ---- DDR-895 (item 16): DIAGNOSTIC INSTRUMENTATION, not a scheduler --------
 *
 * Everything here OBSERVES. The pick below is unchanged FIFO. A shadow vruntime
 * is maintained and the fair-pick candidate is computed, but the FIFO answer is
 * always the one returned — so this build behaves exactly like the green tree
 * while recording what a fair picker would have done differently.
 *
 * That matters because DDR-894 was reverted for changing boot-phase progress in
 * a way its own gate could not observe. Measuring by *running* the candidate
 * would perturb the very timing under investigation.
 *
 * TWO HYPOTHESES, and they are separable only with creation/wake vruntime:
 *
 *   H1  The FS thread yields often, accrues vruntime, and is deprioritised
 *       against threads that have run less.
 *       Signature: fs thread's dbg_vruntime HIGH relative to peers; its
 *       v_at_create/v_at_wake close to its current vruntime.
 *
 *   H2  Short-lived boot/probe threads repeatedly leapfrog it because they
 *       ENTER or WAKE at a stale low vruntime relative to an advancing floor.
 *       Signature: probe threads' v_at_create/v_at_wake FAR BELOW the floor at
 *       that moment; their vruntime stays low no matter how often they run.
 *
 * H1 says "charge less / credit sleepers". H2 says "clamp entry to the floor".
 * Opposite fixes, indistinguishable from pick order alone — which is exactly
 * why the creation/wake fields are recorded.
 */
#define SCHED_TRACE_N 512

struct sched_trace_ent {
    uint64_t tick;
    uint32_t cpu;
    uint32_t fifo_tid;      /* what the REAL (FIFO) picker chose            */
    uint32_t fair_tid;      /* what a smallest-vruntime picker WOULD choose */
    uint64_t fifo_vr;
    uint64_t fair_vr;
    uint64_t floor;
    uint32_t depth;         /* runnable entries scanned                     */
};

static struct sched_trace_ent g_trace[SCHED_TRACE_N];
static uint32_t g_trace_n;              /* entries written (saturating)     */
static uint32_t g_trace_diverge;        /* count of FIFO != fair            */
static uint64_t g_trace_first_div_tick; /* first disagreement, 0 = none yet */
/* defined above rq_push */

static inline uint64_t sched_rdtsc(void) {
    uint32_t lo, hi;
    arch_cycles(lo, hi);
    return ((uint64_t)hi << 32) | lo;
}

/* DDR-1188 A11 I24, for arm C3: cycles charged to the threads pinned to each
 * CPU. Only in the test boot. */
static uint64_t g_charged[PERCPU_MAX];

uint64_t sched_charged(int cpu) {
    if (cpu < 0 || cpu >= PERCPU_MAX)
        return 0;
    return __atomic_load_n(&g_charged[cpu], __ATOMIC_RELAXED);
}

static void sched_charge_elapsed(struct tcb *t) {
    if (!t)
        return;
    /* DDR-1262: not interrupted between reading vt_in and setting it, or the clock's own charge
     * counts the same time a second time. */
    uint64_t fl;
    arch_irq_save(fl);
    if (!t->vt_in) {
        arch_irq_restore(fl);
        return;
    }
    uint64_t now = sched_rdtsc();
    /* DDR-989 §9: ONE read of vt_in, into a local. The bug this fixes was two.
     *
     * `(now > t->vt_in) ? (now - t->vt_in) : 0` loads t->vt_in TWICE, and the
     * field is plain memory. sched_charge_elapsed runs from yield() with
     * interrupts enabled, so a timer tick between the two loads can re-enter
     * the scheduler, re-dispatch THIS SAME thread, and stamp a NEWER vt_in in
     * rq_pop (`t->vt_in = sched_rdtsc()`). The guard then passes on the OLD
     * value while the subtraction uses the NEW one, and `now - vt_in_new`
     * underflows to ~2^64.
     *
     * Measured, not deduced (DDR-989 §8.4): d=18446744073709405858, i.e.
     * 2^64 - 145758, with now=53378320782 and vt_in=53378466540 — a difference
     * of exactly 145758, on pid 0 (the idle thread, the most re-dispatched
     * thread there is) with the stamping and charging cpu BOTH 0. Same cpu, so
     * this is not the unsynced-TSC story §8.4 proposed; that is refuted.
     *
     * One underflowed charge adds ~2^64/1024 = 2^54 to dbg_vruntime, which
     * g_dbg_floor latches as a monotonic maximum, which every later thread is
     * clamped to on create/wake — and the queue head then sits permanently
     * above the incumbents and is never picked again. That is the whole
     * starvation, from one torn read. */
    uint64_t in  = t->vt_in;
    uint64_t d   = (now > in) ? (now - in) : 0;
    /* DDR-989 §8.4: catch the poisoned charge IN THE ACT.
     *
     * §8.3 measured the consequence — one charge of ~1.8e19 cycles lifts
     * g_dbg_floor to ~2^54 and starves the queue head forever — but not the
     * cause. A slice is microseconds; 2^40 cycles is ~6 minutes at 3 GHz, so
     * nothing legitimate crosses it.
     *
     * RECORDS, does not print: this runs from schedule() and yield(), on hot
     * paths and under locks, and DDR-980 removed a heartbeat print for exactly
     * that reason. The values are latched once and the heartbeat emits them.
     * It also does NOT clamp d — §NON-NEGOTIABLE 3 forbids the semantic change
     * before an artefact names the cause, and clamping would destroy the
     * evidence this exists to collect.
     *
     * vt_cpu vs the charging cpu is the actual hypothesis under test: vt_in is
     * stamped in rq_pop on one cpu and differenced here on another, and the
     * `now > vt_in` guard rejects only BACKWARDS deltas — an unsynced forward
     * TSC passes straight through. If the two cpus differ on the captured
     * event, that is the mechanism; if they are the SAME cpu, it is refuted and
     * the cause is elsewhere. */
    if (d > (1ull << 40) &&
        __atomic_add_fetch(&g_vrjump_n, 1u, __ATOMIC_RELAXED) == 1u) {
        struct percpu *pc = this_cpu();
        g_vrjump_d       = d;
        g_vrjump_vtin    = in;
        g_vrjump_now     = now;
        g_vrjump_pid     = t->pid;
        g_vrjump_stampcp = t->vt_cpu;
        g_vrjump_chargcp = pc ? pc->cpu_idx : 0xFFFFFFFFu;
    }
    t->vt_in = now;
    arch_irq_restore(fl);
    if (g_sched_probe && t->pin_cpu >= 0)
        __atomic_fetch_add(&g_charged[t->pin_cpu], d, __ATOMIC_RELAXED);
    uint32_t w = t->weight ? t->weight : 1024u;
    uint64_t vr = __atomic_add_fetch(&t->dbg_vruntime, ((d >> 10) * 1024u) / w, __ATOMIC_RELAXED);
    /* The floor only rises, whoever else raises it now. */
    uint64_t floor = SH_GET(g_dbg_floor);
    while (vr > floor &&
           !__atomic_compare_exchange_n(&g_dbg_floor, &floor, vr, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}

static void sched_dbg_charge(struct tcb *t, uint64_t ticks) {
    if (!t)
        return;
    t->dbg_ticks += (uint32_t)ticks;
    sched_charge_elapsed(t);
}

/* What a fair picker WOULD choose from this queue. Pure observation: it does
 * not unlink, and its answer is discarded. */
static struct tcb *fair_candidate(struct rq *q, uint32_t *depth_out) {
    struct tcb *best = 0;
    uint64_t best_vr = 0;
    uint32_t depth = 0;
    int rt_on = __atomic_load_n(&g_rt_threads, __ATOMIC_ACQUIRE) != 0;
    for (struct tcb *c = q->head; c; c = c->rq_next) {
        if (th_state(c) != THREAD_READY)
            continue;
        if (rt_on && sched_eff_prio(c))
            continue;                    /* DDR-1188 A4 S1: RT is picked ahead */
        depth++;
        uint64_t vr = SH_GET(c->dbg_vruntime);
        if (!best || vr < best_vr) {
            best = c;
            best_vr = vr;
        }
    }
    if (depth_out)
        *depth_out = depth;
    return best;
}

/* DDR-996 §5 arm B: are the runqueues still walkable? Returns 1 if every link
 * is a plausible kernel pointer, 0 if any is not.
 *
 * Deliberately does NOT dereference a suspect pointer — the whole failure being
 * tested for is a dereference of PMM_POISON, and a checker that faults the same
 * way it is meant to detect is not a checker. It inspects the POINTER VALUE:
 * a freed page's link reads back as 0xDEADBEEFDEADBEEF, which is non-canonical
 * and fails the kernel-half test long before anything touches it. Bounded, so a
 * cycle introduced by corruption terminates instead of hanging the gate. */
/* ---- DDR-989 §4: the confirming/refuting measurement -----------------------
 *
 * DDR-989 root-caused smoke-evresize/smoke-agentpanel to vruntime being SAMPLED,
 * so a sub-tick yielder is never charged and monopolises the CPU. It has stood
 * unimplemented on purpose: §4 says the mechanism is read from source and
 * "consistency is not proof", and forbids a fix until an artefact ties the two
 * together. §NON-NEGOTIABLE 3.
 *
 * This is that instrument, and nothing more. It REPORTS; it changes no
 * scheduling decision. §4 asks for exactly two comparisons per heartbeat:
 * vruntime and pick-count for the RUNNING thread, and the same for the queue
 * HEAD that is not being picked.
 *
 *   CONFIRMS  cur_vr frozen (or far slower than wall time) while cur_pk climbs,
 *             AND head_vr strictly larger with head_pk flat.
 *   REFUTES   cur_vr advancing normally and merely lower -> weighting or entry
 *             clamping (H1/H2), an OPPOSITE fix.
 *   REFUTES   head_pk climbing too -> the queued threads ARE being picked and
 *             the stall is downstream of the scheduler entirely.
 *
 * Reads under each queue's lock and copies out scalars; touches no list. */
void sched_vr_sample(uint32_t *cur_pid, uint64_t *cur_vr, uint32_t *cur_pk,
                     uint32_t *head_pid, uint64_t *head_vr, uint32_t *head_pk) {
    *cur_pid = *cur_pk = *head_pid = *head_pk = 0;
    *cur_vr  = *head_vr = 0;
    if (current_thread) {
        *cur_pid = current_thread->pid;
        *cur_vr  = SH_GET(current_thread->dbg_vruntime);
        *cur_pk  = current_thread->dbg_picks;
    }
    /* First READY entry on any queue: the thread the fair picker would take and
     * the FIFO picker is passing over. That is the starved side of §4. */
    /* LOCK-FREE, and bounded — deliberately, matching sched_rq_depth() right
     * below, whose comment gives the reason: "a corrupt list must not hang the
     * ISR". This runs from the heartbeat, i.e. in the timer interrupt handler.
     *
     * The first draft took spin_lock_irqsave(&q->lock) here. Cross-CPU that
     * only adds ISR latency (rq_push holds the lock with interrupts off, so a
     * same-CPU self-deadlock is not possible) — but it means the timer ISR can
     * block on a lock held by a CPU that is itself wedged, which is EXACTLY the
     * condition this instrument exists to observe. A diagnostic that can hang
     * inside the fault it is diagnosing is worse than no diagnostic.
     *
     * The cost of dropping the lock is a possibly-torn read: a stale pid or a
     * vruntime from a thread being unlinked concurrently. For a per-500-tick
     * sample compared against a baseline that is an acceptable trade, and it is
     * the trade the neighbouring counter already makes. */
    for (uint32_t c = 0; c < PERCPU_MAX; c++) {
        struct tcb *e = g_rq[c].head;
        for (uint32_t n = 0; e && n < 4096u; n++) {
            if (th_state(e) == THREAD_READY && e != current_thread) {
                *head_pid = e->pid;
                *head_vr  = SH_GET(e->dbg_vruntime);
                *head_pk  = e->dbg_picks;
                return;
            }
            e = e->rq_next;
        }
    }
}

/* DDR-996 §5 arm B (v2): is this EXACT pointer still linked in any runqueue?
 *
 * The first version of arm B checked the queues for non-canonical links and the
 * mutant SURVIVED it — `caught=16` and a clean walk. The reason is that kfree()
 * returns a TCB to its slab cache, so the dangling pointer stays perfectly
 * canonical; PMM_POISON only appears once that page is recycled to the physical
 * allocator, which is many frees later. The poison in the CI artefact was the
 * eventual symptom, not the invariant.
 *
 * So this tests the invariant itself — "no runqueue references a freed TCB" —
 * and the caller checks immediately after each destroy, before any allocation
 * can reuse the address and mask it. Compares pointer VALUES; never dereferences
 * the freed TCB. */
static int rq_references(const struct tcb *t) {
    for (uint32_t c = 0; c < PERCPU_MAX; c++) {
        struct rq *q = &g_rq[c];
        uint64_t fl = spin_lock_irqsave(&q->lock);
        int hit = 0;
        struct tcb *e = q->head;
        for (uint32_t n = 0; e && n < 4096u; n++) {
            if (e == t) { hit = 1; break; }
            e = e->rq_next;
        }
        spin_unlock_irqrestore(&q->lock, fl);
        if (hit)
            return 1;
    }
    return 0;
}

int sched_rq_walk_ok(void) {
    int ok = 1;
    for (uint32_t c = 0; c < PERCPU_MAX; c++) {
        struct rq *q = &g_rq[c];
        uint64_t fl = spin_lock_irqsave(&q->lock);
        struct tcb *e = q->head;
        for (uint32_t n = 0; e && n < 4096u; n++) {
            /* NOT a high-half test. The first draft rejected anything below
             * 0xFFFFFFFF80000000 and immediately flagged a perfectly good TCB at
             * 0x07C64000 — this kernel's heap and kstacks are identity-mapped
             * LOW, which the artefact itself shows (RSP=0x07DABDD8 in the panic).
             * The property that actually distinguishes a freed link is that
             * PMM_POISON is non-canonical, which is why the fault was #GP and
             * not #PF. So test canonicality, plus the poison word itself for a
             * clearer message. */
            uint64_t v  = (uint64_t)(uintptr_t)e;
            uint64_t hi = v >> 47;
            if (v == 0xDEADBEEFDEADBEEFull || (hi != 0ull && hi != 0x1FFFFull)) {
                kputs("[rqfree] BAD link cpu="); kputdec(c);
                kputs(" ptr="); kputhex((uint64_t)(uintptr_t)e);
                kputs("\r\n");
                ok = 0;
                break;
            }
            e = e->rq_next;
        }
        spin_unlock_irqrestore(&q->lock, fl);
    }
    return ok;
}

static struct tcb *rq_unlink(struct rq *q, struct tcb *want) {
    struct tcb *prev = 0, *c = q->head;
    while (c && c != want) { prev = c; c = c->rq_next; }
    if (!c)
        return 0;
    if (prev) prev->rq_next = c->rq_next;
    else      q->head       = c->rq_next;
    if (q->tail == c) q->tail = prev;
    c->rq_next = 0;
    __atomic_store_n(&c->rq_on, 0, __ATOMIC_RELEASE);
    return (th_state(c) == THREAD_READY) ? c : 0;
}

static void sched_trace_note(struct tcb *chosen, struct tcb *fair,
                             uint32_t depth, uint32_t cpu) {
    if (!chosen)
        return;
    if (fair && fair != chosen) {
        g_trace_diverge++;
        if (!g_trace_first_div_tick)
            g_trace_first_div_tick = g_ticks;
    }
    if (g_trace_n < SCHED_TRACE_N) {
        struct sched_trace_ent *e = &g_trace[g_trace_n++];
        e->tick     = g_ticks;
        e->cpu      = cpu;
        e->fifo_tid = chosen->tid;
        e->fair_tid = fair ? fair->tid : 0;
        e->fifo_vr  = SH_GET(chosen->dbg_vruntime);
        e->fair_vr  = fair ? SH_GET(fair->dbg_vruntime) : 0;
        e->floor    = SH_GET(g_dbg_floor);
        e->depth    = depth;
    }
}

/* DDR-941: see the increment site in rq_take below. Cumulative, not drained —
 * a single strand event is one increment in a whole boot, and a drained counter
 * would report it on one heartbeat and zero forever after, which is precisely
 * how it would be missed. */
static volatile uint32_t g_rq_miss;
static volatile uint32_t g_rq_miss_state;

void sched_take_rqmiss_stats(uint32_t *miss_out, uint32_t *state_out) {
    if (miss_out)  *miss_out  = __atomic_load_n(&g_rq_miss, __ATOMIC_RELAXED);
    if (state_out) *state_out = __atomic_load_n(&g_rq_miss_state, __ATOMIC_RELAXED);
}

/* DDR-942: total entries sitting in every ready queue, and how many CPUs hold
 * at least one. On a failing boot ubcas/ubrq/rqmiss all read ZERO, which means
 * the thread was enqueued and was never dropped at pick time — so the only
 * reading left is that it is STILL QUEUED and the queue is not being drained.
 * That is the claim this measures directly. A depth that stays >0 across many
 * heartbeats while a probe reports "never ran" IS the smoking gun; a depth of
 * 0 refutes the whole "still queued" reading and sends the hunt elsewhere.
 *
 * Best-effort and lock-free ON PURPOSE: taking q->lock from the timer ISR to
 * print a diagnostic would add a real deadlock risk to every boot in order to
 * observe a rare one. A torn count is acceptable; a hung kernel is not. */
void sched_rq_depth(uint32_t *total_out, uint32_t *busy_cpus_out) {
    uint32_t total = 0, busy = 0;
    for (int c = 0; c < PERCPU_MAX; c++) {
        uint32_t n = 0;
        for (struct tcb *t = g_rq[c].head; t && n < 4096u; t = t->rq_next)
            n++;                      /* bounded: a corrupt list must not hang the ISR */
        if (n) busy++;
        total += n;
    }
    if (total_out)     *total_out     = total;
    if (busy_cpus_out) *busy_cpus_out = busy;
}

/* DDR-944: which CPU indices hold queue entries, vs which CPUs are `present`.
 * steal_pass() skips any CPU with !pc->present (sched.c:542-544), and a
 * non-present CPU is not running schedule() either — so an entry queued there
 * is drained by nobody. These two masks answer "are the stranded entries on a
 * CPU nothing can reach?" directly, which is the whole question left after
 * ubcas/ubrq/rqmiss all read zero. Same lock-free rationale as sched_rq_depth. */
/* DDR-947: preempt-path counters (cumulative) + the identity of whatever is
 * occupying the CPU. `curpid`/`curname` name the stuck thread directly; without
 * them the A2 pin says only THAT nothing is picked, never WHAT is holding on. */
static volatile uint32_t g_preempt_try;
static volatile uint32_t g_preempt_supp;

void sched_take_preempt_stats(uint32_t *try_out, uint32_t *supp_out) {
    if (try_out)  *try_out  = __atomic_load_n(&g_preempt_try,  __ATOMIC_RELAXED);
    if (supp_out) *supp_out = __atomic_load_n(&g_preempt_supp, __ATOMIC_RELAXED);
}

uint32_t sched_current_pid(void) {
    return current_thread ? current_thread->pid : 0;
}

const char *sched_current_name(void) {
    if (!current_thread)
        return "-";
    return current_thread->name ? current_thread->name : "?";
}

void sched_rq_cpumasks(uint32_t *queued_out, uint32_t *present_out) {
    uint32_t queued = 0, present = 0;
    for (int c = 0; c < PERCPU_MAX && c < 32; c++) {
        if (g_rq[c].head)
            queued |= 1u << c;
        struct percpu *pc = percpu_get((unsigned)c);
        if (pc && pc->present)
            present |= 1u << c;
    }
    if (queued_out)  *queued_out  = queued;
    if (present_out) *present_out = present;
}

static struct tcb *rq_take(struct rq *q) {
    struct tcb *t;
    while ((t = q->head)) {
        q->head = t->rq_next;
        if (!q->head) q->tail = 0;
        t->rq_next = 0;
        /* DDR-736: RELEASE so the next rq_push claimant (possibly another CPU
         * not holding THIS queue's lock) observes the unlink before its claim. */
        __atomic_store_n(&t->rq_on, 0, __ATOMIC_RELEASE);
        if (th_state(t) == THREAD_READY)
            return t;
        /* DDR-941 (DDR-936 follow-up): this entry has just been UNLINKED and its
         * rq_on cleared, and it is not READY — so it is dropped and nothing
         * re-enqueues it. That strands the thread permanently while incrementing
         * neither ubcas nor ubrq, which is exactly the hole left when those two
         * read zero on a failing run. Count it and record the state seen. */
        __atomic_add_fetch(&g_rq_miss, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_rq_miss_state, th_state(t), __ATOMIC_RELAXED);
    }
    return 0;
}

static struct tcb *rq_pop(int cpu) {
    struct rq *q = &g_rq[cpu];
    uint64_t fl = spin_lock_irqsave(&q->lock);
    /* DDR-895: snapshot the fair candidate BEFORE the unlink — after it, the
     * queue no longer contains what the picker was choosing from, and the
     * comparison would be against a different set. */
    uint32_t depth = 0;
    struct tcb *rt = 0;
    int rtq = __atomic_load_n(&g_rt_threads, __ATOMIC_ACQUIRE) != 0;
    if (rtq && !rt_throttled(cpu))
        rt = rt_candidate(q);            /* DDR-1188 A4 S1 */
    struct tcb *fair = fair_candidate(q, &depth);
    /* DDR-1188 A6 (CodeRabbit on #140): K2-throttled with no OTHER work, rank
     * the RT and eligible deadline entries rather than take the head, which
     * can be a CBS-throttled deadline entry with an eligible one behind it. */
    if (!rt && !fair && rtq)
        rt = rt_candidate(q);
    struct tcb *t = rt ? rq_unlink(q, rt) : fair ? rq_unlink(q, fair) : rq_take(q);
    if (t) {
        t->dbg_picks++;
        t->vt_in  = sched_rdtsc();
        t->vt_cpu = (uint32_t)cpu;        /* DDR-989 §8.4: who stamped it */
        sched_trace_note(t, fair, depth, (uint32_t)cpu);
    }
    spin_unlock_irqrestore(&q->lock, fl);
    return t;
}

/* DDR-1243: while this is set, each CPU runs its idle thread only, and the boot
 * CPU also this one, which is pinned to it. All others stay where they are, in a
 * queue or blocked. */
static struct tcb *g_sched_only;

static struct tcb *held_pick(int cpu, struct tcb *only) {
    struct rq *q = &g_rq[cpu];
    uint64_t fl = spin_lock_irqsave(&q->lock);
    struct tcb *t = rq_unlink(q, only);
    if (t) {
        t->dbg_picks++;
        t->vt_in  = sched_rdtsc();
        t->vt_cpu = (uint32_t)cpu;
    }
    spin_unlock_irqrestore(&q->lock, fl);
    return t;
}

/* rq-2 D2: run in the RESUMED thread's context, right after context_switch.
 * `this_cpu()->prev` names the thread the CPU we are NOW on just switched away
 * from — its stack is saved, so publish it off-CPU with a RELEASE store. This
 * pairs with the acquire spins in switch_wait_offcpu / sched_free_tcb. */
static inline void finish_task_switch(void) {
    struct percpu *pc = this_cpu();
    if (pc && pc->prev) {
        struct tcb *p = pc->prev;
        pc->prev = 0;
        __atomic_store_n(&p->on_cpu, -1, __ATOMIC_RELEASE);
    }
}

/* rq-2 D3: a picked thread may still be mid-switch-away on another CPU (its
 * rsp not yet saved). Wait for its owner's release before we load that rsp.
 * Bounded: the holder is executing a few instructions, never blocked on us. */
static inline void switch_wait_offcpu(struct tcb *t) {
    while (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) >= 0)
        arch_relax();
}

/* DDR-887: per-CPU "this CPU is inside the switch" flag. A file-local array
 * rather than a `struct percpu` field on purpose — that struct has asm-visible
 * fixed offsets (syscall_entry.asm reads %gs:56.. ) which are static-asserted in
 * percpu.c, so widening it mid-struct is a trap. */
static volatile uint8_t g_in_switch[PERCPU_MAX];

/* DDR-1139 (c): claims refused because the thread was already claimed.
 * Cumulative (never drained): one event in a whole boot must stay visible. */
volatile uint32_t g_dbl_claim;
#if OPEN2_FORCE_DD
/* DDR-1151: forced-window count (denominator for the signature catalogue). */
volatile uint32_t g_dd_forced;
#endif

/* DDR-887: the SCHEDULE-path variant of switch_wait_offcpu.
 *
 * CONFIRMED defect: every CPU can be spinning in the bare-`pause` loop above
 * with IF=0 (schedule_locked enters via local_irq_save = CLI). A CPU spinning
 * with interrupts masked cannot take its LAPIC timer, so `timer_tick` is never
 * entered on ANY CPU, `g_ticks` freezes, and every g_ticks-relative deadline in
 * the tree becomes unblockable. CI run 31837700697 shard 0: zero `[hb]` lines
 * across 180 s (~36 were due), last tick t=207, ring-3 output continuing after.
 *
 * Re-enable interrupts for ONE instruction boundary per spin so the timer can
 * fire. `g_in_switch` suppresses the reentrant `schedule()` that `sched_tick`
 * would otherwise perform on quantum expiry — we need the TICK to advance, not
 * a nested switch on a CPU that is mid-switch already.
 *
 * Safe because no lock is held here: rq-2 removed g_sched_lock from the switch
 * (see the local_irq_save comment above); sched_exit releases the topology lock
 * before calling schedule(). The stale "g_sched_lock ALREADY HELD" comments
 * further down this file predate rq-2 and do not describe the current code.
 *
 * Kept separate from switch_wait_offcpu() so sched_free_tcb's call site is
 * untouched: that runs from the reaper with interrupts ENABLED, and an
 * unconditional sti/cli loop would leave IF clear on exit, silently changing
 * the caller's interrupt state. The no-wait fast path below touches IF at all. */
/* DDR-890: per-CPU spin counter for the loop below, drained by the heartbeat.
 * This is the DISCRIMINATING measurement between the two open readings of the
 * post-DDR-887 CI pattern: (A) pre-existing flakes the freeze used to hide, vs
 * (B) a timing regression, because sched_tick skips its schedule() call while
 * g_in_switch is set and therefore suppresses preemption for the duration of
 * this spin. If the spin is rare, (B) is refuted by data rather than argument. */
static volatile uint32_t g_spin_ct[PERCPU_MAX];
/* DDR-893: calls = how often the wait was ENTERED (i.e. the pick was still
 * on-CPU); bails = how often the DDR-892 bound was hit. Together with spins they
 * separate "one long wait" from "constant short waits" — the latter is
 * thrashing, and only the counters can tell them apart. */
static volatile uint32_t g_wait_calls[PERCPU_MAX];
static volatile uint32_t g_wait_bails[PERCPU_MAX];

/* DDR-892: bound derived from what the wait is FOR (rq-2 D3): context_switch
 * saving rsp, then finish_task_switch's release store — tens of instructions.
 * 4096 is ~3 orders of magnitude above that, so a legitimate wait never trips
 * it, while the measured pathological case (~10^6, DDR-890) is cut ~250x. A
 * backstop for a violated invariant, not a tuning knob. */
#define SWITCH_WAIT_MAX_SPINS 4096u

/* Returns 1 if `t` is now off-CPU and may be switched to, 0 if the bound was
 * hit and the caller must pick something else (DDR-892). */
static inline int switch_wait_offcpu_sched(struct tcb *t, int cpu) {
    if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) < 0)
        return 1;                       /* common case: no wait, IF untouched */
    __atomic_add_fetch(&g_wait_calls[cpu], 1, __ATOMIC_RELAXED);   /* DDR-893 */
    __atomic_store_n(&g_in_switch[cpu], 1, __ATOMIC_RELEASE);
    unsigned n = 0;
    while (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) >= 0) {
        if (++n >= SWITCH_WAIT_MAX_SPINS) {
            __atomic_add_fetch(&g_wait_bails[cpu], 1, __ATOMIC_RELAXED);
            /* DDR-892: give up on this PICK, never on the invariant.
             * g_in_switch stays set until we return, so the non-reentrancy
             * guarantee of sched.c:983-989 is unbroken. */
            __atomic_store_n(&g_in_switch[cpu], 0, __ATOMIC_RELEASE);
            return 0;
        }
        __atomic_add_fetch(&g_spin_ct[cpu], 1, __ATOMIC_RELAXED);
        arch_irq_window_short();
    }
    __atomic_store_n(&g_in_switch[cpu], 0, __ATOMIC_RELEASE);
    return 1;
}

/* DDR-890: drain the spin counters. Returns the total across all CPUs since the
 * last call and reports the busiest CPU, then zeroes them — so each heartbeat
 * line describes exactly one 500-tick window. Called from the tick (BSP) only. */
uint32_t sched_take_spin_stats(uint32_t *max_out, int *max_cpu_out) {
    uint32_t total = 0, max = 0;
    int mcpu = 0;
    for (int c = 0; c < PERCPU_MAX; c++) {
        uint32_t v = __atomic_exchange_n(&g_spin_ct[c], 0, __ATOMIC_RELAXED);
        total += v;
        if (v > max) { max = v; mcpu = c; }
    }
    if (max_out)     *max_out = max;
    if (max_cpu_out) *max_cpu_out = mcpu;
    return total;
}

/* DDR-893: drain the call/bail counters alongside the spin count. */
void sched_take_wait_stats(uint32_t *calls_out, uint32_t *bails_out) {
    uint32_t calls = 0, bails = 0;
    for (int c = 0; c < PERCPU_MAX; c++) {
        calls += __atomic_exchange_n(&g_wait_calls[c], 0, __ATOMIC_RELAXED);
        bails += __atomic_exchange_n(&g_wait_bails[c], 0, __ATOMIC_RELAXED);
    }
    if (calls_out) *calls_out = calls;
    if (bails_out) *bails_out = bails;
}

/* DDR-1186: is q's head pinned to a CPU other than `self`? Caller holds
 * q->lock: the head is dereferenced. */
static int rq_head_pinned_away(struct rq *q, int self) {
    struct tcb *h = q->head;
    return h && h->pin_cpu >= 0 && h->pin_cpu != self;
}

/* rq-3: a hint — is any CPU's ready queue non-empty? A stale read is
 * harmless: a false negative is caught by the timer tick, a false positive just
 * costs one extra idle-loop iteration. Used only to close the wake/idle race.
 * DDR-1186: a queue whose head is pinned to another CPU holds nothing the
 * asking CPU may take (steal_pass skips it), so it must not keep that CPU out
 * of hlt, or an idle CPU would spin while a pinned thread waits for its own
 * CPU. That head is read under the queue's lock (trylock with IRQs off:
 * rq_push may run from an IRQ on this CPU); a busy lock counts as ready. */
static int rq_has_ready(void) {
    struct percpu *pc = this_cpu();
    int self = pc ? (int)pc->cpu_idx : 0;
    int iso = self < PERCPU_MAX && g_iso[self];
    if (__atomic_load_n(&g_sched_only, __ATOMIC_ACQUIRE))
        return 0;                      /* DDR-1243: nothing an idle CPU may take */
    for (int c = 0; c < PERCPU_MAX; c++) {
        if (!SH_GET(g_rq[c].head) || (iso && c != self))
            continue;                  /* DDR-1188 A7 T6: an isolated CPU takes nothing */
        uint64_t fl;
        arch_irq_save(fl);
        if (!spin_trylock(&g_rq[c].lock)) {
            arch_irq_restore(fl);
            return 1;
        }
        int away = rq_head_pinned_away(&g_rq[c], self);
        spin_unlock_irqrestore(&g_rq[c].lock, fl);
        if (!away)
            return 1;
    }
    return 0;
}

/* Steal one thread from another CPU's FIFO (trylock; own rq NOT held). */
/* DDR-885 (item 37): NUMA-affine steal order.
 *
 * Stealing a thread moves its working set to another CPU. Doing that WITHIN a
 * node keeps the memory local; doing it across nodes makes every subsequent
 * access remote. So same-node victims are tried first, and remote nodes only
 * when the local ones have nothing.
 *
 * This is a HINT and never a restriction. The second pass is unconditional: a
 * CPU that finds no local work still steals remotely, because an idle CPU next
 * to a loaded one on another node is a worse outcome than a remote access.
 * A NUMA-aware scheduler that let a runnable thread sit is not an optimisation,
 * it is a liveness bug.
 *
 * ONLY the victim ORDER changes. Which runqueue a thread is enqueued on is
 * deliberately untouched: that would change placement, and this subsystem is
 * under investigation for an intermittent lost-thread defect (DDR-880/884).
 * Changing placement now would make the next red impossible to attribute.
 */
static uint64_t g_steal_local, g_steal_remote;

static struct tcb *steal_pass(int self, uint32_t want_node, int same) {
    for (int c = 0; c < PERCPU_MAX; c++) {
        if (c == self || !SH_GET(g_rq[c].head))    /* a hint: looked at again under the lock */
            continue;
        struct percpu *pc = percpu_get((unsigned)c);
        if (!pc || !pc->present)
            continue;
        uint32_t cnode = numa_node_of_cpu(pc->apic_id);
        if (same != (cnode == want_node))
            continue;
        struct rq *q = &g_rq[c];
#if LOCKDEP
        if (!spin_trylock(&q->lock))     /* DDR-1209 D8: the checker sees it */
#else
        if (__atomic_test_and_set(&q->lock.v, __ATOMIC_ACQUIRE))
#endif
            continue;                    /* busy — don't convoy, next victim */
        if (rq_head_pinned_away(q, self)) {
            spin_unlock(&q->lock);       /* DDR-1186: its CPU's, not ours */
            continue;
        }
        struct tcb *t = rq_take(q);      /* transients re-appended, never dropped */
        spin_unlock(&q->lock);
        if (t && t->pin_cpu >= 0 && t->pin_cpu != self) {
            /* DDR-1186: not ours to run. rq_take cleared rq_on, so this push
             * cannot be dropped; it lands on the pin CPU's queue. */
            rq_push(t->pin_cpu, t);
            continue;
        }
        if (t) {
            if (same) SH_ADD(g_steal_local, 1);
            else      SH_ADD(g_steal_remote, 1);
            return t;
        }
    }
    return 0;
}

static struct tcb *rq_steal(int self) {
    if (self >= 0 && self < PERCPU_MAX && g_iso[self])
        return 0;                                /* DDR-1188 A7 T6 */
    struct percpu *me = percpu_get((unsigned)self);
    uint32_t node = me ? numa_node_of_cpu(me->apic_id) : 0;
    struct tcb *t = steal_pass(self, node, 1);   /* same node first */
    if (!t)
        t = steal_pass(self, node, 0);           /* then anywhere */
    return t;
}

void sched_steal_counts(uint64_t *local, uint64_t *remote) {
    if (local)  *local  = SH_GET(g_steal_local);
    if (remote) *remote = SH_GET(g_steal_remote);
}
static uint32_t next_tid = 1;
static uint32_t g_init_pid = 0;   /* 5d: PID 1; orphans reparent here, exit panics */

void sched_set_init_pid(uint32_t pid) { g_init_pid = pid; }

/* DDR-SMP-3c-locks-1: the scheduler's interrupt masking IS the scheduler
 * spinlock (irqsave variant — identical one-CPU semantics, cross-CPU exclusion
 * added). Defined here (not at schedule()) because sched_create's ring insert
 * and the topology paths (cap-2a) take it. It is NOT held across
 * context_switch any more: since rq-2 (below) schedule() only masks local IRQs
 * and takes no g_sched_lock, which the futex lock order relies on (DDR-1181
 * A1.3; DDR-1195 §4). */
static inline uint64_t irq_save(void) {
#if RCU_TORTURE
    if (g_rcu_in_tick[rcu_t_cpu()])        /* RD (DDR-1200 §7) */
        __atomic_add_fetch(&g_rcu_sw.tick_lock, 1, __ATOMIC_RELAXED);
#endif
    return spin_lock_irqsave(&g_sched_lock);
}
static inline void irq_restore(uint64_t f) {
    spin_unlock_irqrestore(&g_sched_lock, f);
}

/* rq-2: the SCHEDULE hot path no longer takes g_sched_lock at all — it only
 * masks local IRQs across the switch (context_switch preserves each thread's
 * RFLAGS, so a resumed thread comes back masked and restores below).
 * g_sched_lock now covers ring TOPOLOGY only (D5). */
static inline uint64_t local_irq_save(void) {
    uint64_t f;
    arch_irq_save(f);
    return f;
}
static inline void local_irq_restore(uint64_t f) {
    arch_irq_restore(f);
}

static void schedule(void);        /* fwd decl: thread_trampoline schedules on exit */

/* First code a freshly-created thread runs (entered via context_switch's RET).
 * current_thread is already the new thread (set by schedule before switching). */
static void thread_trampoline(void) {
    /* rq-2: a brand-new thread has no resumed schedule() frame, so IT performs
     * the finish_task_switch — releasing the thread this CPU just switched away
     * from (its stack is saved; context_switch has left it). (Before rq-2 this
     * released g_sched_lock, which the switch no longer holds.)
     *
     * DDR-1188 A12: the crafted first frame has interrupts OFF. An interrupt
     * taken before finish_task_switch may switch again; that overwrites
     * pc->prev, and the thread named there is never released. A user thread
     * keeps them off until its first iretq (I28, I29). */
    finish_task_switch();
    if (!current_thread->is_user)
        arch_irq_on();
    current_thread->entry(current_thread->arg);
    /* cap-2b D3: cooperative exit. A returning kernel thread marks itself DONE
     * and schedules away — DONE is unpickable so it never runs again. The old
     * for(;;)hlt relied on timer preemption to leave, which an un-preempted AP
     * (cap-3 pending) never gets, wedging that CPU.
     *
     * rq-2 invariant: `on_cpu` MUST NOT be cleared here. This thread is still
     * executing on its own kernel stack until schedule()->context_switch saves
     * its rsp; clearing on_cpu now would let switch_wait_offcpu()/sched_free_tcb()
     * proceed against a not-yet-saved rsp and a live stack (a use-after-free that
     * surfaces as heap corruption / kfree double-free under an SMP thread storm).
     * It is released with a RELEASE store by finish_task_switch() in whichever
     * thread next resumes on this CPU — strictly after the switch has left this
     * stack — exactly as sched_exit() relies on for ZOMBIEs. */
    __atomic_store_n(&current_thread->state, THREAD_DONE, __ATOMIC_RELEASE);
    schedule();
    for (;;)                        /* unreachable */
        arch_wait();
}

/* Shared idle-thread init (cap-2b: one per CPU). The FPU template is captured
 * once by sched_init before any init_idle runs.
 *
 * DDR-1106: `kstack_base` is now a PARAMETER rather than left at 0 by the
 * memset. An idle thread has no kmalloc'd kernel stack -- it runs on the stack
 * it was ENTERED on -- but those stacks exist and their bases are knowable, and
 * leaving the field 0 made DDR-1105's next->rsp check skip every idle thread.
 * That is the busiest target in the system: idle is what every CPU falls back to
 * whenever its runqueue drains, so across a boot it is plausibly the
 * most-switched-to thread, and therefore the frame a stale or recycled
 * next->rsp is most likely to select.
 *
 * Both stacks are EXACTLY STACK_SIZE, which is what makes this a parameter and
 * not a new per-thread size field (measured, DDR-1106 sec.2):
 *   - BSP: `kernel_stack` in boot.asm's .bss, KSTACK_SIZE equ 16384.
 *   - AP:  pmm_alloc_pages(2) -- an ORDER, not a count (pmm.h:23) -- so
 *          2^2 = 4 pages = 16,384 B, and smp.c writes the mailbox top as
 *          stack + 4 * PAGE_SIZE, exactly the end of that block.
 *
 * base == 0 remains legal and means "not covered", so a caller that cannot
 * supply one degrades to the pre-1106 behaviour rather than to a bogus window. */
static void init_idle(struct tcb *idle, int cpu, uint64_t kstack_base) {
    memset(idle, 0, sizeof(*idle));    /* zero all fields (AP idles are kmalloc'd) */
    idle->name = "idle";
    idle->state = THREAD_RUNNING;
    idle->quantum = SLICE;
    idle->caps = cap_table_create();
    idle->is_idle = 1;
    idle->pin_cpu = -1;                /* DDR-1186: memset's 0 would read as "pinned to CPU 0" */
    idle->on_cpu = cpu;                /* tid/is_user/cr3/fs_base = 0 via memset */
    idle->kstack_base = kstack_base;   /* DDR-1106; 0 == not covered, see above */
    memcpy(idle->fpu_state, fpu_init_template, sizeof idle->fpu_state);
}

void sched_init(void) {
#ifdef __x86_64__
    /* Capture a clean FPU template (SSE already enabled by cpu_enable_sse in
     * kmain, which runs before sched_init). New threads + idle copy this so the
     * first FXRSTOR loads a valid state, not zeros. */
    uint32_t mxcsr = 0x1F80u;          /* round-nearest, all exceptions masked */
    __asm__ volatile("fninit");
    __asm__ volatile("ldmxcsr %0" :: "m"(mxcsr));

    /* DDR-872 (item 18): enable XSAVE with the AVX/AVX-512 components when the
     * CPU has them, so a context switch preserves YMM/ZMM. Without this the
     * switch saves only x87+XMM via FXSAVE, and any kernel or ring-3 use of the
     * wide registers is silently corrupted across a preemption — which is why
     * DDR-871 could not use AVX in fast_memcpy.
     *
     * Order matters: CR4.OSXSAVE must be set before XSETBV, and XCR0 must be
     * set before the size query, because CPUID.0xD.0:EBX reports the size for
     * the components CURRENTLY enabled. Querying first would size the area for
     * x87+SSE and then enable more state than it can hold. */
    uint32_t xa = 0, xb = 0, xc = 0, xd = 0;
    __asm__ volatile("cpuid" : "=a"(xa), "=b"(xb), "=c"(xc), "=d"(xd)
                             : "a"(1), "c"(0));
    int have_xsave = (xc & (1u << 26)) != 0;          /* CPUID.1:ECX.XSAVE */

    if (have_xsave) {
        /* Only enable components the CPU actually supports: XSETBV #GPs on a
         * bit the CPU does not implement, which would fault the boot path. */
        __asm__ volatile("cpuid" : "=a"(xa), "=b"(xb), "=c"(xc), "=d"(xd)
                                 : "a"(0xD), "c"(0));
        uint64_t supported = ((uint64_t)xd << 32) | xa;
        uint64_t want = XCR0_X87 | XCR0_SSE;
        if (supported & XCR0_AVX)       want |= XCR0_AVX;
        if ((supported & XCR0_OPMASK) && (supported & XCR0_ZMM_HI256) &&
            (supported & XCR0_HI16_ZMM))
            want |= XCR0_OPMASK | XCR0_ZMM_HI256 | XCR0_HI16_ZMM;

        xsave_enable(want);
        g_xcr0 = want;

        /* Now the size is meaningful. */
        __asm__ volatile("cpuid" : "=a"(xa), "=b"(xb), "=c"(xc), "=d"(xd)
                                 : "a"(0xD), "c"(0));
        if (xb > FPU_STATE_MAX) {
            /* PANIC rather than truncate. A short XSAVE area is not a smaller
             * save — XSAVE writes past the end of the tcb and corrupts whatever
             * follows it, which would surface anywhere but here. */
            kputs("[fpu] PANIC: XSAVE area ");
            kputdec(xb);
            kputs(" exceeds FPU_STATE_MAX ");
            kputdec(FPU_STATE_MAX);
            kputs("\r\n");
            for (;;) arch_stop();
        }
        g_xsave_on = 1;
        kputs("[fpu] XSAVE on, area ");
        kputdec(xb);
        kputs(" bytes\r\n");
    } else {
        kputs("[fpu] XSAVE absent - FXSAVE (x87+SSE only)\r\n");
    }

    /* The start state, written down (DDR-1250). The first 512 bytes mean the same
     * to FXRSTOR and XRSTOR. For XRSTOR, XSTATE_BV = 0 gives every register its
     * initial value, except MXCSR, which it always loads from here: 0 would
     * unmask every SSE exception. */
    memset(fpu_init_template, 0, sizeof fpu_init_template);
    *(uint16_t *)(void *)fpu_init_template        = 0x037F;          /* x87 control word */
    *(uint32_t *)(void *)(fpu_init_template + 24) = 0x1F80;          /* MXCSR */
#endif                                                               /* else: all zero */

    struct tcb *idle = &idle0;          /* the BSP idle + ring anchor */
    /* DDR-1106: the BSP has run on `kernel_stack` since boot.asm:25 set rsp to
     * kernel_stack_top, and it never leaves it -- at this point it IS idle0, so
     * idle0->rsp is first written by context_switch's save ON THIS STACK. */
    init_idle(idle, 0, (uint64_t)(uintptr_t)kernel_stack);
    g_idle[0] = idle;
    idle->next = idle;                 /* ring of one */
    ARCH_SET_CURRENT(struct tcb, idle);
    __atomic_store_n(&g_sched_ready, 1, __ATOMIC_RELEASE);   /* APs may now join */
}

/* cap-2b: an AP joins the scheduler. Sets up this CPU's idle, links it into the
 * shared ring, and runs the idle loop — drain the directed mailbox (smp_run_on),
 * schedule any READY ring thread, then sleep until the next interrupt. The
 * caller (smp_ap_entry) has already loaded this AP's IDT + enabled its LAPIC.
 * Never returns. */
/* DDR-1188 A7 T2, T5. Clears IF and leaves it clear. Returns 1 when this
 * AP's tick is stopped: then the RCU counter has moved once (an idle CPU is
 * quiescent) and nohz is set. The only RCU reader on an AP runs in sched_tick,
 * which hrt_irq suppresses while stopped, so no reader runs with nohz set; a
 * future reader in an interrupt path must end the stop first. */
static int sched_nohz_enter(struct percpu *pc) {
    arch_irq_off();
    if (!pc || pc->is_bsp || !__atomic_load_n(&g_nohz, __ATOMIC_ACQUIRE))
        return 0;
    unsigned c = pc->cpu_idx < PERCPU_MAX ? pc->cpu_idx : 0;
    if (!hrt_nohz_enter()) {
        g_nz_refuse[c]++;
        return 0;
    }
    g_nz_stop[c]++;
    __atomic_fetch_add(&pc->nohz_gen, 1, __ATOMIC_SEQ_CST);     /* odd: writing */
    __atomic_store_n(&pc->nohz_t0, ktime_mono_ns(), __ATOMIC_RELAXED);
    __atomic_store_n(&pc->nohz_base, __atomic_fetch_add(&pc->ticks, 1, __ATOMIC_SEQ_CST),
                     __ATOMIC_RELAXED);
    __atomic_fetch_add(&pc->nohz_gen, 1, __ATOMIC_SEQ_CST);     /* even: stable */
    __atomic_store_n(&pc->nohz, 1, __ATOMIC_SEQ_CST);
    return 1;
}

/* DDR-1188 A7 T4, T5. IF clear. The clock moves by max(k, 1) ticks in all:
 * the entry already moved it once. */
static void sched_nohz_exit(struct percpu *pc) {
    /* Odd before hrt_nohz_exit samples the clock: a cpu_now that sampled after
     * this point fails its check and retries (CodeRabbit on #150, d83db5b). */
    __atomic_fetch_add(&pc->nohz_gen, 1, __ATOMIC_SEQ_CST);
    uint64_t k = hrt_nohz_exit();
    uint64_t t0 = __atomic_load_n(&pc->ticks, __ATOMIC_RELAXED);
    uint64_t add = k > 0 ? k - 1 : 0;
    if (add)
        __atomic_fetch_add(&pc->ticks, add, __ATOMIC_SEQ_CST);
    psi_idle_catchup(pc, t0, add + 1);
    __atomic_store_n(&pc->nohz, 0, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&pc->nohz_gen, 1, __ATOMIC_SEQ_CST);     /* even: stable */
}

/* DDR-1188 A7 T6, probe-only (SYS_SCHED_CPU op 6). Isolating moves the CPU's
 * queued unpinned entries to the BSP. Not the BSP itself. */
uint64_t sched_nohz_stat(int cpu, int which) {
    if (cpu < 0 || cpu >= PERCPU_MAX)
        return 0;
    return which == 1 ? g_nz_stop[cpu] : which == 2 ? g_nz_refuse[cpu] : g_nz_ready[cpu];
}

/* DDR-1188 A12 I39: ended threads that are off the ring and may not have left their
 * CPU yet. Counted before the unlink, so that sched_lost() misses none. */
static int g_unlinked;

/* DDR-1188 A12 I35, probe-only (SYS_SCHED_CPU op 10): how many threads are marked as
 * being on a CPU that runs another one. In the middle of a switch that is so for a
 * few instructions. A thread for which it stays so is never run again. */
int sched_lost(void) {
    int n = 0;
    uint64_t rf = rcu_read_lock();
    struct tcb *t = &idle0;                  /* never leaves the ring (DDR-1201) */
    do {
        int cpu = __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE);
        struct percpu *pc = cpu < 0 ? 0 : percpu_get((uint32_t)cpu);
        n += pc && __atomic_load_n(&pc->current, __ATOMIC_ACQUIRE) != t;
        t = rcu_dereference(t->next);
    } while (t != &idle0);
    rcu_read_unlock(rf);
    return n + __atomic_load_n(&g_unlinked, __ATOMIC_ACQUIRE);
}

/* DDR-1188 A13 I43, probe-only (SYS_SCHED_CPU op 14): four threads compare current_thread
 * with their own record. Each pins itself to the next CPU, so the end of its slice moves
 * it there. */
#define CUR_MOVES 400u
static struct { spinlock_t lk; volatile int never; uint32_t left, moves, wrong; uint64_t end; } g_cur;

static void cur_reader(void *arg) {
    (void)arg;
    uint64_t fl = local_irq_save();
    struct tcb *me = current_thread;
    local_irq_restore(fl);
    while (__atomic_load_n(&g_cur.moves, __ATOMIC_RELAXED) < CUR_MOVES && g_ticks < g_cur.end) {
        int cpu = __atomic_load_n(&me->on_cpu, __ATOMIC_RELAXED), to = cpu;
        struct percpu *pc;
        do {
            to = (to + 1) % PERCPU_MAX;
            pc = percpu_get((uint32_t)to);
        } while (!pc->present);
        me->pin_cpu = to;
        while (__atomic_load_n(&me->on_cpu, __ATOMIC_RELAXED) == cpu && g_ticks < g_cur.end)
            for (int i = 0; i < 32; i++)
                if (current_thread != me)
                    __atomic_add_fetch(&g_cur.wrong, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_cur.moves, 1, __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&g_cur.left, 1, __ATOMIC_RELEASE);
}

/* The number of moves << 32 | the number of wrong reads. */
long sched_cur_test(void) {
    g_cur.moves = g_cur.wrong = 0;
    g_cur.end = g_ticks + 2000;
    for (int i = 0; i < 4; i++) {
        __atomic_add_fetch(&g_cur.left, 1, __ATOMIC_RELAXED);
        if (!sched_create(cur_reader, 0, "cur"))
            __atomic_sub_fetch(&g_cur.left, 1, __ATOMIC_RELAXED);
    }
    uint64_t fl = spin_lock_irqsave(&g_cur.lk);
    while (__atomic_load_n(&g_cur.left, __ATOMIC_ACQUIRE))
        (void)sched_block_timeout(&g_cur.lk, &g_cur.never, 1);
    spin_unlock_irqrestore(&g_cur.lk, fl);
    return (long)((uint64_t)g_cur.moves << 32 | g_cur.wrong);
}

int sched_iso_set(int cpu, int on) {
    if (cpu < 0 || cpu >= PERCPU_MAX)
        return -1;
    struct percpu *p = percpu_get((unsigned)cpu);
    if (!p || !p->present || p->is_bsp)
        return -1;
    __atomic_store_n(&g_iso[cpu], (uint8_t)(on ? 1 : 0), __ATOMIC_SEQ_CST);
    if (!on)
        return 0;
    struct rq *q = &g_rq[cpu];
    int bsp = sched_bsp_idx();
    for (;;) {                         /* until no unpinned entry is left (CodeRabbit on #150) */
        uint64_t fl = spin_lock_irqsave(&q->lock);
        struct tcb *u = 0;
        for (struct tcb *c = q->head; c; c = c->rq_next)
            if (c->pin_cpu < 0) { u = c; break; }
        struct tcb *got = u ? rq_unlink(q, u) : 0;
        spin_unlock_irqrestore(&q->lock, fl);
        if (!u)
            break;
        if (got)
            rq_push(bsp, got);         /* rq_unlink cleared rq_on */
    }
    return 0;
}

/* ---- DDR-1243: everything but one thread stands still --------------------- */

/* Move to the boot CPU; *was is the old pin, for sched_unpin_to. */
int sched_to_boot_cpu(int32_t *was) {
    if (current_thread->sched_policy == SCHED_DEADLINE)
        return -EBUSY;                 /* DDR-1188 A5 D2: its share is per CPU */
    *was = current_thread->pin_cpu;
    current_thread->pin_cpu = sched_bsp_idx();
    yield();
    return 0;
}

void sched_unpin_to(int32_t was) { current_thread->pin_cpu = was; }

void sched_hold(int on) {
    __atomic_store_n(&g_sched_only, on ? current_thread : 0, __ATOMIC_SEQ_CST);
    smp_resched_all();
}

int sched_held(void) {
    for (int c = 0; c < PERCPU_MAX; c++) {
        struct percpu *p = percpu_get((unsigned)c);
        if (p && p->present && !p->is_bsp &&
            __atomic_load_n(&p->current, __ATOMIC_ACQUIRE) != g_idle[c])
            return 0;
    }
    return 1;
}

void sched_fpu_over_suspend(int back) {
    struct tcb *t = current_thread;
    if (back)
        fpu_restore(t->fpu_state);
    else
        fpu_save(t->fpu_state);
}

/* The TSC jumped: what runs on this CPU is charged from now on. */
void sched_slice_restart(void) {
    current_thread->vt_in = sched_rdtsc();
    rg_cpu_start(current_thread, this_cpu());
}

void sched_ap_enter(void) {
    struct percpu *pc = this_cpu();
    int cpu = pc ? (int)pc->cpu_idx : 0;

    /* The scheduler is initialized AFTER APs come online. Until it is, behave
     * like the old park loop — drain directed mailbox jobs (the boot-time
     * job-dispatch test runs before sched_init) and sleep. The acquire pairs
     * with sched_init's release so g_idle[0] + the ring are visible below. */
    while (!__atomic_load_n(&g_sched_ready, __ATOMIC_ACQUIRE)) {
        void (*fn)(void) = __atomic_load_n(&pc->job, __ATOMIC_ACQUIRE);
        if (fn) {
            fn();
            __atomic_store_n(&pc->job, (void (*)(void))0, __ATOMIC_RELEASE);
        }
        arch_sleep();
    }
    /* What sched_init did on the first CPU (DDR-1250 D1). Not in smp_ap_entry:
     * this CPU came up before sched_init had looked. */
#ifdef __x86_64__
    if (g_xsave_on)
        xsave_enable(g_xcr0);
#endif

    struct tcb *idle = (struct tcb *)kmalloc(sizeof(struct tcb));  /* heap, not BSS */
    if (!idle)
        for (;;) arch_stop();   /* no idle -> this CPU cannot schedule */
    /* DDR-1106: this AP is running on the pmm_alloc_pages(2) block the BSP
     * handed it through the trampoline mailbox; smp_start_aps recorded the base
     * before the SIPI because the allocation is out of scope here. */
    init_idle(idle, cpu, smp_ap_stack_base((unsigned)cpu));
    g_idle[cpu] = idle;

    /* Link this CPU's idle after the BSP idle anchor and adopt it as current —
     * topology, under the scheduler lock. The idle's rsp is left unseeded: it is
     * first written by context_switch's save when this CPU first switches away. */
    uint64_t fl = irq_save();
    idle->next = g_idle[0]->next;
    g_idle[0]->next = idle;
    ARCH_SET_CURRENT(struct tcb, idle);             /* this_cpu()->current */
    irq_restore(fl);

    for (;;) {
        void (*fn)(void) = __atomic_load_n(&pc->job, __ATOMIC_ACQUIRE);
        if (fn) {                      /* directed job from smp_run_on */
            fn();
            __atomic_store_n(&pc->job, (void (*)(void))0, __ATOMIC_RELEASE);
        }
        schedule();                    /* run any READY kernel thread from the ring */
        /* rq-3: advertise idle so a waker will kick us; then DOUBLE-CHECK for
         * work that may have arrived between schedule() and now (else that
         * waker saw idle==0 and skipped the kick). SEQ_CST orders the flag store
         * before the rq_has_ready load, pairing with the waker's rq_push then
         * idle read. If we still hlt, the wake IPI (or timer) breaks it.
         * DDR-1188 A7 (CodeRabbit on #150): IF is cleared before the flag, so
         * a wake IPI sent after the re-check stays pending until the sti;hlt
         * below; consumed earlier, it would leave a stopped tick to sleep up
         * to the 1 s bound with work queued. */
        arch_irq_off();
        __atomic_store_n(&pc->idle, 1, __ATOMIC_SEQ_CST);
        /* CodeRabbit on #150 (d83db5b): a job posted after the mailbox read
         * above, whose IPI was taken before the cli, is work too; without this
         * it would wait for the stop's bound (1 s) instead of a tick. */
        if (rq_has_ready() || __atomic_load_n(&pc->job, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&pc->idle, 0, __ATOMIC_SEQ_CST);
            if (cpu < PERCPU_MAX) g_nz_ready[cpu]++;
            arch_irq_on();
            continue;                  /* work appeared — steal it next schedule() */
        }
        /* DDR-1188 A7 T2-T5: maybe stop the tick. Returns with IF clear
         * either way, so a wake IPI sent after the re-check above stays
         * pending until the sti;hlt below and still breaks it. */
        int nz = sched_nohz_enter(pc);
        arch_sleep();  /* sleep until wake IPI / timer */
        if (nz) {
            arch_irq_off();
            sched_nohz_exit(pc);
            arch_irq_on();
        }
        __atomic_store_n(&pc->idle, 0, __ATOMIC_SEQ_CST);
    }
}

/* DDR-1260 P5, DDR-1261: the first CPU's idle thread. A device interrupt that makes a thread ready is followed by
 * schedule(), not by the rest of the idle thread's time slice. Off, look, sleep: as sched_ap_enter does. */
__attribute__((noreturn)) void sched_idle_first(void) {
    for (;;) {
        schedule();
        arch_irq_off();
        if (rq_has_ready())
            arch_irq_on();
        else
            arch_sleep();
    }
}

/* Core creator. `initial_state` is READY for kernel threads (fully runnable at
 * insert — no post-init) and BLOCKED for user threads (the caller sets
 * cr3/user_rip/authority, THEN sched_unblock — closing the create-then-init race
 * against a second scheduling CPU; DDR-SMP-3c-cap-2a D3). */
static struct tcb *sched_create_state(thread_fn entry, void *arg, const char *name,
                                      uint32_t initial_state) {
    struct rgroup *g;
    if (rg_mem_take(&g, RG_THREAD_PAGES) < 0)   /* DDR-1225 §13.3; B5 */
        return 0;
    struct tcb *t = (struct tcb *)kmalloc(sizeof(struct tcb));
    uint64_t base = t ? (uint64_t)(uintptr_t)kmalloc(STACK_SIZE) : 0;
    san_written((void *)(uintptr_t)base, base ? STACK_SIZE : 0);   /* pushes are not seen */
    if (!base) {
        kfree(t);
        rg_mem_give(&g, RG_THREAD_PAGES);
        return 0;
    }

    t->mem_grp = g;
    t->kstack_base = base;
    t->tid = next_tid++;
    t->state = initial_state;
    t->on_cpu = -1;                  /* not running anywhere until schedule() claims it */
    t->is_idle = 0;                  /* only the per-CPU idles set this */
    t->rq_next = 0;                  /* rq-1: not enqueued yet */
    t->rq_on = 0;
    t->switches_away = 0;            /* DDR-1118; NON-NEGOTIABLE 10 */
    t->dbg_ebadf_seen = 0;           /* DDR-946 / §0.6: kmalloc does not zero */
    t->dbg_writes = 0;               /* DDR-948 / §0.6: kmalloc does not zero */
    /* DDR-895: creation-time snapshot. H2 predicts probe threads enter FAR
     * BELOW the floor; H1 predicts entry position is irrelevant. */
    t->weight          = 1024u;
    t->vt_in           = 0;
    t->dbg_yields      = 0;
    t->sched_woke      = 0;
    t->vt_cpu          = 0;          /* DDR-989 §8.4 / §NON-NEGOTIABLE 10 */
    t->dbg_vruntime    = SH_GET(g_dbg_floor);
    t->dbg_v_at_create = t->dbg_vruntime;
    t->dbg_v_at_wake   = 0;
    t->dbg_ub_saw_idle = 0;          /* DDR-1064 / §NON-NEGOTIABLE 10 */
    t->dbg_ub_kicked   = 0;          /* DDR-1064 / §NON-NEGOTIABLE 10 */
    t->dbg_picks       = 0;
    t->dbg_ticks       = 0;
    t->block_deadline  = 0;   /* DDR-955 */
    t->wake_timed_out  = 0;   /* DDR-955 */
    t->kmx_next        = 0;   /* DDR-1181: not waiting on any kmutex */
    t->uaccess_pins    = 0;   /* DDR-1190 A1.10; kmalloc does not zero (rule 11) */
    t->ofd_held        = 0;   /* DDR-1213 P1.3 */
    t->exiting         = 0;   /* DDR-1216 P1.5 */
    t->tgid            = 0;   /* DDR-1181 P1c: set with pid by the user creators */
    t->is_thread       = 0;
    t->clear_tid       = 0;
    t->fx_lock         = 0;   /* DDR-1181 A1.3: not in a futex wait */
    t->hr_win          = 0;   /* DDR-1188 A3: no one-shot budget used; kmalloc does not zero */
    t->hr_n            = 0;
    t->hr_cpu          = 0;
    t->block_lk        = 0;   /* DDR-1200 §5.2: not in a timed wait; kmalloc does not zero */
    t->rcu_next        = 0;   /* DDR-1200 D5: not waiting for a grace period */
    t->ended           = 0;   /* DDR-1238 */
    t->pin_cpu         = -1;  /* DDR-1186: unpinned; kmalloc does not zero */
    t->sched_policy    = SCHED_OTHER;  /* DDR-1188 A4: every new thread starts OTHER */
    t->rt_prio         = 0;
    t->pi_prio         = 0;
    t->rr_left         = RR_SLICE;
    t->rt_head         = 0;
    t->kmx_held        = 0;
    t->sched_cap       = CAP_NULL;     /* DDR-1188 A4 S3: no RES_SCHED unless granted */
    t->dl_runtime      = 0;            /* DDR-1188 A5: not a deadline thread */
    t->dl_period       = 0;
    t->dl_deadline     = 0;
    t->dl_left         = 0;
    t->dl_thr          = 0;
    t->dl_bw           = 0;
    t->dl_cpu          = -1;           /* DDR-1188 A5: no deadline yet */
    t->psi_yld         = 0;            /* DDR-1188 A6: not queued by a yield */
    t->psi_mem         = 0;            /* DDR-1188 A8 M6.2: not waiting for memory */
    memset(&t->fork_snap, 0, sizeof t->fork_snap);   /* DDR-1212 */
#if LOCKDEP
    t->ld.depth        = 0;            /* DDR-1209 D3: holds nothing yet */
    t->ld.lost         = 0;
#endif
    t->blk_wait_tkt  = 0;            /* DDR-1219 A1 */
    t->blk_wait_g0   = 0;
    t->blk_wait_next = 0;            /* DDR-878: not on any slot wait list yet.
                                      * kmalloc does not zero, so an uninitialised
                                      * link here would be a garbage pointer the
                                      * block layer later dereferences. */
    t->quantum = SLICE;
    t->entry = entry;
    t->arg = arg;
    t->name = name;
    t->name_buf[0] = 0;             /* DDR-756: empty until SYS_SETNAME (kmalloc !zero) */
    /* DDR-964 §8: cap_table_create() is a kmalloc and returns NULL on failure.
     * Unchecked, it left a thread running with ->caps == NULL, against which
     * every cap_authorize() returns 0 — so every FS write came back -EPERM
     * (== -1) permanently, with nothing printed. A thread with no capability
     * table is not viable; fail the create the way the kstack allocation above
     * already does. Callers treat NULL as "failed to spawn" and say so
     * (DDR-949). */
    t->caps = cap_table_create();
    t->cred = t->caps ? cred_new_root() : 0;  /* DDR-1222 A1 §9.2 item 8 */
    if (!t->caps || !t->cred) {
        if (t->caps)
            cap_table_destroy(t->caps);
        kfree((void *)(uintptr_t)base);
        kfree(t);
        rg_mem_give(&g, RG_THREAD_PAGES);
        return 0;
    }
    t->fs_write_budget = FS_WRITE_BUDGET_DEFAULT;   /* ADR-032: full bucket */
    t->fs_budget_tick  = g_ticks;                   /* kmalloc !zero */
    t->is_user = 0;            /* kmalloc does not zero — init the user fields */
    t->pid = 0;
    t->user_rip = 0;
    t->user_stack = 0;
    t->user_arg = 0;
    t->cr3 = 0;                /* kernel master AS until a loader assigns one */
    fd_table_init(&t->fdt);    /* all fds free; user threads get stdio wired below */
    t->root_mnt = -1;          /* no filesystem root until a loader assigns one */
    t->fs_cap = 0;
    t->mm = 0;                 /* DDR-1181: a loader or the fork clone attaches one */
    t->parent_pid = 0;             /* set by sched_create_user_clone for forks */
    t->nsnum = t->nstgid = t->ns_child = 0;   /* DDR-1225 P2a */
    t->fork_retval = -1;           /* unset until a fork assigns it             */
    t->exit_status = 0;            /* set by sched_exit, collected by wait4     */
    t->reap_claimed = 0;           /* DDR-1181 §4.6: no wait4 has claimed it    */
    t->in_wait4 = 0;               /* DDR-1181 §4.6: not sleeping in wait4      */
    t->in_frozen = 0;              /* DDR-1269                                  */
    t->sig_pending = 0;            /* PROC-C: no pending signals                */
    for (int i = 0; i < 32; i++) {
        t->sig_handlers[i] = 0;
        t->sig_flags[i]    = 0;   /* DDR-1174; NON-NEGOTIABLE 10 */
        t->sig_amask[i]    = 0;
        t->sig_info[i].pid = 0; t->sig_info[i].code = 0; t->sig_info[i].status = 0;
    }
    t->sig_active = 0;
    t->sig_fpu = 0;                /* DDR-1250 A1: kmalloc does not zero */
    t->sig_mask = 0;               /* DDR-1174: nothing blocked */
    t->sig_saved_mask = 0;
    t->fs_base = 0;                /* PROC-D: no thread pointer until SYS_SET_TLS */
    t->forked = 0;                 /* 5e: normal launch unless a fork sets fork_regs */
    t->is_agent = 0;               /* L6: not an AETHER agent unless the spawner sets it */
    t->agent_caps = 0;             /* DDR-982: no action authority unless granted per
                                    * roster slot. NON-NEGOTIABLE 10 — kmalloc does not
                                    * zero, and a garbage mask here would grant an agent
                                    * every capability at once. */
    t->is_sovereign = 0;           /* L6: no CAP_SOVEREIGN unless the kernel grants it    */
    t->is_net = 0;                 /* DDR-731: no CAP_NET unless the spawner grants it    */
    t->is_ipc    = 0;              /* DDR-1033: no IPC door unless the kernel grants it */
    t->ipc_cap   = CAP_NULL;       /* DDR-1033: and no handle to go with it */
    t->is_exec   = 0;              /* DDR-1034: no executor door unless granted */
    t->exec_cap  = CAP_NULL;       /* DDR-1034: and no handle to go with it */
    t->is_ocr    = 0;              /* DDR-1149: no domain authority unless granted */
    t->ocr_cap   = CAP_NULL;
    t->is_scene  = 0;
    t->scene_cap = CAP_NULL;
    t->is_browse = 0;
    t->browse_cap = CAP_NULL;
    t->is_uiread = 0;              /* DDR-1254 */
    t->uiread_cap = CAP_NULL;
    t->is_uiinput = 0;
    t->uiinput_cap = CAP_NULL;
    t->is_shell = 0;
    t->shell_cap = CAP_NULL;
    t->is_tune = 0;
    t->tune_cap = CAP_NULL;
    t->is_memory = 0;              /* DDR-836: no CAP_MEMORY unless granted; kmalloc does
                                    * not zero, so every new field needs this line    */
    t->role_slot = 0;              /* DDR-1258 */
    t->checkpointed = 0;           /* DDR-837: not frozen                             */
    t->agent_depth = 0;            /* DDR-838: outside any agent lineage by default    */
    t->is_rewrite = 0;             /* DDR-842: no CAP_REWRITE unless granted           */
    t->run_ticks = 0;              /* DDR-735: CPU accounting starts at zero              */
    t->dispatches = 0;
    memset(&t->acct, 0, sizeof t->acct);           /* DDR-1170; NON-NEGOTIABLE 10 */
    t->fam = 0; t->fam_id = 0;                     /* DDR-1258 */
#if SAN_FUZZ
    t->cov = t->cov_prev = t->cov_irq = 0;         /* DDR-1264 */
#endif
    t->rb_log = 0; t->rb_n = 0; t->rb_pending = 0;  /* DDR-1171; NON-NEGOTIABLE 10 */
    memcpy(t->fpu_state, fpu_init_template, sizeof t->fpu_state);  /* 5d: clean FPU */

    /* Seed the stack with a context_switch frame whose RET enters the
     * trampoline, with interrupts off: the trampoline has the switch to finish
     * first and turns them on itself (DDR-1188 A12). */
    uint64_t *sp = (uint64_t *)(uintptr_t)(base + STACK_SIZE);
    ARCH_FIRST_FRAME(sp, thread_trampoline);
    t->rsp = (uint64_t)(uintptr_t)sp;

    /* Insert into the ring after the current thread — topology, under the
     * scheduler lock (cap-2a D2) so a concurrent CPU's walk/insert can't corrupt
     * the links. Uncontended on one CPU. */
    uint64_t fl = irq_save();
    t->next = current_thread->next;
    /* DDR-1200 §5: the tick sweep walks the ring with no lock. Release orders
     * every store above (state, deadline, next) before the node is reachable. */
    rcu_assign_pointer(current_thread->next, t);
    irq_restore(fl);
    /* rq-1: a READY-at-insert (kernel) thread goes straight onto this CPU's
     * ready FIFO; BLOCKED user threads are enqueued by their sched_unblock. */
    if (initial_state == THREAD_READY) {
        struct percpu *pc = this_cpu();
        rq_push(pc ? (int)pc->cpu_idx : 0, t);
    }
    return t;
}

struct tcb *sched_create(thread_fn entry, void *arg, const char *name) {
    return sched_create_state(entry, arg, name, THREAD_READY);
}

/* DDR-964: a kernel thread that is NOT runnable when this returns.
 *
 * sched_create() rq_pushes before it returns, so a caller that finishes
 * initialising the thread afterwards — notably ->arg, which thread_trampoline
 * reads as the entry argument — races every other CPU's rq_steal. Masking
 * interrupts does not help: cli silences the caller's own timer, not the other
 * three CPUs. This is the same create-then-init race sched_create_user already
 * avoids for cr3/user_rip (DDR-SMP-3c-cap-2a D3), and the remedy is the same:
 * create BLOCKED, finish initialising, then sched_unblock(). */
struct tcb *sched_create_blocked(thread_fn entry, void *arg, const char *name) {
    return sched_create_state(entry, arg, name, THREAD_BLOCKED);
}

/* Kernel-side launch for a ring-3 thread: set the ring-0 stack the CPU will use
 * for this thread's syscalls/interrupts, then drop to user mode (never returns). */
static void user_launch(void *arg) {
    (void)arg;
    struct tcb *t = current_thread;
    uint64_t ktop = t->kstack_base + STACK_SIZE;
    arch_set_kstack(ktop);
    this_cpu()->kstack_top = ktop;    /* SYSCALL stack switch reads [gs:16] (3b) */
    if (t->forked)
        signal_sigreturn(&t->fork_regs);   /* resume with the parent's full reg set, RAX=0 */
    enter_user_mode(t->user_rip, t->user_stack, t->user_arg);
}

struct tcb *sched_create_user(const char *name, uint64_t user_rip, uint64_t user_stack) {
    /* DDR-boot-authority-race + cap-2a D3: created BLOCKED *at insert* (atomic
     * under the ring lock), so no CPU can run it before the loader's caller
     * grants authority (is_sovereign/is_agent) and THEN sched_unblock()s it. */
    struct tcb *t = sched_create_state(user_launch, 0, name, THREAD_BLOCKED);
    if (!t)
        return 0;
    t->is_user = 1;
    t->pid = t->tid;
    t->tgid = t->pid;          /* DDR-1181 P1c: a process is its own group */
    t->user_rip = user_rip;
    t->user_stack = user_stack;
    fd_init_std(&t->fdt);      /* stdin/stdout/stderr -> console */
    return t;
}

void sched_fork_snap_take(struct tcb *t) {
    ARCH_SNAP_TAKE(t);
}

/* DDR-1259: SYS_SETNAME's text lies in the thread's own record, which goes when it
 * is reaped: t gets a copy. The kernel's names are constants and stay shared. */
static void name_from(struct tcb *t, const struct tcb *parent) {
    if (parent->name != parent->name_buf)
        return;
    memcpy(t->name_buf, parent->name_buf, sizeof t->name_buf);
    t->name = t->name_buf;
}

/* DDR-1222 A4 item 3: a new process can already be found by number, so its
 * credential changes under the ring lock; the old one is freed after. Takes
 * over the caller's reference to `nc`. */
void sched_swap_cred(struct tcb *t, struct cred *nc) {
    uint64_t fl = irq_save();
    struct cred *old = t->cred;
    t->cred = nc;
    irq_restore(fl);
    cred_put(old);
}

/* ---- DDR-1225 P2a: process namespaces ------------------------------------ */

static struct tcb *find_any_pid_locked(uint32_t pid);   /* below */

/* §6.3: the number `v` knows `t` by; 0 = not visible. Scheduler lock held. */
static uint32_t ns_num(const struct tcb *v, const struct tcb *t) {
    const struct pidns *ns = v->cred ? v->cred->ns : 0;
    if (!ns)
        return t->pid;
    return t->cred && t->cred->ns == ns ? t->nsnum : 0;
}

/* §7.2: `t` (new, not running yet) takes its number. tg = 0: a new process;
 * else a thread of the process with that number. Lock held. */
static int ns_join_locked(struct tcb *t, uint32_t tg) {
    struct pidns *ns = t->cred->ns;
    if (!ns)
        return 0;
    if (ns->ended)
        return -1;
    if (!tg && !ns->init_tgid) {
        ns->init_tgid = t->tgid;
        t->nsnum = 1;
    } else {
        t->nsnum = ns->next++;
    }
    t->nstgid = tg ? tg : t->nsnum;
    return 0;
}

int sched_ns_join(struct tcb *t) {
    uint64_t fl = irq_save();
    int r = ns_join_locked(t, 0);
    if (r == 0)
        current_thread->ns_child = ns_num(current_thread, t);
    irq_restore(fl);
    return r;
}

void sched_ns_unjoin(struct tcb *t) {
    uint64_t fl = irq_save();
    struct pidns *ns = t->cred->ns;
    if (ns && ns->init_tgid == t->tgid)
        ns->init_tgid = 0;
    t->nsnum = t->nstgid = 0;
    irq_restore(fl);
}

uint32_t sched_ns_out(uint32_t pid) {
    if (!current_thread->cred || !current_thread->cred->ns)
        return pid;                          /* the root namespace: as it is */
    uint64_t fl = irq_save();
    struct tcb *t = pid ? find_any_pid_locked(pid) : 0;
    uint32_t n = t ? ns_num(current_thread, t) : 0;
    irq_restore(fl);
    return n;
}

/* DDR-1258: t, which the caller has just made and which has not run, joins the
 * caller's family. Under the lock of the walk that ends a family: that walk finds
 * t, or we find its SIGKILL at the caller. */
void sched_family_join(struct tcb *t) {
    t->fam = current_thread->fam;
    uint64_t fl = irq_save();
    t->fam_id = current_thread->fam_id;
    if (signal_kill_pending(current_thread))
        __atomic_fetch_or(&t->sig_pending, 1ull << SIGKILL, __ATOMIC_SEQ_CST);
    irq_restore(fl);
}

/* DDR-1259: SYS_SETNAME's text lies in the thread's own record, which goes when it
 * is reaped: t gets a copy. The kernel's names are constants and stay shared. */
static void name_from(struct tcb *t, const struct tcb *parent) {
    if (parent->name != parent->name_buf)
        return;
    memcpy(t->name_buf, parent->name_buf, sizeof t->name_buf);
    t->name = t->name_buf;
}

struct tcb *sched_create_user_clone(struct tcb *parent, uint64_t child_cr3,
                                    const struct usnap *snap) {
    /* DDR-1212: the child's registers come from `snap`, the parent's own copy,
     * taken at the top of syscall_dispatch. The per-CPU slots (cap-4) are NOT
     * read here: sys_fork has slept by now (mm_lock, the swap-in pre-pass),
     * and any syscall entered on this CPU meanwhile rewrote them. The cli
     * guard stays for the BLOCKED-create (cap-2a D3), which keeps the child
     * unpickable until fully built. */
    uint64_t fl;
    arch_irq_save(fl);

    struct tcb *t = sched_create_state(user_launch, 0, parent->name, THREAD_BLOCKED);
    if (t) {
        name_from(t, parent);             /* NM1: delete */
        t->is_user     = 1;
        t->pid         = t->tid;
        t->tgid        = t->pid;          /* DDR-1181 P1c: the child is a new group */
        t->parent_pid  = parent->tgid;    /* children belong to the PROCESS, so any
                                           * of the parent's threads can wait4 them */
        t->user_rip    = ARCH_SNAP_PC(snap);
        t->user_stack  = ARCH_SNAP_SP(snap);
        t->user_arg    = 0;               /* child RDI=0; RAX=0 (fork ret) via enter_user_mode */
        t->cr3         = child_cr3;
        t->fork_retval = 0;
        t->root_mnt    = parent->root_mnt;
        t->fs_cap      = parent->fs_cap;  /* valid: cap_fork copies the table verbatim */
        t->fs_base     = parent->fs_base; /* PROC-D: child inherits the thread pointer */
        int sig = signal_fork_copy(t, parent);   /* DDR-1174: POSIX fork keeps dispositions + mask */
        /* DDR-1178: the child's AS is a copy of the parent's, so its mapping
         * table must be too. Left empty, the child could not munmap an inherited
         * region, and its first addr==0 mmap reused the inherited VA, missed the
         * overlap and overwrote a live (possibly shared) PTE.
         * DDR-1181: the table now lives in the child's own mm, created last
         * (below) so a failed clone never has an mm the fork path must free --
         * sys_fork destroys child_cr3 itself when this returns NULL. The charge
         * (mem_used/mem_limit) starts at zero, except in an agent's family. */
        /* DDR-838: lineage, not authority. is_agent is deliberately NOT inherited
         * (see the zeroing in sched_create), so the containment cap has to ride
         * on something fork does propagate. A child of an agent, or of anything
         * already inside an agent lineage, is one generation deeper. */
        t->agent_depth = (parent->is_agent || parent->agent_depth > 0)
                       ? parent->agent_depth + 1 : 0;
        fpu_copy(t, parent);                  /* 5d: inherit FPU */
        /* 5e: full-register fork. Resume the child with the parent's complete
         * register frame (callee-saved snapshot from syscall entry) and RAX=0,
         * via signal_sigreturn — so non-inlined code keeps a valid RBP/RBX/R12-15.
         * Caller-saved regs (RDI/RSI/RDX/RCX/R8-R11) are 0: per the syscall ABI the
         * parent's post-`syscall` code does not rely on them. */
        t->forked = 1;
        struct regs *fr = &t->fork_regs;
        memset(fr, 0, sizeof *fr);
        ARCH_FORK_FRAME(fr, snap);
        /* Replace the fresh (empty) cap + fd tables with copies of the parent's. */
        struct mm *cm = 0;
        struct cred *nc = 0;
        int bad = sig != 0 || cap_fork(parent->caps, t->caps) != 0 || fd_clone(parent, t) != 0 ||
                  !(nc = cred_dup(parent->cred));  /* DDR-1222 P1a: a copy */
        if (nc)                                    /* A1 item 16: on success too */
            sched_swap_cred(t, nc);
        int in = !bad && sched_ns_join(t) == 0;    /* DDR-1225: ended -> refused */
        if (!in || !(cm = mm_create(child_cr3))) {
            if (in)
                sched_ns_unjoin(t);
            sched_destroy(t);
            t = 0;
        } else {
            memcpy(cm->vma, parent->mm->vma, sizeof cm->vma);
            cm->mmap_next = parent->mm->mmap_next;
            cm->mmap_base = parent->mm->mmap_base;   /* DDR-1189 A1 P1-1: the child's */
            cm->stack_top = parent->mm->stack_top;   /* stack is a copy at the same VAs */
            cm->pages     = parent->mm->pages;       /* DDR-1225 §13.3: sys_fork charged it */
            /* DDR-1190 A4.4: the child is a copy of the parent's memory. */
            mm_wset_set(cm, __atomic_load_n(&parent->mm->wset_high, __ATOMIC_ACQUIRE));
            shm_fork_vmas(cm);   /* DDR-1178 A2.2: the copies are attachments */
            t->mm = cm;
            if (parent->fam) {   /* DDR-1258: sys_fork has counted the child in */
                cm->mem_used = parent->mm->mem_used;
                sched_family_join(t);
            }
            /* DDR-1188 A4 S3: fork drops RES_SCHED. cap_fork copied every
             * slot, so revoke every RES_SCHED slot in the child's table, not
             * only the one this parent thread names: a thread that missed the
             * handle's copy may fork too, and the child would otherwise find
             * the live slot through cap_find (CodeRabbit on #138). */
            for (int k = 0; k < 64; k++) {
                cap_t rs = cap_find(t->caps, RES_SCHED, SCHED_RES_ID, 0);
                if (rs == CAP_NULL || cap_revoke(t->caps, rs) != 0)
                    break;
            }
        }
    }

    if (t)
        sched_unblock(t);      /* fully built: now runnable on any CPU (cap-2a D3) */

    arch_irq_restore(fl);
    return t;
}

/* Unlink t from the circular ready ring. Caller MUST hold g_sched_lock
 * (cap-2a D2 — topology mutation is now serialized across CPUs). */
/* DDR-1181 P1c: SYS_THREAD_CREATE's tcb. Shares the creator's mm (one more
 * reference, one more live thread) and its capability table; copies what
 * DDR-1181 §3.6 says is copied (fds, signal dispositions, FPU state, root and
 * fs capability). Enters ring 3 at `entry` with RSP = stack, RDI = arg and
 * FS base = tls. Created BLOCKED and unblocked only once fully built. */
uint32_t sched_create_user_thread(struct tcb *parent, uint64_t entry, uint64_t stack,
                                  uint64_t arg, uint64_t tls, uint64_t clear_tid) {
    struct tcb *t = sched_create_state(user_launch, 0, parent->name, THREAD_BLOCKED);
    if (!t)
        return 0;
    name_from(t, parent);
    t->is_user    = 1;
    t->is_thread  = 1;
    t->pid        = t->tid;
    t->tgid       = parent->tgid;
    t->parent_pid = 0;              /* not a wait4 child: the reaper takes it */
    t->user_rip   = entry;
    t->user_stack = stack;
    t->user_arg   = arg;
    t->fs_base    = tls;
    t->clear_tid  = clear_tid;
    t->root_mnt   = parent->root_mnt;
    t->fs_cap     = parent->fs_cap;
    t->sched_cap  = parent->sched_cap;   /* DDR-1188 A4 S3: one table per process */
    t->agent_depth = parent->agent_depth;
    int sig = signal_fork_copy(t, parent);   /* §3.6: dispositions copied (P4 shares them) */
    fpu_copy(t, parent);
    if (sig != 0 || fd_clone(parent, t) != 0) {  /* §3.6: fd table copied (P4 shares it) */
        sched_destroy(t);
        return 0;
    }
    /* §3.6: ONE capability table for the process, so a drop or revoke by any
     * thread holds for all. Replace the fresh table sched_create_state made. */
    cap_table_destroy(t->caps);
    cap_table_get(parent->caps);
    t->caps = parent->caps;
    /* DDR-1222 P1a: and one credential, so a setresuid by any thread holds
     * for the whole process at once. */
    cred_get(parent->cred);              /* A9: cred_dup(parent->cred) */
    sched_swap_cred(t, parent->cred);
    /* §3.1: the shared address space. cr3 is the cached copy (tlb_shoot and the
     * context switch read it); both threads now hold the same value.
     * Joined under the topology lock, the same lock sched_exit's group-kill
     * walk holds while it fixes group_set and signals every t->mm == mm: so
     * either the walk sees this thread and kills it, or this check sees
     * group_set and the thread is never started. */
    uint64_t fl = irq_save();
    if (parent->mm->group_set || ns_join_locked(t, parent->nstgid) != 0) {   /* DDR-1225 */
        irq_restore(fl);
        sched_destroy(t);            /* drops the shared caps ref; no mm ref held */
        return 0;
    }
    mm_attach(parent->mm);
    __atomic_add_fetch(&parent->mm->live, 1, __ATOMIC_ACQ_REL);
    t->mm  = parent->mm;
    t->cr3 = parent->cr3;
    irq_restore(fl);
    /* Read the id while the thread cannot run: once unblocked it may exit on
     * another CPU and be reaped, freeing this tcb, before we return. */
    uint32_t tid = t->cred->ns ? t->nsnum : t->pid;     /* DDR-1225: as the creator sees it */
    sched_unblock(t);
    return tid;
}

#if ZANCHOR_TEST
/* ---- DDR-1201 sec.5: #115's window, held open ------------------------------
 * TEST BUILDS ONLY (`make smoke-zanchor`); 0 in every shipped kernel.
 *
 * #115 needs three things at once: a ZOMBIE that is still `current_thread` on
 * its CPU, a collector on ANOTHER CPU that has already unlinked it, and a timer
 * tick on the zombie's CPU. The product window is the `sti; pause; cli` wait in
 * switch_wait_offcpu_sched during the zombie's last switch: a few instructions.
 * za_hold() is that wait, kept open until the unlink has happened and ZA_NEED
 * ticks have landed after it. The hooks count; they repair nothing.
 *
 * The window is `sti; nop; pause; cli`, NOT the product's `sti; pause; cli`.
 * Measured in CI run 42824823328 (QEMU TCG): two CPUs spinning on the product
 * idiom here took 0 and 2 timer ticks in about 100 s. `sti` holds interrupts
 * off for one more instruction, and under TCG `pause` leaves the instruction
 * loop before that hold is dropped, so `cli` runs first. The `nop` takes the
 * one-instruction hold, and the tick is then taken before `pause`.
 *
 * g_za_unlinked is stored under g_sched_lock (sched_ring_unlink's callers hold
 * it) and read under it in sched_tick, so a counted hit is exact: at that tick
 * the victim was this CPU's current thread and was off the ring. */
#define ZA_NEED       3u     /* ticks that must land on the unlinked zombie    */
#define ZA_HOLD_TICKS 400u   /* the hold gives up after this many ticks ...    */
#define ZA_HOLD_SPINS 200000000u   /* ... or this many spins, if none arrive   */
static struct tcb *g_za_victim;            /* set by the probe, cleared by the hold */
static volatile uint32_t g_za_stage;       /* 1 = zombie holding on-CPU, 2 = over   */
static volatile uint32_t g_za_unlinked;    /* the victim is off the ring            */
static volatile uint32_t g_za_hits;        /* ticks on it while current + unlinked  */
static volatile uint32_t g_za_ok;          /* the hold ended on ZA_NEED hits        */
static volatile uint32_t g_za_escaped;     /* sweeps that ran past ZANCHOR_RING_MAX */

/* Hold the exiting victim on its CPU. Called from schedule_locked with
 * interrupts masked and NO lock held: since rq-2 schedule() takes only
 * local_irq_save(), so the collector can take g_sched_lock meanwhile. */
static void za_hold(int cpu) {
    struct percpu *pc = this_cpu();
    /* g_in_switch is set exactly as the product wait sets it, so the tick does
     * not re-enter the scheduler from here (sched_tick, DDR-887). */
    __atomic_store_n(&g_in_switch[cpu], 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_za_stage, 1u, __ATOMIC_RELEASE);
    uint64_t t0 = pc ? __atomic_load_n(&pc->ticks, __ATOMIC_RELAXED) : 0;
    uint64_t g0 = g_ticks;
    uint32_t ok = 0, spins = 0;
    for (;;) {
        if (__atomic_load_n(&g_za_unlinked, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&g_za_hits, __ATOMIC_ACQUIRE) >= ZA_NEED) {
            ok = 1;
            break;
        }
        /* Three bounds, because the first two need ticks to arrive and the
         * first CI run showed they may not: this CPU's ticks, the BSP's, and
         * a plain spin count. Any of them ends the hold as inconclusive. */
        if (!pc || __atomic_load_n(&pc->ticks, __ATOMIC_RELAXED) - t0 >= ZA_HOLD_TICKS ||
            g_ticks - g0 >= ZA_HOLD_TICKS || ++spins >= ZA_HOLD_SPINS)
            break;
        arch_irq_window_relax();
    }
    __atomic_store_n(&g_za_ok, ok, __ATOMIC_RELEASE);
    /* Retired HERE, before this tcb can be freed (sched_free_tcb waits for the
     * switch below to finish), so no later tcb at this address matches a hook. */
    __atomic_store_n(&g_za_victim, (struct tcb *)0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_za_stage, 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_in_switch[cpu], 0, __ATOMIC_RELEASE);
}
#endif

static void sched_ring_unlink(struct tcb *t) {
    struct tcb *p = t->next;
    while (p->next != t)
        p = p->next;
    __atomic_add_fetch(&g_unlinked, 1, __ATOMIC_ACQ_REL);       /* until sched_free_tcb */
    /* DDR-1200 §5: t->next is left as it is, so a lockless sweep standing on t
     * walks back into the ring. t is freed only after a grace period (D5). */
    rcu_assign_pointer(p->next, t->next);
#if RCU_TORTURE
    if (__atomic_load_n(&t->name, __ATOMIC_RELAXED) == g_rcu_rf_name)
        __atomic_add_fetch(&g_rcu_sw.rf_unlinked, 1, __ATOMIC_RELEASE);
    if (t == __atomic_load_n(&g_rcu_rf_victim, __ATOMIC_ACQUIRE))
        __atomic_store_n(&g_rcu_rf_vunlinked, t, __ATOMIC_RELEASE);
#endif
#if ZANCHOR_TEST
    if (t == __atomic_load_n(&g_za_victim, __ATOMIC_ACQUIRE))
        __atomic_store_n(&g_za_unlinked, 1u, __ATOMIC_RELEASE);
#endif
}

/* DDR-1200 D5 (C1.4 P5b): the memory of a tcb that was on the ring is freed
 * only after a grace period, because the timer-tick sweep walks the ring with
 * no lock and may be standing on it (§5). Amendment 2 point 2: both unlink
 * paths (reaper_thread, sched_destroy) push here and never wait; the reaper
 * drains. The list lock is a leaf: nothing is taken under it. */
static spinlock_t   g_rcu_defer_lock = SPINLOCK_INIT;
static struct tcb  *g_rcu_defer_head;
static uint64_t     g_rcu_defer_n;

/* The memory itself. Runs after a grace period (or, for a tcb that never
 * reached the ring, at once). */
static void sched_tcb_free_mem(struct tcb *t) {
    uint64_t kb = t->kstack_base;
    int idle = t->is_idle;
    struct rgroup *g = t->mem_grp;
    ptnode_free(t->sig_fpu);                /* DDR-1250 A1; 0 without a handler */
#if RCU_TORTURE
    /* RF: a sweep that still stood on this node would read the poison. */
    memset(t, 0xDD, sizeof *t);
#endif
    /* DDR-1106: `!t->is_idle` is LOAD-BEARING, not defensive. Since DDR-1106 an
     * idle tcb carries a real kstack_base, and NEITHER idle stack came from
     * kmalloc -- the BSP's is boot.asm's .bss `kernel_stack` and each AP's is a
     * pmm_alloc_pages(2) block -- so kfree()ing one would hand the slab
     * allocator an address it never issued. No idle can reach here TODAY
     * (enumerated: the reaper takes only THREAD_ZOMBIE, which an idle never
     * becomes, and every sched_destroy caller passes a tcb it created itself or
     * a zombie child found by pid), but that is a property of the callers, and
     * this change would make it silently load-bearing. State it here instead. */
    if (kb && !idle)
        kfree((void *)(uintptr_t)kb);
    kfree(t);
    rg_mem_give(&g, RG_THREAD_PAGES);  /* DDR-1225 §13.3; B6. No idle was charged */
}

/* DDR-1238: threads and processes that have ended and whose memory is not free yet. A
 * thread counts from its end on, because the reaper has to find it. Anything else
 * counts once it is collected. */
#define ENDED_MAX   128u                 /* from here on a start sleeps             */
#define ENDED_WAIT  100u                 /* ticks; then it goes on all the same     */
static uint64_t   g_ended_n, g_start_sleeps;
static int        g_reap_hold;           /* only the test sets it (operation 11)    */
static spinlock_t g_start_lk = SPINLOCK_INIT;

static void ended_count(struct tcb *t) {
    if (t->ended)
        return;
    t->ended = 1;
    __atomic_add_fetch(&g_ended_n, 1, __ATOMIC_RELAXED);
}

void sched_start_wait(void) {
    volatile int never = 0;
    uint64_t end = g_ticks + ENDED_WAIT;
    while (__atomic_load_n(&g_ended_n, __ATOMIC_RELAXED) >= ENDED_MAX && g_ticks < end &&
           !signal_kill_pending(current_thread)) {
        __atomic_add_fetch(&g_start_sleeps, 1, __ATOMIC_RELAXED);
        uint64_t fl = spin_lock_irqsave(&g_start_lk);
        (void)sched_block_timeout(&g_start_lk, &never, 1);
        spin_unlock_irqrestore(&g_start_lk, fl);
    }
}

long sched_ended_op(int op, long v) {
    if (op == 11)
        __atomic_store_n(&g_reap_hold, v != 0, __ATOMIC_RELEASE);
    return op == 12 ? (long)__atomic_load_n(&g_start_sleeps, __ATOMIC_RELAXED)
         : op == 13 ? (long)__atomic_load_n(&g_ended_n, __ATOMIC_RELAXED) : 0;
}

static void rcu_defer_free(struct tcb *t) {
    ended_count(t);
    uint64_t fl = spin_lock_irqsave(&g_rcu_defer_lock);
    t->rcu_next = g_rcu_defer_head;
    g_rcu_defer_head = t;
    g_rcu_defer_n++;
#if RCU_TORTURE
    rcu_t_max(&g_rcu_sw.deferred_max, g_rcu_defer_n);
    __atomic_add_fetch(&g_rcu_sw.deferred_live, 1, __ATOMIC_RELAXED);
#endif
    spin_unlock_irqrestore(&g_rcu_defer_lock, fl);
}

/* The reaper's drain: take the whole list, wait one grace period, free each
 * entry. An entry pushed after the take was unlinked before it was pushed, so
 * the next pass's grace period covers it. Kernel-thread context, IF set. */
static void sched_reap_deferred(void) {
    uint64_t fl = spin_lock_irqsave(&g_rcu_defer_lock);
    struct tcb *list = g_rcu_defer_head;
    g_rcu_defer_head = 0;
    g_rcu_defer_n = 0;
    spin_unlock_irqrestore(&g_rcu_defer_lock, fl);
    if (!list)
        return;
    synchronize_rcu();
    while (list) {
        struct tcb *n = list->rcu_next;
        sched_tcb_free_mem(list);
        __atomic_sub_fetch(&g_ended_n, 1, __ATOMIC_RELAXED);     /* DDR-1238 */
#if RCU_TORTURE
        __atomic_sub_fetch(&g_rcu_sw.deferred_live, 1, __ATOMIC_RELEASE);
#endif
        list = n;
    }
}

/* Free a thread's per-process resources (open files, cap table, kstack, TCB).
 * The kstack and the TCB go to rcu_defer_free (DDR-1200 D5); the rest is
 * released here, at once. Takes NO scheduler lock — kfree/fd_free take their own; t must already be
 * unlinked and not running anywhere. Freeing outside g_sched_lock keeps that
 * leaf lock short (the reaper otherwise held it across vmm teardown). */
static void sched_free_tcb(struct tcb *t) {
    /* rq-2 D4: the victim may still be executing on its kernel stack (a ZOMBIE
     * mid-final-switch). Wait for its owner CPU's finish_task_switch release
     * before freeing that stack — this is what replaces rq-1's
     * lock-held-across-the-exit-switch (DDR-SMP-exit-stack-race). */
    switch_wait_offcpu(t);
    __atomic_sub_fetch(&g_unlinked, 1, __ATOMIC_ACQ_REL);       /* DDR-1188 A12 I39 */
    {   /* DDR-1188 A4: an RT thread leaves g_rt_threads when it is freed. */
        uint64_t pfl = spin_lock_irqsave(&g_prio_lk);
        uint32_t before = sched_eff_prio(t);
        if (t->sched_policy == SCHED_DEADLINE && t->pin_cpu >= 0) {
            g_dl_bw[t->pin_cpu] -= t->dl_bw;   /* A5 D4: a freed thread's share */
            t->dl_bw = 0;
            t->sched_policy = SCHED_OTHER;
        }
        __atomic_store_n(&t->rt_prio, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&t->pi_prio, 0, __ATOMIC_RELAXED);
        prio_count(before, 0);
        spin_unlock_irqrestore(&g_prio_lk, pfl);
    }

    /* DDR-996: and off the RUNQUEUE, which nothing above waits for. A thread
     * carries two independent links — the all-threads ring (->next) and a
     * per-CPU ready FIFO (->rq_next). sched_exit() marks itself ZOMBIE and
     * leaves the FIFO link intact; both reap paths then call
     * sched_ring_unlink(), which walks ONLY ->next. So a thread reaped before
     * some rq_take() pass happens to pop it was freed while still linked, the
     * page was stamped with PMM_POISON, and the next walker read that poison
     * out of ->rq_next: either dereferencing it (fair_candidate, the #GP in
     * CI run 32702096039) or writing it into q->head, which corrupts that
     * CPU's queue for good.
     *
     * Safe to do here and nowhere earlier: by this point t is already off the
     * all-threads ring, so no walker can discover it to re-push it. The queue
     * is the last reference, and rq_unlink() clears rq_next and rq_on as it
     * goes, so removing it here is final.
     *
     * rq_on is a bare flag — the TCB does not record WHICH cpu queued it — so
     * this scans. That costs O(PERCPU_MAX x len) at reap time only, and is
     * guarded by one atomic load in the common case where the thread was
     * already popped. Adding a t->rq_cpu field would be cheaper here and worse
     * everywhere else: §NON-NEGOTIABLE 10 (kmalloc does not zero) makes each
     * new struct tcb field an initialiser bug waiting to happen. */
    if (__atomic_load_n(&t->rq_on, __ATOMIC_ACQUIRE)) {
        for (uint32_t c = 0; c < PERCPU_MAX; c++) {
            struct rq *q = &g_rq[c];
            uint64_t qfl = spin_lock_irqsave(&q->lock);
            struct tcb *prev = 0;
            for (struct tcb *e = q->head; e; e = e->rq_next) {
                if (e == t) {
                    if (prev) prev->rq_next = t->rq_next;
                    else      q->head       = t->rq_next;
                    if (q->tail == t) q->tail = prev;
                    t->rq_next = 0;
                    __atomic_store_n(&t->rq_on, 0, __ATOMIC_RELEASE);
                    __atomic_add_fetch(&g_rqfree_caught, 1, __ATOMIC_RELAXED);
                    break;
                }
                prev = e;
            }
            spin_unlock_irqrestore(&q->lock, qfl);
        }
    }
    for (int i = 0; i < FD_MAX; i++)
        fd_free_ex(t, i, 0);            /* DDR-1216 P1.3: empty after exit */
    if (t->rb_log)                      /* DDR-1171: the rollback log page */
        aether_rb_free(t);
    if (t->caps)
        cap_table_destroy(t->caps);     /* DDR-1181: drops a ref; threads share one */
    if (t->cred)
        cred_put(t->cred);              /* DDR-1222 P1a: likewise */
    /* DDR-1200 D5, Amendment 2 point 1: every resource above is released at
     * once, as before. Only the memory a lockless tick sweep may still be
     * reading (the tcb; the kernel stack goes with it) waits a grace period. */
    rcu_defer_free(t);
}

/* DDR-743: snapshot the index-th ring thread for SYS_GETPROCS. Walks the
 * circular ring under g_sched_lock (create/exit/reap mutate it on any CPU),
 * copies pure values into *out. A create/exit racing between indices only
 * adds/drops a row — fine for a best-effort `ps`. */
/* DDR-1001 — find the caller's reapable child, walking the ring UNDER the lock.
 *
 * sys_wait4 used to do this walk itself, in sys_wait.c, taking NO lock at all,
 * while sched_ring_unlink relinks the ring holding g_sched_lock. A lock only
 * excludes participants who take it, so the reader could follow a `->next`
 * mid-relink and never come back to `parent` — an unbounded loop reached from
 * ring 3 with IF clear (SYSCALL entry), which nothing can preempt. That is the
 * measured [apfreeze] of DDR-1001: bt[1] = sys_wait4+0x4f, the return address
 * after `callq find_zombie_child`.
 *
 * `sched_snapshot` above already established the correct pattern for this exact
 * traversal; this is the same thing for wait4's predicate. Moving the walk here
 * is what lets it take the lock at all — g_sched_lock is file-local.
 *
 * The bound is belt-and-braces, not the fix: under the lock the ring is
 * consistent and the walk terminates. If it ever does not, the ring is corrupt
 * for some other reason, and reporting that beats hanging forever.
 *
 * DDR-1181 §4.6 (R8): the zombie is CLAIMED (reap_claimed) before the lock
 * drops, so the pointer handed to wait4 cannot be taken by a second waiter or
 * by the reaper. That closes the lifetime question DDR-1001 left open here.
 */
#define WAIT4_RING_MAX 1024u   /* ~10x any observed live-thread count */

/* DDR-1181 §4.6 (R9): every thread of process `tgid` sleeping in wait4 is
 * woken to rescan. Caller holds g_sched_lock, so the ring is consistent and
 * the walk ends (as sched_exit_common's reparent walk does); a bound here
 * could skip a waiter and lose its wake. */
static void wake_wait4_locked(uint32_t tgid) {
    struct tcb *t = current_thread;
    do {
        if (t->in_wait4 && t->tgid == tgid)
            sched_unblock(t);
        t = t->next;
    } while (t && t != current_thread);
}

struct tcb *sched_wait_child(struct tcb *self, int pid, int nohang, int *err) {
    *err = -ECHILD;
    if (!self)
        return 0;
    uint64_t fl = irq_save();
    for (;;) {
        struct tcb *found = 0;
        int any = 0;
        unsigned n = 0;
        struct tcb *t = self->next;
        while (t && t != self) {
            if (++n > WAIT4_RING_MAX) {
                /* Should never happen: under g_sched_lock the ring is
                 * consistent. Report and return rather than spin. */
                irq_restore(fl);
                kputs("[ringwalk] wait4 ring inconsistent pid=");
                kputdec(self->pid);
                kputs("\n");
                return 0;
            }
            /* A claimed zombie belongs to another waiter: it is neither
             * reapable nor counted, so a second waiter on its pid gets
             * -ECHILD rather than sleeping on a child that is going. */
            if (t->parent_pid == self->tgid &&
                (pid == -1 || (pid > 0 && ns_num(self, t) == (uint32_t)pid)) &&  /* X9 */
                !t->reap_claimed) {
                any = 1;
                /* DDR-1181 §3.4, §4.7 R11: a zombie leader is reapable only once
                 * its process has finished exiting. `live == 0` and `group_set`
                 * are both published before the last thread's cleanup, so they
                 * cannot be the test; `exited` is stored last, under this lock,
                 * after the status (group_set, R6) and every cleanup step. */
                if (th_state(t) == THREAD_ZOMBIE &&
                    (!t->mm || __atomic_load_n(&t->mm->exited, __ATOMIC_ACQUIRE))) {
                    found = t;
                    break;
                }
            }
            t = t->next;
        }
        if (found) {
            found->reap_claimed = 1;   /* R8: ours alone once the lock drops */
            irq_restore(fl);
            *err = 0;
            return found;
        }
        if (!any)
            break;                     /* -ECHILD */
        if (nohang) {
            *err = -EAGAIN;
            break;
        }
        if (signal_kill_pending(self) || signal_fatal_pending(self)) {
            *err = -EINTR;             /* DDR-1269: it ends on the way out */
            break;
        }
        /* R10: BLOCKED is published under the lock the exit path wakes under,
         * so an exit on another CPU after this point cannot be missed. */
        self->in_wait4 = 1;
        sched_block_on(&g_sched_lock);
        self->in_wait4 = 0;
    }
    irq_restore(fl);
    return 0;
}

/* DDR-1269. A thread in one of these two sleeps has to see a signal. Every
 * sender holds g_sched_lock, under which both of them look and go to sleep, or
 * raises a signal for itself and is awake. */
void sched_signal_wake(struct tcb *t) {
    if (t->in_wait4 || t->in_frozen)
        sched_unblock(t);
}

/* DDR-837, DDR-1269: stay here while frozen. The flag is read under the lock
 * sched_resume_pid clears it under, so a resume is never missed. SIGKILL ends
 * the thread here; other signals wait for the resume. */
void sched_frozen_wait(void) {
    struct tcb *self = current_thread;
    uint64_t fl = irq_save();
    while (self->checkpointed && !signal_kill_pending(self)) {
        self->in_frozen = 1;
        sched_block_on(&g_sched_lock);
        self->in_frozen = 0;
    }
    int dead = self->checkpointed != 0;
    irq_restore(fl);
    if (dead)
        sched_exit(-1);                /* as yield() does; never returns */
}

void sched_unclaim_child(struct tcb *child) {
    uint64_t fl = irq_save();
    child->reap_claimed = 0;
    wake_wait4_locked(child->parent_pid);   /* they may have skipped it */
    irq_restore(fl);
}

int sched_snapshot(int index, struct procinfo *out) {
    if (index < 0 || !current_thread)
        return 0;
    uint64_t fl = irq_save();
    struct tcb *t = current_thread;
    int i = 0, found = 0;
    const int inside = current_thread->cred && current_thread->cred->ns;
    do {
        if (inside && !ns_num(current_thread, t)) {     /* DDR-1225; X2: 0 && */
            t = t->next;
            continue;
        }
        if (i == index) {
            out->pid   = ns_num(current_thread, t);
            out->ppid  = t->parent_pid;
            if (inside) {
                struct tcb *pp = t->parent_pid ? find_any_pid_locked(t->parent_pid) : 0;
                out->ppid = pp ? ns_num(current_thread, pp) : 0;
            }
            out->state = th_state(t);
            out->flags = t->is_user ? 1u : 0u;
            int k = 0;
            if (t->name)
                for (; k < 15 && t->name[k]; k++) out->name[k] = t->name[k];
            out->name[k] = 0;
            out->run_ticks  = t->run_ticks;    /* DDR-754: CPU accounting */
            out->dispatches = t->dispatches;
            found = 1;
            break;
        }
        i++;
        t = t->next;
    } while (t != current_thread);
    irq_restore(fl);
    return found;
}

void sched_destroy(struct tcb *t) {
    if (!t || t == current_thread)
        return;
    uint64_t fl = irq_save();          /* unlink under the lock ... */
    sched_ring_unlink(t);
    irq_restore(fl);
    sched_free_tcb(t);                  /* ... free outside it */
}

static int runnable(const struct tcb *t) {
    return th_state(t) == THREAD_READY || th_state(t) == THREAD_RUNNING;
}

/* rq-1: the old ring-walk pickable() is gone — the rq pop/steal paths filter
 * inline (READY && on_cpu<0; idles are never enqueued at all). USER threads
 * run on any CPU since cap-4. */

/* schedule() must be atomic against the timer: it is reached both voluntarily
 * (yield/sched_block) and from the timer IRQ (sched_tick). If a voluntary
 * schedule() ran with interrupts enabled (e.g. the yield in a driver's
 * busy-wait), a timer tick could re-enter schedule() mid-context-switch and
 * corrupt thread state. Masking interrupts here makes it non-reentrant; the
 * per-thread IF is preserved across the switch by context_switch (pushfq/popfq)
 * and the save/restore below restores the caller's IF on resume. */
/* irq_save/irq_restore (the g_sched_lock acquire/release) are defined near the
 * top of the file — sched_create and the topology paths use them too. */

/* Switch to the next runnable thread in the ring (round-robin, skipping
 * blocked/finished threads). The idle thread is always runnable, so there is
 * always something to run.
 * schedule_locked: the body. Its only caller is schedule(), which passes
 * `fl` from local_irq_save(): interrupts are masked and NO lock is held
 * (rq-2 took g_sched_lock off the switch path; see local_irq_save above).
 * The name and the old "g_sched_lock ALREADY HELD" wording date from
 * DDR-SMP-exit-stack-race, when sched_exit held the lock across its final
 * context_switch. Since rq-2, a collector is kept off a dying thread's stack
 * by on_cpu and switch_wait_offcpu, not by this lock. */
#if RCU_TORTURE
/* DDR-1200 §7 RF, the U9 window: hold an exiting RF victim on its CPU, as a
 * ZOMBIE that is still current_thread here, until the reaper on another CPU
 * has unlinked it and two ticks have landed on this CPU after that. Those are
 * the ticks a sweep anchored on current_thread would start from an unlinked
 * node (§5.3). The same idiom as DDR-1201's za_hold: `sti; nop; pause; cli`,
 * with g_in_switch set so the tick does not re-enter the scheduler. */
#define RCU_T_HOLD_TICKS 100u
#define RCU_T_HOLD_SPINS 200000000u
static void rcu_t_rf_hold(struct tcb *self, int cpu) {
    struct percpu *pc = this_cpu();
    if (!pc)
        return;
    /* Bound to this one tcb (CodeRabbit on #125): only the victim the test
     * published is held, "unlinked" means this tcb was unlinked (an unlink
     * that landed before the hold started still counts), and the
     * acknowledgement names this tcb, so no other victim's hold can be
     * counted for it. */
    __atomic_store_n(&g_in_switch[cpu], 1, __ATOMIC_RELEASE);
    uint64_t t0 = __atomic_load_n(&pc->ticks, __ATOMIC_RELAXED), tu = 0, now = t0;
    int seen = 0;
    uint32_t spins = 0;
    for (;;) {
        now = __atomic_load_n(&pc->ticks, __ATOMIC_RELAXED);
        if (!seen && __atomic_load_n(&g_rcu_rf_vunlinked, __ATOMIC_ACQUIRE) == self) {
            seen = 1;
            tu = now;
        }
        if (seen && now - tu >= 2)
            break;
        if (now - t0 >= RCU_T_HOLD_TICKS || ++spins >= RCU_T_HOLD_SPINS)
            break;
        arch_irq_window_relax();
    }
    if (seen)
        __atomic_add_fetch(&g_rcu_sw.rf_zhits, now - tu, __ATOMIC_RELAXED);
    if (seen && now - tu >= 2) {
        __atomic_add_fetch(&g_rcu_sw.rf_holds_ok, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_rcu_rf_acked, self, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_in_switch[cpu], 0, __ATOMIC_RELEASE);
}
#endif

static void schedule_locked(uint64_t fl) {
    struct tcb *prev = current_thread;
    struct percpu *pc = this_cpu();
    int cpu = pc ? (int)pc->cpu_idx : 0;
    /* DDR-1188 A6 P1 (CodeRabbit on #145): bit 1 is schedule_yield's request,
     * set with interrupts off; bit 0 marks a queued entry. Only the request is
     * read here: a stale bit 0 from the last yield-queue must not make a tick
     * preemption look like a yield. Either way the field is cleared. */
    uint32_t yld = prev->psi_yld & 2u;
    prev->psi_yld = 0;
    rg_cpu_charge(prev, pc);       /* DDR-1225 §12.3; J2: not here */

#if ZANCHOR_TEST
    /* DDR-1201 sec.5: before the pick, so no thread popped from this CPU's queue
     * is kept waiting in our hands (the collector or the probe may be next).
     * No lock is held here: schedule() entered with local_irq_save() only. */
    if (prev == __atomic_load_n(&g_za_victim, __ATOMIC_ACQUIRE) &&
        th_state(prev) == THREAD_ZOMBIE)
        za_hold(cpu);
#endif
#if RCU_TORTURE
    if (prev == __atomic_load_n(&g_rcu_rf_victim, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&prev->state, __ATOMIC_ACQUIRE) == THREAD_ZOMBIE)
        rcu_t_rf_hold(prev, cpu);
#endif

    /* rq-1: O(1) pick — own FIFO first, then steal; no more ring scan. Safe
     * against the resume-before-save hazard because the switch below still
     * runs under g_sched_lock (held here): a thief that pops `prev` right
     * after we re-enqueue it below still serializes its own switch behind this
     * lock's handoff release, by which time context_switch has saved prev->rsp
     * (the exit-stack-race argument, applied to preemption). */
    struct tcb *only = __atomic_load_n(&g_sched_only, __ATOMIC_ACQUIRE);
    if (only && prev == only && th_state(prev) == THREAD_RUNNING) {
        local_irq_restore(fl);         /* DDR-1243: nobody to share the CPU with */
        return;
    }
    struct tcb *next = only ? held_pick(cpu, only) : rq_pop(cpu);
    if (!next && !only)
        next = rq_steal(cpu);
    if (!next) {
        /* Empty queues. The own idle is never enqueued but IS a real context
         * (the BSP idle runs sched_demo/main work): a non-idle prev must still
         * round-robin THROUGH it (prev re-queues below), or a yield loop would
         * starve it — the cap-2b lesson, rq edition. Only the idle itself may
         * "keep running" here. */
        if (prev == g_idle[cpu] && runnable(prev)) {
            local_irq_restore(fl);
            return;
        }
        next = g_idle[cpu];
    }

    /* rq-2: prev's on_cpu STAYS set until its stack is saved — it is released
     * by finish_task_switch() in whichever thread resumes on this CPU. A thief
     * that pops prev from the queue below spins in switch_wait_offcpu() until
     * then, so it can never load a stale prev->rsp. Exclusion against
     * double-run is the dequeue, not on_cpu (rq_take). */
    /* DDR-1139 (b): we popped OUR OWN token. That happens whenever
     * sched_unblock made prev READY -- and pushed it -- before prev's own
     * schedule() ran (the ordinary block-then-wake race), and this CPU then
     * popped or stole that very entry. We are its only holder, so keep running.
     * Before DDR-1139 this fell through to switch_wait_offcpu_sched(prev), which
     * waited on this CPU's OWN on_cpu until the 4096-spin bail (hunt 35963517515
     * lane 15: calls == bails in every heartbeat window). */
#if !OPEN2_FORCE_DD   /* DDR-1151: the mutant restores the pre-fix self-wait */
    if (next == prev) {
        if (th_state(prev) == THREAD_READY) {
            __atomic_store_n(&prev->state, THREAD_RUNNING, __ATOMIC_RELEASE);
            local_irq_restore(fl);
            return;
        }
        next = g_idle[cpu];            /* not READY: never run it; fall to idle */
        if (next == prev) {
            local_irq_restore(fl);
            return;
        }
    }
#endif

    /* DDR-1139 (a): re-queue prev ONLY on this function's own RUNNING->READY
     * transition. A prev that entered ALREADY READY was made READY by
     * sched_unblock, which pushed its token at that moment; if another CPU has
     * since popped that token (rq_on == 0, it is spinning on prev->on_cpu below)
     * a second rq_push here SUCCEEDS and creates a SECOND live token. Two pickers
     * then both see on_cpu < 0 when prev is saved and both claim it -- one thread
     * running on two CPUs on one kernel stack (hunt 35963517515 lane 5:
     * rq_on=1 disp=44 saves=42). Measured on the pre-fix tree: the duplicate
     * push occurs in an ordinary healthy smoke-smpuser boot (DDR-1139 sec.3).
     * The three places that make a thread READY -- create, here, sched_unblock
     * -- each push exactly once for their own transition. */
#if OPEN2_FORCE_DD
    /* DDR-1151 MUTANT, NEVER SHIPPED (default 0): the PRE-DDR-1139 re-queue
     * verbatim, plus a bounded spin (N < the 4096 wait bail) when the push
     * actually created a SECOND token, so another CPU has room to pop it and
     * wait beside the first token's holder. Pre-fix code, wider window. */
    {
        int dd_entered_ready = (th_state(prev) == THREAD_READY);
        if (th_state(prev) == THREAD_RUNNING)
            __atomic_store_n(&prev->state, THREAD_READY, __ATOMIC_RELEASE);
        if (th_state(prev) == THREAD_READY && !prev->is_idle) {
            int was_on = __atomic_load_n(&prev->rq_on, __ATOMIC_ACQUIRE);
            prev->psi_yld = yld ? 1u : 0u;
            rq_push(cpu, prev);
            if (dd_entered_ready && !was_on) {
                __atomic_add_fetch(&g_dd_forced, 1, __ATOMIC_RELAXED);
                for (int dd_i = 0; dd_i < OPEN2_FORCE_DD; dd_i++)
                    arch_relax();
            }
        }
    }
#else
    if (th_state(prev) == THREAD_RUNNING) {
        __atomic_store_n(&prev->state, THREAD_READY, __ATOMIC_RELEASE);
        if (!prev->is_idle) {
            prev->psi_yld = yld ? 1u : 0u;   /* DDR-1188 A6 P1: queued by its own yield? */
            rq_push(cpu, prev);    /* rq-1: a preempted-but-runnable prev re-queues */
        }
    }
#endif

    /* next may still be mid-switch-away on another CPU: wait for its release
     * before we touch its rsp. next != prev here: DDR-1139 (b) above handles the
     * self-pick. (This comment used to say the keep-running case guaranteed
     * that; it did not -- see DDR-1139 sec.2.) */
    /* DDR-887: ticks must keep advancing while we wait.
     * DDR-892: and the wait is bounded — if `next` is still mid-switch-away on
     * another CPU after the bound, put it back and run this CPU's idle instead
     * of burning ~10^6 pause iterations with preemption suppressed. `next` stays
     * runnable and is picked again later by whichever CPU can actually take it;
     * idle is never enqueued and never runs elsewhere, so it needs no wait. */
    if (!switch_wait_offcpu_sched(next, cpu)) {
        if (!next->is_idle)
            rq_push(cpu, next);            /* contended: let someone else take it */
        next = g_idle[cpu];
        if (next == prev) {                /* already on idle — nothing to switch to */
            local_irq_restore(fl);
            return;
        }
    }
    /* DDR-1139 (c): the claim is EXCLUSIVE. switch_wait_offcpu_sched saw
     * on_cpu < 0; only another claimer can have changed it since, which means a
     * second token for this thread exists. The other claimer owns it: drop ours
     * (no push) and run idle. After (a) and (b) this should never fire; if it
     * does, dblclaim= in [hb] makes the remaining token source an ARTEFACT
     * instead of a silent double run. Idle is never queued and runs only here. */
#if !OPEN2_FORCE_DD || OPEN2_FORCE_DD_KEEPCAS   /* DDR-1151: mutant drops (c) */
    if (!next->is_idle) {
        int expect = -1;
        if (!__atomic_compare_exchange_n(&next->on_cpu, &expect, cpu, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_add_fetch(&g_dbl_claim, 1, __ATOMIC_RELAXED);
            next = g_idle[cpu];
            if (next == prev) {
                local_irq_restore(fl);
                return;
            }
        }
    }
#endif
    next->on_cpu = cpu;
    __atomic_store_n(&next->state, THREAD_RUNNING, __ATOMIC_RELEASE);
    next->dispatches++;            /* DDR-735: switch-in count (under the claim) */
    if (next->is_user && pc && !pc->is_bsp)
        g_user_on_ap = 1;          /* cap-4 proof: a ring-3 thread claimed by an AP
                                    * (flag only — no console I/O under the lock) */
    ARCH_SET_CURRENT(struct tcb, next);
    rg_cpu_start(next, pc);    /* DDR-1225 §12.3 */
    if (next->is_user) {       /* point the CPU at this thread's ring-0 stack */
        uint64_t ktop = next->kstack_base + STACK_SIZE;
        arch_set_kstack(ktop);
        this_cpu()->kstack_top = ktop;    /* SYSCALL stack switch reads [gs:16] (3b) */
        /* PROC-D (ADR-023): restore this thread's FS base. tcb->fs_base is the sole
         * authority (only SYS_SET_TLS changes it), so restore-on-switch-in is both
         * necessary and sufficient — no save in context_switch is needed. */
        arch_switch_tls(next->fs_base);
    }
    /* Switch address spaces if the next thread lives in a different one. Kernel
     * stacks are identity-mapped in every AS, so this is safe before the stack
     * switch in context_switch. cr3 == 0 means the kernel master AS. */
    uint64_t kmaster = vmm_kernel_cr3();
    uint64_t prev_cr3 = prev->cr3 ? prev->cr3 : kmaster;
    uint64_t next_cr3 = next->cr3 ? next->cr3 : kmaster;
    if (next_cr3 != prev_cr3)
        arch_space_set(next_cr3);
    /* 5d (ADR-023 §D8) + DDR-740: per-thread FPU save/restore, but only ACROSS
     * user threads. The kernel is -mgeneral-regs-only (no SSE even in string
     * ops), so kernel threads never touch the x87/SSE register file — saving or
     * restoring it for a kernel-involved switch is pure waste (two 512-byte
     * FX ops). Save the outgoing state only if it may be dirty (prev is a user
     * thread); restore the incoming state only if it will be read (next is a
     * user thread). A user thread thus always sees its own state (U->K saves U;
     * K->V restores V), while kernel threads — which cannot observe the register
     * file — are skipped. smoke-fpu (two ring-3 XMM users) is the correctness
     * gate. Nothing between here and context_switch touches the FPU. */
    if (prev->is_user)
        fpu_save(prev->fpu_state);
    if (next->is_user)
        fpu_restore(next->fpu_state);
    /* rq-2 D2: name the outgoing thread for whoever resumes on THIS CPU. */
    if (pc)
        pc->prev = prev;
    /* DDR-1105: validate next->rsp before handing the CPU to it.
     *
     * DDR-1099 resolved an OPEN-2 [apfreeze] to a #DB raised by a TF bit that
     * context_switch's popf restored out of this very frame, and narrowed it to
     * one sentence: next->rsp did not point at the frame context_switch saved.
     * Two independent slots held values from elsewhere on that stack --
     * RFLAGS = 0x2702 (TF|IF|DF, IOPL 2), which NEITHER legitimate writer can
     * produce (sched_create seeds the constant 0x002; pushfq captures a kernel
     * thread's live flags, which have no TF, no DF and IOPL 0), and R15 holding
     * a finish_task_switch return address where a real frame holds the address
     * after the kernel's only `call context_switch`.
     *
     * WHAT THIS CATCHES THAT THE #DB DOES NOT. Today a corrupt frame is
     * diagnosable only when it happens to set TF. DDR-1099 sec.6 named the other
     * case while arguing against masking TF: a frame equally wrong whose RFLAGS
     * slot is benign yields "an undiagnosable jump into nowhere" -- the ret
     * returns to a stale address with no exception, no banner and nothing to
     * resolve. Those are presumably the commoner cases, since only a minority of
     * garbage words have bit 8 set, and this turns them into a named line.
     *
     * ORDER IS LOAD-BEARING: alignment and bounds are exactly what make the
     * RFLAGS load safe, so they come FIRST. Reversing them would make a detector
     * into a second fault source -- the defect DDR-1079 fixed in the panic
     * backtrace walker.
     *
     * THE kstack_base == 0 SKIP IS NOT OPTIONAL, and what it now skips is
     * NARROWER THAN WHEN DDR-1105 WROTE IT. That text read: "init_idle() memsets
     * the whole tcb and never assigns kstack_base, so EVERY idle thread ... has
     * base 0 ... The cost is a stated coverage limit: a corrupt rsp on an idle
     * tcb is not covered." DDR-1106 CLOSED THAT GAP -- init_idle now takes the
     * base as a parameter (boot.asm's `kernel_stack` for the BSP, the
     * pmm_alloc_pages(2) block for each AP, both exactly STACK_SIZE), so idle
     * threads ARE covered and idle is the most-switched-to thread in the system.
     *
     * The skip stays because base == 0 still means "no window can be derived",
     * which is the SAFE answer for any future tcb reaching here without one --
     * smp_ap_stack_base() returns 0 for an unknown index deliberately, so a
     * bad index degrades to "not covered" rather than to a bogus window.
     *
     * MASK = TF|DF|IOPL (0x3500), each justified separately: TF is set only by a
     * debugger and there is none; `std` appears NOWHERE in this tree so DF is
     * never set; kernel threads run at IOPL 0 and nothing writes RFLAGS.IOPL.
     * The arithmetic flags and IF are deliberately NOT masked -- pushfq captures
     * whatever the outgoing thread's last arithmetic left, and IF varies, so
     * requiring one exact value would fire constantly.
     *
     * DDR-1115 ADDED TWO ARCHITECTURAL CLAUSES BESIDE THAT MASK, and the mask
     * is KEPT rather than replaced. The instrument fired for the first time on
     * a5d876e (CI 34742104493 shard 6) and the artefact showed the RFLAGS slot
     * holding a STACK ADDRESS -- rsp + 0x30, inside the thread's own stack --
     * which the mask caught only because that address happened to carry IOPL
     * bits. The mask asks "could THIS kernel have produced these bits"; bit 1
     * (reserved-ONE) and bits 22..63 (reserved-ZERO) ask whether ANY pushfq on
     * this ISA could have, so they cannot fire on a legitimate slot. See the
     * clause itself for the enumeration that sizes the gap.
     *
     * COST, against the shape DDR-1047 actually refused: that was an rdtsc PAIR
     * (partially serialising) on EVERY spin_lock acquisition, ~1.9M per 5,000
     * ticks. This is three loads, an add, five compares and five branches, never
     * taken on a healthy boot and so perfectly predicted. The nearest accepted
     * precedent is DDR-1090, which added two loads and a branch inside yield().
     * Opt-in is NOT the escape (DDR-1010/1043: guaranteed OFF in CI, the only
     * place OPEN-2 has ever appeared). NOT exonerated in advance either: this
     * changes timing on the path OPEN-2 lives in, so if the signature moves,
     * this commit is a candidate -- "the diff is elsewhere" is not an argument
     * (DDR-1042). */
    if (next->kstack_base) {
        uint64_t nrsp  = next->rsp;
        uint64_t nbase = next->kstack_base;
        /* 8 quadwords: RFLAGS, r15, r14, r13, r12, rbp, rbx, return address --
         * read off context.asm's push/pop sequence, not assumed. */
        /* DDR-1118 sec.8: the window bound is computed SEPARATELY and
         * UNCONDITIONALLY. It used to be the second and third terms of one
         * `||` chain, which SHORT-CIRCUITS: a misaligned nrsp set `bad` at the
         * first term and the two comparisons were never evaluated -- while
         * DDR-1116's emit block went on to dereference nrsp+0x08 and nrsp+0x38
         * anyway. So a pointer that was BOTH misaligned AND outside the stack
         * was followed in the report path, which is DDR-1079's defect exactly
         * (the panic backtrace walker faulted mid-report and cost the machine a
         * CPU) reintroduced by the change that cited DDR-1079 as its reason for
         * care. DDR-1116 sec.4's claim that "clause 3 proved nrsp + 64 <=
         * nbase + STACK_SIZE BEFORE any dereference" was true of the RFLAGS
         * read, which is guarded by `!bad`, and FALSE of its own two reads. */
        int outside = (nrsp < nbase) || (nrsp + ARCH_FRAME_BYTES > nbase + STACK_SIZE);
        int bad = (nrsp & ARCH_FRAME_ALIGN) || outside;
        uint64_t fl_slot = 0;
        if (!bad) {
            /* Safe ONLY because the two checks above passed. pushfq is the LAST
             * push, so the RFLAGS slot is at [rsp + 0] -- which is why DDR-1099's
             * faulting popf was the FIRST restore instruction. */
            fl_slot = *(const volatile uint64_t *)(uintptr_t)(nrsp + ARCH_FRAME_FLAGS);
            /* THREE TESTS, OR-ed; the printed rflags= value says which tripped
             * (DDR-1115 sec.4 -- the same way DDR-1105's two mutants were told
             * apart by that field rather than by adding a second one).
             *
             * (a) the TF|DF|IOPL mask above: a POLICY test, asking "could THIS
             *     kernel have produced these bits". Kept, not replaced -- it is
             *     the clause that caught DDR-1115's occurrence, and it still
             *     covers a word that is flags-SHAPED but carries a bit nothing
             *     here ever sets.
             *
             * (b) bit 1 is architecturally RESERVED-ONE on x86_64 and (c) bits
             *     22..63 are RESERVED-ZERO, so pushfq stores them set and clear
             *     respectively, and sched_create's 0x002 seed satisfies both.
             *     These ask the strictly stronger question -- "could ANY pushfq
             *     on this ISA have produced this word" -- so they cannot fire on
             *     a legitimate slot, which is what makes them free to add on a
             *     path where a false positive halts a CPU.
             *
             * WHY BOTH KINDS: DDR-1115 sec.3.1 enumerated every 8-aligned address
             * inside the stack the artefact named. 128 of 2048 -- the low 4 KiB,
             * where IOPL reads 0 -- DEFEAT the mask; ZERO defeat (b) or (c). So
             * the mask caught that occurrence partly by where the bad pointer
             * happened to land, and a corrupt frame in the lower quarter of its
             * own stack would have been taken. */
            if (ARCH_FRAME_BAD(fl_slot))
                bad = 1;
        }
        if (bad) {
            /* schedule_locked runs with IF clear (no lock held since rq-2), and no
             * panic() is exposed to this file, so follow sched_exit's precedent
             * for an unrecoverable scheduler state. ONE kline emit (DDR-1055: a
             * composite built from several kputs can be spliced by another CPU).
             * Continuing is not an option -- continuing IS the undiagnosable
             * jump this exists to prevent. */
            arch_irq_off();
            kline k; kline_init(&k);
            kline_s(&k, "[schedcheck] next->rsp invalid tid=");
            kline_d(&k, next->tid);
            /* DDR-1115 sec.4: nothing else in any capture prints a tid, so tid=
             * alone is UNRESOLVABLE -- that DDR could not say which thread its
             * artefact named. pid is a plain uint in the tcb this block already
             * reads three fields from, and pids appear throughout every boot log,
             * so it makes the halted thread correlatable. pid == 0 is itself an
             * answer ("kernel thread"), not a missing one. The NAME is
             * deliberately NOT printed: ->name is a POINTER, and walking it out
             * of a tcb this check has just declared untrustworthy is DDR-1079's
             * defect (the panic walker faulted mid-report and cost a CPU). */
            kline_s(&k, " pid=");      kline_d(&k, next->pid);
            kline_s(&k, " rsp=");      kline_x(&k, nrsp);
            kline_s(&k, " base=");     kline_x(&k, nbase);
            kline_s(&k, " rflags=");   kline_x(&k, fl_slot);
            /* DDR-1116: the frame is EIGHT quadwords and this line used to print
             * ONE of them, so DDR-1115 could get as far as "only the frame's
             * CONTENT is wrong" and no further -- strictly LESS than the panic
             * dump DDR-1099 read, which had TWO independent witnesses (RFLAGS
             * and R15) and needed both to say what it said.
             *
             * The RETURN slot is the sharpest witness the frame offers because
             * its legal set has EXACTLY TWO members, measured in this binary
             * rather than carried from another (INV.18): the address after the
             * kernel's ONLY `call context_switch`, and &thread_trampoline from
             * the seed at :1182 -- the only two sites in the tree that write a
             * return address into a frame (fork does NOT construct one; it
             * reuses this same seed via sched_create_state). So it separates
             * the two hypotheses that are TODAY THE SAME OBSERVATION: a REAL
             * frame with corrupt content (ret reads one of the two) from a
             * pointer that does not address a frame at all (ret reads neither)
             * -- different defects with different fixes. r15 is printed beside
             * it as the second witness, DDR-1099's own pair; the seed writes 0
             * to all six GP slots, so 0 there is itself an answer.
             *
             * SAFE BY THE CLAUSES THAT ALREADY RAN, not by a new argument:
             * clause 3 proved nrsp + 64 <= nbase + STACK_SIZE and 8-alignment
             * BEFORE any dereference, and the frame is 64 bytes, so +0x08 and
             * +0x38 are inside the very window that bound was written for.
             * PRINTED, NEVER DEREFERENCED (DDR-1079: a distrusted pointer may
             * be reported but not followed).
             *
             * DELIBERATELY NOT A FOURTH CLAUSE. DDR-1115's two new clauses were
             * admissible because they hold BY THE ISA and so cannot fire on a
             * legitimate value; "ret must be one of two addresses" holds only by
             * an enumeration of today's tree -- a POLICY test, the exact thing
             * DDR-1115 sec.3 criticised in the mask -- and a future signal/exec
             * path seeding a frame differently would falsify it SILENTLY, at the
             * cost of halting a CPU on the hottest path in the kernel. The set
             * of frames this fires on is UNCHANGED; only what it says changes.
             *
             * LINE BUDGET -- DDR-1118 sec.8.1 found this line's TYPE-BASED
             * worst case at 260 against KLINE_MAX 256, i.e. it would have
             * emitted '[kline] TRUNC', which is in GLOBAL_FORBIDDEN and would
             * DESTROY THE ARTEFACT THIS LINE EXISTS TO CARRY. The measured
             * fires were 197 and 191 only because real tids and counters are
             * small; DDR-1116's own discipline is the TYPE-based figure, and
             * that is the one that was over. Recomputed with rq_on as a single
             * character: 100 literal + 5*18 hex + 2*10 (tid/pid as uint32) +
             * 1 (rq_on) + 2*20 (disp/saves as uint64) = 251, against a usable
             * 254 (kline_c truncates when n + 1 >= KLINE_MAX). KLINE_MAX was
             * deliberately NOT raised: 24 call sites share that constant and
             * one of them is in this function, so widening it would grow the
             * hottest frame in the kernel to buy margin a one-character field
             * already buys.
             * Line budget measured, not assumed: KLINE_MAX is 256 and the worst
             * case here is 190 (tid/pid are uint32_t, <= 10 digits each), so the
             * addition cannot emit '[kline] TRUNC' -- which is in
             * GLOBAL_FORBIDDEN and would destroy the artefact it exists to
             * capture. Both loads are inside `if (bad)`, so the hot path pays
             * nothing (this is not DDR-1047's refused shape). */
            /* Guarded on `outside`, not on `bad`: a misaligned-but-in-window
             * pointer is still safe to read (x86 permits unaligned loads and
             * the whole 64-byte window is inside the thread's own stack), and
             * that is the commoner case worth reporting. An OUT-OF-WINDOW
             * pointer is reported as `r15=? ret=?` and NOT followed --
             * DDR-1079's rule that a distrusted pointer may be named but never
             * dereferenced, which is what the absence marker preserves. */
            if (!outside) {
                kline_s(&k, " r15=");
                kline_x(&k, *(const volatile uint64_t *)(uintptr_t)(nrsp + ARCH_FRAME_REG));
                kline_s(&k, " ret=");
                kline_x(&k, kaslr_unslide(*(const volatile uint64_t *)(uintptr_t)(nrsp + ARCH_FRAME_RET)));
            } else {
                /* An absence must NAME ITSELF (DDR-1049) -- "no r15= in the
                 * capture" and "the window was out of bounds so we refused to
                 * look" must not be the same observation. */
                kline_s(&k, " r15=? ret=? (rsp outside its own stack)");
            }
            /* DDR-1118: the three tcb fields that are still VARIABLES here.
             *
             * on_cpu and state are NOT printed and that is a measured refusal,
             * not an omission: :1563-1564 set them to `cpu` and THREAD_RUNNING
             * before this block runs, so each would print a CONSTANT dressed as
             * live state -- the DDR-1093 `leaked=` trap exactly.
             *
             * rq_on IS a variable: rq_take/rq_unlink clear it on the pop that
             * selected this thread (:488, :598) and nothing on the path between
             * that pop and here touches it, so a healthy switch reads 0 and a 1
             * means the thread is ALSO sitting in some runqueue while this CPU
             * is resuming it -- i.e. another CPU can pop and resume it too,
             * which is the precondition for the double resume DDR-1118 derived.
             *
             * disp/saves are the identity: `disp == saves + 1` at this point on
             * every healthy switch, and `disp == saves + 2` is a thread switched
             * in twice with no save between -- the consumed-frame reading, as a
             * number rather than as an argument about stack litter. */
            /* Printed as 0 / 1 / '?', not as a raw number, for TWO reasons.
             * (a) VALIDITY: rq_on has exactly two legal values, so anything
             *     else means the tcb this check has just declared untrustworthy
             *     is ALSO untrustworthy here -- and '?' says that, where a raw
             *     garbage integer would read as a confident answer (DDR-1092's
             *     rule, and the same shape as the kvalid= guard that DDR added).
             * (b) BUDGET: as an int it is worth up to 10 digits in the
             *     TYPE-BASED worst case, which is what pushed this line over
             *     KLINE_MAX -- see the budget note below. */
            {
                int rq = __atomic_load_n(&next->rq_on, __ATOMIC_RELAXED);
                kline_s(&k, " rq_on=");
                kline_c(&k, rq == 0 ? '0' : (rq == 1 ? '1' : '?'));
            }
            kline_s(&k, " disp=");   kline_d(&k, next->dispatches);
            kline_s(&k, " saves=");  kline_d(&k, next->switches_away);
            kline_s(&k, " halting.\r\n");
            kline_emit(&k);
            for (;;)
                arch_wait();
        }
    }
    /* DDR-1118: count the switch-AWAY here, at the only site that reaches
     * context_switch, so it pairs one-for-one with the switch-IN count taken
     * under the claim at :1565. One increment on a cacheline this path already
     * writes (prev->state above, prev->rsp inside the call), against DDR-1090's
     * accepted precedent of two loads and a branch inside yield(). */
    prev->switches_away++;
    context_switch(&prev->rsp, next->rsp);
    /* Resumed here later (possibly on a different CPU) as some earlier `prev`.
     * Release the thread THAT CPU just switched away from, then unmask. */
    finish_task_switch();
    local_irq_restore(fl);
}

static void schedule(void) {
    uint64_t fl = local_irq_save();
    rcu_note_switch();             /* DDR-1200 §3 rule 1: no switch inside a read section */
    schedule_locked(fl);
}

/* DDR-1188 A6 P1 (CodeRabbit on #145): yield()'s switch. The mark is set with
 * interrupts already off, so a tick cannot preempt the thread while it is set,
 * and schedule_locked consumes it on entry. */
static void schedule_yield(void) {
    uint64_t fl = local_irq_save();
    rcu_note_switch();
    current_thread->psi_yld = 2u;          /* the request; see schedule_locked */
    schedule_locked(fl);
}

#if OPEN2_HUNT
/* DDR-1097 sec.7 -- the forced proof, as a build flag rather than a hand edit so
 * the run is reproducible from the recorded command. OPEN2_FORCE_RECYCLE=1
 * INVERTS the comparison so the arm fires on every node, which proves the branch
 * is reachable, prints, breaks safely and does not itself wedge the boot. It
 * proves NOTHING about what a mismatch MEANS -- that rests on tid having exactly
 * one writer and next_tid only incrementing, which is read out of the tree and
 * which no mutation can establish. NEVER set outside a proof run. */
#if OPEN2_FORCE_RECYCLE
#define OPEN2_RECYCLE_HIT(a, b) ((a) == (b))
#else
#define OPEN2_RECYCLE_HIT(a, b) ((a) != (b))
#endif
#endif

/* DDR-1200 §5.2 (C1.4 P5b): the act step for one candidate the sweep saw
 * BLOCKED with deadline d_seen <= g_ticks. Only under the waiter's own wait
 * lock, taken with trylock (the tick may have interrupted its holder on this
 * CPU), and only if it is still the same wait: same lock, still BLOCKED, the
 * same deadline. Every waker of a timed wait sets *done and calls
 * sched_unblock under that lock, so while it is held neither a waker nor the
 * waiter can move on. A stale reading therefore changes nothing. */
static int sched_timed_act(struct tcb *t, uint64_t d_seen) {
    spinlock_t *lk = __atomic_load_n(&t->block_lk, __ATOMIC_ACQUIRE);
    if (!lk)
        return 0;                          /* already woken: it cleared block_lk */
    if (!spin_trylock(lk))
        return 0;                          /* busy: retried next tick, every CPU */
    int acted = 0;
    if (__atomic_load_n(&t->block_lk, __ATOMIC_RELAXED) == lk &&
        __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED &&
        __atomic_load_n(&t->block_deadline, __ATOMIC_RELAXED) == d_seen &&
        g_ticks >= d_seen) {
        __atomic_store_n(&t->wake_timed_out, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&t->block_deadline, 0, __ATOMIC_RELAXED);
#if RCU_TORTURE
        uint32_t c = rcu_t_cpu();
        g_rcu_in_act[c] = 1;
#endif
        sched_unblock(t);
#if RCU_TORTURE
        g_rcu_in_act[c] = 0;
#endif
        acted = 1;
    }
    spin_unlock(lk);
    return acted;
}

#if RCU_TORTURE
/* RF: pause on a churn victim, then check that it is still the same live node.
 * Returns 1 if it changed or was poisoned under the sweep (it was freed). */
static int rcu_t_rf_check(struct tcb *t) {
    if (__atomic_load_n(&t->name, __ATOMIC_RELAXED) != g_rcu_rf_name)
        return 0;
    uint32_t tid0 = __atomic_load_n(&t->tid, __ATOMIC_RELAXED);
    uint64_t end = rcu_t_tsc() + g_rcu_rf_pause_tsc;
    while (rcu_t_tsc() < end)
        arch_relax();
    uint32_t tid1 = __atomic_load_n(&t->tid, __ATOMIC_RELAXED);
    uint32_t st = __atomic_load_n(&t->state, __ATOMIC_RELAXED);
    if (tid1 == tid0 && st != 0xDDDDDDDDu)
        return 0;
    __atomic_add_fetch(&g_rcu_sw.bad_node, 1, __ATOMIC_RELAXED);
    return 1;
}
#endif

/* DDR-1200 §5 (C1.4 P5b): expire timed waits from the timer tick, with no
 * g_sched_lock. The tick runs with IF clear, so the walk is one read section;
 * every tcb that was on the ring is freed only after a grace period (D5), so a
 * node the walk stands on stays valid. The walk starts at idle0->next and ends
 * at idle0: idle0 is static and never unlinked (DDR-1201), while
 * current_thread can be a ZOMBIE already unlinked (§5.3). It reads only state,
 * block_deadline and next; a candidate is acted on as the walk reaches it, with
 * no per-sweep cap (§5 step 3). DDR-1201's membership pass is gone (Amendment
 * 2 point 5): the walk no longer starts at current_thread. */
static void sched_timed_sweep(void) {
    uint64_t _rf = rcu_read_lock();
#if RCU_TORTURE
    uint64_t _c0 = rcu_t_tsc();
    uint64_t _acts = 0, _len = 0;
#endif
    struct tcb *_t = rcu_dereference(idle0.next);
#if ZANCHOR_TEST
    /* DDR-1201 sec.5: this tick landed on the victim while it is current
     * here and already off the ring (g_za_unlinked is stored under
     * g_sched_lock by the unlink; read here with acquire, no lock). */
    unsigned _zn = 0;
    if (current_thread == __atomic_load_n(&g_za_victim, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_za_unlinked, __ATOMIC_ACQUIRE))
        __atomic_add_fetch(&g_za_hits, 1u, __ATOMIC_RELAXED);
#endif
#if OPEN2_HUNT
    /* DDR-1096 HUNT HARNESS -- debug-only, never in the shipped kernel.
     *
     * (Written before DDR-1200 P5b, when this walk held g_sched_lock; the
     * text below describes the walk of that time.)
     *
     * This walk is one of THREE ring readers that hold no cross-CPU lock
     * (irq_save() masks IF locally and excludes nothing on another CPU),
     * while sched_destroy() and reaper_thread() splice nodes out of the
     * same ring. DDR-1001 named exactly this shape at sys_wait4 and fixed
     * it by moving that walk under g_sched_lock; this site never got the
     * same treatment, and it is reached from the timer ISR with IF clear,
     * where nothing can preempt an escaped walk.
     *
     * The harness does TWO things and NEITHER changes product logic:
     *   (a) a bounded pause per node, widening the window in which another
     *       CPU can unlink+free the node this walk is standing on;
     *   (b) a bound + poison test, so an escaped walk NAMES itself instead
     *       of wedging the CPU silently for the rest of the boot.
     *   (c) DDR-1097: a tid re-check across the pause, because (b) is blind
     *       to the path this harness exists to hunt -- see below.
     * (b) and (c) are instruments, not fixes: they report and break. */
    unsigned _hn = 0;
    /* Bounded like ap_freeze_probe's DUMP_SHOTS: an escaped walk recurs on
     * every tick on every CPU, and the UART is ~87 us/byte -- unbounded
     * printing would stall the boot it is measuring (DDR-941). */
    static unsigned _hshots;
    /* DDR-1097 sec.4: printing is capped at 8, counting is not. A count with
     * no denominator is not a measurement (NON-NEGOTIABLE 17), and past the
     * 8th line this total is a LOWER BOUND -- labelled as one, not hidden. */
    static unsigned _hrecyc;
#endif
    while (_t != &idle0) {
#if ZANCHOR_TEST
        /* An instrument, not a fix: a sweep that has not come back to
         * its start after ZANCHOR_RING_MAX nodes is counted and left.
         * 0 disables the bound, to show the unbounded loop itself. */
        if (ZANCHOR_RING_MAX && ++_zn > ZANCHOR_RING_MAX) {
            __atomic_add_fetch(&g_za_escaped, 1u, __ATOMIC_RELAXED);
            break;
        }
#endif
#if OPEN2_HUNT
        /* KHEAP_DEBUG memsets freed objects to POISON_FREE (0xDD), so a
         * node freed under us reads 0xDDDD... in every field. Test BEFORE
         * dereferencing ->next, which is the load that would fault. */
        if (((uintptr_t)_t & 0xFFFFull) == 0xDDDDull
            || _t->state == 0xDDDDDDDDu
            || ++_hn > OPEN2_RING_MAX) {
            if (__atomic_fetch_add(&_hshots, 1u, __ATOMIC_RELAXED) >= 8u)
                break;
            uint64_t _lf = console_line_lock();
            kputs("[ringwalk] ESCAPED site=sched_tick n=");
            kputdec(_hn);
            kputs(" node=");   kputhex((uint64_t)(uintptr_t)_t);
            kputs(" state=");  kputhex((uint64_t)_t->state);
            kputs(" cur=");    kputhex((uint64_t)(uintptr_t)current_thread);
            kputs("\r\n");
            console_line_unlock(_lf);
            break;
        }
#endif
#if RCU_TORTURE
        _len++;
        if (__atomic_load_n(&g_rcu_rf_on, __ATOMIC_RELAXED) && rcu_t_rf_check(_t))
            break;                         /* RF: the node is gone; stop here */
#endif
        /* §5.1 point 2: state with acquire first; the deadline only after
         * seeing BLOCKED, so it is this wait's deadline, never an older one. */
        if (__atomic_load_n(&_t->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED) {
            uint64_t _d = __atomic_load_n(&_t->block_deadline, __ATOMIC_RELAXED);
            if (_d != 0 && g_ticks >= _d) {
                int _a = sched_timed_act(_t, _d);
#if RCU_TORTURE
                _acts += (uint64_t)_a;
#else
                (void)_a;
#endif
            }
        }
        _t = rcu_dereference(_t->next);
#if OPEN2_HUNT
        /* DDR-1097 -- THE ARM THE POISON TEST CANNOT BE.
         *
         * Across this pause the walk HOLDS a pointer it has not yet
         * dereferenced, which is exactly the window the hypothesis is
         * about. If another CPU unlinks and frees this node and kmalloc
         * hands the object straight back to sched_create_state, then the
         * address is a LIVE heap object and ->state is a LEGAL value, so
         * both poison arms above are false BY CONSTRUCTION and the walk
         * follows a valid ->next to the wrong ring position -- a loop,
         * not a fault, which is what OPEN-2's signature looks like.
         *
         * tid is the identity token, and pid would NOT have worked:
         * every kernel thread keeps pid == 0 (sched.c:1102) and the ring
         * is mostly kernel threads. tid has EXACTLY ONE writer
         * (sched.c:1053, t->tid = next_tid++) from a monotonic static,
         * so it is assigned once and unique for the life of the boot:
         * two values from one address mean the object was reissued.
         * A freed-and-still-poisoned node reads 0xDDDDDDDD and fires
         * here too -- both values print so the reader need not infer
         * which case it was.
         *
         * DELIBERATELY NOT also latching ->next: the ring legitimately
         * relinks under an unlocked reader on every create/destroy, and
         * a relink that leaves this node IN the ring is harmless, so
         * that arm would fire on ordinary churn and drown this one.
         *
         * A hit is NOT a wedge and NOT OPEN-2 reproducing -- it is
         * evidence the precondition occurred (DDR-1097 sec.4). */
        uint32_t _tid0 = _t->tid;
        for (volatile unsigned _d = 0; _d < OPEN2_HUNT; _d++)
            arch_relax();
        uint32_t _tid1 = _t->tid;
        if (OPEN2_RECYCLE_HIT(_tid0, _tid1)) {
            unsigned _tot = __atomic_add_fetch(&_hrecyc, 1u, __ATOMIC_RELAXED);
            if (__atomic_fetch_add(&_hshots, 1u, __ATOMIC_RELAXED) >= 8u)
                break;
            uint64_t _lf = console_line_lock();
            kputs("[ringwalk] RECYCLED site=sched_tick n=");
            kputdec(_hn);
            kputs(" node=");   kputhex((uint64_t)(uintptr_t)_t);
            kputs(" tid0=");   kputhex((uint64_t)_tid0);
            kputs(" tid1=");   kputhex((uint64_t)_tid1);
            kputs(" state=");  kputhex((uint64_t)_t->state);
            kputs(" cur=");    kputhex((uint64_t)(uintptr_t)current_thread);
            kputs(" total=");  kputdec(_tot);
            kputs("\r\n");
            console_line_unlock(_lf);
            break;
        }
#endif
    }
    rcu_read_unlock(_rf);
#if RCU_TORTURE
    __atomic_add_fetch(&g_rcu_sw.sweeps, 1, __ATOMIC_RELAXED);
    rcu_t_max(&g_rcu_sw.acts_max, _acts);
    rcu_t_max(&g_rcu_sw.ring_len_max, _len);
    __atomic_store_n(&g_rcu_sw.ring_len_last, _len, __ATOMIC_RELAXED);
    rcu_t_max(&g_rcu_sw.sweep_max_tsc, rcu_t_tsc() - _c0);
#endif
}

/* DDR-1188 A4 S2/S4/S5: called from sched_tick on `cpu` with interrupts off,
 * only while g_rt_threads > 0. Charges the throttle window, then returns 1 to
 * preempt `cur` to the tail, 2 to preempt it to the head (sets rt_head), or 0. */
static int rt_tick(int cpu, struct tcb *cur) {
    struct percpu *pc = this_cpu();
    uint64_t w = __atomic_load_n(&pc->ticks, __ATOMIC_RELAXED) / RT_WIN_TICKS;
    if (w != g_rt_win[cpu]) {
        g_rt_win[cpu] = w;
        g_rt_used[cpu] = 0;
    }
    uint32_t me = cur->is_idle ? 0 : sched_eff_prio(cur);
    if (me)
        g_rt_used[cpu]++;
    int thr = rt_throttled(cpu);
    int rr_out = 0, dl_out = 0;
    /* Only a RUNNING current thread: one that has begun to block may be woken
     * by another CPU, and from then dl_wake owns its budget (CodeRabbit on #140). */
    if (me && cur->sched_policy == SCHED_DEADLINE &&
        __atomic_load_n(&cur->state, __ATOMIC_ACQUIRE) == THREAD_RUNNING) {
        dl_eligible(cur);                          /* A5 D3: replenish if due */
        if (cur->dl_left)
            cur->dl_left--;                        /* A5 D3: charge this tick */
        if (!cur->dl_left) {
            cur->dl_thr = 1;
            dl_out = 1;                            /* arm Q: budget spent */
        }
    }
    if (me && cur->sched_policy == SCHED_RR) {
        if (cur->rr_left)
            cur->rr_left--;
        if (!cur->rr_left) {
            cur->rr_left = RR_SLICE;
            rr_out = 1;
        }
    }
    struct rq *q = &g_rq[cpu];
    uint32_t top = 0;
    int other = 0;
    uint64_t dl_first = ~0ull;
    spin_lock(&q->lock);
    for (struct tcb *c = q->head; c; c = c->rq_next) {
        if (th_state(c) != THREAD_READY)
            continue;
        if (c->sched_policy == SCHED_DEADLINE) {
            if (!dl_eligible(c))
                continue;                  /* A5 D6: throttled, no reason to preempt */
            if (c->dl_deadline < dl_first)
                dl_first = c->dl_deadline;
        }
        uint32_t p = sched_eff_prio(c);
        if (p > top) top = p;
        if (!p) other = 1;
    }
    spin_unlock(&q->lock);
    if (!me)
        return (top && !thr) ? 1 : 0;             /* arm D: RT waiting, OTHER running */
    if (cur->sched_policy == SCHED_DEADLINE) {
        if (thr && other) {
            cur->rt_head = 1;                      /* K2 covers deadline threads too */
            return 2;
        }
        /* A6 (CodeRabbit on #140, #145): a spent budget preempts only when some
         * thread could run here instead: READY on this queue, or on a queue
         * this CPU may steal from. With none, the picker would hand the CPU
         * back to this thread, after an idle detour (on the BSP, a halt for
         * the rest of the tick). rq_has_ready() is a hint, not an exact test
         * (CodeRabbit on #145): it skips a queue whose head is pinned to
         * another CPU, reads a busy queue lock as ready, and can be stale. So
         * the guard skips the preemption only when it sees no head this CPU
         * may take; a busy lock costs one extra switch. */
        if ((dl_out && (top || other || rq_has_ready())) || dl_first < cur->dl_deadline)
            return 1;                              /* A5 D3, D6 */
        return 0;
    }
    /* An eligible deadline entry outranks a non-deadline current thread even
     * at equal effective priority (a kmutex owner boosted to 100 by a deadline
     * waiter): the picker ranks it first (CodeRabbit on #140). */
    if ((thr && other) || top > me || (!thr && dl_first != ~0ull)) {
        cur->rt_head = 1;                          /* arms G, N: back to the head */
        return 2;
    }
    if (rr_out && top == me)
        return 1;                                  /* arm E: RR rotates to the tail */
    return 0;
}

void sched_tick(void) {
    struct percpu *pc = this_cpu();
    if (pc)
        /* cap-3: per-CPU timer-tick count (preempt proof). DDR-1200 §3: also the
         * RCU quiescent-state counter, so a locked RMW: x86 lets a later load
         * pass an earlier plain store, and a read section later in this ISR
         * must not load a pointer before the count it is covered by is visible. */
        __atomic_fetch_add(&pc->ticks, 1, __ATOMIC_SEQ_CST);
    if (!current_thread)
        return;                    /* scheduler not up yet */
    current_thread->run_ticks++;
    rg_cpu_charge(current_thread, pc);   /* DDR-1225 §12.3 */
    if (pc)
        psi_tick(pc);              /* DDR-1188 A6: before any early return below */

    /* DDR-1200 §5 (C1.4 P5b): expire timed waits, with no g_sched_lock. */
#if RCU_TORTURE
    uint32_t _rc = rcu_t_cpu();
    g_rcu_in_tick[_rc] = 1;                /* RD: count g_sched_lock taken in here */
#endif
    sched_timed_sweep();
#if RCU_TORTURE
    g_rcu_in_tick[_rc] = 0;
#endif
    /* DDR-735: sampled CPU time (this CPU owns it) */
    sched_dbg_charge(current_thread, 1);
    {
        /* DDR-1262: every CPU's tick comes through here. Read twice, `last` could be another CPU's
         * newer value the second time, and the difference about 2^64. */
        uint64_t floor = SH_GET(g_dbg_floor);
        uint64_t last  = __atomic_exchange_n(&g_vr_last_tick, floor, __ATOMIC_RELAXED);
        uint64_t per   = SH_GET(g_vr_per_tick);
        if (floor > last)
            SH_SET(g_vr_per_tick, per ? (per * 3 + (floor - last)) / 4 : floor - last);
    }
    /* DDR-1188 A4 S2/S4/S5: with an RT thread anywhere, decide RT preemption
     * here. An RT current thread never takes the quantum rule below. */
    if (pc && __atomic_load_n(&g_rt_threads, __ATOMIC_ACQUIRE)) {
        int act = rt_tick(pc->cpu_idx, current_thread);
        if (sched_eff_prio(current_thread) || act) {
            if (act && !g_in_switch[pc->cpu_idx]) {
                schedule();
                current_thread->rt_head = 0;   /* not re-queued: nothing to consume it */
            } else {
                current_thread->rt_head = 0;
            }
            return;
        }
    }
    uint32_t left = SH_GET(current_thread->quantum);   /* yield() sets it with interrupts on */
    if (left > 0)
        SH_SET(current_thread->quantum, --left);
    if (left == 0) {
        SH_SET(current_thread->quantum, SLICE);
        /* DDR-887: this CPU may be inside switch_wait_offcpu_sched(), which
         * re-enables interrupts so THIS tick can happen. Take the tick (g_ticks,
         * vDSO clock, lwIP, blk watchdog have all advanced above) but do NOT
         * re-enter the scheduler on a CPU that is already mid-switch. */
        struct percpu *sp = this_cpu();
        /* DDR-947: separate "the tick never reached the preempt point" from
         * "it reached it and was suppressed" and from "schedule() was called
         * and did not switch". On the A2 failure rqdepth pins at 42 on a
         * present, ticking CPU with ubcas/ubrq/rqmiss all zero, so the pick is
         * not happening — these two counters say WHERE it stops. */
        __atomic_add_fetch(&g_preempt_try, 1, __ATOMIC_RELAXED);
        if (sp && g_in_switch[sp->cpu_idx]) {
            __atomic_add_fetch(&g_preempt_supp, 1, __ATOMIC_RELAXED);
            return;
        }
        schedule();
    }
}

/* DDR-1188 A11: a one-shot woke a thread that waits for this CPU. Give it the
 * CPU now, not when the current thread's slice ends. Interrupt context, no lock
 * held, as in sched_tick. The idle loop looks at the queue itself. A real-time
 * or boosted current thread keeps the CPU: the tick decides about those. Inside
 * a switch (DDR-887) the scheduler must not be entered again. The displaced
 * thread is charged first: its next dispatch sets vt_in again (I24). */
void sched_oneshot_preempt(void) {
    struct percpu *pc = this_cpu();
    struct tcb *cur = current_thread;
    if (!pc || !cur || cur->is_idle || sched_eff_prio(cur) || g_in_switch[pc->cpu_idx])
        return;
    sched_charge_elapsed(cur);
    schedule();
}

/* DDR-981: how many yields arrived with interrupts already masked, i.e. how
 * many times the window below was actually needed. A gate observable, and the
 * denominator for the claim that this path is exercised at all (R17). */
uint64_t g_yield_masked;

/* ---- DDR-994: the wait that never ends -----------------------------------
 * OPEN-1 route 1 is a HANG with no panic, and every other instrument in this
 * kernel is keyed to something being printed or something faulting. [apfreeze]
 * (DDR-981) triggers on "this cpu stopped taking interrupts"; in route 1 the
 * cpu is FINE -- g_ticks advances, other threads run, ONE thread waits forever.
 * So this reports on the wait itself.
 *
 * DDR-994 sec.5 -- IT REPORTS, IT DOES NOT REPAIR. There is a named mechanism
 * but no captured artefact of it firing, so §NON-NEGOTIABLE 3 forbids changing
 * locking semantics here. The caller keeps spinning after this returns. Bailing
 * out of mnt_lock on a deadline would turn a hang into a silent -EIO on a live
 * mount: it would look like a fix and destroy the evidence.
 *
 * `noted` makes this fire ONCE per wait rather than once per spin -- a stall
 * that printed every iteration would bury the boot in UART traffic and change
 * the timing it is measuring, which is exactly why DDR-980 removed the cputicks
 * heartbeat. Failure-path-only, like DDR-981 and DDR-977 sec.6. */
void yield_stall_note(const char *site, uint32_t spins, uint64_t ticks, int *noted) {
    if (*noted)
        return;
    *noted = 1;
    __atomic_add_fetch(&g_yieldstall_open, 1, __ATOMIC_RELAXED);
    struct percpu *pc = this_cpu();
    uint64_t fl = console_line_lock();
    kputs("[yieldstall] site=");   kputs(site);
    /* Both numbers, always: a loaded cpu can legitimately spin many times
     * inside one tick, and a LOW spin count across many ticks means the thread
     * is barely being scheduled -- a different defect (DDR-989's). One number
     * cannot tell those apart, and §NON-NEGOTIABLE 17 wants the denominator. */
    kputs(" spins=");              kputdec(spins);
    kputs(" ticks=");              kputdec(ticks);
    kputs(" pid=");                kputdec(current_thread ? current_thread->pid : 0);
    kputs(" cpu=");                kputdec(pc ? pc->cpu_idx : 0);
    kputs("\r\n");
    console_line_unlock(fl);
}

/* DDR-994 §8 — did the wait actually END?
 *
 * The first CI capture (run 32702146725, smoke-vault: `site=mnt_lock
 * spins=68981 ticks=500 pid=45`) proved the reporter fires on a real 5-second
 * wait — but it CANNOT distinguish a genuine deadlock from heavy legitimate
 * contention, and that distinction is the whole question. mnt_lock is held
 * across real block I/O, the SFS self-test cycles it dozens of times, and CI
 * runs under TCG, so a long-but-finite wait is entirely plausible. 68,981 spins
 * over 500 ticks is ~138/tick against a measured turnover of ~255/tick: the
 * thread is being scheduled and spinning, which fits BOTH readings.
 *
 * So the waiter now says when it got in. A `RESOLVED` line means the wait was
 * slow, not stuck — the opposite conclusion from silence, and unavailable from
 * a one-shot report. `g_yieldstall_open` is the count that never resolved. */
void yield_stall_done(const char *site, uint32_t spins, uint64_t ticks, int *noted) {
    if (!*noted)
        return;                      /* never crossed the threshold: say nothing */
    __atomic_sub_fetch(&g_yieldstall_open, 1, __ATOMIC_RELAXED);
    uint64_t fl = console_line_lock();
    kputs("[yieldstall] RESOLVED site="); kputs(site);
    kputs(" spins=");                    kputdec(spins);
    kputs(" ticks=");                    kputdec(ticks);
    kputs("\r\n");
    console_line_unlock(fl);
}

void yield(void) {
    if (!current_thread)
        return;
    sched_charge_elapsed(current_thread);

    /* DDR-1090 — SIGKILL is honoured HERE, because otherwise it is not honoured
     * at all for a thread that never returns to ring 3.
     *
     * Both signal_deliver() call sites are guarded by `(r->cs & 3) == 3`, so a
     * signal is acted on only when the interrupted frame is a ring-3 frame. A
     * thread inside an unbounded kernel wait is in ring 0 at EVERY timer IRQ,
     * so `sig_pending |= 1<<SIGKILL` was recorded and never acted on -- although
     * signal.h calls SIGKILL "unblockable terminate" and sys_aether.c's
     * sys_kill_agent, the SOVEREIGN's kill switch on a runaway agent, says
     * "terminated on its next IRQ return". Measured artefact (DDR-1090 §4): a
     * child blocked in sys_io.c's pipe-read spin was still unreaped three wall
     * seconds and ~300 timer IRQs after SIGKILL -- `reaped=-11` (-EAGAIN, i.e.
     * "children exist, none exited yet").
     *
     * This is the choke point for the same reason DDR-981 chose it above: all
     * five unbounded ring-3-reachable waits go through it (both pipe waits and
     * the blocking console read in sys_io.c, poll/epoll_wait with timeout < 0
     * in epoll.c, and mnt_lock in vfs.c).
     *
     * ABANDONING THE CALLER'S FRAMES IS SAFE AT EVERY ONE OF THEM, measured
     * rather than assumed: each spins on stack buffers only, holds no lock and
     * has no allocation outstanding -- mnt_lock's yield is in the ACQUIRE loop,
     * so a thread exiting there was never the owner, and fd_write_user's
     * pmm_alloc_page is in the FD_VFS branch, which calls vfs_write directly and
     * never yields. DDR-981's own comment above records the general form of the
     * same invariant ("no yield() caller holds a spinlock across the call").
     * sched_exit() from mid-kernel is likewise established, not new: idt.c calls
     * it on a ring-3 fault from inside the ISR, and signal_deliver calls it from
     * the IRQ return path.
     *
     * is_user guards it so kernel threads -- the main.c self-tests, which yield
     * heavily -- are untouched. ONLY SIGKILL: every other signal stays deferred
     * to the next ring-3 return exactly as before, because unwinding a blocked
     * syscall for a catchable signal needs an EINTR return at each loop, which
     * is a far larger change (DDR-1090 §3, and it is what would give the still
     * subject-less SA_RESTART a subject). */
    /* DDR-1216 P1.5: a thread already in sched_exit_common is doing what
     * SIGKILL asks; a second exit on top of it would walk its fds twice. */
    if (current_thread->is_user && !current_thread->exiting &&
        (current_thread->sig_pending & (1ull << SIGKILL)))
        sched_exit(-1);                     /* never returns */

    current_thread->dbg_yields++;
    SH_SET(current_thread->quantum, SLICE);

    /* DDR-981 — the B#3 / OPEN-2 fix. Every yield() caller is a spin-until-
     * condition loop, and every condition it spins on is set by another thread
     * or by an interrupt handler. So a yield() that cannot take an interrupt is
     * not a yield: it is a livelock.
     *
     * That is not hypothetical. SYSCALL entry clears IF via MSR_SFMASK
     * (syscall.c) and the entry path deliberately never re-enables it
     * (syscall_entry.asm: "No nesting: SFMASK clears IF, so a syscall is never
     * interrupted"). Every yield-spin reachable from ring 3 therefore spun with
     * interrupts masked: mnt_lock (vfs.c), both pipe waits and the blocking
     * console read (sys_io.c), and sys_yield itself. Two such threads on one CPU
     * hand off to each other through schedule() forever — context_switch
     * preserves each thread's RFLAGS, so the mask is carried across the switch
     * and the CPU never reaches the idle loop's `sti; hlt` that would clear it.
     * The measured consequence (DDR-981 §2): that CPU's LAPIC timer tick stops,
     * its pc->ticks freezes, and any virtio-blk completion MSI-X routed to it is
     * never serviced -- which is exactly B#3's "virtio-blk SMP completion stall"
     * and, per DDR-977 §8.2, OPEN-2's block-touching gates.
     *
     * Open a real interrupt window across the reschedule and close it again, so
     * the caller's SFMASK contract is byte-for-byte restored on return.
     * virtio_gpu.c's used-ring wait already does exactly this for the same
     * reason (an in-syscall wait that needs IF=1); this generalises it to the
     * one choke point every yield-spin goes through.
     *
     * Safe here specifically: yield() is thread context, never an ISR (no
     * interrupt handler in this tree calls it -- they call schedule() via
     * sched_tick), and no yield() caller holds a spinlock across the call. The
     * latter is not a new requirement: holding a spinlock across a context
     * switch was already forbidden (vfs.c:20-24 records why mnt_lock is a
     * sleep-mutex for precisely that reason).
     *
     * schedule() masks again immediately via local_irq_save(), so the enabled
     * window is a couple of instructions on the way in, plus the resumed thread
     * running interruptible until the `cli` below. A tick landing in that window
     * is ordinary preemption, which schedule() is already non-reentrant against
     * (see its header comment, which explicitly contemplates a voluntary
     * schedule() with interrupts enabled). */
    uint64_t yf;
    arch_irq_read(yf);
    if (ARCH_IRQ_WAS_ON(yf)) {                 /* already interruptible: kernel threads */
        schedule_yield();              /* DDR-1188 A6 P1: a yield, for PSI */
        return;
    }
    __atomic_add_fetch(&g_yield_masked, 1, __ATOMIC_RELAXED);
    arch_irq_on();
    schedule_yield();
    arch_irq_off();   /* restore the caller's IF=0 exactly */
}

/* DDR-1267. Unlike yield() it never ends a killed thread, because its callers
 * hold the lock of the address space; they see the 1 and return. */
#define SCHED_TURN_NS 10000000ull
int sched_breathe(uint64_t *since) {
    struct tcb *t = current_thread;
    if (!t || !t->is_user)
        return 0;                          /* kernel threads have interrupts on */
    if (ktime_mono_ns() - *since >= SCHED_TURN_NS) {
        uint64_t fl;
        sched_charge_elapsed(t);
        t->dbg_yields++;
        SH_SET(t->quantum, SLICE);
        arch_irq_read(fl);
        arch_irq_on();
        schedule_yield();
        if (!ARCH_IRQ_WAS_ON(fl))
            arch_irq_off();
        /* This may be another processor, with old translations of the same address
         * space, which the scheduler does not drop between two of its threads. The
         * shootdown that ends these calls leaves out the processor it runs on. */
        arch_tlb_all();
        *since = ktime_mono_ns();
    }
    return signal_kill_pending(t);
}

/* Block the current thread until something calls sched_unblock on it. Callers
 * hold a lock (cli) across the condition check + block to avoid lost wakeups. */
void sched_block(void) {
    if (!current_thread)
        return;
    sched_charge_elapsed(current_thread);
    current_thread->dbg_yields++;
    __atomic_store_n(&current_thread->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
    schedule();                    /* switch away; returns when unblocked + run */
}

void sched_block_on(spinlock_t *lk) {
    /* DDR-SMP-3c-locks-4: BLOCKED is published *under* `lk` so a waker
     * serialized after the unlock always observes it (its CAS can't be lost).
     * If the waker fires before schedule(), it CASes us READY and schedule()
     * just re-queues us — a benign spurious wake the caller's while() re-checks.
     * IRQs are left as the caller set them (masked, via spin_lock_irqsave);
     * context_switch preserves RFLAGS so we resume masked, matching the old
     * cli/sti path. */
    if (!current_thread) {
        spin_unlock(lk);
        return;
    }
    __atomic_store_n(&current_thread->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
    spin_unlock(lk);
#if OPEN2_FORCE_DD
    /* DDR-1151 MUTANT: widen the block-then-wake gap so a waker on another
     * CPU can make us READY (and another CPU pop that token) BEFORE our own
     * schedule() runs -- the precondition of the duplicate push. */
    for (int dd_i = 0; dd_i < 8 * OPEN2_FORCE_DD; dd_i++)
        arch_relax();
#endif
    schedule();
    spin_lock(lk);
}

/* DDR-955: sched_block_on with a deadline.
 * IDENTICAL locking contract: called WITH lk held, returns WITH lk held.
 * Returns 0 on normal wake, -ETIMEDOUT if the timer expired first. */
/* DDR-1200 Amendment 2 point 4: a lock passed here has static storage, so the
 * tick sweep can load it from block_lk at any time and take it (§5.2 point 2).
 * .data and .bss are [__rodata_end, __bss_end) (kernel/kernel.ld). A report,
 * not a refusal: the wait itself goes ahead unchanged. */
extern char __rodata_end[], __bss_end[];
static void sched_check_static_lock(const spinlock_t *lk) {
    uintptr_t a = (uintptr_t)lk;
    if (a < (uintptr_t)__rodata_end || a >= (uintptr_t)__bss_end)
        rcu_fail_once(8u, "timed wait on a non-static lock");
}

/* DDR-1200 §5.1-§5.2 (C1.4 P5b): the wait is published for the lockless tick
 * sweep. block_lk, the deadline and wake_timed_out are stored first, then
 * BLOCKED with release, all under lk: a sweep that sees BLOCKED with acquire
 * also sees this wait's deadline and lock. The sweep times the wait out only
 * under lk and only if it is still this wait (sched_timed_act). */
int sched_block_timeout(spinlock_t *lk, volatile int *done,
                        uint64_t timeout_ticks)
{
    struct tcb *self = current_thread;
    if (!self) {
        spin_unlock(lk);
        return -ETIMEDOUT;
    }
    if (*done) return 0;
    /* Amendment 2 point 3: a zero timeout has already expired. Deadlines of
     * one thread then strictly increase, which §5.2 point 4 relies on. */
    if (timeout_ticks == 0)
        return -ETIMEDOUT;
    sched_check_static_lock(lk);
    __atomic_store_n(&self->wake_timed_out, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&self->block_deadline, g_ticks + timeout_ticks, __ATOMIC_RELAXED);
    __atomic_store_n(&self->block_lk, lk, __ATOMIC_RELAXED);
    __atomic_store_n(&self->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
    spin_unlock(lk);
#if OPEN2_FORCE_DD
    /* DDR-1151 MUTANT: widen the block-then-wake gap so a waker on another
     * CPU can make us READY (and another CPU pop that token) BEFORE our own
     * schedule() runs -- the precondition of the duplicate push. */
    for (int dd_i = 0; dd_i < 8 * OPEN2_FORCE_DD; dd_i++)
        arch_relax();
#endif
    schedule();
    spin_lock(lk);
    __atomic_store_n(&self->block_lk, (spinlock_t *)0, __ATOMIC_RELAXED);
    __atomic_store_n(&self->block_deadline, 0, __ATOMIC_RELAXED);
    /* §5.2 point 5: a wake that set *done wins over a timeout that raced it. */
    if (*done)
        return 0;
    return __atomic_load_n(&self->wake_timed_out, __ATOMIC_RELAXED) ? -ETIMEDOUT : 0;
}

int sched_unblock(struct tcb *t) {
    /* DDR-SMP-3c-locks-1: BLOCKED->READY is a pure state transition (no ring
     * topology), made an atomic CAS so an AP job may wake a BSP thread; the
     * BSP's locked walk observes READY this pass or the next tick (benign). */
    if (!t)
        return 0;
    int here = 0;                      /* DDR-1188 A11: t now waits for this CPU */
    /* DDR-895: wake-time snapshot. This is the field that separates H1 from H2 —
     * a thread that wakes far below the floor leapfrogs everything regardless of
     * how much it has already run. */
    t->dbg_v_at_wake = SH_GET(g_dbg_floor);
    t->sched_woke = 1;
    uint32_t expected = THREAD_BLOCKED;
    if (__atomic_compare_exchange_n(&t->state, &expected, THREAD_READY,
                                    0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        /* rq-1: a freshly READY thread must be findable — enqueue it on the
         * waker's own CPU's FIFO. rq_push is a leaf lock, safe from IRQ handlers
         * and under device compl locks. */
        if (t->sched_policy == SCHED_DEADLINE)
            dl_wake(t);                  /* DDR-1188 A5 D3: the CBS wake rule */
        struct percpu *pc = this_cpu();
        int self = pc ? (int)pc->cpu_idx : 0;
        rq_push(self, t);
        /* rq-3: kick an idle CPU so it steals this thread NOW rather than on its
         * next 10 ms tick. Directed IPI to the first idling non-self CPU; the
         * timer remains the backstop if none is (visibly) idle. */
        /* DDR-1014: `break` on the CALL was wrong -- smp_resched_one silently
         * declines for the BSP, so an unblock running on an AP that found the
         * BSP idle first consumed its one kick, sent nothing, and stopped
         * looking. Any idle AP later in the list then waited a full timer tick,
         * which is exactly the latency rq-3 exists to remove. Reachable in
         * ordinary operation: virtio_blk's completion path calls sched_unblock
         * from MSI-X interrupt context on whichever CPU the vector is routed to.
         * Break on a DELIVERED kick, not on an attempted one. */
        /* DDR-1064: record what THIS loop saw, at the instant it ran. The rq-3
         * proof used to re-derive it from outside the call and could not: a CPU
         * can leave idle before the call (DDR-1004's race) or enter idle after
         * it returns (DDR-1030's own race, which its §5 table did not name), so
         * `idle=`/`idle2=` narrow the timing without closing it. DDR-1014 made
         * the two loops ask the same QUESTION; this makes them ask it at the
         * same INSTANT, which is the residual one level down.
         *
         * `saw_idle` deliberately mirrors THIS loop's predicate exactly, not the
         * proof's: the proof carries `!o->is_bsp` because smp_resched_one
         * declines the BSP, and paraphrasing that here would reintroduce the
         * drift DDR-1014 removed. `kicked` is the delivered-kick answer, so a
         * BSP-only-idle boot reads saw_idle=1 kicked=0 and is CORRECT rather
         * than a defect -- which the proof's predicate cannot express at all. */
        uint8_t saw_idle = 0, kicked = 0;
        if (t->pin_cpu >= 0) {
            /* DDR-1186: rq_push queued it on pin_cpu, and no other CPU may
             * run it, so only that CPU is worth a kick. A pinned BSP is
             * declined by smp_resched_one and stays timer-driven. */
            struct percpu *o = percpu_get((uint32_t)t->pin_cpu);
            if (t->pin_cpu != self && o && o->present && o->idle) {
                saw_idle = 1;
                kicked = (uint8_t)(smp_resched_one((uint32_t)t->pin_cpu) != 0);
            }
        } else {
            for (int c = 0; c < PERCPU_MAX; c++) {
                struct percpu *o = percpu_get((uint32_t)c);
                if (c != self && o && o->present && o->idle && !g_iso[c]) {
                    saw_idle = 1;
                    if (smp_resched_one((uint32_t)c)) {
                        kicked = 1;
                        break;
                    }
                }
            }
        }
        t->dbg_ub_saw_idle = saw_idle;
        t->dbg_ub_kicked   = kicked;
        here = !kicked && rq_home(t, self) == self;
    } else {
        /* DDR-936: the CAS did not fire, so NOTHING above ran — no enqueue.
         * Record it and the state we actually saw; `expected` holds the
         * observed value after a failed compare_exchange. */
        __atomic_add_fetch(&g_ub_cas_fail, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ub_last_state, expected, __ATOMIC_RELAXED);
    }
    return here;
}

/* Terminate the current thread: save its exit status, become a ZOMBIE (so the
 * parent's wait4 or the reaper can collect it), wake any waiter, and switch away
 * for good. The address space + TCB are reclaimed by the collector, never here —
 * we are still executing on this thread's kernel stack. */
static struct tcb *find_user_pid_locked(uint32_t pid);  /* below */
static struct tcb *find_user_group_live_locked(uint32_t tgid);  /* below */

/* DDR-1181 P1c. `group`: sched_exit (the process ends: SYS_EXIT, a fatal fault,
 * SIGKILL, a budget kill) versus sched_exit_thread (SYS_THREAD_EXIT). */
static void sched_exit_common(int status, int group) __attribute__((noreturn));

void sched_exit(int status)        { sched_exit_common(status, 1); }
void sched_exit_thread(int status) { sched_exit_common(status, 0); }

/* The tcb whose pid is `pid` in ANY state (a group leader may already be a
 * zombie). Caller holds the topology lock (irq_save). */
static struct tcb *find_any_pid_locked(uint32_t pid) {
    struct tcb *t = current_thread;
    do {
        if (t->pid == pid)
            return t;
        t = t->next;
    } while (t != current_thread);
    return 0;
}

/* The next process of agent `owner`'s sandbox after t in the ring, or 0. The
 * scheduler lock is held (DDR-1254 P4). */
static struct tcb *box_next(struct tcb *t, uint32_t owner) {
    while ((t = t->next) != current_thread)
        if (t->is_user && t->cred && t->cred->box == owner &&
            th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
            return t;
    return 0;
}
int sched_box_live(uint32_t owner) {
    uint64_t fl = irq_save();
    int r = box_next(current_thread, owner) != 0;
    irq_restore(fl);
    return r;
}

static void sched_exit_common(int status, int group) {
    /* 5d: PID 1 must never exit. If init returns or _exit()s, halt loudly —
     * the system has no reaper / no first process to fall back on. */
    if (g_init_pid && current_thread->pid == g_init_pid) {
        arch_irq_off();
        kputs("[panic] init exited — system halted\r\n");
        for (;;)
            arch_wait();
    }
    /* DDR-729: reclaim any Layer-7 surfaces this process owns before it dies, so a
     * client that exits without SYS_SURFACE_CLOSE never leaks its slot + frames.
     * surface_reap_pid takes its own g_surf_lock (no ordering vs. the ring lock,
     * which we have not taken yet). No-op for kernel threads (no owned surfaces). */
    void surface_reap_pid(uint32_t pid);   /* kernel/syscall/sys_surface.c (DDR-729) */
    void socket_reap_pid(uint32_t pid);    /* kernel/syscall/sys_socket.c (DDR-731) */
    void audio_reap_pid(uint32_t pid);     /* kernel/syscall/sys_audio.c (DDR-1241) */
    void vm_reap_pid(uint32_t pid);        /* kernel/syscall/sys_vm.c (DDR-1249) */
    /* DDR-735: capture the final CPU counters into the agent roster slot (if this
     * pid holds one) so the metrics stay readable post-mortem without depending on
     * a SYS_AGENT_METRICS read having landed during the agent's life. */
    void agent_metrics_reap(uint32_t pid, uint64_t run_ticks, uint64_t dispatches);
    struct tcb *self = current_thread;
    struct mm *mm = self->mm;
    self->exiting = 1;                 /* DDR-1216 P1.5: exit runs once */

    /* DDR-1188 A8 M6.2: a memory wait this thread never ended (killed in
     * yield() inside reclaim) is released here, once. */
    if (self->psi_mem) {
        __atomic_sub_fetch(&g_psi_mem_wait, self->psi_mem, __ATOMIC_RELAXED);
        self->psi_mem = 0;
    }

    /* DDR-1181 §4.4 R2: a SIGKILL honoured in yield() (DDR-1090) can end this
     * thread inside an mm-locked section (sys_mmap_locked -> vfs_read ->
     * mnt_lock -> yield). Siblings sleeping on the lock would never wake, so
     * mm->live would never reach 0. Only this thread can be the owner it
     * compares against, so the unlocked read is stable for that test. */
    if (mm && __atomic_load_n(&mm->lock.owner, __ATOMIC_ACQUIRE) == self)
        kmutex_unlock(&mm->lock);
    /* DDR-1213 P1.3: likewise a description lock (sys_read -> vfs_read ->
     * mnt_lock -> yield). A sharer in another process would sleep on it. */
    { void vfs_ofd_exit_release(struct tcb *t);
      vfs_ofd_exit_release(self); }
    /* DDR-1190 A1.12 point 6: pins this thread never released. */
    if (mm && self->uaccess_pins) {
        __atomic_sub_fetch(&mm->uaccess_active, self->uaccess_pins, __ATOMIC_ACQ_REL);
        self->uaccess_pins = 0;
    }

    /* DDR-1181 §3.4: a process exit ends every thread of the group. The status
     * is fixed FIRST, so the siblings' own SIGKILL exits cannot overwrite it. */
    if (group && mm && __atomic_load_n(&mm->live, __ATOMIC_ACQUIRE) > 1) {
        uint64_t gfl = irq_save();
        if (!mm->group_set) {
            mm->group_status = status;
            __atomic_store_n(&mm->group_set, 1u, __ATOMIC_RELEASE);
        }
        struct tcb *t = self->next;
        while (t != self) {
            if (t->mm == mm && th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
                sig_raise(t, SIGKILL, (int32_t)self->pid, SI_KERNEL, 0);
            t = t->next;
        }
        irq_restore(gfl);
    }

    /* DDR-1216 P1.3: this thread's fds close now, at exit, in its own
     * context, not when it is reaped: a zombie keeps no description and so
     * no flock lock. No POSIX close rule here (a thread's exit is not the
     * process's); the process's records go at its last exit below. */
    for (int i = 0; i < FD_MAX; i++)
        if (self->fdt.e[i].kind != FD_NONE)
            fd_free_ex(self, i, 0);            /* V24b: 1 */

    /* DDR-1181 P1c: CLEARTID. Written while the mm is certainly still mapped
     * (this thread holds a reference until it is reaped). A bad address is
     * ignored, as on Linux. */
    if (self->clear_tid) {
        uint32_t zero = 0;
        (void)copyout((void __user *)(uintptr_t)self->clear_tid, &zero, sizeof zero);
        (void)futex_wake_addr(self, self->clear_tid, 1);   /* DDR-1181 A1.3: join */
    }

    /* The LAST thread out is the process exit: per-process resources are
     * reclaimed only then, because the others still run in this address space
     * (a surface's frames are mapped in it). A kernel thread has no mm. */
    int last = mm ? (__atomic_sub_fetch(&mm->live, 1, __ATOMIC_ACQ_REL) == 0) : 1;
    if (last && mm && !mm->group_set) {
        mm->group_status = status;     /* every thread ended by thread_exit */
        __atomic_store_n(&mm->group_set, 1u, __ATOMIC_RELEASE);
    }
    if (current_thread->is_user && last) {
        { void vfs_lock_exit(int pid);             /* vfs.c, DDR-1216 P1.3 */
          vfs_lock_exit((int)current_thread->tgid); }   /* V23: skip */
        /* DDR-1171: a REJECTED rollback task undoes its filesystem effects here,
         * in its own context (its cap + root mount) and at the one point it can
         * no longer write, so the replay cannot race its own writes. */
        if (current_thread->rb_pending && current_thread->rb_log)
            aether_rb_replay(current_thread);
        surface_reap_pid(current_thread->tgid);   /* DDR-1181: owned per process */
        socket_reap_pid(current_thread->tgid);
        audio_reap_pid(current_thread->tgid);
        vm_reap_pid(current_thread->tgid);                                  /* GV13 */
        if (current_thread->is_agent)
            aether_owner_gone(current_thread->tgid);          /* DDR-1253 */
        aether_family_leave(current_thread);                  /* DDR-1258 */
        agent_metrics_reap(current_thread->pid,
                           current_thread->run_ticks, current_thread->dispatches);
    }
    /* DDR-SMP-exit-stack-race, rq-2 edition. The dying thread still executes on
     * its kernel stack until context_switch completes, so a collector (wait4 /
     * reaper, possibly on another CPU) must not free that stack before then.
     * rq-1 achieved this by holding g_sched_lock across the final switch; rq-2
     * removes the lock from the switch and uses the on_cpu handshake instead:
     * `on_cpu` STAYS set here, sched_free_tcb spin-waits on it, and the thread
     * that resumes on this CPU release-stores it in finish_task_switch — which
     * happens strictly after the switch has left this stack. The guarantee is
     * unchanged; the mechanism is now local rather than global.
     * The lock still covers the reparent ring walk (topology, D5). */
    uint64_t fl = irq_save();
    /* 5d: reparent this thread's children to init so PID 1 reaps the whole
     * subtree (live children become orphans on this exit; zombies too). */
    struct pidns *ns = (current_thread->is_user && last) ? current_thread->cred->ns : 0;
    if (ns && ns->init_tgid == current_thread->tgid) {
        /* DDR-1225 §6.4: number 1 ends the namespace. Under this lock nobody
         * can join behind the walk (ns_join_locked tests `ended`). */
        ns->ended = 1;
        for (struct tcb *t = current_thread->next; t != current_thread; t = t->next)
            if (t->is_user && t->cred && t->cred->ns == ns &&        /* X6: 0 && */
                th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
                sig_raise(t, SIGKILL, 0, SI_KERNEL, 0);
    }
    /* DDR-1254 5.5: an agent's sandbox ends with it. What a process in there
     * forks behind this walk ends with the shell, its number 1. */
    if (current_thread->is_agent && last)                                       /* BX11: 0 && */
        for (struct tcb *t = current_thread; (t = box_next(t, current_thread->tgid)); )
            sig_raise(t, SIGKILL, 0, SI_KERNEL, 0);
    /* DDR-1225 §6.4: orphans in a namespace go to its number 1. */
    uint32_t heir = (ns && !ns->ended && ns->init_tgid) ? ns->init_tgid : g_init_pid;   /* X5 */
    if (heir && last) {                /* DDR-1181: children belong to the group */
        int moved = 0;
        struct tcb *t = current_thread->next;
        while (t != current_thread) {
            if (t->parent_pid == current_thread->tgid) {
                t->parent_pid = heir;
                moved = 1;
            }
            t = t->next;
        }
        if (moved && heir != g_init_pid)
            wake_wait4_locked(heir);   /* §7.2: one of them may be a zombie */
    }
    current_thread->exit_status = status;
    /* DDR-1181: the group leader is the process as its parent sees it (wait4,
     * SIGCHLD). It may have exited already (thread_exit) and be a zombie. */
    struct tcb *leader = (current_thread->pid == current_thread->tgid)
                       ? current_thread : find_any_pid_locked(current_thread->tgid);
    /* DDR-1174: SIGCHLD to a live user parent, recorded under this lock so the
     * parent cannot be freed between lookup and raise (DDR-1159's rule). */
    if (current_thread->is_user && last && leader) {
        /* DDR-1181 §4.7 R13: the parent PROCESS; its leader may have ended
         * with SYS_THREAD_EXIT while its other threads still run. */
        struct tcb *par = find_user_group_live_locked(leader->parent_pid);
        if (par)
            sig_raise(par, SIGCHLD, (int32_t)ns_num(par, leader), CLD_EXITED,
                      mm ? mm->group_status : status);
    }
    if (current_thread->is_thread)
        ended_count(current_thread);            /* DDR-1238: nobody waits for it but the reaper */
    __atomic_store_n(&current_thread->state, THREAD_ZOMBIE, __ATOMIC_RELEASE);   /* NOT pickable; on_cpu stays set */
    /* DDR-1181 §4.7 R11: the process is reapable only from here, under the lock
     * the waiters scan under: after every per-process cleanup above and after
     * the leader lookup, so a reap cannot overtake either. */
    if (last && mm)
        __atomic_store_n(&mm->exited, 1u, __ATOMIC_RELEASE);
    /* DDR-1181 §4.6: the process becomes reapable once its leader is a zombie
     * and its last thread is out; this exit may complete either. Every thread
     * of the parent process sleeping in wait4 is woken to rescan. */
    if (leader && (leader == current_thread || last))
        wake_wait4_locked(leader->parent_pid);
    irq_restore(fl);                            /* topology lock only */
    schedule();                                 /* never returns */
    for (;;)                   /* unreachable */
        arch_wait();
}

/* DDR-837: the live thread with this pid, or NULL. Zombies and finished kernel
 * threads are NOT returned — checkpointing something already dead should say
 * -ESRCH rather than quietly succeed against a corpse. */
struct tcb *sched_find_pid(uint32_t pid) {
    if (pid == 0)
        return 0;
    struct tcb *t = current_thread;
    do {
        if (t->pid == pid && th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
            return t;
        t = t->next;
    } while (t != current_thread);
    return 0;
}

/* DDR-1254 4.5: who may not signal a program must not steer it either, and
 * nobody steers a sovereign one: it could approve the agent's own actions. */
int sched_may_steer(uint32_t tgid) {
    struct cred me;
    cred_snap(current_thread->cred, &me);
    uint64_t fl = irq_save();
    struct tcb *t = sched_find_pid(tgid);
    int ok = t &&
             !t->is_sovereign &&                                /* UT8: delete */
             cred_may_signal(&me, t->cred) &&                   /* UT9: delete */
             mac_sig_ok(mac_prof(&me), mac_prof(t->cred));
    irq_restore(fl);
    return ok;
}

static struct tcb *find_num_locked(uint32_t num, int user);   /* below */

/* DDR-1157 Fix 2: checkpoint/resume must find the target AND act on it inside one
 * g_sched_lock critical section — sched_find_pid returns a raw pointer the reaper
 * can free before the caller dereferences it (a UAF on the block/syscall path on
 * SMP). These two helpers close that window; sys_checkpoint.c calls them instead
 * of sched_find_pid + a bare deref. Return 0 or -ESRCH. */
int sched_checkpoint_pid(uint32_t num, uint32_t *gpid) {
    uint64_t fl = irq_save();
    struct tcb *t = find_num_locked(num, 0);
    int rc = -ESRCH;
    if (t) { t->checkpointed = 1; *gpid = t->pid; rc = 0; }
    irq_restore(fl);
    return rc;
}

/* DDR-1188 A4 S3: find and grant inside one g_sched_lock section (DDR-1157). */
int sched_grant_pid(uint32_t num, uint32_t rights) {
    uint64_t fl = irq_save();
    struct tcb *t = find_num_locked(num, 0);
    int rc = t ? sched_grant(t, rights) : -ESRCH;
    if (rc == 0) {
        /* The threads of a process share one capability table (DDR-1181
         * §3.6), so the handle is valid for all of them: give it to every live
         * thread of the process, not only the one the pid named (Codex on
         * #138). A thread created later copies it from its creator. */
        struct tcb *u = t;
        do {
            if (u->caps == t->caps && th_state(u) != THREAD_ZOMBIE && th_state(u) != THREAD_DONE)
                u->sched_cap = t->sched_cap;
            u = u->next;
        } while (u != t);
    }
    irq_restore(fl);
    return rc;
}

int sched_resume_pid(uint32_t num, uint32_t *gpid) {
    uint64_t fl = irq_save();
    struct tcb *t = find_num_locked(num, 0);
    int rc = -ESRCH;
    if (t) {
        /* Clear BEFORE unblocking (DDR-837 order): the other order lets the
         * target wake, reach its next syscall, still see checkpointed=1 and
         * block again. sched_unblock under g_sched_lock is safe — it takes only
         * a leaf rq lock (outer->leaf order; sched.c:96) and the rq-2 schedule
         * path takes no g_sched_lock, so there is no cycle. */
        t->checkpointed = 0;
        *gpid = t->pid;
        if (th_state(t) == THREAD_BLOCKED)
            sched_unblock(t);
        rc = 0;
    }
    irq_restore(fl);
    return rc;
}

/* DDR-1159 (Fix 3): the AETHER tcb_by_pid callers dereferenced a raw tcb* after
 * an UNLOCKED ring walk (sys_kill_agent WRITES sig_pending; sys_agent_metrics
 * READS run_ticks/dispatches/state/mem_used; roster_active walks). Same SMP
 * use-after-free class as DDR-1157: the reaper unlinks under g_sched_lock then
 * frees OUTSIDE it, so an unlocked walk+deref can touch a freed TCB. These
 * helpers hold g_sched_lock across find+act (irq_save/irq_restore are the
 * file-local g_sched_lock wrappers). find_user_pid_locked is tcb_by_pid's body
 * (is_user predicate kept) called WITH the lock held — a live, unfreeable TCB. */
static struct tcb *find_user_pid_locked(uint32_t pid) {
    if (pid == 0)
        return 0;
    struct tcb *t = current_thread;
    do {
        if (t->is_user && t->pid == pid &&
            th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
            return t;
        t = t->next;
    } while (t != current_thread);
    return 0;
}

/* DDR-1225 §6.3: the same, for a number a program passed in: the live thread
 * (only a user one if `user`) the CALLER knows by `num`. Every such lookup
 * goes through here.
 * g_sched_lock is HELD (DDR-1157): the reaper frees a TCB only after unlinking
 * it under this lock, so a node still on the ring cannot be freed here. */
static struct tcb *find_num_locked(uint32_t num, int user) {
    if (num == 0)
        return 0;
    struct tcb *t = current_thread;
    do {
        if ((t->is_user || !user) && ns_num(current_thread, t) == num &&   /* X1: t->pid */
            th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
            return t;
        t = t->next;
    } while (t != current_thread);
    return 0;
}

/* DDR-1181 §4.7 R13: a live user thread of process `tgid`, its leader first.
 * Caller holds the topology lock. */
static struct tcb *find_user_group_live_locked(uint32_t tgid) {
    struct tcb *lead = find_user_pid_locked(tgid);
    if (lead || tgid == 0)
        return lead;
    struct tcb *t = current_thread;
    do {
        if (t->is_user && t->tgid == tgid &&
            th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
            return t;
        t = t->next;
    } while (t != current_thread);
    return 0;
}

int sched_user_pid_alive(uint32_t pid) {
    uint64_t fl = irq_save();
    int alive = find_user_pid_locked(pid) != 0;
    irq_restore(fl);
    return alive;
}

int sched_user_pid_snap(uint32_t pid, struct sched_user_snap *out) {
    uint64_t fl = irq_save();
    struct tcb *t = find_user_pid_locked(pid);
    int rc = -ESRCH;
    if (t) {
        out->run_ticks  = t->run_ticks;
        out->dispatches = t->dispatches;
        out->mem_used   = t->mm ? t->mm->mem_used : 0;
        out->state      = t->state;
        rc = 0;
    }
    irq_restore(fl);
    return rc;
}

/* DDR-1258: SIGKILL for every live process of family `id` but `skip`. The
 * scheduler lock is held; nobody's `fam` is followed. */
static void kill_family_locked(uint32_t id, const struct tcb *skip) {
    struct tcb *t = current_thread;
    do {
        if (t != skip && t->is_user && t->fam_id == id &&
            th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
            sig_raise(t, SIGKILL, 0, SI_KERNEL, 0);
        t = t->next;
    } while (t != current_thread);
}

void sched_kill_family(uint32_t id) {
    uint64_t fl = irq_save();
    kill_family_locked(id, current_thread);
    irq_restore(fl);
}

/* DDR-1258 §2.3: whom may a process of an agent signal? Itself, its family and
 * the agent's sandbox. The scheduler lock is held. */
static int family_target(const struct tcb *t) {
    const struct tcb *me = current_thread;
    uint32_t id = me->fam_id ? me->fam_id : me->tgid;
    return t->tgid == me->tgid || t->fam_id == id || (t->cred && t->cred->box == id);
}

/* `family`: SIGKILL for all of t's family; t may then be named by the number of an
 * agent that has ended. */
static int signal_num(uint32_t pid, int sig, int family) {
    struct cred me;
    cred_snap(current_thread->cred, &me);
    uint64_t fl = irq_save();
    struct tcb *t = find_num_locked(pid, 1);            /* DDR-1225: the caller's number */
    if (!t && family && pid && !me.ns)
        for (struct tcb *u = current_thread->next; u != current_thread && !t; u = u->next)
            if (u->is_user && u->fam_id == pid && th_state(u) != THREAD_ZOMBIE && th_state(u) != THREAD_DONE)
                t = u;
    int rc = -ESRCH, mac = 0, cap = 0;
    if (t && sched_agent_limits(current_thread) && !family_target(t)) {     /* FM7: 0 && */
        rc = -EPERM;
        cap = 1;
    } else if (t && !cred_may_signal(&me, t->cred)) {      /* A15: && 0; DDR-1222 A4 */
        rc = -EPERM;
    } else if (t && !mac_sig_ok(mac_prof(&me), mac_prof(t->cred))) {
        rc = -EPERM;                                /* DDR-1225 §14.3 class 3 */
        mac = 1;
    } else if (t) {
        sig_raise(t, sig, (int32_t)ns_num(t, current_thread), SI_USER, 0);  /* DDR-1174: atomic; X10 */
        if (family && t->fam_id)                                /* FM6: 0 && */
            kill_family_locked(t->fam_id, 0);
        rc = 0;
    }
    irq_restore(fl);
    if (mac)
        mac_denied(mac_prof(&me), MAC_SIGNAL);
    if (cap)
        aether_audit(current_thread->pid, 0, family ? SYS_KILL_AGENT : SYS_KILL, AR_CAP_DENIED);
    return rc;
}

int sched_signal_user_pid(uint32_t pid, int sig) { return signal_num(pid, sig, 0); }
int sched_kill_agent(uint32_t pid)               { return signal_num(pid, SIGKILL, 1); }

/* DDR-1171: a rejection reaches its rollback task. Find + mark + SIGKILL under
 * the same lock as sched_signal_user_pid (DDR-1159), and only for a task that
 * carries a log: rejecting an ordinary agent's action kills nothing. */
int sched_rollback_pid(uint32_t pid) {
    uint64_t fl = irq_save();
    struct tcb *t = find_user_pid_locked(pid);
    int rc = -ESRCH;
    if (t && t->rb_log) {
        t->rb_pending = 1;
        sig_raise(t, SIGKILL, 0, SI_KERNEL, 0);  /* DDR-1174: atomic */
        rc = 0;
    }
    irq_restore(fl);
    return rc;
}

/* 1 if a runnable/blocked thread with this pid exists (a "living parent"). */
static int pid_alive(uint32_t pid) {
    if (pid == 0)
        return 0;              /* parent_pid 0 == kernel/none -> treat as orphan */
    struct tcb *t = current_thread;
    do {
        /* DDR-1181 §4.7 R12: parent_pid is a tgid, and the parent lives while
         * ANY of its threads does (its leader may have ended first). */
        if (t->tgid == pid && th_state(t) != THREAD_ZOMBIE && th_state(t) != THREAD_DONE)
            return 1;
        t = t->next;
    } while (t != current_thread);
    return 0;
}

/* Low-priority kernel thread: reap orphaned zombies (exited user procs whose
 * parent is gone and which no wait4 is collecting), bounding the zombie leak. A
 * child a wait4 has claimed (reap_claimed) or with a living parent is left for
 * its parent's wait4. Each victim is found and unlinked in its own pass under
 * interrupts-off, as before.
 *
 * DDR-1200 D5 (Amendment 3): a pass takes up to REAP_BATCH victims, then
 * waits ONE grace period for all of them (sched_reap_deferred), then yields.
 * With REAP_BATCH 1 every zombie waits a grace period of its own. */
#define REAP_BATCH 64
static void reaper_thread(void *arg) {
    (void)arg;
    for (;;) {
        while (__atomic_load_n(&g_reap_hold, __ATOMIC_ACQUIRE))
            yield();                           /* DDR-1238, arm C6 */
        for (int n = 0; n < REAP_BATCH; n++) {
            uint64_t fl = irq_save();
            struct tcb *victim = 0;
            struct tcb *t = current_thread->next;
            while (t != current_thread) {
                if (th_state(t) == THREAD_ZOMBIE && !t->reap_claimed && !pid_alive(t->parent_pid)) {
                    victim = t;
                    break;
                }
                t = t->next;
            }
            struct mm *vmm = 0;
            if (victim) {
                vmm = victim->mm;              /* DDR-1181: the AS goes with the mm */
                sched_ring_unlink(victim);     /* claim + unlink atomically under the lock */
            }
            irq_restore(fl);
            if (!victim)
                break;
            sched_free_tcb(victim);            /* free outside the lock (cap-2a D2) */
            mm_detach(vmm);                    /* last ref destroys the page tables */
        }
        sched_reap_deferred();                 /* DDR-1200 D5: one grace period, then free */
#if SAN_FUZZ
        /* DDR-1264 3.4: asleep for a tick. A thread that waits by yielding holds back every new process. */
        static spinlock_t nl;
        int never = 0;
        uint64_t fl = spin_lock_irqsave(&nl);
        sched_block_timeout(&nl, &never, 1);
        spin_unlock_irqrestore(&nl, fl);
#else
        yield();
#endif
    }
}

/* DDR-996 §5: force the freed-while-queued window deterministically.
 *
 * The CI artefact arose from a spawn/exit storm (init respawning a failing
 * service), which is rare by nature. This drives the IDENTICAL path —
 * sched_free_tcb reached with rq_on still set — without depending on a race:
 * create a thread, make it runnable so it is pushed onto a runqueue, and
 * destroy it before it is ever dispatched. That is a real scenario in its own
 * right (spawn-failure cleanup), and it is the same defect: a TCB freed while a
 * queue still points at it.
 *
 * IRQs off across the unblock/destroy pair so THIS cpu cannot reschedule into
 * the victim. Another cpu may still steal and run it, which is why the gate
 * asserts caught > 0 rather than caught == n — the point is that the state
 * ARISES, and an exact count would be asserting the absence of work stealing.
 *
 * Lives here rather than in main.c because irq_save() is file-local to the
 * scheduler, and because poking at rq membership belongs next to the code that
 * owns it. Returns how many victims were created. */
static void rqfree_victim_thread(void *arg) {
    (void)arg;
    sched_exit(0);      /* only reached if a cpu steals it before we destroy it */
}

int sched_rqfree_probe(int n) {
    int made = 0;
    for (int i = 0; i < n; i++) {
        struct tcb *v = sched_create_blocked(rqfree_victim_thread, 0, "rqfvic");
        if (!v)
            break;
        made++;
        /* NO irq_save around this pair. The first draft held IRQs off to stop
         * this cpu rescheduling into the victim — and hung the boot for ~22 s,
         * because sched_free_tcb -> switch_wait_offcpu (sched.c:479) is an
         * UNBOUNDED spin, and spinning with IF clear is exactly the DDR-981
         * livelock. The window does not need the mask: unblock and destroy are
         * adjacent, so the victim is usually still unpicked. */
        sched_unblock(v);      /* -> rq_push: now linked, rq_on = 1 */
        sched_destroy(v);      /* the wait4 reap path, verbatim     */
        /* Checked HERE, inside the loop, because nothing has allocated since
         * the free — so a hit is unambiguously a dangling reference rather than
         * a recycled address that happens to match. */
        if (rq_references(v))
            __atomic_add_fetch(&g_rqfree_leaked, 1, __ATOMIC_RELAXED);
    }
    return made;
}

void sched_start_reaper(void) {
    sched_create(reaper_thread, 0, "reaper");
}

#if ZANCHOR_TEST
/* ---- DDR-1201 sec.5: the probe ---------------------------------------------
 * Each round makes one kernel thread exit, holds it on its CPU as a ZOMBIE
 * (za_hold), and lets a collector on another CPU unlink it meanwhile:
 *   claim = 0  the reaper takes it (an orphan: parent_pid 0);
 *   claim = 1  this thread reaps it with sched_destroy(), the function
 *              sys_wait4 calls, after claiming it the way sched_wait_child
 *              does so the reaper leaves it alone.
 * Lives here because irq_save() and the hooks are file-local. */
#define ZA_WAIT_TICKS 800u

/* The victim's whole body: exit, so it becomes the ZOMBIE that za_hold holds. */
static void za_victim_thread(void *arg) {
    (void)arg;
    sched_exit(0);              /* ZOMBIE: the only state a collector unlinks */
}

/* One round. claim = 0: the reaper unlinks the victim; claim = 1: this thread
 * does, with sched_destroy. Returns 1 if ZA_NEED ticks landed on the unlinked
 * victim, 0 if not, and -1 if the round timed out with the victim possibly
 * still holding: the caller must then stop, because the hooks follow ONE
 * victim and a new round would overwrite the one still in flight. */
static int za_round(int claim, uint32_t *held) {
    struct tcb *v = sched_create_blocked(za_victim_thread, 0, "zavic");
    if (!v)
        return -1;
    uint64_t fl = irq_save();
    v->reap_claimed = claim ? 1 : 0;
    __atomic_store_n(&g_za_stage, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_za_unlinked, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_za_hits, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_za_ok, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_za_victim, v, __ATOMIC_RELEASE);
    irq_restore(fl);
    sched_unblock(v);

    uint64_t dl = g_ticks + ZA_WAIT_TICKS;
    while (__atomic_load_n(&g_za_stage, __ATOMIC_ACQUIRE) == 0 && g_ticks < dl)
        yield();
    if (__atomic_load_n(&g_za_stage, __ATOMIC_ACQUIRE) == 0) {
        /* It never reached the hold. It may still be running, so it is left
         * alone; only the hooks are disarmed. A claimed one is then never
         * reaped, which is acceptable in a run that has already failed. */
        fl = irq_save();
        __atomic_store_n(&g_za_victim, (struct tcb *)0, __ATOMIC_RELEASE);
        irq_restore(fl);
        return -1;
    }
    *held += 1;
    if (claim)
        sched_destroy(v);       /* unlink now; it frees once the hold is over */
    while (__atomic_load_n(&g_za_stage, __ATOMIC_ACQUIRE) != 2 && g_ticks < dl)
        yield();
    if (__atomic_load_n(&g_za_stage, __ATOMIC_ACQUIRE) != 2)
        return -1;              /* still holding: no further round is safe */
    return (int)__atomic_load_n(&g_za_ok, __ATOMIC_ACQUIRE);
}

void sched_zanchor_probe(uint32_t rounds, struct za_result *out) {
    out->rounds = rounds;
    out->reap_held = out->reap_hit = 0;
    out->destroy_held = out->destroy_hit = 0;
    out->hits = 0;
    out->aborted = 0;
    for (uint32_t i = 0; i < rounds && !out->aborted; i++) {
        int r = za_round(0, &out->reap_held);
        if (r > 0)
            out->reap_hit++;
        out->hits += __atomic_load_n(&g_za_hits, __ATOMIC_ACQUIRE);
        if (r < 0) {
            out->aborted = 1;
            break;
        }
        r = za_round(1, &out->destroy_held);
        if (r > 0)
            out->destroy_hit++;
        out->hits += __atomic_load_n(&g_za_hits, __ATOMIC_ACQUIRE);
        if (r < 0)
            out->aborted = 1;
    }
    out->escaped = __atomic_load_n(&g_za_escaped, __ATOMIC_ACQUIRE);
}
#endif


/* ---- DDR-895 (item 16): the dump ----------------------------------------
 * Probe-gated (DDR-804). Prints the first divergence and the per-thread
 * accounting that separates H1 from H2. Bounded output: the ring is fixed and
 * only the first 24 divergent entries print, because DDR-790 already showed
 * per-iteration output evicts other gates' markers from the 4 KiB log ring.
 */
void sched_trace_dump(void) {
    kputs("[schedtrace] picks=");
    kputdec(g_trace_n);
    kputs(" diverge=");
    kputdec(g_trace_diverge);
    kputs(" first_div_tick=");
    kputdec(g_trace_first_div_tick);
    kputs(" floor=");
    kputdec(SH_GET(g_dbg_floor));
    kputs("\n");

    unsigned shown = 0;
    for (uint32_t i = 0; i < g_trace_n && shown < 24; i++) {
        if (g_trace[i].fair_tid == g_trace[i].fifo_tid)
            continue;
        kputs("[schedtrace] t=");      kputdec(g_trace[i].tick);
        kputs(" cpu=");                kputdec(g_trace[i].cpu);
        kputs(" fifo=");               kputdec(g_trace[i].fifo_tid);
        kputs("/vr=");                 kputdec(g_trace[i].fifo_vr);
        kputs(" fair=");               kputdec(g_trace[i].fair_tid);
        kputs("/vr=");                 kputdec(g_trace[i].fair_vr);
        kputs(" depth=");              kputdec(g_trace[i].depth);
        kputs("\n");
        shown++;
    }

    /* Per-thread accounting. v_at_create/v_at_wake versus the floor is the
     * measurement: H2 shows entries far below it, H1 does not. */
    uint64_t fl = irq_save();
    struct tcb *start = current_thread, *c = start;
    unsigned n = 0;
    do {
        if (c && n < 24) {
            kputs("[schedacct] tid=");  kputdec(c->tid);
            kputs(" ");                 kputs(c->name ? c->name : "?");
            kputs(" vr=");              kputdec(SH_GET(c->dbg_vruntime));
            kputs(" create=");          kputdec(c->dbg_v_at_create);
            kputs(" wake=");            kputdec(c->dbg_v_at_wake);
            kputs(" picks=");           kputdec(c->dbg_picks);
            kputs(" ticks=");           kputdec(c->dbg_ticks);
            kputs("\n");
            n++;
        }
        c = c ? c->next : 0;
    } while (c && c != start && n < 24);
    irq_restore(fl);
}
