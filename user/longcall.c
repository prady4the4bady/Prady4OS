/* user/longcall.c -- DDR-1267: long system calls give up the processor.
 *
 * A watcher sleeps 10 ms again and again and keeps the longest time between two
 * of its wake-ups. While a system call holds the only processor it cannot wake, so
 * that time is at least as long as the call held on. Counting the wake-ups would
 * not do: after a long call the others get their turn first, and the watcher wakes
 * many times before this program runs again.
 *
 * Each arm is tried up to four times and its best try counts. A call that holds on
 * does so every time; a stall of the host does not come back in every try.
 */
#include "uline.h"

#define SYS_EXIT          4
#define SYS_WRITE         6
#define SYS_MMAP         12
#define SYS_MUNMAP       13
#define SYS_FORK         15
#define SYS_WAIT4        16
#define SYS_KILL         23
#define SYS_MEMINFO      74
#define SYS_MPROTECT     97
#define SYS_CLOCK_GETTIME 120
#define SYS_NANOSLEEP   121

#define SIGKILL 9
#define MB      (1l << 20)
#define BIG     (384 * MB)
#define HUGE    (384 * MB)
#define PRIV_ANON 0x22
#define HUGETLB   0x40000

/* No writable globals in a probe: what the processes share is a page at a fixed place. */
struct shared { volatile long wakes, gap, started, back; };
#define SH ((struct shared *)0x8E00000000ul)

static long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
static long nsi(long n, long a1, long a2, long a3) { return nsi6(n, a1, a2, a3, 0, 0, 0); }

static void put(uline *u) { nsi(SYS_WRITE, 1, (long)u->b, u->n); }
static void nap(long ms) {
    long ts[2] = { 0, ms * 1000000 };
    nsi(SYS_NANOSLEEP, (long)ts, 0, 0);
}
static long now_ms(void) {
    long ts[2] = { 0, 0 };
    nsi(SYS_CLOCK_GETTIME, 1, (long)ts, 0);
    return ts[0] * 1000 + ts[1] / 1000000;
}
static long free_pages(void) {
    unsigned long m[4] = { 0, 0, 0, 0 };
    nsi(SYS_MEMINFO, (long)m, 0, 0);
    return (long)m[1];
}

enum { L1, L2, L2W, L3, L4, L9, L5, ARMS };
struct arm { long gap, ms, r; };
#define GAP_MS 50

/* One call under watch. Its best try stays in *a. */
static long watched(struct arm *a, long n, long a1, long a2, long a3, long a4, long a5) {
    nap(20);                                 /* the watcher sleeps again */
    SH->gap = 0;
    long t = now_ms();
    long r = nsi6(n, a1, a2, a3, a4, a5, 0);
    if (n == SYS_FORK && r == 0)
        nsi(SYS_EXIT, 0, 0, 0);              /* the child only has to end */
    t = now_ms() - t;
    for (long w = SH->wakes; SH->wakes < w + 2;)
        nap(10);                             /* its first wake-up after the call counts */
    long gap = SH->gap;
    if (r < 0)
        a->r = r;
    if (gap < a->gap) {
        a->gap = gap;
        a->ms = t;
    }
    return r;
}

static void report(const struct arm *a) {
    static const char name[ARMS][4] = { "L1", "L2", "L2W", "L3", "L4", "L9", "L5" };
    for (int i = 0; i < ARMS; i++) {
        uline u;
        ul_init(&u);
        ul_s(&u, "\nPRADYOS_LONG_"); ul_s(&u, name[i]);
        ul_s(&u, " ok="); ul_d(&u, a[i].r == 0 && a[i].gap < GAP_MS);
        ul_s(&u, " gap="); ul_d(&u, a[i].gap);
        ul_s(&u, " ms="); ul_d(&u, a[i].ms);
        ul_s(&u, " r="); ul_d(&u, a[i].r); ul_s(&u, " .\n");
        put(&u);
    }
}

