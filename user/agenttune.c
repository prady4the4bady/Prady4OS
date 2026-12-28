/* user/agenttune.c -- proposed tunings (DDR-1254 P5), for smoke-agent-tune. The
 * kernel starts it three times; its argument says which one it is:
 *
 *   o  the operator (sovereign): measures before and after (Q3, Q4), approves
 *      everything except a slice of 9, resets (Q5), reads the audit log (Q6)
 *   n  an agent without the right (Q7)
 *   b  the agent under test (Q1, Q2)
 *
 * NO WRITABLE GLOBALS (DDR-826). An agent has 60 calls a second.
 */
#include "uline.h"

#define SYS_EXIT            4
#define SYS_WRITE           6
#define SYS_OPEN            7
#define SYS_FORK            15
#define SYS_WAIT4           16
#define SYS_KILL            23
#define SYS_SUBMIT_ACTION   31
#define SYS_APPROVE_ACTION  33
#define SYS_REJECT_ACTION   34
#define SYS_READ_AUDIT      37
#define SYS_CLOCK_GETTIME   120
#define SYS_NANOSLEEP       121
#define SYS_FSYNC           126
#define SYS_PCACHE_PROBE    128
#define SYS_UI              162
#define SYS_TUNE            164

#define UI_ACTION     3
#define ACTION_TUNE   24
#define AE_PENDING    1
#define AR_TUNE       37
#define EAGAIN        11
#define PC_DIRTY      2
#define GET           0
#define APPLY         1
#define RESET         2
#define SLICE         0
#define WRITEBACK     1
#define RECLAIM       2

struct tune_req { unsigned knob, value; };
struct ui_action { unsigned long id; unsigned type, agent, status, _pad; struct tune_req q; char rest[504]; };
struct audit_entry { unsigned long ts; unsigned pid, action_type; unsigned long action_id; unsigned result, _pad; };
struct audit_cursor { unsigned long from, first; };

