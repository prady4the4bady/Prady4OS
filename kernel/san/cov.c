/* kernel/san/cov.c — coverage and SYS_FUZZ in the test kernel built with SAN=fuzz (DDR-1264).
 *
 * Clang calls __sanitizer_cov_trace_pc at the start of every basic block of the files that are measured. This
 * file is not one of them. */
#define PRADYOS_KERNEL_FUZZ 1
#include "fuzz.h"
#include "console.h"
#include "cred.h"
#include "errno.h"
#include "kreloc.h"
#include "pmm.h"
#include "sched.h"
#include "string.h"
#include "syscall.h"
#include "uaccess.h"

#if SAN_FUZZ
_Static_assert(sizeof(struct fuzz_area) <= PAGE_SIZE << 9, "the area is 2 MiB");
#define MAPBITS 18u
static struct fuzz_area *g_area;
static uint64_t g_seen[FUZZ_SLOTS][(1u << MAPBITS) / 64];   /* pairs this program has shown already */

void __sanitizer_cov_trace_pc(void);
void __sanitizer_cov_trace_pc(void) {
    if (!g_area)
        return;
    struct tcb *t = current_thread;
    if (!t || !t->cov || t->cov_irq)
        return;
    uint32_t pc = (uint32_t)((uint64_t)(uintptr_t)__builtin_return_address(0) - kaslr_slide), was = t->cov_prev;
    t->cov_prev = pc;
    uint32_t h = (pc * 0x9E3779B1u ^ was * 0x85EBCA77u) >> (32 - MAPBITS);
    struct fuzz_slot *s = &g_area->s[t->cov - 1];
    uint64_t *w = &g_seen[t->cov - 1][h / 64], bit = 1ull << (h % 64);
    if (*w & bit)
        return;
    *w |= bit;
    if (s->nedges < FUZZ_EDGES)
        s->edge[s->nedges++] = (uint64_t)pc << 32 | was;
    else
        s->lost++;
}

uint32_t cov_irq_in(void) {
    struct tcb *t = g_area ? current_thread : 0;
    return t ? t->cov_irq++ : 0;
}
void cov_irq_out(uint32_t was) {
    struct tcb *t = g_area ? current_thread : 0;
    if (t)
        t->cov_irq = was;
}

static int area(void) {
    static spinlock_t lk;
    uint64_t fl = spin_lock_irqsave(&lk);
    if (!g_area) {
        uint64_t pa = pmm_alloc_pages(9);
        struct fuzz_area *a = (struct fuzz_area *)(uintptr_t)pa;
        if (a) {
            memset(a, 0, sizeof *a);
            a->slots = FUZZ_SLOTS;
            a->size = (uint32_t)sizeof *a;
            __atomic_thread_fence(__ATOMIC_RELEASE);
            memcpy(a->mark, FUZZ_MARK, sizeof a->mark);
            __atomic_store_n(&g_area, a, __ATOMIC_RELEASE);
        }
    }
    spin_unlock_irqrestore(&lk, fl);
    return g_area ? 0 : -ENOMEM;
}

static long get(struct fuzz_slot *s, long to) {
    for (int i = 0; __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != FS_READY; i++) {
        if (i == 3)
            return -EAGAIN;                   /* the executor sleeps a little and asks again */
        yield();
    }
    memset(&s->res, 0, sizeof s->res);
    __atomic_store_n(&s->state, FS_RUNNING, __ATOMIC_RELEASE);
    long n = copyout((void __user *)(uintptr_t)to, &s->prog, sizeof s->prog);
    return n == (long)sizeof s->prog ? (long)s->seq : -EFAULT;
}

static long on(uint32_t slot, long who) {
    struct fuzz_slot *s = &g_area->s[slot];
    struct tcb *t = current_thread;
    memset(g_seen[slot], 0, sizeof g_seen[slot]);
    s->nedges = s->lost = 0;
    t->is_agent = who == FW_AGENT;
    t->is_sovereign = who == FW_SOVEREIGN;
    t->cov_prev = 0;
    t->cov_irq = 0;
    t->cov = slot + 1;
    return 0;
}

static long sys_fuzz(long op, long slot, long p, long v, long a5, long a6) {
    (void)a5; (void)a6;
    if (slot < 0 || slot >= (long)FUZZ_SLOTS)
        return -EINVAL;
    if (!g_area && area() != 0)
        return -ENOMEM;
    struct fuzz_slot *s = &g_area->s[slot];
    switch (op) {
    case FUZZ_GET:
        return get(s, p);
    case FUZZ_ON:
        return on((uint32_t)slot, p);
    case FUZZ_OFF:
        current_thread->cov = 0;
        return 0;
    case FUZZ_RET:
        if (p < 0 || p >= (long)FUZZ_CALLS)
            return -EINVAL;
        s->res.ret[p] = v;
        __atomic_store_n(&s->res.at, (uint32_t)p + 1, __ATOMIC_RELEASE);
        return 0;
    case FUZZ_PUT: {
        struct fuzz_result r;
        if (copyin(&r, (const void __user *)(uintptr_t)p, sizeof r) != (long)sizeof r)
            return -EFAULT;
        s->res.status = r.status;
        s->res.stuck = r.stuck;
        s->res.slow = r.slow;
        s->res.pages[0] = r.pages[0];
        s->res.pages[1] = r.pages[1];
        __atomic_store_n(&s->state, FS_DONE, __ATOMIC_RELEASE);
        return 0;
    }
    default:
        return fuzz_mistake(op, slot, p);
    }
}

void fuzz_register(void) { syscall_register(SYS_FUZZ, sys_fuzz); }
#endif
