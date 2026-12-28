/* kernel/aether/tune.c -- SYS_TUNE (DDR-1254 P5). */
#include <stdint.h>
#include "tune.h"
#include "aether.h"
#include "../syscall/syscall.h"
#include "../proc/sched.h"
#include "errno.h"
#include "spinlock.h"

#define TUNE_GET   0
#define TUNE_APPLY 1
#define TUNE_RESET 2

static const struct { uint32_t normal, low, high; } g_bounds[TUNE_COUNT] = {
    [TUNE_SLICE]     = {    2u,    1u,   10u },         /* 20 ms at the 100 Hz tick */
    [TUNE_WRITEBACK] = {  500u,  100u, 3000u },         /* DDR-1190 V6: 5 s         */
    [TUNE_RECLAIM]   = { 2048u, 1024u, 8192u },         /* DDR-1190 A2.10: 8 MiB    */
};
uint32_t g_tune[TUNE_COUNT] = { 2u, 500u, 2048u };
static spinlock_t g_tune_lk = SPINLOCK_INIT;            /* the order of the records */

int tune_ok(const struct tune_req *q) {
    return q->knob < TUNE_COUNT && q->value >= g_bounds[q->knob].low && q->value <= g_bounds[q->knob].high;
}

static void set(unsigned knob, uint32_t value) {
    uint64_t fl = spin_lock_irqsave(&g_tune_lk);
    uint32_t old = g_tune[knob];
    __atomic_store_n(&g_tune[knob], value, __ATOMIC_RELAXED);
    if (old != value)
        aether_audit(current_thread->pid, ACTION_TUNE,                          /* TU7: 0 && */
                     (uint64_t)knob << 56 | (uint64_t)old << 28 | value, AR_TUNE);
    spin_unlock_irqrestore(&g_tune_lk, fl);
}

static long sys_tune(long op, long a, long a3, long a4, long a5, long a6) {
    (void)a3; (void)a4; (void)a5; (void)a6;
    struct tcb *t = current_thread;
    if (op == TUNE_GET)
        return a >= 0 && a < (long)TUNE_COUNT ? (long)tune((unsigned)a) : -EINVAL;
    if (op == TUNE_APPLY && t->is_agent && !t->rb_log) {
        struct tune_req q;
        long r = aether_take(t->pid, (uint64_t)a, ACTION_TUNE, &q, sizeof q);
        if (r < 0)
            return r;
        if (!tune_ok(&q))
            return -EINVAL;
        set(q.knob, q.value);
        return 0;
    }
    if (op == TUNE_RESET && t->is_sovereign) {                                  /* TU5: 1 || */
        for (unsigned k = 0; k < TUNE_COUNT; k++)                               /* TU6: k = 1 */
            set(k, g_bounds[k].normal);
        return 0;
    }
    if (op != TUNE_APPLY && op != TUNE_RESET)
        return -EINVAL;
    aether_audit(t->pid, 0, SYS_TUNE, AR_CAP_DENIED);
    return -EPERM;
}

void tune_register(void) {
    syscall_register(SYS_TUNE, sys_tune);
}
