/* kernel/apic/lapic.c — Local APIC bring-up + APIC timer (DDR-714 stage A).
 *
 * xAPIC MMIO register layout and semantics per Intel SDM vol. 3 §11 (Advanced
 * Programmable Interrupt Controller): spurious-vector register software-enable
 * (bit 8), LVT timer periodic mode (bit 17), divide-configuration encoding, and
 * EOI at offset 0xB0. The LAPIC page is identity-mapped uncached (VMM_PCD),
 * the same pattern as the PCIe ECAM window; the mapping lands in the shared
 * boot PDPT so every address space sees it (kernel-only leaf).
 */
#include "lapic.h"
#include "acpi.h"
#include "vmm.h"
#include "irq.h"
#include "console.h"
#include "spinlock.h"
#include "percpu.h"
#include "sched.h"
#include "futex.h"
#include "vdso_page.h"

#define MSR_APIC_BASE      0x1Bu
#define APIC_BASE_ENABLE   (1ull << 11)

/* xAPIC MMIO register offsets (Intel SDM vol. 3, table 11-1). */
#define LAPIC_ID           0x020
#define LAPIC_TPR          0x080
#define LAPIC_EOI          0x0B0
#define LAPIC_SVR          0x0F0
#define LAPIC_ICR_LO       0x300   /* write triggers the IPI (bit 12 = busy) */
#define LAPIC_ICR_HI       0x310   /* destination LAPIC id in bits 56..63    */
#define LAPIC_ISR_BASE     0x100   /* in-service bitmap, 8 dwords, 16B stride */
#define LAPIC_IRR_BASE     0x200   /* interrupt-request bitmap, same shape    */
#define LAPIC_LVT_TIMER    0x320
#define LAPIC_TIMER_ICR    0x380   /* initial count  */
#define LAPIC_TIMER_CCR    0x390   /* current count  */
#define LAPIC_TIMER_DCR    0x3E0   /* divide config  */

#define SVR_ENABLE         0x100u
#define SVR_SPURIOUS_VEC   0xFFu
#define LVT_PERIODIC       0x20000u
#define DCR_DIV16          0x3u

struct madt {
    struct acpi_sdt_header hdr;
    uint32_t lapic_addr;
    uint32_t flags;
    uint8_t  entries[];
} __attribute__((packed));

static volatile uint8_t *g_lapic;   /* identity VA of the LAPIC page, or NULL */
static unsigned g_ncpus;
static uint32_t g_timer_count;      /* cap-3: calibrated APIC-timer count/10ms (BSP) */
#define LAPIC_MAX_CPUS 16
static uint8_t g_apic_ids[LAPIC_MAX_CPUS];   /* MADT type-0 LAPIC ids (ADR-029) */

static uint32_t lapic_rd(uint32_t off) {
    return *(volatile uint32_t *)(g_lapic + off);
}
static void lapic_wr(uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(g_lapic + off) = val;
}

unsigned lapic_cpu_count(void) { return g_ncpus; }

uint32_t lapic_id(void) {
    return g_lapic ? (lapic_rd(LAPIC_ID) >> 24) : 0;
}

uint32_t lapic_apic_id_at(unsigned i) {
    return (i < g_ncpus) ? g_apic_ids[i] : 0;
}

void lapic_send_ipi(uint32_t dest_id, uint32_t icr_low) {
    if (!g_lapic)
        return;
    lapic_wr(LAPIC_ICR_HI, dest_id << 24);
    lapic_wr(LAPIC_ICR_LO, icr_low);
    while (lapic_rd(LAPIC_ICR_LO) & (1u << 12))   /* delivery-status busy */
        __asm__ volatile("pause");
}

void lapic_eoi(void) {
    lapic_wr(LAPIC_EOI, 0);
}

/* DDR-981: fire an NMI at one CPU. NMI is the only interrupt that still reaches
 * a CPU spinning with IF clear or wedged with an un-EOI'd in-service vector —
 * which is exactly the state we are trying to tell apart. Delivery mode 100b
 * (0x400), level-assert (0x4000), edge; the vector field is ignored for NMI and
 * the CPU vectors to 2 regardless. */
void lapic_send_nmi(uint32_t dest_id) {
    lapic_send_ipi(dest_id, 0x4400u);
}

