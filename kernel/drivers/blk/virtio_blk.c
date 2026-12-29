/* kernel/drivers/blk/virtio_blk.c — virtio-blk over the virtio transport.
 *
 * Multi-instance: each disk gets its own transport handle, virtqueue, and
 * request buffer. A request is a 3-descriptor chain (header RO | data | status
 * WO). Completion is interrupt-driven; the shared INTx handler checks every
 * instance's ISR (INTx is level-triggered and may be shared) and wakes the
 * blocked caller. One request in flight per disk.
 */
#include "virtio_blk.h"
#include "errno.h"     /* DDR-955: ETIMEDOUT / EIO */
#include "blk.h"
#include "virtio.h"
#include "virtio_pci.h"
#include "power.h"
#include "console.h"
#include "pmm.h"
#include "sched.h"
#include "irq.h"
#include "lapic.h"   /* DDR-714C1: lapic_id() — MSI-X destination (the BSP) */
#include "percpu.h" /* DDR-976: read the destination AP's tick counter */
#include "string.h" /* DDR-1208: bounce copies */
#include "rgroup.h" /* DDR-1225 P5a: who read this */

extern void irq_register(unsigned irq, void (*fn)(void));   /* kernel/idt.c */

#define VIRTIO_BLK_T_IN       0
#define VIRTIO_BLK_T_OUT      1
#define VIRTIO_BLK_T_FLUSH    4           /* DDR-1143 §10.2 */
#define VIRTIO_BLK_F_FLUSH    (1u << 9)   /* device has a volatile write cache */
#define VIRTIO_BLK_T_DISCARD  11          /* DDR-1219 §3.1 */
#define VIRTIO_BLK_F_DISCARD  (1u << 13)
#define VIRTIO_BLK_F_SIZE_MAX (1u << 1)
#define VIRTIO_BLK_F_SEG_MAX  (1u << 2)
#define SECTOR 512u
#define VBLK_MAX 8   /* DDR-771: 4->8 — matches BLK_MAX; MSI-X window relocated to
                      * 56-63 (clear of net@54/input@55) so >4 disks register */

