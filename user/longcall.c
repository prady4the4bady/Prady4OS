/* user/longcall.c -- DDR-1267: long system calls give up the processor.
 *
 * A watcher sleeps 10 ms again and again and counts its wake-ups. While a system
 * call holds the only processor it cannot wake, and once the call is over it can
 * wake at most once before this program reads the count. So a long call in which
 * it woke twice or more has given up the processor; one wake-up for each 200 ms
 * shows that it did so until the end. A call under 60 ms is too short to judge.
 */
#include "uline.h"

#define SYS_EXIT          4
#define SYS_READ          5
#define SYS_WRITE         6
#define SYS_OPEN          7
#define SYS_CLOSE         8
#define SYS_LSEEK        10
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
#define BIG     (192 * MB)
#define HUGE    (128 * MB)
#define FILE_MAX (2 * MB)
#define PRIV_ANON 0x22
#define HUGETLB   0x40000

/* No writable globals in a probe: what the processes share is a page at a fixed place. */
struct shared { volatile long wakes, started, back; };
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

/* One call under watch: its result, and a line for the arm. */
static long watched(const char *arm, long n, long a1, long a2, long a3, long a4, long a5) {
    nap(20);                                 /* the watcher sleeps again */
    long w = SH->wakes, t = now_ms();
    long r = nsi6(n, a1, a2, a3, a4, a5, 0);
    if (n == SYS_FORK && r == 0)
        nsi(SYS_EXIT, 0, 0, 0);              /* the child only has to end */
    w = SH->wakes - w;
    t = now_ms() - t;
    long want = t / 200 > 2 ? t / 200 : 2;
    uline u;
    ul_init(&u);
    ul_s(&u, "\nPRADYOS_LONG_"); ul_s(&u, arm);
    ul_s(&u, " ok="); ul_d(&u, r >= 0 && (t < 60 || w >= want));
    ul_s(&u, " ms="); ul_d(&u, t);
    ul_s(&u, " wakes="); ul_d(&u, w);
    ul_s(&u, " r="); ul_d(&u, r < 0 ? r : 0); ul_s(&u, " .\n");
    put(&u);
    return r;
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
        for (;;) { nap(10); SH->wakes++; }

    /* L1 to L4: one large mapping from birth to death. */
    long big = watched("L1", SYS_MMAP, 0, BIG, 3, PRIV_ANON, -1);
    watched("L2", SYS_MPROTECT, big, BIG, 1, 0, 0);
    watched("L2W", SYS_MPROTECT, big, BIG, 3, 0, 0);
    long pid = watched("L3", SYS_FORK, 0, 0, 0, 0, 0);
    nsi(SYS_WAIT4, pid, 0, 0);
    watched("L4", SYS_MUNMAP, big, BIG, 0, 0, 0);

    /* L9: a child that ended with as much memory of its own, freed by its parent. */
    pid = child();
    if (pid == 0) {
        nsi6(SYS_MMAP, 0, BIG, 3, PRIV_ANON, -1, 0);
        SH->back = 1;
        nsi(SYS_EXIT, 0, 0, 0);
    }
    while (!SH->back)
        nap(10);
    nap(50);                                 /* it has ended */
    watched("L9", SYS_WAIT4, pid, 0, 0, 0, 0);

    /* L5: blocks of 2 MiB. */
    long huge = watched("L5", SYS_MMAP, 0, HUGE, 3, PRIV_ANON | HUGETLB, -1);
    nsi(SYS_MUNMAP, huge, HUGE, 0);

    /* L6: the C library, 0.8 MB. The first read brings it into memory. */
    char *buf = (char *)nsi6(SYS_MMAP, 0, FILE_MAX, 3, PRIV_ANON, -1, 0);
    long fd = nsi(SYS_OPEN, (long)"/lib/ld-musl-x86_64.so.1", 0, 0);
    long len = nsi(SYS_READ, fd, (long)buf, FILE_MAX);
    nsi(SYS_LSEEK, fd, 0, 0);
    long got = watched("L6", SYS_READ, fd, (long)buf, FILE_MAX, 0, 0);
    nsi(SYS_CLOSE, fd, 0, 0);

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
    ul_s(&u, "\nPRADYOS_LONG_L6R all="); ul_d(&u, got == len && len > 500000);
    ul_s(&u, " .\nPRADYOS_LONG_L7 back="); ul_d(&u, back || SH->back);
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