/* DDR-981: the calling CPU's own LAPIC state, read from NMI context. Lives here
 * because the register offsets do. ISR/IRR are 256-bit bitmaps in eight 16-byte
 * -strided dwords; LAPIC_TIMER_VECTOR (48) is dword 48/32 == 1, bit 48%32 == 16.
 *   svr bit 8 clear      -> the LAPIC is software-disabled
 *   lvt bit 16 set       -> the timer LVT is masked
 *   isr bit set          -> a timer interrupt was taken and never EOI'd
 *   irr bit set, isr not -> it is pending and cannot be delivered (IF clear/TPR)
 * Any of those distinguishes one DDR-977 §5 candidate from the others. */
void lapic_snapshot(uint32_t *lvt, uint32_t *tpr, uint32_t *svr,
                    uint32_t *isr48, uint32_t *irr48) {
    if (!g_lapic) {
        *lvt = *tpr = *svr = *isr48 = *irr48 = 0xFFFFFFFFu;
        return;
    }
    *lvt = lapic_rd(LAPIC_LVT_TIMER);
    *tpr = lapic_rd(LAPIC_TPR);
    *svr = lapic_rd(LAPIC_SVR);
    *isr48 = (lapic_rd(LAPIC_ISR_BASE + 0x10u) >> (LAPIC_TIMER_VECTOR % 32)) & 1u;
    *irr48 = (lapic_rd(LAPIC_IRR_BASE + 0x10u) >> (LAPIC_TIMER_VECTOR % 32)) & 1u;
}

void lapic_ap_enable(void) {
    if (!g_lapic)
        return;
    lapic_wr(LAPIC_SVR, SVR_ENABLE | SVR_SPURIOUS_VEC);
    lapic_wr(LAPIC_TPR, 0);
}

int lapic_init(void) {
    const struct madt *m = (const struct madt *)acpi_find_table("APIC");
    if (!m) {
        kputs("[apic] absent - PIT retained\r\n");
        return -1;
    }
    uint64_t base = m->lapic_addr;

    /* Count processor-LAPIC entries (type 0) — stage B's CPU roster. */
    const uint8_t *p = m->entries;
    const uint8_t *end = (const uint8_t *)m + m->hdr.length;
    g_ncpus = 0;
    while (p + 2 <= end && p[1] >= 2 && p + p[1] <= end) {
        /* type 0 = processor LAPIC: [2]=ACPI id, [3]=LAPIC id, [4..7]=flags;
         * count only enabled processors (flags bit 0), keep the id (ADR-029). */
        if (p[0] == 0 && p[1] >= 8 && (p[4] & 1) && g_ncpus < LAPIC_MAX_CPUS) {
            g_apic_ids[g_ncpus] = p[3];
            g_ncpus++;
        }
        p += p[1];
    }

    /* The hardware-enable bit in IA32_APIC_BASE is set out of reset; we do not
     * relocate the base. If firmware cleared it, re-enabling requires care we
     * defer — report and fall back to the PIT. */
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_APIC_BASE));
    if (!((((uint64_t)hi << 32) | lo) & APIC_BASE_ENABLE)) {
        kputs("[apic] hw-disabled - PIT retained\r\n");
        return -1;
    }

    if (vmm_map(base, base, VMM_RW | VMM_PCD) != 0) {
        kputs("[apic] map failed - PIT retained\r\n");
        return -1;
    }
    g_lapic = (volatile uint8_t *)(uintptr_t)base;

    lapic_wr(LAPIC_SVR, SVR_ENABLE | SVR_SPURIOUS_VEC);   /* software enable */
    lapic_wr(LAPIC_TPR, 0);                               /* accept all classes */

    kputs("[apic] up id=");
    kputdec(lapic_rd(LAPIC_ID) >> 24);
    kputs(" cpus=");
    kputdec(g_ncpus);
    kputs(" base=");
    kputhex(base);
    kputs("\r\n");
    return 0;
}

