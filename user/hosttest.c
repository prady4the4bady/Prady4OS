/* user/hosttest.c -- DDR-1225 P2b (C3.2): the hostname, gate smoke-hostname.
 * This process (P, uid 0) keeps the machine's name. C, its child, takes an own
 * copy. Results travel in a shared page; P prints every line. The image is one
 * read-only segment, so every buffer is on the stack. */
#include "pradyos.h"

#define NS_PID  1
#define NS_HOST 2
#define WNOHANG 1
#define NONE (-999999)

#define nsi pradyos_syscall

enum { C_RDY, P_SET, H1_COPY, H1_IN, H2_IN, H3_INH, H3_SH, H4_SET, H4_UNS, H4_GET, H6_ONE, H6_UNS };

static inline long nsi6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile("syscall" : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

/* "text value" pairs, then " .", in one write. */
static void say(const char *t1, long v1, const char *t2, long v2, const char *t3, long v3) {
    const char *t[3] = { t1, t2, t3 };
    long v[3] = { v1, v2, v3 };
    char buf[160];
    long n = 0;
    for (int k = 0; k < 3 && t[k]; k++) {
        for (const char *p = t[k]; *p && n < 120; p++)
            buf[n++] = *p;
        if (v[k] == NONE)
            continue;
        unsigned long u = v[k] < 0 ? 0UL - (unsigned long)v[k] : (unsigned long)v[k];
        char d[20];
        int nd = 0;
        do { d[nd++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (v[k] < 0)
            buf[n++] = '-';
        while (nd)
            buf[n++] = d[--nd];
    }
    buf[n++] = ' ';
    buf[n++] = '.';
    buf[n++] = '\n';
    nsi(SYS_WRITE, 1, (long)buf, n);
}

__attribute__((noreturn)) static void quit(long code) {
    nsi(SYS_EXIT, code, 0, 0);
    for (;;) { }
}

__attribute__((noreturn)) static void fail(const char *why, long v) {
    say("HOSTTEST FAIL: ", NONE, why, v, 0, 0);
    quit(1);
}

static void nap(long ms) {
    long t[2] = { ms / 1000, (ms % 1000) * 1000000L };
    nsi(SYS_NANOSLEEP, (long)t, 0, 0);
}

/* Waits up to 20 s for w[i] to become 1. */
static void until(volatile long *w, int i) {
    for (int k = 0; k < 2000 && w[i] != 1; k++)
        nap(10);
}

static long kid(void) {
    long p = nsi(SYS_FORK, 0, 0, 0);
    if (p < 0)
        fail("fork ", p);
    return p;
}

static void reap(long pid) {
    int st = 0;
    for (int i = 0; i < 2000; i++) {
        if (nsi(SYS_WAIT4, pid, (long)&st, WNOHANG) != -11)
            return;
        nap(10);
    }
    fail("wait ", pid);
}

static long len(const char *s) {
    long n = 0;
    while (s[n])
        n++;
    return n;
}

static long set(const char *s) {
    return nsi(SYS_HOSTNAME, (long)s, len(s), 1);
}

/* 1 when the caller's hostname is exactly `s`, by length, text and NUL. */
static long is(const char *s) {
    char b[64];
    for (int i = 0; i < 64; i++)
        b[i] = '#';
    long n = nsi(SYS_HOSTNAME, (long)b, sizeof b, 0);
    if (n != len(s) || b[n] != 0)
        return 0;
    for (long i = 0; i < n; i++)
        if (b[i] != s[i])
            return 0;
    return 1;
}

__asm__(".globl _start\n"
        "_start:\n"
        "  and $-16, %rsp\n"
        "  call host_main\n"
        "  ud2\n");

__attribute__((noreturn, force_align_arg_pointer, used)) void host_main(void) {
    long m = nsi6(SYS_MMAP, 0, 4096, 3, 0x21, -1, 0);     /* shared, anonymous */
    if (m < 0 && m > -4096)
        fail("mmap ", m);
    volatile long *w = (volatile long *)m;
    char b[64];

    long n = nsi(SYS_HOSTNAME, (long)b, sizeof b, 0);
    say("PRADYOS_HOST_H0 len=", n, " def=", is("pradyos"), 0, 0);

    /* H1 to H3: C has its own copy; its child shares it. */
    long c = kid();
    if (c == 0) {
        long u = nsi(SYS_UNSHARE, NS_HOST, 0, 0);
        if (u != 0)
            fail("unshare ", u);
        w[H1_COPY] = is("pradyos");
        set("inner");
        w[H1_IN] = is("inner");
        w[C_RDY] = 1;
        until(w, P_SET);
        w[H2_IN] = is("inner");
        long g = kid();
        if (g == 0) {
            w[H3_INH] = is("inner");
            set("third");
            quit(0);
        }
        reap(g);
        w[H3_SH] = is("third");
        quit(0);
    }
    until(w, C_RDY);
    long out1 = is("pradyos");
    set("outer");
    long out2 = is("outer");
    w[P_SET] = 1;
    reap(c);
    say("PRADYOS_HOST_H1 copy=", w[H1_COPY], " in=", w[H1_IN], " out=", out1);
    say("PRADYOS_HOST_H2 out=", out2, " in=", w[H2_IN], 0, 0);
    say("PRADYOS_HOST_H3 inh=", w[H3_INH], " shared=", w[H3_SH], 0, 0);

    c = kid();
    if (c == 0) {
        nsi(SYS_SETRESUID, 1000, 1000, 1000);
        w[H4_SET] = set("user");
        w[H4_UNS] = nsi(SYS_UNSHARE, NS_HOST, 0, 0);
        w[H4_GET] = is("outer");
        quit(0);
    }
    reap(c);
    say("PRADYOS_HOST_H4 set=", w[H4_SET], " uns=", w[H4_UNS], " get=", w[H4_GET]);

    /* H5: what is refused, and the longest name. */
    char lg[65];
    for (int i = 0; i < 64; i++)
        lg[i] = 'a';
    lg[64] = 0;
    long bad = 0;
    bad += nsi(SYS_HOSTNAME, (long)lg, 0, 1) == -22;
    bad += nsi(SYS_HOSTNAME, (long)lg, 64, 1) == -22;
    bad += set("a/b") == -22;
    bad += nsi(SYS_HOSTNAME, (long)lg, 8, 2) == -22;
    bad += nsi(SYS_HOSTNAME, (long)b, 5, 0) == -22;        /* "outer" and no NUL */
    long same = is("outer");
    nsi(SYS_HOSTNAME, (long)lg, 63, 1);
    long max = nsi(SYS_HOSTNAME, (long)b, sizeof b, 0);
    set("outer");
    say("PRADYOS_HOST_H5 n=", bad, " same=", same, " max=", max);

    /* H6: both namespaces in one call. */
    c = kid();
    if (c == 0) {
        w[H6_UNS] = nsi(SYS_UNSHARE, NS_PID | NS_HOST, 0, 0);
        set("both");
        long g = kid();
        if (g == 0) {
            w[H6_ONE] = nsi(SYS_GETPID, 0, 0, 0) == 1 && is("both");
            quit(0);
        }
        reap(g);
        quit(0);
    }
    reap(c);
    say("PRADYOS_HOST_H6 r=", w[H6_UNS], " one=", w[H6_ONE], " out=", is("outer"));
    say("PRADYOS_HOST_DONE", NONE, 0, 0, 0, 0);
    quit(0);
}