static inline long nsi(long n, long a1, long a2, long a3) {
    register long r10 __asm__("r10") = 0;
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

static void put(uline *u, const char *name, long v) { ul_s(u, name); ul_d(u, v); }

static void say(uline *u) {
    ul_s(u, " .\n");
    const char *l = ul_end(u);
    unsigned n = 0;
    while (l[n]) n++;
    nsi(SYS_WRITE, 1, (long)l, n);
}

static void nap(long ms) {
    const long t[2] = { ms / 1000, ms % 1000 * 1000000 };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

static unsigned long tsc(void) {
    unsigned lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (unsigned long)hi << 32 | lo;
}

static long now_ms(void) {
    long t[2];
    nsi(SYS_CLOCK_GETTIME, 1, (long)t, 0);
    return t[0] * 1000 + t[1] / 1000000;
}

/* ---- o ---- */

/* This process and a child only compute, on one processor. A gap in our own
 * time is the child's turn. The middle one of 21 gaps, in milliseconds. */
static long turn_ms(void) {
    unsigned long gap[21], t0 = tsc();
    long m0 = now_ms();
    nap(200);
    unsigned long per_ms = (tsc() - t0) / (unsigned long)(now_ms() - m0);
    long kid = nsi(SYS_FORK, 0, 0, 0);
    if (kid == 0)
        for (;;) __asm__ volatile("pause");
    unsigned n = 0;
    for (unsigned long was = tsc(); n < 21; ) {
        unsigned long t = tsc();
        if (t - was > 5 * per_ms)
            gap[n++] = t - was;
        was = tsc();
    }
    int st;
    nsi(SYS_KILL, kid, 9, 0);
    nsi(SYS_WAIT4, kid, (long)&st, 0);
    for (unsigned i = 1; i < 21; i++)
        for (unsigned k = i; k && gap[k - 1] > gap[k]; k--) {
            unsigned long x = gap[k];
            gap[k] = gap[k - 1];
            gap[k - 1] = x;
        }
    return (long)(gap[10] / per_ms);
}

/* Writes a new file and leaves it alone. 1 = its page is still not on the disk 3
 * seconds later, 0 = it is. The boot's own tests format this volume a few times
 * first, and take our file with them: then again, with the next name. */
static int kept(char *name) {
    for (;; name[9]++, nap(200)) {              /* "/sfs/tunea" */
        long fd = nsi(SYS_OPEN, (long)name, 0x42, 0600);
        if (nsi(SYS_WRITE, fd, (long)"0123456789", 10) != 10 || nsi(SYS_PCACHE_PROBE, PC_DIRTY, fd, 0) <= 0)
            continue;
        nap(3000);
        long n = nsi(SYS_PCACHE_PROBE, PC_DIRTY, fd, 0);
        if (n >= 0 && nsi(SYS_FSYNC, fd, 0, 0) == 0)
            return n > 0;
    }
}

static void decide(unsigned long *last) {
    struct ui_action a;
    a.id = *last + 1;
    while (nsi(SYS_UI, UI_ACTION, (long)&a, sizeof a) == 0) {
        *last = a.id;
        if (a.type == ACTION_TUNE && a.status == AE_PENDING)
            nsi(a.q.knob == SLICE && a.q.value == 9 ? SYS_REJECT_ACTION : SYS_APPROVE_ACTION, (long)a.id, 0, 0);
        a.id++;
    }
}

static void wait_for(int knob, long value, unsigned long *last) {
    while (nsi(SYS_TUNE, GET, knob, 0) != value) {
        decide(last);
        nap(100);
    }
}

static void operator_(void) {
    unsigned long last = 0;
    uline u;
    char name[] = "/sfs/tunea";
    int k1 = kept(name);          /* first: it waits for the volume */
    long a = turn_ms();
    wait_for(SLICE, 10, &last);
    long b = turn_ms();
    ul_init(&u);
    put(&u, "PRADYOS_TUNE_Q3 short=", a > 5 && a < 60);
    put(&u, " long=", b > 70 && b < 150);
    put(&u, " . ms=", a);
    put(&u, " ms=", b);
    say(&u);

    wait_for(WRITEBACK, 100, &last);
    ul_init(&u);
    put(&u, "PRADYOS_TUNE_Q4 kept=", k1);
    name[9]++;
    put(&u, " written=", kept(name) == 0);
    put(&u, " . file=", name[9] - 'a');
    say(&u);

    wait_for(RECLAIM, 4096, &last);
    long r = nsi(SYS_TUNE, RESET, 0, 0);
    ul_init(&u);
    put(&u, "PRADYOS_TUNE_Q5 reset=", r);
    put(&u, " same=", nsi(SYS_TUNE, GET, SLICE, 0) == 2 && nsi(SYS_TUNE, GET, WRITEBACK, 0) == 500 &&
                      nsi(SYS_TUNE, GET, RECLAIM, 0) == 2048);
    say(&u);

    static const unsigned long want[6] = {
        0ul << 56 | 2ul << 28 | 10,      1ul << 56 | 500ul << 28 | 100, 2ul << 56 | 2048ul << 28 | 4096,
        0ul << 56 | 10ul << 28 | 2,      1ul << 56 | 100ul << 28 | 500, 2ul << 56 | 4096ul << 28 | 2048,
    };
    struct audit_cursor cur = { 1, 0 };
    struct audit_entry e[16];
    long n, good = 0, all = 0;
    while ((n = nsi(SYS_READ_AUDIT, (long)e, 16, (long)&cur)) > 0) {
        for (long i = 0; i < n; i++)
            if (e[i].result == AR_TUNE) {
                good += all < 6 && e[i].action_id == want[all];
                all++;
            }
        cur.from = cur.first + (unsigned long)n;
    }
    ul_init(&u);
    put(&u, "PRADYOS_TUNE_Q6 log=", good == 6 && all == 6);
    put(&u, " . n=", all);
    say(&u);
}

/* ---- n, b ---- */
static long submit(unsigned knob, unsigned value) {
    const struct tune_req q = { knob, value };
    return nsi(SYS_SUBMIT_ACTION, ACTION_TUNE, (long)&q, sizeof q);
}

static long apply(long id) {
    long r;
    while ((r = nsi(SYS_TUNE, APPLY, id, 0)) == -EAGAIN)
        nap(200);
    return r;
}

static void agent(void) {
    static const struct tune_req edges[6] = {
        { SLICE, 1 }, { SLICE, 10 }, { WRITEBACK, 100 }, { WRITEBACK, 3000 }, { RECLAIM, 1024 }, { RECLAIM, 8192 },
    };
    uline u;
    int edge = 1;
    for (int i = 0; i < 6; i++)
        edge &= submit(edges[i].knob, edges[i].value) > 0;
    ul_init(&u);
    put(&u, "PRADYOS_TUNE_Q1 low=", submit(RECLAIM, 1023));
    put(&u, " high=", submit(SLICE, 11));
    put(&u, " knob=", submit(3, 5));
    put(&u, " edge=", edge);
    say(&u);

    long id = submit(SLICE, 10);
    long early = nsi(SYS_TUNE, APPLY, id, 0);
    long no = apply(submit(SLICE, 9));
    long set = apply(id);
    long again = nsi(SYS_TUNE, APPLY, id, 0);
    ul_init(&u);
    put(&u, "PRADYOS_TUNE_Q2 early=", early);
    put(&u, " no=", no);
    put(&u, " set=", set);
    put(&u, " again=", again);
    say(&u);
    ul_init(&u);
    put(&u, "PRADYOS_TUNE_Q5 agent=", nsi(SYS_TUNE, RESET, 0, 0));
    say(&u);
    apply(submit(WRITEBACK, 100));
    apply(submit(RECLAIM, 4096));
}

__asm__(".globl _start\n"
        "_start:\n"
        "  mov %rsp, %rdi\n"
        "  and $-16, %rsp\n"
        "  call agenttune\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used))
void agenttune(long *sp) {
    char part = ((const char *)sp[2])[0];
    if (part == 'o') {
        operator_();
    } else if (part == 'n') {
        uline u;
        ul_init(&u);
        put(&u, "PRADYOS_TUNE_Q7 submit=", submit(SLICE, 5));
        say(&u);
    } else {
        agent();
    }
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