void lapic_timer_100hz(void) {
    if (!g_lapic)
        return;
    /* Calibrate: free-run the APIC timer (div 16, one-shot, masked LVT is fine —
     * we only read the count-down) across 10 PIT ticks = 100 ms. */
    lapic_wr(LAPIC_TIMER_DCR, DCR_DIV16);
    uint64_t t0 = g_ticks;
    while (g_ticks == t0)                     /* align to a tick edge */
        __asm__ volatile("hlt");
    lapic_wr(LAPIC_TIMER_ICR, 0xFFFFFFFFu);
    uint64_t t1 = g_ticks;
    while (g_ticks < t1 + 10)                 /* 100 ms of PIT time */
        __asm__ volatile("hlt");
    uint32_t elapsed = 0xFFFFFFFFu - lapic_rd(LAPIC_TIMER_CCR);
    uint32_t per_10ms = elapsed / 10;         /* APIC-timer counts per 10 ms */
    if (per_10ms == 0)
        per_10ms = 1;
    g_timer_count = per_10ms;                 /* cap-3: APs reuse this count */

    /* Periodic 100 Hz on vector 48, then hand the tick over: mask PIT IRQ0. */
    lapic_wr(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | LVT_PERIODIC);
    lapic_wr(LAPIC_TIMER_ICR, per_10ms);
    pic_mask(0);
    kputs("[apic] timer 100Hz (PIT masked) count=");
    kputdec(per_10ms);
    kputs("\r\n");
}

/* cap-3: arm the CALLING CPU's LAPIC timer at the BSP-calibrated 100 Hz. No
 * recalibration — every LAPIC shares the bus clock, and the PIT is masked by
 * now. Requires lapic_timer_100hz to have run on the BSP first (g_timer_count). */
void lapic_timer_ap_arm(void) {
    if (!g_lapic || g_timer_count == 0)
        return;
    lapic_wr(LAPIC_TIMER_DCR, DCR_DIV16);
    lapic_wr(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | LVT_PERIODIC);
    lapic_wr(LAPIC_TIMER_ICR, g_timer_count);
}

/* ---- DDR-1188 Amendment 3 (C1.5 P2): one-shot timers ------------------- */

#define HR_SLOTS      8
#define HR_PERIODIC   0     /* LVT periodic: today's tick, untouched            */
#define HR_EARLY      1     /* LVT one-shot, counting to a sleeper's deadline   */
#define HR_TAIL       2     /* LVT one-shot, counting to the tick boundary      */
#define HR_NOHZ       3     /* DDR-1188 A7: an idle AP's bounded stop (T3, T4)  */
#define HR_TICK_NS    10000000ull
#define HR_SPACE_NS   50000ull          /* T5: 50 us after the last interrupt   */
#define HR_SLACK_NS   200000ull         /* a tail interrupt this early is stale */
#define HR_BUDGET     1000u             /* T4: one-shots per thread per window  */
#define HR_WINDOW_NS  1000000000ull

struct hr_cpu {
    spinlock_t lk;
    uint32_t   npend;       /* occupied slots; read without lk as a fast path */
    uint32_t   phase;
    uint64_t   tick_at;     /* one-shot phases: mono time of the tick boundary */
    uint64_t   target;      /* one-shot phases: mono time the count runs to    */
    uint64_t   last_irq;    /* mono time of the last timer interrupt here      */
    uint64_t   woke;        /* A11 I23: one-shots whose thread then waited for us */
    uint64_t   queued;      /* A11 I23: due, but the thread was awake and waiting */
    uint64_t   nohz_t0;     /* HR_NOHZ: mono time the tick was stopped (A7 T4) */
    struct { struct tcb *t; uint64_t dl; } slot[HR_SLOTS];
};
static struct hr_cpu g_hr[LAPIC_MAX_CPUS];

static uint64_t hr_ns_to_counts(uint64_t ns) {
    /* Rounded UP (DDR-1188 A4, the T5 correction): the count starts at the
     * LAPIC write, after `now` was sampled, so a rounded-up count never
     * expires before its target. ns <= one tick: no overflow. */
    uint64_t c = (ns * g_timer_count + HR_TICK_NS - 1) / HR_TICK_NS;
    if (c == 0) c = 1;                              /* T5: never a count of 0 */
    if (c > 0xFFFFFFFFull) c = 0xFFFFFFFFull;
    return c;
}

static uint64_t hr_earliest(const struct hr_cpu *h) {
    uint64_t dl = ~0ull;
    for (int i = 0; i < HR_SLOTS; i++)
        if (h->slot[i].t && h->slot[i].dl < dl)
            dl = h->slot[i].dl;
    return dl;
}

