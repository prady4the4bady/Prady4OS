/* kernel/san/race_test.c — DDR-1262 part 3: races made on purpose, and four that are none. Compiled with
 * the checks. A victim on the first processor and a partner on the second. */
#include "race.h"
#include "console.h"
#include "percpu.h"
#include "sched.h"
#include "spinlock.h"

#if SAN_RACE
extern volatile uint64_t g_ticks;

static struct cell { uint32_t before[8], a, b, after[6]; } g_cell, g_other = { .a = 7, .b = 7 };
static struct race_seen g_seen;
static spinlock_t g_lk;
static uint32_t g_step, g_done, g_ack, g_held, g_clock;

#define LOAD(x)     __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define STORE(x, v) __atomic_store_n(&(x), v, __ATOMIC_RELEASE)
#define ONE __attribute__((noinline)) static

ONE uint32_t plain_read(void)       { return g_cell.a; }
ONE void     plain_write(uint32_t v){ g_cell.a = v; }
ONE void     next_write(uint32_t v) { g_cell.b = v; }
ONE void     copy_over(void)        { g_cell = g_other; }
ONE void     volatile_write(uint32_t v) { *(volatile uint32_t *)&g_cell.a = v; }
ONE void     clock_write(uint32_t v){ g_cell.a = v; }

static int in(uint64_t ip, uint64_t fn) { return ip >= fn && ip < fn + 128; }
#define FN(f) ((uint64_t)(uintptr_t)&(f))

static int soon(const uint32_t *what, uint32_t v) {     /* five seconds at most */
    for (uint64_t end = g_ticks + 500; __atomic_load_n(what, __ATOMIC_ACQUIRE) != v; yield())
        if (g_ticks > end)
            return 0;
    return 1;
}

static void partner(void *arg) {
    (void)arg;
    sched_setsched_self(SCHED_FIFO, 1, 0, 0);             /* a busy processor must not make the victim wait in vain */
    for (uint32_t s = 1; s <= 10; s++) {
        while (LOAD(g_step) != s)
            yield();
        if (s != 8)
            soon(&g_seen.waited, 1);
        switch (s) {
        case 1: case 2: plain_write(2);  break;
        case 3: STORE(g_cell.a, 2);      break;
        case 4: copy_over();             break;
        case 5: volatile_write(2);       break;
        case 6: STORE(g_clock, 1);       break;           /* the interrupt does it */
        case 7:
            if (!spin_trylock(&g_lk)) {
                STORE(g_held, 1);
                STORE(g_done, 1);
                spin_lock(&g_lk);
            }
            plain_write(2);
            spin_unlock(&g_lk);
            break;
        case 8: STORE(g_cell.a, 2);      break;
        case 9: plain_write(1);          break;
        default: next_write(2);          break;
        }
        if (s != 6)
            STORE(g_done, 1);
        STORE(g_ack, s);
    }
    sched_exit(0);
}

void race_tick(void) {
    if (LOAD(g_clock)) {
        STORE(g_clock, 0);
        clock_write(2);
        STORE(g_done, 1);
    }
}

static void start(uint32_t s) {
    STORE(g_cell.a, 1);
    STORE(g_cell.b, 1);
    STORE(g_seen.waited, 0);
    STORE(g_seen.reports, 0);
    g_seen.ip = g_seen.with = 0;
    STORE(g_done, 0);
    race_force(&g_cell.a, 8, &g_done, &g_seen);
    STORE(g_step, s);
}

static void say(uint32_t s, const char *what, int right) {
    race_unforce();
    int ack = soon(&g_ack, s);
    kline k;
    kline_init(&k);
    kline_s(&k, "[san] R");      kline_d(&k, s);
    kline_s(&k, what);
    kline_s(&k, " ok=");         kline_d(&k, (uint64_t)(right && ack));
    if (!right || !ack) {
        kline_s(&k, " waited=");  kline_d(&k, g_seen.waited);
        kline_s(&k, " reports="); kline_d(&k, g_seen.reports);
        kline_s(&k, " ip=");      kline_x(&k, g_seen.ip);
        kline_s(&k, " with=");    kline_x(&k, g_seen.with);
    }
    kline_s(&k, " .\r\n");
    kline_emit(&k);
}

/* One report, by `a`; the other place is in `b`, or 0. */
static int one(uint64_t a, uint64_t b) {
    return g_seen.waited && g_seen.reports == 1 && in(g_seen.ip, a) && (b ? in(g_seen.with, b) : !g_seen.with);
}
static int none(void) { return g_seen.waited && !g_seen.reports; }

static void victim(void *arg) {
    (void)arg;
    sched_setsched_self(SCHED_FIFO, 1, 0, 0);
    uint32_t v = 0;
    start(1);  v += plain_read();   say(1, " read and write", one(FN(plain_read), FN(plain_write)));
    start(2);  next_write(9); plain_write(3);
    say(2, " two writes", one(FN(plain_write), FN(plain_write)));
    start(3);  v += plain_read();   say(3, " read and atomic", one(FN(plain_read), 0));
    start(4);  v += plain_read();   say(4, " read and copy", one(FN(plain_read), FN(copy_over)));
    start(5);  v += plain_read();   say(5, " read and volatile", one(FN(plain_read), FN(volatile_write)));
    start(6);  v += plain_read();   say(6, " read and interrupt", one(FN(plain_read), FN(clock_write)));

    start(7);
    uint64_t fl = spin_lock_irqsave(&g_lk);                /* SR10 */
    v += plain_read();
    spin_unlock_irqrestore(&g_lk, fl);
    say(7, " under one lock", none() && LOAD(g_held));

    start(8);
    int saw = soon(&g_cell.a, 2);
    say(8, " both atomic", saw && !g_seen.waited && !g_seen.reports);
    start(9);  v += plain_read();   say(9, " the same value", none());
    start(10); v += plain_read();   say(10, " the bytes beside it", none() && LOAD(g_cell.b) == 2);
    STORE(g_other.before[0], v);
    sched_exit(0);
}

void race_start_test(void) {
    struct percpu *second = percpu_get(1);
    struct tcb *a, *b;
    if (!second || !second->present)
        return;                                            /* the gate has four */
    a = sched_create_blocked(partner, 0, "race-b");
    b = sched_create_blocked(victim, 0, "race-a");
    if (!a || !b) {
        kputs("[san] FAIL: no threads for the race test\r\n");
        return;
    }
    a->pin_cpu = 1;
    b->pin_cpu = 0;
    sched_grant(a, CAP_SCHED_RT);
    sched_grant(b, CAP_SCHED_RT);
    sched_unblock(a);
    sched_unblock(b);
}
#endif
