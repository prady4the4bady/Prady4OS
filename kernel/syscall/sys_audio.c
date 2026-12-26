/* kernel/syscall/sys_audio.c -- DDR-1241 §5.3 to §5.6 (C4.4 P2): the mixer and
 * SYS_AUDIO. Programs write into buffers of their own; the 100 Hz tick mixes
 * them into the ring that drivers/audio/hda.c plays.
 *
 * Periods are counted from the first one ever played. The ring holds number p
 * at p % HDA_PERIODS. Every period that is not one of hw .. wr-1 is silent, so
 * a tick that comes late lets the card play silence, never old sound. */
#include <stdint.h>
#include <string.h>
#include "syscall.h"
#include "errno.h"
#include "sched.h"
#include "signal.h"
#include "spinlock.h"
#include "uaccess.h"
#include "pmm.h"
#include "mac.h"
#include "rgroup.h"
#include "irq.h"
#include "audio.h"
#include "../drivers/audio/hda.h"
#include "../drivers/fwcfg/fwcfg.h"

#define PER       HDA_PERIOD_FRAMES
#define RING      HDA_PERIODS
#define AHEAD     8u            /* periods ready after the one that plays: 80 ms */
#define AGAIN     5u            /* where mixing starts when the card has caught up */
#define IDLE      10u           /* periods of silence before the card stops */
#define LOST      28u           /* ticks after which the position means nothing */
#define HOLD      15u           /* ticks: the probe's op 90 */
#define STUCK     200u          /* ticks: a wait without progress */

#define STREAMS   16u
#define PER_PROC  4u
#define BUF_ORDER 3u            /* 32 KiB */
#define BUF_PAGES 8u
#define FRAMES    8192u         /* in it; a power of two */
#define VOL_ONE   256

_Static_assert(FRAMES * 4u == (BUF_PAGES * 4096u), "the buffer is all frames");
_Static_assert(AHEAD + 2u < RING && LOST < RING && AGAIN <= AHEAD, "the ring holds what is ready");

enum { W_NONE, W_ROOM, W_PLAYED };

struct stream {
    int16_t      *buf;
    uint32_t      rd, wr;       /* frames ever mixed, ever written */
    uint64_t      last;         /* the period after its last sound */
    uint32_t      gen;
    uint32_t      owner;        /* tgid */
    int32_t       vol[2];
    uint8_t       used, busy;   /* busy: a thread is in WRITE or DRAIN */
    uint8_t       want;         /* what `waiter` sleeps for */
    volatile int  wake;
    struct tcb   *waiter;
    struct rgroup *grp;
};

/* All of it under g_lk, which the tick takes too. */
static spinlock_t g_lk = SPINLOCK_INIT;
static struct {
    uint32_t active;            /* the tick has work; read without the lock */
    uint32_t hold;
    uint8_t  run;
    int32_t  master;
    uint64_t hw, wr;            /* the period that plays, the next one to mix */
    uint64_t sound;             /* the period after the last one with sound */
    uint64_t tick;              /* g_ticks at the last look */
    uint64_t behind;            /* how often the card caught up */
    struct stream s[STREAMS];
} A = { .master = VOL_ONE };

static int16_t *period(uint64_t p) {
    return hda_ring() + (p % RING) * PER * 2u;
}

static void wake(struct stream *s) {
    if (!s->waiter)
        return;
    struct tcb *t = s->waiter;
    s->waiter = 0;
    s->wake = 1;
    sched_unblock(t);
}