static uint32_t hr_irr48(void) {
    return (lapic_rd(LAPIC_IRR_BASE + 0x10u) >> (LAPIC_TIMER_VECTOR % 32)) & 1u;
}

/* Count to min(earliest deadline, tick boundary). Own CPU only, lk held,
 * interrupts off, h->tick_at valid. Every LVT write is followed by a count. */
static void hr_oneshot(struct hr_cpu *h, uint64_t now) {
    uint64_t dl = hr_earliest(h);
    uint64_t target = dl < h->tick_at ? dl : h->tick_at;
    uint32_t phase  = dl < h->tick_at ? HR_EARLY : HR_TAIL;
    if (target < h->last_irq + HR_SPACE_NS)
        target = h->last_irq + HR_SPACE_NS;         /* T5 */
    if (target >= h->tick_at)                       /* the floor reached the tick: */
        phase = HR_TAIL;                            /* the tail waits for it (T5) */
    uint64_t ns = target > now ? target - now : 0;
    if (ns > HR_TICK_NS) ns = HR_TICK_NS;
    h->target = target;
    h->phase  = phase;
    lapic_wr(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR);              /* one-shot */
    lapic_wr(LAPIC_TIMER_ICR, (uint32_t)hr_ns_to_counts(ns));
}

static void hr_periodic(struct hr_cpu *h) {
    h->phase = HR_PERIODIC;
    lapic_wr(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | LVT_PERIODIC);
    lapic_wr(LAPIC_TIMER_ICR, g_timer_count);
}

/* Wake every slot whose deadline the clock has reached. lk held. Returns 1
 * when a thread it woke now waits for this CPU (DDR-1188 A11). */
static int hr_expire(struct hr_cpu *h, uint64_t now) {
    int here = 0;
    for (int i = 0; i < HR_SLOTS; i++) {
        struct tcb *t = h->slot[i].t;
        if (!t || h->slot[i].dl > now)
            continue;
        h->slot[i].t = 0;
        __atomic_store_n(&h->npend, h->npend - 1, __ATOMIC_RELAXED);
        if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_READY)
            __atomic_store_n(&h->queued, h->queued + 1, __ATOMIC_RELAXED);
        here |= futex_kick(t);  /* T3: present under lk, so still in its sleep */
    }
    return here;
}

int hrt_arm(struct tcb *t, uint64_t deadline_ns) {
    struct percpu *pc = this_cpu();
    if (!pc || !g_lapic || !g_timer_count || pc->cpu_idx >= LAPIC_MAX_CPUS)
        return 0;
    uint64_t now = ktime_mono_ns();
    if (t->hr_n == 0 || now - t->hr_win >= HR_WINDOW_NS) {   /* T4: a new window */
        t->hr_win = now;
        t->hr_n   = 0;
    }
    if (t->hr_n >= HR_BUDGET)
        return 0;                                   /* budget spent: tick only */
    struct hr_cpu *h = &g_hr[pc->cpu_idx];
    uint64_t fl = spin_lock_irqsave(&h->lk);
    int i;
    for (i = 0; i < HR_SLOTS; i++)
        if (!h->slot[i].t)
            break;
    if (i == HR_SLOTS) {
        spin_unlock_irqrestore(&h->lk, fl);
        return 0;                                   /* table full: tick only */
    }
    h->slot[i].t  = t;
    h->slot[i].dl = deadline_ns;
    __atomic_store_n(&h->npend, h->npend + 1, __ATOMIC_RELAXED);
    t->hr_cpu = pc->cpu_idx + 1;
    t->hr_n++;
    /* A timer interrupt that is already latched will run hrt_irq as soon as
     * interrupts are back on, and it programs for the earliest slot itself.
     * Re-programming under it would lose a tick (periodic) or mistake a stale
     * interrupt for a new phase. */
    if (!hr_irr48()) {
        now = ktime_mono_ns();                      /* under lk, beside the count read */
        if (h->phase == HR_PERIODIC) {
            uint64_t rem = lapic_rd(LAPIC_TIMER_CCR);       /* before any LVT write */
            uint64_t tick_at = now + rem * HR_TICK_NS / g_timer_count;
            /* The periodic fast path does not record last_irq; in periodic
             * mode the previous interrupt was one period before the next. */
            if (tick_at > HR_TICK_NS && tick_at - HR_TICK_NS > h->last_irq)
                h->last_irq = tick_at - HR_TICK_NS;
            if (deadline_ns + HR_SPACE_NS < tick_at) {
                h->tick_at = tick_at;
                hr_oneshot(h, now);
            }
        } else if (deadline_ns < h->target) {
            hr_oneshot(h, now);
        }
    }
    spin_unlock_irqrestore(&h->lk, fl);
    return 1;
}

