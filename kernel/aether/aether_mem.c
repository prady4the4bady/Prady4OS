/* kernel/aether/aether_mem.c — AETHER per-process memory cap + syscall rate limit.
 *
 * Both enforce a hard bound on an agent and, when crossed, signal the *caller* to
 * cleanly kill the offending process (zombie + status, reaped by its parent) —
 * never a kernel panic. A kernel-thread/init/PRISM process (is_agent==0) is
 * exempt so existing gates are unaffected (ADR-026 D5/D7).
 *
 * The kill DECISION (log + audit + return <0) is separated from the kill ACTION
 * (sched_exit, done by the caller) so the policy is unit-testable in-kernel
 * without terminating the running thread (see aether_sectest).
 */
#include "aether.h"
#include "sched.h"
#include "mm.h"           /* DDR-1181 */
#include "console.h"
#include "irq.h"      /* g_ticks */
#include "pmm.h"      /* DDR-1171: rollback log page */
#include "fd.h"
#include "vfs.h"
#include "string.h"
#include "errno.h"
#include "kheap.h"
#include "spinlock.h"

static void log_pid(const char *tag, uint32_t pid) {
    kputs(tag);
    kputdec(pid);
    kputs("\r\n");
}

/* DDR-1258: the account of an agent and everything it forked. The lock is a leaf:
 * records and kills come after it is released. */
#define FAMILY_MAX 16u                          /* live processes */
struct agent_family {
    spinlock_t        lk;
    uint32_t          live;                     /* each one holds the family */
    struct agent_acct a;
    uint64_t          mem, cap;                 /* bytes: the sum of their mm->mem_used */
};

static struct agent_acct *acct_lock(struct tcb *t, uint64_t *fl) {
    if (!t->fam)
        return &t->acct;                        /* one thread, nobody else */
    *fl = spin_lock_irqsave(&t->fam->lk);
    return &t->fam->a;
}
static void acct_unlock(struct tcb *t, uint64_t fl) {
    if (t->fam)
        spin_unlock_irqrestore(&t->fam->lk, fl);
}

/* A limit has run out: one record, and the rest of the family ends too. The
 * caller ends t. */
static int run_out(struct tcb *t, const char *tag, uint32_t result, uint64_t what) {
    aether_drop_pid(t->pid);
    aether_audit(t->pid, 0, what, result);
    log_pid(tag, t->pid);
    if (t->fam)                                 /* FM3: 0 && */
        sched_kill_family(t->fam_id);
    return -1;
}

static uint64_t cap_of(const struct tcb *t) {
    return t->fam ? t->fam->cap : t->mm->mem_limit ? t->mm->mem_limit : AETHER_MEM_DEFAULT;
}

/* Returns 0 (allowed, charged) or -1 (over cap: logged + audited; caller kills). */
int aether_mem_charge(struct tcb *t, uint64_t bytes) {
    if (!sched_agent_limits(t))
        return 0;                               /* non-agents are uncapped */
    int ok, first = 1;
    if (t->fam) {
        uint64_t fl;
        struct agent_acct *a = acct_lock(t, &fl);
        ok = !a->tripped && t->fam->mem + bytes <= t->fam->cap;
        first = !a->tripped;
        if (ok) t->fam->mem += bytes;
        else    a->tripped = 1;
        acct_unlock(t, fl);
    } else {
        ok = t->mm->mem_used + bytes <= cap_of(t);
    }
    if (!ok)
        return first ? run_out(t, "AGENT_OOM_KILLED PID=", AR_OOM_KILL, 0) : -1;
    t->mm->mem_used += bytes;
    return 0;
}

void aether_mem_uncharge(struct tcb *t, uint64_t bytes) {
    if (!sched_agent_limits(t))
        return;
    if (bytes > t->mm->mem_used)
        bytes = t->mm->mem_used;
    t->mm->mem_used -= bytes;
    if (t->fam) {
        uint64_t fl = spin_lock_irqsave(&t->fam->lk);
        t->fam->mem -= bytes;
        spin_unlock_irqrestore(&t->fam->lk, fl);
    }
}

