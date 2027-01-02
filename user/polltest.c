/* user/polltest.c — POSIX poll() (DDR-1037, NSI 102).
 *
 * The probe REPORTS and the gate JUDGES: every arm prints its numbers before
 * any exit, because a fail() before the print silently removes an arm.
 *
 * NOTE the arm-E design. A poll() that ignores its timeout entirely and returns
 * immediately would satisfy "returned 0" — so arm E stamps SYS_CLOCK either side
 * and reports the elapsed seconds. The arm is a measurement, not a restatement
 * of the return value (DDR-1037 §5) — and it caught its OWN first draft, which
 * differenced two SYS_TIME return codes and so measured nothing.
 */

#include "uline.h"          /* DDR-1056: one write per measured line */

#define SYS_EXIT     4
#define SYS_WRITE    6
#define SYS_OPEN     7
#define SYS_CLOSE    8
#define SYS_PIPE    17
#define SYS_DUP2    18
#define SYS_EPOLL_CREATE 19
#define SYS_EPOLL_CTL    20
#define SYS_EPOLL_WAIT   21
/* SYS_CLOCK (57) returns seconds-since-midnight AS A VALUE. NOT SYS_TIME (72),
 * which takes a struct rtc_time* out-pointer and returns 0/-EFAULT — differencing
 * two of those measures nothing, and the first draft of this probe did exactly
 * that and reported waited=0 on a poll() that may well have waited correctly.
 * One-second resolution, which is enough for a 2 s wait (DDR-1029 used the same
 * clock and recorded its coarseness). */
#define SYS_CLOCK   57
#define SYS_MEMINFO 74
#define SYS_POLL   102

#define POLLIN     0x001
#define POLLOUT    0x004
#define POLLNVAL   0x020

struct pollfd { int fd; short events; short revents; } __attribute__((packed));

static inline long nsi(long n, long a1, long a2, long a3) {
    long r;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return r;
}

static inline long nsi4(long n, long a1, long a2, long a3, long a4) {
    long r;
    register long r10 __asm__("r10") = a4;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}

struct epoll_event { unsigned events; unsigned long data; } __attribute__((packed));

static long waits(long ep) {
    struct epoll_event ev[2];
    return nsi4(SYS_EPOLL_WAIT, ep, (long)ev, 2, 0);
}

static long free_pages(void) {
    unsigned long m[4] = { 0, 0, 0, 0 };      /* total, free, used; page size */
    nsi(SYS_MEMINFO, (long)m, 0, 0);
    return (long)m[1];
}

static unsigned slen(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }
static void wr(const char *s) { nsi(SYS_WRITE, 1, (long)s, slen(s)); }