struct virtio_blk_req {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

/* DDR-BLK-1: per-request slot — multiple requests are in flight per disk.
 * Slot i's DMA header lives at reqbuf + i*32 (16B header + status byte). */
#define VBLK_NREQ 8
/* DDR-1208 D1: each slot owns a 32 KiB DMA bounce, so the device never holds a
 * pointer to caller memory; requests are split to fit it. */
#define VBLK_BOUNCE_SECTORS 64u
#define VBLK_BOUNCE_ORDER   3u            /* 8 pages = 32 KiB */
struct vreq {
    volatile int  used;
    volatile int  done;
    volatile int  psi;    /* DDR-1188 A6 P1: this read still counts as I/O pressure */
    volatile int  orphan;   /* DDR-1208 D2: timed out; the device still owns it */
    uint64_t      bounce;   /* DDR-1208 D1: this slot's DMA buffer */
    struct tcb   *waiter;
    /* DDR-776: stuck-request watchdog. t0 is the submit tick; warned makes the
     * diagnostic fire once per request. Read lock-free from the timer ISR. */
    volatile uint64_t t0;
    volatile uint64_t lba;
    volatile int      warned;
    /* DDR-1148: which descriptor head and request type this slot holds.
     * Written at submit, read only on the timeout path and by complete()'s
     * late-completion count. BSS-zeroed (g_inst is static). */
    volatile int      head;
    volatile uint32_t type;
};

struct vblk {
    struct virtio_pci_dev dev;
    struct virtq          vq;
    struct blk_device     bd;
    uint64_t              reqbuf;
    struct vreq           req[VBLK_NREQ];
    int16_t               head2slot[256];  /* used-ring head -> slot (-1 free) */
    /* DDR-878 (item 47): a FIFO of submitters waiting for a free request slot.
     * This was a SINGLE `struct tcb *slot_waiter`, which a second waiter simply
     * overwrote — the first thread was then blocked with no record of it
     * anywhere and was never woken. The per-request `waiter` field is one slot
     * PER REQUEST and was always correct; this path had one slot PER DEVICE for
     * an unbounded number of waiters, which is the whole defect. */
    struct tcb           *slot_head;       /* oldest waiter, or 0 */
    struct tcb           *slot_tail;       /* newest waiter, or 0 */
    /* DDR-1219 A1 §7.2: tickets handed to waiters, and grants made (one per
     * slot_wake_one pop). Under compl_lock; g_inst is BSS, so 0 at start. */
    uint32_t              ios_tkt;
    uint32_t              ios_grants;
    spinlock_t            compl_lock; /* DDR-714C3/BLK-1: guards the vq + all slot
                                       * state — submit and completion now overlap
                                       * across CPUs (short, non-sleeping sections) */
    volatile int          compl_ap;
    volatile int          slot_free;  /* DDR-955: 1 when a slot just freed */   /* proof: a completion ran on a non-BSP CPU */
    /* DDR-976 sec.7: identify WHERE this device's completions were pointed, so a
     * timeout can say whether that CPU was alive. Set once at init, read only on
     * the failure path. g_inst is static (BSS), so these are zero before init —
     * unit 0 / cpu 0 is also the correct uniprocessor answer. */
    unsigned              unit;
    uint32_t              dest_cpu_idx;
    /* DDR-1138: WHO HOLDS compl_lock. spinlock_t is one byte and lock_stat
     * sees only the slow path, so nothing in the kernel could say who owned
     * this lock when a CPU froze waiting on it (DDR-1137 sec.3.2). Written
     * immediately after every acquisition, cleared immediately before every
     * release, read only by virtio_blk_dump_owners() on the [apfreeze] path.
     * Deliberately THIS lock only: an owner store on spin_lock itself is the
     * hot-path cost DDR-1047 refused, and that refusal stands. g_inst is BSS,
     * so own_site == 0 ("none") before the first acquisition. */
    volatile uint32_t     own_cpu;
    volatile uint32_t     own_tid;
    volatile uint32_t     own_site;   /* VOWN_* below; 0 = no recorded owner */
    volatile uint64_t     own_tick;
    /* DDR-1143 §10.2: 1 iff VIRTIO_BLK_F_FLUSH was negotiated. A device
     * without it is write-through by the virtio spec, so flush returns 0
     * without sending a request. */
    int                   has_flush;
    /* DDR-1219 §3.1: 1 iff VIRTIO_BLK_F_DISCARD was negotiated, and the
     * device's largest discard in sectors (config offset 36). */
    int                   has_discard;
    uint32_t              max_discard;
    uint32_t              discard_align;   /* DDR-1219 §3.7: sectors, >= 1 */
    /* DDR-1148: per-unit counters printed only on the timeout path.
     * late = completions reaped for a slot that no longer holds that head
     * (or is unused) -- DDR-1148 sec.4's hazard, COUNTED, NOT FIXED.
     * tmo  = completion-wait timeouts on this unit. Both under compl_lock. */
    uint32_t              late;
    uint32_t              tmo;
};

/* DDR-1138: which acquisition of compl_lock the owner record describes. */
enum { VOWN_NONE = 0, VOWN_COMPLETE = 1, VOWN_SUBMIT = 2,
       VOWN_SLOTWAIT = 3, VOWN_DONEWAIT = 4 };

/* Call with compl_lock HELD, right after taking it. this_cpu() and
 * current_thread are what complete() and submit() already read today, so no
 * new GS dependency is added on this path. Plain stores: the record is a
 * diagnostic read after a freeze, not a synchronisation variable. */
static inline void vown_set(struct vblk *v, uint32_t site) {
    struct percpu *pc = this_cpu();
    v->own_cpu  = pc ? pc->cpu_idx : 0xFFFFFFFFu;
    v->own_tid  = current_thread ? current_thread->tid : 0u;
    v->own_tick = g_ticks;
    v->own_site = site;
}

/* Call with compl_lock still HELD, right before releasing it. */
static inline void vown_clear(struct vblk *v) {
    v->own_site = VOWN_NONE;
}

/* DDR-878: one-shot witness that two submitters really do wait at once. */
static volatile int g_multiwait_seen;

static struct vblk g_inst[VBLK_MAX];
static unsigned    g_ninst;

/* DDR-1160: the per-head half of complete(), with no ring access, so the
 * stale-head case can be driven without a device. compl_lock HELD. */
static void slot_wake_one(struct vblk *v);

static void reap_head(struct vblk *v, int head) {
    int s = (head >= 0 && head < 256) ? v->head2slot[head] : -1;
    if (head >= 0 && head < 256)
        v->head2slot[head] = -1;
    if (s < 0 || s >= VBLK_NREQ) {
        /* DDR-1160: a head whose slot timed out maps to no slot. Still a late
         * completion -- DDR-1148's counter is kept. */
        v->late++;
        return;
    }
    /* DDR-1208 D2: the late completion of a timed-out request. Its slot was
     * held since the timeout; only now is its memory the driver's again. */
    if (v->req[s].orphan) {
        v->req[s].orphan = 0;
        v->req[s].used = 0;
        v->late++;
        slot_wake_one(v);
        return;
    }
    /* DDR-1148 sec.4: a stale completion for a slot that moved on. */
    if (!v->req[s].used || v->req[s].head != head)
        v->late++;
    if (v->req[s].psi) {                         /* DDR-1188 A6 P1: the stall ends at */
        v->req[s].psi = 0;                       /* completion, not when the issuer runs */
        __atomic_sub_fetch(&g_psi_io_wait, 1, __ATOMIC_RELAXED);
    }
    v->req[s].done = 1;                          /* wake THIS request's submitter */
    if (v->req[s].waiter) {
        struct tcb *w = v->req[s].waiter;
        v->req[s].waiter = 0;
        sched_unblock(w);
    }
}

/* DDR-1160, DDR-1208 D2: a slot whose data wait timed out. The device still
 * owns the chain, and with it this slot's header, status byte and bounce, so
 * the slot is held (used stays 1), not released: nobody reuses it, and the
 * head->slot map stays so the late completion finds it and frees it
 * (reap_head). The waiter has gone. compl_lock HELD. */
static void data_timeout_release(struct vblk *v, int s) {
    v->req[s].orphan = 1;
    v->req[s].waiter = 0;
}

static void complete(struct vblk *v) {
    /* DDR-714C3: runs on whatever CPU the vector targets. The lock closes the
     * lost-wakeup race against submit()'s check-then-block (the locks-4
     * pattern: the requester publishes BLOCKED under this same lock). */
    uint64_t fl = spin_lock_irqsave(&v->compl_lock);
    vown_set(v, VOWN_COMPLETE);                  /* DDR-1138 */
    uint32_t len;
    int head;
    while ((head = virtq_pop_used(&v->vq, &len)) >= 0) {
        reap_head(v, head);
        virtq_free_chain(&v->vq, head);
    }
    struct percpu *pc = this_cpu();
    if (pc && !pc->is_bsp)
        v->compl_ap = 1;              /* C3 proof: completion off the BSP */
    vown_clear(v);                               /* DDR-1138 */
    spin_unlock_irqrestore(&v->compl_lock, fl);
}

static void reap(struct vblk *v) {
    uint8_t isr = virtio_pci_isr_ack(&v->dev);   /* read-to-clear, deasserts INTx */
    if (!(isr & 1))
        return;
    complete(v);
}

/* Shared INTx handler: a level-triggered line may be shared, so poll all. */
static void virtio_blk_irq(void) {
    for (unsigned i = 0; i < g_ninst; i++)
        reap(&g_inst[i]);
}

/* DDR-714C1: per-device MSI-X handlers — unshared vector, no ISR-ack read
 * (that register is the INTx deassert; MSI-X does not use it). */
#define VBLK_MSIX_BASE 56   /* DDR-771: 8-vector window 56-63, clear of timer(48),
                             * wake(49), net(54), input(55) */
static void vblk_msix0(void) { complete(&g_inst[0]); }
static void vblk_msix1(void) { complete(&g_inst[1]); }
static void vblk_msix2(void) { complete(&g_inst[2]); }
static void vblk_msix3(void) { complete(&g_inst[3]); }
static void vblk_msix4(void) { complete(&g_inst[4]); }
static void vblk_msix5(void) { complete(&g_inst[5]); }
static void vblk_msix6(void) { complete(&g_inst[6]); }
static void vblk_msix7(void) { complete(&g_inst[7]); }
static irq_handler_fn const vblk_msix_fn[VBLK_MAX] =
    { vblk_msix0, vblk_msix1, vblk_msix2, vblk_msix3,
      vblk_msix4, vblk_msix5, vblk_msix6, vblk_msix7 };

/* DDR-776: stuck-request watchdog (Section B#3 diagnosis). Driven from the timer
 * path, so it still runs when a submitter is blocked forever on a lost completion
 * — only the waiting thread is stuck, the timer keeps ticking. Prints once per
 * request so a failing CI run NAMES the stuck request instead of just timing out.
 *
 * Deliberately lock-free: taking compl_lock from the timer ISR would add a
 * deadlock surface to the very subsystem under investigation. All fields read are
 * volatile scalars and this is diagnostic output only — a torn read can at worst
 * print a stale LBA, and the watchdog never mutates driver state (S6). Work per
 * call is bounded at VBLK_MAX * VBLK_NREQ scalar checks (S2). */
#define VBLK_STUCK_TICKS 500u          /* 5 s @100 Hz */

void virtio_blk_watchdog(void) {
    for (unsigned i = 0; i < g_ninst; i++) {
        struct vblk *v = &g_inst[i];
        for (int s = 0; s < VBLK_NREQ; s++) {
            if (!v->req[s].used || v->req[s].done || v->req[s].warned)
                continue;
            if (g_ticks - v->req[s].t0 < VBLK_STUCK_TICKS)
                continue;
            v->req[s].warned = 1;      /* once per request — no log spam */
            kputs("[vblk] stuck dev="); kputdec(i);
            kputs(" slot=");           kputdec((uint64_t)s);
            kputs(" lba=");            kputdec(v->req[s].lba);
            kputs(" age=");            kputdec(g_ticks - v->req[s].t0);
            kputs(" ticks\r\n");
        }
    }
}

/* DDR-714C3 proof: 1 if any disk's completion handler ran on a non-BSP CPU. */
int virtio_blk_completed_on_ap(void) {
    for (unsigned i = 0; i < g_ninst; i++)
        if (g_inst[i].compl_ap)
            return 1;
    return 0;
}

/* DDR-BLK-1: multi-in-flight submit. All slot + vq state under compl_lock
 * (the locks-4 pattern from C3: waits publish BLOCKED under the lock via
 * sched_block_on, so completions on any CPU can't lose the wakeup). The old
 * one-in-flight busy sleep-mutex is gone — a caller blocks only on ITS OWN
 * request; others proceed concurrently, on any CPU. */
/* DDR-878: pop the oldest waiter and wake it. Called with compl_lock held, on
 * every path that frees a request slot. Waking ONE per freed slot (rather than
 * all) keeps the wake count equal to the resource count; the woken thread
 * re-checks in submit()'s loop and re-queues if another CPU took the slot
 * first, so a spurious wake is safe and a lost one is not possible. */
/* DDR-1156 §2: wakes that popped a waiter which is NOT THREAD_BLOCKED, i.e. a
 * stale or recycled entry on the slot wait list. A correct wake only ever pops
 * a blocked thread, so this stays 0 on a healthy kernel; a non-zero value is
 * the signature DDR-1156's unlink fix removes. Instrument only. */
static volatile uint32_t g_vblk_wake_notblocked;
uint32_t vblk_wake_notblocked(void) {
    return __atomic_load_n(&g_vblk_wake_notblocked, __ATOMIC_RELAXED);
}

/* DDR-1219 A1 §7.3: the iosched probe's grant trace, for the disk g_ios_on
 * names only. Written under compl_lock; read by the probe after it clears
 * g_ios_on. */
#define IOS_TRACE 8
static struct tcb *g_ios_trace[IOS_TRACE];
static uint32_t g_ios_ntr;
static struct vblk *volatile g_ios_on;

/* DDR-1219 A1 §7.2: the pick. The list stays in arrival order; this walks
 * it and pops (a) the oldest-ticket waiter that has seen IOS_AGE grants since
 * it first joined, else (b) the highest sched_eff_prio, (c) ties to the
 * oldest ticket. */
#define IOS_AGE 4u
static void slot_wake_one(struct vblk *v) {
    struct tcb *w = 0, *wp = 0;
    int waged = 0;
    uint32_t wpr = 0;
    for (struct tcb *p = 0, *e = v->slot_head; e; p = e, e = e->blk_wait_next) {
        int aged = v->ios_grants - e->blk_wait_g0 >= IOS_AGE;      /* IO3: 0 */
        uint32_t pr = sched_eff_prio(e);                            /* IO1: 0 */
        int better;
        if (!w)
            better = 1;
        else if (aged != waged)
            better = aged;                         /* (a) aged first */
        else if (!aged && pr != wpr)
            better = pr > wpr;                     /* (b) priority */
        else
            better = (int32_t)(e->blk_wait_tkt - w->blk_wait_tkt) < 0;   /* (c); IO2: > 0 */
        if (better) {
            w = e; wp = p; waged = aged; wpr = pr;
        }
    }
    if (!w)
        return;
    if (wp)
        wp->blk_wait_next = w->blk_wait_next;
    else
        v->slot_head = w->blk_wait_next;
    if (v->slot_tail == w)
        v->slot_tail = wp;
    w->blk_wait_next = 0;
    v->ios_grants++;
    if (g_ios_on == v && g_ios_ntr < IOS_TRACE)  /* DDR-1219 A1: probe only */
        g_ios_trace[g_ios_ntr++] = w;
    v->slot_free = 1;      /* DDR-955: signal that a slot is available */
    /* DDR-1156 §2: a correctly-waiting submitter is THREAD_BLOCKED here. Any
     * other state means this entry was left behind (the timeout bug) and the
     * thread has since departed — count it and DO NOT wake it, so a stale pop
     * is observed rather than written through. With the §3 unlink in place this
     * branch is never taken. */
    if (th_state(w) == THREAD_BLOCKED)
        sched_unblock(w);
    else
        __atomic_add_fetch(&g_vblk_wake_notblocked, 1, __ATOMIC_RELAXED);
}

/* DDR-1156 §3: remove t from the slot wait list. Call with compl_lock HELD.
 * Used on the slot-wait timeout path so a thread that gave up waiting is never
 * left reachable from slot_head (a later slot_wake_one would otherwise pop a
 * departed, possibly freed, TCB). */
static void blk_slot_unlink(struct vblk *v, struct tcb *t) {
    struct tcb *prev = 0;
    for (struct tcb *e = v->slot_head; e; e = e->blk_wait_next) {
        if (e == t) {
            if (prev) prev->blk_wait_next = t->blk_wait_next;
            else      v->slot_head        = t->blk_wait_next;
            if (v->slot_tail == t) v->slot_tail = prev;
            t->blk_wait_next = 0;
            return;
        }
        prev = e;
    }
}

/* DDR-1143 §10.2: flushes issued / flushes that completed with status 0,
 * across every unit. The smoke-part virtio arm asserts they are equal. */
static volatile uint32_t g_vblk_flush_issued, g_vblk_flush_ok;

/* `type` is VIRTIO_BLK_T_IN, _OUT, _FLUSH or _DISCARD. A flush carries no data
 * descriptor: header + status only (virtio 1.x 5.2.6). A discard carries one
 * 16-byte segment { sector, num_sectors = count, flags = 0 } (DDR-1219 §3.1). */
static int submit(struct vblk *v, uint64_t lba, uint64_t data_phys,
                  uint32_t count, uint32_t type) {
    int to_device = (type == VIRTIO_BLK_T_OUT);
    int discard = (type == VIRTIO_BLK_T_DISCARD);
    uint64_t fl = spin_lock_irqsave(&v->compl_lock);
    vown_set(v, VOWN_SUBMIT);                    /* DDR-1138 */

    /* Claim a request slot; sleep (never spin) when all are in flight. */
    int s, ticketed = 0;
    for (;;) {
        for (s = 0; s < VBLK_NREQ; s++)
            if (!v->req[s].used)
                break;
        if (s < VBLK_NREQ)
            break;
        /* Enqueue at the tail, then block. Both under compl_lock, which is the
         * same lock the release path takes — that is what makes the
         * check-then-block safe (the locks-4 pattern). */
        current_thread->blk_wait_next = 0;
        if (!ticketed) {                   /* DDR-1219 A1 §7.2 item 3: a */
            current_thread->blk_wait_tkt = v->ios_tkt++;   /* re-queue keeps */
            current_thread->blk_wait_g0 = v->ios_grants;   /* its place and age */
            ticketed = 1;
        }
        if (v->slot_tail) {
            /* This is the old bug's precondition, made observable: a SECOND
             * submitter queueing while a first is already waiting is exactly
             * the case the single `slot_waiter` pointer overwrote. Printed once
             * so a gate can assert it actually happens — without it, "the fix
             * works" would rest on the queue never being exercised at all. */
            if (!g_multiwait_seen) {
                g_multiwait_seen = 1;
                kputs("[vblk] slot wait list depth>=2\r\n");
            }
            v->slot_tail->blk_wait_next = current_thread;
        } else {
            v->slot_head = current_thread;
        }
        v->slot_tail = current_thread;
        /* DDR-1138: sched_block_timeout DROPS compl_lock while this thread
         * sleeps and re-takes it before returning, so the record is cleared
         * across the call and set again after it -- never stale. */
        vown_clear(v);
        int _to = sched_block_timeout(&v->compl_lock, &v->slot_free, 500);
        vown_set(v, VOWN_SLOTWAIT);
        /* DDR-1156 §3/§8: whatever way the wait ended, this thread is no longer
         * waiting, so it must not be on the list. After a normal wake
         * slot_wake_one already popped it and this is a no-op; after a timeout,
         * or a no-sleep return (slot_free was already 1, so the callee returned
         * 0 without blocking), it removes the entry -- otherwise the retry
         * below would link us a second time (a self-loop) and a departed TCB
         * would stay reachable from slot_head. Under compl_lock. */
        blk_slot_unlink(v, current_thread);
        if (_to == -ETIMEDOUT) {
            kputs("[vblk] slot wait timeout\r\n");
            vown_clear(v);
            spin_unlock_irqrestore(&v->compl_lock, fl);
            return -EIO;
        }
        v->slot_free = 0;
    }
    v->req[s].used = 1;
    v->req[s].done = 0;
    v->req[s].waiter = current_thread;
    v->req[s].t0 = g_ticks;              /* DDR-776: watchdog arm point */
    v->req[s].lba = lba;
    v->req[s].warned = 0;

    /* DDR-1208 D1: the device sees only this slot's bounce. count <= 64. */
    uint64_t dma = v->req[s].bounce;
    if (to_device)
        memcpy((void *)(uintptr_t)dma, (const void *)(uintptr_t)data_phys,
               (size_t)SECTOR * count);
    if (discard) {                         /* DDR-1219 §3.1: the one segment */
        volatile uint64_t *seg = (volatile uint64_t *)(uintptr_t)dma;
        seg[0] = lba;                              /* sector                */
        seg[1] = (uint64_t)count;                  /* num_sectors, flags = 0 */
    }

    uint64_t hdr = v->reqbuf + (uint64_t)s * 32;   /* 16B header + status byte */
    struct virtio_blk_req *h = (struct virtio_blk_req *)(uintptr_t)hdr;
    volatile uint8_t *status = (volatile uint8_t *)(uintptr_t)(hdr + 16);
    h->type = type;
    h->reserved = 0;
    h->sector = discard ? 0 : lba;         /* a discard's range is in its segment */
    *status = 0xFF;

    struct virtq_buf bufs[3] = {
        { hdr,       sizeof(struct virtio_blk_req), 0 },
        { dma,       discard ? 16u : SECTOR * count, (to_device || discard) ? 0 : 1 },
        { hdr + 16,  1,                             1 },
    };
    if (type == VIRTIO_BLK_T_FLUSH)
        bufs[1] = bufs[2];                 /* header + status only */
    int head = virtq_add(&v->vq, bufs, type == VIRTIO_BLK_T_FLUSH ? 2 : 3);
    if (head < 0 || head >= 256) {
        v->req[s].used = 0;
        v->req[s].waiter = 0;
        /* This path frees a slot too. The original woke nobody here, so a
         * descriptor-exhaustion failure could strand every waiter even with the
         * single-waiter bug fixed. Same release, same wake. */
        slot_wake_one(v);
        vown_clear(v);                           /* DDR-1138 */
        spin_unlock_irqrestore(&v->compl_lock, fl);
        return -1;
    }
    v->head2slot[head] = (int16_t)s;
    v->req[s].head = head;                         /* DDR-1148 */
    v->req[s].type = type;
    virtq_publish(&v->vq, head);
    virtio_pci_notify(&v->dev, &v->vq, 0);

    /* DDR-976 sec.7: sample the DESTINATION CPU's tick counter before blocking.
     * On a timeout the delta answers the one question the bare message could
     * not: was the CPU this device's MSI-X points at even alive during the wait?
     * dt ~= the deadline means the AP was ticking and simply never ran the
     * completion (a delivery/handler problem); dt ~= 0 means that CPU was not
     * taking interrupts at all (a halted/wedged AP). Failure path only — the
     * healthy path pays one percpu read, and prints nothing, so this cannot
     * shift the timing it measures the way DDR-947's instrument did. */
    uint64_t dest_t0 = 0;
    { struct percpu *dp = percpu_get(v->dest_cpu_idx);
      if (dp) dest_t0 = dp->ticks; }
    /* DDR-1188 A6 P1: a thread waiting for a read is I/O pressure until the
     * read completes (reap_head) or this wait times out. req[s].psi, under
     * compl_lock, makes whichever comes first lower the count, once. */
    int psi_io = (type == VIRTIO_BLK_T_IN);
    if (psi_io)
        __atomic_add_fetch(&g_psi_io_wait, 1, __ATOMIC_RELAXED);
    v->req[s].psi = psi_io;
    while (!v->req[s].done) {
        vown_clear(v);                           /* DDR-1138: see the slot wait */
        int _to = sched_block_timeout(&v->compl_lock, &v->req[s].done, 500);
        vown_set(v, VOWN_DONEWAIT);
        if (_to == -ETIMEDOUT) {
            uint64_t dest_t1 = 0;
            { struct percpu *dp = percpu_get(v->dest_cpu_idx);
              if (dp) dest_t1 = dp->ticks; }
            struct percpu *me = this_cpu();
            kputs("[vblk] compl wait timeout unit=");
            kputdec((uint64_t)v->unit);
            kputs(" dest_cpu=");
            kputdec((uint64_t)v->dest_cpu_idx);
            kputs(" dest_dticks=");
            kputdec(dest_t1 - dest_t0);
            /* DDR-976: the ABSOLUTE counters too. A zero delta alone is
             * ambiguous -- it is equally consistent with "that CPU stopped
             * ticking" and with "percpu_get(dest) does not point at that CPU's
             * real percpu, so we read a permanent 0". dest_abs large-but-frozen
             * means the first; dest_abs==0 while bsp_abs is in the thousands
             * means the second, and the instrument itself is what is wrong. */
            kputs(" dest_abs=");
            kputdec(dest_t1);
            kputs(" bsp_abs=");
            kputdec(me ? me->ticks : 0);
            kputs(" dest_present=");
            { struct percpu *dq = percpu_get(v->dest_cpu_idx);
              kputdec(dq ? (uint64_t)dq->present : 9u); }
            /* DDR-976: EVERY cpu's absolute tick count, not just the dest's.
             * "only unit 2 times out" is not by itself evidence that CPU 3 is
             * the sick one -- unit 2 is the SFS scratch disk the self-tests
             * hammer, so it may simply be the only device with enough traffic to
             * expose a fault that all the APs share. This line settles which:
             * one frozen counter among moving ones, or all APs frozen. */
            kputs(" ticks[");
            for (unsigned _c = 0; _c < 4u; _c++) {
                struct percpu *cp = percpu_get(_c);
                if (_c) kputs(",");
                kputdec(cp ? cp->ticks : 0);
            }
            kputs("]");
            kputs(" on_cpu=");
            kputdec(me ? (uint64_t)me->cpu_idx : 99u);
            kputs(" lba=");
            kputdec(lba);
            kputs("\r\n");
            /* DDR-1148: a SECOND line, one atomic kline emit, naming what the
             * line above cannot: the request type (FLUSH and a superblock
             * write are both lba 0), whether the device wrote status (255 =
             * the driver's pre-fill, never written), and the ring -- used_idx
             * != last_used means the device completed and nobody reaped it.
             * Nothing is judged; the reader compares. Failure path only. */
            {
                v->tmo++;
                kline k;
                kline_init(&k);
                kline_s(&k, "[vblkto] unit=");    kline_d(&k, (uint64_t)v->unit);
                kline_s(&k, " type=");            kline_d(&k, (uint64_t)type);
                kline_s(&k, " status=");          kline_d(&k, (uint64_t)*status);
                kline_s(&k, " head=");            kline_d(&k, (uint64_t)v->req[s].head);
                kline_s(&k, " used_idx=");
                kline_d(&k, (uint64_t)((volatile struct virtq_used *)v->vq.used)->idx);
                kline_s(&k, " last_used=");       kline_d(&k, (uint64_t)v->vq.last_used);
                kline_s(&k, " avail_idx=");
                kline_d(&k, (uint64_t)((volatile struct virtq_avail *)v->vq.avail)->idx);
                kline_s(&k, " late=");            kline_d(&k, (uint64_t)v->late);
                kline_s(&k, " tmo=");             kline_d(&k, (uint64_t)v->tmo);
                kline_s(&k, "\r\n");
                kline_emit(&k);
            }
            if (v->req[s].psi) {                 /* DDR-1188 A6 P1: timed out */
                v->req[s].psi = 0;
                __atomic_sub_fetch(&g_psi_io_wait, 1, __ATOMIC_RELAXED);
            }
            data_timeout_release(v, s);          /* DDR-1160 */
            vown_clear(v);                       /* DDR-1138 */
            spin_unlock_irqrestore(&v->compl_lock, fl);
            return -EIO;
        }
    }
    if (v->req[s].psi) {                         /* not reaped through reap_head */
        v->req[s].psi = 0;
        __atomic_sub_fetch(&g_psi_io_wait, 1, __ATOMIC_RELAXED);
    }

    int ok = (*status == 0);
    if (ok && type == VIRTIO_BLK_T_IN)          /* DDR-1208 D1: out of the bounce */
        memcpy((void *)(uintptr_t)data_phys, (const void *)(uintptr_t)dma,
               (size_t)SECTOR * count);
    if (type == VIRTIO_BLK_T_FLUSH && ok)
        __atomic_add_fetch(&g_vblk_flush_ok, 1, __ATOMIC_RELAXED);
    v->req[s].used = 0;                        /* release the slot ... */
    v->req[s].waiter = 0;
    slot_wake_one(v);                          /* ... and wake ONE starved submitter */
    vown_clear(v);                             /* DDR-1138 */
    spin_unlock_irqrestore(&v->compl_lock, fl);
    return ok ? 0 : -1;
}

/* DDR-1208 D1: split into bounce-sized pieces. */
static int vblk_rw(struct blk_device *bd, uint64_t lba, uint64_t p, uint32_t count,
                   uint32_t type) {
    while (count) {
        uint32_t n = count < VBLK_BOUNCE_SECTORS ? count : VBLK_BOUNCE_SECTORS;
        int r = submit((struct vblk *)bd->drv, lba, p, n, type);
        if (r)
            return r;
        lba += n;
        p += (uint64_t)n * SECTOR;
        count -= n;
    }
    return 0;
}
static int vblk_read(struct blk_device *bd, uint64_t lba, void *buf, uint32_t count) {
    int r = vblk_rw(bd, lba, (uint64_t)(uintptr_t)buf, count, VIRTIO_BLK_T_IN);
    if (r == 0)
        rg_io_charge((uint64_t)count * SECTOR);   /* DDR-1225 §12.3; J10 */
    return r;
}
static int vblk_write(struct blk_device *bd, uint64_t lba, const void *buf, uint32_t count) {
    return vblk_rw(bd, lba, (uint64_t)(uintptr_t)buf, count, VIRTIO_BLK_T_OUT);
}
/* DDR-1219 §3.1 and §3.7: discard the aligned interior of [lba, lba + count),
 * split at the device's maximum (itself a multiple of the alignment). The
 * unaligned edges stay in place: discard is advisory. The sectors sent, or
 * -ENOSYS when the feature was not negotiated, never 0 for that. */
static long vblk_discard(struct blk_device *bd, uint64_t lba, uint32_t count) {
    struct vblk *v = (struct vblk *)bd->drv;
    if (!v->has_discard)
        return -ENOSYS;
    if (lba > bd->capacity_sectors || count > bd->capacity_sectors - lba)
        return -EINVAL;
    uint64_t a = v->discard_align;
    uint64_t s = (lba + a - 1) / a * a;
    uint64_t e = (lba + count) / a * a;
    long sent = 0;
    while (s < e) {
        uint64_t left = e - s;
        uint32_t n = left < v->max_discard ? (uint32_t)left : v->max_discard;
        if (submit(v, s, 0, n, VIRTIO_BLK_T_DISCARD))
            return -EIO;
        s += n;
        sent += n;
    }
    return sent;
}
static int vblk_flush(struct blk_device *bd) {
    struct vblk *v = (struct vblk *)bd->drv;
    if (!v->has_flush)
        return 0;                          /* write-through by the spec */
    __atomic_add_fetch(&g_vblk_flush_issued, 1, __ATOMIC_RELAXED);
    return submit(v, 0, 0, 0, VIRTIO_BLK_T_FLUSH);
}

void virtio_blk_flush_stats(int *neg0, uint32_t *issued, uint32_t *ok) {
    *neg0   = g_ninst ? g_inst[0].has_flush : -1;
    *issued = __atomic_load_n(&g_vblk_flush_issued, __ATOMIC_RELAXED);
    *ok     = __atomic_load_n(&g_vblk_flush_ok, __ATOMIC_RELAXED);
}

/* DDR-1156 §4: force a slot-wait timeout and assert the waiter is unlinked.
 * Probe-gated (QEMU_PROBES=blkslotwait); runs on the LAST unit, which the gate's
 * disk config makes a blank scratch disk (never the mounted root). */
static volatile int g_sw_t9_done;      /* 1 = -EIO (expected), 2 = unexpected rc */
static volatile int g_sw_t10_done;     /* §8 arm B: same encoding as t9 */
static void vblk_sw_t10(void *arg) {
    struct vblk *v = (struct vblk *)arg;
    static uint8_t sw_buf10[SECTOR];
    /* DDR-1156 §8: slot_free is preset to 1, so the first sched_block_timeout
     * returns 0 WITHOUT sleeping while this thread is linked on the list. */
    int r = submit(v, 0, (uint64_t)(uintptr_t)sw_buf10, 1, VIRTIO_BLK_T_IN);
    g_sw_t10_done = (r == -EIO) ? 1 : 2;
}
static void vblk_sw_t9(void *arg) {
    struct vblk *v = (struct vblk *)arg;
    static uint8_t sw_buf[SECTOR];
    /* the REAL submit() path (DDR-1014: the thread under test runs the real
     * code; only the 8 occupied slots are a fixture). All slots are used, so
     * this enqueues on the slot wait list and times out after 500 ticks. */
    int r = submit(v, 0, (uint64_t)(uintptr_t)sw_buf, 1, VIRTIO_BLK_T_IN);
    g_sw_t9_done = (r == -EIO) ? 1 : 2;
    kputs("[blkslot] t9 rc=");
    kputdec((uint64_t)(r < 0 ? (unsigned)(-r) : (unsigned)r));
    kputs("\r\n");
}

extern void smp_resched_all(void);   /* kernel/apic/smp.h */
void vblk_slotwait_selftest(void) {
    if (g_ninst == 0) { kputs("[blkslot] no unit\r\n"); return; }
    struct vblk *v = &g_inst[g_ninst - 1];
    uint32_t nb0 = vblk_wake_notblocked();

    /* Occupy all 8 slots as fixtures: no device traffic, so complete() never
     * runs for this unit; warned=1 keeps the DDR-776 watchdog quiet. */
    uint64_t fl = spin_lock_irqsave(&v->compl_lock);
    for (int s = 0; s < VBLK_NREQ; s++) {
        v->req[s].used = 1; v->req[s].done = 0;
        v->req[s].warned = 1; v->req[s].t0 = g_ticks; v->req[s].waiter = 0;
    }
    spin_unlock_irqrestore(&v->compl_lock, fl);

    g_sw_t9_done = 0;
    struct tcb *t9 = sched_create(vblk_sw_t9, v, "blkslot");
    if (!t9) {
        kputs("[blkslot] spawn FAIL\r\n");
        fl = spin_lock_irqsave(&v->compl_lock);
        for (int s = 0; s < VBLK_NREQ; s++) v->req[s].used = 0;
        spin_unlock_irqrestore(&v->compl_lock, fl);
        return;
    }
    smp_resched_all();
    uint64_t dl = g_ticks + 900;           /* 500-tick timeout + margin */
    while (!g_sw_t9_done && g_ticks < dl)
        yield();
    /* let t9 fully leave the scheduler after it reported done */
    uint64_t drain = g_ticks + 50;
    while (g_ticks < drain)
        yield();

    fl = spin_lock_irqsave(&v->compl_lock);
    int clean1 = (v->slot_head == 0 && v->slot_tail == 0);
    slot_wake_one(v);                      /* no-op on a clean list */
    int clean2 = (v->slot_head == 0 && v->slot_tail == 0);
    for (int s = 0; s < VBLK_NREQ; s++) v->req[s].used = 0;   /* release fixtures */
    spin_unlock_irqrestore(&v->compl_lock, fl);

    /* DDR-1156 §8 arm B: the no-sleep return. Re-occupy every slot, preset
     * slot_free = 1, and run a second real submitter. */
    fl = spin_lock_irqsave(&v->compl_lock);
    for (int s = 0; s < VBLK_NREQ; s++) {
        v->req[s].used = 1; v->req[s].done = 0;
        v->req[s].warned = 1; v->req[s].t0 = g_ticks; v->req[s].waiter = 0;
    }
    v->slot_free = 1;
    spin_unlock_irqrestore(&v->compl_lock, fl);
    g_sw_t10_done = 0;
    int cleanb = 0;
    struct tcb *t10 = sched_create(vblk_sw_t10, v, "blkslot2");
    if (t10) {
        smp_resched_all();
        dl = g_ticks + 900;
        while (!g_sw_t10_done && g_ticks < dl)
            yield();
        drain = g_ticks + 50;
        while (g_ticks < drain)
            yield();
    }
    fl = spin_lock_irqsave(&v->compl_lock);
    cleanb = (v->slot_head == 0 && v->slot_tail == 0);
    v->slot_head = 0; v->slot_tail = 0;   /* never leave a dangling fixture */
    v->slot_free = 0;
    for (int s = 0; s < VBLK_NREQ; s++) v->req[s].used = 0;
    spin_unlock_irqrestore(&v->compl_lock, fl);

    uint32_t nb1 = vblk_wake_notblocked();
    kputs("[blkslot] PRADYOS_BLKSLOT_B cleanb=");
    kputdec((uint64_t)(unsigned)cleanb);
    kputs(" t10=");
    kputdec((uint64_t)g_sw_t10_done);
    kputs("\r\n");
    kputs("[blkslot] PRADYOS_BLKSLOT clean=");
    kputdec((uint64_t)(clean1 && clean2 ? 1u : 0u));
    kputs(" notblocked=");
    kputdec((uint64_t)(nb1 - nb0));
    kputs(" t9=");
    kputdec((uint64_t)g_sw_t9_done);
    kputs("\r\n");
}

/* DDR-1219 A1 §7.3: the I/O scheduler probe (QEMU_PROBES=iosched). Same
 * scratch unit and fixture method as DDR-1156 §4: every slot is occupied,
 * waiters join one at a time through the real submit(), one fixture slot is
 * freed, and each completed read wakes the next waiter. The grant order is
 * slot_wake_one's trace. */
#define IOS_MAXW 6
struct ios_w {
    struct vblk  *v;
    uint32_t      prio;                /* 0 = SCHED_OTHER, else SCHED_FIFO prio */
    struct tcb   *t;
    volatile int  go, done, rc;
};
static struct ios_w g_ios_w[IOS_MAXW];
static uint8_t g_ios_buf[IOS_MAXW][SECTOR];
static uint32_t g_ios_err, g_ios_unclean;

static void vblk_ios_waiter(void *arg) {
    struct ios_w *w = (struct ios_w *)arg;
    while (!w->go)
        yield();
    if (w->prio && sched_setsched_self(SCHED_FIFO, w->prio, 0, 0) != 0) {
        w->rc = -1000;                     /* traced as 9: the arm goes red */
        w->done = 1;
        return;
    }
    w->rc = submit(w->v, 0, (uint64_t)(uintptr_t)g_ios_buf[w - g_ios_w], 1,
                   VIRTIO_BLK_T_IN);
    /* A kernel thread that returns is never reaped, so it would stay counted
     * in g_rt_threads for the rest of the boot. */
    if (w->prio)
        sched_setsched_self(SCHED_OTHER, 0, 0, 0);
    w->done = 1;
}

static int ios_depth(struct vblk *v) {
    int n = 0;
    uint64_t fl = spin_lock_irqsave(&v->compl_lock);
    for (struct tcb *e = v->slot_head; e; e = e->blk_wait_next)
        n++;
    spin_unlock_irqrestore(&v->compl_lock, fl);
    return n;
}

/* Takes all the slots, or none (returns 0) if a request still holds one. After
 * a timeout the device owns the slot's memory (DDR-1208 D2). */
static int ios_take(struct vblk *v) {
    int busy = 0;
    uint64_t fl = spin_lock_irqsave(&v->compl_lock);
    for (int s = 0; s < VBLK_NREQ; s++)
        busy |= v->req[s].used | v->req[s].orphan;
    for (int s = 0; s < VBLK_NREQ && !busy; s++) {
        v->req[s].used = 1; v->req[s].done = 0;
        v->req[s].warned = 1; v->req[s].t0 = g_ticks; v->req[s].waiter = 0;
    }
    if (!busy)
        v->slot_free = 0;
    spin_unlock_irqrestore(&v->compl_lock, fl);
    return !busy;
}

static int ios_all_done(int n) {
    int all = 1;
    for (int i = 0; i < n; i++)
        all &= g_ios_w[i].done;
    return all;
}

extern int sched_grant(struct tcb *t, uint32_t rights);
/* Returns 0 when no other arm may run: this one could not start, or one of its
 * readers is still in submit() with its g_ios_w entry. */
static int ios_arm(struct vblk *v, const char *name, const uint32_t *prio, int n) {
    if (!ios_take(v)) {
        g_ios_err++;
        return 0;
    }
    int spawned = 0;
    for (int i = 0; i < n; i++) {
        struct ios_w *w = &g_ios_w[i];
        w->v = v; w->prio = prio[i]; w->go = 0; w->done = 0; w->rc = 0;
        w->t = sched_create(vblk_ios_waiter, w, "iosw");
        if (!w->t)
            break;
        if (prio[i] && sched_grant(w->t, CAP_SCHED_RT) != 0)
            w->rc = -1001;                 /* no grant: setsched fails, traced as 9 */
        spawned++;
        w->go = 1;
        smp_resched_all();
        uint64_t dl = g_ticks + 300;
        while (ios_depth(v) < i + 1 && !w->done && g_ticks < dl)
            yield();
    }
    uint64_t fl = spin_lock_irqsave(&v->compl_lock);
    g_ios_ntr = 0;
    g_ios_on = v;
    v->req[0].used = 0;                    /* free one fixture slot ... */
    slot_wake_one(v);                      /* ... and grant it */
    spin_unlock_irqrestore(&v->compl_lock, fl);
    uint64_t dl = g_ticks + 900;
    while (!ios_all_done(spawned) && g_ticks < dl)
        yield();
    fl = spin_lock_irqsave(&v->compl_lock);
    g_ios_on = 0;
    if (v->slot_head || v->slot_tail)
        g_ios_unclean++;
    v->slot_head = 0; v->slot_tail = 0;   /* never leave a dangling fixture */
    for (int s = 1; s < VBLK_NREQ; s++)   /* slot 0 carried the reads: its last */
        v->req[s].used = 0;               /* reader or a late completion frees it */
    v->slot_free = 0;
    spin_unlock_irqrestore(&v->compl_lock, fl);
    uint64_t drain = g_ticks + 20;         /* let the waiters leave */
    while (g_ticks < drain)
        yield();
    kline k; kline_init(&k);               /* DDR-1055: a gate requires it */
    kline_s(&k, "[blkslot] PRADYOS_IOS_");
    kline_s(&k, name);
    kline_s(&k, " order=");
    for (uint32_t j = 0; j < g_ios_ntr; j++) {
        int idx = 9;
        for (int i = 0; i < spawned; i++)
            if (g_ios_w[i].t == g_ios_trace[j])
                idx = i;
        if (j)
            kline_c(&k, ',');
        kline_d(&k, (uint64_t)(unsigned)idx);
    }
    for (int i = 0; i < n; i++) {
        if (i >= spawned || g_ios_w[i].rc < -100)
            kline_s(&k, ",9");
        else if (g_ios_w[i].rc != 0 || !g_ios_w[i].done)
            g_ios_err++;                   /* §7.3: any failed or unfinished read */
    }
    kline_s(&k, " .\r\n");
    kline_emit(&k);
    return ios_all_done(spawned);
}

void vblk_iosched_selftest(void) {
    if (g_ninst == 0) { kputs("[blkslot] PRADYOS_IOS FAIL no unit\r\n"); return; }
    struct vblk *v = &g_inst[g_ninst - 1];
    static const uint32_t i1[] = { 0, 0, 0 };
    static const uint32_t i0[] = { 0, 10, 0, 20, 10 };
    static const uint32_t i2[] = { 0, 10, 10, 10, 10, 10 };
    g_ios_err = 0; g_ios_unclean = 0;
    if (ios_arm(v, "I1", i1, 3) && ios_arm(v, "I0", i0, 5))
        ios_arm(v, "I2", i2, 6);
    kline k; kline_init(&k);
    kline_s(&k, "[blkslot] PRADYOS_IOS clean=");
    kline_d(&k, g_ios_unclean == 0 ? 1u : 0u);
    kline_s(&k, " err=");
    kline_d(&k, g_ios_err);
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

/* DDR-1243. A request that the device has answered but whose thread has not run
 * yet does not count: its slot and bounce stay as they are. One that timed out
 * and never came back does, and then the machine does not sleep. */
static int vblk_idle(void) {
    int idle = 1;
    for (unsigned i = 0; i < g_ninst; i++) {
        struct vblk *v = &g_inst[i];
        uint64_t fl = spin_lock_irqsave(&v->compl_lock);
        idle &= virtq_idle(&v->vq);
        spin_unlock_irqrestore(&v->compl_lock, fl);
    }
    return idle;
}

static void vblk_stop(void) {
    for (unsigned i = 0; i < g_ninst; i++)
        virtio_pci_stop(&g_inst[i].dev);
}

static int vblk_start(void) {
    for (unsigned i = 0; i < g_ninst; i++) {
        struct virtq *const q[] = { &g_inst[i].vq };
        if (virtio_pci_restart(&g_inst[i].dev, q, 1) != 0)
            return -EIO;
        virtio_pci_driver_ok(&g_inst[i].dev);
    }
    return 0;
}

void virtio_blk_init(uint8_t bus, uint8_t dev, uint8_t func) {
    if (g_ninst >= VBLK_MAX)
        return;
    struct vblk *v = &g_inst[g_ninst];

    if (virtio_pci_attach(&v->dev, bus, dev, func) != 0) {
        kputs("virtio-blk: attach failed\r\n");
        return;
    }
    uint64_t want = VIRTIO_F_VERSION_1 | VIRTIO_BLK_F_SIZE_MAX | VIRTIO_BLK_F_SEG_MAX |
                    VIRTIO_BLK_F_FLUSH | VIRTIO_BLK_F_DISCARD;
    uint64_t got  = virtio_pci_negotiate(&v->dev, want);
    v->has_flush  = (got & VIRTIO_BLK_F_FLUSH) != 0;
    v->has_discard = (got & VIRTIO_BLK_F_DISCARD) != 0;
    if (!(got & VIRTIO_F_VERSION_1)) {
        kputs("virtio-blk: modern negotiation failed\r\n");
        return;
    }
    if (virtio_pci_setup_queue(&v->dev, &v->vq, 0) != 0) {
        kputs("virtio-blk: queue setup failed\r\n");
        return;
    }
    v->reqbuf = pmm_alloc_page();
    if (!v->reqbuf) {
        kputs("virtio-blk: no request buffer\r\n");
        return;
    }
    for (int i = 0; i < VBLK_NREQ; i++) {      /* DDR-1208 D1 */
        v->req[i].bounce = pmm_alloc_pages(VBLK_BOUNCE_ORDER);
        if (!v->req[i].bounce) {
            /* The device is not registered, and the next probe reuses this
             * g_inst entry: give back what this probe took (#148 review). */
            kputs("virtio-blk: no bounce buffer\r\n");
            for (int j = 0; j < i; j++) {
                pmm_free_pages(v->req[j].bounce, VBLK_BOUNCE_ORDER);
                v->req[j].bounce = 0;
            }
            pmm_free_page(v->reqbuf);
            v->reqbuf = 0;
            return;
        }
    }
    uint64_t capacity = *(volatile uint64_t *)(uintptr_t)v->dev.devcfg;
    if (v->has_discard) {                  /* DDR-1219 §3.1: config offset 36 */
        v->max_discard = *(volatile uint32_t *)(uintptr_t)(v->dev.devcfg + 36);
        uint32_t al = *(volatile uint32_t *)(uintptr_t)(v->dev.devcfg + 44);
        v->discard_align = al ? al : 1;    /* DDR-1219 §3.7: 0 = no constraint */
        v->max_discard -= v->max_discard % v->discard_align;
        if (v->max_discard == 0)
            v->has_discard = 0;            /* no aligned piece fits: cannot discard */
    }

    /* DDR-714C1: prefer a per-device MSI-X vector (50+unit) — unshared, no
     * 8259; INTx fallback. DDR-714C3: distribute the vectors round-robin over
     * the APs (unit i -> roster 1+(i%(n-1))) so completions run off the BSP;
     * single-CPU boots keep the BSP. The AP LAPICs are sw-enabled long before
     * the first disk I/O (the FS phase runs under the scheduler). */
    unsigned unit = g_ninst;
    uint8_t vec = (uint8_t)(VBLK_MSIX_BASE + unit);
    v->compl_lock = (spinlock_t)SPINLOCK_INIT;
    v->compl_ap = 0;
    v->slot_free = 0;
    v->slot_head = 0;
    v->slot_tail = 0;
    for (int i = 0; i < VBLK_NREQ; i++) {      /* DDR-BLK-1: request slots */
        v->req[i].used = 0;
        v->req[i].done = 0;
        v->req[i].orphan = 0;
        v->req[i].waiter = 0;
    }
    for (int i = 0; i < 256; i++)
        v->head2slot[i] = -1;
    unsigned ncpu = lapic_cpu_count();
    /* DDR-976 sec.4: the index starts at 1, so with ncpu>1 this is ALWAYS an AP
     * and never the BSP. Keep the index (not just the APIC id) so a completion
     * timeout can read that CPU's percpu tick counter. */
    uint32_t dest_idx = (ncpu > 1) ? (1 + (unit % (ncpu - 1))) : 0;
    uint32_t dest = (ncpu > 1) ? lapic_apic_id_at(dest_idx) : lapic_id();
    v->unit = unit;
    int msix = (virtio_pci_msix_setup(&v->dev, vec, dest, 1) == 0);
    /* Record the CPU that will ACTUALLY take this device's completions, which
     * is only the planned AP if MSI-X setup succeeded. On the legacy-IRQ
     * fallback the line is delivered to the BSP, so reporting `dest_idx` there
     * would have the timeout message name an innocent AP — and a misleading
     * dest_cpu= is exactly what cost DDR-974/976/977 three rounds. */
    v->dest_cpu_idx = msix ? dest_idx : 0;
    if (msix) {
        msix_register(vec, vblk_msix_fn[unit]);
    } else {
        irq_register(v->dev.irq, virtio_blk_irq);
        pic_unmask(v->dev.irq);
    }
    virtio_pci_driver_ok(&v->dev);

    v->bd.name = "virtio-blk";
    v->bd.capacity_sectors = capacity;
    v->bd.read = vblk_read;
    v->bd.write = vblk_write;
    v->bd.flush = vblk_flush;
    v->bd.discard = vblk_discard;
    v->bd.drv = v;
    blk_register(&v->bd);
    static const struct power_driver pw = { "virtio-blk", vblk_idle, vblk_stop, vblk_start };
    if (g_ninst++ == 0)
        power_register(&pw);

    kputs("virtio-blk: blk");
    kputdec(g_ninst - 1);
    kputs(" ready, ");
    kputdec(capacity);
    if (msix) {
        kputs(" sectors, msix vec=");
        kputdec(vec);
    } else {
        kputs(" sectors, IRQ ");
        kputdec(v->dev.irq);
    }
    kputs("\r\n");
}

/* DDR-1138: the [apfreeze] path's answer to "who holds compl_lock". Reads the
 * lock byte and the owner record WITHOUT taking the lock -- the machine has
 * already frozen and taking it is exactly what would hang the reporter. The
 * raw byte is printed beside the record so a disagreement between the two is
 * shown, not hidden. NOTHING IS JUDGED. One kline per unit: each line is a
 * single write and cannot be spliced (DDR-1055). */
void virtio_blk_dump_owners(void) {
    for (unsigned i = 0; i < g_ninst; i++) {
        struct vblk *v = &g_inst[i];
        uint32_t site = v->own_site;
        kline k;
        kline_init(&k);
        kline_s(&k, "[vblkown] unit=");   kline_d(&k, (uint64_t)v->unit);
        kline_s(&k, " locked=");          kline_d(&k, (uint64_t)v->compl_lock.v);
        if (site == VOWN_NONE) {
            kline_s(&k, " own_cpu=none");
        } else {
            kline_s(&k, " own_cpu=");     kline_d(&k, (uint64_t)v->own_cpu);
            kline_s(&k, " own_tid=");     kline_d(&k, (uint64_t)v->own_tid);
            kline_s(&k, " since=");       kline_d(&k, v->own_tick);
        }
        kline_s(&k, " site=");            kline_d(&k, (uint64_t)site);
        kline_s(&k, " now=");             kline_d(&k, g_ticks);
        kline_s(&k, "\r\n");
        kline_emit(&k);
    }
}

/* DDR-1160, DDR-1208 arm Q: drive a timeout and its late completion on a
 * scratch struct (no device). The timed-out slot must stay held until the old
 * head completes; that completion frees it and wakes nobody. */
static void vblk_late_arm_q(void) {
    static struct vblk t;                        /* BSS: zeroed */
    for (int i = 0; i < 256; i++) t.head2slot[i] = -1;
    t.late = 0;
    t.req[0].used = 1; t.req[0].done = 0; t.req[0].waiter = 0; t.req[0].head = 7;
    t.head2slot[7] = 0;
    data_timeout_release(&t, 0);                 /* old request times out */
    int held = t.req[0].used;                    /* D2: not reusable yet */
    reap_head(&t, 7);                            /* late completion of old head */
    int stale = t.req[0].done;
    uint32_t late = t.late;
    int freed = !t.req[0].used;
    t.req[0].used = 1; t.req[0].done = 0; t.req[0].waiter = 0; t.req[0].head = 9;
    t.head2slot[9] = 0;                          /* the next owner, new head */
    reap_head(&t, 9);                            /* its real completion */
    int real = t.req[0].done;
    kline k;
    kline_init(&k);
    if (held != 1 || stale != 0 || late != 1 || freed != 1 || real != 1 || t.late != 1)
        kline_s(&k, "VBLKLATE FAIL: ");
    else
        kline_s(&k, "PRADYOS_VBLKLATE_OK ");
    kline_s(&k, "held=");        kline_d(&k, (uint64_t)held);
    kline_s(&k, " done_stale="); kline_d(&k, (uint64_t)stale);
    kline_s(&k, " late=");       kline_d(&k, (uint64_t)late);
    kline_s(&k, " freed=");      kline_d(&k, (uint64_t)freed);
    kline_s(&k, " done_real=");  kline_d(&k, (uint64_t)real);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}

/* DDR-1208 arm B: a real read on unit 0 must pass through a slot's bounce.
 * Free slots' bounces are filled with 0xA5 first (safe: a slot's next request
 * overwrites its bounce before using it); then sector 0, the boot sector, is
 * read into a fresh page, and some bounce must now hold the same 512 bytes. */
static void vblk_late_arm_b(void) {
    int via = 0, sig = 0;
    uint64_t pg = g_ninst ? pmm_alloc_page() : 0;
    if (pg) {
        struct vblk *v = &g_inst[0];
        uint8_t *p = (uint8_t *)(uintptr_t)pg;
        memset(p, 0, SECTOR);
        uint64_t fl = spin_lock_irqsave(&v->compl_lock);
        for (int s = 0; s < VBLK_NREQ; s++)
            if (!v->req[s].used)
                memset((void *)(uintptr_t)v->req[s].bounce, 0xA5, SECTOR);
        spin_unlock_irqrestore(&v->compl_lock, fl);
        if (vblk_read(&v->bd, 0, p, 1) == 0)
            sig = p[510] == 0x55 && p[511] == 0xAA;
        for (int s = 0; s < VBLK_NREQ && sig; s++)
            if (memcmp((const void *)(uintptr_t)v->req[s].bounce, p, SECTOR) == 0)
                via = 1;
        pmm_free_page(pg);
    }
    kline k;
    kline_init(&k);
    kline_s(&k, (via && sig) ? "PRADYOS_VBLKBOUNCE via=" : "VBLKBOUNCE FAIL: via=");
    kline_d(&k, (uint64_t)via);
    kline_s(&k, " sig=");
    kline_d(&k, (uint64_t)sig);
    kline_s(&k, "\r\n");
    kline_emit(&k);
}

void virtio_blk_late_selftest(void) {
    vblk_late_arm_q();
    vblk_late_arm_b();
}