int aether_family_add(struct tcb *p, uint64_t bytes) {
    if (!sched_agent_limits(p))
        return 0;
    struct agent_family *f = p->fam;
    if (!f) {
        if (!(f = (struct agent_family *)kmalloc(sizeof *f)))
            return -ENOMEM;
        memset(f, 0, sizeof *f);
        f->live = 1;
        f->a   = p->acct;
        f->mem = p->mm->mem_used;
        f->cap = cap_of(p);
        memset(&p->acct, 0, sizeof p->acct);
        p->fam_id = p->tgid;
        p->fam = f;
    }
    int r = 0;
    uint64_t fl = spin_lock_irqsave(&f->lk);
    if (f->live >= FAMILY_MAX)                                  /* FM5: 0 && */
        r = -EAGAIN;
    else if (f->mem + bytes > f->cap)                           /* FM4: 0 && */
        r = -ENOMEM;
    else {
        f->live++;
        f->mem += bytes;
    }
    spin_unlock_irqrestore(&f->lk, fl);
    return r;
}

static int family_less(struct agent_family *f, uint64_t bytes) {
    uint64_t fl = spin_lock_irqsave(&f->lk);
    f->mem -= bytes;
    int last = --f->live == 0;
    spin_unlock_irqrestore(&f->lk, fl);
    return last;
}

void aether_family_undo(struct tcb *p, uint64_t bytes) {
    if (p->fam)
        family_less(p->fam, bytes);            /* p itself is still in it */
}

void aether_family_leave(struct tcb *t) {
    struct agent_family *f = t->fam;
    if (!f)
        return;
    t->fam = 0;                                 /* its account is empty: no limit runs out now */
    if (family_less(f, t->mm->mem_used))
        kfree(f);
}

/* SYS_SET_MEM_LIMIT: a process may only *lower* its own cap (no self-escalation).
 * Raising, or a zero limit, is rejected (-EPERM at the syscall boundary). */
long aether_set_mem_limit(uint32_t pid, uint64_t bytes) {
    (void)pid;
    struct tcb *t = current_thread;
    /* DDR-1181: the cap lives in the mm, and a kernel thread has none (the
     * boot thread runs aether_sectest's escalation arm). Reading t->mm->
     * there dereferenced NULL through the low identity map and returned
     * whatever was at that offset, so the escalation was ACCEPTED
     * (smoke-aether-sec lost AETHER_SEC_CAP_DENIED, run 39502463241). With
     * no address space there is no cap to change. */
    if (!t || !t->mm)                    /* DDR-1262: before the scheduler starts there is no thread */
        return -1;
    /* DDR-1181 §4.4 R3: the cap is shared by every thread of the mm; check
     * and store as one step, or two lowering siblings can raise it. */
    mm_lock(t);
    uint64_t cur = cap_of(t);
    if (bytes == 0 || bytes > cur) {
        mm_unlock(t);
        return -1;
    }
    if (t->fam) {
        /* A sibling may have lowered it since: never raise it. */
        uint64_t fl = spin_lock_irqsave(&t->fam->lk);
        if (bytes < t->fam->cap)
            t->fam->cap = bytes;
        spin_unlock_irqrestore(&t->fam->lk, fl);
    } else {
        t->mm->mem_limit = bytes;
    }
    mm_unlock(t);
    return 0;
}

/* Sliding 1 s window, AETHER_RATE_MAX syscalls. Returns 0 (proceed) or -1 (budget
 * blown: logged + audited; caller kills). */
int aether_rate_check(struct tcb *t) {
    if (!sched_agent_limits(t))                                 /* FM1: is_agent */
        return 0;
    uint64_t fl = 0;
    struct agent_acct *a = acct_lock(t, &fl);
    if (g_ticks - a->win_start >= AETHER_RATE_WINDOW) {
        a->win_start = g_ticks;
        a->win_n = 0;
    }
    int first = !a->tripped, over = ++a->win_n > AETHER_RATE_MAX;
    if (over)
        a->tripped = 1;
    acct_unlock(t, fl);
    if (first && over)
        return run_out(t, "AGENT_RATE_LIMITED PID=", AR_RATE_KILL, 0);
    return first ? 0 : -1;
}

/* --- DDR-1170: per-task budgets ------------------------------------------- *
 * A budget runs OUT, unlike the rate window above. Exhaustion kills the task:
 * a budget that only refused would leave the agent free to ignore the error
 * and retry, i.e. a rate limiter again (DDR-1170 §4). The kill is audited
 * exactly once, with the axis and the amount charged in action_id. */
void aether_budget_arm(struct tcb *t, const struct task_budget *b) {
    memset(&t->acct, 0, sizeof t->acct);        /* before its first run: no family */
    t->acct.max_ticks   = b->max_ticks;
    t->acct.max_bytes   = b->max_bytes;
    t->acct.max_actions = b->max_actions;
    t->acct.start       = g_ticks;
}