void hrt_cancel(struct tcb *t) {
    uint32_t c = t->hr_cpu;
    if (!c)
        return;
    t->hr_cpu = 0;
    struct hr_cpu *h = &g_hr[c - 1];
    uint64_t fl = spin_lock_irqsave(&h->lk);
    for (int i = 0; i < HR_SLOTS; i++)
        if (h->slot[i].t == t) {
            h->slot[i].t = 0;
            __atomic_store_n(&h->npend, h->npend - 1, __ATOMIC_RELAXED);
        }
    /* The LAPIC is left alone (it may be another CPU's). A one-shot that now
     * has nothing due finds that in hrt_irq and moves on to the tail. */
    spin_unlock_irqrestore(&h->lk, fl);
}

int hrt_irq(void) {
    struct percpu *pc = this_cpu();
    if (!pc || pc->cpu_idx >= LAPIC_MAX_CPUS)
        return HRT_TICK;
    struct hr_cpu *h = &g_hr[pc->cpu_idx];
    /* The path every tick takes when nothing is pending: two loads, no lock,
     * no LAPIC write. phase is written only by this CPU, interrupts off. */
    if (h->phase == HR_PERIODIC && !__atomic_load_n(&h->npend, __ATOMIC_RELAXED))
        return HRT_TICK;
    uint64_t fl = spin_lock_irqsave(&h->lk);
    if (h->phase == HR_NOHZ) {
        /* DDR-1188 A7 T4: the stop's own interrupt (the bound, or a sleeper's
         * deadline), or one racing it. Wake what is due; not a tick, and no
         * reprogramming: the idle loop's exit restores the periodic timer and
         * catches the clock up. */
        uint64_t now = ktime_mono_ns();
        h->last_irq = now;
        (void)hr_expire(h, now);        /* the idle loop looks at the queue itself */
        spin_unlock_irqrestore(&h->lk, fl);
        return HRT_EARLY;
    }
    uint64_t now = ktime_mono_ns();
    h->last_irq = now;
    int here = hr_expire(h, now), kind;
    if (h->phase == HR_EARLY || (h->phase == HR_TAIL && now + HR_SLACK_NS < h->tick_at)) {
        kind = here ? HRT_WOKE : HRT_EARLY;         /* early, or a stale interrupt */
        if (here)
            __atomic_store_n(&h->woke, h->woke + 1, __ATOMIC_RELAXED);
        hr_oneshot(h, now);
    } else {
        kind = HRT_TICK;                            /* periodic tick, or the tail */
        uint64_t dl = hr_earliest(h);
        if (dl != ~0ull &&                          /* empty table: back to periodic */
            dl + HR_SPACE_NS < now + HR_TICK_NS) {  /* the next one is before the next tick */
            h->tick_at = now + HR_TICK_NS;
            hr_oneshot(h, now);
        } else if (h->phase != HR_PERIODIC) {
            hr_periodic(h);
        }
    }
    spin_unlock_irqrestore(&h->lk, fl);
    return kind;
}

uint64_t hrt_stat(uint32_t cpu, int queued) {
    if (cpu >= LAPIC_MAX_CPUS)
        return 0;
    return __atomic_load_n(queued ? &g_hr[cpu].queued : &g_hr[cpu].woke, __ATOMIC_RELAXED);
}

/* ---- DDR-1188 Amendment 7 (C1.5 P6): tickless idle on the APs ----------- */