/* Period p from every stream. Is there sound in it? */
static int mix(uint64_t p) {
    static int32_t sum[PER * 2u];
    int any = 0;
    memset(sum, 0, sizeof sum);
    for (unsigned k = 0; k < STREAMS; k++) {
        struct stream *s = &A.s[k];
        if (!s->used || s->rd == s->wr)
            continue;
        uint32_t n = s->wr - s->rd;
        if (n > PER)
            n = PER;
        for (uint32_t i = 0; i < n; i++) {
            const int16_t *f = s->buf + ((s->rd + i) % FRAMES) * 2u;
            sum[2 * i]     += f[0] * s->vol[0];             /* at most 16 * 2^23 */
            sum[2 * i + 1] += f[1] * s->vol[1];
        }
        s->rd += n;
        s->last = p + 1;
        any = 1;
    }
    if (!any)
        return 0;                                           /* it is silent already */
    int16_t *out = period(p);
    for (unsigned i = 0; i < PER * 2u; i++) {
        int64_t v = ((int64_t)sum[i] * A.master) >> 16;
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    return 1;
}

/* A stream has something that is not mixed yet. */
static int data(void) {
    for (unsigned k = 0; k < STREAMS; k++)
        if (A.s[k].used && A.s[k].rd != A.s[k].wr)
            return 1;
    return 0;
}

/* The card's position is at period `at` of the ring: move hw there, clearing
 * what was played. */
static void advance(unsigned at, uint64_t now) {
    unsigned d = (at + RING - (unsigned)(A.hw % RING)) % RING;
    if (now - A.tick > LOST) {
        memset(hda_ring(), 0, RING * HDA_PERIOD_BYTES);
        A.hw += d + RING;
    } else {
        for (; d; d--, A.hw++)
            memset(period(A.hw), 0, HDA_PERIOD_BYTES);
    }
    if (A.wr < A.hw + 2) {
        if (A.sound >= A.wr)
            A.behind++;
        A.wr = A.hw + AGAIN;
    }
}

/* From the 100 Hz tick on the boot CPU, interrupts off. */
void audio_tick(void) {
    if (!__atomic_load_n(&A.active, __ATOMIC_RELAXED))
        return;
    uint64_t fl = spin_lock_irqsave(&g_lk);
    uint64_t now = g_ticks;
    if (A.hold) {
        A.hold--;
        spin_unlock_irqrestore(&g_lk, fl);
        return;
    }
    if (!A.run) {                       /* all of the ring is silent */
        hda_run(1);
        A.run = 1;
        unsigned at = hda_period();
        A.hw = (A.wr / RING + 1) * RING + at;
        A.wr = A.hw + AGAIN;
    } else {
        advance(hda_period(), now);
    }
    A.tick = now;
    for (; A.wr <= A.hw + AHEAD; A.wr++)
        if (mix(A.wr))
            A.sound = A.wr + 1;
    for (unsigned k = 0; k < STREAMS; k++) {
        struct stream *s = &A.s[k];
        if ((s->want == W_ROOM && s->wr - s->rd <= FRAMES / 2) ||
            (s->want == W_PLAYED && s->rd == s->wr && A.hw >= s->last))
            wake(s);
    }
    if (!data() && A.hw >= A.sound + IDLE) {
        hda_run(0);
        memset(hda_ring(), 0, RING * HDA_PERIOD_BYTES);
        A.run = 0;
        __atomic_store_n(&A.active, 0u, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&g_lk, fl);
}

/* DDR-1243 §9.1: the card is stopped and stays so until a program writes. */
int audio_quiet(void) {
    uint64_t fl = spin_lock_irqsave(&g_lk);
    int quiet = !A.active;
    spin_unlock_irqrestore(&g_lk, fl);
    return quiet;
}

/* A handle is the generation times 16 plus the slot. g_lk held. */
static struct stream *find(long h) {
    if (h < 0)
        return 0;
    struct stream *s = &A.s[h % STREAMS];
    return s->used && s->gen == (uint64_t)h / STREAMS &&
           s->owner == current_thread->tgid ? s : 0;
}

/* Take stream s away. The caller gives the memory back without the lock. */
static void drop(struct stream *s, uint64_t *buf, struct rgroup **grp) {
    *buf = (uint64_t)(uintptr_t)s->buf;
    *grp = s->grp;
    s->used = s->busy = 0;
    s->buf = 0;
    s->grp = 0;
    wake(s);
}

static void give(uint64_t buf, struct rgroup **grp) {
    pmm_free_pages(buf, BUF_ORDER);
    rg_mem_give(grp, BUF_PAGES);
}

/* DDR-1181: with the last thread of a process, from sched_exit. */
void audio_reap_pid(uint32_t pid) {
    for (unsigned k = 0; k < STREAMS; k++) {
        uint64_t buf = 0; struct rgroup *grp = 0;
        uint64_t fl = spin_lock_irqsave(&g_lk);
        int mine = A.s[k].used && A.s[k].owner == pid;
        if (mine)
            drop(&A.s[k], &buf, &grp);
        spin_unlock_irqrestore(&g_lk, fl);
        if (mine)
            give(buf, &grp);
    }
}

static long aud_open(long flags) {
    if (flags)
        return -EINVAL;
    if (!mac_may(MAC_WINDOW))                       /* DDR-1241 §5.6: as for a window */
        return -EPERM;
    struct rgroup *grp;
    if (rg_mem_take(&grp, BUF_PAGES) < 0)
        return -ENOMEM;
    uint64_t buf = pmm_alloc_pages(BUF_ORDER);
    if (!buf) {
        rg_mem_give(&grp, BUF_PAGES);
        return -ENOMEM;
    }
    struct stream *s = 0;
    unsigned mine = 0;
    long r;
    uint64_t fl = spin_lock_irqsave(&g_lk);
    for (unsigned k = STREAMS; k-- > 0;) {
        if (!A.s[k].used)
            s = &A.s[k];
        else if (A.s[k].owner == current_thread->tgid)
            mine++;
    }
    if (mine >= PER_PROC) {
        r = -EMFILE;
    } else if (!s) {
        r = -ENOSPC;
    } else {
        s->gen = s->gen % 0x7FFFFFFu + 1;           /* never 0 */
        s->buf = (int16_t *)(uintptr_t)buf;
        s->grp = grp;
        s->owner = current_thread->tgid;
        s->rd = s->wr = 0;
        s->last = 0;
        s->vol[0] = s->vol[1] = VOL_ONE;
        s->busy = 0;
        s->want = W_NONE;
        s->waiter = 0;
        s->used = 1;
        r = (long)s->gen * (long)STREAMS + (s - A.s);
    }
    spin_unlock_irqrestore(&g_lk, fl);
    if (r < 0)
        give(buf, &grp);
    return r;
}

/* Sleep until the tick finds what `want` says, a signal comes or `end` passes.
 * g_lk held, and given up meanwhile: the caller looks its stream up again. */
static long wait_for(struct stream *s, uint8_t want, uint64_t end) {
    struct tcb *t = current_thread;
    long r = 0;
    /* A signal wakes the sleep through fx_lock (DDR-1188 A2-1). */
    __atomic_store_n(&t->fx_lock, &g_lk, __ATOMIC_SEQ_CST);
    if (signal_interruptible(t) || signal_kill_pending(t) || signal_fatal_pending(t)) {
        r = -EINTR;
    } else if (g_ticks >= end) {
        r = -EIO;
    } else {
        s->wake = 0;
        s->want = want;
        s->waiter = t;
        sched_block_timeout(&g_lk, &s->wake, end - g_ticks);
        if (s->waiter == t)
            s->waiter = 0;
        if (!s->waiter)
            s->want = W_NONE;
    }
    __atomic_store_n(&t->fx_lock, (spinlock_t *)0, __ATOMIC_SEQ_CST);
    return r;
}

static long aud_write(long h, long uptr, long bytes) {
    int16_t some[512];                              /* 256 frames */
    long done = 0, r = 0;
    if (bytes < 0 || bytes % 4)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_lk);
    struct stream *s = find(h);
    if (!s || s->busy) {
        spin_unlock_irqrestore(&g_lk, fl);
        return s ? -EBUSY : -EBADF;
    }
    s->busy = 1;
    spin_unlock_irqrestore(&g_lk, fl);
    uint64_t end = g_ticks + STUCK;
    while (done < bytes && !r) {
        long n = bytes - done, off = 0;
        if (n > (long)sizeof some)
            n = (long)sizeof some;
        int bad = copyin(some, (const void __user *)(uintptr_t)(uptr + done), (size_t)n) < 0;
        fl = spin_lock_irqsave(&g_lk);
        while (off < n && !r) {
            if (find(h) != s) {                     /* closed meanwhile */
                r = -EBADF;
            } else if (bad) {
                r = -EFAULT;
            } else if (s->wr - s->rd == FRAMES) {
                r = wait_for(s, W_ROOM, end);
            } else {
                uint32_t at = s->wr % FRAMES, k = (uint32_t)(n - off) / 4u;
                if (k > FRAMES - (s->wr - s->rd)) k = FRAMES - (s->wr - s->rd);
                if (k > FRAMES - at)              k = FRAMES - at;
                memcpy(s->buf + at * 2u, some + off / 2, k * 4u);
                s->wr += k;
                off += (long)k * 4;
                end = g_ticks + STUCK;
                __atomic_store_n(&A.active, 1u, __ATOMIC_RELAXED);
            }
        }
        spin_unlock_irqrestore(&g_lk, fl);
        done += off;
    }
    fl = spin_lock_irqsave(&g_lk);
    if (find(h) == s)
        s->busy = 0;
    spin_unlock_irqrestore(&g_lk, fl);
    return done ? done : r;
}

static long aud_drain(long h) {
    long r = 0;
    uint64_t end = g_ticks + STUCK, fl = spin_lock_irqsave(&g_lk);
    struct stream *s = find(h);
    if (!s || s->busy) {
        spin_unlock_irqrestore(&g_lk, fl);
        return s ? -EBUSY : -EBADF;
    }
    s->busy = 1;
    while (!r && (s->rd != s->wr || (A.run && A.hw < s->last))) {
        r = wait_for(s, W_PLAYED, end);
        if (find(h) != s) {
            spin_unlock_irqrestore(&g_lk, fl);
            return -EBADF;
        }
    }
    s->busy = 0;
    spin_unlock_irqrestore(&g_lk, fl);
    return r;
}

static long aud_close(long h) {
    uint64_t buf = 0; struct rgroup *grp = 0;
    uint64_t fl = spin_lock_irqsave(&g_lk);
    struct stream *s = find(h);
    if (s)
        drop(s, &buf, &grp);
    spin_unlock_irqrestore(&g_lk, fl);
    if (!s)
        return -EBADF;
    give(buf, &grp);
    return 0;
}

static long aud_volume(long h, long l, long r) {
    if (l < 0 || l > VOL_ONE || r < 0 || r > VOL_ONE)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_lk);
    struct stream *s = find(h);
    if (s) {
        s->vol[0] = (int32_t)l;
        s->vol[1] = (int32_t)r;
    }
    spin_unlock_irqrestore(&g_lk, fl);
    return s ? 0 : -EBADF;
}