static int budget_out(struct tcb *t, unsigned kind, uint64_t used) {
    return run_out(t, "AGENT_BUDGET_KILLED PID=", AR_BUDGET_KILL,
                   ((uint64_t)kind << 56) | (used & 0x00FFFFFFFFFFFFFFull));
}

int aether_budget_charge(struct tcb *t, unsigned kind, uint64_t amount) {
    uint64_t fl = 0, used = 0, max = 0;
    struct agent_acct *a = acct_lock(t, &fl);
    int first = !a->tripped;
    if (first && kind == TASK_BUDGET_BYTES && a->max_bytes) {
        used = a->bytes += amount;
        max  = a->max_bytes;
    } else if (first && kind == TASK_BUDGET_ACTIONS && a->max_actions) {
        used = a->actions += (uint32_t)amount;
        max  = a->max_actions;
    }
    if (used > max)
        a->tripped = 1;
    acct_unlock(t, fl);
    if (used > max)
        return budget_out(t, kind, used);
    return first ? 0 : -1;
}

int aether_budget_time(struct tcb *t) {
    uint64_t fl = 0, used = 0;
    struct agent_acct *a = acct_lock(t, &fl);
    int first = !a->tripped;
    if (first && a->max_ticks && g_ticks - a->start > a->max_ticks) {
        used = g_ticks - a->start;
        a->tripped = 1;
    }
    acct_unlock(t, fl);
    if (used)
        return budget_out(t, TASK_BUDGET_TIME, used);
    return first ? 0 : -1;
}

/* --- DDR-1171: rollback on rejection --------------------------------------- *
 * One PMM page of RB_MAX entries. Low physical memory is identity-mapped, so
 * the page is addressed directly (sys_io.c's staging buffer does the same).
 * Only CREATES are logged: every other effect a rollback task could have on a
 * file is refused at its syscall, so creates are the whole of what can need
 * undoing (DDR-1171 §2). */
struct rb_entry { char path[RB_PATH]; uint64_t _r; };
_Static_assert(sizeof(struct rb_entry) * RB_MAX <= 4096, "rollback log fits one page");

void *aether_rb_page(void) {
    uint64_t pg = pmm_alloc_page();
    if (!pg)
        return 0;
    memset((void *)(uintptr_t)pg, 0, 4096);
    return (void *)(uintptr_t)pg;
}

void aether_rb_free(struct tcb *t) {
    pmm_free_page((uint64_t)(uintptr_t)t->rb_log);
    t->rb_log = 0;
    t->rb_n = 0;
}

static unsigned rb_len(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }

int aether_rb_room(struct tcb *t, const char *path) {
    if (rb_len(path) >= RB_PATH)
        return -ENAMETOOLONG;
    if (t->rb_n >= RB_MAX)
        return -ENOSPC;              /* an untracked create is worse than a refused one */
    return 0;
}

void aether_rb_created(struct tcb *t, const char *path) {
    struct rb_entry *e = (struct rb_entry *)t->rb_log + t->rb_n;
    unsigned n = rb_len(path);
    memcpy(e->path, path, n + 1);    /* aether_rb_room bounded n < RB_PATH */
    t->rb_n++;
}

int aether_rb_is_created(struct tcb *t, const char *path) {
    const struct rb_entry *e = (const struct rb_entry *)t->rb_log;
    for (uint32_t i = 0; i < t->rb_n; i++)
        if (strcmp(e[i].path, path) == 0)
            return 1;
    return 0;
}

void aether_rb_replay(struct tcb *t) {
    /* Close the task's files first so no open handle outlives its unlink. */
    for (int i = 0; i < FD_MAX; i++)
        if (fd_get(t, i))
            fd_free(t, i);
    const struct rb_entry *e = (const struct rb_entry *)t->rb_log;
    uint64_t undone = 0, failed = 0;
    for (uint32_t i = t->rb_n; i-- > 0; ) {      /* reverse order */
        if (vfs_unlink(t->fs_cap, t->root_mnt, e[i].path) == 0)
            undone++;
        else
            failed++;
    }
    t->rb_n = 0;
    t->rb_pending = 0;
    aether_audit(t->pid, 0, (undone << 32) | (failed & 0xFFFFFFFFull), AR_ROLLBACK);
    kputs("AGENT_ROLLED_BACK PID="); kputdec(t->pid);
    kputs(" undone="); kputdec(undone); kputs(" failed="); kputdec(failed); kputs("\r\n");
}