int hrt_nohz_enter(void) {
    struct percpu *pc = this_cpu();
    if (!pc || !g_lapic || !g_timer_count || pc->cpu_idx >= LAPIC_MAX_CPUS)
        return 0;
    struct hr_cpu *h = &g_hr[pc->cpu_idx];
    int ok = 0;
    uint64_t fl = spin_lock_irqsave(&h->lk);
    /* T2 (b) as built: a one-shot phase means P2 owns the timer, and a latched
     * tick is left to arrive as a tick. A pending sleeper does not stop the
     * stop: the count runs to its deadline when that comes before the bound,
     * and a deadline inside the next tick is left to the periodic tick. */
    if (h->phase == HR_PERIODIC && !hr_irr48()) {
        uint64_t now = ktime_mono_ns();
        uint64_t ns  = (uint64_t)NOHZ_MAX_TICKS * HR_TICK_NS;
        uint64_t dl  = hr_earliest(h);              /* A7: the sleeper's deadline */
        if (dl != ~0ull && dl < now + ns)
            ns = dl > now ? dl - now : 0;
        if (ns > HR_TICK_NS) {
            uint64_t c = (ns * g_timer_count + HR_TICK_NS - 1) / HR_TICK_NS;
            if (c > 0xFFFFFFFFull)
                c = 0xFFFFFFFFull;                  /* a shorter bound, never longer */
            h->nohz_t0 = now;
            h->phase   = HR_NOHZ;
            lapic_wr(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR);          /* one-shot */
            lapic_wr(LAPIC_TIMER_ICR, (uint32_t)c);
            ok = 1;
        }
    }
    spin_unlock_irqrestore(&h->lk, fl);
    return ok;
}

uint64_t hrt_nohz_exit(void) {
    struct percpu *pc = this_cpu();
    if (!pc || pc->cpu_idx >= LAPIC_MAX_CPUS)
        return 0;
    struct hr_cpu *h = &g_hr[pc->cpu_idx];
    uint64_t k = 0;
    uint64_t fl = spin_lock_irqsave(&h->lk);
    if (h->phase == HR_NOHZ) {
        uint64_t now = ktime_mono_ns();
        k = (now - h->nohz_t0) / HR_TICK_NS;
        h->last_irq = now;
        /* A sleeper due inside the next tick (the stop's interrupt can come a
         * little before its deadline by the TSC) gets P2's one-shot, as
         * hrt_irq's tick path does; otherwise back to the periodic tick. */
        uint64_t dl = hr_earliest(h);
        if (dl != ~0ull && dl + HR_SPACE_NS < now + HR_TICK_NS) {
            h->tick_at = now + HR_TICK_NS;
            hr_oneshot(h, now);
        } else {
            hr_periodic(h);
        }
    }
    spin_unlock_irqrestore(&h->lk, fl);
    return k;
}

/* ---- DDR-1243: the calling CPU's LAPIC over a suspend ------------------- */

#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
static uint32_t g_lint[LAPIC_MAX_CPUS][2];

void lapic_save(void) {
    struct percpu *pc = this_cpu();
    if (!g_lapic || !pc || pc->cpu_idx >= LAPIC_MAX_CPUS)
        return;
    g_lint[pc->cpu_idx][0] = lapic_rd(LAPIC_LVT_LINT0);
    g_lint[pc->cpu_idx][1] = lapic_rd(LAPIC_LVT_LINT1);
}

void lapic_restore(void) {
    struct percpu *pc = this_cpu();
    if (!g_lapic || !pc || pc->cpu_idx >= LAPIC_MAX_CPUS)
        return;
    lapic_ap_enable();                              /* first: disabled, it masks every LVT */
    lapic_wr(LAPIC_LVT_LINT0, g_lint[pc->cpu_idx][0]);
    lapic_wr(LAPIC_LVT_LINT1, g_lint[pc->cpu_idx][1]);
    if (!g_timer_count)
        return;
    struct hr_cpu *h = &g_hr[pc->cpu_idx];
    uint64_t fl = spin_lock_irqsave(&h->lk);
    lapic_wr(LAPIC_TIMER_DCR, DCR_DIV16);
    uint64_t now = ktime_mono_ns(), dl = hr_earliest(h);
    h->last_irq = now;
    if (dl != ~0ull && dl + HR_SPACE_NS < now + HR_TICK_NS) {
        h->tick_at = now + HR_TICK_NS;              /* a sleeper is due before the tick */
        hr_oneshot(h, now);
    } else {
        hr_periodic(h);
    }
    spin_unlock_irqrestore(&h->lk, fl);
}