static void wrdec(long v) {
    char b[24];
    int i = 0, neg = 0;
    unsigned long u;
    if (v < 0) { neg = 1; u = (unsigned long)(-v); } else { u = (unsigned long)v; }
    if (!u) b[i++] = '0';
    while (u) { b[i++] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) b[i++] = '-';
    while (i) { char c = b[--i]; nsi(SYS_WRITE, 1, (long)&c, 1); }
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    int pfd[2];
    long rc = nsi(SYS_PIPE, (long)pfd, 0, 0);
    if (rc != 0) {
        wr("POLLTEST FAIL: pipe rc="); wrdec(rc); wr("\n");
        nsi(SYS_EXIT, 1, 0, 0);
        for (;;) { }
    }

    struct pollfd p[2];

    /* ---- ARM A: empty pipe, timeout 0 -> nothing ready ------------------- */
    p[0].fd = pfd[0]; p[0].events = POLLIN; p[0].revents = 0;
    long n = nsi(SYS_POLL, (long)p, 1, 0);
    { uline u; ul_init(&u); ul_s(&u, "PRADYOS_POLL_EMPTY n=");   /* DDR-1056 */
      ul_d(&u, n); ul_s(&u, "\n"); wr(ul_end(&u)); }

    /* ---- ARM B: after a write, the read end is POLLIN --------------------- */
    nsi(SYS_WRITE, pfd[1], (long)"x", 1);
    p[0].fd = pfd[0]; p[0].events = POLLIN; p[0].revents = 0;
    n = nsi(SYS_POLL, (long)p, 1, 0);
    { uline u; ul_init(&u); ul_s(&u, "PRADYOS_POLL_IN n=");      /* DDR-1056 */
      ul_d(&u, n); ul_s(&u, " rev="); ul_d(&u, (long)p[0].revents);
      ul_s(&u, "\n"); wr(ul_end(&u)); }

    /* ---- ARM C: a bad fd is POLLNVAL, not silence ------------------------- */
    p[0].fd = 4242; p[0].events = POLLIN; p[0].revents = 0;
    n = nsi(SYS_POLL, (long)p, 1, 0);
    { uline u; ul_init(&u); ul_s(&u, "PRADYOS_POLL_NVAL n=");    /* DDR-1056 */
      ul_d(&u, n); ul_s(&u, " rev="); ul_d(&u, (long)p[0].revents);
      ul_s(&u, "\n"); wr(ul_end(&u)); }

    /* ---- ARM D: a regular file is ALWAYS ready (POSIX) --------------------
     * The pre-DDR-1037 predicate returned 0 here, so this arm is a correctness
     * check, not a feature check. */
    long ffd = nsi(SYS_OPEN, (long)"/HELLO.TXT", 0, 0);
    if (ffd >= 0) {
        p[0].fd = (int)ffd; p[0].events = POLLIN | POLLOUT; p[0].revents = 0;
        n = nsi(SYS_POLL, (long)p, 1, 0);
        { uline u; ul_init(&u); ul_s(&u, "PRADYOS_POLL_FILE n="); /* DDR-1056 */
          ul_d(&u, n); ul_s(&u, " rev="); ul_d(&u, (long)p[0].revents);
          ul_s(&u, "\n"); wr(ul_end(&u)); }
    } else {
        { uline u; ul_init(&u); ul_s(&u, "PRADYOS_POLL_FILE open_rc=");
          ul_d(&u, ffd); ul_s(&u, "\n"); wr(ul_end(&u)); }
    }

    /* ---- ARM E: a positive timeout ACTUALLY ELAPSES -----------------------
     * Measured, not inferred: a poll() that ignored its timeout would also
     * return 0 here, so the arm asserts that time passed. */
    long t0 = nsi(SYS_CLOCK, 0, 0, 0);
    p[0].fd = pfd[0]; p[0].events = POLLOUT; p[0].revents = 0;   /* read end never POLLOUT */
    n = nsi(SYS_POLL, (long)p, 1, 2000);                          /* 2 s */
    long t1 = nsi(SYS_CLOCK, 0, 0, 0);
    { uline u; ul_init(&u); ul_s(&u, "PRADYOS_POLL_TMO n=");     /* DDR-1056 */
      ul_d(&u, n); ul_s(&u, " waited="); ul_d(&u, t1 - t0);
      ul_s(&u, "\n"); wr(ul_end(&u)); }

    /* ---- DDR-1266: a copied epoll descriptor is the same instance, and the
     * instance lives until both are closed. The pipe still holds arm B's byte. */
    long ep = nsi(SYS_EPOLL_CREATE, 1, 0, 0);
    nsi(SYS_DUP2, ep, 40, 0);
    struct epoll_event add = { POLLIN, 1 };
    nsi4(SYS_EPOLL_CTL, 40, 1, pfd[0], (long)&add);
    n = waits(ep);
    nsi(SYS_CLOSE, ep, 0, 0);
    long other = nsi(SYS_EPOLL_CREATE, 1, 0, 0);
    { uline u; ul_init(&u); ul_s(&u, "PRADYOS_POLL_DUP n="); ul_d(&u, n);
      ul_s(&u, " after="); ul_d(&u, waits(40)); ul_s(&u, " .\n"); wr(ul_end(&u)); }
    nsi(SYS_CLOSE, 40, 0, 0);
    nsi(SYS_CLOSE, other, 0, 0);

    long had = free_pages(), rounds = 0;
    for (int i = 0; i < 3000; i++) {
        ep = nsi(SYS_EPOLL_CREATE, 1, 0, 0);
        int ok = ep >= 0 && nsi(SYS_DUP2, ep, 40, 0) == 40;
        ok &= nsi(SYS_CLOSE, ep, 0, 0) == 0;
        ok &= nsi(SYS_CLOSE, 40, 0, 0) == 0;
        rounds += ok;                       /* a call that fails takes no memory: no proof */
    }
    { uline u; ul_init(&u); ul_s(&u, "PRADYOS_POLL_DUPFREE kept=");
      ul_d(&u, had - free_pages() >= 1500); ul_s(&u, " rounds="); ul_d(&u, rounds);
      ul_s(&u, " .\n"); wr(ul_end(&u)); }

    wr("PRADYOS_POLL_OK\n");
    nsi(SYS_EXIT, 0, 0, 0);
    for (;;) { }
}