static long child(void) {
    SH->started = SH->back = 0;
    return nsi(SYS_FORK, 0, 0, 0);
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    uline u;
    nsi6(SYS_MMAP, (long)SH, 4096, 3, 0x21, -1, 0);
    long watcher = child();
    if (watcher == 0)
        for (long last = now_ms();;) {
            nap(10);
            long t = now_ms();
            if (t - last > SH->gap)
                SH->gap = t - last;
            last = t;
            SH->wakes++;
        }

    struct arm a[ARMS];
    for (int i = 0; i < ARMS; i++) { a[i].gap = 1000000; a[i].ms = a[i].r = 0; }
    long pid;
    for (int round = 0, good = 0; round < 4 && !good; round++) {
        /* L1 to L4: one large mapping from birth to death. */
        long big = watched(&a[L1], SYS_MMAP, 0, BIG, 3, PRIV_ANON, -1);
        watched(&a[L2], SYS_MPROTECT, big, BIG, 1, 0, 0);
        watched(&a[L2W], SYS_MPROTECT, big, BIG, 3, 0, 0);
        pid = watched(&a[L3], SYS_FORK, 0, 0, 0, 0, 0);
        nsi(SYS_WAIT4, pid, 0, 0);
        watched(&a[L4], SYS_MUNMAP, big, BIG, 0, 0, 0);

        /* L9: a child that ended with as much memory of its own, freed by its parent. */
        pid = child();
        if (pid == 0) {
            nsi6(SYS_MMAP, 0, BIG, 3, PRIV_ANON, -1, 0);
            SH->back = 1;
            nsi(SYS_EXIT, 0, 0, 0);
        }
        while (!SH->back)
            nap(10);
        nap(50);                             /* it has ended */
        watched(&a[L9], SYS_WAIT4, pid, 0, 0, 0, 0);

        /* L5: blocks of 2 MiB. */
        long huge = watched(&a[L5], SYS_MMAP, 0, HUGE, 3, PRIV_ANON | HUGETLB, -1);
        nsi(SYS_MUNMAP, huge, HUGE, 0);

        good = 1;
        for (int i = 0; i < ARMS; i++)
            good &= a[i].gap < GAP_MS;
    }
    report(a);

    /* L7: a child killed in the middle of its mmap takes no more memory from then on. */
    long had = free_pages();
    pid = child();
    if (pid == 0) {
        SH->started = 1;
        nsi6(SYS_MMAP, 0, BIG, 3, PRIV_ANON, -1, 0);
        SH->back = 1;
        nsi(SYS_EXIT, 0, 0, 0);
    }
    while (had - free_pages() < 2000 && !SH->back)
        nap(10);
    long back = SH->back;
    nsi(SYS_KILL, pid, SIGKILL, 0);
    long at = free_pages(), low = at;
    while (nsi(SYS_WAIT4, pid, 0, 1) == -11) {
        long f = free_pages();
        if (f < low)
            low = f;
        nap(10);
    }
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_LONG_L7 back="); ul_d(&u, back || SH->back);
    ul_s(&u, " more="); ul_d(&u, at - low > 8192);
    ul_s(&u, " kept="); ul_d(&u, had - free_pages() > 2000);
    ul_s(&u, " . took="); ul_d(&u, at - low); ul_s(&u, "\n");
    put(&u);

    /* L8: more than the computer has is refused before the first page. */
    long t = now_ms();
    long r = nsi6(SYS_MMAP, 0, 1024 * MB, 3, PRIV_ANON, -1, 0);
    long h = nsi6(SYS_MMAP, 0, 1024 * MB, 3, PRIV_ANON | HUGETLB, -1, 0);
    t = now_ms() - t;
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_LONG_L8 r="); ul_d(&u, r);
    ul_s(&u, " huge="); ul_d(&u, h);
    ul_s(&u, " soon="); ul_d(&u, t < 300); ul_s(&u, " . ms="); ul_d(&u, t);
    ul_s(&u, "\nPRADYOS_LONG_DONE\n");
    put(&u);
    nsi(SYS_KILL, watcher, SIGKILL, 0);
    nsi(SYS_WAIT4, watcher, 0, 0);
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