static long aud_master(long v) {
    if (!current_thread->is_sovereign)              /* it changes everyone's sound */
        return -EPERM;
    if (v < 0 || v > VOL_ONE)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_lk);
    long old = A.master;
    A.master = (int32_t)v;
    spin_unlock_irqrestore(&g_lk, fl);
    return old;
}

static long aud_info(long uptr) {
    struct audio_info i = { .rate = 48000, .channels = 2 };
    uint64_t fl = spin_lock_irqsave(&g_lk);
    for (unsigned k = 0; k < STREAMS; k++)
        i.free += !A.s[k].used;
    i.master = (uint32_t)A.master;
    i.behind = A.behind;
    spin_unlock_irqrestore(&g_lk, fl);
    return copyout((void __user *)(uintptr_t)uptr, &i, sizeof i) < 0 ? -EFAULT : 0;
}

static long sys_audio(long op, long a, long b, long c, long a5, long a6) {
    (void)a5; (void)a6;
    if (!hda_ring())
        return -ENODEV;
    switch (op) {
    case AUDIO_OPEN:   return aud_open(a);
    case AUDIO_WRITE:  return aud_write(a, b, c);
    case AUDIO_VOLUME: return aud_volume(a, b, c);
    case AUDIO_DRAIN:  return aud_drain(a);
    case AUDIO_CLOSE:  return aud_close(a);
    case AUDIO_MASTER: return aud_master(a);
    case AUDIO_INFO:   return aud_info(a);
    case 90:                                        /* the gate's: the tick stays away */
        if (probe_enabled("audio")) {
            uint64_t fl = spin_lock_irqsave(&g_lk);
            A.hold = HOLD;
            spin_unlock_irqrestore(&g_lk, fl);
            return 0;
        }
        return -EINVAL;
    default:
        return -EINVAL;
    }
}

void sys_audio_register(void) {
    syscall_register(SYS_AUDIO, sys_audio);
}
